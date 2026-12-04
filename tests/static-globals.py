#!/usr/bin/env python3
"""Mutable globals with constant initializers start in the data section.

A boot loader reads such data before any code runs (Limine requests), so the
bytes must be in the image, not filled in by initializer code from main. Each
ELF target's object holds the initial bytes in .data (debug and release),
address-valued initializers carry relocations, globals whose initializer
calls a function still run initializer code, and the hosted program sees and
can change the values. Mach-O (__DATA,__data) and COFF (.data) objects hold
the same bytes and relocations, so every platform behaves alike; those are
inspected, not run."""
import os
import re
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

SOURCE = '''use "std/console"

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
  console.println("{} {} {} {} {}", small, table[1], request.revision, request.id[3], computed)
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
            # Skip optional ELF visibility token (e.g. .hidden) before the name.
            idx = -4 if len(parts) >= 4 and parts[-2] in ('.hidden', '.protected', '.internal') else -3
            return parts[idx], int(parts[0], 16)
    raise SystemExit(f'{name} not in {obj}')


def data_bytes(obj):
    out = run('llvm-objcopy', '-O', 'binary', '--only-section=.data', obj, str(obj) + '.data')
    return Path(str(obj) + '.data').read_bytes()


def object_data(path, section_name):
    """Mach-O or COFF: the data section's bytes, each symbol's (section, offset
    in it) and the symbols the data section's relocations name."""
    headers = []
    for line in run('llvm-objdump', '-h', path).splitlines():
        parts = line.split()
        if len(parts) >= 4 and parts[0].isdigit():
            headers.append((parts[1], int(parts[3], 16)))
    symbols = {}
    for line in run('llvm-objdump', '-t', path).splitlines():
        coff = re.match(r'^\[\s*\d+\]\(sec\s+(-?\d+)\).*\s0x([0-9a-f]+) (\S+)$', line)
        macho = re.match(r'^([0-9a-f]+) .* (?:__\w+,)?(?!\.hidden\b)(\S+)(?: \.hidden)? _?(\S+)$', line)
        if coff:
            number = int(coff.group(1))
            section = headers[number - 1][0] if number > 0 else '*UND*'
            symbols[coff.group(3)] = (section, int(coff.group(2), 16))
        elif macho:
            section = macho.group(2)
            base = next((address for name, address in headers if name == section), 0)
            symbols[macho.group(3)] = (section, int(macho.group(1), 16) - base)
    dumped = Path(str(path) + '.data')
    flag = f'__DATA,{section_name}' if section_name.startswith('__') else section_name
    run('llvm-objcopy', f'--dump-section={flag}={dumped}', path, str(path) + '.copy')
    text = run('llvm-objdump', '-r', path)
    relocations = text.split(f'RELOCATION RECORDS FOR [{section_name}]:')
    names = relocations[1].split('RELOCATION RECORDS')[0].split() if len(relocations) > 1 else []
    return dumped.read_bytes(), headers, symbols, names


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
        for target, section_name in (('x86_64-macos', '__data'), ('aarch64-macos', '__data'),
                                     ('x86_64-windows', '.data'), ('aarch64-windows', '.data')):
            obj = work / f'{target}-{tag}'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--emit-object', '--no-link',
                '--output', obj, *mode)
            path = Path(str(obj) + '.o')
            data, sections, symbols, relocations = object_data(path, section_name)
            for name, expected in (('small', struct.pack('<Q', 0x1234567887654321)),
                                   ('table', struct.pack('<4I', 11, 22, 33, 44)),
                                   ('request', struct.pack('<4QQ', 0xc7b1dd30df4c8b88, 0x0a82e883a194f07b,
                                                           0x48dcf1cb8ad2b852, 0x63984e959a98244b, 3))):
                section, offset = symbols[name]
                assert section == section_name, (target, tag, name, section)
                assert data[offset:offset + len(expected)] == expected, (target, tag, name, data[offset:offset + 48].hex())
            assert symbols['computed'][0] != section_name, (target, tag, 'computed', symbols['computed'])
            assert any(name.lstrip('_') == 'small' for name in relocations), (target, tag, relocations)
        for target in ('x86_64-windows', 'aarch64-macos'):
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--output', work / f'{target}-{tag}-exe',
                *mode)
print('PASS constant-initialized globals start in the data section on six ELF, two Mach-O and two COFF targets; '
      'computed ones keep initializer code')
