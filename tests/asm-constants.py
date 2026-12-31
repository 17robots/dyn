#!/usr/bin/env python3
"""#asm immediates from consts built on #sizeof and #offsetof: a const
#offsetof (which crashed global type ordering), #sizeof, products of them,
a #cast to isize and its negation, and a negative literal const, both in an
ordinary function and in a function whose body is only #asm. The values
run under QEMU (when installed) and are the instructions' immediates."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'

SOURCE = '''#file(raw)
use "core/reflect"
use "std/console"

struct Frame {
  regs: [32]u64,
  epc: u64,
  status: u64,
}

const FrameSize: usize = #typeof(Frame).size
const Epc: usize = reflect.field_offset<Frame>("epc")
const Twice: usize = 2 * reflect.field_offset<Frame>("status")
const Down: isize = -#cast(isize, #typeof(Frame).size)
const Literal: isize = -16

// Never called: the immediates are checked in its disassembly.
fn stub() {
  #asm({
    "addi sp, sp, {}"
    "addi sp, sp, {}"
    "addi sp, sp, {}"
    "ret"
  }, Down, Literal, FrameSize)
}

fn main() {
  x: u64 = 0
  #asm("addi {}, zero, {}", x, Epc)
  y: u64 = 0
  #asm("addi {}, zero, {}", y, FrameSize)
  z: i64 = 0
  #asm("addi {}, zero, {}", z, Down)
  w: u64 = 0
  #asm("addi {}, zero, {}", w, Twice)
  console.println("{} {} {} {} {x}", x, y, z, w, #cast(usize, stub) & 0)
}
'''

with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(SOURCE)
    for mode in ([], ['--release']):
        image = work / f'a{len(mode)}.elf'
        result = subprocess.run([DYN, 'build', work, '--target', 'riscv64-none', *mode, '--quiet', '--output', image],
                                capture_output=True, text=True, timeout=120)
        assert result.returncode == 0, result.stderr
        if shutil.which('llvm-objdump'):
            listing = subprocess.run(['llvm-objdump', '-d', image], capture_output=True, text=True).stdout
            stub = listing.split('<stub>:')[1].split('\n\n')[0]
            assert stub.count('addi\tsp, sp, -0x110') == 1 and 'addi\tsp, sp, -0x10' in stub and \
                'addi\tsp, sp, 0x110' in stub, stub
        if shutil.which('qemu-system-riscv64'):
            out = subprocess.run(['qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel',
                                  image], capture_output=True, text=True, timeout=60).stdout
            assert out.replace('\r', '') == '256 272 -272 528 0\n', out
print('PASS asm constants: #sizeof, #offsetof, casts and negative consts as #asm immediates')
