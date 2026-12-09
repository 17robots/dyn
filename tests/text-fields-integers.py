#!/usr/bin/env python3
"""bytes.fields, parse.integers, parse.integers_to and strings.integers on
puzzle-style lines, in debug, release and on AArch64."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
with tempfile.TemporaryDirectory(prefix='dyn-text-fields-integers-') as temporary:
    for name, flags, emulator in (('debug', ['--debug', '--check-overflow'], []), ('release', ['--release'], []),
                                  ('arm', ['--target', 'aarch64-linux', '--release'], ['qemu-aarch64'])):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(ROOT / 'tests/text-fields-integers'), *flags, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=120)
        if emulator and not shutil.which(emulator[0]):
            continue
        result = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == 'ok\n', (name, result)
print('PASS fields and integers: bytes.fields, parse.integers(_to), strings.integers (debug/release/arm)')
