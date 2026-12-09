#!/usr/bin/env python3
"""dyn fix moves preview 70 code to the preview 71 names: renames, calls
that changed shape (builder appends, thread and pool constructors, hash
states, mem handles), members that live on as private helpers, and it
leaves a project's deps/ alone, which dyn get owns."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())
LIB = '''use "std/time"

pub fn now() i64 {
  return time.monotonic()
}
'''
MAIN = '''use "core/crypto/blake2b"
use "core/crypto/sha256"
use "core/sort"
use "heap/mem"
use "heap/strings"
use "std/console"
use "std/thread"
use "std/thread/pool"
use "std/time"
use "deps/lib"

fn big(x: i32) bool {
  return x > 2
}

fn work(context: *i32) {
  context.* += 1
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  start := time.monotonic()
  values: [4]i32 = [1, 2, 3, 4]
  at := sort.search_by(values[..], big)
  b := strings.Builder{ arena: arena }
  strings.append(arena, &b, "hi")
  strings.append_byte(arena, &b, '!')
  strings.reserve(arena, &b, 64)
  st: sha256.State
  sha256.init(&st)
  key: [0]u8
  bl: blake2b.State
  blake2b.init(&bl, 32, key[..])
  h := mem.push_ref<i32>(arena)
  p := mem.deref(h)
  p.* = 4
  counter: i32 = 0
  t := thread.run(arena, work, &counter, thread.SpawnOptions{}) catch { return }
  thread.join(t) catch {}
  workers := pool.start(arena, 2, 16, 0) catch { return }
  _ = workers
  _ = st
  _ = bl
  console.println("{} {} {} {} {}", start > 0, at, strings.bytes(&b), counter, lib.now() > 0)
}
'''
EXPECTED = [
    'start := time.monotonic_ns()',
    'at := sort.partition_point(values[..], big)',
    'strings.push(&b, "hi")',
    "strings.push_byte(&b, '!')",
    'strings.reserve(&b, 64)',
    'st = sha256.make()',
    'bl = blake2b.make(32, key[..])',
    'h := mem.push_handle<i32>(arena)',
    'p := (mem.resolve(h) catch { #panic("stale mem.Handle") })',
    't := thread.spawn(arena, work, &counter, thread.SpawnOptions{}) catch { return }',
    'workers := pool.open(arena, pool.Options{ workers: 2, capacity: 16, stack_size: 0 }) catch { return }',
]
with tempfile.TemporaryDirectory(prefix='dyn-fix-preview71-') as temporary:
    project = Path(temporary)
    (project / 'dyn.dcf').write_text('dependencies {\n}\n')
    (project / 'deps/lib').mkdir(parents=True)
    (project / 'deps/lib/lib.dyn').write_text(LIB)
    (project / 'main.dyn').write_text(MAIN)
    env = dict(os.environ, DYN_SDK=str(ROOT))
    result = subprocess.run([DYN, 'fix', str(project)], capture_output=True, text=True, env=env, timeout=300)
    fixed = (project / 'main.dyn').read_text()
    for line in EXPECTED:
        assert line in fixed, (line, fixed, result.stdout, result.stderr)
    # deps/ is dyn get's: its stale call is reported, not rewritten.
    assert (project / 'deps/lib/lib.dyn').read_text() == LIB
    assert "'time.monotonic' was removed" in result.stdout + result.stderr, result
    # With the dependency fixed upstream, the program builds and runs.
    (project / 'deps/lib/lib.dyn').write_text(LIB.replace('monotonic()', 'monotonic_ns()'))
    run = subprocess.run([DYN, 'run', str(project)], capture_output=True, text=True, env=env, timeout=300)
    assert run.returncode == 0 and run.stdout.strip() == 'true 2 hi! 1 true', run
print('PASS fix preview 71: renames, reshaped calls, private leftovers, deps/ untouched')
