#!/usr/bin/env python3
"""`try`, `catch` and `case` read a call's result where the call left it.

`try f()` lowers to a case on the call's result. The call stores its result
registers into a fresh temporary; the case used to copy that temporary into a
second one with word-wide loads, which cannot forward from the call's narrow
stores (about 18 cycles a site). Now the case reads the tag and payload from
the call's own temporary, and the tag reaches the branch in a register.

Checked on x86-64 with inlining off, so every site stays a call:
- results: ok and error paths of `!E`, `u64!E`, `struct!E`, `catch` with a
  value and a block, and a payload enum returned by value, all against the
  tree emitter (DYN_NO_SSA=1);
- shape: between each call and the branch on its tag, nothing is loaded
  from the frame;
- value semantics (negative): a case on a local still copies it, so an arm
  that assigns the local keeps the payload it bound."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

enum Err { Bad, Worse(u32) }

struct Pair {
  low: u32,
  high: u64,
}

enum Shape { Dot, Circle(f64), Box(Pair) }

struct State {
  at: u64,
  limit: u64,
}

fn step(state: *State) !Err {
  state.at += 1
  if state.at > state.limit {
    fail .Worse(#cast(u32, state.at))
  }
}

fn next(state: *State) u64!Err {
  try step(state)
  return state.at * 3
}

fn pair(state: *State) Pair!Err {
  value := try next(state)
  if value % 7 == 0 {
    fail .Bad
  }
  return Pair{ low: #cast(u32, value), high: value << 33 }
}

fn shape(n: u64) Shape {
  if n % 3 == 0 {
    return .Dot
  }
  if n % 3 == 1 {
    return .Circle(#cast(f64, n) * 0.5)
  }
  return .Box(Pair{ low: #cast(u32, n), high: n * 1000 })
}

fn run(limit: u64) u64!Err {
  state := State{ at: 0, limit: limit }
  total: u64 = 0
  for _ in 0..10 {
    p := pair(&state) catch {
      total += 100
      continue
    }
    total += #cast(u64, p.low) + (p.high >> 33)
  }
  return total
}

fn area(n: u64) f64 {
  case shape(n) {
    .Dot => {
      return 0.0
    }
    .Circle(r) => {
      return r * r
    }
    .Box(b) => {
      return #cast(f64, b.low) + #cast(f64, b.high)
    }
  }
}

fn rebind(n: u64) u64 {
  s := shape(n)
  case s {
    .Box(b) => {
      s = .Box(Pair{ low: 0, high: 0 })
      return #cast(u64, b.low) + b.high
    }
    _ => {
      return 1
    }
  }
}

fn main() {
  limits: [3]u64 = [3, 7, 40]
  for limit in limits {
    total := run(limit) catch 999999
    console.println("run {} = {}", limit, total)
  }
  state := State{ at: 0, limit: 5 }
  for _ in 0..7 {
    got := next(&state) catch 0
    console.println("next {}", got)
  }
  value := run(2) catch {
    console.println("never")
    return
  }
  console.println("value {}", value)
  sum: f64 = 0.0
  for n: u64 in 0..9 {
    sum += area(n)
  }
  console.println("area {} rebind {} {}", sum, rebind(5), rebind(4))
}
'''
if not shutil.which('objdump'):
    print('SKIP fallible results: objdump missing')
    raise SystemExit(0)


def function(listing, name):
    body = re.search(rf'<{name}>:\n(.*?)\n\n', listing, re.S)
    assert body, name
    return [line.split('\t', 1)[-1].strip() for line in body.group(1).splitlines()]


with tempfile.TemporaryDirectory(prefix='dyn-ssa-fallible-results-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    outputs = {}
    for label, extra in (('ssa', {}), ('tree', {'DYN_NO_SSA': '1'})):
        program = Path(temporary) / label
        env = dict(os.environ, DYN_NO_INLINE='1', **extra)
        subprocess.run([DYN, 'build', str(source), '--release', '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=env)
        run = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, (label, run.returncode, run.stderr)
        outputs[label] = run.stdout
    expected = '\n'.join([
        'run 3 = 736',
        'run 7 = 526',
        'run 40 = 388',
        'next 3', 'next 6', 'next 9', 'next 12', 'next 15', 'next 0', 'next 0',
        'value 818',
        'area 15031.5 rebind 5005 1',
    ]) + '\n'
    assert outputs['ssa'] == expected, outputs['ssa']
    assert outputs['tree'] == expected, outputs['tree']
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'ssa')],
                             capture_output=True, text=True, check=True).stdout
    checked = 0
    for name in ('next', 'pair', 'run', 'area'):
        code = function(listing, name)
        for at, line in enumerate(code):
            if not re.match(r'call\s+\S+ <(step|next|pair|shape)>', line):
                continue
            checked += 1
            for after in code[at + 1:]:
                if after.startswith('j'):
                    break
                assert not re.search(r'-0x[0-9a-f]+\(%rbp\),', after), (name, after, code)
    assert checked == 4, checked
print('fallible call results stay in registers')
