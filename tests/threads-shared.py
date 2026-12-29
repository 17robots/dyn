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

GOOD = '''use "std/console"
use "std/sync"
use "std/thread"

// Shared Sync state; each worker receives its own disjoint sub-slice of items.
struct Job {
  hits: *const sync.Locked<u64>,
}

fn square(job: *const Job, items: []u64) {
  for i in 0..items.len {
    items[i] = items[i] * items[i]
  }
  hits := sync.acquire(job.hits)
  defer sync.release(job.hits)
  hits.* += #cast(u64, items.len)
}

nocopy struct Owner { id: u64 }

fn main() {
  region {
    count: usize = 100000
    items := #alloc_many(u64, count)
    for i in 0..count {
      items[i] = #cast(u64, i)
    }
    hits := sync.locked<u64>(0)
    job := Job{ hits: &hits }
    thread.parallel_for_slice(items, &job, square) catch { #panic("parallel_for_slice") }
    sum: u64 = 0
    for value in items {
      sum += value
    }
    total := sync.acquire(&hits)
    console.println("{} {}", sum, total.*)
    sync.release(&hits)

    owners := sync.channel<Owner>(2)
    first := Owner{ id: 7 }
    sync.send(owners, #take(&first)) catch { #panic("send") }
    received := sync.receive(owners) catch { #panic("receive") }
    console.println("{} {}", received.id, first.id)

    words := sync.channel_borrowing<[]const u8>(1)
    sync.send(words, "shared") catch { #panic("send") }
    console.println("{}", sync.receive(words) catch "")
    empty: []u64
    thread.parallel_for_slice(empty, &job, square) catch { #panic("empty") }
  }
}
'''

ERRORS = {
    'pointer-channel': ('  c := sync.channel<[]const u8>(1)\n  _ = c\n',
                        'is not Send'),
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
        (directory / 'main.dyn').write_text('use "std/sync"\n\nfn main() {\n'
                                            '  region {\n' + body + '  }\n}\n')
        result = subprocess.run([DYN, 'check', str(directory)], capture_output=True, text=True, timeout=120)
        assert result.returncode != 0 and message in result.stderr, (name, result)
print('PASS threads shared: sync.Locked, thread.parallel_for, channels move plain data and nocopy owners')
