#!/usr/bin/env python3
"""image.format = "efi": an x86_64-none build is a PE32+ EFI application.

The headers say PE32+, EFI application, x86-64; every section is on a page
in memory and on 512 bytes in the file; the entry is the linker's stub
(Microsoft x64 to System V: rdi and rsi saved, rcx and rdx moved, a call to
efi_main); every base relocation is a DIR64 whose 8 bytes hold an address
of the image. Under QEMU with OVMF (when both are installed) the program,
linked far above RAM so that the firmware must relocate it, writes to the
firmware console, takes an arena from the memory map
(core/arch/x86_64/uefi) and exits through isa-debug-exit, in debug and
release. Another target is an error."""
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
OVMF = [Path(p) for p in ('/usr/share/edk2/x64/OVMF_CODE.4m.fd', '/usr/share/OVMF/OVMF_CODE.fd',
                          '/usr/share/edk2-ovmf/x64/OVMF_CODE.fd', '/usr/share/ovmf/OVMF.fd')]
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


APP = '''use "heap/io"
use "heap/mem"
use arch "core/arch/x86_64"
use uefi "core/arch/x86_64/uefi"

firmware: uefi.System
// An address in data, which the firmware's relocation must fix.
greeting: []const u8 = "hello from the UEFI console\\r\\n"

export fn console "dyn_hook_console_write"(data: *const u8, size: usize) {
  bytes := #slice(data, size)
  for byte in bytes {
    for (arch.inb(0x3fd) & 0x20) == 0 {
    }
    arch.outb(0x3f8, byte)
  }
}

export fn exit "dyn_hook_exit"(status: i32) {
  arch.outb(0xf4, #cast(u8, status))
  for true {
    arch.hlt()
  }
}

export fn entry "efi_main"(image: usize, table: usize) usize {
  firmware = uefi.system(image, table)
  status := uefi.print(&firmware, greeting)
  io.println("dyn efi: console status {}", status)
  free := uefi.largest_free(&firmware)
  io.println("free memory {}", free.end - free.start > 16 * 1024 * 1024)
  mem.set_region(free.start, free.end)
  arena := mem.arena_alloc(1024 * 1024)
  bytes := mem.push_bytes(arena, 64)
  bytes[5] = 7
  io.println("arena byte {}", bytes[5])
  io.println("relocated {}", #cast(usize, &firmware) < 0x7f0000000000)
  exit(0x10)
  return 0
}
'''


def pe(path):
    data = Path(path).read_bytes()
    assert data[:2] == b'MZ'
    at = struct.unpack_from('<I', data, 0x3c)[0]
    assert data[at:at + 4] == b'PE\0\0'
    machine, count = struct.unpack_from('<HH', data, at + 4)
    optional = at + 24
    magic, = struct.unpack_from('<H', data, optional)
    entry, = struct.unpack_from('<I', data, optional + 16)
    base, section_align, file_align = struct.unpack_from('<QII', data, optional + 24)
    image_size, header_size = struct.unpack_from('<II', data, optional + 56)
    subsystem, = struct.unpack_from('<H', data, optional + 68)
    reloc_rva, reloc_size = struct.unpack_from('<II', data, optional + 112 + 40)
    sections = []
    for i in range(count):
        s = optional + 240 + 40 * i
        name = data[s:s + 8].rstrip(b'\0').decode()
        vsize, va, raw_size, raw = struct.unpack_from('<IIII', data, s + 8)
        flags, = struct.unpack_from('<I', data, s + 36)
        sections.append((name, va, vsize, raw, raw_size, flags))
    return data, dict(machine=machine, magic=magic, entry=entry, base=base, section_align=section_align,
                      file_align=file_align, image_size=image_size, header_size=header_size, subsystem=subsystem,
                      reloc=(reloc_rva, reloc_size), sections=sections)


def at_rva(data, sections, rva, size):
    for name, va, vsize, raw, raw_size, flags in sections:
        if va <= rva and rva + size <= va + raw_size:
            return data[raw + rva - va:raw + rva - va + size]
    return None


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    app = work / 'app'
    app.mkdir()
    (app / 'main.dyn').write_text(APP)
    shipped = ROOT / 'boards/uefi-x86_64.dcf'
    high = work / 'high.dcf'
    high.write_text(shipped.read_text().replace('origin = 0x400000', 'origin = 0x7f0000000000'))
    code = next((p for p in OVMF if p.exists()), None)
    qemu = shutil.which('qemu-system-x86_64')
    for mode, board in (([], shipped), (['--release'], shipped), ([], high), (['--release'], high)):
        disk = work / f'disk{len(mode)}{board.stem}'
        target = disk / 'EFI/BOOT/BOOTX64.EFI'
        target.parent.mkdir(parents=True)
        result = subprocess.run([DYN, 'build', app, '--board', board, *mode, '--quiet', '--output', target],
                                capture_output=True, text=True, timeout=180)
        expect(result.returncode == 0, f'build {mode}: {result.stderr}')
        if result.returncode:
            continue
        expect(Path(f'{target}.elf').exists(), 'the ELF is beside the application')
        data, h = pe(target)
        expect(h['machine'] == 0x8664 and h['magic'] == 0x20b and h['subsystem'] == 10, f'headers {h}')
        expect(h['base'] == (0x400000 if board == shipped else 0x7f0000000000) and h['section_align'] == 4096 and h['file_align'] == 512, f'alignment {h}')
        for name, va, vsize, raw, raw_size, flags in h['sections']:
            expect(va % 4096 == 0 and raw % 512 == 0 and va >= h['header_size'] and va + vsize <= h['image_size'],
                   f'section {name} at {va:#x}')
        stub = at_rva(data, h['sections'], h['entry'], 24)
        expect(stub is not None and stub[:12] == bytes([0x57, 0x56, 0x48, 0x83, 0xec, 0x08, 0x48, 0x89, 0xcf, 0x48,
                                                        0x89, 0xd6]) and stub[12] == 0xe8 and stub[-3:] == b'\x5e\x5f\xc3',
               f'entry stub {stub!r}')
        rva, size = h['reloc']
        blocks = at_rva(data, h['sections'], rva, size)
        count = 0
        at = 0
        while blocks is not None and at < size:
            page, block = struct.unpack_from('<II', blocks, at)
            for k in range((block - 8) // 2):
                entry, = struct.unpack_from('<H', blocks, at + 8 + 2 * k)
                if entry >> 12 == 0:
                    continue
                expect(entry >> 12 == 10, f'relocation type {entry >> 12}')
                value = at_rva(data, h['sections'], page + (entry & 4095), 8)
                address = struct.unpack('<Q', value)[0] if value else 0
                expect(h['base'] <= address <= h['base'] + h['image_size'], f'relocated value {address:#x}')
                count += 1
            at += block
        expect(count > 0, 'no base relocations')
        if code and qemu and board == high:
            variables = work / f'vars{len(mode)}.fd'
            shutil.copy(code.with_name(code.name.replace('CODE', 'VARS')) if 'CODE' in code.name else code, variables)
            out = subprocess.run([qemu, '-machine', 'q35', '-m', '256M', '-nographic', '-no-reboot', '-net', 'none',
                                  '-drive', f'if=pflash,format=raw,readonly=on,file={code}',
                                  '-drive', f'if=pflash,format=raw,file={variables}',
                                  '-drive', f'format=raw,file=fat:rw:{disk}',
                                  '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x04'],
                                 capture_output=True, text=True, timeout=120)
            text = out.stdout.replace('\r', '')
            expect(out.returncode == 33 and 'hello from the UEFI console\n' in text and
                   'dyn efi: console status 0\nfree memory true\narena byte 7\nrelocated true\n' in text,
                   f'OVMF {mode}: status {out.returncode} {text[-400:]!r}')
    rv = work / 'rv.dcf'
    rv.write_text((ROOT / 'boards/qemu-virt-riscv64.dcf').read_text().replace(
        'image { region = "ram" }', 'image { region = "ram", format = "efi" }'))
    result = subprocess.run([DYN, 'build', app, '--board', rv, '--quiet', '--output', work / 'x'],
                            capture_output=True, text=True, timeout=60)
    expect(result.returncode != 0 and 'an EFI application is for x86_64-none' in result.stderr, result.stderr)
    if not (code and qemu):
        print('uefi: no QEMU or OVMF; checked the image only')

if failures:
    sys.exit(1)
print('PASS uefi: PE32+ headers, sections, entry stub, base relocations, OVMF boot')
