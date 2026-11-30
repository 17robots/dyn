#!/usr/bin/env python3
"""core/sync/atomic (explicit orderings, spin lock) and core/embedded/pages
(page pool) on the host and, under QEMU when installed, riscv64 and
riscv32 bare metal and Cortex-M7, debug and release."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
EXPECTED = 'atomic 40 true false 7 0 5\nlock false true\npages true true true 0 true 0\n'
BOARDS = {
    'riscv64-none': ['qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
    'riscv32-none': ['qemu-system-riscv32', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
    'thumbv7em-none': ['qemu-system-arm', '-machine', 'mps2-an500', '-semihosting-config', 'enable=on,target=native',
                       '-nographic', '-kernel'],
}


def run(*command):
    return subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, timeout=120)


with tempfile.TemporaryDirectory(prefix='dyn-core-osdev-') as temporary:
    work = Path(temporary)
    for mode in ([], ['--release']):
        exe = work / f'host{len(mode)}'
        assert run(DYN, 'build', ROOT / 'tests/core-osdev', '--quiet', '--no-cache', '--output', exe, *mode).returncode == 0
        assert run(exe).stdout == EXPECTED, run(exe).stdout
        for target, qemu in BOARDS.items():
            image = work / f'{target}{len(mode)}.elf'
            built = run(DYN, 'build', ROOT / 'tests/core-osdev', '--target', target, '--quiet', '--no-cache',
                        '--output', image, *mode)
            assert built.returncode == 0, built.stdout
            if shutil.which(qemu[0]):
                result = run('timeout', '20', *qemu, image)
                assert result.stdout.replace('\r', '') == EXPECTED, (target, mode, result.stdout)
print('PASS core/sync/atomic and core/embedded/pages on the host, riscv64, riscv32 and Cortex-M7 (debug/release)')
