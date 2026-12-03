#!/usr/bin/env python3
"""Writes core/crypto/p256/comb.dyn, the generator multiples P-256's
scalar_base reads, from the curve's definition (FIPS 186-5 / SEC 2).
--check compares the file instead of writing it."""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / 'core/crypto/p256/comb.dyn'
P = 2**256 - 2**224 + 2**192 + 2**96 - 1
G = (0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296,
     0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5)
R = 2**256


def add(a, b):
    if a is None:
        return b
    if b is None:
        return a
    x, y = a
    u, v = b
    if x == u:
        if (y + v) % P == 0:
            return None
        slope = (3 * x * x - 3) * pow(2 * y, -1, P) % P
    else:
        slope = (v - y) * pow(u - x, -1, P) % P
    xx = (slope * slope - x - u) % P
    return xx, (slope * (x - xx) - y) % P


def multiply(k, point=G):
    result = None
    while k:
        if k & 1:
            result = add(result, point)
        point = add(point, point)
        k >>= 1
    return result


def limbs(value):
    return 'Number{ limbs: [' + ', '.join(hex((value >> (32 * i)) & 0xffffffff) for i in range(8)) + '] }'


lines = ['''// Generator multiples for scalar_base, written by tools/gen-p256-comb.py
// from the curve's definition: for h 0 to 3 and d 0 to 15, the affine point
// that sums 2^(64 j + 16 h) G over the set bits j of d, as x then y in
// Montgomery form at entries 2 (16 h + d) and 2 (16 h + d) + 1. d = 0 holds
// G, which scalar_base reads but never keeps.''', 'const Comb: [128]Number = [']
for h in range(4):
    for d in range(16):
        x, y = multiply(sum(1 << (64 * j + 16 * h) for j in range(4) if d >> j & 1)) if d else G
        lines.append('  ' + limbs(x * R % P) + ',')
        lines.append('  ' + limbs(y * R % P) + ',')
lines.append(']')
text = '\n'.join(lines) + '\n'
if '--check' in sys.argv[1:]:
    if OUTPUT.read_text() != text:
        sys.exit(f'{OUTPUT} differs from tools/gen-p256-comb.py; run it to regenerate')
    print('PASS core/crypto/p256/comb.dyn matches tools/gen-p256-comb.py')
else:
    OUTPUT.write_text(text)
