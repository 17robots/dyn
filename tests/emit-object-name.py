#!/usr/bin/env python3
"""--emit-object output names: --output X.o writes X.o (not X.o.o), --output X
writes X.o, and an output that is a directory is a clear error."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def build(*arguments, cwd):
    return subprocess.run([DYN, 'build', *map(str, arguments), '--quiet', '--no-cache'], env=ENV, cwd=cwd,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)


with tempfile.TemporaryDirectory(prefix='dyn-object-name-') as temporary:
    work = Path(temporary)
    (work / 'hello').mkdir()
    (work / 'hello/main.dyn').write_text('fn main() {\n}\n')
    for target in ('x86_64-linux', 'riscv64-none'):
        result = build('hello', '--target', target, '--emit-object', '--no-link', '--output', 'named.o', cwd=work)
        assert result.returncode == 0 and (work / 'named.o').exists() and not (work / 'named.o.o').exists(), result.stdout
        (work / 'named.o').unlink()
        result = build('hello', '--target', target, '--emit-object', '--no-link', '--output', 'plain', cwd=work)
        assert result.returncode == 0 and (work / 'plain.o').exists(), result.stdout
        (work / 'plain.o').unlink()
    result = build('hello', '--emit-object', '--output', 'linked', cwd=work)
    assert result.returncode == 0 and (work / 'linked').exists() and (work / 'linked.o').exists(), result.stdout
    for arguments in (('hello',), ('hello', '--emit-object'), ('hello', '--output', 'hello')):
        result = build(*arguments, cwd=work)
        assert result.returncode != 0 and "output 'hello' is a directory" in result.stdout, (arguments, result.stdout)
print('PASS --emit-object keeps a .o output name and rejects a directory as the output')
