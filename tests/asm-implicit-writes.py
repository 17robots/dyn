#!/usr/bin/env python3
"""#asm: the registers a system call instruction writes without naming them.

The instruction tables now record that x86-64 `syscall` writes rax (and
rdx on macOS) besides rcx and r11, AArch64 `svc` writes x0 and x1 (`hvc`
and `smc` x0-x3), RISC-V `ecall` writes a0 and a1, Thumb `svc` r0 and x86
`int` rax. Before, a value could live in x0 or a0 across a block that only
named the number register (`mov x8, {}` then `svc #0`) and came back as the
kernel's result. With the result register recorded, std/os/linux/sys's
`raw0` (no argument to move into x0 or a0) also runs in place on AArch64 and
RISC-V64 in release builds, as raw1-raw5 already did.

Runs Linux getpid under qemu-user (and natively on x86-64), debug and
release, with values live in the written registers across the block."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from asm_targets import TARGETS, available, build

PROGRAMS = {
    # A result computed before the block, headed for the register the
    # instruction writes; it must survive.
    'aarch64': '''
#file(raw)
fn kept(a: u64, b: u64) u64 {
  r := a * b
  #asm({
    "mov x8, #172"
    "svc #0"
  })
  return r
}
''',
    'riscv64': '''
#file(raw)
fn kept(a: u64, b: u64) u64 {
  r := a * b
  #asm({
    "li a7, 172"
    "ecall"
  })
  return r
}
''',
    'x86_64': '''
#file(raw)
fn kept(a: u64, b: u64, c: u64, d: u64) u64 {
  r := a * b + c + d
  #asm({
    "mov eax, 39"
    "syscall"
  })
  return r
}
''',
}

MAIN = '''use "std/console"
use sys "std/os/linux/sys"
%KEPT%
// Called through a pointer, so it is not inlined and keeps its result in
// the result register across the block.
through: %TYPE% = kept
fn main() {
  total: u64 = 0
  for i: u64 in 0..4 {
    total += %CALL%
  }
  p := sys.syscall0(sys.Getpid)
  q := sys.syscall0(sys.Getpid)
  console.println("{} {}", total, p == q && p > 0)
}
'''
CALLS = {'aarch64': 'through(i + 1000, 7)', 'riscv64': 'through(i + 1000, 7)', 'x86_64': 'through(i + 1000, 7, 0, 0)'}
TYPES = {'aarch64': 'fn(u64, u64) u64', 'riscv64': 'fn(u64, u64) u64', 'x86_64': 'fn(u64, u64, u64, u64) u64'}
EXPECTED = f'{sum((i + 1000) * 7 for i in range(4))} true\n'

ran = []
with tempfile.TemporaryDirectory(prefix='dyn-asm-implicit-') as directory:
    for arch, kept in PROGRAMS.items():
        if not available(arch):
            print(f'SKIP {arch}: not available here')
            continue
        source = MAIN.replace('%KEPT%', kept).replace('%CALL%', CALLS[arch]).replace('%TYPE%', TYPES[arch])
        for mode in ('--debug', '--release'):
            program = build(arch, source, mode, directory)
            emulator = TARGETS[arch][1]
            result = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=60)
            assert result.returncode == 0 and result.stdout == EXPECTED, (arch, mode, result.stdout, result.stderr)
            # raw0 (getpid) runs in place in main in release builds.
            objdump = shutil.which('llvm-objdump')
            if mode == '--release' and objdump:
                listing = subprocess.run([objdump, '-d', str(program)], capture_output=True, text=True, check=True).stdout
                found = re.search(r'<main>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
                assert found, arch
                assert 'raw0' not in found.group(1), (arch, found.group(1))
        ran.append(arch)
print('PASS asm implicit writes:', ' '.join(ran))
