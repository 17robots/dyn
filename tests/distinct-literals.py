#!/usr/bin/env python3
"""distinct type was removed in favor of single-field structs; the compiler
emits a migration error for distinct type / nocopy distinct type / nocopy type,
and `distinct` is now an ordinary identifier."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

with tempfile.TemporaryDirectory(prefix='dyn-distinct-removed-') as temporary:
    root = Path(temporary)
    for idx, src in enumerate((
        'distinct type Cents = i64\nfn main() {}\n',
        'nocopy distinct type Handle = u64\nfn main() {}\n',
        'pub nocopy type Handle = u64\nfn main() {}\n',
    )):
        mod = root / f'bad-{idx}'
        mod.mkdir()
        (mod / 'main.dyn').write_text(src)
        res = subprocess.run([DYN, 'check', str(mod), '--no-cache'],
                             capture_output=True, text=True, timeout=60, env=ENV)
        assert res.returncode != 0 and 'distinct type was removed' in res.stderr, (idx, res.stderr)

    ok = root / 'ok'
    ok.mkdir()
    (ok / 'main.dyn').write_text('''struct Cents { raw: i64 }
fn distinct(n: i64) Cents { return Cents{ raw: n } }
fn main() {
  c := distinct(42)
  if c.raw != 42 { #panic("distinct ident") }
}
''')
    prog = root / 'prog'
    subprocess.run([DYN, 'build', str(ok), '--quiet', '--no-cache', '--output', str(prog)],
                   check=True, timeout=120, env=ENV)
    subprocess.run([str(prog)], check=True, timeout=30)
print('PASS distinct type removal diagnostic and `distinct` as ordinary identifier')
