#!/usr/bin/env python3
"""128-bit lanes: scalar oracle, per-lane wrap, float arithmetic, core/simd load/store, and native SIMD."""
import os
import platform
from pathlib import Path
import shutil
import subprocess
import tempfile
import private_display  # hides the desktop display; see tests/private_display.py

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
source = [
    'use simd "core/simd"',
    'fn check(ok: bool) { if !ok { #panic("SIMD lanes") } }',
    'fn vec_add_loop(a: []const u32, b: []const u32, out: []u32) {',
    '  for i in 0..out.len { out[i] = #wrapping(a[i] + b[i]) }',
    '}',
    'fn main() {',
    '  la: [32]u32',
    '  lb: [32]u32',
    '  lo: [32]u32',
    '  for i in 0..32 {\n    la[i] = #cast(u32, i + 1)\n    lb[i] = #cast(u32, i + 2)\n  }',
    '  vec_add_loop(la[..], lb[..], lo[..])',
    '  for i in 0..32 { check(lo[i] == #cast(u32, 2 * i + 3)) }',
]
for t, n in [('u8',16), ('i8',16), ('u16',8), ('i16',8), ('u32',4), ('i32',4), ('u64',2), ('i64',2), ('f32',4), ('f64',2)]:
    vtype = f'{t}x{n}'
    source.append(f'if true {{\n  a: {vtype}\n  b: {vtype}')
    source.append(f'  for i in 0..{n} {{\n    a[i] = #cast({t}, i + 1)\n    b[i] = #cast({t}, i + 2)\n  }}')
    source.append(f'  check(#typeof({vtype}).size == 16 && #typeof({vtype}).alignment == 16)')
    for operation, symbol in [('add','+'), ('sub','-'), ('mul','*')]+([('div','/')] if t[0]=='f' else [('and','&'), ('or','|'), ('xor','^')]):
        oracle = f'a[i] {symbol} b[i]'
        if operation in ('and','or','xor'):
            oracle = f'({oracle})'
        elif t[0]!='f':
            oracle = f'#wrapping({oracle})'  # lanes wrap, and so does the scalar oracle
        source.append(f'  {operation} := a {symbol} b\n  for i in 0..{n} {{ check({operation}[i] == {oracle}) }}')
    if vtype in ('u8x16', 'u32x4', 'i32x4', 'f32x4', 'f64x2'):
        source.append(f'  src_arr: [{n}]{t}\n  for i in 0..{n} {{ src_arr[i] = a[i] }}')
        source.append(f'  copy := simd.load_{vtype}(src_arr[..])\n  destination: [{n+2}]{t}\n  simd.store_{vtype}(destination[1..], copy)\n  check(destination[0] == 0 && destination[{n+1}] == 0)\n  for i in 0..{n} {{ check(destination[i+1] == a[i]) }}')
    if t[0]!='f':
        max_value = (1 << int(t[1:]))-1 if t[0]=='u' else (1 << (int(t[1:])-1))-1
        source.append(f'  maximum := #cast({vtype}, #cast({t}, {max_value}))\n  one := #cast({vtype}, #cast({t}, 1))\n  overflow := maximum + one\n  product := maximum * maximum\n  for i in 0..{n} {{ check(overflow[i] == #wrapping(maximum[i] + one[i]) && product[i] == #wrapping(maximum[i] * maximum[i])) }}')
    source.append('}')
source.append('}')
with tempfile.TemporaryDirectory(prefix='dyn-simd-lanes-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text('\n'.join(source))
    for mode in ('--debug', '--release'):
        command = [DYN, 'build', str(work), mode, '--no-cache', '--quiet', '--output', str(work / 'program')]
        if mode == '--release':
            command += ['--opt-level', '3', '--opt-remarks']
        built = subprocess.run(command, capture_output=True, text=True, timeout=300)
        assert built.returncode == 0, built.stderr
        subprocess.run([str(work / 'program')], check=True, timeout=30)
        if mode == '--release' and platform.machine().lower() in ('x86_64', 'amd64', 'aarch64', 'arm64'):
            assert 'vectorized' in built.stderr, built.stderr
    for target in ('aarch64-linux', 'riscv64-linux', 'x86_64-macos', 'aarch64-macos', 'x86_64-windows', 'aarch64-windows', 'wasm32-wasi'):
        output = work / target
        subprocess.run([DYN, 'build', str(work), '--release', '--opt-level', '3', '--target', target, '--quiet', '--output', str(output)], check=True, timeout=300)
        emulator = {'aarch64-linux': 'qemu-aarch64', 'riscv64-linux': 'qemu-riscv64', 'x86_64-windows': 'wine'}.get(target)
        if emulator and shutil.which(emulator):
            subprocess.run([emulator, str(output)], check=True, timeout=60)
    # Short loads/stores must fail in debug and release before writing anything.
    for operation in ('load', 'store'):
        body = '_ = simd.load_u32x4(buffer[..])' if operation == 'load' else 'simd.store_u32x4(buffer[..], #cast(u32x4, 1))'
        (work / 'main.dyn').write_text('use simd "core/simd"\nfn main() {\n buffer: [3]u32\n '+body+'\n}')
        for mode in ('--debug', '--release'):
            subprocess.run([DYN, 'build', str(work), mode, '--quiet', '--output', str(work / 'program')], check=True, timeout=300)
            ran = subprocess.run([str(work / 'program')], capture_output=True, text=True, timeout=30)
            assert ran.returncode != 0 and 'fewer than 4 lanes' in ran.stderr, ran.stderr
print('PASS SIMD lanes: 10 128-bit lane types, arithmetic, wrap, load/store bounds, native vectorization and cross-targets')
