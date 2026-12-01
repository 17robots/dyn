#!/usr/bin/env python3
"""image.format = "linux": a riscv64-none build is a raw Linux RISC-V Image
(Documentation/arch/riscv/boot-image-header.rst) with its ELF beside it.
The header's first instruction jumps to the entry, text_offset is 0x200000
for an image at 0x80200000, image_size covers .bss and the relocation table,
the magics and version are the kernel's, and the bytes after the header are
the ELF's segments. The Image relocates itself: a table {link base, count,
u32 offsets} of its 64-bit addresses follows the file bytes, and _start
adds the load offset to each. OpenSBI loads and boots it under QEMU (when
installed) at 0x80200000, debug and release, linked there, 128 MiB higher
and 1 GiB lower (data pointers, strings and the panic trace intact).
Another target, a stack in a RAM region or a linker script is an error."""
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
HELLO = ROOT / 'tests/boards/hello'
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def elf(path):
    data = Path(path).read_bytes()
    entry, phoff, shoff = struct.unpack_from('<QQQ', data, 24)
    phentsize, phnum = struct.unpack_from('<HH', data, 54)
    segments = []
    for i in range(phnum):
        kind, flags, offset, vaddr, paddr, filesz, memsz = struct.unpack_from('<IIQQQQQ', data, phoff + i * phentsize)
        if kind == 1:
            segments.append((vaddr, data[offset:offset + filesz], memsz))
    return entry, segments


def run(*command, timeout=120):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, timeout=timeout)


BOOT = """#target(kernel: none)
use "std/console"
use mem "heap/mem"
extern boot_dtb "dyn_boot_dtb": usize
struct Named {
  name: []const u8,
  count: u64,
}
// Addresses in data, which a moved Image relocates.
table: [2]Named = [Named{ name: "first", count: 1 }, Named{ name: "second", count: 2 }]
fn main() {
  a := mem.arena_alloc(1 << 20)
  xs := mem.push_array<u8>(a, 1000)
  xs[999] = 1
  console.println("dtb 0x{x} arena 0x{x}", boot_dtb, #cast(usize, &xs[0]))
  console.println("data 0x{x} {} {} {}", #cast(usize, &table[0]), table[0].name, table[1].name, table[1].count)
}
"""
PANIC = """#target(kernel: none)
use "std/console"
fn inner(x: u64) {
  if x > 2 { #panic("boom") }
}
fn main() {
  console.println("before")
  inner(5)
}
"""
BOARD = """target = "riscv64-none"
privilege = "supervisor"
memory = [
  { name = "ram", origin = ORIGIN, length = 0x400000 }
]
image { region = "ram", format = "linux" }
stack { size = 0x10000 }
heap { boot = true }
"""


def boot(image):
    """OpenSBI loads the raw Image at 0x80200000 whatever it was linked for."""
    result = run('qemu-system-riscv64', '-machine', 'virt', '-bios', 'default', '-nographic', '-kernel', image,
                 timeout=60)
    return result.stdout.replace('\r', '')


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    for name, text in (('boot', BOOT), ('panic', PANIC)):
        (work / name).mkdir()
        (work / name / 'main.dyn').write_text(text)
    board = work / 'image.dcf'
    board.write_text(BOARD.replace('ORIGIN', '0x80200000'))
    qemu = shutil.which('qemu-system-riscv64')
    for mode in ([], ['--release']):
        label = 'release' if mode else 'debug'
        image = work / f'Image{len(mode)}'
        result = run(DYN, 'build', HELLO, '--board', board, *mode, '--quiet', '--output', image)
        expect(result.returncode == 0, f'build {mode}: {result.stderr}')
        if result.returncode:
            continue
        raw = image.read_bytes()
        entry, segments = elf(f'{image}.elf')
        code0, code1, text_offset, image_size, flags, version, res1, res2, magic, magic2, res3 = struct.unpack_from(
            '<IIQQQIIQQII', raw, 0)
        base = segments[0][0]
        expect(base == 0x80200000 and text_offset == 0x200000, f'base {base:#x} text_offset {text_offset:#x}')
        expect(magic == 0x5643534952 and magic2 == 0x05435352 and version == 2 and flags == 0, 'magics')
        # code0 is jal x0, entry - base.
        offset = ((code0 >> 31) & 1) << 20 | ((code0 >> 12) & 255) << 12 | ((code0 >> 20) & 1) << 11 | \
            ((code0 >> 21) & 1023) << 1
        expect(code0 & 0xfff == 0x06f and base + offset == entry and entry > base, f'code0 {code0:#x} entry {entry:#x}')
        # The header's image_size in the Image also covers the table.
        for vaddr, data, _ in segments:
            chunk = raw[vaddr - base:vaddr - base + len(data)]
            if vaddr == base:
                chunk, data = chunk[:16] + chunk[24:], data[:16] + data[24:]
            expect(chunk == data, f'segment {vaddr:#x} differs')
        # The relocation table follows the file bytes; each entry is a
        # 64-bit address of the image.
        file_end = max(vaddr + len(data) for vaddr, data, _ in segments) - base
        table = (file_end + 7) // 8 * 8
        link_base, count = struct.unpack_from('<QQ', raw, table)
        expect(link_base == base and count > 0 and len(raw) == table + 16 + 4 * count,
               f'{label} relocation table at {table:#x}: base {link_base:#x} count {count}, Image {len(raw)} bytes')
        end = max(vaddr + memsz for vaddr, _, memsz in segments)
        expect(image_size >= max(end - base, len(raw)) and image_size - max(end - base, len(raw)) < 4096,
               f'image_size {image_size:#x}')
        for k in range(count):
            at, = struct.unpack_from('<I', raw, table + 16 + 4 * k)
            value, = struct.unpack_from('<Q', raw, at)
            expect(base <= value <= base + image_size, f'relocation at {at:#x}: {value:#x}')
        if qemu:
            out = boot(image)
            expect('\nhello 42 at 802' in out, f'boot {mode}: {out[-300:]!r}')
        # Linked at, 128 MiB above and 1 GiB below where OpenSBI puts it.
        for origin in ('0x80200000', '0x88200000', '0x40200000'):
            moved = work / f'moved{origin}.dcf'
            moved.write_text(BOARD.replace('ORIGIN', origin))
            for name in ('boot', 'panic'):
                output = work / f'{name}{origin}{len(mode)}'
                result = run(DYN, 'build', work / name, '--board', moved, *mode, '--quiet', '--output', output)
                expect(result.returncode == 0, f'build {name} at {origin}: {result.stderr}')
                if result.returncode or not qemu:
                    continue
                lines = boot(output).splitlines()
                if name == 'boot':
                    words = ' '.join(line for line in lines if line.startswith(('dtb ', 'data '))).split()
                    ok = len(words) == 9 and words[0] == 'dtb' and int(words[3], 16) >= 0x80200000 and \
                        0x80200000 <= int(words[5], 16) < 0x80600000 and words[6:] == ['first', 'second', '2']
                    expect(ok, f'{label} Image linked at {origin}: {lines[-2:]!r}')
                else:
                    trace = any(line.startswith('  at inner (') for line in lines)
                    expect('before' in lines and 'boom' in lines and trace == (label == 'debug'),
                           f'{label} panic linked at {origin}: {lines[-5:]!r}')
    regioned = work / 'regioned.dcf'
    regioned.write_text(board.read_text().replace('stack { size = 0x10000 }', 'stack { region = "ram", size = 0x10000 }'))
    result = run(DYN, 'build', HELLO, '--board', regioned, '--quiet', '--output', work / 'x')
    expect(result.returncode != 0 and 'reserve its stack in the image' in result.stderr, result.stderr)
    # Not riscv64-none, or a linker script: errors.
    rv32 = work / 'rv32.dcf'
    rv32.write_text((ROOT / 'boards/qemu-virt-riscv32.dcf').read_text().replace(
        'image { region = ram }', 'image { region = ram, format = linux }'))
    result = run(DYN, 'build', HELLO, '--board', rv32, '--quiet', '--output', work / 'rv32')
    expect(result.returncode != 0 and 'image.format: a Linux Image is for riscv64-none' in result.stderr,
           result.stderr)
    script = work / 'a.ld'
    script.write_text('SECTIONS { .text : { *(.text .text.*) } }\n')
    result = run(DYN, 'build', HELLO, '--board', board, '--linker-script', script, '--quiet', '--output', work / 'x')
    expect(result.returncode != 0 and "a Linux Image's layout is the board's" in result.stderr, result.stderr)

if failures:
    sys.exit(1)
print('PASS linux image: header, raw bytes, relocation table, OpenSBI boot linked anywhere, errors')
