#!/usr/bin/env python3
"""x86-64 folds base+index additions and post-combine LEAs into memory operands.

When `binary.load_u64_le(text[at..at + 8])` or `binary.store_u64_le(dst[out..out + 8], w)`
combines 8 byte accesses into one 64-bit load/store, re-running addressing folds
the slice base+offset addition directly into `[base + index*1]` instead of
emitting a separate `lea` before `mov`."""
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

src_buf: [64]u8
dst_buf: [64]u8

export fn xor_words "xor_words"(n: usize) u64 {
  src := src_buf[..]
  dst := dst_buf[..]
  acc: u64 = 0
  at: usize = 0
  for at + 8 <= n && at + 8 <= src.len && at + 8 <= dst.len {
    w := binary.load_u64_le(src[at..at + 8])
    w ^= 0x1122334455667788
    binary.store_u64_le(dst[at..at + 8], w)
    acc ^= w
    at += 8
  }
  return acc
}

fn main() {
  for i in 0..64 { src_buf[i] = #cast(u8, i * 7 + 3) }
  a := xor_words(64)
  b := binary.load_u64_le(dst_buf[16..24])
  console.println("{} {}", a, b)
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-ssa-fold-addr-') as temporary:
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
    if platform.machine() in ('x86_64', 'AMD64') and shutil.which('objdump'):
        dis = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'release')],
                             capture_output=True, text=True, check=True).stdout
        m = re.search(r'<xor_words>:\n(.*?)(?:\n\n|\Z)', dis, re.S)
        assert m, 'xor_words missing'
        body = m.group(1)
        # Combined load and store should use indexed addressing directly, not lea+mov (%reg).
        assert re.search(r'mov\s+\(%r\w+,%r\w+,1\),%r\w+', body), body
        assert re.search(r'mov\s+%r\w+,\(%r\w+,%r\w+,1\)', body), body
print('PASS address folding: base+index additions and combined loads/stores fold into [base + idx*1]')
