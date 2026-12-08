#!/usr/bin/env python3
"""bytes.at, bytes.view and bytes.of replace pointer casts over bytes, and
c.array replaces #slice over C pointers. Each checks what a cast would not:
the value lies inside the bytes and its address suits the type's alignment.
Types that hold pointers are a compile error, so bytes never become a
pointer. Debug and release behave the same."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())

GOOD = '''use "core/bytes"
use "heap/c"
use "std/console"

struct Header { magic: u32, count: u16, flags: u16 }

fn main() {
  storage: [4]u64
  raw := bytes.of(storage[..])
  raw[0] = 0x44
  raw[1] = 0x59
  raw[4] = 3
  header := bytes.at<Header>(raw, 0)
  words := bytes.view<u16>(raw[8..20])
  words[0] = 7
  numbers: [3]i32 = [1, 2, 3]
  view := c.array(&numbers[0], 3)
  empty := c.array<i32>(nil, 0)
  console.println("{} {} {} {} {} {} {}", header.magic, header.count, raw.len, words.len, raw[8], view[2], empty.len)
}
'''

PANICS = {
    'past-end': ('bytes.at<u32>(raw, 30)', 'bytes.at: the value runs past the end of the bytes'),
    'misaligned-at': ('bytes.at<u32>(raw, 2)', 'bytes.at: the offset is not aligned for the type'),
    'misaligned-view': ('bytes.view<u64>(raw[4..20])', 'bytes.view: the bytes are not aligned for the type'),
    'nil-array': ('c.array<u8>(nil, 4)', 'c.array: nil pointer with a nonzero count'),
}

ERRORS = {
    'pointer-at': ('bytes.at<*u8>(raw, 0)', 'bytes.at: T holds pointers; bytes must not become pointers'),
    'pointer-view': ('bytes.view<[]u8>(raw)', 'bytes.view: T holds pointers; bytes must not become pointers'),
}


def program(directory, body):
    directory.mkdir()
    (directory / 'main.dyn').write_text('use "core/bytes"\nuse "heap/c"\n\nfn main() {\n  storage: [4]u64\n'
                                        '  raw := bytes.of(storage[..])\n  _ = raw\n  _ = ' + body + '\n}\n')
    return directory


with tempfile.TemporaryDirectory(prefix='dyn-typed-views-') as temporary:
    work = Path(temporary)
    good = work / 'good'
    good.mkdir()
    (good / 'main.dyn').write_text(GOOD)
    for flags in ([], ['--release']):
        result = subprocess.run([DYN, 'run', '--quiet', *flags, str(good)], capture_output=True, text=True, timeout=120)
        assert result.returncode == 0 and result.stdout == '22852 3 32 6 7 3 0\n', result
    for name, (body, message) in PANICS.items():
        directory = program(work / name, body)
        for flags in ([], ['--release']):
            result = subprocess.run([DYN, 'run', '--quiet', *flags, str(directory)], capture_output=True, text=True,
                                    timeout=120)
            assert result.returncode != 0 and message in result.stderr, (name, flags, result)
    for name, (body, message) in ERRORS.items():
        directory = program(work / name, body)
        result = subprocess.run([DYN, 'check', str(directory)], capture_output=True, text=True, timeout=120)
        assert result.returncode != 0 and message in result.stderr, (name, result)
print('PASS typed views: bytes.at/view/of and c.array check bounds and alignment; pointer types rejected')
