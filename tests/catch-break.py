#!/usr/bin/env python3
"""`break value` in a catch block (rules.md rule 24) in debug, release and on
WebAssembly, and `dyn fmt` keeps it."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}
PROGRAM = ROOT / 'tests/catch-break'
EXPECTED = (PROGRAM / 'expected.txt').read_text()
WASI = ("const {WASI}=require('node:wasi');const fs=require('node:fs');"
        "const w=new WASI({version:'preview1',args:[]});"
        "WebAssembly.instantiate(fs.readFileSync(process.argv[1]),w.getImportObject())"
        ".then(({instance})=>w.start(instance));")
subprocess.run([DYN, 'fmt', '--check', str(PROGRAM / 'main.dyn')], check=True, timeout=60, env=ENV)
with tempfile.TemporaryDirectory(prefix='dyn-catch-break-') as temporary:
    root = Path(temporary)
    for name, flags, runner in (('debug', ['--debug'], []), ('release', ['--release'], []),
                                ('wasi.wasm', ['--target', 'wasm32-wasi'], ['node', '--no-warnings', '-e', WASI])):
        program = root / name
        subprocess.run([DYN, 'build', str(PROGRAM), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=120, env=ENV)
        if runner and not shutil.which(runner[0]):
            continue
        result = subprocess.run([*runner, str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == EXPECTED, (name, result.stdout, result.stderr)
        assert result.stderr.startswith('bad number x: '), (name, result.stderr)
print('PASS catch break: break value in loops, nested catches, defer, inner loops, labels, unions, '
      'structs (debug/release/wasm)')
