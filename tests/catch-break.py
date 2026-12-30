#!/usr/bin/env python3
"""Verify `break value` stays rejected while `yield`, expression `if`/`case`,
`catch fallback`, braceless `catch` control-flow, exiting/yielding `catch err { ... }`,
and paren-free `T!A | B` work in debug, release and WebAssembly."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

PROGRAM = '''use "std/console"
use "core/parse"

enum E1 { One }
enum E2 { Two }

fn combined(x: i32) i32!E1 | E2 {
  if x == 1 { fail E1.One }
  if x == 2 { fail E2.Two }
  return x * 10
}

fn void_union(x: i32) !E1 | E2 {
  if x == 1 { fail E1.One }
}

fn parse_or_zero(text: str) i32 {
  return parse.value(text) catch err {
    console.eprintln("bad number {}: {}", text, err)
    yield 0
  }
}

fn main() {
  a: i32 = parse.value("42") catch 0
  b := parse_or_zero("x")
  sum: i32 = 0
  outer: for i: i32 in 0..4 {
    v := combined(i) catch err {
      case err {
        E1.One => continue
        E2.Two => break outer
      }
    }
    sum += v
  }
  c := if a > 0 { 1 } else { 2 }
  d := case c {
    1 => 10
    _ => { yield 20 }
  }
  void_union(1) catch {}
  console.println("{} {} {} {}", a, b, sum, d)
}
'''

NEGATIVES = [
    ('break_value', 'use "core/parse"\nfn main() {\n  x := parse.value<i32>("x") catch { break 0 }\n  _ = x\n}\n', '`break value` was removed'),
    ('if_expr_no_else', 'fn main() {\n  x := if true { 1 }\n  _ = x\n}\n', 'expression `if` requires an `else` branch'),
    ('yield_outside', 'fn main() {\n  yield 1\n}\n', '`yield` can only be used inside'),
    ('yield_local_escape', 'fn main() {\n  p := if true { a := 1\n  yield &a } else { b := 2\n  yield &b }\n  _ = p\n}\n', 'local to this block'),
]

WASI = ("const {WASI}=require('node:wasi');const fs=require('node:fs');"
        "const w=new WASI({version:'preview1',args:[]});"
        "WebAssembly.instantiate(fs.readFileSync(process.argv[1]),w.getImportObject())"
        ".then(({instance})=>w.start(instance));")

with tempfile.TemporaryDirectory(prefix='dyn-catch-break-') as temporary:
    root = Path(temporary)
    proj = root / 'app'
    proj.mkdir()
    (proj / 'main.dyn').write_text(PROGRAM)
    for name, flags, runner in (('debug', ['--debug'], []), ('release', ['--release'], []),
                                ('wasi.wasm', ['--target', 'wasm32-wasi'], ['node', '--no-warnings', '-e', WASI])):
        program = root / name
        subprocess.run([DYN, 'build', str(proj), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=120, env=ENV)
        if runner and not shutil.which(runner[0]):
            continue
        result = subprocess.run([*runner, str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == '42 0 0 10\n', (name, result.stdout, result.stderr)
        assert result.stderr.startswith('bad number x: '), (name, result.stderr)

    for name, code, needle in NEGATIVES:
        d = root / name
        d.mkdir()
        (d / 'main.dyn').write_text(code)
        r = subprocess.run([DYN, 'check', str(d)], capture_output=True, text=True, timeout=60, env=ENV)
        assert r.returncode != 0 and needle in (r.stderr + r.stdout), (name, r.returncode, r.stderr, r.stdout)

print('PASS catch/yield: fallback, yielding catch, expr if/case, paren-free T!A | B, break value rejected')
