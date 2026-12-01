#!/usr/bin/env python3
"""Unsigned 64-bit division by a constant uses the shortest magic sequence.

x / d is mulhi(x >> z, m) >> s with m < 2^64 when such an m exists for the
dividend's known width, or for an even divisor after its trailing zero bits
leave the dividend (x / 100 == (x >> 2) / 25, ssa_magic_unsigned); other
divisors (7) keep the add-and-halve sequence. Checked: 70 divisors (even and
odd, powers of ten, near 2^32, 2^63 and 2^64) on u64 dividends at both ends
of the range and next to multiples of each divisor, plus 48-bit masked
dividends, for / and %, against Python and the tree emitter; `x / 100` is a
shift, one MUL and a shift with no add-and-halve."""
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DIVISORS = [3, 5, 6, 7, 9, 10, 12, 14, 20, 24, 25, 28, 60, 100, 1000, 3600, 10000, 100000, 1000000,
            10 ** 9, 10 ** 12, 10 ** 15, 10 ** 18, 10 ** 19, 86400, 86400000, 641, 6700417, 7 << 20,
            14 << 40, 2 ** 32 - 1, 2 ** 32 + 2, 2 ** 33 + 6, 2 ** 62 + 2, 2 ** 63 - 1, 2 ** 63 + 1,
            2 ** 63 + 2, 2 ** 64 - 2, 2 ** 64 - 1, 3 * 2 ** 61, 5 * 2 ** 60, 11 * 2 ** 59, 123456789012,
            999999999989, 104729 * 8, 1299709 * 6, 31 * 64, 37 * 1024, 59, 61, 67, 71, 73, 79, 83, 89,
            97, 255, 257, 1023, 1025, 4095, 4097, 33333, 66666, 2 ** 20 * 3, 2 ** 40 * 3, 400, 4000, 50]
random.seed(4242)
EDGES = {0, 1, 2, 99, 100, 2 ** 32 - 1, 2 ** 32, 2 ** 48 - 1, 2 ** 63 - 1, 2 ** 63, 2 ** 64 - 2, 2 ** 64 - 1,
         *(random.randrange(2 ** 64) for _ in range(40)), *(random.randrange(2 ** 48) for _ in range(10))}
VALUES = sorted(EDGES | {k * d + e for d in DIVISORS for k in (1, 2, 2 ** 64 // d - 1, 2 ** 64 // d, 2 ** 48 // d)
                         for e in (-1, 0, 1) if 0 <= k * d + e < 2 ** 64})
MASK = 2 ** 48 - 1


def source():
    lines = ['use "std/console"', '', 'values: [%d]u64 = [%s]' % (len(VALUES), ', '.join(map(str, VALUES))), '',
             'fn hundred(x: u64) u64 {', '  return x / 100', '}', '', 'fn main() {', '  total: u64 = 0']
    for d in DIVISORS:
        lines += ['  for v in values {',
                  f'    total = #wrapping(total * 31 + v / {d} * 7 + v % {d})',
                  f'    narrow := v & {MASK}',
                  f'    total = #wrapping(total * 31 + narrow / {d} * 3 + narrow % {d})',
                  '  }']
    lines += ['  total = #wrapping(total + hundred(values[3]))', '  console.println("{}", total)', '}', '']
    return '\n'.join(lines)


def expected():
    total = 0
    for d in DIVISORS:
        for v in VALUES:
            total = (total * 31 + (v // d) * 7 + v % d) % 2 ** 64
            n = v & MASK
            total = (total * 31 + (n // d) * 3 + n % d) % 2 ** 64
    total = (total + VALUES[3] // 100) % 2 ** 64
    return f'{total}\n'


if not shutil.which('objdump'):
    print('SKIP wide division: objdump missing')
    raise SystemExit(0)

with tempfile.TemporaryDirectory(prefix='dyn-ssa-divide-wide-') as temporary:
    path = Path(temporary) / 'main.dyn'
    path.write_text(source())
    outputs = {}
    for label, extra in (('ssa', {}), ('tree', {'DYN_NO_SSA': '1'})):
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', str(path), '--release', '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=dict(os.environ, DYN_NO_INLINE='1', **extra))
        outputs[label] = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=60).stdout
    assert outputs['ssa'] == outputs['tree'] == expected(), (outputs, expected())
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'ssa')],
                             capture_output=True, text=True, check=True).stdout
    found = re.search(r'<hundred>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    assert found, 'hundred'
    body = [line.split('\t', 1)[-1].strip() for line in found.group(1).splitlines()]
    assert any(re.match(r'shr\s+\$0x2,', line) for line in body), body
    assert any('0x28f5c28f5c28f5c3' in line for line in body), body
    assert not any(re.match(r'(sub|add)\s', line) for line in body), body
print(f'PASS wide constant division: {len(DIVISORS)} divisors x {len(VALUES)} dividends (u64 and 48-bit), x / 100 shift-multiply-shift')
