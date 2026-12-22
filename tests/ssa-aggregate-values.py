#!/usr/bin/env python3
"""Arrays and payload enums passed and returned by value compile to SSA code.

SSA passes fixed arrays and payload enums by value leaf by leaf and returns
them through memory or, on x86-64 System V, in RAX, RDX, RCX, XMM0, XMM1
and the x87 stack; AArch64 returns structs of three or four floats in v0-v3.
Checked across release (uninlined O2/O1 and inlined) and debug builds on
every 64-bit target."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import private_display  # hides the desktop display; see tests/private_display.py

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = ROOT / 'tests/ssa-aggregate-values'
EXPECTED = '0.5 2.5 21 40 \n7 21 42\n55 244 39\n69 259 54\n100 274 78\n131 289 96\n1533 2946\n33 99\n152.5\n19.4375 94.4375\n'
FUNCTIONS = ('make', 'measure', 'widen', 'wide_value', 'sum_ints', 'sum_floats', 'mixed', 'via_tree',
             'tree_take', 'ssa_call', 'corners', 'corner_sum', 'quad', 'triple', 'hfa_sum', 'main')


def remarks(stderr):
    found = set()
    for line in stderr.splitlines():
        for function in FUNCTIONS:
            if line.startswith(f'remark: {function}: ') and 'SSA code generation' in line:
                found.add(function)
    return found


with tempfile.TemporaryDirectory(prefix='dyn-ssa-aggregate-values-') as temporary:
    for target, emulator in (('x86_64-linux', []), ('aarch64-linux', ['qemu-aarch64']),
                             ('riscv64-linux', ['qemu-riscv64']), ('x86_64-windows', ['wine'])):
        configurations = [('ssa', ['--release', '--opt-remarks'], {'DYN_NO_INLINE': '1'}, True),
                          ('o1', ['--release', '--opt-level', '1', '--opt-remarks'], {'DYN_NO_INLINE': '1'}, True),
                          ('inlined', ['--release'], {}, False),
                          ('debug', ['--debug', '--opt-remarks'], {}, True)]
        for name, flags, env, check_remarks in configurations:
            program = Path(temporary) / f'{target}-{name}{".exe" if "windows" in target else ""}'
            built = subprocess.run([DYN, 'build', str(SOURCE), '--target', target, *flags, '--no-cache',
                                    '--output', str(program)], capture_output=True, text=True, timeout=120,
                                   env={**os.environ, **env})
            assert built.returncode == 0, (target, name, built.stderr)
            if check_remarks:
                found = remarks(built.stderr)
                for function in FUNCTIONS:
                    assert function in found, (target, name, function, found)
            if emulator and not shutil.which(emulator[0]):
                continue
            result = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=120,
                                    env={**os.environ, 'WINEDEBUG': '-all'})
            assert result.returncode == 0 and result.stdout.replace('\r\n', '\n') == EXPECTED, (target, name, result)
print('PASS arrays and payload enums by value in SSA on every 64-bit target')
