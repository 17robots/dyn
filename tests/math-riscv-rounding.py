#!/usr/bin/env python3
"""#floor, #ceil, #trunc and #round on RISC-V64 are fcvt.l.d with a static
rounding mode (RDN, RUP, RTZ, RMM) below 2^52 and the value itself above,
f32 through f64: bit for bit the software routine's results.

The program prints edge values (signed zeros, halves, the largest
fractions, 2^52 neighbours, infinities, NaN, subnormals) and hashes 400000
pseudo-random f64 and f32 values. The x86-64 generic build runs the
software routine (no SSE4.1, and #round is always software there); the
riscv64 release, debug and tree-emitter (DYN_NO_SSA=1) builds under qemu
must print the same, and the release build must hold fcvt.l.d, not the
routine."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DEBUG = str(Path(os.environ.get('DYN_DEBUG', ROOT / 'build/dyn')).resolve())
SOURCE = ROOT / 'tests/math-riscv-rounding'


def build(compiler, output, *flags, env=None):
    built = subprocess.run([compiler, 'build', str(SOURCE), *flags, '--no-cache', '--quiet', '--output', str(output)],
                           capture_output=True, text=True, env=env, timeout=180)
    assert built.returncode == 0, (flags, built.stdout, built.stderr)


if platform.system() != 'Linux' or platform.machine() not in ('x86_64', 'AMD64'):
    print('SKIP riscv rounding: needs an x86-64 Linux host for the software reference')
    raise SystemExit(0)
if not shutil.which('qemu-riscv64'):
    print('SKIP riscv rounding: qemu-riscv64 not installed')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='dyn-riscv-rounding-') as temporary:
    work = Path(temporary)
    build(DYN, work / 'reference', '--release')
    expected = subprocess.run([str(work / 'reference')], capture_output=True, text=True, timeout=120, check=True).stdout
    assert expected.count('\n') == 27, expected
    for label, compiler, flags, extra in (('release', DYN, ['--release'], {}), ('debug', DEBUG, [], {}),
                                          ('tree', DYN, ['--release'], {'DYN_NO_SSA': '1'})):
        program = work / label
        build(compiler, program, *flags, '--target', 'riscv64-linux', env=dict(os.environ, **extra))
        run = subprocess.run(['qemu-riscv64', str(program)], capture_output=True, text=True, timeout=300)
        assert run.returncode == 0 and run.stdout == expected, (label, run.returncode, run.stdout, run.stderr)
    disassembler = shutil.which('llvm-objdump')
    if disassembler:
        listing = subprocess.run([disassembler, '-d', '--mattr=+f,+d', str(work / 'release')],
                                 capture_output=True, text=True, check=True).stdout
        main = listing.split('<main>:', 1)[1].split('\n\n', 1)[0]
        for mode in ('rdn', 'rup', 'rtz', 'rmm'):
            assert 'fcvt.l.d' in main and mode in main, (mode, main)
        assert 'dyn_builtin_floor' not in main and 'dyn_builtin_round' not in main
print('PASS riscv64 rounding: fcvt.l.d sequences match the software routine for f64 and f32')
