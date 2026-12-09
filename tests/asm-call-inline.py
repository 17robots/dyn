#!/usr/bin/env python3
"""A call of an asm-only function that ends in `ret` runs its block in place
in release builds (SSA).

The arguments go into the registers the parameters arrive in, the result
comes from the ABI result register, and only the registers the block
writes are clobbered. std/os/linux/sys's raw0..raw5 system call stubs
expand to their moves and the `syscall`, `svc` or `ecall`; a stub that
reads the stack (raw6's seventh argument, `third_on_stack` here) stays a
call.

Checked:
- x86-64: output of a loop that keeps values live across expansions that
  write rcx, rdx and r8-r11 matches the tree emitter (DYN_NO_SSA=1) and a
  debug build; main calls neither `mix`, `raw0` nor `raw3` and runs
  `syscall` itself; `third_on_stack` is still called;
- aarch64 and riscv64 under qemu-user, when installed: raw0 and raw3 expand
  (`svc` / `ecall` in main) and the program still writes and exits right."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile

# Overflow checks are on by default. This test is about the code the optimizer
# and backend emit for arithmetic that may wrap, so its builds pass
# --no-check-overflow and keep testing what they tested before the default
# changed.
ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DEBUG = str(Path(os.environ.get('DYN_DEBUG', ROOT / 'build/dyn')).resolve())
SOURCE = '''use "std/console"
use sys "std/os/linux/sys"

// Names its registers and clobbers rcx, rdx and r8-r11, which the caller
// keeps values in across the expansion.
fn mix(a: u64, b: u64, c: u64) u64 {
  #asm({
    "mov rcx, rdi"
    "mov rdx, rsi"
    "mov r8, rdx"
    "mov r9, rcx"
    "mov r10, r8"
    "mov r11, r9"
    "lea rax, [rcx + rdx * 2]"
    "add rax, r10"
    "add rax, r11"
    "imul rax, rdx"
    "ret"
  })
}

// Reads its third argument from where the call leaves it; never inlined.
fn third_on_stack(a: u64, b: u64, c: u64, d: u64, e: u64, f: u64, g: u64) u64 {
  #asm({
    "mov rax, qword ptr [rsp + 8]"
    "ret"
  })
}

fn main() {
  data: [6]u8 = [111, 107, 32, 115, 121, 115]
  written: isize = 0
  total: u64 = 0
  carried: u64 = 7
  for i: u64 in 0..20 {
    n := sys.syscall3(sys.Write, 1, &data[0], 2)
    written += n
    carried = carried * 31 + i
    total += mix(i, carried & 0xffff, total & 0xff)
  }
  console.println("")
  pid := sys.syscall0(sys.Getpid)
  same := sys.syscall0(sys.Getpid)
  console.println("{} {} {} {}", written, total, carried, pid == same)
  console.println("{}", third_on_stack(1, 2, 3, 4, 5, 6, 77))
  // Many values live across calls whose argument registers the expansion
  // fills: they must not live in those registers.
  a: u64 = 1
  b: u64 = 2
  c: u64 = 3
  d: u64 = 4
  e: u64 = 5
  f: u64 = 6
  g: u64 = 7
  h: u64 = 8
  for i: u64 in 0..50 {
    bad := sys.syscall1(sys.Close, -1)
    a = a * 3 + i
    b = b * 5 + a
    c = c * 7 + b
    d = d * 11 + c + #cast(u64, -bad)
    e = e * 13 + d
    f = f * 17 + e + #cast(u64, sys.syscall0(sys.Getpid) - pid)
    g = g * 19 + f
    h = h * 23 + g
  }
  console.println("{} {} {} {} {} {} {} {}", a, b, c, d, e, f, g, h)
}
'''
CROSS = '''use sys "std/os/linux/sys"
fn main() i32 {
  data: [4]u8 = [104, 105, 10, 0]
  n := sys.syscall3(sys.Write, 1, &data[0], 3)
  p := sys.syscall0(sys.Getpid)
  return #cast(i32, (n + p) & 1)
}
'''


def build(compiler, source, output, *flags, env=None):
    built = subprocess.run([compiler, 'build', '--no-check-overflow', str(source), *flags, '--no-cache', '--quiet', '--output', str(output)],
                           capture_output=True, text=True, env=env)
    assert built.returncode == 0, (flags, built.stdout, built.stderr)


def main_body(listing):
    found = re.search(r'<main>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    assert found, listing[:2000]
    return found.group(1)


with tempfile.TemporaryDirectory(prefix='dyn-asm-call-inline-') as temporary:
    work = Path(temporary)
    if platform.system() == 'Linux' and platform.machine() in ('x86_64', 'AMD64') and shutil.which('objdump'):
        source = work / 'main.dyn'
        source.write_text(SOURCE)
        outputs = {}
        for label, compiler, flags, extra in (('release', DYN, ['--release'], {}), ('tree', DYN, ['--release'], {'DYN_NO_SSA': '1'}),
                                              ('debug', DEBUG, [], {})):
            build(compiler, source, work / label, *flags, env=dict(os.environ, **extra))
            run = subprocess.run([str(work / label)], capture_output=True, text=True, timeout=30)
            assert run.returncode == 0, (label, run.returncode, run.stderr)
            outputs[label] = run.stdout
        assert len(set(outputs.values())) == 1, outputs
        assert '\n40 48241379920 4161395637444110993 true\n77\n' in outputs['release'], outputs['release']
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(work / 'release')],
                                 capture_output=True, text=True, check=True).stdout
        body = main_body(listing)
        called = re.findall(r'call\s+\S+ <([^>]+)>', body)
        for name in ('mix', 'std.os.linux.sys.raw0', 'std.os.linux.sys.raw3'):
            assert name not in called, (name, called)
        assert 'third_on_stack' in called, called
        assert len(re.findall(r'\tsyscall\s*$', body, re.M)) >= 2, body
        print('PASS asm-only calls expand on x86_64-linux', flush=True)
    else:
        print('SKIP asm-only call expansion on x86_64: not an x86-64 Linux host with objdump')
    disassembler = shutil.which('llvm-objdump')
    cross = work / 'cross.dyn'
    cross.write_text(CROSS)
    for target, emulator, instruction in (('aarch64-linux', 'qemu-aarch64', 'svc'), ('riscv64-linux', 'qemu-riscv64', 'ecall')):
        output = work / target
        build(DYN, cross, output, '--release', '--target', target)
        if disassembler:
            body = main_body(subprocess.run([disassembler, '-d', str(output)], capture_output=True, text=True, check=True).stdout)
            assert re.search(r'\b' + instruction + r'\b', body), body
            assert 'raw3' not in body and 'raw0' not in body, body
        if shutil.which(emulator):
            run = subprocess.run([emulator, str(output)], capture_output=True, text=True, timeout=60)
            assert run.stdout == 'hi\n' and run.returncode in (0, 1), (target, run.returncode, run.stdout, run.stderr)
        print('PASS asm-only calls expand on', target, '(ran)' if shutil.which(emulator) else '(built)', flush=True)
