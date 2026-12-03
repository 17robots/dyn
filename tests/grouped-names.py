#!/usr/bin/env python3
"""Grouped parameters and struct fields (rules.md rule 3) in debug and release,
and `dyn fmt` keeps them."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}
PROGRAM = ROOT / 'tests/grouped-names'
EXPECTED = (PROGRAM / 'expected.txt').read_text()
subprocess.run([DYN, 'fmt', '--check', str(PROGRAM / 'main.dyn')], check=True, timeout=60, env=ENV)
with tempfile.TemporaryDirectory(prefix='dyn-grouped-names-') as temporary:
    for mode in ('--debug', '--release'):
        program = Path(temporary) / mode[2:]
        subprocess.run([DYN, 'build', str(PROGRAM), mode, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=120, env=ENV)
        result = subprocess.run([str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == EXPECTED, (mode, result.stdout, result.stderr)
print('PASS grouped parameters and struct fields (debug/release, fmt)')
