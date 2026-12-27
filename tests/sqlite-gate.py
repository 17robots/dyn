#!/usr/bin/env python3
"""vendor/sqlite Gate and typed Gated<T> contracts: safe Sync global usage,
vet cleanliness for region allocations inside enter/leave, try_checkout/try_enter,
and fast same-thread re-entry deadlock panics."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

HAPPY_SRC = r'''
use "std/thread"
use sq "vendor/sqlite"

struct Counter {
  value: i64,
}

g_counter: sq.Gated<Counter>
g_gate: sq.Gate

fn read_value(c: *Counter) i64 {
  return c.value
}

fn worker(n: i64) {
  for _ in 0..n {
    region scratch {
      c := sq.enter(&g_counter)
      defer sq.leave(&g_counter)
      // Allocating inside a sqlite gate must stay vet-clean (unlike sync.Mutex).
      cell := #alloc(i64)
      cell.* = 1
      c.value += cell.*
    }
  }
}

fn main() {
  region {
    if !sq.try_checkout(&g_gate) { #panic("initial try_checkout") }
    if sq.try_checkout(&g_gate) { #panic("recursive try_checkout") }
    sq.checkin(&g_gate)

    c0 := sq.try_enter(&g_counter)
    if c0 == nil { #panic("initial try_enter") }
    if sq.try_enter(&g_counter) != nil { #panic("recursive try_enter") }
    c0.value = 10
    sq.leave(&g_counter)

    t1 := thread.spawn<i64>(worker, 250, .{}) catch { #panic("spawn 1") }
    t2 := thread.spawn<i64>(worker, 250, .{}) catch { #panic("spawn 2") }
    thread.join(t1) catch { #panic("join 1") }
    thread.join(t2) catch { #panic("join 2") }

    total := sq.with_gated(&g_counter, read_value)
    if total != 510 { #panic("lost gated updates") }
  }
}
'''

DEADLOCK_CASES = [
    ('gate-reentry', r'''
use sq "vendor/sqlite"
fn main() {
  g := sq.gate()
  sq.checkout(&g)
  sq.checkout(&g)
  sq.checkin(&g)
}
'''),
    ('gated-reentry', r'''
use sq "vendor/sqlite"
fn main() {
  g := sq.gated<i64>(1)
  _ = sq.enter(&g)
  _ = sq.enter(&g)
  sq.leave(&g)
}
'''),
]

with tempfile.TemporaryDirectory(prefix='dyn-sqlite-gate-') as temporary:
    work = Path(temporary)
    happy = work / 'happy'
    happy.mkdir()
    (happy / 'main.dyn').write_text(HAPPY_SRC)

    vet = subprocess.run([DYN, 'vet', str(happy)], env=ENV, capture_output=True, text=True, timeout=60)
    assert vet.returncode == 0, vet.stderr
    assert 'allocating inside a mutex lock' not in vet.stderr, vet.stderr
    assert 'unsynchronized access' not in vet.stderr, vet.stderr

    for mode in ('--debug', '--release'):
        out = happy / f'probe{mode}'
        subprocess.run([DYN, 'build', str(happy), mode, '--quiet', '--no-cache', '--output', str(out)], env=ENV, check=True, timeout=120)
        subprocess.run([str(out)], check=True, timeout=20)

    for name, src in DEADLOCK_CASES:
        d = work / name
        d.mkdir()
        (d / 'main.dyn').write_text(src)
        for mode in ('--debug', '--release'):
            out = d / f'probe{mode}'
            subprocess.run([DYN, 'build', str(d), mode, '--quiet', '--no-cache', '--output', str(out)], env=ENV, check=True, timeout=120)
            run = subprocess.run([str(out)], capture_output=True, text=True, timeout=10)
            assert run.returncode != 0, (name, mode, 'expected deadlock panic, exited 0')
            if sys.platform != 'darwin':
                assert 'deadlock: mutex already held by current thread' in run.stderr, (name, mode, run.stderr)

print('PASS vendor/sqlite Gate and Gated<T> contracts (debug/release)')
