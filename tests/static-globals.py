#!/usr/bin/env python3
"""Mutable globals with constant initializers start in ELF .data.

A boot loader reads such data before any code runs (Limine requests), so the
bytes must be in the image, not filled in by initializer code from main. Each
ELF target's object holds the initial bytes in .data (debug and release),
address-valued initializers carry relocations, globals whose initializer
calls a function still run initializer code, and the hosted program sees and
can change the values. COFF and Mach-O objects still build."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

SOURCE = '''use "heap/io"

pub struct Request {
  id: [4]u64,
  revision: u64,
  response: usize,
}

pub request: Request = Request{ id: [0xc7b1dd30df4c8b88, 0x0a82e883a194f07b, 0x48dcf1cb8ad2b852, 0x63984e959a98244b], revision: 3, response: 0 }
pub small: u64 = 0x1234567887654321
pub table: [4]u32 = [11, 22, 33, 44]
pub self_pointer: *u64 = &small
pub computed: u64 = twice(21)

fn twice(x: u64) u64 {
  return x * 2
}

fn main() {
  small += 1
  table[1] = 99
  self_pointer.* += 1
  io.println("{} {} {} {} {}", small, table[1], request.revision, request.id[3], computed)
}
'''
EXPECTED = '1311768467139281699 99 3 7176572410665641035 42\n'


def run(*command, check=True):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=180)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result.stdout


def section_of(obj, name):
    """(section name, value) of a defined symbol, from llvm-objdump -t."""
    for line in run('llvm-objdump', '-t', obj).splitlines():
        parts = line.split()
        if parts and parts[-1] == name:
            return parts[-3] if parts[-3] != '*ABS*' else parts[-3], int(parts[0], 16)
    raise SystemExit(f'{name} not in {obj}')


def data_bytes(obj):
    out = run('llvm-objcopy', '-O', 'binary', '--only-section=.data', obj, str(obj) + '.data')
    return Path(str(obj) + '.data').read_bytes()


with tempfile.TemporaryDirectory(prefix='dyn-static-globals-') as temporary:
    work = Path(temporary)
    app = work / 'app'
    app.mkdir()
    (app / 'main.dyn').write_text(SOURCE)
    for mode in ([], ['--release']):
        tag = 'release' if mode else 'debug'
        exe = work / f'host-{tag}'
        run(DYN, 'build', app, '--quiet', '--no-cache', '--output', exe, *mode)
        assert run(exe) == EXPECTED, run(exe)
        for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'riscv64-none', 'riscv32-none', 'thumbv7em-none'):
            obj = work / f'{target}-{tag}'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--emit-object', '--no-link',
                '--output', obj, *mode)
            path = Path(str(obj) + '.o')
            data = data_bytes(path)
            for name, expected in (('small', struct.pack('<Q', 0x1234567887654321)),
                                   ('table', struct.pack('<4I', 11, 22, 33, 44)),
                                   ('request', struct.pack('<4QQ', 0xc7b1dd30df4c8b88, 0x0a82e883a194f07b,
                                                           0x48dcf1cb8ad2b852, 0x63984e959a98244b, 3))):
                section, offset = section_of(path, name)
                assert section == '.data', (target, tag, name, section)
                assert data[offset:offset + len(expected)] == expected, (target, tag, name, data[offset:offset + 48].hex())
            section, _ = section_of(path, 'computed')
            assert section == '.bss', (target, tag, 'computed', section)
            relocations = run('readelf', '-rW', path).split("Relocation section '.rela.data'")
            assert len(relocations) == 2 and 'small' in relocations[1].split('Relocation section')[0], (target, tag)
    for target in ('x86_64-windows', 'aarch64-macos'):
        run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--output', work / target)
print('PASS constant-initialized globals start in .data on six ELF targets; computed ones keep initializer code')
