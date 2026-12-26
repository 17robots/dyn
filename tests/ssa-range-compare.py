#!/usr/bin/env python3
"""`lo <= x && x <= hi` is one unsigned compare; pure short circuits branch less.

- A range test on one local with constant ends, in any spelling (x >= c,
  x > c, c <= x, c < x; x <= c, x < c, c >= x, c > x), becomes
  x - lo <=u hi - lo (ssa_range_test), for signed and unsigned x.
- In a value, `a || b` and `a && b` whose right side cannot trap, call or
  read memory (ssa_pure_condition) or and and the two bools: no branch.

Checked exhaustively over u8, i8 and i16 (every value) for ranges at the
types' ends (without the sides the checker rejects as constant), empty
ranges (lo > hi) and single values,
against Python and the tree emitter. On x86-64, `alpha` (three ranges or-ed)
has no conditional jump, and a right side that reads memory (`ok && s[i] ==
'x'`, negative) keeps its branch so the read stays guarded."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
TYPES = {'u8': (0, 255), 'i8': (-128, 127), 'i16': (-32768, 32767)}
LOWER = {'ge': ('x >= {c}', 0), 'gt': ('x > {c}', 1), 'le_r': ('{c} <= x', 0), 'lt_r': ('{c} < x', 1)}
UPPER = {'le': ('x <= {c}', 0), 'lt': ('x < {c}', -1), 'ge_r': ('{c} >= x', 0), 'gt_r': ('{c} > x', -1)}


def cases():
    out = []
    for type_name, (low, high) in TYPES.items():
        ends = [low, low + 1, -1 if low < 0 else 1, 0, 5, 97, 122, high - 1, high]
        ends = sorted({e for e in ends if low <= e <= high})
        pairs = [(a, b) for a in ends for b in ends] + [(5, 4), (6, 4)]
        for n, (a, b) in enumerate(pairs):
            lower = list(LOWER)[n % 4]
            upper = list(UPPER)[(n // 4) % 4]
            lo = a + LOWER[lower][1]
            hi = b + UPPER[upper][1]
            # A side that is always true or false for the type is an error.
            if lo <= low or lo > high or hi >= high or hi < low:
                continue
            out.append((type_name, a, lower, b, upper))
    return out


def literal(value):
    return f'({value})' if value < 0 else str(value)


def source(all_cases):
    lines = ['use "std/console"', '']
    for index, (type_name, a, lower, b, upper) in enumerate(all_cases):
        left = LOWER[lower][0].format(c=literal(a))
        right = UPPER[upper][0].format(c=literal(b))
        lines += [f'fn in{index}(x: {type_name}) bool {{', f'  return {left} && {right}', '}', '']
    lines += ['fn alpha(c: u8) bool {', "  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'", '}', '',
              'fn guarded(s: []const u8, i: usize) bool {', "  ok := i < s.len", "  return ok && s[i] == 'x'", '}', '',
              'fn main() {']
    for index, (type_name, a, lower, b, upper) in enumerate(all_cases):
        low, high = TYPES[type_name]
        lines += [f'  count{index}: u32 = 0', f'  sum{index}: i64 = 0',
                  f'  for v: i64 in {low}..={high} {{',
                  f'    if in{index}(#cast({type_name}, v)) {{', f'      count{index} += 1', f'      sum{index} += v', '    }', '  }',
                  f'  console.println("{{}} {{}}", count{index}, sum{index})']
    lines += ['  letters: u32 = 0', '  for v: u32 in 0..256 {', '    if alpha(#cast(u8, v)) {', '      letters += 1', '    }', '  }',
              '  console.println("{} {} {}", letters, guarded("axb", 1), guarded("axb", 3))', '}', '']
    return '\n'.join(lines)


def expected(all_cases):
    lines = []
    for type_name, a, lower, b, upper in all_cases:
        low, high = TYPES[type_name]
        lo = a + LOWER[lower][1]
        hi = b + UPPER[upper][1]
        values = [v for v in range(low, high + 1) if lo <= v <= hi]
        lines.append(f'{len(values)} {sum(values)}')
    lines.append('53 true false')
    return '\n'.join(lines) + '\n'


if not shutil.which('objdump'):
    print('SKIP range compares: objdump missing')
    raise SystemExit(0)

with tempfile.TemporaryDirectory(prefix='dyn-ssa-range-compare-') as temporary:
    all_cases = cases()
    path = Path(temporary) / 'main.dyn'
    path.write_text(source(all_cases))
    outputs = {}
    for label, flags in (('release', ['--release']), ('debug', ['--debug'])):
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', str(path), *flags, '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=dict(os.environ, DYN_NO_INLINE='1'))
        outputs[label] = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=60).stdout
    want = expected(all_cases)
    assert outputs['release'] == want, [(a, b) for a, b in zip(outputs['release'].splitlines(), want.splitlines()) if a != b][:5]
    assert outputs['debug'] == want
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'release')],
                             capture_output=True, text=True, check=True).stdout
    def body(name):
        found = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
        assert found, name
        return [line.split('\t', 1)[-1].strip() for line in found.group(1).splitlines()]
    alpha = body('alpha')
    assert not any(re.match(r'j(?!mp)\w+\s', line) for line in alpha), alpha
    guarded = body('guarded')
    assert any(re.match(r'j(?!mp)\w+\s', line) for line in guarded), guarded
print(f'PASS range compares: {len(all_cases)} ranges over every u8, i8 and i16 value; alpha branch-free; a memory read stays guarded')
