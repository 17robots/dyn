#!/usr/bin/env python3
"""Sharing between threads through std: sync.Locked<T> keeps a value behind
its mutex, thread.parallel_for splits a range across cores with the shared
part read-only, and a channel carries plain data or moves a nocopy owner.
Channels of other pointer-holding values need channel_borrowing, and a
Locked cannot be copied. Debug and release behave the same."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())

GOOD = '''use "heap/mem"
use "std/console"
use "std/sync"
use "std/thread"

// Shared read-only by every part; output is split by index, and hits is
// reached through a pointer, under its lock.
struct Job {
  input: []const u64,
  output: []u64,
  hits: *sync.Locked<u64>,
}

fn square(job: *const Job, start: usize, end: usize) {
  for i in start..end {
    job.output[i] = job.input[i] * job.input[i]
  }
  hits := sync.acquire(job.hits)
  defer sync.release(job.hits)
  hits.* += #cast(u64, end - start)
}

nocopy struct Owner { id: u64 }

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  count: usize = 100000
  input := mem.push_array<u64>(arena, count)
  for i in 0..count {
    input[i] = #cast(u64, i)
  }
  hits := sync.locked<u64>(0)
  job := Job{ input: input, output: mem.push_array<u64>(arena, count), hits: &hits }
  thread.parallel_for(arena, count, &job, square) catch { #panic("parallel_for") }
  sum: u64 = 0
  for value in job.output {
    sum += value
  }
  total := sync.acquire(&hits)
  console.println("{} {}", sum, total.*)
  sync.release(&hits)

  owners := sync.channel<Owner>(arena, 2)
  first := Owner{ id: 7 }
  sync.send(owners, #take(&first)) catch { #panic("send") }
  received := sync.receive(owners) catch { #panic("receive") }
  console.println("{} {}", received.id, first.id)

  words := sync.channel_borrowing<[]const u8>(arena, 1)
  sync.send(words, "shared") catch { #panic("send") }
  console.println("{}", sync.receive(words) catch "")
  thread.parallel_for(arena, 0, &job, square) catch { #panic("empty") }
}
'''

ERRORS = {
    'pointer-channel': ('  c := sync.channel<[]const u8>(arena, 1)\n  _ = c\n',
                        'sync.channel: T holds pointers both threads could reach'),
    'locked-copy': ('  a := sync.locked<u64>(1)\n  b := a\n  _ = sync.acquire(&b)\n', 'cannot copy nocopy type'),
}

with tempfile.TemporaryDirectory(prefix='dyn-threads-shared-') as temporary:
    work = Path(temporary)
    good = work / 'good'
    good.mkdir()
    (good / 'main.dyn').write_text(GOOD)
    expected = f'{sum(i * i for i in range(100000))} 100000\n7 0\nshared\n'
    for flags in ([], ['--release']):
        result = subprocess.run([DYN, 'run', '--quiet', *flags, str(good)], capture_output=True, text=True, timeout=180)
        assert result.returncode == 0 and result.stdout == expected, (flags, result)
    for name, (body, message) in ERRORS.items():
        directory = work / name
        directory.mkdir()
        (directory / 'main.dyn').write_text('use "heap/mem"\nuse "std/sync"\n\nfn main() {\n'
                                            '  arena := mem.arena_alloc(0)\n  _ = arena\n' + body + '}\n')
        result = subprocess.run([DYN, 'check', str(directory)], capture_output=True, text=True, timeout=120)
        assert result.returncode != 0 and message in result.stderr, (name, result)
print('PASS threads shared: sync.Locked, thread.parallel_for, channels move plain data and nocopy owners')
