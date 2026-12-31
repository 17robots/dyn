#!/usr/bin/env python3
"""Real contended native mutex/condition/semaphore/once contracts."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT/'build'/('dyn-release.exe' if os.name == 'nt' else 'dyn-release'))).resolve())
SOURCE = r'''#file(raw)
use "std/sync"
use "std/thread"
struct Shared {
  mutex: sync.Mutex, condition: sync.Condition, gate: sync.Semaphore,
  once: sync.Once, arrived: u32, completed: u32, total: u64, value: u64
}
fn worker(shared: *Shared) {
  sync.lock(&shared.mutex)
  shared.arrived += 1
  sync.condition_broadcast(&shared.condition)
  sync.unlock(&shared.mutex)
  sync.semaphore_wait(&shared.gate)
  for i in 0..2000 {
    sync.lock(&shared.mutex)
    shared.total += 1
    sync.unlock(&shared.mutex)
  }
  if sync.once_begin(&shared.once) {
    shared.value += 42
    sync.once_complete(&shared.once)
  }
  if shared.value != 42 { #panic("once publication") }
  sync.lock(&shared.mutex)
  shared.completed += 1
  sync.condition_signal(&shared.condition)
  sync.unlock(&shared.mutex)
}
fn main() {
  region {
    shared := Shared{}
    if !sync.try_lock(&shared.mutex) { #panic("initial trylock") }
    if sync.try_lock(&shared.mutex) { #panic("recursive trylock") }
    sync.unlock(&shared.mutex)
    threads: [4]*thread.Thread
    for i in 0..4 {
      threads[i]=thread.spawn_raw(#cast(fn(rawptr), worker), &shared, thread.SpawnOptions{ stack_size: 131072 }) catch { #panic("unexpected failure") }
    }
    sync.lock(&shared.mutex)
    for shared.arrived != 4 { sync.condition_wait(&shared.condition, &shared.mutex) }
    sync.unlock(&shared.mutex)
    for i in 0..4 { sync.semaphore_post(&shared.gate) }
    sync.lock(&shared.mutex)
    for shared.completed != 4 { sync.condition_wait(&shared.condition, &shared.mutex) }
    if shared.total != 8000 { #panic("lost mutex updates") }
    sync.unlock(&shared.mutex)
    for i in 0..4 { thread.join(threads[i]) catch { #panic("join") } }
    if sync.semaphore_try_wait(&shared.gate) || sync.once_begin(&shared.once) { #panic("consumed state") }
    sync.semaphore_post(&shared.gate)
    if !sync.semaphore_try_wait(&shared.gate) { #panic("semaphore try") }
  }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-native-sync-') as temporary:
    work=Path(temporary); (work/'main.dyn').write_text(SOURCE)
    for target in (['x86_64-linux','aarch64-linux','aarch64-macos','x86_64-windows'] if '--cross' in sys.argv else [None]):
        for mode in ['--debug','--release']:
            output=work/('probe.exe' if target=='x86_64-windows' or os.name=='nt' else 'probe')
            command=[DYN,'build',str(work),mode,'--quiet','--no-cache','--output',str(output)]
            if target: command+=['--target',target]
            subprocess.run(command,check=True,timeout=120)
            if target is None: subprocess.run([str(output)],check=True,timeout=20)
    if '--cross' not in sys.argv:
        deadlock_cases = [
            ('mutex-reentry', r'''
use "std/sync"
fn main() {
  m := sync.mutex()
  sync.lock(&m)
  sync.lock(&m)
  sync.unlock(&m)
}
''', 'deadlock: mutex already held by current thread'),
            ('locked-reentry', r'''
use "std/sync"
fn main() {
  box := sync.locked<i64>(1)
  _ = sync.acquire(&box)
  _ = sync.acquire(&box)
  sync.release(&box)
}
''', 'deadlock: mutex already held by current thread'),
            ('rwlock-wlock-reentry', r'''
use "std/sync"
fn main() {
  rw := sync.rwlock()
  sync.wlock(&rw)
  sync.wlock(&rw)
  sync.wunlock(&rw)
}
''', 'deadlock: RwLock write lock already held by current thread'),
            ('rwlock-wlock-to-rlock', r'''
use "std/sync"
fn main() {
  rw := sync.rwlock()
  sync.wlock(&rw)
  sync.rlock(&rw)
  sync.runlock(&rw)
  sync.wunlock(&rw)
}
''', 'deadlock: RwLock write lock already held by current thread'),
        ]
        for name, src, expected in deadlock_cases:
            case_dir = work / name
            case_dir.mkdir()
            (case_dir / 'main.dyn').write_text(src)
            for mode in ['--debug', '--release']:
                out = case_dir / f'probe{mode}'
                subprocess.run([DYN, 'build', str(case_dir), mode, '--quiet', '--no-cache', '--output', str(out)], check=True, timeout=120)
                run = subprocess.run([str(out)], capture_output=True, text=True, timeout=10)
                assert run.returncode != 0, (name, mode, 'expected deadlock panic, exited 0')
                if sys.platform != 'darwin' or name.startswith('rwlock-'):
                    assert expected in run.stderr, (name, mode, expected, run.stderr)
print('PASS contended native synchronization (debug/release)' if '--cross' not in sys.argv else 'PASS synchronization cross-links; foreign execution requires native CI')
