#!/usr/bin/env python3
"""x86_64 generated code never touches memory below rsp (no red zone), as
docs/guide/bare-metal.md promises kernels: no negative rsp displacement in
debug, O2 or O3 objects of a program that prints, allocates and copies."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
with tempfile.TemporaryDirectory(prefix='dyn-red-zone-') as temporary:
    for mode in ([], ['--release'], ['--release', '--opt-level', '3']):
        obj = Path(temporary) / f'o{len(mode)}'
        subprocess.run([DYN, 'build', str(ROOT / 'tests/no-float'), '--quiet', '--no-cache', '--emit-object',
                        '--no-link', '--output', str(obj), *mode], env=ENV, check=True, timeout=180)
        text = subprocess.run(['llvm-objdump', '-d', '--no-show-raw-insn', str(obj) + '.o'], capture_output=True,
                              text=True, check=True).stdout
        below = [line for line in text.splitlines() if re.search(r'-0x[0-9a-f]+\(%rsp\)', line)]
        assert not below, (mode, below[:5])
print('PASS x86_64 code has no access below rsp (no red zone) in debug, O2 and O3')
