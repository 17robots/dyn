#!/usr/bin/env python3
"""Caller-arena thread contracts. --cross checks Windows/macOS links only.

Native execution requires a supported 64-bit Linux, Windows, or macOS host.
Foreign targets are never executed; no native OS-failure injection is attempted.
Every compiler and child process has a timeout, including gated worker failures.
"""
import argparse
import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build' /
                          ('dyn-release.exe' if os.name == 'nt' else 'dyn-release'))).resolve())
IMPORTS = '''use thread "std/thread"
use mem "heap/mem"
use io "core/io"
use atomic "core/sync/atomic"
'''
SOURCE = IMPORTS + r'''
struct Shared { gate: atomic.AtomicU32, arrived: atomic.AtomicU32, value: u32 }
fn worker(shared: *Shared) {
  atomic.store_u32(&shared.arrived, 1, atomic.SeqCst)
  for atomic.load_u32(&shared.gate, atomic.SeqCst) == 0 { thread.yield_now() }
  shared.value = 42
}
// Whether err is InvalidInput and the arena is back at mark.
fn rejected(err: io.IoErr, arena: *mem.Arena, mark: usize) bool {
  case err {
    .InvalidInput => { return mem.arena_mark(arena) == mark }
    _ => { return false }
  }
}
fn sized_invalid(arena: *mem.Arena, size: usize, entry: fn(*Shared), mark: usize) {
  _ = thread.spawn(arena, entry, nil, thread.SpawnOptions{ stack_size: size }) catch err {
    if !rejected(err, arena, mark) { #panic("invalid input result/rollback") }
    return
  }
  #panic("invalid input result/rollback")
}
fn stack_invalid(arena: *mem.Arena, stack: []u8, entry: fn(*Shared), mark: usize) {
  _ = thread.spawn(arena, entry, nil, thread.SpawnOptions{ stack: stack }) catch err {
    if !rejected(err, arena, mark) { #panic("invalid input result/rollback") }
    return
  }
  #panic("invalid input result/rollback")
}
fn joined(value: *thread.Thread) {
  thread.join(value) catch { #panic("join result") }
  if thread.id(value) != 0 { #panic("join result") }
}
fn main() {
  empty := thread.Thread{}
  if thread.id(&empty) != 0 { #panic("zero id") }
  joined(&empty)
  joined(&empty)
  storage: [4096]u8
  arena := mem.arena_from_buffer(storage[..])
  _ = mem.push_bytes(arena, 7)
  mark := mem.arena_mark(arena)
  stack: [131072]u8
  // Zero stack fields pick the default stack, so only 1 and 255 are too small.
  for size in [1, 255] {
    sized_invalid(arena, #cast(usize, size), worker, mark)
    stack_invalid(arena, stack[..size], worker, mark)
  }
  no_entry: fn(*Shared) = nil
  sized_invalid(arena, 131072, no_entry, mark)
  stack_invalid(arena, stack[..], no_entry, mark)
  first := Shared{}
  second := Shared{}
  stable := thread.spawn(arena, worker, &first, thread.SpawnOptions{ stack_size: 131072 }) catch { #panic("owned spawn") }
  if stable == nil { #panic("owned spawn") }
  owned_mark := mem.arena_mark(arena)
  borrowed := thread.spawn(arena, worker, &second, thread.SpawnOptions{ stack: stack[..] }) catch { #panic("borrowed spawn") }
  if borrowed == nil { #panic("borrowed spawn") }
  if borrowed == stable || owned_mark <= mark { #panic("stable distinct nodes") }
  for atomic.load_u32(&first.arrived, atomic.SeqCst) == 0 || atomic.load_u32(&second.arrived, atomic.SeqCst) == 0 { thread.yield_now() }
  if thread.id(stable) == 0 || thread.id(borrowed) == 0 || thread.id(stable) == thread.id(borrowed) { #panic("two active ids") }
  base := #cast(usize, &storage[0])
  end := base + storage.len
  first_address := #cast(usize, stable)
  second_address := #cast(usize, borrowed)
  if first_address < base || first_address >= end || second_address < base || second_address >= end { #panic("nodes outside caller arena") }
  nodes := mem.arena_mark(arena)
  if nodes <= owned_mark { #panic("second node allocation") }
  // A later arena allocation must neither move nor overwrite either descriptor.
  tail := mem.push_bytes(arena, 64)
  for *byte in tail { byte.* = 99 }
  retained := mem.arena_mark(arena)
  atomic.store_u32(&first.gate, 1, atomic.SeqCst)
  atomic.store_u32(&second.gate, 1, atomic.SeqCst)
  joined(stable)
  joined(borrowed)
  if first.value != 42 || second.value != 42 { #panic("join visibility") }
  joined(stable)
  joined(borrowed)
  if mem.arena_mark(arena) != retained { #panic("join released caller nodes") }
  for byte in tail { if byte != 99 { #panic("join changed caller allocation") } }
  // Borrowed storage remains usable after join, even on hosts owning OS stacks.
  stack[0] = 77
  if stack[0] != 77 { #panic("borrowed stack lifetime") }
}
'''
EXHAUSTION = IMPORTS + r'''
fn forbidden(context: *u8) {
  if context == nil { #panic("WORKER_STARTED") }
}
fn main() {
  backing: [mem.ArenaBufferOverhead]u8
  skip := (16-(#cast(usize,&backing[0]) & 15)) & 15
  arena := mem.arena_from_buffer(backing[skip..skip+mem.ArenaHeader])
  stack: [131072]u8
  SPAWN
  #panic("SPAWN_RETURNED")
}
'''


def build(work, source, mode, target=None):
    (work / 'main.dyn').write_text(source)
    output = work / ('probe.exe' if target == 'x86_64-windows' or os.name == 'nt' else 'probe')
    command = [DYN, 'build', str(work), '--' + mode, '--quiet', '--no-cache', '--output', str(output)]
    if target:
        command += ['--target', target]
    subprocess.run(command, check=True, timeout=120)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cross', action='store_true', help='also cross-link Windows x64 and macOS arm64; requires their runtime/link tools')
    args = parser.parse_args()
    if platform.system() not in ('Linux', 'Windows', 'Darwin') or platform.machine().lower() not in ('x86_64', 'amd64', 'aarch64', 'arm64'):
        raise SystemExit('SKIP: requires a supported 64-bit native thread host')
    with tempfile.TemporaryDirectory(prefix='dyn-thread-results-') as temporary:
        work = Path(temporary)
        for mode in ('debug', 'release'):
            output = build(work, SOURCE, mode)
            result = subprocess.run([str(output)], capture_output=True, timeout=20)
            assert result.returncode == 0, (mode, result.returncode, result.stdout, result.stderr)
            for call in ('thread.spawn(arena, forbidden, nil, thread.SpawnOptions{ stack_size: 131072 })',
                         'thread.spawn(arena, forbidden, nil, thread.SpawnOptions{ stack: stack[..] })'):
                output = build(work, EXHAUSTION.replace('SPAWN\n', '_ = ' + call + ' catch { #panic("spawn failed") }\n'), mode)
                result = subprocess.run([str(output)], capture_output=True, timeout=10)
                diagnostic = result.stdout + result.stderr
                assert result.returncode == 101 and b'arena exhausted' in diagnostic, (mode, diagnostic)
                assert b'WORKER_STARTED' not in diagnostic and b'SPAWN_RETURNED' not in diagnostic, diagnostic
            print('PASS native thread results and arena exhaustion ' + mode, flush=True)
            if args.cross:
                for target in ('x86_64-windows', 'aarch64-macos'):
                    for source in (SOURCE, EXHAUSTION.replace('SPAWN\n', '_ = thread.spawn(arena, forbidden, nil, thread.SpawnOptions{ stack_size: 131072 }) catch { #panic("spawn failed") }\n')):
                        build(work, source, mode, target)
                    print('PASS target link ' + target + ' ' + mode + ' (execution requires native host)', flush=True)


if __name__ == '__main__':
    main()
