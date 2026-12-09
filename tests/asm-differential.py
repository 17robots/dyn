#!/usr/bin/env python3
"""#asm operands against a model, on every architecture.

Generates many small #asm blocks per architecture from a table of
instructions whose effect is known (arithmetic, moves, exchanges, loads
and stores through a pointer, a multiply into fixed registers, a branch
over an increment), with operands drawn from parameters, locals, struct
fields, a global, a dereference and constants, often the same place in
several `{}`. Python runs each block on the places (a place listed twice
shares one register, so running on places is running on registers: reads
of an instruction before its writes) and the program checks each function's
result, which mixes every place and values kept live across the block.
Some blocks run twice in a loop; one per 64-bit target uses all nine places
at once, so its registers reach past the caller-saved ones, and main checks
values it keeps across every call. Debug and release builds, under QEMU (or
Wine) where the target is not the host. DYN_ASM_CASES sets the number of blocks per architecture
(default 120) and DYN_ASM_SEED the seed; DYN_ASM_SHOW=arch:index prints one
case and DYN_ASM_ONLY=index builds only that one."""
import os
import random
import tempfile
from asm_targets import TARGETS, available, build, run

CASES = int(os.environ.get('DYN_ASM_CASES', '120'))
SEED = int(os.environ.get('DYN_ASM_SEED', '20261130'))

# An instruction: its lines, the access of each {} (r read, w write,
# x read-write, p the pointer of a load or store, t a read of the place
# the previous {} names) and its effect: f(old values of every {}) -> the
# new values of the w and x ones, in order. Loads and stores read or write
# the memory cell M through p.
LOAD, STORE = 'load', 'store'


def op(lines, access, effect):
    return (lines if isinstance(lines, tuple) else (lines,), access, effect)


def common(mask, add3, sub3, and3, or3, xor3, mul3, move, neg, addi, shli, load, store, branch):
    return [
        op(add3, 'wrr', lambda v: [(v[1] + v[2]) & mask]),
        op(sub3, 'wrr', lambda v: [(v[1] - v[2]) & mask]),
        op(and3, 'wrr', lambda v: [v[1] & v[2]]),
        op(or3, 'wrr', lambda v: [v[1] | v[2]]),
        op(xor3, 'wrr', lambda v: [v[1] ^ v[2]]),
        op(mul3, 'wrr', lambda v: [(v[1] * v[2]) & mask]),
        op(move, 'wr', lambda v: [v[1]]),
        op(neg, 'wr', lambda v: [(-v[1]) & mask]),
        op(addi, 'wr', lambda v: [(v[1] + 77) & mask]),
        op(shli, 'wr', lambda v: [(v[1] << 3) & mask]),
        op(load, 'wp', LOAD),
        op(store, 'rp', STORE),
        # A branch over an increment: in place, and into another place
        # (which keeps its old value when the branch skips the write).
        op(branch, 'rwt', lambda v: [v[1] if v[0] == 0 else (v[2] + 1) & mask]),
        op(branch, 'rwr', lambda v: [v[1] if v[0] == 0 else (v[2] + 1) & mask]),
    ]


M64 = (1 << 64) - 1
M32 = (1 << 32) - 1
OPS = {
    'x86_64': [
        op('add {}, {}', 'xr', lambda v: [(v[0] + v[1]) & M64]),
        op('sub {}, {}', 'xr', lambda v: [(v[0] - v[1]) & M64]),
        op('and {}, {}', 'xr', lambda v: [v[0] & v[1]]),
        op('or {}, {}', 'xr', lambda v: [v[0] | v[1]]),
        op('xor {}, {}', 'xr', lambda v: [v[0] ^ v[1]]),
        op('imul {}, {}', 'xr', lambda v: [(v[0] * v[1]) & M64]),
        op('imul {}, {}, 9', 'wr', lambda v: [(v[1] * 9) & M64]),
        op('mov {}, {}', 'wr', lambda v: [v[1]]),
        op('neg {}', 'x', lambda v: [(-v[0]) & M64]),
        op('not {}', 'x', lambda v: [v[0] ^ M64]),
        op('lea {}, [{} + {}*1]', 'wrr', lambda v: [(v[1] + v[2]) & M64]),
        op('lea {}, [{} + 12]', 'wr', lambda v: [(v[1] + 12) & M64]),
        op('add {}, 77', 'x', lambda v: [(v[0] + 77) & M64]),
        op('shl {}, 3', 'x', lambda v: [(v[0] << 3) & M64]),
        op('xchg {}, {}', 'xx', lambda v: [v[1], v[0]]),
        op('xadd {}, {}', 'xx', lambda v: [(v[0] + v[1]) & M64, v[0]]),
        op('bswap {}', 'x', lambda v: [int.from_bytes(v[0].to_bytes(8, 'little'), 'big')]),
        op(('mov rax, {}', 'mul {}', 'mov {}, rax', 'mov {}, rdx'), 'rrww',
           lambda v: [(v[0] * v[1]) & M64, (v[0] * v[1]) >> 64]),
        op('mov {}, qword ptr [{}]', 'wp', LOAD),
        op('mov qword ptr [{}], {}', 'pr', STORE),
        op(('cmp {}, 0', 'je 1f', 'add {}, 1', '1:'), 'rx', lambda v: [v[1] if v[0] == 0 else (v[1] + 1) & M64]),
    ],
    'aarch64': common(M64, 'add {}, {}, {}', 'sub {}, {}, {}', 'and {}, {}, {}', 'orr {}, {}, {}', 'eor {}, {}, {}',
                      'mul {}, {}, {}', 'mov {}, {}', 'neg {}, {}', 'add {}, {}, #77', 'lsl {}, {}, #3',
                      'ldr {}, [{}]', 'str {}, [{}]', ('cbz {}, 1f', 'add {}, {}, #1', '1:')) + [
        op('madd {}, {}, {}, {}', 'wrrr', lambda v: [(v[1] * v[2] + v[3]) & M64]),
        op('umulh {}, {}, {}', 'wrr', lambda v: [(v[1] * v[2]) >> 64]),
    ],
    'riscv64': common(M64, 'add {}, {}, {}', 'sub {}, {}, {}', 'and {}, {}, {}', 'or {}, {}, {}', 'xor {}, {}, {}',
                      'mul {}, {}, {}', 'mv {}, {}', 'neg {}, {}', 'addi {}, {}, 77', 'slli {}, {}, 3',
                      'ld {}, 0({})', 'sd {}, 0({})', ('beqz {}, 1f', 'addi {}, {}, 1', '1:')) + [
        op('mulhu {}, {}, {}', 'wrr', lambda v: [(v[1] * v[2]) >> 64]),
    ],
    'riscv32': common(M32, 'add {}, {}, {}', 'sub {}, {}, {}', 'and {}, {}, {}', 'or {}, {}, {}', 'xor {}, {}, {}',
                      'mul {}, {}, {}', 'mv {}, {}', 'neg {}, {}', 'addi {}, {}, 77', 'slli {}, {}, 3',
                      'lw {}, 0({})', 'sw {}, 0({})', ('beqz {}, 1f', 'addi {}, {}, 1', '1:')) + [
        op('mulhu {}, {}, {}', 'wrr', lambda v: [(v[1] * v[2]) >> 32]),
    ],
    'thumb': common(M32, 'add {}, {}, {}', 'sub {}, {}, {}', 'and {}, {}, {}', 'orr {}, {}, {}', 'eor {}, {}, {}',
                    'mul {}, {}, {}', 'mov {}, {}', 'rsb {}, {}, #0', 'add {}, {}, #77', 'lsl {}, {}, #3',
                    'ldr {}, [{}]', 'str {}, [{}]', ('cmp {}, #0', 'beq 1f', 'add {}, {}, #1', '1:')) + [
        op('umull {}, {}, {}, {}', 'wwrr', lambda v: [(v[2] * v[3]) & M32, (v[2] * v[3]) >> 32]),
    ],
}
OPS['windows'] = OPS['x86_64']

# Places an operand can name; the pointer P (to the cell M) is only ever a
# `p` operand. Writable: everything here.
PLACES = ['a', 'b', 'x', 'y', 'z', 's.lo', 's.hi', 'G', 'q.*']


def generate(rng, arch, index, pressure=False):
    """One case: (function source, expected-result function). A pressure
    case adds each place to the next, all nine at once, so the block needs
    more registers than the caller-saved ones."""
    ops = OPS[arch]
    bits = TARGETS[arch][2]
    mask = (1 << bits) - 1
    # A few places for this block: few enough registers for every pool.
    places = PLACES if pressure else rng.sample(PLACES, rng.randint(2, 4))
    count = len(PLACES) if pressure else rng.randint(1, 4)
    chosen = [ops[0]] * count if pressure else [rng.choice(ops) for _ in range(count)]
    lines, operands, plan = [], [], []
    constant_registers = 0
    for number, (lines_of, access, effect) in enumerate(chosen):
        holes = []
        if pressure:
            # x86 `add {}, {}` (x r), the others `add {}, {}, {}` (w r r).
            own, other = PLACES[number], PLACES[(number + 1) % len(PLACES)]
            holes = [(own, 'x'), (other, 'r')] if access == 'xr' else [(own, 'w'), (own, 'r'), (other, 'r')]
        for kind in access if not pressure else '':
            if kind == 'p':
                holes.append(('P', 'p'))
            elif kind == 't':
                holes.append((holes[-1][0], 'r'))
            elif kind == 'r' and constant_registers < 1 and rng.random() < 0.15:
                constant_registers += 1
                holes.append((rng.choice([3, 0x1234, mask]), 'r'))
            else:
                holes.append((rng.choice(places), kind))
        # xadd of a register with itself has no single right model.
        if lines_of[0].startswith('xadd') and holes[0][0] == holes[1][0]:
            holes[1] = (next(p for p in places if p != holes[0][0]), 'x')
        lines.extend(lines_of)
        operands.extend(h for h in holes)
        plan.append((holes, effect))
    w = f'u{bits}'

    def literal(value):
        return f'#cast({w}, {value})' if isinstance(value, int) else value

    # Some blocks run twice in a loop, so values cross the back edge.
    rounds = 2 if not pressure and rng.random() < 0.3 else 1
    indent = '  ' if rounds == 2 else ''
    text = '\n'.join(f'{indent}    "{line}"' for line in lines)
    names = ', '.join(literal(h[0]) for h in operands)
    block = f'''{indent}  #asm({{
{text}
{indent}  }}, {names})'''
    if rounds == 2:
        block = f'''  for round in 0..2 {{
{block}
  }}'''
    source = f'''
fn case{index}(a: {w}, b: {w}) {w} {{
  x := a ^ {0x5bd1e995 & mask}
  y := b * 3 + 1
  z := a + b
  s := Pair{{lo: a - b, hi: b ^ 0xff}}
  G = a * 7
  q := &cell
  q.* = b + 11
  P := &memory
  P.* = a ^ b
  live1 := a * 5 + 1
  live2 := b * 9 + 2
{block}
  return mix(mix(mix(mix(mix(mix(mix(mix(mix(mix(mix(a, b), x), y), z), s.lo), s.hi), G), cell), memory), live1), live2)
}}
'''

    def expected(a, b):
        state = {'a': a, 'b': b, 'x': a ^ (0x5bd1e995 & mask), 'y': (b * 3 + 1) & mask, 'z': (a + b) & mask,
                 's.lo': (a - b) & mask, 's.hi': b ^ 0xff, 'G': (a * 7) & mask, 'q.*': (b + 11) & mask,
                 'M': a ^ b}

        def value(place):
            return place if isinstance(place, int) else state[place]

        for holes, effect in plan * rounds:
            data = [place for place, kind in holes if kind != 'p']
            if effect == LOAD:
                state[data[0]] = state['M']
                continue
            if effect == STORE:
                state['M'] = value(data[0])
                continue
            values = [value(place) for place, kind in holes]
            results = iter(effect(values))
            for place, kind in holes:
                if kind in 'wx':
                    state[place] = next(results)
        live1 = (a * 5 + 1) & mask
        live2 = (b * 9 + 2) & mask

        def mix(h, v):
            return (h * 31 + v) & mask

        h = mix(state['a'], state['b'])
        for v in (state['x'], state['y'], state['z'], state['s.lo'], state['s.hi'], state['G'], state['q.*'],
                  state['M'], live1, live2):
            h = mix(h, v)
        return h

    return source, expected


def program(arch, rng):
    bits = TARGETS[arch][2]
    mask = (1 << bits) - 1
    w = f'u{bits}'
    inputs = [(rng.getrandbits(bits), rng.getrandbits(bits)) for _ in range(2)] + [(0, mask), (1, 0)]
    functions, checks = [], []
    only = os.environ.get('DYN_ASM_ONLY')
    for index in range(CASES):
        source, expected = generate(rng, arch, index)
        if only and index != int(only):
            continue
        functions.append(source)
        for a, b in inputs:
            checks.append(f'  if case{index}({a}, {b}) != {expected(a, b)} {{ fail({index}) }}')
    # Nine places and the callee-saved registers: where the pool reaches them
    # (not Windows, whose nine registers hold no more, nor 32-bit targets).
    if arch in ('x86_64', 'aarch64', 'riscv64') and not only:
        source, expected = generate(rng, arch, CASES, pressure=True)
        functions.append(source)
        for a, b in inputs:
            checks.append(f'  if case{CASES}({a}, {b}) != {expected(a, b)} {{ fail({CASES}) }}')
    # Values main keeps across the calls, in callee-saved registers.
    values = [rng.getrandbits(bits - 1) for _ in range(8)]
    kept = ['  start := G'] + [f'  keep{k} := #cast({w}, {v}) + start' for k, v in enumerate(values)]
    checks = kept + checks + [f'  if keep{k} - start != {v} {{ fail({1000 + k}) }}' for k, v in enumerate(values)]
    return f'''use "std/console"

struct Pair {{ lo, hi: {w} }}

G: {w} = 0
cell: {w} = 0
memory: {w} = 0
failures: u32 = 0

fn mix(h: {w}, v: {w}) {w} {{
  return h * 31 + v
}}

fn fail(index: u32) {{
  if failures < 8 {{
    console.println("case {{}} differs", index)
  }}
  failures += 1
}}
{''.join(functions)}
fn main() {{
{chr(10).join(checks)}
  console.println("{{}} failures", failures)
}}
'''


failed = []
ran = []
if os.environ.get('DYN_ASM_SHOW'):
    # DYN_ASM_SHOW=arch:index prints one generated case and its expected values.
    arch, index = os.environ['DYN_ASM_SHOW'].split(':')
    rng = random.Random(f'{SEED}-{arch}')
    print(program(arch, rng).split(f'fn case{index}(')[1].split('\nfn ')[0])
    raise SystemExit
with tempfile.TemporaryDirectory(prefix='dyn-asm-differential-') as directory:
    for arch in TARGETS:
        if not available(arch):
            print(f'SKIP {arch}: not available here')
            continue
        source = program(arch, random.Random(f'{SEED}-{arch}'))
        for mode in ('--debug', '--release'):
            # The model wraps like the instructions, and so do the generated
            # functions' sums: build without the default overflow checks.
            executable = build(arch, source, mode, directory, ('--no-check-overflow',))
            status, out, err = run(arch, executable, timeout=300)
            if status != 0 or not out.endswith('\n0 failures\n') and out != '0 failures\n':
                failed.append(f'{arch} {mode}: status {status}\n{out}{err}')
        ran.append(arch)
if failed:
    raise SystemExit('FAIL asm differential (seed %d, %d cases)\n%s' % (SEED, CASES, '\n'.join(failed)))
print(f'PASS asm differential: {CASES} blocks each on', ' '.join(ran))
