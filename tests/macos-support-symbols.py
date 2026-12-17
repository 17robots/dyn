#!/usr/bin/env python3
"""The runtime support object imports core/sync/atomic, so it carries a copy
of that module's symbols. A program that imports the module defines them
too. On ELF and COFF the support object's copy is weak and the program's
wins. Apple's ld does not drop a weak copy that shares a section with strong
symbols, so a macOS program built with the system linker (DYN_LINKER=external,
with Apple's ld standing in for ld64.lld, as DNA does) failed with duplicate core.sync.atomic symbols in preview 51.
The macOS support objects now keep those symbols private.

Every host checks the macOS support objects' symbol tables. A macOS host also
links and runs such a program with the system linker."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / ('dyn-release.exe' if os.name == 'nt' else 'dyn-release'))).resolve())

N_EXT = 0x01
N_TYPE = 0x0e
N_SECT = 0x0e
LC_SYMTAB = 0x2


def defined_symbols(path):
    """(name, external) for each symbol a 64-bit Mach-O object defines."""
    data = path.read_bytes()
    magic, _, _, _, commands, _, _, _ = struct.unpack_from('<IiiIIIII', data, 0)
    assert magic == 0xfeedfacf, (path, 'not a 64-bit Mach-O object')
    at = 32
    for _ in range(commands):
        command, size = struct.unpack_from('<II', data, at)
        if command == LC_SYMTAB:
            symbol_at, count, string_at, _ = struct.unpack_from('<IIII', data, at + 8)
            for i in range(count):
                name_at, kind, _, _, _ = struct.unpack_from('<IBBHQ', data, symbol_at + 16 * i)
                if kind & N_TYPE != N_SECT:
                    continue
                end = data.index(b'\0', string_at + name_at)
                yield data[string_at + name_at:end].decode(), bool(kind & N_EXT)
            return
        at += size
    raise AssertionError((path, 'no symbol table'))


checked = 0
for name in ('dynrt_macos_support.o', 'dynrt_macos_x64_support.o'):
    path = BUILD / name
    if not path.exists():
        continue
    symbols = list(defined_symbols(path))
    imported = [symbol for symbol, external in symbols if '.' in symbol]
    assert any(symbol == '_core.sync.atomic.load_u32' for symbol in imported), (name, 'expected the atomic module copy')
    leaked = [symbol for symbol, external in symbols if external and '.' in symbol]
    assert not leaked, (name, 'imported module symbols must be private', leaked[:5])
    checked += 1

PROGRAM = '''use "std/console"
use "core/sync/atomic"

fn main() {
  cell := atomic.atomic_u32(0)
  atomic.store_u32(&cell, 7, atomic.Relaxed)
  console.println("loaded {}", atomic.load_u32(&cell, atomic.Relaxed))
}
'''

linked = False
if sys.platform == 'darwin':
    with tempfile.TemporaryDirectory(prefix='dyn-macos-support-') as directory:
        work = Path(directory)
        (work / 'main.dyn').write_text(PROGRAM)
        # As DNA does: Apple's ld under the name the external linker uses,
        # with the Xcode SDK's libSystem.
        sdk = subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()
        linker = work / 'linker' / 'ld64.lld'
        linker.parent.mkdir()
        linker.symlink_to(subprocess.check_output(['xcrun', '--find', 'ld'], text=True).strip())
        environment = dict(os.environ, DYN_LINKER='external',
                           PATH=str(linker.parent) + os.pathsep + os.environ.get('PATH', ''))
        links = ['--link', str(Path(sdk) / 'usr/lib/libSystem.tbd'), '--link', '-syslibroot', '--link', sdk]
        for mode in ('--debug', '--release'):
            output = work / ('program' + mode.replace('-', '_'))
            subprocess.run([DYN, 'build', str(work / 'main.dyn'), mode, '--output', str(output), *links],
                           env=environment, check=True, timeout=300)
            result = subprocess.run([str(output)], capture_output=True, text=True, timeout=60)
            assert result.returncode == 0 and result.stdout == 'loaded 7\n', (mode, result.returncode, result.stdout, result.stderr)
    linked = True

print(f'PASS macOS support symbols ({checked} objects checked'
      + (', linked with the system linker' if linked else '') + ')')
