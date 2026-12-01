#!/usr/bin/env python3
"""Division of a value below 2^32 by a constant uses a 32-bit magic number.

When the dividend fits in 32 bits (a u32 load or extension, a phi that only
divides it further, a quotient of such a value), x / d is (x * m) >> (32 +
s) with m < 2^32 (ssa_magic32): one IMUL and a shift instead of MUL's
128-bit product. Checked: 61 divisors (small, powers of ten, primes, near
2^31 and 2^32) on dividends at both ends of the range and next to multiples
of each divisor, for / and %, against Python and the tree emitter; a digit
loop `for rest != 0 { ... rest /= 10 }` on a u32 has no MUL; a u64 dividend
(negative test) still has one."""
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DIVISORS = [3, 5, 6, 7, 9, 10, 11, 12, 13, 25, 60, 100, 125, 641, 1000, 3600, 10000, 65535, 65537, 100000,
            1000000, 10000000, 100000000, 1000000000, 6700417, 2147483647, 2147483648 - 3, 2147483649,
            4294967291, 4294967295, 4294967294, 3000000000, 123456789, 999999937, 7919, 104729, 1299709,
            15485863, 179424673, 2 ** 20 - 1, 2 ** 20 + 1, 2 ** 24 + 3, 2 ** 28 - 57, 31, 37, 59, 61, 67,
            71, 73, 79, 83, 89, 97, 255, 257, 1023, 1025, 4095, 4097, 33333]
random.seed(1729)
VALUES = sorted({0, 1, 2, 9, 10, 99, 100, 2 ** 31 - 1, 2 ** 31, 2 ** 32 - 2, 2 ** 32 - 1,
                 *(random.randrange(2 ** 32) for _ in range(40)),
                 *(k * d + e for d in DIVISORS for k in (1, 2 ** 32 // d - 1, 2 ** 32 // d) for e in (-1, 0, 1)
                   if 0 <= k * d + e < 2 ** 32)})


def source():
    lines = ['use "std/console"', '', 'values: [%d]u32 = [%s]' % (len(VALUES), ', '.join(map(str, VALUES))), '']
    lines += ['fn digits(value: u32) u32 {', '  rest := value', '  count: u32 = 0', '  for rest != 0 {',
              '    count += rest % 10', '    rest /= 10', '  }', '  return count', '}', '',
              'fn wide_digits(value: u64) u64 {', '  rest := value', '  count: u64 = 0', '  for rest != 0 {',
              '    count += rest % 10', '    rest /= 10', '  }', '  return count', '}', '']
    lines += ['fn main() {', '  total: u64 = 0']
    for d in DIVISORS:
        lines += ['  for v in values {',
                  f'    total = #wrapping(total * 31 + #cast(u64, v / {d}) * 7 + #cast(u64, v % {d}))',
                  '  }']
    lines += ['  sum: u64 = 0', '  for v in values {', '    sum += #cast(u64, digits(v)) + wide_digits(#cast(u64, v) * 3)', '  }',
              '  console.println("{} {}", total, sum)', '}', '']
    return '\n'.join(lines)


def expected():
    total = 0
    for d in DIVISORS:
        for v in VALUES:
            total = (total * 31 + (v // d) * 7 + v % d) % 2 ** 64
    digit_sum = sum(sum(map(int, str(v))) + sum(map(int, str(v * 3))) for v in VALUES)
    return f'{total} {digit_sum}\n'


if not shutil.which('objdump'):
    print('SKIP narrow division: objdump missing')
    raise SystemExit(0)

with tempfile.TemporaryDirectory(prefix='dyn-ssa-divide-narrow-') as temporary:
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
    def body(name):
        found = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
        assert found, name
        return [line.split('\t', 1)[-1].strip() for line in found.group(1).splitlines()]
    narrow = body('digits')
    assert not any(re.match(r'mul\s', line) for line in narrow), narrow
    assert any('0xcccccccd' in line for line in narrow), narrow
    wide = body('wide_digits')
    assert any(re.match(r'mul\s', line) for line in wide), wide
print(f'PASS narrow constant division: {len(DIVISORS)} divisors x {len(VALUES)} dividends, digit loops (u32 narrow, u64 wide)')
