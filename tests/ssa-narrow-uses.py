#!/usr/bin/env python3
"""Extensions nothing reads past and masks tested against zero cost nothing.

ssa_drop_extensions removes a zero or sign extension when every use reads
only the bits it leaves alone: `out[at] = #cast(u8, r - q * 10) + '0'` is
a byte store, so neither the cast's extension nor the u8 addition's is
emitted. On x86-64, `(x & mask) == 0` or `!= 0` with a 32-bit mask, as a
pointer's alignment check and a flag test are, is one `test x, mask`
(ssa_fuse) instead of a copy, an `and` and a `test`.

Checked: digits, a narrow value that is also compared, sign-extended and
shifted (those extensions stay), u16 masks and flag tests give the same
output in O2, O3, the tree emitter (DYN_NO_SSA=1) and debug; on x86-64 the
digit loop's byte store follows the `add` of '0' directly, and
`count_set` tests its pointer's alignment and its flag with `test`."""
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

struct Flags {
  bits: u64,
  name: [8]u8,
}

// Digits written backward: the byte store needs only the low 8 bits.
fn digits(out: []u8, value: u32) usize {
  at := out.len
  rest := value
  for {
    at -= 1
    quotient := rest / 10
    out[at] = #cast(u8, rest - quotient * 10) + '0'
    rest = quotient
    if rest == 0 { break }
  }
  return at
}

// The narrow value is also compared and shifted: those keep the extension.
fn mixed(out: []u8, seed: u64) u64 {
  total: u64 = 0
  x := seed
  for i in 0..out.len {
    x = x * 6364136223846793005 + 1442695040888963407
    b := #cast(u8, x >> 13) + #cast(u8, i)
    out[i] = b
    if b > 200 { total += 1 }
    s := #cast(i8, b)
    total += #cast(u64, #cast(i64, s) >> 2) & 0xff
    h := #cast(u16, x) * 3
    if (h & 0x8000) != 0 { total += 100 }
    out[i] = out[i] ^ #cast(u8, h)
  }
  return total
}

fn flagged(f: *const Flags, mask: u64) bool {
  return (f.bits & mask) != 0
}

// A pointer parameter: its alignment check and the flag test are each one
// test of a constant mask.
fn count_set(f: *const Flags, depth: u64) u64 {
  if depth == 0 { return 0 }
  hit: u64 = 0
  if (f.bits & 16) != 0 { hit = 1 }
  if (f.bits & 0x8000000000) == 0 { hit += 2 }
  return hit + count_set(f, depth - 1)
}

fn main() {
  buffer: [32]u8
  total: u64 = 0
  values: [7]u32 = [0, 7, 10, 99, 1000, 65535, 4294967295]
  for v in values {
    at := digits(buffer[..], v)
    console.println("{}", buffer[at..])
  }
  bytes: [64]u8
  total += mixed(bytes[..], 12345)
  for b in bytes { total = total * 31 + #cast(u64, b) }
  f := Flags{ bits: 0x8000000010 }
  hits: u64 = 0
  for i: u64 in 0..48 {
    if flagged(&f, #cast(u64, 1) << i) { hits += i }
  }
  console.println("{} {} {}", total, hits, count_set(&f, 5))
}
'''
EXPECTED = '''0
7
10
99
1000
65535
4294967295
14193365140673425077 43 5
'''

with tempfile.TemporaryDirectory(prefix='dyn-ssa-narrow-uses-') as temporary:
    work = Path(temporary)
    source = work / 'main.dyn'
    source.write_text(SOURCE)
    outputs = {}
    for label, compiler, flags, extra in (('o2', DYN, ['--release'], {}), ('o3', DYN, ['--release', '--opt-level', '3'], {}),
                                          ('tree', DYN, ['--release'], {'DYN_NO_SSA': '1'}), ('debug', DEBUG, [], {})):
        built = subprocess.run([compiler, 'build', '--no-check-overflow', str(source), *flags, '--no-cache', '--quiet', '--output', str(work / label)],
                               capture_output=True, text=True, env=dict(os.environ, **extra))
        assert built.returncode == 0, (label, built.stdout, built.stderr)
        run = subprocess.run([str(work / label)], capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, (label, run.returncode, run.stderr)
        outputs[label] = run.stdout
    assert len(set(outputs.values())) == 1, outputs
    assert outputs['o2'] == EXPECTED, outputs['o2']
    if platform.machine() in ('x86_64', 'AMD64') and shutil.which('objdump'):
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(work / 'o2')],
                                 capture_output=True, text=True, check=True).stdout
        lines = [line.split('\t', 1)[-1].strip() for line in listing.splitlines()]
        stores = [i for i, line in enumerate(lines) if re.match(r'add\s+\$0x30,%r\w+$', line)]
        assert stores and any(re.match(r'mov\s+%\w+l,\(', lines[i + 1]) for i in stores), [lines[i:i + 3] for i in stores]
        body = re.search(r'<count_set>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
        assert body, 'count_set missing'
        assert re.search(r'test\s+\$0x7,%e', body.group(1)) and re.search(r'test\s+\$0x10,%', body.group(1)), body.group(1)
        assert not re.search(r'and\s+\$0x7,', body.group(1)), body.group(1)
print('PASS narrow uses: unread extensions dropped, masks tested in place, outputs match')
