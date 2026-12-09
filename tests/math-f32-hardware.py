#!/usr/bin/env python3
"""#sqrt, #floor, #ceil, #trunc and #round of an f32 use the instruction where
a 64-bit target has it, with the software routine's results bit for bit.

x86-64: sqrtss always, roundss for floor/ceil/trunc where the CPU has
SSE4.1 (--cpu native on such a host); AArch64: fsqrt and frintm/frintp/
frintz/frinta on s registers; RISC-V64: fsqrt.s, and fcvt.l.d with a static
rounding mode through f64 (tests/math-riscv-rounding.py checks f64 too). The
32-bit targets keep the software routine.

Checked: a table of edge values (signed zeros, halves, the largest
fractions, 2^23, infinities, NaN, subnormals) and 200000 pseudo-random bit
patterns give the same output in release (generic and native CPU), the
tree emitter (DYN_NO_SSA=1), debug, and under qemu on aarch64 and riscv64,
matching the software results; and the instructions appear."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DEBUG = str(Path(os.environ.get('DYN_DEBUG', ROOT / 'build/dyn')).resolve())
SOURCE = '''use "std/console"

fn show(x: f32) u64 {
  if x != x { return 0xFFFFFFFFFF }
  return #cast(u64, #bitcast(u32, x))
}

fn main() {
  values: [24]u32 = [0x00000000, 0x80000000, 0x3f000000, 0xbf000000, 0x3fc00000, 0xbfc00000, 0x40200000, 0xc0200000,
    0x3effffff, 0xbeffffff, 0x4b000000, 0xcb000000, 0x4affffff, 0x4b7fffff, 0x7f7fffff, 0x7f800000,
    0xff800000, 0x7fc00000, 0x00000001, 0x80000001, 0x3f800001, 0x40490fdb, 0xc0490fdb, 0x42f6e979]
  hash: u64 = 0
  for bits in values {
    x := #bitcast(f32, bits)
    console.println("{} {} {} {} {} {}", bits, show(#sqrt(x)), show(#floor(x)), show(#ceil(x)), show(#trunc(x)), show(#round(x)))
  }
  seed: u32 = 12345
  for i in 0..200000 {
    seed = #wrapping(seed * 1103515245 + 12345)
    x := #bitcast(f32, seed)
    hash = #wrapping(hash * 31 + show(#sqrt(x)) + show(#floor(x)) * 3 + show(#ceil(x)) * 5 + show(#trunc(x)) * 7 + show(#round(x)) * 11)
  }
  console.println("{}", hash)
}
'''
# The software routine's results (a NaN prints as 1099511627775).
EXPECTED = '''0 0 0 0 0 0
2147483648 2147483648 2147483648 2147483648 2147483648 2147483648
1056964608 1060439283 0 1065353216 0 1065353216
3204448256 1099511627775 3212836864 2147483648 2147483648 3212836864
1069547520 1067238513 1065353216 1073741824 1065353216 1073741824
3217031168 1099511627775 3221225472 3212836864 3212836864 3221225472
1075838976 1070228162 1073741824 1077936128 1073741824 1077936128
3223322624 1099511627775 3225419776 3221225472 3221225472 3225419776
1056964607 1060439283 0 1065353216 0 0
3204448255 1099511627775 3212836864 2147483648 2147483648 2147483648
1258291200 1161102579 1258291200 1258291200 1258291200 1258291200
3405774848 1099511627775 3405774848 3405774848 3405774848 3405774848
1258291199 1161102579 1258291198 1258291200 1258291198 1258291200
1266679807 1166016511 1266679807 1266679807 1266679807 1266679807
2139095039 1602224127 2139095039 2139095039 2139095039 2139095039
2139095040 2139095040 2139095040 2139095040 2139095040 2139095040
4286578688 1099511627775 4286578688 4286578688 4286578688 4286578688
2143289344 1099511627775 1099511627775 1099511627775 1099511627775 1099511627775
1 439682291 0 1065353216 0 0
2147483649 1099511627775 3212836864 2147483648 2147483648 2147483648
1065353217 1065353216 1065353216 1073741824 1065353216 1065353216
1078530011 1071833029 1077936128 1082130432 1077936128 1077936128
3226013659 1099511627775 3229614080 3225419776 3225419776 3225419776
1123477881 1093781239 1123418112 1123549184 1123418112 1123418112
6324079983425075218
'''


def build(compiler, source, output, *flags, env=None):
    built = subprocess.run([compiler, 'build', str(source), *flags, '--no-cache', '--quiet', '--output', str(output)],
                           capture_output=True, text=True, env=env, timeout=180)
    assert built.returncode == 0, (flags, built.stdout, built.stderr)


with tempfile.TemporaryDirectory(prefix='dyn-math-f32-') as temporary:
    work = Path(temporary)
    source = work / 'main.dyn'
    source.write_text(SOURCE)
    host = platform.system() == 'Linux' and platform.machine() in ('x86_64', 'AMD64')
    runs = [('release', DYN, ['--release'], {}, []), ('native', DYN, ['--release', '--cpu', 'native'], {}, []),
            ('tree', DYN, ['--release'], {'DYN_NO_SSA': '1'}, []), ('debug', DEBUG, [], {}, []),
            ('aarch64', DYN, ['--release', '--target', 'aarch64-linux'], {}, ['qemu-aarch64']),
            ('riscv64', DYN, ['--release', '--target', 'riscv64-linux'], {}, ['qemu-riscv64'])]
    for label, compiler, flags, extra, emulator in runs:
        if not emulator and not host:
            continue
        program = work / label
        build(compiler, source, program, *flags, env=dict(os.environ, **extra))
        if emulator and not shutil.which(emulator[0]):
            print('SKIP', label, 'run: missing', emulator[0], flush=True)
            continue
        run = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=120)
        assert run.returncode == 0 and run.stdout == EXPECTED, (label, run.returncode, run.stdout, run.stderr)
    if host and shutil.which('objdump'):
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(work / 'release')],
                                 capture_output=True, text=True, check=True).stdout
        main = listing.split('<main>:', 1)[1].split('\n\n', 1)[0]
        assert 'sqrtss' in main and 'dyn_builtin_sqrt' not in main, main
        cpu = Path('/proc/cpuinfo').read_text() if Path('/proc/cpuinfo').exists() else ''
        if re.search(r'\bsse4_1\b', cpu):
            native = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(work / 'native')],
                                    capture_output=True, text=True, check=True).stdout
            native_main = native.split('<main>:', 1)[1].split('\n\n', 1)[0]
            assert 'roundss' in native_main and 'dyn_builtin_floor' not in native_main, native_main
    disassembler = shutil.which('llvm-objdump')
    if disassembler:
        arm = subprocess.run([disassembler, '-d', str(work / 'aarch64')], capture_output=True, text=True, check=True).stdout
        for instruction in ('fsqrt\ts', 'frintm\ts', 'frintp\ts', 'frintz\ts', 'frinta\ts'):
            assert re.search(instruction, arm), instruction
        riscv = subprocess.run([disassembler, '-d', '--mattr=+f,+d', str(work / 'riscv64')],
                               capture_output=True, text=True, check=True).stdout
        riscv_main = riscv.split('<main>:', 1)[1].split('\n\n', 1)[0]
        assert 'fsqrt.s' in riscv_main and 'fcvt.l.d' in riscv_main and 'dyn_builtin_floor' not in riscv_main
print('PASS f32 math instructions: bit-identical to the software routine on x86_64, aarch64 and riscv64')
