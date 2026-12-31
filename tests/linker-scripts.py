#!/usr/bin/env python3
"""--linker-script: the built-in linker lays a bare-metal image out from a
GNU linker script (src/link_script.inc).

1. A riscv64-none program with MEMORY regions, KEEP, PROVIDE, ALIGN, '.'
   assignments, ADDR/SIZEOF, an AT> load region and /DISCARD/ boots under
   QEMU (when installed); its sections and the script's symbols are where
   the script says, and where ld.lld -T puts them (when installed).
2. A script without the stack and heap symbols uses the board's (a stack
   in a region), and orphan sections follow the output of their kind.
3. Errors name the script line: unknown keyword, unknown region, a region
   overflow, '.' moving backwards, an undefined symbol, ENTRY that is not
   the board's entry.
4. x86_64-none links a higher-half kernel from a script whose load
   addresses (AT) differ from its addresses."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def run(*command, env=None, timeout=120):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, env=env, timeout=timeout)


class Elf:
    def __init__(self, path):
        data = Path(path).read_bytes()
        self.wide = data[4] == 2
        if self.wide:
            self.entry, phoff, shoff = struct.unpack_from('<QQQ', data, 24)
            phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from('<HHHHH', data, 54)
        else:
            self.entry, phoff, shoff = struct.unpack_from('<III', data, 24)
            phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from('<HHHHH', data, 42)
        self.segments = []
        for i in range(phnum):
            at = phoff + i * phentsize
            if self.wide:
                kind, flags, offset, vaddr, paddr, filesz, memsz = struct.unpack_from('<IIQQQQQ', data, at)
            else:
                kind, offset, vaddr, paddr, filesz, memsz, flags = struct.unpack_from('<IIIIIII', data, at)
            if kind == 1:
                self.segments.append({'vaddr': vaddr, 'paddr': paddr, 'filesz': filesz, 'memsz': memsz, 'flags': flags,
                                      'offset': offset})
        headers = []
        for i in range(shnum):
            at = shoff + i * shentsize
            if self.wide:
                name, kind, flags, addr, offset, size, link = struct.unpack_from('<IIQQQQI', data, at)
            else:
                name, kind, flags, addr, offset, size, link = struct.unpack_from('<IIIIIII', data, at)
            headers.append((name, kind, flags, addr, offset, size, link))
        names = headers[shstrndx]

        def text(table, offset):
            start = table[4] + offset
            return data[start:data.index(b'\0', start)].decode()
        self.sections = {}
        for header in headers[1:]:
            self.sections[text(names, header[0])] = {'type': header[1], 'flags': header[2], 'address': header[3],
                                                     'size': header[5]}
        self.symbols = {}
        for header in headers:
            if header[1] != 2:
                continue
            strings = headers[header[6]]
            entry = 24 if self.wide else 16
            for at in range(header[4], header[4] + header[5], entry):
                if self.wide:
                    name, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', data, at)
                else:
                    name, value, size, info, other, shndx = struct.unpack_from('<IIIBBH', data, at)
                if name:
                    self.symbols[text(strings, name)] = value


SCRIPT = '''/* The hello program at 0x80000000. */
ENTRY(_start)
MEMORY
{
  ram (rwx) : ORIGIN = 0x80000000, LENGTH = 128M
  rom (rx) : ORIGIN = 0x87000000, LENGTH = 1M
}
SECTIONS
{
  .text : { KEEP(*(.text.boot)) *(.text .text.*) } > ram
  __text_end = ADDR(.text) + SIZEOF(.text);
  PROVIDE(unused_symbol = 1);
  .rodata : ALIGN(64) { *(.rodata .rodata.*) *(.data.rel.ro .data.rel.ro.*) } > ram
  .data : ALIGN(16) {
    __data_begin = .;
    *(.data .data.*)
    . = ALIGN(8);
    __data_finish = .;
  } > ram
  .boot_data : { KEEP(*(.boot_data)) } > ram
  .notes : { KEEP(*(.keep_me)) } > ram AT> rom
  __bss_start = .;
  .bss : { *(.bss .bss.*) *(COMMON) } > ram
  _end = .;
  marker_end = _end + 0x10;
  /* ld.lld reserves a GOT header entry; Dyn's linker does not. Last, so
     the eight bytes cannot move an aligned section after it. */
  .got : { *(.got .got.*) } > ram
  __dyn_heap_start = ALIGN(4096);
  __dyn_heap_end = ORIGIN(ram) + LENGTH(ram) - 0x100000;
  PROVIDE(__dyn_stack_top = ORIGIN(ram) + LENGTH(ram));
  /DISCARD/ : { *(.comment) }
}
'''

MAIN = '''use "std/console"

marker: u32 = 2222
buffer: [64]u8

fn main() {
  buffer[3] = 5
  console.println("marker {} buffer {}", marker, buffer[3])
}
'''

BOARD = '''target = "riscv64-none"
memory = [
  { name = "ram", origin = 0x80000000, length = 0x8000000 }
]
image { region = "ram" }
stack { region = "ram", size = 0x100000 }
heap { region = "ram" }
sections = [
  { name = ".boot_data", globals = ["marker"] }
]
'''

with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    app = work / 'app'
    app.mkdir()
    (app / 'main.dyn').write_text(MAIN)
    board = work / 'board.dcf'
    board.write_text(BOARD)
    script = work / 'virt.ld'
    script.write_text(SCRIPT)
    qemu = shutil.which('qemu-system-riscv64')
    images = {}
    for linker in ('builtin', 'external'):
        if linker == 'external' and not shutil.which('ld.lld'):
            continue
        image = work / f'{linker}.elf'
        env = dict(os.environ, DYN_LINKER=linker)
        result = run(DYN, 'build', app, '--board', board, '--linker-script', script, '--no-cache', '--quiet',
                     '--output', image, env=env)
        expect(result.returncode == 0, f'{linker} link: {result.stderr}')
        if result.returncode:
            continue
        images[linker] = Elf(image)
        if qemu:
            out = run(qemu, '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel', image, timeout=60).stdout
            expect(out.replace('\r', '') == 'marker 2222 buffer 5\n', f'{linker} boot: {out!r}')
    elf = images.get('builtin')
    if elf:
        s, y = elf.sections, elf.symbols
        expect(s['.text']['address'] == 0x80000000 and elf.entry == 0x80000000, f'.text at {s[".text"]["address"]:#x}')
        expect(y['__text_end'] == s['.text']['address'] + s['.text']['size'], '__text_end = ADDR + SIZEOF')
        expect('unused_symbol' not in y, 'PROVIDE defines only what an input uses')
        expect(s['.rodata']['address'] % 64 == 0, 'ALIGN(64) output')
        expect(y['__data_begin'] == s['.data']['address'] and y['__data_finish'] % 8 == 0, 'symbols inside .data')
        expect(y['marker'] >= s['.boot_data']['address'], 'the board section .boot_data is kept')
        expect(y['_end'] == s['.bss']['address'] + s['.bss']['size'] and y['marker_end'] == y['_end'] + 0x10,
               '_end and an expression on it')
        expect(y['__dyn_heap_start'] % 4096 == 0 and y['__dyn_stack_top'] == 0x88000000, 'heap and stack symbols')
        expect('.comment' not in s, '/DISCARD/')
        expect('__dyn_region_ram_start' in y, 'the board still defines its region symbols')
    if 'builtin' in images and 'external' in images:
        a, b = images['builtin'], images['external']
        for name in ('.text', '.rodata', '.data', '.boot_data', '.bss'):
            expect(a.sections[name]['address'] == b.sections[name]['address'] and
                   a.sections[name]['size'] == b.sections[name]['size'],
                   f'{name}: built-in {a.sections[name]} vs ld.lld {b.sections[name]}')
        for name in ('__text_end', '__data_begin', '__data_finish', 'marker'):
            expect(a.symbols[name] == b.symbols[name], f'{name}: {a.symbols[name]:#x} vs ld.lld {b.symbols[name]:#x}')

    # The board's stack and heap, and orphans: no stack symbols in the
    # script, no output for .rodata or .bss.
    script.write_text('''SECTIONS
{
  . = 0x80000000;
  .text : { *(.text .text.*) }
  .data : { *(.data .data.*) *(.got .got.*) }
}
''')
    image = work / 'orphans.elf'
    result = run(DYN, 'build', app, '--board', board, '--linker-script', script, '--no-cache', '--quiet', '--output',
                 image)
    expect(result.returncode == 0, f'orphans: {result.stderr}')
    if result.returncode == 0:
        elf = Elf(image)
        s = elf.sections
        expect(s['.text']['address'] < s['.rodata']['address'] < s['.data']['address'] < s['.bss']['address'],
               f'orphan order: {s}')
        expect(elf.symbols['__dyn_stack_top'] == 0x88000000, 'the board\'s stack in its region')
        if qemu:
            out = run(qemu, '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel', image, timeout=60).stdout
            expect(out.replace('\r', '') == 'marker 2222 buffer 5\n', f'orphans boot: {out!r}')

    # Errors name the script and line.
    cases = [
        ('SECTIONS\n{\n  .text : { *(.text) }\n  INCLUDE other.ld\n}\n', 'virt.ld:4: INCLUDE is not supported'),
        ('SECTIONS\n{\n  .text : { *(.text) } > flash\n}\n', 'virt.ld:3: no MEMORY region is named flash'),
        ('MEMORY { tiny : ORIGIN = 0x80000000, LENGTH = 16 }\nSECTIONS\n{\n  .text : { *(.text .text.*) } > tiny\n}\n',
         'section .text does not fit region tiny'),
        ('SECTIONS\n{\n  . = 0x80001000;\n  .text : { *(.text .text.*) }\n  . = 0x80000000;\n}\n',
         "virt.ld:5: '.' cannot move backwards"),
        ('SECTIONS\n{\n  . = 0x80000000;\n  .text : { *(.text .text.*) }\n  x = nowhere + 1;\n}\n',
         'virt.ld:5: the expression uses undefined symbol nowhere'),
        ('ENTRY(kmain)\nSECTIONS\n{\n  .text : { *(.text .text.*) }\n}\n',
         "the linker script's ENTRY(kmain) is not the board's entry _start"),
        ('SECTIONS\n{\n  .text : { *(SORT(.text.*)) }\n}\n', 'SORT is not supported'),
    ]
    for text, message in cases:
        script.write_text(text)
        result = run(DYN, 'build', app, '--board', board, '--linker-script', script, '--no-cache', '--quiet',
                     '--output', work / 'bad.elf')
        expect(result.returncode != 0 and message in result.stderr, f'{message!r}: {result.stderr.strip()!r}')

    # x86_64-none: a higher-half image loaded at 2 MiB.
    kernel = work / 'kernel'
    kernel.mkdir()
    (kernel / 'main.dyn').write_text('''#file(raw)
export fn entry "kmain"() {
  for true {
  }
}
''')
    (work / 'x86.dcf').write_text('''target = "x86_64-none"
runtime = "none"
float = "none"
entry = "kmain"
memory = [
  { name = "kernel", origin = 0xffffffff80000000, length = 0x7ffff000 }
]
image { region = "kernel" }
stack { size = 0x4000 }
''')
    script.write_text('''ENTRY(kmain)
SECTIONS
{
  . = 0xffffffff80200000;
  .text : AT(0x200000) { *(.text .text.*) }
  .rodata : AT(LOADADDR(.text) + SIZEOF(.text)) { *(.rodata .rodata.*) }
  .data : AT(0x400000) { *(.data .data.*) *(.got .got.*) }
  .bss : { *(.bss .bss.*) *(COMMON) }
  __dyn_stack_top = ALIGN(16) + 0x4000;
}
''')
    image = work / 'kernel.elf'
    result = run(DYN, 'build', kernel, '--board', work / 'x86.dcf', '--linker-script', script, '--no-cache', '--quiet',
                 '--output', image)
    expect(result.returncode == 0, f'x86_64-none: {result.stderr}')
    if result.returncode == 0:
        elf = Elf(image)
        text = [s for s in elf.segments if s['flags'] & 1]
        expect(text and text[0]['vaddr'] == 0xffffffff80200000 and text[0]['paddr'] == 0x200000,
               f'x86_64 segments: {elf.segments}')
        data = [s for s in elf.segments if s['vaddr'] == elf.sections['.data']['address']]
        expect(data and data[0]['paddr'] == 0x400000, f'.data loads at 0x400000: {elf.segments}')
        expect(all(s['offset'] % 4096 == s['vaddr'] % 4096 for s in elf.segments), 'offsets congruent to addresses')

if failures:
    sys.exit(1)
print('PASS linker scripts: MEMORY/SECTIONS/KEEP/PROVIDE/ALIGN/AT layouts boot and match ld.lld; board symbols, '
      'orphans, errors, x86_64 load addresses')
