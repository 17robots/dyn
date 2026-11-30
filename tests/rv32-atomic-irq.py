#!/usr/bin/env python3
"""riscv32-none 64-bit atomics against an interrupt handler: the runtime's
u64 routines mask mstatus.MIE, so a machine timer interrupt that updates the
same cell every few hundred instructions never loses or tears an update.
Debug and release, under QEMU with -icount for a fixed interrupt rate."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
QEMU = 'qemu-system-riscv32'
if not shutil.which(QEMU) or not shutil.which('clang'):
    print('SKIP rv32 atomic/interrupt test: needs qemu-system-riscv32 and clang')
    sys.exit(0)


def run(*command):
    return subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, timeout=120)


with tempfile.TemporaryDirectory(prefix='dyn-rv32-atomic-irq-') as temporary:
    work = Path(temporary)
    trap = work / 'trap.o'
    built = run('clang', '--target=riscv32-unknown-elf', '-march=rv32gc', '-mabi=ilp32d', '-mno-relax', '-c',
                ROOT / 'tests/rv32-atomic-irq/trap.S', '-o', trap)
    assert built.returncode == 0, built.stdout
    for mode in ([], ['--release']):
        image = work / f'irq{len(mode)}.elf'
        built = run(DYN, 'build', ROOT / 'tests/rv32-atomic-irq', '--target', 'riscv32-none', '--link', trap,
                    '--quiet', '--no-cache', '--output', image, *mode)
        assert built.returncode == 0, built.stdout
        result = run('timeout', '60', QEMU, '-machine', 'virt', '-bios', 'none', '-nographic', '-icount', 'shift=0',
                     '-kernel', image)
        assert result.stdout.replace('\r', '') == 'ticks true exact true\n', (mode, result.stdout)
print('PASS riscv32-none u64 atomics mask interrupts (timer handler on the same cell, debug/release)')
