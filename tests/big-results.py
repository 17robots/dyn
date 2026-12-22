#!/usr/bin/env python3
"""core/math/big against Python integers: arithmetic, truncated division, shifts, bases, bytes, power_mod, gcd."""
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
rng = random.Random(97)


def number():
    bits = rng.choice([0, 1, 31, 32, 33, 63, 64, 65, 96, 128, 200, 521, 1024, 2048])
    value = rng.getrandbits(bits) if bits else 0
    if rng.random() < 0.15 and bits:
        value = (1 << bits) - 1
    return -value if rng.random() < 0.4 else value


def trunc_div(a, b):
    q = abs(a) // abs(b)
    if (a < 0) != (b < 0):
        q = -q
    return q, a - q * b


cases = []
for _ in range(1500):
    a, b = number(), number()
    cases.append((a, b))
cases += [(0, 0), (1, -1), (-(1 << 64), 1 << 32), ((1 << 96) - 1, (1 << 64) + 1), (12345678901234567890123, 1 << 31)]
lines = []
expected = []
for a, b in cases:
    lines.append(f'{a} {b}')
    out = [a + b, a - b, a * b]
    if b != 0:
        q, r = trunc_div(a, b)
        out += [q, r]
    else:
        out += ['none', 'none']
    shift = abs(b) % 300
    left = a << shift if a >= 0 else -((-a) << shift)
    right = a >> shift if a >= 0 else -((-a) >> shift)
    out += [left, right, (a > b) - (a < b), abs(a).bit_length()]
    out += [format(abs(a), 'x') if a >= 0 else '-' + format(-a, 'x'), format(a, 'b') if a >= 0 else '-' + format(-a, 'b')]
    out += [int.from_bytes(abs(a).to_bytes((abs(a).bit_length() + 7) // 8, 'big'), 'big')]
    import math
    out += [math.gcd(a, b)]
    modulus = abs(b)
    exponent = abs(a) % 4096
    out += [pow(a, exponent, modulus) if modulus > 0 else 'none']
    expected.append(' '.join(str(x) for x in out))
SOURCE = '''use big "core/math/big"
use parse "core/parse"
use "std/console"
use "core/slice"
use bytes "core/bytes"

const data: []const u8 = #load("cases.txt")

struct Scratch {
  mem: region,
}

fn show(value: big.Int) in region {
  console.print("{} ", big.format(value, 10))
}

fn show_division(a: big.Int, b: big.Int) in region {
  divided := big.divide(a, b) catch {
    console.print("none none ")
    return
  }
  show(divided.quotient)
  show(divided.remainder)
}
fn remainder(a: big.Int, b: big.Int) big.Int in region {
  divided := big.divide(a, b) catch { #panic("divide") }
  return divided.remainder
}
fn show_power(base: big.Int, exponent: big.Int, modulus: big.Int) in region {
  powered := big.power_mod(base, exponent, modulus) catch {
    console.println("none")
    return
  }
  console.println("{}", big.format(powered, 10))
}
fn parse_offset(text: []const u8, base: u32) usize in region {
  _ = big.parse(text, base) catch err { return parse.offset(err) }
  return 999
}
fn main() {
  scratch: Scratch
  at: usize = 0
  for at < data.len {
    end := at + (bytes.find_byte(data[at..], 10) catch data.len - at)
    line := data[at..end]
    at = end + 1
    space := bytes.find_byte(line, 32) catch line.len
    in scratch.mem {
      a := big.parse(line[..space], 10) catch { #panic("parse") }
      b := big.parse(line[space + 1..], 10) catch { #panic("parse") }
      show(big.add(a, b))
      show(big.subtract(a, b))
      show(big.multiply(a, b))
      show_division(a, b)
      shift_bits := remainder(big.absolute(b), big.from_u64(300))
      shift := big.to_u64(shift_bits) catch { #panic("to_u64") }
      show(big.shift_left(a, #cast(usize, shift)))
      show(big.shift_right(a, #cast(usize, shift)))
      console.print("{} {} ", big.compare(a, b), big.bit_length(a))
      console.print("{} {} ", big.format(a, 16), big.format(a, 2))
      show(big.from_bytes(big.to_bytes(a)))
      show(big.gcd(a, b))
      exponent := remainder(big.absolute(a), big.from_u64(4096))
      show_power(a, exponent, big.absolute(b))
    }
    #clear(&scratch.mem)
  }
  in scratch.mem {
    if parse_offset("12x4", 10) != 2 {
      #panic("parse failure")
    }
    hex := big.parse("-FfeE", 16) catch { #panic("bases") }
    if !slice.equal(big.format(hex, 36), "-1ejy") {
      #panic("bases")
    }
  }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-big-results-') as directory:
    project = Path(directory)
    (project / 'main.dyn').write_text(SOURCE)
    (project / 'cases.txt').write_text('\n'.join(lines) + '\n')
    for mode in ('--debug', '--release'):
        output = project / 'program'
        subprocess.run([DYN, 'build', str(project), mode, '--no-cache', '--quiet', '--output', str(output)], check=True, timeout=300)
        ran = subprocess.run([str(output)], capture_output=True, text=True, timeout=300)
        assert ran.returncode == 0, ran.stderr[-2000:]
        got = ran.stdout.splitlines()
        assert len(got) == len(expected), (len(got), len(expected))
        for line, want, case in zip(got, expected, cases):
            assert line.strip() == want, (case, line, want)
print(f'PASS big results: {len(cases)} pairs, 14 operations each, against Python integers (debug/release)')
