#!/usr/bin/env python3
"""Calls on the right of && and || inline, and still run only when needed.

The inliner rebuilds `L && R` (and `L || R`) whose right side has a call it
would expand as control flow on a bool local, `t := L; if t { t = R }`, so
R's call expands like a statement's, inside the branch that runs it. The
SSA backend then threads the branch on `t` back into the tests that set it.

Checked:
- results and effect order: right sides with effects (a trace) in `if`,
  `for` conditions with `continue`, `return`, `:=` and assignment, nested
  chains (`a && f() && g()`, `a || (b && f())`, `!f() && !g()`), all match
  the uninlined build (DYN_NO_INLINE=1) and the tree emitter (DYN_NO_SSA=1);
- shape on x86-64: the loop helpers `alpha` and `digit` are not called
  from `count_word`, `count_or` and `scan` (they inline), the flag is not
  tested twice in a row; `effect`, which prints, runs only when the left
  side of `||` lets it."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

trace: u64 = 0

fn alpha(c: u8) bool {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'
}

fn digit(c: u8) bool {
  return c >= '0' && c <= '9'
}

fn mark(n: u64, value: bool) bool {
  trace = trace * 10 + n
  return value
}

fn effect(n: u64) bool {
  console.println("effect {}", n)
  trace = trace * 10 + n
  return n % 2 == 1
}

fn count_word(text: []const u8) usize {
  i: usize = 0
  for i < text.len && alpha(text[i]) {
    i += 1
  }
  return i
}

fn count_or(text: []const u8) usize {
  n: usize = 0
  for c in text {
    if c == '1' || alpha(c) {
      n += 1
    }
  }
  return n
}

fn scan(text: []const u8) usize {
  i: usize = 0
  skipped: usize = 0
  for i < text.len && (alpha(text[i]) || digit(text[i])) {
    i += 1
    if text[i - 1] == 'x' {
      skipped += 1
      continue
    }
  }
  return i * 100 + skipped
}

fn chains(a: bool, b: bool, c: bool) u64 {
  trace = 0
  total: u64 = 0
  if a && mark(1, b) && mark(2, c) {
    total += 1
  }
  if a || (b && mark(3, c)) {
    total += 10
  }
  if !mark(4, a) && !mark(5, b) {
    total += 100
  }
  x := mark(6, b) || mark(7, c)
  if x {
    total += 1000
  }
  y := false
  y = c && mark(8, a)
  if y {
    total += 10000
  }
  return total * 1000000000 + trace
}

fn either(a: bool, n: u64) bool {
  return a || effect(n)
}

fn main() {
  text: []const u8 = "hello_World42 x+y"
  console.println("{} {} {}", count_word(text[..]), count_or(text[..]), scan(text[..]))
  other: []const u8 = "axbxc9"
  console.println("{}", scan(other[..]))
  for i: u64 in 0..8 {
    a := (i & 1) != 0
    b := (i & 2) != 0
    c := (i & 4) != 0
    console.println("{} {}", i, chains(a, b, c))
  }
  trace = 0
  console.println("{} {} {}", either(true, 3), either(false, 5), either(false, 6))
  console.println("trace {}", trace)
}
'''
if not shutil.which('objdump'):
    print('SKIP short-circuit inlining: objdump missing')
    raise SystemExit(0)


def function(listing, name):
    body = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    return [line.split('\t', 1)[-1].strip() for line in body.group(1).splitlines()] if body else None


with tempfile.TemporaryDirectory(prefix='dyn-inlining-short-circuit-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    outputs = {}
    for label, extra, flags in (('o2', {}, []), ('o3', {}, ['--opt-level', '3']),
                                ('called', {'DYN_NO_INLINE': '1'}, []), ('tree', {'DYN_NO_SSA': '1'}, [])):
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', str(source), '--release', *flags, '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=dict(os.environ, **extra))
        run = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, (label, run.returncode, run.stderr)
        outputs[label] = run.stdout
    assert outputs['o2'] == outputs['called'] == outputs['tree'] == outputs['o3'], outputs
    # effect(3) never runs: the left side of || holds.
    expected = '''11 13 1300
602
0 100000004567
1 10000001467
2 1000000003456
3 1010000001246
4 1100000045678
5 11010000014678
6 1010000034568
7 11011000012468
effect 5
effect 6
true true false
trace 56
'''
    assert outputs['o2'] == expected, outputs['o2']
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'o2')],
                             capture_output=True, text=True, check=True).stdout
    for name in ('count_word', 'count_or', 'scan'):
        code = function(listing, name)
        if code is None:
            continue
        calls = [line for line in code if re.match(r'call\s+\S+ <(alpha|digit)>', line)]
        assert not calls, (name, calls, code)
        for first, second in zip(code, code[1:]):
            twice = re.match(r'test\s+(%\w+),\1$', first) and first == second
            assert not twice, (name, first, code)
    main = function(listing, 'main')
    assert main and not any(re.match(r'call\s+\S+ <(alpha|digit)>', line) for line in main), main
print('PASS short-circuit inlining: right operands inline, run only when needed, outputs match')
