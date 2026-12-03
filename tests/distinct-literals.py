#!/usr/bin/env python3
"""Literals take distinct number types (rules.md rule 8) in debug, release and
on WebAssembly, and vet reports a #cast of a literal to the distinct type its
slot already has."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}
EXPECTED = (ROOT / 'tests/distinct-literals/expected.txt').read_text()
WASI = ("const {WASI}=require('node:wasi');const fs=require('node:fs');"
        "const w=new WASI({version:'preview1',args:[]});"
        "WebAssembly.instantiate(fs.readFileSync(process.argv[1]),w.getImportObject())"
        ".then(({instance})=>w.start(instance));")
VET = '''distinct type Cents = i64

fn take(c: Cents) Cents {
  return c + #cast(Cents, 1)
}

fn main() {
  a: Cents = #cast(Cents, 0)
  b := take(#cast(Cents, 7))
  both := #cast(Cents, 1) + #cast(Cents, 2)
  plain: i64 = 3
  kept: Cents = #cast(Cents, plain)
  _ = a + b + both + kept
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-distinct-literals-') as temporary:
    root = Path(temporary)
    for name, flags, runner in (('debug', ['--debug'], []), ('release', ['--release'], []),
                                ('wasi.wasm', ['--target', 'wasm32-wasi'], ['node', '--no-warnings', '-e', WASI])):
        program = root / name
        subprocess.run([DYN, 'build', str(ROOT / 'tests/distinct-literals'), *flags, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=120, env=ENV)
        if runner and not shutil.which(runner[0]):
            continue
        result = subprocess.run([*runner, str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == EXPECTED, (name, result.stdout, result.stderr)
    vet = root / 'vet'
    vet.mkdir()
    (vet / 'main.dyn').write_text(VET)
    result = subprocess.run([DYN, 'vet', str(vet)], capture_output=True, text=True, timeout=60, env=ENV)
    lines = [line for line in result.stderr.splitlines() if 'cast is implicit here' in line]
    reported = sorted(int(line.split(':')[1]) for line in lines)
    # Lines 4, 8 and 9 hold a literal cast in a Cents slot. Line 10 casts both
    # operands (dropping both would make the sum i32) and line 12 casts a value.
    assert reported == [4, 8, 9], (reported, result.stderr)
print('PASS distinct literals: initializers, assignment, arguments, returns, fields, comparisons, '
      'arithmetic, case arms (debug/release/wasm) and vet')
