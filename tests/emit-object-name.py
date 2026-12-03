#!/usr/bin/env python3
"""--emit-object output names: --output X.o writes X.o (not X.o.o), --output X
writes X.o, and an output that is a directory is a clear error. Without
--output, `dyn build hello` beside the module directory hello writes
hello/hello and says so."""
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
    result = build('hello', '--output', 'hello', cwd=work)
    assert result.returncode != 0 and "output 'hello' is a directory" in result.stdout, result.stdout
    for arguments in (('hello',), ('hello/', '--emit-object')):
        result = subprocess.run([DYN, 'build', *arguments, '--no-cache'], env=ENV, cwd=work,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
        assert result.returncode == 0 and result.stdout.strip() == 'built hello/hello', (arguments, result.stdout)
        assert subprocess.run([str(work / 'hello/hello')], timeout=30).returncode == 0
        (work / 'hello/hello').unlink()
    result = build('hello', '--target', 'x86_64-windows', cwd=work)
    assert result.returncode == 0 and (work / 'hello/hello.exe').exists(), result.stdout
print('PASS --emit-object keeps a .o output name; a directory output is an error unless it is the default name')
