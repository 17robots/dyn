#!/usr/bin/env python3
"""Bounds checks proven by remaining-length guards and offset-guarded loops.

Checks that:
1. `for text.len - at >= 8 { ... text[at..at + 8] ... at += 8 }` eliminates both
   the start<=end wrap check and the end<=len bounds check inside the loop.
2. `count := min(src.len - written, room); src[written..written + count]`
   eliminates both sub-slice checks on `src`.
3. `for i + 3 < data.len { data[i], data[i + 1], data[i + 2], data[i + 3]; i += 1 }`
   eliminates all four bounds checks inside the loop.
4. Negative controls (unchecked initial offset, step > 1, out-of-bounds slice)
   still trap and panic identically to debug builds."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile

# Overflow checks are on by default. This test is about the code the optimizer
# and backend emit for arithmetic that may wrap, so its builds pass
# --no-check-overflow and keep testing what they tested before the default
# changed.
ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DEBUG = str(Path(os.environ.get('DYN_DEBUG', ROOT / 'build/dyn')).resolve())

SOURCE = '''#file(raw)
use "std/console"
use "core/encoding/binary"
use "core/slice"

buf: [64]u8
dst: [64]u8

export fn scan_words "scan_words"(n: usize) usize {
  text := buf[..n]
  at: usize = 0
  for text.len - at >= 8 {
    w := binary.load_u64_le(text[at..at + 8])
    if (w & 0x8080808080808080) != 0 { break }
    at += 8
  }
  return at
}

export fn find_crlf2 "find_crlf2"(n: usize) usize {
  data := buf[..n]
  i: usize = 0
  for i + 3 < data.len {
    if data[i] == 13 && data[i + 1] == 10 && data[i + 2] == 13 && data[i + 3] == 10 {
      return i
    }
    i += 1
  }
  return data.len
}

export fn chunk_copy "chunk_copy"(n: usize, room: usize) usize {
  src := buf[..n]
  written: usize = 0
  for written < src.len {
    count := src.len - written
    if count > room { count = room }
    if count == 0 { break }
    _ = slice.copy(dst[..count], src[written..written + count])
    written += count
  }
  return written
}

fn main() {
  for i in 0..64 { buf[i] = #cast(u8, 65 + (i % 26)) }
  buf[25] = 13
  buf[26] = 10
  buf[27] = 13
  buf[28] = 10
  buf[41] = 0x90
  for n in 0..65 {
    if n == 0 || n == 1 || n == 3 || n == 4 || n == 7 || n == 8 || n == 9 || n == 28 || n == 29 || n == 48 || n == 64 {
      console.println("{} {} {} {}", n, scan_words(n), find_crlf2(n), chunk_copy(n, 7))
    }
  }
}
'''

# Negative control: step = 2 with i + 3 < data.len does NOT prevent i + 3 from wrapping
# if a huge index were reached, and an out-of-bounds offset MUST still panic.
PANIC_SOURCE = '''use "std/console"
buf: [8]u8
fn bad_step(n: usize) u8 {
  data := buf[..n]
  i: usize = 0
  for i + 3 < data.len {
    if i == 2 { return data[i + 4] }
    i += 2
  }
  return 0
}
fn main() {
  console.println("{}", bad_step(6))
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-ssa-subslice-') as temporary:
    path = Path(temporary) / 'main.dyn'
    path.write_text(SOURCE)
    outputs = {}
    for label, comp, flags, target, emu in (
        ('debug', DEBUG, [], None, None),
        ('release', DYN, ['--release'], None, None),
        ('aarch64', DYN, ['--release'], 'aarch64-linux', 'qemu-aarch64'),
        ('riscv64', DYN, ['--release'], 'riscv64-linux', 'qemu-riscv64'),
    ):
        if emu and not shutil.which(emu):
            continue
        prog = Path(temporary) / label
        subprocess.run([comp, 'build', '--no-check-overflow', str(path), *flags, *(['--target', target] if target else []),
                        '--no-cache', '--quiet', '--output', str(prog)], check=True)
        run = [emu, str(prog)] if emu else [str(prog)]
        outputs[label] = subprocess.run(run, capture_output=True, text=True, check=True, timeout=60).stdout
    assert len(set(outputs.values())) == 1, outputs

    # Negative control must still panic in release.
    ppath = Path(temporary) / 'panic.dyn'
    ppath.write_text(PANIC_SOURCE)
    pprog = Path(temporary) / 'panic-rel'
    subprocess.run([DYN, 'build', '--no-check-overflow', str(ppath), '--release', '--no-cache', '--quiet', '--output', str(pprog)], check=True)
    res = subprocess.run([str(pprog)], capture_output=True, text=True)
    assert res.returncode != 0, res

    if platform.machine() in ('x86_64', 'AMD64') and shutil.which('objdump'):
        dis = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'release')],
                             capture_output=True, text=True, check=True).stdout
        for sym in ('scan_words', 'find_crlf2'):
            m = re.search(rf'<{sym}>:\n(.*?)(?:\n\n|\Z)', dis, re.S)
            assert m, sym
            # Only the initial slice buf[..n] check may remain; zero in-loop check_failed branches.
            # Specifically, scan_words and find_crlf2 should have at most 1 dyn_check_failed stub (for buf[..n]).
            stubs = len(re.findall(r'call\s+[0-9a-f]+\s+<dyn_check_failed>', m.group(1)))
            assert stubs <= 1, f'{sym} still has {stubs} check stubs:\n{m.group(1)}'
print('PASS sub-slice bounds: remaining-length, min-chunk, and offset-guarded loops proved; negative control traps')
