#!/usr/bin/env python3
"""#asm: a constant in a register position takes the form of its type's
width, as a variable does. x86-64 `mul {}` with a constant used to take the
first form in the table that has a register there, `mul r8` (AL times the
register into AX), so `mov rax, {}` then `mul {}` with a u64 constant 300
multiplied the low bytes. A typed constant now picks its own width; an
untyped literal is an i32 (`mul r32`); a constant whose width the
instruction has no form for still takes any. x86-64 Linux, and Windows
under Wine, where the block's four operands need the wider pool."""
from asm_targets import available, build_and_run

PROGRAM = '''#file(raw)
use "std/console"

const Wide: u64 = 300
const Narrow: u8 = 3

fn wide(a: u64) u64 {
  lo: u64 = 0
  hi: u64 = 0
  #asm({
    "mov rax, {}"
    "mul {}"
    "mov {}, rax"
    "mov {}, rdx"
  }, a, Wide, lo, hi)
  return lo ^ hi
}

fn literal(a: u64) u64 {
  lo: u64 = 0
  #asm({
    "mov rax, {}"
    "mul {}"
    "mov {}, rax"
  }, a, 7, lo)
  return lo
}

fn narrow(a: u64) u64 {
  lo: u64 = 0
  #asm({
    "mov rax, {}"
    "mul {}"
    "mov {}, rax"
  }, a, Narrow, lo)
  return lo
}

fn product(a: u64) u64 {
  #asm("imul {}, {}", a, #cast(u64, 1000))
  return a
}

fn main() {
  console.println("{} {} {} {}", wide(0x8000000000001000), literal(0x100000003), narrow(0x31205), product(77))
}
'''
# wide: 300 * (2^63 + 4096) = 150 * 2^64 + 1228800, lo ^ hi = 1228800 ^ 150.
# literal: mul r32 is EDX:EAX = EAX * 7 = 21 (the high half of rax cleared).
# narrow: mul r8 is AX = AL * 3 = 15, bits 16 and up kept, AX of 0x31205 becomes 15: 0x3000f.
EXPECTED = f'{1228800 ^ 150} 21 {0x3000f} 77000\n'
ran = []
for arch in ('x86_64', 'windows'):
    if not available(arch):
        print(f'SKIP {arch}: not available here')
        continue
    for mode in ('--debug', '--release'):
        status, out, err = build_and_run(arch, PROGRAM, mode)
        assert status == 0 and out == EXPECTED, (arch, mode, status, out, err)
    ran.append(arch)
print('PASS asm constant width:', ' '.join(ran))
