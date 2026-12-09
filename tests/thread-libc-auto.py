#!/usr/bin/env python3
"""Tests std/thread automatic pthread dispatch when libc is linked (directly or transitively) vs freestanding static clone."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-thread-libc-') as d:
        base = pathlib.Path(d)

        # 1. Pure static freestanding binary -> uses raw clone (!is_pthread)
        stat_dir = base / 'stat'
        stat_dir.mkdir()
        (stat_dir / 'main.dyn').write_text('''
use "core/panic"
use "heap/mem"
use "std/console"
use "std/thread"

fn worker(out: *i32) {
  out.* = 42
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  val: i32 = 0
  t := thread.spawn(arena, worker, &val, thread.SpawnOptions{ stack_size: 65536 }) catch { #panic("spawn") }
  thread.join(t) catch { #panic("join") }
  panic.assert(!t.is_pthread, "static binary should use clone")
  panic.assert(val == 42, "worker value")
  console.println("static ok")
}
''')

        # 2. Direct libc link -> uses pthread automatically with concurrent malloc/free
        libc_dir = base / 'libc'
        libc_dir.mkdir()
        (libc_dir / 'main.dyn').write_text('''
#link("c")
use "core/panic"
use "heap/mem"
use "std/console"
use "std/thread"

extern fn c_malloc "malloc"(n: usize) rawptr
extern fn c_free "free"(p: rawptr)

fn worker(out: *i32) {
  for i in 0..200 {
    ptr := c_malloc(64 + #cast(usize, i))
    if ptr == nil { return }
    c_free(ptr)
  }
  out.* = 11
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  vals: [8]i32
  threads: [8]*thread.Thread
  for i in 0..8 {
    threads[i] = thread.spawn(arena, worker, &vals[i], thread.SpawnOptions{ stack_size: 65536 }) catch { #panic("spawn") }
  }
  sum: i32 = 0
  for i in 0..8 {
    thread.join(threads[i]) catch { #panic("join") }
    panic.assert(threads[i].is_pthread, "libc binary must auto-use pthread")
    sum += vals[i]
  }
  panic.assert(sum == 88, "sum")
  console.println("libc ok")
}
''')

        for name, expect in (('stat', 'static ok'), ('libc', 'libc ok')):
            for mode in ('--debug', '--release'):
                out = base / f'bin-{name}{mode}'
                subprocess.run([DYN, 'build', str(base / name), mode, '--no-cache', '--quiet', '--output', str(out)],
                               env=ENV, check=True)
                res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
                assert expect in res.stdout, res.stdout

    print('PASS std/thread auto-dispatches to pthreads when libc is linked and stays clone when static (debug/release)')


if __name__ == '__main__':
    main()
