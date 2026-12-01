#!/usr/bin/env python3
"""The Thumb stack check at a function's entry runs before the prologue
saves anything, so it may use only r12: a C caller keeps r10 (callee-saved)
across a call to a Dyn function whose frame is too large for one immediate,
in debug and release, SSA and tree emitter, hard and soft float, under
QEMU when installed. Before, the check added the frame size through r10."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'

spec = importlib.util.spec_from_file_location('bare_ssa', ROOT / 'tests/bare-ssa.py')
bare = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bare)

DYN_SOURCE = '''use "std/console"

extern fn probe() i32
extern fn touch(p: rawptr)

export fn big "test_big"(n: u32) u32 {
  a: [1025]u64
  touch(&a)
  a[n] = 5
  return #cast(u32, a[n])
}

fn main() {
  console.println("probe {}", probe())
}
'''

C_SOURCE = '''unsigned test_big(unsigned n);
void touch(void *p) { __asm__ volatile("" :: "r"(p) : "memory"); }
int probe(void) {
  register unsigned keep __asm__("r10") = 0x12345678u;
  __asm__ volatile("" : "+r"(keep));
  unsigned got = test_big(3);
  __asm__ volatile("" : "+r"(keep));
  return keep == 0x12345678u && got == 5 ? 0 : 1;
}
'''

clang = shutil.which('clang')
qemu = shutil.which('qemu-system-arm')
if not clang:
    print('SKIP thumb stack check: no clang')
    sys.exit(0)
with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(DYN_SOURCE)
    for target, float_abi in (('thumbv7em-none', 'hard'), ('thumbv7em-none-soft', 'soft')):
        obj = work / f'probe-{float_abi}.o'
        (work / 'probe.c').write_text(C_SOURCE)
        flags = ['--target=arm-none-eabi' + ('hf' if float_abi == 'hard' else ''), '-mcpu=cortex-m7', '-mthumb',
                 f'-mfloat-abi={float_abi}'] + (['-mfpu=fpv5-d16'] if float_abi == 'hard' else [])
        subprocess.run([clang, *flags, '-ffreestanding', '-O2', '-c', work / 'probe.c', '-o', obj], check=True)
        bare.arm_addends(obj)
        for mode in ([], ['--release']):
            for tree in ('', '1'):
                image = work / f'{target}{len(mode)}{tree}.elf'
                env = dict(os.environ, DYN_NO_SSA=tree)
                subprocess.run([DYN, 'build', work, '--target', target, *mode, '--no-cache', '--quiet', '--link', obj,
                                '--output', image], check=True, env=env, timeout=120)
                listing = subprocess.run(['llvm-objdump', '-d', '--triple=thumbv7em', image], capture_output=True,
                                         text=True).stdout if shutil.which('llvm-objdump') else ''
                if listing:
                    entry = listing.split('<test_big>:')[1].split('push')[0]
                    assert 'r10' not in entry, (target, mode, tree, entry)
                if qemu:
                    out = subprocess.run([qemu, '-machine', 'mps2-an500', '-semihosting-config', 'enable=on,target=native',
                                          '-nographic', '-kernel', image], capture_output=True, text=True,
                                         timeout=60).stdout.replace('\r', '')
                    assert out == 'probe 0\n', (target, mode, tree, out)
print('PASS thumb stack check: r10 survives a large-frame call (hard/soft, debug/release, SSA/tree)')
