#!/usr/bin/env python3
"""#typeof member lists are static data on every backend.

The fields, variants and arguments of #typeof(T) are slices of compile-time
arrays. They were built on the stack of the function that evaluated
#typeof once the array passed 512 bytes (17 members of 32 bytes), so a
TypeInfo returned from that function read a dead frame in debug builds, and
every use cost a stack frame and a store per member: enums.count<E> of a
115-variant enum was 8 KB of code. Each array literal that a read-only slice
takes is now read-only data whatever its size, and equal images share one
copy, so the two #typeof(Big) below keep one array.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT/'build/dyn-release')).resolve())
VARIANTS = 120
MEMBER = 32  # TypeMember: name (16 bytes), type_id, value

SOURCE = '''use "std/console"
use "core/enums"
enum Big { ''' + ', '.join(f'V{i}' for i in range(VARIANTS)) + ''' }
struct Wide { ''' + ', '.join(f'f{i}: u8' for i in range(40)) + ''' }
fn info() TypeInfo {
  return #typeof(Big)
}
fn wide() TypeInfo {
  return #typeof(Wide)
}
fn clobber(n: u64) u64 {
  buf: [1024]u64
  for i in 0..1024 {
    buf[i] = n + #cast(u64, i)
  }
  return buf[n % 1024]
}
fn main() {
  t := info()
  w := wide()
  _ = clobber(7)
  bad: usize = 0
  for v, i in t.variants {
    if v.value != #cast(u64, i) || v.name.len < 2 || v.name[0] != 'V' { bad += 1 }
  }
  for f, i in w.fields {
    if f.value != #cast(u64, i) || f.name.len < 2 || f.name[0] != 'f' { bad += 1 }
  }
  console.println("{} {} {} {}", t.variants.len, w.fields.len, enums.count<Big>(), bad)
}
'''
EXPECTED = f'{VARIANTS} 40 {VARIANTS} 0\n'

WASI = r'''
const {WASI}=require('node:wasi'),fs=require('fs');
(async()=>{const wasi=new WASI({version:'preview1',args:['t'],returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})().catch(e=>{console.error(e);process.exit(1)});
'''


def build(source, output, *flags):
    result = subprocess.run([DYN, 'build', str(source), '--no-cache', '--quiet', '--output', str(output), *flags],
                            capture_output=True, text=True, timeout=180, env=dict(os.environ, DYN_SDK=str(ROOT)))
    assert result.returncode == 0, result.stdout + result.stderr


def section_size(binary, name):
    result = subprocess.run(['size', '-A', str(binary)], capture_output=True, text=True, check=True)
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] == name:
            return int(parts[1])
    return 0


def symbol_sizes(binary):
    result = subprocess.run(['nm', '-S', str(binary)], capture_output=True, text=True, check=True)
    sizes = {}
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) == 4:
            sizes[parts[3]] = sizes.get(parts[3], 0) + int(parts[1], 16)
    return sizes


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-reflection-static-') as directory:
        work = Path(directory)
        source = work/'project'
        source.mkdir()
        (source/'main.dyn').write_text(SOURCE)
        for mode in ('--debug', '--release'):
            binary = work/f'native{mode}'
            build(source, binary, mode)
            output = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30).stdout
            assert output == EXPECTED, (mode, output)
            if mode == '--release' and shutil.which('nm') and shutil.which('size'):
                symbols = symbol_sizes(binary)
                count = symbols.get('core.enums.count.Big', 0)
                assert 0 < count < 256, f'enums.count<Big> is {count} bytes of code'
                assert '__dyn_backend_initialize' not in symbols, symbols.get('__dyn_backend_initialize')
                # Member names are relocated pointers: the arrays are RELRO data.
                # One variant array, not one per #typeof, plus the struct's fields.
                relro = section_size(binary, '.data.rel.ro')
                assert VARIANTS * MEMBER <= relro < 2 * VARIANTS * MEMBER, f'.data.rel.ro is {relro} bytes'
        targets = []
        if shutil.which('node'):
            targets.append('wasm32-wasi')
        for mode in ('--debug', '--release'):
            for target in targets:
                module = work/f'program{mode}.wasm'
                build(source, module, '--target', target, mode)
                result = subprocess.run(['node', '--no-warnings', '-e', WASI, str(module)], capture_output=True,
                                        text=True, timeout=60)
                assert result.returncode == 0 and result.stdout == EXPECTED, (target, mode, result.stdout, result.stderr)
            for target, runner in (('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')):
                if not shutil.which(runner):
                    continue
                binary = work/f'{target}{mode}'
                build(source, binary, '--target', target, mode)
                output = subprocess.run([runner, str(binary)], capture_output=True, text=True, timeout=60).stdout
                assert output == EXPECTED, (target, mode, output)
    print('PASS #typeof member lists: static on native and Wasm, returned TypeInfo stays valid, one copy per image')


if __name__ == '__main__':
    main()
