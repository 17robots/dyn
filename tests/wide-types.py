#!/usr/bin/env python3
"""i128, u128, and f16 negative diagnostics and cross-target codegen."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

with tempfile.TemporaryDirectory(prefix='dyn-wide-') as temporary:
    tmp = Path(temporary)

    bad_cases = [
        ('check', 'fn main() {\n  x: u128 = 0x100000000000000000000000000000000\n  _ = x\n}\n', [], 'exceeds u128'),
        ('check', 'fn main() {\n  x: i128 = 170141183460469231731687303715884105728\n  _ = x\n}\n', [], 'i128'),
        ('check', 'fn main() {\n  x: u128 = -1\n  _ = x\n}\n', [], 'u128'),
        ('build', 'fn main() {\n  x: f16 = 1.5\n  _ = x\n}\n', ['--no-link', '--no-float', '--output', str(tmp / 'nf.o')], 'float'),
    ]
    for idx, (cmd, src, extra, expected_msg) in enumerate(bad_cases):
        mod = tmp / f'bad_{idx}'
        mod.mkdir()
        (mod / 'main.dyn').write_text(src)
        res = subprocess.run([DYN, cmd, *extra, str(mod)], env=ENV, capture_output=True, text=True, timeout=60)
        assert res.returncode != 0 and expected_msg in res.stderr.lower(), (idx, expected_msg, res.stderr)

    cross = tmp / 'cross'
    cross.mkdir()
    (cross / 'main.dyn').write_text(
        'const BIG: u128 = 0x123456789abcdef0fedcba9876543210\n'
        'const NEG: i128 = -170141183460469231731687303715884105727\n'
        'const HALF: f16 = 1.5\n'
        'fn mix(a: u128, b: i128, h: f16) u128 {\n'
        '  c := (a + 1) * 3 - (a / 7) + (a % 5)\n'
        '  d := #cast(u128, b + 42)\n'
        '  f := #cast(f64, h * 2.0 + 0.5)\n'
        '  return (c ^ d) + #cast(u128, f)\n'
        '}\n'
        'fn main() {\n'
        '  r := mix(BIG, NEG, HALF)\n'
        '  if r == 0 {\n'
        '    #panic("unexpected zero")\n'
        '  }\n'
        '}\n'
    )
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'aarch64-macos', 'x86_64-windows', 'wasm32-wasi'):
        out = tmp / f'wide_{target}.o'
        res = subprocess.run(
            [DYN, 'build', '--no-link', '--target', target, '--output', str(out), str(cross)],
            env=ENV, capture_output=True, text=True, timeout=60,
        )
        assert res.returncode == 0, (target, res.stderr)

    wasmtime = shutil.which('wasmtime')
    if wasmtime:
        wasm_bin = tmp / 'wide.wasm'
        res = subprocess.run(
            [DYN, 'build', '--target', 'wasm32-wasi', '--output', str(wasm_bin), str(cross)],
            env=ENV, capture_output=True, text=True, timeout=60,
        )
        assert res.returncode == 0, ('wasm32-wasi link', res.stderr)
        run = subprocess.run([wasmtime, str(wasm_bin)], capture_output=True, text=True, timeout=60)
        assert run.returncode == 0, ('wasmtime run', run.stderr)

print('PASS wide-types: diagnostics and cross-target emission')
