#!/usr/bin/env python3
"""== and != on plain-value structs compare field by field, nested structs,
enums, bools and pointers included, on every backend."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

enum Dir { Up, Right, Down, Left }
struct Point { x: i32, y: i32 }
struct Walker { at: Point, facing: Dir, done: bool, home: *const Point }
struct Wide { low: u8, high: u64 }
struct Empty {}

fn main() {
  a := Point{ x: 1, y: -2 }
  b := Point{ x: 1, y: -2 }
  points: [_]Point = [a, Point{ x: 3, y: 4 }]
  console.println("{} {} {} {}", a == b, a != b, points[1] == (Point{ x: 3, y: 4 }), points[0] != points[1])
  home := Point{}
  first := Walker{ at: a, facing: .Up, home: &home }
  second := Walker{ at: b, facing: .Up, home: &home }
  console.println("{}", first == second)
  second.facing = .Left
  console.println("{} {}", first == second, first.at == second.at)
  second.facing = .Up
  other := Point{}
  second.home = &other
  console.println("{}", first == second)
  pointer := &points[1]
  console.println("{}", pointer.* == points[1])
  wide := Wide{ low: 1, high: 1 << 40 }
  console.println("{} {}", wide == (Wide{ low: 1, high: 1 << 40 }), wide == (Wide{ low: 1 }))
  console.println("{}", Empty{} == Empty{})
}
'''
EXPECTED = 'true false true true\ntrue\nfalse true\nfalse\ntrue\ntrue false\ntrue\n'
WASI = r'''
const {WASI}=require('node:wasi'),fs=require('fs');
(async()=>{const wasi=new WASI({version:'preview1',args:['test'],returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})().catch(e=>{console.error(e);process.exit(1)});
'''
with tempfile.TemporaryDirectory(prefix='dyn-struct-equality-') as temporary:
    work = Path(temporary)
    (work / 'app').mkdir()
    (work / 'app' / 'main.dyn').write_text(SOURCE)
    for name, flags, env, emulator in (
            ('release', ['--release'], {}, []), ('tree', ['--release'], {'DYN_NO_SSA': '1'}, []),
            ('arm', ['--target', 'aarch64-linux', '--release'], {}, ['qemu-aarch64']),
            ('wasi.wasm', ['--target', 'wasm32-wasi'], {}, ['node', '--no-warnings', '-e', WASI])):
        program = work / name
        subprocess.run([DYN, 'build', str(work / 'app'), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=180, env={**os.environ, **env})
        if emulator and not shutil.which(emulator[0]):
            continue
        result = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == EXPECTED, (name, result)
print('PASS struct equality: field-by-field == and != on every backend')
