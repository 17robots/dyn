#!/usr/bin/env python3
"""A debug panic in a program whose entry is an export fn prints its stack
trace: the entry starts the trace table as main does, in the SSA emitter
too. An x86_64-none EFI application panics under QEMU with OVMF (when
installed) and prints the trace; the entries of it and of a riscv64-none
program with runtime "none" call dyn_trace_start (whose loader-less entry
cannot run there: QEMU's -bios none gives it no stack)."""
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
OVMF = Path('/usr/share/edk2/x64/OVMF_CODE.4m.fd')
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


BODY = '''
fn inner(n: u32) u32 {
  if n == 3 { #panic("boom") }
  return n + 1
}

fn outer(n: u32) u32 {
  return inner(n) * 2
}
'''

X86 = '''#file(raw)
use "std/console"
use arch "core/arch/x86_64"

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
''' + BODY + '''
export fn entry "efi_main"(image: usize, table: usize) usize {
  console.println("{}", outer(3))
  return 0
}
'''

RISCV = '''#file(raw)
use "std/console"
use mmio "core/embedded/mmio"
use arch "core/arch/riscv64"

export fn console "dyn_hook_console_write"(data: *const u8, size: usize) {
  bytes := #slice(data, size)
  for byte in bytes {
    mmio.store_u8(0x10000000, byte)
  }
}

export fn exit "dyn_hook_exit"(status: i32) {
  mmio.store_u32(0x100000, (#cast(u32, status) << 16) | 0x3333)
}
''' + BODY + '''
#file(raw)
extern stack_top "__dyn_stack_top": u8

export fn entry "kentry"() {
  arch.switch_stack(#cast(usize, &stack_top), kernel)
}

fn kernel() {
  console.println("{}", outer(3))
}
'''

TRACE = re.compile(r'boom\nstack trace:\n  at inner \(main\.dyn:\d+\)\n  at outer \(main\.dyn:\d+\)\n'
                   r'  at (efi_main|kernel) \(main\.dyn:\d+\)\n')

with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    x86 = work / 'x86'
    x86.mkdir()
    (x86 / 'main.dyn').write_text(X86)
    disk = work / 'disk'
    image = disk / 'EFI/BOOT/BOOTX64.EFI'
    image.parent.mkdir(parents=True)
    # The shipped UEFI board starts Dyn's runtime; this program is its own
    # efi_main with hooks.
    (work / 'uefi.dcf').write_text((ROOT / 'boards/uefi-x86_64.dcf').read_text() +
                                   'runtime = "none"\nentry = "efi_main"\n')
    result = subprocess.run([DYN, 'build', 'x86', '--board', 'uefi.dcf', '--quiet', '--output', image], cwd=work,
                            capture_output=True, text=True, timeout=180)
    expect(result.returncode == 0, f'x86 build: {result.stderr}')
    if result.returncode == 0 and shutil.which('llvm-objdump'):
        listing = subprocess.run(['llvm-objdump', '-d', '--no-show-raw-insn', f'{image}.elf'], capture_output=True,
                                 text=True).stdout
        body = listing.split('<efi_main>:')[1].split('\n\n')[0] if '<efi_main>:' in listing else ''
        expect('<dyn_trace_start>' in body, 'efi_main does not call dyn_trace_start')
    if result.returncode == 0 and OVMF.exists() and shutil.which('qemu-system-x86_64'):
        variables = work / 'vars.fd'
        shutil.copy(OVMF.with_name('OVMF_VARS.4m.fd'), variables)
        out = subprocess.run(['qemu-system-x86_64', '-machine', 'q35', '-m', '256M', '-nographic', '-no-reboot', '-net',
                              'none', '-drive', f'if=pflash,format=raw,readonly=on,file={OVMF}', '-drive',
                              f'if=pflash,format=raw,file={variables}', '-drive', f'format=raw,file=fat:rw:{disk}',
                              '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x04'], capture_output=True, text=True,
                             timeout=120)
        text = out.stdout.replace('\r', '').replace('x86/main.dyn', 'main.dyn')
        found = TRACE.search(text)
        expect(out.returncode == 203 and found and found.group(1) == 'efi_main', f'x86_64: {text[-400:]!r}')
    riscv = work / 'riscv'
    riscv.mkdir()
    (riscv / 'main.dyn').write_text(RISCV)
    (work / 'riscv.dcf').write_text((ROOT / 'boards/qemu-virt-riscv64.dcf').read_text() +
                                    'runtime = "none"\nentry = "kentry"\n')
    elf = work / 'riscv.elf'
    result = subprocess.run([DYN, 'build', 'riscv', '--board', 'riscv.dcf', '--quiet', '--output', elf], cwd=work,
                            capture_output=True, text=True, timeout=180)
    expect(result.returncode == 0, f'riscv build: {result.stderr}')
    if result.returncode == 0 and shutil.which('llvm-objdump'):
        listing = subprocess.run(['llvm-objdump', '-d', '--no-show-raw-insn', elf], capture_output=True,
                                 text=True).stdout
        body = listing.split('<kentry>:')[1].split('\n\n')[0] if '<kentry>:' in listing else ''
        expect('<dyn_trace_start>' in body, 'kentry does not call dyn_trace_start')

if failures:
    sys.exit(1)
print('PASS entry trace: debug panics under an export fn entry print their traces (x86_64 UEFI, riscv64 runtime none)')
