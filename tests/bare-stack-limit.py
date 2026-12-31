#!/usr/bin/env python3
"""Bare-metal stack checks (RISC-V64, RISC-V32, Thumb) read dyn_stack_limit.

The program's weak default keeps the stock behaviour; core/embedded/stack
moves the bottom at run time (a deep recursion that fits the default stack
overflows a 64 KiB one); a strong definition linked in (as a kernel's start
file would provide) replaces the default; prologues load the word instead of
building a constant. Runs under qemu-system-riscv64/32 and qemu-system-arm
(mps2-an500, Cortex-M7) when installed, debug and release."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

PROGRAM = '''use "std/console"
use "core/embedded/stack"

fn descend(depth: usize) usize {
  frame: [256]u8
  frame[depth % 256] = 1
  if depth == 0 { return 0 }
  return descend(depth - 1) + #cast(usize, frame[depth % 256])
}

fn main() {
  console.println("default {}", stack.bottom() == BOTTOM)
  console.println("deep {}", descend(1000))
  STEP
  console.println("unreachable {}", descend(1000))
}
'''


def run(*command, check=True, timeout=120):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout.decode(errors="replace")}')
    return result


with tempfile.TemporaryDirectory(prefix='dyn-stack-limit-') as temporary:
    work = Path(temporary)
    BOARDS = {
        'riscv64-none': (['qemu-system-riscv64', '-machine', 'virt', '-bios', 'none'], 0x87f00000, 0x88000000),
        'riscv32-none': (['qemu-system-riscv32', '-machine', 'virt', '-bios', 'none'], 0x87f00000, 0x88000000),
        'thumbv7em-none': (['qemu-system-arm', '-machine', 'mps2-an500', '-semihosting-config',
                            'enable=on,target=native'], 0x20300000, 0x20400000),
    }
    for target, (board, bottom, top) in BOARDS.items():
        qemu = board[0]
        source = PROGRAM.replace('BOTTOM', hex(bottom))
        for mode in ([], ['--release']):
            app = work / f'{target}{"-release" if mode else ""}'
            app.mkdir()
            # 64 KiB below the stack top: 1000 frames of 256+ bytes do not fit.
            (app / 'main.dyn').write_text(source.replace('STEP', f'stack.set_bottom({hex(top)} - 65536)'))
            image = work / f'{app.name}.elf'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--output', image, *mode)
            symbols = run('llvm-objdump', '-t', image).stdout.decode()
            assert re.search(r'\bw\s+O \.data\s.*\bdyn_stack_limit$', symbols, re.M), symbols
            obj = work / f'{app.name}-object'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--emit-object', '--no-link',
                '--output', obj, *mode)
            text = run('llvm-objdump', '-dr', '--no-show-raw-insn', str(obj) + '.o').stdout.decode()
            if target.startswith('thumb'):
                assert 'R_ARM_THM_MOVW_ABS_NC\tdyn_stack_limit' in text, text[:2000]
                assert not re.search(r'movt\s+r12, #0x2030', text), 'prologue still builds the old constant'
            else:
                assert 'R_RISCV_PCREL_HI20\tdyn_stack_limit' in text, text[:2000]
                assert 'slli\tt1, t1, 0xc' not in text, 'prologue still builds the old constant'
            if shutil.which(qemu):
                command = [*board, '-nographic', '-kernel', image]
                result = run('timeout', '20', *command, check=False)
                output = result.stdout.decode(errors='replace')
                assert result.returncode == 104 and 'default true\ndeep 1000\n' in output.replace('\r', '') and \
                    'stack overflow' in output and 'unreachable' not in output, (target, mode, result.returncode, output)
        # A strong definition (a kernel's start file) replaces the weak default.
        app = work / f'{target}-strong'
        app.mkdir()
        strong = top - 65536
        (app / 'main.dyn').write_text(PROGRAM.replace('STEP', '').replace('BOTTOM', hex(strong)))
        word = '.dword' if '64' in target else '.word'
        # Thumb: say the object uses the hard-float calling convention (Tag_ABI_VFP_args).
        attributes = '.eabi_attribute 28, 1\n' if target.startswith('thumb') else ''
        (work / 'limit.S').write_text(f'{attributes}.data\n.globl dyn_stack_limit\ndyn_stack_limit:\n  {word} {hex(strong + 4096)}\n')
        arch = (['--target=riscv64-unknown-elf', '-march=rv64gc', '-mabi=lp64d'] if '64' in target else
                ['--target=thumbv7em-none-eabihf', '-mcpu=cortex-m7', '-mfloat-abi=hard', '-mfpu=fpv5-d16'] if target.startswith('thumb') else
                ['--target=riscv32-unknown-elf', '-march=rv32gc', '-mabi=ilp32d'])
        run('clang', *arch, '-c', work / 'limit.S', '-o', work / f'limit-{target}.o')
        image = work / f'{target}-strong.elf'
        run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--link', work / f'limit-{target}.o',
            '--output', image)
        if shutil.which(qemu):
            result = run('timeout', '20', *board, '-nographic', '-kernel', image, check=False)
            output = result.stdout.decode(errors='replace')
            assert result.returncode == 104 and 'default true\n' in output and 'stack overflow' in output, (target, output)
    # A context switch: set_bottom for a second stack, switch sp to it in
    # assembly, run there (fits), come back, then overflow it.
    SWITCH = {
        'riscv64-none': ('rv64', 'addi sp, sp, -16\n  sd ra, 8(sp)\n  sd s0, 0(sp)\n  mv s0, sp\n  mv sp, a0\n  jalr a1\n'
                                 '  mv sp, s0\n  ld s0, 0(sp)\n  ld ra, 8(sp)\n  addi sp, sp, 16\n  ret\n'),
        'riscv32-none': ('rv32', 'addi sp, sp, -16\n  sw ra, 12(sp)\n  sw s0, 8(sp)\n  mv s0, sp\n  mv sp, a0\n  jalr a1\n'
                                 '  mv sp, s0\n  lw s0, 8(sp)\n  lw ra, 12(sp)\n  addi sp, sp, 16\n  ret\n'),
        'thumbv7em-none': ('thumb', 'push {r4, lr}\n  mov r4, sp\n  mov sp, r0\n  blx r1\n  mov sp, r4\n  pop {r4, pc}\n'),
    }
    SWITCHED = """#file(raw)
use "std/console"
use "core/embedded/stack"

extern fn switch_call "switch_call"(top: usize, entry: fn() usize) usize

second: [8192]u64

fn descend(depth: usize) usize {
  frame: [256]u8
  frame[depth % 256] = 1
  if depth == 0 { return 0 }
  return descend(depth - 1) + #cast(usize, frame[depth % 256])
}

fn shallow() usize {
  return descend(100)
}

fn deep() usize {
  return descend(1000)
}

fn main() {
  base := #cast(usize, &second[0])
  top := base + #typeof([8192]u64).size
  home := stack.bottom()
  stack.set_bottom(base)
  value := switch_call(top, shallow)
  stack.set_bottom(home)
  console.println("switched {} {}", value, stack.bottom() == home)
  stack.set_bottom(base)
  console.println("unreachable {}", switch_call(top, deep))
}
"""
    for target, (kind, body) in SWITCH.items():
        board = BOARDS[target][0]
        directives = '.syntax unified\n.thumb\n.eabi_attribute 28, 1\n.text\n.globl switch_call\n.thumb_func\n' \
            if kind == 'thumb' else '.text\n.globl switch_call\n'
        (work / 'switch.S').write_text(f'{directives}switch_call:\n  {body}')
        arch = {'rv64': ['--target=riscv64-unknown-elf', '-march=rv64gc', '-mabi=lp64d'],
                'rv32': ['--target=riscv32-unknown-elf', '-march=rv32gc', '-mabi=ilp32d'],
                'thumb': ['--target=thumbv7em-none-eabihf', '-mcpu=cortex-m7', '-mfloat-abi=hard', '-mfpu=fpv5-d16']}[kind]
        run('clang', *arch, '-c', work / 'switch.S', '-o', work / f'switch-{target}.o')
        for mode in ([], ['--release']):
            app = work / f'{target}-switch{len(mode)}'
            app.mkdir()
            (app / 'main.dyn').write_text(SWITCHED)
            image = work / f'{app.name}.elf'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--link', work / f'switch-{target}.o',
                '--output', image, *mode)
            if shutil.which(board[0]):
                result = run('timeout', '20', *board, '-nographic', '-kernel', image, check=False)
                output = result.stdout.decode(errors='replace').replace('\r', '')
                assert result.returncode == 104 and 'switched 100 true\n' in output and 'stack overflow' in output and \
                    'unreachable' not in output, (target, mode, result.returncode, output)
print('PASS bare-metal stack checks load dyn_stack_limit on riscv64, riscv32 and Cortex-M7: weak default, '
      'set_bottom at run time, strong override, a context switch (debug/release)')
