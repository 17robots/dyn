#!/usr/bin/env python3
"""Packed bitfield negative diagnostics and cross-target codegen."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

with tempfile.TemporaryDirectory(prefix='dyn-bitfields-') as temporary:
    tmp = Path(temporary)

    bad_cases = [
        ('struct S { a: u8 : 4 }\nfn main() {}\n', 'bitfields are only allowed in packed structs'),
        ('packed union U { a: u8 : 4 }\nfn main() {}\n', 'bitfields are only allowed in packed structs'),
        ('packed struct S { a: f32 : 4 }\nfn main() {}\n', 'bitfield type must be bool, an integer, or a plain enum'),
        ('packed struct S { a: bool : 2 }\nfn main() {}\n', 'bitfield width must be between 1 and the bit width'),
        ('packed struct S { a: u8 : 0 }\nfn main() {}\n', 'bitfield width must be between 1 and the bit width'),
        ('packed struct S { a: u8 : 9 }\nfn main() {}\n', 'bitfield width must be between 1 and the bit width'),
        ('packed struct S { a: u8 : 4 }\nfn main() {\n  s := S{a: 1}\n  _ = &s.a\n}\n', 'cannot take address of a bitfield'),
        ('packed struct S { a: u8 : 4 }\nfn main() {\n  _ = #offsetof(S, a)\n}\n', '#offsetof cannot be used on a bitfield'),
    ]
    for idx, (src, expected_msg) in enumerate(bad_cases):
        mod = tmp / f'bad_{idx}'
        mod.mkdir()
        (mod / 'main.dyn').write_text(src)
        res = subprocess.run([DYN, 'check', str(mod)], env=ENV, capture_output=True, text=True, timeout=60)
        assert res.returncode != 0 and expected_msg in res.stderr, (idx, expected_msg, res.stderr)

    cross = tmp / 'cross'
    cross.mkdir()
    (cross / 'main.dyn').write_text(
        'packed struct Reg { en: bool : 1, mode: u8 : 3, val: i16 : 12, wide: u64 : 40 }\n'
        'const INIT := Reg{en: true, mode: 5, val: -17, wide: 0x123456}\n'
        'fn main() {\n'
        '  r := INIT\n'
        '  r.mode += 1\n'
        '  r.val = -3\n'
        '  _ = r.wide\n'
        '}\n'
    )
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'aarch64-macos', 'x86_64-windows', 'wasm32-wasi'):
        out = tmp / f'bf_{target}.o'
        res = subprocess.run(
            [DYN, 'build', '--no-link', '--target', target, '--output', str(out), str(cross)],
            env=ENV, capture_output=True, text=True, timeout=60,
        )
        assert res.returncode == 0, (target, res.stderr)

print('PASS bitfields: diagnostics and cross-target emission')
