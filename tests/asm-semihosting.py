#!/usr/bin/env python3
"""#asm: semihosting calls write the result register without naming it.

Thumb `bkpt`, AArch64 `hlt` and `brk` and RISC-V `ebreak` (the semihosting
traps) write r0, x0 or a0 in the instruction tables, and may write memory.
Before, a value could live in that register across a block that only named
the trap: kept's product came back as the semihosting result.

1. The tables, through build/asm-tool -w: what each trap and system call
   instruction writes on each kernel. x86-64 `syscall` writes rax, rcx and
   r11 on Linux, rdx too on macOS and an unknown kernel, rdx and r8-r10 on
   Windows; AArch64 `svc` x0 on Linux (x1 too elsewhere, x1-x17 on
   Windows); `hvc` and `smc` x0-x17 everywhere (SMCCC 1.0 and 1.2 firmware,
   docs/guide/bare-metal.md "Firmware calls"); RISC-V `ecall` a0 on Linux,
   a0 and a1 under SBI.
2. On QEMU (semihosting on), release and debug: a product kept across a
   SYS_CLOCK call (op 0x10 in the first argument register) comes back
   intact on thumbv7em-none, riscv64-none and, when qemu-system-aarch64 is
   found (tests/qemu_find.py), aarch64-none."""
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
from qemu_find import find_qemu

# Overflow checks are on by default. This test is about the code the optimizer
# and backend emit for arithmetic that may wrap, so its builds pass
# --no-check-overflow and keep testing what they tested before the default
# changed.
ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())
TOOL = BUILD / 'asm-tool'

# (arch, kernel, block) -> registers written (bit per register) and memory.
WRITES = [
    ('x86_64', 'linux', 'syscall', 0x803),
    ('x86_64', 'darwin', 'syscall', 0x807),
    ('x86_64', 'none', 'syscall', 0x807),
    ('x86_64', 'windows', 'syscall', 0xf07),
    ('aarch64', 'linux', 'svc #0', 0x1),
    ('aarch64', 'darwin', 'svc #0x80', 0x3),
    ('aarch64', 'none', 'svc #0', 0x3),
    ('aarch64', 'windows', 'svc #0', 0x3ffff),
    ('aarch64', 'linux', 'hvc #0', 0x3ffff),
    ('aarch64', 'none', 'smc #0', 0x3ffff),
    ('aarch64', 'none', 'hlt #0xf000', 0x1),
    ('aarch64', 'none', 'brk #0', 0x1),
    ('riscv64', 'linux', 'ecall', 0x400),
    ('riscv64', 'none', 'ecall', 0xc00),
    ('riscv64', 'none', 'slli zero, zero, 31\nebreak\nsrai zero, zero, 7', 0x400),
    ('riscv32', 'none', 'ebreak', 0x400),
    ('thumbv7em', 'none', 'bkpt 0xab', 0x1),
    ('thumbv7em', 'none', 'svc 0', 0x1),
]

PROGRAM = '''#file(raw)
use "std/console"

// Through a pointer, so kept is not inlined: a arrives in the first
// argument register, which is also the semihosting operation (0x10,
// SYS_CLOCK), and r is the result, which belongs in that register unless
// the block writes it.
fn kept(a: %T, b: %T) %T {
  r := a * b
  #asm({
%BLOCK%
  })
  return r
}

through: fn(%T, %T) %T = kept

fn main() {
  console.println("{}", through(16, 1))
}
'''
TRAPS = {
    'thumbv7em-none': ('u32', ['"bkpt 0xab"']),
    'riscv64-none': ('u64', ['"slli zero, zero, 31"', '"ebreak"', '"srai zero, zero, 7"']),
    'aarch64-none': ('u64', ['"hlt #0xf000"']),
}
SEMIHOSTING = ['-semihosting-config', 'enable=on,target=native', '-nographic']
MACHINES = {
    'thumbv7em-none': ('arm', ['-machine', 'mps2-an500']),
    'riscv64-none': ('riscv64', ['-machine', 'virt', '-bios', 'none']),
    'aarch64-none': ('aarch64', ['-machine', 'virt', '-cpu', 'cortex-a72', '-nic', 'none']),
}


def run_guest(command):
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               stdin=subprocess.DEVNULL, start_new_session=True)
    try:
        output, _ = process.communicate(timeout=60)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.communicate()
        raise SystemExit(f'FAIL QEMU guest did not exit within 60 seconds: {command}')
    return process.returncode, output.decode(errors='replace').replace('\r\n', '\n')


if not TOOL.exists():
    subprocess.run([sys.executable, ROOT / 'tools/build.py', 'asm-tool'], check=True, capture_output=True)
for arch, kernel, block, expected in WRITES:
    result = subprocess.run([TOOL, arch, '-w', kernel], input=block, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, (arch, block, result.stdout, result.stderr)
    writes, memory = result.stdout.split()
    assert int(writes, 16) == expected, (arch, kernel, block, writes, hex(expected))
    assert memory == '3', (arch, block, memory)

ran, skipped = [], []
with tempfile.TemporaryDirectory(prefix='dyn-asm-semihosting-') as directory:
    work = Path(directory)
    for target, (kind, lines) in TRAPS.items():
        program, options = MACHINES[target]
        qemu = find_qemu(program)
        if not qemu:
            skipped.append(target)
            continue
        source = work / target
        source.mkdir()
        block = '\n'.join('    ' + line for line in lines)
        (source / 'main.dyn').write_text(PROGRAM.replace('%T', kind).replace('%BLOCK%', block))
        for mode in ([], ['--release']):
            image = work / f'{target}-{len(mode)}.elf'
            subprocess.run([DYN, 'build', '--no-check-overflow', str(source), '--target', target, '--no-cache', '--quiet',
                            '--output', str(image), *mode], check=True, timeout=120)
            status, output = run_guest([*qemu, *options, *SEMIHOSTING, '-kernel', str(image)])
            assert status == 0 and output == '16\n', (target, mode, status, output)
        ran.append(target)
print(f'PASS asm semihosting: table writes on each kernel; kept values across the trap on '
      f'{", ".join(ran) or "no QEMU"}' + (f' (SKIP {", ".join(skipped)}: no QEMU)' if skipped else ''))
