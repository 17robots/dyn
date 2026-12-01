#!/usr/bin/env python3
"""An #asm block's registers are chosen twice: when the block is built and
again before allocation (ssa_asm_assign prefers, say, the register a
parameter arrives in). The allocator must see the second choice as the
block's clobbers. Before, it kept the first: in a release build the second
SeqCst store below (x86-64 `xchg`) took rsi, where `length` arrived, while
`result` still lived there, and the function returned the cell's old value
(DNA's dna_map_file returned nil). Linux only: the call is sys.syscall6."""
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

PROGRAM = '''use "std/console"
use "core/sync/atomic"
use "std/os/linux/sys"

struct MapRange { base, length: atomic.AtomicU64 }

map_ranges: [256]MapRange

pub fn map_anonymous(fd: isize, length: u64) isize {
  if length == 0 { return 0 }
  for index in 0..256 {
    if atomic.load_u64(&map_ranges[index].length, atomic.SeqCst) != 0 { continue }
    // PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS.
    result := sys.syscall6(sys.Mmap, 0, length, 3, 34, fd, 0)
    if result < 0 { return 0 }
    atomic.store_u64(&map_ranges[index].base, #cast(u64, result), atomic.SeqCst)
    atomic.store_u64(&map_ranges[index].length, length, atomic.SeqCst)
    return result
  }
  return 0
}

fn main() {
  first := map_anonymous(-1, 4096)
  second := map_anonymous(-1, 4096)
  recorded := atomic.load_u64(&map_ranges[0].base, atomic.SeqCst)
  console.println("{} {} {}", first > 0, second > 0, recorded == #cast(u64, first))
}
'''

if not sys.platform.startswith('linux') or platform.machine() not in ('x86_64', 'AMD64'):
    print('SKIP asm assigned clobbers: needs x86_64 Linux')
    raise SystemExit
with tempfile.TemporaryDirectory(prefix='dyn-asm-clobbers-') as directory:
    work = Path(directory) / 'probe'
    work.mkdir()
    (work / 'main.dyn').write_text(PROGRAM)
    for mode in ('--debug', '--release'):
        ran = subprocess.run([DYN, 'run', mode, '--no-cache', '--quiet', str(work)], capture_output=True, text=True,
                             timeout=120, env=dict(os.environ, DYN_SDK=str(ROOT)))
        assert ran.returncode == 0 and ran.stdout == 'true true true\n', (mode, ran.stdout + ran.stderr)
print('PASS asm assigned clobbers')
