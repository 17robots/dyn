#!/usr/bin/env python3
"""#asm: one instruction that reads and writes the same place.

`add {}, {}, {}` with x, x, b reads x before it writes it. Both code
generators used to treat a read of x that follows a write-only `{}` of x as
reading that write, even inside the same instruction, so x's old value never
reached the register: in a release AArch64 build `x := a * 3` then
`#asm("adds {}, {}, {}", x, x, b)` added b to a. Only a write in an earlier
instruction, with no label between, makes the old value dead. A field or
dereference listed twice now shares one register as a variable does, so an
update split over two instructions accumulates. Every architecture, debug
and release, under QEMU where it is not the host."""
from asm_targets import TARGETS, available, build_and_run

# Per architecture: x = x + b in one instruction (x, x, b), x = b - x
# (x, b, x), and the instruction that writes a place and reads it in the
# next (x, x, b twice).
SNIPPETS = {
    'x86_64': ('lea {}, [{} + {}*1]', ('neg {}', 'add {}, {}'), ('lea {}, [{} + {}*1]', 'lea {}, [{} + {}*1]')),
    'aarch64': ('adds {}, {}, {}', ('sub {}, {}, {}',), ('add {}, {}, {}', 'add {}, {}, {}')),
    'riscv64': ('add {}, {}, {}', ('sub {}, {}, {}',), ('add {}, {}, {}', 'add {}, {}, {}')),
    'riscv32': ('add {}, {}, {}', ('sub {}, {}, {}',), ('add {}, {}, {}', 'add {}, {}, {}')),
    'thumb': ('adds {}, {}, {}', ('sub {}, {}, {}',), ('add {}, {}, {}', 'add {}, {}, {}')),
}
SNIPPETS['windows'] = SNIPPETS['x86_64']


def program(arch):
    one, minus, two = SNIPPETS[arch]
    w = 'u32' if TARGETS[arch][2] == 32 else 'u64'
    if len(minus) == 2:
        reverse = f'''#asm({{
    "{minus[0]}"
    "{minus[1]}"
  }}, x, x, b)'''
    else:
        reverse = f'#asm("{minus[0]}", x, b, x)'
    block = '\n'.join(f'    "{line}"' for line in two)
    return f'''use "std/console"

struct Pair {{ lo, hi: {w} }}

fn tied(a: {w}, b: {w}) {w} {{
  x := a * 3
  y := x
  #asm("{one}", x, x, b)
  return x + y
}}

fn reverse(a: {w}, b: {w}) {w} {{
  x := a * 5
  {reverse}
  return x
}}

fn loop(n: {w}, b: {w}) {w} {{
  x: {w} = 0
  for i in 0..n {{
    #asm("{one}", x, x, b)
  }}
  return x
}}

fn parameter(a: {w}, b: {w}) {w} {{
  #asm("{one}", a, a, b)
  return a
}}

fn field(p: *Pair, b: {w}) {{
  if b == 0 {{ return }}
  #asm({{
{block}
  }}, p.lo, p.lo, b, p.lo, p.lo, b)
}}

fn deref(p: *{w}, b: {w}) {{
  if b == 0 {{ return }}
  #asm({{
{block}
  }}, p.*, p.*, b, p.*, p.*, b)
}}

fn main() {{
  p := Pair{{lo: 10, hi: 1}}
  field(&p, 3)
  q: {w} = 100
  deref(&q, 7)
  console.println("{{}} {{}} {{}} {{}} {{}} {{}} {{}}", tied(10, 2), reverse(4, 50), loop(5, 3), parameter(7, 8), p.lo, p.hi, q)
}}
'''


EXPECTED = '62 30 15 15 16 1 114\n'
ran = []
for arch in TARGETS:
    if not available(arch):
        print(f'SKIP {arch}: emulator not installed')
        continue
    for mode in ('--debug', '--release'):
        status, out, err = build_and_run(arch, program(arch), mode)
        assert status == 0 and out == EXPECTED, (arch, mode, status, out, err)
    ran.append(arch)
print('PASS asm tied operands:', ' '.join(ran))
