#!/usr/bin/env python3
"""RISC-V bare-metal stack checks read the limit from dyn_stack_limit.

The program's weak default keeps the stock behaviour; core/embedded/stack
moves the bottom at run time (a deep recursion that fits the default stack
overflows a 64 KiB one); a strong definition linked in (as a kernel's start
file would provide) replaces the default; prologues load the word instead of
building a constant. Runs under qemu-system-riscv64/32 when installed."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

PROGRAM = '''use "heap/io"
use "core/embedded/stack"

fn descend(depth: usize) usize {
  frame: [256]u8
  frame[depth % 256] = 1
  if depth == 0 { return 0 }
  return descend(depth - 1) + #cast(usize, frame[depth % 256])
}

fn main() {
  io.println("default {}", stack.bottom() == 0x87f00000)
  io.println("deep {}", descend(1000))
  STEP
  io.println("unreachable {}", descend(1000))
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
    for target, qemu in (('riscv64-none', 'qemu-system-riscv64'), ('riscv32-none', 'qemu-system-riscv32')):
        for mode in ([], ['--release']):
            app = work / f'{target}{"-release" if mode else ""}'
            app.mkdir()
            # 64 KiB below the stack top: 1000 frames of 256+ bytes do not fit.
            (app / 'main.dyn').write_text(PROGRAM.replace('STEP', 'stack.set_bottom(0x88000000 - 65536)'))
            image = work / f'{app.name}.elf'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--output', image, *mode)
            symbols = run('llvm-objdump', '-t', image).stdout.decode()
            assert re.search(r'\bw\s+O \.data\s.*\bdyn_stack_limit$', symbols, re.M), symbols
            obj = work / f'{app.name}-object'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--emit-object', '--no-link',
                '--output', obj, *mode)
            text = run('llvm-objdump', '-dr', '--no-show-raw-insn', str(obj) + '.o').stdout.decode()
            assert 'R_RISCV_PCREL_HI20\tdyn_stack_limit' in text, text[:2000]
            assert 'slli\tt1, t1, 0xc' not in text, 'prologue still builds the old constant'
            if shutil.which(qemu):
                bits = '64' if '64' in target else '32'
                command = [qemu, '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel', image]
                result = run('timeout', '20', *command, check=False)
                output = result.stdout.decode(errors='replace')
                assert result.returncode == 104 and 'default true\ndeep 1000\n' in output and \
                    'stack overflow' in output and 'unreachable' not in output, (target, mode, result.returncode, output)
        # A strong definition (a kernel's start file) replaces the weak default.
        app = work / f'{target}-strong'
        app.mkdir()
        (app / 'main.dyn').write_text(PROGRAM.replace('STEP', '').replace('stack.bottom() == 0x87f00000',
                                                                          'stack.bottom() == 0x87ff0000'))
        word = '.dword' if '64' in target else '.word'
        (work / 'limit.S').write_text(f'.data\n.globl dyn_stack_limit\ndyn_stack_limit:\n  {word} 0x87ff1000\n')
        arch = ['--target=riscv64-unknown-elf', '-march=rv64gc', '-mabi=lp64d'] if '64' in target else ['--target=riscv32-unknown-elf', '-march=rv32gc', '-mabi=ilp32d']
        run('clang', *arch, '-c', work / 'limit.S', '-o', work / f'limit-{target}.o')
        image = work / f'{target}-strong.elf'
        run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--link', work / f'limit-{target}.o',
            '--output', image)
        if shutil.which(qemu):
            result = run('timeout', '20', qemu, '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel', image,
                         check=False)
            output = result.stdout.decode(errors='replace')
            assert result.returncode == 104 and 'default true\n' in output and 'stack overflow' in output, (target, output)
print('PASS RISC-V stack checks load dyn_stack_limit: weak default, set_bottom at run time, strong override')
