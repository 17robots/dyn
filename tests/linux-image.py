#!/usr/bin/env python3
"""image.format = "linux": a riscv64-none build is a raw Linux RISC-V Image
(Documentation/arch/riscv/boot-image-header.rst) with its ELF beside it.
The header's first instruction jumps to the entry, text_offset is 0x200000
for an image at 0x80200000, image_size covers .bss, the magics and version
are the kernel's, and the bytes after the header are the ELF's segments.
OpenSBI loads and boots it under QEMU (when installed), debug and
release. Another target, or a linker script, is an error."""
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


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    board = work / 'image.dcf'
    text = (ROOT / 'boards/qemu-virt-riscv64-sbi.dcf').read_text()
    board.write_text(text.replace('image { region = "ram" }', 'image { region = "ram", format = "linux" }'))
    expect('format = "linux"' in board.read_text(), 'board edit')
    for mode in ([], ['--release']):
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
        end = max(vaddr + memsz for vaddr, _, memsz in segments)
        expect(image_size >= end - base and image_size - (end - base) < 16, f'image_size {image_size:#x}')
        for vaddr, data, _ in segments:
            expect(raw[vaddr - base:vaddr - base + len(data)] == data, f'segment {vaddr:#x} differs')
        if shutil.which('qemu-system-riscv64'):
            out = run('qemu-system-riscv64', '-machine', 'virt', '-bios', 'default', '-nographic', '-kernel', image,
                      timeout=60).stdout.replace('\r', '')
            expect('\nhello 42 at 802' in out, f'boot {mode}: {out[-300:]!r}')
    # Not riscv64-none, or a linker script: errors.
    rv32 = work / 'rv32.dcf'
    rv32.write_text((ROOT / 'boards/qemu-virt-riscv32.dcf').read_text().replace(
        'image { region = "ram" }', 'image { region = "ram", format = "linux" }'))
    result = run(DYN, 'build', HELLO, '--board', rv32, '--quiet', '--output', work / 'rv32')
    expect(result.returncode != 0 and 'image.format: a Linux Image is for riscv64-none' in result.stderr,
           result.stderr)
    script = work / 'a.ld'
    script.write_text('SECTIONS { .text : { *(.text .text.*) } }\n')
    result = run(DYN, 'build', HELLO, '--board', board, '--linker-script', script, '--quiet', '--output', work / 'x')
    expect(result.returncode != 0 and "a Linux Image's layout is the board's" in result.stderr, result.stderr)

if failures:
    sys.exit(1)
print('PASS linux image: header, raw bytes, OpenSBI boot, errors')
