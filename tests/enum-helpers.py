#!/usr/bin/env python3
"""core/enums (from_int, name, all) and zero-result division, native and Wasm."""
import os
import shutil
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
WASI = r'''
const {WASI}=require('node:wasi'),fs=require('fs');
(async()=>{const wasi=new WASI({version:'preview1',args:['test'],returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})().catch(e=>{console.error(e);process.exit(1)});
'''
with tempfile.TemporaryDirectory(prefix='dyn-enum-helpers-') as temporary:
    for name, flags, emulator in (('debug', ['--debug'], []), ('release', ['--release'], []),
                                  ('arm', ['--target', 'aarch64-linux', '--release'], ['qemu-aarch64']),
                                  ('wasi.wasm', ['--target', 'wasm32-wasi', '--release'], ['node', '--no-warnings', '-e', WASI])):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(ROOT / 'tests/enum-helpers'), *flags, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=120)
        if not emulator or shutil.which(emulator[0]):
            subprocess.run([*emulator, str(program)], check=True, timeout=30)
    # An enum with payloads has no list of variants: a compile error that names it.
    bad = Path(temporary) / 'bad'
    bad.mkdir()
    (bad / 'main.dyn').write_text('use "core/enums"\nenum Shape { Dot, Circle(f64) }\n'
                                  'fn main() {\n  for s in enums.all<Shape>() {\n    _ = s\n  }\n}\n')
    result = subprocess.run([DYN, 'check', str(bad)], capture_output=True, text=True, timeout=120)
    assert result.returncode != 0 and 'enum without payloads' in result.stdout + result.stderr and 'Shape' in result.stdout + result.stderr, result
print('PASS enums: from_int, name and all; or_zero division (debug/release/arm/wasi)')
