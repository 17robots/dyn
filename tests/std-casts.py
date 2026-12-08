#!/usr/bin/env python3
"""Std holds no cast that vet calls implicit on every target. Vet skips the
SDK's own files, so each library module is copied out and vetted as a user
module; any 'cast is implicit here' fails, with the line to fix. Casts that
a narrower target needs, or that set the width of arithmetic, stay."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())


def vet(directory):
    with tempfile.TemporaryDirectory(prefix='dyn-std-casts-') as work:
        for source in directory.glob('*.dyn'):
            shutil.copy(source, work)
        result = subprocess.run([DYN, 'vet', work], capture_output=True, text=True, timeout=600)
        output = result.stdout + result.stderr
        found = []
        lines = output.splitlines()
        for index, line in enumerate(lines):
            if line.endswith('warning: cast is implicit here'):
                where = line.split(': warning')[0].replace(work, str(directory.relative_to(ROOT)))
                found.append(where + '  ' + (lines[index + 1].strip() if index + 1 < len(lines) else ''))
        return found


directories = sorted({path.parent for top in ('core', 'heap', 'std') for path in (ROOT / top).rglob('*.dyn')})
with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
    findings = [item for result in pool.map(vet, directories) for item in result]
assert not findings, 'casts vet calls implicit:\n' + '\n'.join(findings)
print(f'PASS std casts: {len(directories)} library modules hold no cast vet calls implicit')
