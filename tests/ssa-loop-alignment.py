#!/usr/bin/env python3
"""x86-64 release loop alignment and 64-byte text section preservation.

Checks that:
- ELF .text has 64-byte sh_addralign on x86-64 release builds so the linker
  preserves 64-byte function alignment and 32-byte innermost loop alignment;
- functions with loops start on a 64-byte boundary;
- innermost SSA loop headers start on a 32-byte boundary;
- vectorized AXPY loops start on a 64-byte boundary so the 38-byte vector loop
  does not straddle a fetch line;
- debug and release builds agree on all outputs."""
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

nums: [32]u64
dst_buf: [64]f64
src_buf: [64]f64

export fn nested_sum "nested_sum"(rounds: usize) u64 {
  data := nums[..]
  total: u64 = 0
  for r in 0..rounds {
    for i in 0..data.len {
      total = total * 31 + data[i] + #cast(u64, r)
    }
  }
  return total
}

export fn saxpy "saxpy"(scale: f64, n: usize) {
  dst := dst_buf[..]
  src := src_buf[..]
  for i in 0..n {
    dst[i] += scale * src[i]
  }
}

fn main() {
  for i in 0..32 { nums[i] = #cast(u64, i * 3 + 1) }
  for i in 0..64 {
    dst_buf[i] = #cast(f64, i)
    src_buf[i] = #cast(f64, 64 - i)
  }
  saxpy(2.5, 64)
  console.println("{} {}", nested_sum(4), #cast(i64, dst_buf[17]))
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-ssa-loop-align-') as temporary:
    path = Path(temporary) / 'main.dyn'
    path.write_text(SOURCE)
    dbg = Path(temporary) / 'debug'
    rel = Path(temporary) / 'release'
    obj = Path(temporary) / 'release.o'
    subprocess.run([DEBUG, 'build', '--no-check-overflow', str(path), '--no-cache', '--quiet', '--output', str(dbg)], check=True)
    subprocess.run([DYN, 'build', '--no-check-overflow', str(path), '--release', '--opt-level', '3', '--no-cache', '--quiet', '--output', str(rel)], check=True)
    subprocess.run([DYN, 'build', '--no-check-overflow', str(path), '--release', '--opt-level', '3', '--no-cache', '--quiet', '--emit-object', '--output', str(Path(temporary) / 'release')], check=True)
    out_dbg = subprocess.run([str(dbg)], capture_output=True, text=True, check=True).stdout
    out_rel = subprocess.run([str(rel)], capture_output=True, text=True, check=True).stdout
    assert out_dbg == out_rel, (out_dbg, out_rel)
    if platform.machine() in ('x86_64', 'AMD64') and shutil.which('readelf') and shutil.which('objdump'):
        secs = subprocess.run(['readelf', '-SW', str(obj)], capture_output=True, text=True, check=True).stdout
        text_lines = [l for l in secs.splitlines() if ' .text ' in l]
        assert text_lines, secs
        align = int(text_lines[0].split()[-1])
        assert align == 64, f'expected .text sh_addralign 64, got {align}: {text_lines[0]}'
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(rel)], capture_output=True, text=True, check=True).stdout
        for sym in ('nested_sum', 'saxpy'):
            m = re.search(rf'^([0-9a-f]+) <{sym}>:\n(.*?)(?:\n\n|\Z)', listing, re.M | re.S)
            assert m, sym
            addr = int(m.group(1), 16)
            assert addr % 64 == 0, f'{sym} entry 0x{addr:x} not 64-byte aligned'
            if sym == 'nested_sum':
                # The innermost loop's actual backward-branch target is aligned to 32 bytes.
                targets = []
                for line in m.group(2).splitlines():
                    jm = re.match(r'\s*([0-9a-f]+):\s+j\w+\s+([0-9a-f]+)\b', line)
                    if jm and int(jm.group(2), 16) < int(jm.group(1), 16):
                        targets.append((int(jm.group(1), 16) - int(jm.group(2), 16), int(jm.group(2), 16)))
                assert targets, m.group(2)
                innermost_target = min(targets)[1]
                assert innermost_target % 32 == 0, f'inner loop target 0x{innermost_target:x} not 32-byte aligned\n{m.group(2)}'
            else:
                lines = m.group(2).splitlines()
                mulpd_idx = [i for i, l in enumerate(lines) if 'mulpd' in l]
                assert mulpd_idx, m.group(2)
                loop_head = int(re.match(r'\s*([0-9a-f]+):', lines[mulpd_idx[0] - 1]).group(1), 16)
                assert loop_head % 64 == 0, f'saxpy vector loop 0x{loop_head:x} not 64-byte aligned'
print('PASS loop alignment: 64-byte .text/entry/AXPY and 32-byte innermost headers verified')
