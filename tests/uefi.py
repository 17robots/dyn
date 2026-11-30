#!/usr/bin/env python3
"""image.format = "efi": an x86_64-none build is a PE32+ EFI application.

Dyn's UEFI start runtime (the shipped uefi-x86_64 board, runtime "dyn"): a
program with main prints to the firmware console, takes an arena from the
heap boot services gave it and reads the system table through
uefi.firmware(); under OVMF it returns to the firmware's boot manager with
EFI_SUCCESS, a panic prints its message (and trace in debug) and returns
an error status with 101 in it (BdsDxe reports it), and a stack overflow
on the runtime's stack prints `stack overflow` and returns 104. Debug and
release, the image linked far above RAM.

Runtime "none" (a copy of the board with entry efi_main):

The headers say PE32+, EFI application, x86-64; every section is on a page
in memory and on 512 bytes in the file; the entry is the linker's stub
(Microsoft x64 to System V: rdi and rsi saved, rcx and rdx moved, a call to
efi_main); every base relocation is a DIR64 whose 8 bytes hold an address
of the image. Under QEMU with OVMF (when both are installed) the program,
linked far above RAM so that the firmware must relocate it, writes to the
firmware console, takes an arena from the memory map
(core/arch/x86_64/uefi) and exits through isa-debug-exit, in debug and
release. Another target is an error.

aarch64-none (the shipped uefi-aarch64 board): the same programs build as
PE32+ for ARM64 (machine 0xaa64) whose entry is one branch to _start (the
firmware calls with AAPCS64), with DIR64 base relocations; under
qemu-system-aarch64 with EDK2's QEMU_EFI.fd (QEMU_AARCH64 and AAVMF name
others) the runtime programs print, take the boot-services heap, read
uefi.firmware() through core/arch/aarch64/uefi and return EFI_SUCCESS,
101 after a panic or 104 after a stack overflow, debug and release, linked
far above RAM; an efi_main program under runtime "none" prints through
uefi.print and returns."""
import os
from pathlib import Path
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
QEMU_AARCH64 = os.environ.get('QEMU_AARCH64') or shutil.which('qemu-system-aarch64')
AAVMF = [Path(p) for p in (os.environ.get('AAVMF', ''), '/usr/share/edk2/aarch64/QEMU_EFI.fd',
                           '/usr/share/qemu-efi-aarch64/QEMU_EFI.fd', '/usr/share/AAVMF/AAVMF_CODE.fd',
                           '/usr/share/edk2-armvirt/aarch64/QEMU_EFI.fd') if p]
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


MAIN = '''use io "heap/io"
use mem "heap/mem"
use uefi "core/arch/x86_64/uefi"

fn main() {
  io.println("hello from the Dyn UEFI runtime")
  arena := mem.arena_alloc(64 * 1024 * 1024)
  bytes := mem.push_bytes(arena, 64)
  bytes[5] = 7
  io.println("arena byte {}", bytes[5])
  firmware := uefi.firmware()
  io.println("firmware {} {}", firmware.image != 0, firmware.table != 0)
  io.println("relocated {}", #cast(usize, &firmware) < 0x7f0000000000)
}
'''

PANIC = '''use io "heap/io"

fn inner(n: u32) u32 {
  if n == 3 { #panic("uefi boom") }
  return n
}

fn main() {
  io.println("{}", inner(3))
}
'''

OVERFLOW = '''use io "heap/io"

fn deep(n: u64) u64 {
  buffer: [256]u64
  buffer[n % 256] = n
  return deep(n + 1) + buffer[3]
}

fn main() {
  io.println("{}", deep(0))
}
'''


def boot_until_done(qemu, code, variables, disk, command=None):
    """Boots disk under OVMF (or command) until the boot manager moves on
    from it, and returns the console text. The runtime returns to the
    firmware, so QEMU keeps running: stop it once BdsDxe has reported the
    boot option."""
    process = subprocess.Popen(command or [qemu, '-machine', 'q35', '-m', '256M', '-nographic', '-no-reboot', '-net', 'none',
                                           '-drive', f'if=pflash,format=raw,readonly=on,file={code}',
                                           '-drive', f'if=pflash,format=raw,file={variables}',
                                           '-drive', f'format=raw,file=fat:rw:{disk}'],
                               stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    text = b''
    deadline = time.monotonic() + 120
    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([process.stdout], [], [], 1)
            if ready:
                chunk = process.stdout.read1(4096)
                if not chunk:
                    break
                text += chunk
            if b'starting Boot0000' in text or b'No bootable option' in text:
                break
    finally:
        process.kill()
        process.wait()
    return re.sub(r'\x1b\[[0-9;]*[A-Za-z]', '', text.decode(errors='replace').replace('\r', ''))


def aarch64_boot(firmware, disk, work, label):
    """Boots disk on QEMU's virt board under EDK2 for AArch64: QEMU_EFI.fd as
    -bios, or a 64 MiB AAVMF_CODE.fd as flash with a copy of its variables."""
    command = [QEMU_AARCH64, '-machine', 'virt', '-cpu', 'cortex-a72', '-m', '512M', '-nographic', '-no-reboot',
               '-net', 'none', '-drive', f'if=none,format=raw,file=fat:rw:{disk},id=disk',
               '-device', 'virtio-blk-device,drive=disk']
    if firmware.stat().st_size == 64 * 1024 * 1024:
        variables = work / f'aavmf-vars-{label}.fd'
        shutil.copy(firmware.with_name(firmware.name.replace('CODE', 'VARS')), variables)
        command += ['-drive', f'if=pflash,format=raw,readonly=on,file={firmware}',
                    '-drive', f'if=pflash,format=raw,file={variables}']
    else:
        command += ['-bios', str(firmware)]
    return boot_until_done(None, None, None, None, command)


AARCH64_MAIN = '''use io "heap/io"
use mem "heap/mem"
use uefi "core/arch/aarch64/uefi"

// An address in data, which the firmware's relocation must fix.
greeting: []const u8 = "hello from the UEFI console\\r\\n"

fn main() {
  io.println("hello from the Dyn UEFI runtime")
  arena := mem.arena_alloc(64 * 1024 * 1024)
  bytes := mem.push_bytes(arena, 64)
  bytes[5] = 7
  io.println("arena byte {}", bytes[5])
  firmware := uefi.firmware()
  io.println("firmware {} {}", firmware.image != 0, firmware.table != 0)
  status := uefi.print(&firmware, greeting)
  free := uefi.largest_free(&firmware)
  io.println("console status {} free {}", status, free.end - free.start > 1024 * 1024)
  io.println("relocated {}", #cast(usize, &firmware) < 0x7f0000000000)
}
'''

AARCH64_APP = '''use io "heap/io"
use mem "heap/mem"
use uefi "core/arch/aarch64/uefi"

firmware: uefi.System

export fn console "dyn_hook_console_write"(data: *const u8, size: usize) {
  _ = uefi.print(&firmware, #slice(data, size))
}

export fn entry "efi_main"(image: usize, table: usize) usize {
  firmware = uefi.system(image, table)
  io.println("dyn efi_main on aarch64\\r")
  free := uefi.largest_free(&firmware)
  mem.set_region(free.start, free.end)
  arena := mem.arena_alloc(1024 * 1024)
  bytes := mem.push_bytes(arena, 64)
  bytes[5] = 9
  io.println("arena byte {}\\r", bytes[5])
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
    # The efi_main program runs with runtime "none" on copies of the board.
    shipped = work / 'none.dcf'
    shipped.write_text((ROOT / 'boards/uefi-x86_64.dcf').read_text() + 'runtime = "none"\nentry = "efi_main"\n')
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
    # Dyn's UEFI start runtime: the shipped board, and the image far above RAM.
    runtime_high = work / 'runtime-high.dcf'
    runtime_high.write_text((ROOT / 'boards/uefi-x86_64.dcf').read_text().replace('origin = 0x400000',
                                                                                 'origin = 0x7f0000000000'))
    for name, source in (('main', MAIN), ('panic', PANIC), ('overflow', OVERFLOW)):
        (work / name).mkdir()
        (work / name / 'main.dyn').write_text(source)
        for mode in ([], ['--release']):
            for board in ('uefi-x86_64', runtime_high):
                label = f'runtime {name} {"release" if mode else "debug"} {"high" if board == runtime_high else "shipped"}'
                disk = work / f'disk-{name}{len(mode)}{board == runtime_high}'
                target = disk / 'EFI/BOOT/BOOTX64.EFI'
                target.parent.mkdir(parents=True)
                result = subprocess.run([DYN, 'build', work / name, '--board', board, *mode, '--quiet', '--output',
                                         target], capture_output=True, text=True, timeout=180)
                expect(result.returncode == 0, f'{label}: build {result.stderr}')
                if result.returncode:
                    continue
                data, h = pe(target)
                stub = at_rva(data, h['sections'], h['entry'], 24)
                expect(stub is not None and stub[12] == 0xe8, f'{label}: entry stub')
                if not (code and qemu and board == runtime_high):
                    continue
                Path(f'{target}.elf').unlink()
                variables = work / f'vars-{name}{len(mode)}.fd'
                shutil.copy(code.with_name(code.name.replace('CODE', 'VARS')) if 'CODE' in code.name else code, variables)
                text = boot_until_done(qemu, code, variables, disk)
                failed = re.search(r'failed to start Boot0002 .*: ([0-9A-Fa-f]+)', text)
                status = int(failed.group(1), 16) if failed else 0
                if name == 'main':
                    expect(status == 0 and 'hello from the Dyn UEFI runtime\narena byte 7\nfirmware true true\n'
                           'relocated true\n' in text, f'{label}: {text[-600:]!r}')
                elif name == 'panic':
                    expect(status == 101 and 'uefi boom\n' in text and ('at inner (' in text) == (not mode),
                           f'{label}: {text[-600:]!r}')
                else:
                    expect(status == 104 and 'stack overflow\n' in text, f'{label}: {text[-600:]!r}')
                print(f'uefi: {label}: status {status}', flush=True)
    # AArch64: the shipped uefi-aarch64 board, and the image far above RAM.
    firmware = next((p for p in AAVMF if p.exists()), None)
    arm_high = work / 'arm-high.dcf'
    arm_high.write_text((ROOT / 'boards/uefi-aarch64.dcf').read_text().replace('origin = 0x400000',
                                                                             'origin = 0x7f0000000000'))
    arm_none = work / 'arm-none.dcf'
    arm_none.write_text(arm_high.read_text() + 'runtime = "none"\nentry = "efi_main"\n')
    for name, source in (('arm-main', AARCH64_MAIN), ('arm-panic', PANIC), ('arm-overflow', OVERFLOW),
                         ('arm-app', AARCH64_APP)):
        (work / name).mkdir()
        (work / name / 'main.dyn').write_text(source)
        for mode in ([], ['--release']):
            for board in ('uefi-aarch64', arm_high) if name != 'arm-app' else (arm_none,):
                high = board != 'uefi-aarch64'
                label = f'aarch64 {name} {"release" if mode else "debug"} {"high" if high else "shipped"}'
                disk = work / f'disk-{name}{len(mode)}{high}'
                target = disk / 'EFI/BOOT/BOOTAA64.EFI'
                target.parent.mkdir(parents=True)
                result = subprocess.run([DYN, 'build', work / name, '--board', board, *mode, '--quiet', '--output',
                                         target], capture_output=True, text=True, timeout=180)
                expect(result.returncode == 0, f'{label}: build {result.stderr}')
                if result.returncode:
                    continue
                data, h = pe(target)
                expect(h['machine'] == 0xaa64 and h['magic'] == 0x20b and h['subsystem'] == 10, f'{label}: headers {h}')
                expect(h['base'] == (0x7f0000000000 if high else 0x400000) and h['section_align'] == 4096,
                       f'{label}: base {h}')
                for section, va, vsize, raw, raw_size, flags in h['sections']:
                    expect(va % 4096 == 0 and raw % 512 == 0 and va + vsize <= h['image_size'],
                           f'{label}: section {section} at {va:#x}')
                # The entry is one b to the program's entry (_start or efi_main).
                stub = at_rva(data, h['sections'], h['entry'], 4)
                word = struct.unpack('<I', stub)[0] if stub else 0
                offset = ((word & 0x3ffffff) ^ 0x2000000) - 0x2000000
                expect(word >> 26 == 5 and at_rva(data, h['sections'], h['entry'] + 4 * offset, 4) is not None,
                       f'{label}: entry stub {word:#x}')
                rva, size = h['reloc']
                blocks = at_rva(data, h['sections'], rva, size)
                count = at = 0
                while blocks is not None and at < size:
                    page, block = struct.unpack_from('<II', blocks, at)
                    for k in range((block - 8) // 2):
                        entry, = struct.unpack_from('<H', blocks, at + 8 + 2 * k)
                        if entry >> 12 == 0:
                            continue
                        value = at_rva(data, h['sections'], page + (entry & 4095), 8)
                        address = struct.unpack('<Q', value)[0] if value else 0
                        expect(entry >> 12 == 10 and h['base'] <= address <= h['base'] + h['image_size'],
                               f'{label}: relocation {entry:#x} value {address:#x}')
                        count += 1
                    at += block
                expect(count > 0, f'{label}: no base relocations')
                if not (firmware and QEMU_AARCH64 and high):
                    continue
                Path(f'{target}.elf').unlink()
                text = aarch64_boot(firmware, disk, work, f'{name}{len(mode)}')
                failed = re.search(r'failed to start Boot0002 .*: ([0-9A-Fa-f]+)', text)
                status = int(failed.group(1), 16) if failed else 0
                if name == 'arm-main':
                    expect(status == 0 and 'hello from the Dyn UEFI runtime\narena byte 7\nfirmware true true\n'
                           'hello from the UEFI console\nconsole status 0 free true\nrelocated true\n' in text,
                           f'{label}: {text[-600:]!r}')
                elif name == 'arm-panic':
                    expect(status == 101 and 'uefi boom\n' in text and ('at inner (' in text) == (not mode),
                           f'{label}: {text[-600:]!r}')
                elif name == 'arm-overflow':
                    expect(status == 104 and 'stack overflow\n' in text, f'{label}: {text[-600:]!r}')
                else:
                    expect(status == 0 and 'dyn efi_main on aarch64\narena byte 9\n' in text, f'{label}: {text[-600:]!r}')
                print(f'uefi: {label}: status {status}', flush=True)
    if not (firmware and QEMU_AARCH64):
        print('uefi: no qemu-system-aarch64 or AArch64 EDK2; checked the aarch64 images only')
    rv = work / 'rv.dcf'
    rv.write_text((ROOT / 'boards/qemu-virt-riscv64.dcf').read_text().replace(
        'image { region = "ram" }', 'image { region = "ram", format = "efi" }'))
    result = subprocess.run([DYN, 'build', app, '--board', rv, '--quiet', '--output', work / 'x'],
                            capture_output=True, text=True, timeout=60)
    expect(result.returncode != 0 and 'an EFI application is for x86_64-none or aarch64-none' in result.stderr,
           result.stderr)
    if not (code and qemu):
        print('uefi: no QEMU or OVMF; checked the image only')

if failures:
    sys.exit(1)
print('PASS uefi: PE32+ headers, sections, entry stub, base relocations, OVMF boot; the UEFI start runtime '
      '(console, heap, firmware(), exit status, panic, stack overflow); the same on aarch64 under EDK2')
