#!/usr/bin/env python3
"""core/grid: views of '\n' and '\r\n' text, bounds, get, find, steps and
per-cell indexes on puzzle grids, in debug, release and on AArch64."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
with tempfile.TemporaryDirectory(prefix='dyn-core-grid-') as temporary:
    for name, flags, emulator in (('debug', ['--debug', '--check-overflow'], []), ('release', ['--release'], []),
                                  ('arm', ['--target', 'aarch64-linux', '--release'], ['qemu-aarch64'])):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(ROOT / 'tests/core-grid'), *flags, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=120)
        if emulator and not shutil.which(emulator[0]):
            continue
        result = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == 'ok\n', (name, result)
print('PASS core grid: view, bounds, get, find, Steps4/Steps8 and index (debug/release/arm)')
