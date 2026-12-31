#!/usr/bin/env python3
"""Untagged unions and align(N) declarations: positive, negative, vet --raw, and cross-target emission."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

with tempfile.TemporaryDirectory(prefix='dyn-unions-') as temporary:
    tmp = Path(temporary)

    # 1. Negative diagnostics
    bad_cases = [
        ('#file(raw)\nunion U { a: u32 = 1 }\nfn main() {}\n', 'union fields cannot have default values'),
        ('#file(raw)\nunion U { a: u32, b: f32 }\nfn main() {\n  u := U{a: 1, b: 2.0}\n  _ = u\n}\n',
         'union literal can initialize at most one field'),
        ('align(0) struct S { x: u32 }\nfn main() {}\n', 'power of two'),
        ('align(3) struct S { x: u32 }\nfn main() {}\n', 'power of two'),
        ('align(131072) struct S { x: u32 }\nfn main() {}\n', 'power of two'),
        ('align(64) enum E { A, B }\nfn main() {}\n', 'align(N) applies only'),
    ]
    for idx, (src, expected_msg) in enumerate(bad_cases):
        mod = tmp / f'bad_{idx}'
        mod.mkdir()
        (mod / 'main.dyn').write_text(src)
        res = subprocess.run([DYN, 'check', str(mod)], env=ENV, capture_output=True, text=True, timeout=60)
        assert res.returncode != 0 and expected_msg in res.stderr, (idx, expected_msg, res.stderr)

    # 2. vet --raw reports untagged union field access
    vet_mod = tmp / 'vet_union'
    vet_mod.mkdir()
    (vet_mod / 'main.dyn').write_text(
        '#file(raw)\nunion Bits { f: f32, u: u32 }\n'
        'fn main() {\n'
        '  b := Bits{f: 1.0}\n'
        '  _ = b.u\n'
        '}\n'
    )
    vet = subprocess.run([DYN, 'vet', '--raw', str(vet_mod)], env=ENV, capture_output=True, text=True, timeout=60)
    assert 'raw: untagged union field access' in vet.stderr, vet.stderr

    # 3. Cross-target object emission (ELF x86_64/aarch64/riscv64, Mach-O aarch64, COFF x86_64, Wasm32)
    cross_mod = tmp / 'cross'
    cross_mod.mkdir()
    (cross_mod / 'main.dyn').write_text(
        '#file(raw)\n'
        'align(64) struct Cache { v: u64 }\n'
        'align(64) union Mix { f: f64, u: u64, b: [8]u8 }\n'
        'align(64) g_val: u64 = 7\n'
        'align(64) fn helper(m: Mix) u64 { return m.u + g_val }\n'
        'fn main() {\n'
        '  c := Cache{v: 1}\n'
        '  m := Mix{f: 1.0}\n'
        '  _ = c.v + helper(m)\n'
        '}\n'
    )
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'aarch64-macos', 'x86_64-windows', 'wasm32-wasi'):
        out = tmp / f'out_{target}.o'
        res = subprocess.run(
            [DYN, 'build', '--no-link', '--target', target, '--output', str(out), str(cross_mod)],
            env=ENV, capture_output=True, text=True, timeout=60,
        )
        assert res.returncode == 0, (target, res.stderr)

print('PASS unions: untagged unions, align(N), diagnostics, vet --raw, and cross-target emission')
