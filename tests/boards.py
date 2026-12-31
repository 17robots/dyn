#!/usr/bin/env python3
"""Board files (dyn build --board FILE.dcf): schema errors with file, line,
column and key path; the built-in boards are the shipped boards/*.dcf (same
image bytes); layouts read back from the ELF section, segment and symbol
tables; named Dyn globals placed in board sections; stack checks off; a
stack and heap reserved in the image; --linker-script; the supervisor
runtime under OpenSBI; runtime "none" with the program's entry and
dyn_hook_* exports; and each image booted under QEMU when installed, debug
and release."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
QEMU = {
    'riscv64-none': ['qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
    'riscv32-none': ['qemu-system-riscv32', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
    'riscv32-none-soft': ['qemu-system-riscv32', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
    'thumbv7em-none': ['qemu-system-arm', '-machine', 'mps2-an500', '-semihosting-config', 'enable=on,target=native',
                       '-nographic', '-kernel'],
    'thumbv7em-none-soft': ['qemu-system-arm', '-machine', 'mps2-an500', '-semihosting-config',
                            'enable=on,target=native', '-nographic', '-kernel'],
}


def run(*command, check=False):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=120)
    if check:
        assert result.returncode == 0, (command, result.stdout)
    return result


def boot(target, image):
    if not shutil.which(QEMU[target][0]):
        return None
    return run('timeout', '20', *QEMU[target], image).stdout.replace('\r', '')


class Elf:
    """Section headers, program headers and symbols of an ELF32/ELF64 file."""

    def __init__(self, path):
        data = Path(path).read_bytes()
        self.wide = data[4] == 2
        if self.wide:
            entry, phoff, shoff = struct.unpack_from('<QQQ', data, 24)
            phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from('<HHHHH', data, 54)
        else:
            entry, phoff, shoff = struct.unpack_from('<III', data, 24)
            phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from('<HHHHH', data, 42)
        self.entry = entry
        raw = []
        for i in range(shnum):
            at = shoff + i * shentsize
            if self.wide:
                name, kind, flags, address, offset, size, link, info, align, entsize = struct.unpack_from(
                    '<IIQQQQIIQQ', data, at)
            else:
                name, kind, flags, address, offset, size, link, info, align, entsize = struct.unpack_from(
                    '<IIIIIIIIII', data, at)
            raw.append((name, kind, flags, address, offset, size, link, align, entsize))
        names = raw[shstrndx]
        def text(table, offset):
            start = table[4] + offset
            return data[start:data.index(b'\0', start)].decode()
        self.sections = {}
        self.section_list = []
        for i, s in enumerate(raw):
            section = dict(name=text(names, s[0]), type=s[1], flags=s[2], address=s[3], size=s[5], align=s[7],
                           index=i)
            self.sections[section['name']] = section
            self.section_list.append(section)
        self.segments = []
        for i in range(phnum):
            at = phoff + i * phentsize
            if self.wide:
                kind, flags, offset, vaddr, paddr, filesz, memsz, align = struct.unpack_from('<IIQQQQQQ', data, at)
            else:
                kind, offset, vaddr, paddr, filesz, memsz, flags, align = struct.unpack_from('<IIIIIIII', data, at)
            if kind == 1:
                self.segments.append(dict(flags=flags, address=vaddr, load=paddr, file=filesz, memory=memsz))
        self.symbols = {}
        symtab = self.sections.get('.symtab')
        if symtab:
            strings = raw[symtab and [s['index'] for s in self.section_list if s['name'] == '.strtab'][0]]
            size = 24 if self.wide else 16
            start = raw[symtab['index']][4]
            for i in range(symtab['size'] // size):
                if self.wide:
                    name, info, other, shndx, value, symbol_size = struct.unpack_from('<IBBHQQ', data, start + i * size)
                else:
                    name, value, symbol_size, info, other, shndx = struct.unpack_from('<IIIBBH', data, start + i * size)
                if name:
                    self.symbols[text(strings, name)] = dict(value=value, section=shndx, size=symbol_size)
        self.data = data

    def section_of(self, symbol):
        index = self.symbols[symbol]['section']
        return self.section_list[index]['name'] if index < len(self.section_list) else None


failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)


SCHEMA_ERRORS = [
    # (board text, expected diagnostic after the file name)
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000, acess = "rw" } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000 }\n',
     ':2:69: error: memory[0].acess: no rule for key "acess"'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "rom" }\nstack { region = "ram", size = 0x100000 }\n',
     ':3:18: error: image.region: no memory region is named "rom"'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000, check = "per-core" }\n',
     ':4:50: error: stack.check: expected one of "global", "off"'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\n',
     ':1:1: error: missing required key "stack"'),
    ('target = "riscv32-none"\nprivilege = "supervisor"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000 }\n',
     ':2:13: error: privilege: supervisor needs target riscv64-none'),
    ('target = "riscv64-none"\nmemory = [\n  { name = "ram", origin = 0x80000000, length = 0x8000000 }\n'
     '  { name = "low", origin = 0x81000000, length = 0x1000 }\n]\nimage { region = "ram" }\n'
     'stack { region = "ram", size = 0x100000 }\n',
     ':4:3: error: memory[1]: "low" overlaps "ram"'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000 }\n'
     'sections = [ { name = ".data", globals = ["x"] } ]\n',
     ':5:23: error: sections[0].name: .data is the image\'s own section'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000 }\nentry = "kmain"\n',
     ':5:9: error: entry: runtime "dyn" starts at its own _start'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000 }\nheap { }\n',
     ':5:6: error: heap: give a region or a size'),
    ('target = "riscv64-none"\nmemory = [\n  { name = "ram", origin = 0x80000000, length = 0x7000000 }\n'
     '  { name = "sram", origin = 0x87000000, length = 0x1000 }\n]\nimage { region = "ram" }\n'
     'stack { region = "ram", size = 0x100000 }\n'
     'sections = [ { name = ".far", region = "sram", position = "before", globals = ["x"] } ]\n',
     ':8:59: error: sections[0].position: before is for the image\'s region'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000 }\n'
     'sections = [ { name = ".boot", functions = ["kmain"] } ]\n',
     ':5:45: error: sections[0].functions: placing export fn functions is not supported yet'),
    ('target = "riscv64-none"\nmemory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]\n'
     'image { region = "ram" }\nstack { region = "ram", size = 0x100000 }\n'
     'sections = [ { name = ".boot", globals = [""] } ]\n',
     ':5:43: error: sections[0].globals[0]: the length is below the minimum 1'),
]

with tempfile.TemporaryDirectory(prefix='dyn-boards-') as temporary:
    work = Path(temporary)
    hello = ROOT / 'tests/boards/hello'
    for i, (text, expected) in enumerate(SCHEMA_ERRORS):
        board = work / f'bad{i}.dcf'
        board.write_text(text)
        result = run(DYN, 'build', hello, '--board', board, '--quiet', '--no-cache', '--output', work / 'bad.elf')
        expect(result.returncode != 0 and (str(board) + expected) in result.stdout,
               f'schema error {i}: {result.stdout!r} lacks {expected!r}')
    # A board's target must agree with --target.
    result = run(DYN, 'build', hello, '--board', ROOT / 'boards/qemu-virt-riscv64.dcf', '--target', 'riscv32-none',
                 '--quiet', '--no-cache', '--output', work / 'bad.elf')
    expect(result.returncode != 0 and 'the board is for riscv64-none, not --target riscv32-none' in result.stdout,
           result.stdout)

    # The built-in boards are the shipped files: the same image either way.
    defaults = {'riscv64-none': 'qemu-virt-riscv64', 'riscv32-none': 'qemu-virt-riscv32',
                'thumbv7em-none': 'qemu-mps2-an500'}
    for mode in ([], ['--release']):
        for target, name in defaults.items():
            built = work / f'{target}{len(mode)}-default.elf'
            boarded = work / f'{target}{len(mode)}-board.elf'
            run(DYN, 'build', hello, '--target', target, '--quiet', '--no-cache', '--output', built, *mode, check=True)
            run(DYN, 'build', hello, '--board', ROOT / 'boards' / f'{name}.dcf', '--quiet', '--no-cache', '--output',
                boarded, *mode, check=True)
            expect(built.read_bytes() == boarded.read_bytes(), f'{target}: built-in board differs from {name}.dcf')
            out = boot(target, built)
            expect(out is None or out.startswith('hello 42 at '), f'{target} {mode}: {out!r}')
            # --board NAME is the shipped file too.
            named = work / f'{target}{len(mode)}-named.elf'
            run(DYN, 'build', hello, '--board', name, '--quiet', '--no-cache', '--output', named, *mode, check=True)
            expect(named.read_bytes() == boarded.read_bytes(), f'--board {name} differs from {name}.dcf')
        for soft in ('riscv32-none-soft', 'thumbv7em-none-soft'):
            image = work / f'{soft}{len(mode)}.elf'
            run(DYN, 'build', hello, '--target', soft, '--quiet', '--no-cache', '--output', image, *mode, check=True)
            out = boot(soft, image)
            expect(out is None or out.startswith('hello 42 at '), f'{soft} {mode}: {out!r}')

    # Every shipped board can be named; an unknown name lists them.
    result = run(DYN, 'build', hello, '--board', 'qemu-virt-riscv65', '--quiet', '--output', work / 'x.elf')
    shipped = sorted(p.stem for p in (ROOT / 'boards').glob('*.dcf') if p.stem != 'board.schema')
    expect(result.returncode != 0 and "no shipped board is named 'qemu-virt-riscv65'; the boards are " +
           ', '.join(shipped) in result.stdout, result.stdout)

    # The default riscv64 layout: image at 0x80000000, stack the last MiB,
    # heap from the first page after the image up to the stack.
    elf = Elf(work / 'riscv64-none0-default.elf')
    expect(elf.sections['.text']['address'] == 0x80000000, hex(elf.sections['.text']['address']))
    expect(elf.symbols['__dyn_stack_top']['value'] == 0x88000000, elf.symbols.get('__dyn_stack_top'))
    expect(elf.symbols['__dyn_heap_end']['value'] == 0x87f00000, elf.symbols.get('__dyn_heap_end'))
    image_end = max(s['address'] + s['memory'] for s in elf.segments)
    expect(elf.symbols['__dyn_heap_start']['value'] == (image_end + 4095) & ~4095, elf.symbols.get('__dyn_heap_start'))
    elf = Elf(work / 'thumbv7em-none0-default.elf')
    expect(elf.symbols['__dyn_stack_top']['value'] == 0x20400000, elf.symbols.get('__dyn_stack_top'))
    expect(elf.symbols['__dyn_heap_start']['value'] == 0x20000000 and elf.symbols['__dyn_heap_end']['value'] == 0x20300000,
           (elf.symbols.get('__dyn_heap_start'), elf.symbols.get('__dyn_heap_end')))

    # Placement: named globals (main module and ./drivers) in board sections.
    place = ROOT / 'tests/boards/place'
    board = work / 'place.dcf'
    board.write_text('''target = "riscv64-none"
memory = [
  { name = "ram", origin = 0x80000000, length = 0x7000000 }
  { name = "sram", origin = 0x87000000, length = 0x100000 }
]
image { region = "ram" }
stack { region = "ram", size = 0x100000 }
heap { region = "ram", size = 0x200000 }
sections = [
  { name = ".boot_data", globals = ["marker", "unused"] }
  { name = ".tables", align = 4096, globals = ["table", "./drivers.buffer"] }
  { name = ".far", region = "sram", globals = ["far"] }
]
''')
    for mode in ([], ['--release']):
        image = work / f'place{len(mode)}.elf'
        run(DYN, 'build', place, '--board', board, '--quiet', '--no-cache', '--output', image, *mode, check=True)
        elf = Elf(image)
        boot_data, tables, far = elf.sections['.boot_data'], elf.sections['.tables'], elf.sections['.far']
        expect(boot_data['type'] == 1 and boot_data['address'] % 4096 == 0, boot_data)
        expect(tables['type'] == 8 and tables['address'] % 4096 == 0 and tables['align'] == 4096, tables)
        expect(far['address'] == 0x87000000 and far['type'] == 8, far)
        expect(elf.section_of('marker') == '.boot_data' and elf.section_of('unused') == '.boot_data',
               'marker/unused placement')
        expect(elf.symbols['marker']['value'] == boot_data['address'], 'marker is first in .boot_data')
        expect(elf.section_of('table') == '.tables' and elf.symbols['table']['value'] == tables['address'],
               'table placement')
        buffers = [n for n in elf.symbols if n == 'drivers.buffer' and elf.section_of(n) == '.tables']
        expect(len(buffers) == 1, f'./drivers.buffer placement: {buffers}')
        expect(elf.section_of('far') == '.far', 'far placement')
        expect(elf.sections['.text']['address'] < boot_data['address'], 'placed sections follow the image')
        heap = elf.symbols['__dyn_heap_start']['value']
        expect(heap >= tables['address'] + tables['size'] and elf.symbols['__dyn_heap_end']['value'] == heap + 0x200000,
               'heap after the placed sections, 2 MiB')
        out = boot('riscv64-none', image)
        expect(out is None or out == 'marker 2222 table 9 buffer 5 far 3\n', f'place {mode}: {out!r}')
    # Names the program does not have, and constants, are errors at the board.
    bad = work / 'bad-place.dcf'
    bad.write_text(board.read_text().replace('"unused"', '"missing"').replace('globals = ["far"]', 'globals = ["Limit"]'))
    result = run(DYN, 'build', place, '--board', bad, '--quiet', '--no-cache', '--output', work / 'bad.elf')
    def position(text, needle):
        for number, line in enumerate(text.splitlines(), 1):
            if needle in line:
                return f'{number}:{line.index(needle) + 1}'
    text = bad.read_text()
    expect(f'{bad}:{position(text, chr(34) + "missing")}: error: sections[0].globals: the program has no global named '
           f'missing' in result.stdout, result.stdout)
    expect(f'{bad}:{position(text, chr(34) + "Limit")}: error: sections[2].globals: Limit is a const; only variables '
           f'are placed' in result.stdout, result.stdout)

    # check = "off": no stack checks in generated code; the word starts at 0.
    off = work / 'off.dcf'
    off.write_text((ROOT / 'boards/qemu-virt-riscv64.dcf').read_text().replace('size = 0x100000 }', 'size = 0x100000, check = "off" }'))
    image = work / 'off.elf'
    run(DYN, 'build', hello, '--board', off, '--quiet', '--no-cache', '--output', image, '--emit-object', check=True)
    dump = run('llvm-objdump', '-dr', work / 'off.elf.o').stdout
    expect('dyn_stack_overflow' not in dump and 'dyn_stack_limit' not in dump.split('<main>')[1].split('\n\n')[0],
           'stack checks with check = "off"')
    run(DYN, 'build', hello, '--board', off, '--quiet', '--no-cache', '--output', image, check=True)
    out = boot('riscv64-none', image)
    expect(out is None or out.startswith('hello 42 at '), f'check off: {out!r}')

    # A stack and heap reserved in the image (no region): .dyn_stack and
    # .dyn_heap follow .bss and the limit word is relocated to the bottom.
    reserved = work / 'reserved.dcf'
    reserved.write_text('''target = "riscv64-none"
memory = [ { name = "ram", origin = 0x80000000, length = 0x8000000 } ]
image { region = "ram" }
stack { size = 0x10000 }
heap { size = 0x100000 }
''')
    for mode in ([], ['--release']):
        image = work / f'reserved{len(mode)}.elf'
        run(DYN, 'build', hello, '--board', reserved, '--quiet', '--no-cache', '--output', image, *mode, check=True)
        elf = Elf(image)
        bss = elf.sections['.bss']
        bottom, top = elf.symbols['__dyn_stack_bottom']['value'], elf.symbols['__dyn_stack_top']['value']
        start, end = elf.symbols['__dyn_heap_start']['value'], elf.symbols['__dyn_heap_end']['value']
        expect(top - bottom == 0x10000 and end - start == 0x100000, (bottom, top, start, end))
        expect(bss['address'] <= bottom and end <= bss['address'] + bss['size'], 'reservations inside .bss')
        expect(elf.symbols['__dyn_stack_limit']['value'] == bottom + 4096, 'stack limit')
        limit = elf.symbols['dyn_stack_limit']
        data = elf.sections['.data']
        offset = [s for s in elf.section_list if s['name'] == '.data'][0]
        raw = elf.data
        # .data's file offset: read its header again.
        header = struct.unpack_from('<IIQQQQIIQQ', raw, struct.unpack_from('<Q', raw, 40)[0] + data['index'] * 64)
        word = struct.unpack_from('<Q', raw, header[4] + limit['value'] - data['address'])[0]
        expect(word == bottom + 4096, f'dyn_stack_limit starts at {word:#x}, not {bottom + 4096:#x}')
        out = boot('riscv64-none', image)
        expect(out is None or out.startswith('hello 42 at '), f'reserved {mode}: {out!r}')
        if out:
            address = int(out.split(' at ')[1], 16)
            expect(start <= address < end, f'arena memory {address:#x} outside the reserved heap')

    # --linker-script: the built-in linker lays the image out from the script.
    script = work / 'virt.ld'
    script.write_text('''ENTRY(_start)
SECTIONS
{
  . = 0x80000000;
  .text : { *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) *(.data.rel.ro .data.rel.ro.*) }
  .data : { *(.data .data.*) *(.got .got.*) *(.init_array .init_array.*) }
  .boot_data : { KEEP(*(.boot_data)) }
  .tables : ALIGN(4096) { KEEP(*(.tables)) }
  .far : { KEEP(*(.far)) }
  __bss_start = .;
  .bss : { *(.bss .bss.*) *(COMMON) }
  _end = .;
  __dyn_heap_start = ALIGN(4096);
  __dyn_heap_end = 0x87F00000;
  __dyn_stack_top = 0x88000000;
}
''')
    image = work / 'script.elf'
    run(DYN, 'build', place, '--board', board, '--linker-script', script, '--quiet', '--no-cache', '--output',
        image, check=True)
    elf = Elf(image)
    expect(elf.section_of('marker') == '.boot_data', 'marker with --linker-script')
    out = boot('riscv64-none', image)
    expect(out is None or out == 'marker 2222 table 9 buffer 5 far 3\n', f'script: {out!r}')

    # The supervisor runtime under OpenSBI (QEMU -bios default).
    for mode in ([], ['--release']):
        image = work / f'sbi{len(mode)}.elf'
        run(DYN, 'build', hello, '--board', ROOT / 'boards/qemu-virt-riscv64-sbi.dcf', '--quiet', '--no-cache',
            '--output', image, *mode, check=True)
        elf = Elf(image)
        expect(elf.sections['.text']['address'] == 0x80200000 and elf.entry == 0x80200000, hex(elf.entry))
        if shutil.which('qemu-system-riscv64'):
            out = run('timeout', '20', 'qemu-system-riscv64', '-machine', 'virt', '-bios', 'default', '-nographic',
                      '-kernel', image).stdout.replace('\r', '')
            expect('\nhello 42 at 802' in out, f'sbi {mode}: {out[-200:]!r}')

    # Runtime "none": the program's assembly entry and dyn_hook_* exports,
    # through --runtime none on the built-in board's layout.
    bare = ROOT / 'tests/boards/bare'
    if shutil.which('clang'):
        for panic in (0, 1):
            start = work / f'start{panic}.o'
            run('clang', '--target=riscv64-unknown-elf', '-march=rv64gc', '-mabi=lp64d', '-mno-relax', f'-DPANIC={panic}',
                '-c', bare / 'start.S', '-o', start, check=True)
            for mode in ([], ['--release']):
                image = work / f'bare{panic}{len(mode)}.elf'
                run(DYN, 'build', bare, '--board', ROOT / 'boards/qemu-virt-riscv64.dcf', '--runtime', 'none',
                    '--no-float', '--link', start, '--quiet', '--no-cache', '--output', image, *mode, check=True)
                elf = Elf(image)
                expect(elf.entry == 0x80000000 and elf.symbols['_start']['value'] == 0x80000000,
                       'runtime none: the entry is first')
                expect('dyn_trap' not in elf.symbols, 'runtime none links no start runtime')
                if shutil.which('qemu-system-riscv64'):
                    result = run('timeout', '20', *QEMU['riscv64-none'], image)
                    out = result.stdout.replace('\r', '')
                    want = 'entry 5 42\n' + ('index out of bounds (index.ok) in main' if panic else '')
                    expect(out.startswith(want) and result.returncode == (7 if panic else 0),
                           f'bare {panic} {mode}: {result.returncode} {out!r}')
                    expect(not panic or out.endswith('(kernel panic hook)\n'), f'panic hook: {out!r}')
        # No main and an assembly entry: initialization would never run.
        nomain = work / 'nomain'
        nomain.mkdir()
        (nomain / 'main.dyn').write_text('#file(raw)\ntotal: u64 = f()\n\nfn f() u64 {\n  return 3\n}\n\n'
                                         'export fn go "go"() u64 {\n  return total\n}\n')
        result = run(DYN, 'build', nomain, '--board', ROOT / 'boards/qemu-virt-riscv64.dcf', '--runtime', 'none',
                     '--link', work / 'start0.o', '--quiet', '--no-cache', '--output', work / 'nomain.elf')
        expect(result.returncode != 0 and 'the board\'s entry _start is not an export fn and the program has no main'
               in result.stdout, result.stdout)
    hook = work / 'hook'
    hook.mkdir()
    (hook / 'main.dyn').write_text('#file(raw)\nexport fn x "dyn_hook_consol"() {\n}\n\nfn main() {\n}\n')
    result = run(DYN, 'build', hook, '--target', 'riscv64-none', '--quiet', '--no-cache', '--output', work / 'hook.elf')
    expect('main.dyn:2:14: error: unknown runtime hook; the hooks are dyn_hook_console_write, dyn_hook_exit, '
           'dyn_hook_panic, dyn_hook_trap, dyn_hook_interrupt and dyn_hook_hart_start' in result.stdout, result.stdout)

if failures:
    for failure in failures:
        print('FAIL', failure)
    sys.exit(1)
print('PASS board files: schema errors, built-in boards, layouts, placement, check off, reservations, linker script, '
      'OpenSBI runtime, runtime none and hooks')
