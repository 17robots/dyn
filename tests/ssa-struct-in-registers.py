#!/usr/bin/env python3
"""Small structs travel in registers; struct literals are built in place.

- A load that covers several known narrow stores (a struct built field by
  field, then read as words for a return or an argument) is built from the
  stored values in registers (ssa_compose_load) instead of reloaded wider.
- On x86-64 System V a by-value struct of up to 64 bytes passed on the stack
  goes as eight-byte words read when the argument is evaluated, so a literal
  passed by value is stored straight into the argument area.
- `p.* = T{...}` with scalar and slice fields evaluates every field, then
  zeroes the destination and stores them: no temporary and no block copy.

Results match the tree emitter, including the cases where it must not change
anything: a literal whose fields read the destination (`p.* = T{a: p.b, b:
p.a}`, and a call that reads it), an argument evaluated after a by-value
struct argument that changes the struct, and a field call that panics
before anything is stored. The shape checks are on x86-64."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

enum Err { Bad }

struct Node {
  start: u32,
  end: u32,
  first: u32,
  next: u32,
  parent: u32,
  kind: u16,
}

// Over 64 bytes, as the arena header is: built in place.
struct Header {
  data: []const u8,
  base: usize,
  offset: usize,
  owns: bool,
  count: u32,
  flags: u16,
  marks: [4]u8,
  limit: usize,
  used: usize,
  spare: usize,
  generation: u64,
}

struct Wide {
  low: u32,
  high: u64,
}

struct Pair {
  low: u32,
  high: u32,
}

total: u64 = 0

fn sum_node(node: Node, extra: u64) u64 {
  return #cast(u64, node.start) + #cast(u64, node.end) * 3 + #cast(u64, node.first) * 5 +
    #cast(u64, node.next) * 7 + #cast(u64, node.parent) * 11 + #cast(u64, node.kind) * 13 + extra
}

fn add_node(kind: u16, start: u32, end: u32) u64 {
  return sum_node(Node{ start: start, end: end, first: start + 1, next: 0xFFFFFFFF, parent: 0xFFFFFFFF, kind: kind }, 1)
}

fn bump(node: *Node) u64 {
  node.start += 100
  return 2
}

fn snapshot() u64 {
  node := Node{ start: 1, end: 2, first: 3, next: 4, parent: 5, kind: 6 }
  // The struct argument is read before bump changes it.
  return sum_node(node, bump(&node)) * 1000 + #cast(u64, node.start)
}

fn checked_value(n: u32) u64!Err {
  if n == 0 {
    fail .Bad
  }
  return #cast(u64, n)
}

fn pair(n: u32) Wide!Err {
  value := try checked_value(n)
  return Wide{ low: #cast(u32, value), high: value * 3 }
}

fn pairs(limit: u32) u64 {
  sum: u64 = 0
  for n in 0..limit {
    p := pair(n) catch {
      sum += 1000
      continue
    }
    sum += #cast(u64, p.low) * 10 + p.high
  }
  return sum
}

fn swap(p: *Pair) {
  p.* = Pair{ low: p.high, high: p.low }
}

fn peek(p: *const Pair) u32 {
  total += 1
  return p.low + p.high
}

fn reread(p: *Pair) {
  p.* = Pair{ low: 7, high: peek(p) }
}

fn fill(h: *Header, text: []const u8, n: u32) {
  h.* = Header{ data: text, base: 16, offset: #cast(usize, n) * 2, owns: n % 2 == 0, count: n, flags: 3, used: h.limit, generation: 1 }
}

fn checked(p: *Pair, divisor: u32) {
  p.* = Pair{ low: 1, high: 100 / divisor }
}

fn main() {
  console.println("{} {}", add_node(3, 10, 20), add_node(65535, 0xFFFFFFF0, 7))
  console.println("{}", snapshot())
  console.println("{}", pairs(6))
  p := Pair{ low: 1, high: 2 }
  swap(&p)
  console.println("{} {}", p.low, p.high)
  reread(&p)
  console.println("{} {} {}", p.low, p.high, total)
  h: Header
  h.marks[1] = 9
  h.limit = 77
  fill(&h, "abc", 5)
  console.println("{} {} {} {} {} {} {} {} {} {} {}", h.data.len, h.base, h.offset, h.owns, h.count, h.flags, h.marks[1], h.data[2], h.limit, h.used, h.generation)
  q := Pair{ low: 4, high: 5 }
  checked(&q, 0)
}
'''
EXPECTED = '''{} {}
185101
1195
2 1
7 3 1
3 16 10 false 5 3 0 99 0 77 1
'''
if not shutil.which('objdump'):
    print('SKIP struct registers: objdump missing')
    raise SystemExit(0)


def function(listing, name):
    body = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    assert body, name
    return [line.split('\t', 1)[-1].strip() for line in body.group(1).splitlines()]


with tempfile.TemporaryDirectory(prefix='dyn-ssa-struct-registers-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    outputs = {}
    for label, flags in (('release', ['--release']), ('debug', ['--debug'])):
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', str(source), *flags, '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=dict(os.environ, DYN_NO_INLINE='1'))
        run = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        # checked(&q, 0) divides by zero: a panic, after everything printed.
        assert run.returncode == 101 and 'divide' in run.stderr, (label, run.returncode, run.stderr)
        outputs[label] = run.stdout
    assert outputs['release'] == outputs['debug'], outputs
    first = 3 + 20 * 3 + 11 * 5 + 0xFFFFFFFF * 7 + 0xFFFFFFFF * 11 + 3 * 13 + 1 - 3 + 10
    second = 0xFFFFFFF0 + 7 * 3 + 0xFFFFFFF1 * 5 + 0xFFFFFFFF * 18 + 65535 * 13 + 1
    expected = EXPECTED.replace('{} {}', f'{first} {second}', 1)
    assert outputs['release'] == expected, (outputs['release'], expected)
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'release')],
                             capture_output=True, text=True, check=True).stdout
    # add_node stores the literal's words straight into the argument area:
    # nothing goes through the frame.
    code = function(listing, 'add_node')
    assert not any(re.search(r'-0x[0-9a-f]+\(%rbp\)', line) for line in code), code
    # pair's Ok result goes back in registers: its only frame access is the
    # call result's tag store, which nothing reads back.
    code = function(listing, 'pair')
    reads = [line for line in code if re.match(r'mov\S*\s+-0x[0-9a-f]+\(%rbp\),', line)]
    assert len(reads) <= 1, (reads, code)
    # fill builds the header in place: no temporary, no block copy.
    code = function(listing, 'fill')
    assert not any('rep movs' in line or re.search(r'-0x[0-9a-f]+\(%rbp\)', line) for line in code), code
print('PASS small structs in registers: composed loads, System V word arguments, literals in place; aliasing and panics match debug builds')
