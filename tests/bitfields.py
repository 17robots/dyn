#!/usr/bin/env python3
"""Bitfield removal diagnostic."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

with tempfile.TemporaryDirectory(prefix='dyn-bitfields-') as temporary:
    tmp = Path(temporary)
    for idx, src in enumerate((
        'struct S { a: u8 : 4 }\nfn main() {}\n',
        'packed struct S { a: u8 : 4 }\nfn main() {}\n',
    )):
        mod = tmp / f'bad_{idx}'
        mod.mkdir()
        (mod / 'main.dyn').write_text(src)
        res = subprocess.run([DYN, 'check', str(mod)], env=ENV, capture_output=True, text=True, timeout=60)
        assert res.returncode != 0 and 'bitfields were removed' in res.stderr, (idx, res.stderr)

print('PASS bitfields: removed syntax reports clear diagnostic')
