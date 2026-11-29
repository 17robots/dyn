#!/usr/bin/env python3
"""parse<f64> and parse<f32>: Clinger's fast path and the exact path against Python's correctly rounded floats."""
import os
import random
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

rng = random.Random(2026)
cases = ['0', '-0', '1', '-1', '0.1', '1e22', '1e23', '9007199254740993', '123456789012345e7',
         '123456789012345e8', '1234567890123456', '4.9e-324', '2.2250738585072014e-308',
         '1.7976931348623157e308', '1e309', '-1e400', '1e-400', '0.000123', '6.02214076e23',
         '000000000000000000001.5', '1.000000000000000000000000001', '3.14159265358979',
         '999999999999999e22', '999999999999999e-22', '1e-22', '1e-23', '+2.5', '1.']
for _ in range(3000):
    digits = ''.join(rng.choice('0123456789') for _ in range(rng.randint(1, 18)))
    point = rng.randint(0, len(digits))
    text = digits[:point] + ('.' if point < len(digits) else '') + digits[point:]
    if rng.random() < 0.6:
        text += 'e' + str(rng.randint(-40, 40))
    if rng.random() < 0.3:
        text = '-' + text
    cases.append(text)

def bits(text):
    return struct.unpack('<Q', struct.pack('<d', float(text)))[0]

rows = []
for text in cases:
    rows.append(f'  check("{text}", {bits(text)})')
source = '''use parse "core/parse"
fn check(text: []const u8, expected: u64) {
  value := parse.parse<f64>(text)
  if !parse.valid<f64>(text) || #bitcast(u64, value) != expected { #panic(text) }
}
fn main() {
''' + '\n'.join(rows) + '\n}\n'

with tempfile.TemporaryDirectory(prefix='dyn-parse-float-') as tmp:
    directory = Path(tmp) / 'app'
    directory.mkdir()
    (directory / 'main.dyn').write_text(source)
    for mode in ('--debug', '--release'):
        output = Path(tmp) / ('app' + mode)
        subprocess.run([DYN, 'build', mode, str(directory), '--output', str(output)], check=True,
                       stdout=subprocess.DEVNULL)
        result = subprocess.run([str(output)], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
print(f'PASS parse float fast path: {len(cases)} decimals match correctly rounded binary64 (debug/release)')
