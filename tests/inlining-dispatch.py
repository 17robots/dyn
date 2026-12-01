#!/usr/bin/env python3
"""A try or catch on a small `T!E` call inlines and folds to a branch.

`try f()` and `f() catch ...` are a case on f's result. When f expands, each
of its returns runs the arm its literal selects right there (the inliner's
dispatch), so no error union is stored and read back: `pool.get` in a loop
becomes the generation compare and the index.

Checked:
- results and effect order: try chains through two inlined levels, catch
  with a bound error and an early return, a catch fallback value, returns
  inside the callee's loop, an error payload with an effect that no arm
  binds, a struct payload, an arm two returns select (shared after the
  expansion), a callee with a defer and a recursive callee (both stay
  calls), and pool.get; all builds agree: O2, O3, uninlined
  (DYN_NO_INLINE=1), the tree emitter (DYN_NO_SSA=1) and debug;
- shape on x86-64: no function of the program falls back to the tree
  emitter, `sum_checks`, `fallback` and `through` call neither `check`
  nor `step`, nothing calls `split`, `find` or `pool.get`, and a helper
  that only fails (`failure`) stays a call."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DEBUG = str(Path(os.environ.get('DYN_DEBUG', ROOT / 'build/dyn')).resolve())
SOURCE = '''use "std/console"
use "heap/mem"
use "heap/container/pool"

enum Err { Bad, Worse, Odd }

struct Pair {
  low: u64,
  high: u64,
}

trace: u64 = 0

fn note(n: u64, e: Err) Err {
  trace = trace * 10 + n
  return e
}

fn step(x: u64) !Err {
  if x > 100 { fail .Bad }
  if x == 77 { fail .Worse }
}

fn check(x: u64) u64!Err {
  try step(x)
  if x % 13 == 5 { fail .Odd }
  if x % 17 == 3 { fail .Odd }
  return x * 2
}

fn noted(x: u64) u64!Err {
  if x % 4 == 1 { fail note(1, .Bad) }
  if x % 4 == 2 { fail note(2, .Worse) }
  return x
}

fn find(items: []const u64, wanted: u64) usize!Err {
  for i in 0..items.len {
    if items[i] == wanted { return i }
    if items[i] > 1000 { fail .Worse }
  }
  fail .Bad
}

fn split(x: u64) Pair!Err {
  if x == 0 { fail .Bad }
  return Pair{ low: x & 0xFF, high: x >> 8 }
}

fn failure(code: u64) !Err {
  trace = trace * 10 + code
  fail .Odd
}

fn guarded(x: u64) u64!Err {
  if x % 9 == 4 { try failure(4) }
  return x
}

fn deferred(x: u64) u64!Err {
  defer trace = trace * 10 + 9
  if x > 3 { fail .Bad }
  return x + 1
}

fn depth(n: u64) u64!Err {
  if n == 0 { return 0 }
  if n > 50 { fail .Worse }
  v := try depth(n - 1)
  return v + n
}

fn sum_checks(limit: u64) u64 {
  total: u64 = 0
  for i in 0..limit {
    v := check(i) catch e {
      if e == .Worse { total += 1000000 }
      if e == .Odd { total += 1 }
      continue
    }
    total += v
  }
  return total
}

fn fallback(limit: u64) u64 {
  total: u64 = 0
  for i in 0..limit {
    total += check(i) catch 7
  }
  return total
}

fn first_bad(limit: u64) u64 {
  for i in 0..limit {
    _ = check(i) catch e {
      if e == .Bad { return i }
      continue
    }
  }
  return 0
}

fn through(x: u64) u64!Err {
  v := try check(x)
  w := try noted(v)
  return w + 1
}

fn noted_sum(limit: u64) u64 {
  trace = 0
  total: u64 = 0
  for i in 0..limit {
    total += noted(i) catch { continue }
  }
  return total * 1000 + trace
}

fn finds(items: []const u64) u64 {
  total: u64 = 0
  for w: u64 in 0..12 {
    at := find(items, w) catch e {
      if e == .Bad { total += 100 } else { total += 10000 }
      continue
    }
    total += #cast(u64, at)
  }
  return total
}

fn main() {
  console.println("{}", sum_checks(200))
  console.println("{}", fallback(200))
  console.println("{} {}", first_bad(200), first_bad(50))
  total: u64 = 0
  for i in 0..40 {
    total += through(i) catch 3
  }
  console.println("{}", total)
  console.println("{}", noted_sum(20))
  items: [6]u64 = [4, 9, 2, 7, 5000, 3]
  console.println("{}", finds(items[..]))
  pairs: u64 = 0
  for x: u64 in 0..600 {
    p := split(x * 131) catch { continue }
    pairs += p.low * 3 + p.high
  }
  console.println("{}", pairs)
  trace = 0
  d: u64 = 0
  for x: u64 in 0..6 {
    d += deferred(x) catch 50
  }
  console.println("{} {}", d, trace)
  r := depth(10) catch 1
  s := depth(60) catch 2
  console.println("{} {}", r, s)
  arena := mem.arena_alloc(mem.MiB)
  slots: pool.Pool<Pair>
  pool.init(&slots, arena, 8)
  handles: [8]pool.Handle
  for i in 0..8 {
    handles[i] = pool.alloc(&slots, Pair{ low: #cast(u64, i) }) catch { return }
  }
  pool.release(&slots, handles[3])
  live: u64 = 0
  for h in handles {
    item := pool.get(&slots, h) catch { continue }
    live += item.low
  }
  console.println("{}", live)
  trace = 0
  g: u64 = 0
  for x: u64 in 0..20 {
    g += guarded(x) catch 1
  }
  console.println("{} {}", g, trace)
}
'''
EXPECTED = '''1008606
9390
101 0
768
1212216212
80006
320414
110 999999
55 2
25
175 44
'''
if not shutil.which('objdump'):
    print('SKIP dispatch inlining: objdump missing')
    raise SystemExit(0)


def function(listing, name):
    body = re.search(rf'<{re.escape(name)}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    return [line.split('\t', 1)[-1].strip() for line in body.group(1).splitlines()] if body else None


with tempfile.TemporaryDirectory(prefix='dyn-inlining-dispatch-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    outputs = {}
    remarks = ''
    for label, compiler, extra, flags in (('o2', DYN, {}, ['--release', '--opt-remarks']),
                                          ('o3', DYN, {}, ['--release', '--opt-level', '3']),
                                          ('called', DYN, {'DYN_NO_INLINE': '1'}, ['--release']),
                                          ('tree', DYN, {'DYN_NO_SSA': '1'}, ['--release']),
                                          ('debug', DEBUG, {}, [])):
        program = Path(temporary) / label
        built = subprocess.run([compiler, 'build', str(source), *flags, '--no-cache', '--quiet', '--output', str(program)],
                               capture_output=True, text=True, env=dict(os.environ, **extra))
        assert built.returncode == 0, (label, built.stdout, built.stderr)
        if label == 'o2': remarks = built.stderr
        run = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, (label, run.returncode, run.stderr)
        outputs[label] = run.stdout
    assert len(set(outputs.values())) == 1, outputs
    assert outputs['o2'] == EXPECTED, outputs['o2']
    fallbacks = [line for line in remarks.splitlines() if 'tree emitter' in line and 'heap.' not in line and 'std.' not in line]
    assert not fallbacks, fallbacks
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'o2')],
                             capture_output=True, text=True, check=True).stdout
    calls = re.findall(r'call\s+\S+ <([^>]+)>', listing)
    for name in ('split', 'find', 'heap.container.pool.get.Pair'):
        assert name not in calls, (name, sorted(set(calls)))
    for name in ('sum_checks', 'fallback', 'through'):
        code = function(listing, name)
        if code is None:
            continue
        assert not [line for line in code if re.match(r'call\s+\S+ <(check|step)>', line)], (name, code)
    assert 'failure' in calls, sorted(set(calls))
print('PASS dispatch inlining: try and catch on small T!E calls fold to branches, outputs match')
