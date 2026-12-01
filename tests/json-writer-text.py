#!/usr/bin/env python3
"""json.text against a Python oracle: random strings with control bytes,
quotes, backslashes and multi-byte UTF-8 at every position and length,
across the eight-byte scan and its byte-by-byte tail. Invalid UTF-8 before
and after an escape fails the writer and leaves its buffer as it was;
storage of exactly the escaped size succeeds and one byte less fails
(debug/release)."""
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
random.seed(0x4a534f4e)
pieces = ['a', 'b', 'z', ' ', '0', '"', '\\', '\n', '\r', '\t', '\x08', '\x0c', '\x01', '\x1f', '\x7f', 'é', '€', '😀', '<', '/']
cases = []
for length in range(0, 40):
    for _ in range(6):
        cases.append(''.join(random.choice(pieces) for _ in range(length)))
cases += ['x' * n + '"' for n in range(20)] + ['\x00' + 'y' * n for n in range(20)]


def escape(text):
    out = []
    for ch in text:
        if ch == '"': out.append('\\"')
        elif ch == '\\': out.append('\\\\')
        elif ch == '\n': out.append('\\n')
        elif ch == '\r': out.append('\\r')
        elif ch == '\t': out.append('\\t')
        elif ch == '\b': out.append('\\b')
        elif ch == '\f': out.append('\\f')
        elif ord(ch) < 0x20: out.append('\\u00%02x' % ord(ch))
        else: out.append(ch)
    return '"' + ''.join(out) + '"'


def literal(text):
    return '"' + ''.join('\\x%02x' % b for b in text.encode()) + '"'


source = ['use "heap/encoding/json"', 'use "std/console"', '', 'fn show(text: []const u8) {', '  storage: [512]u8',
          '  out := json.writer(storage[..])', '  json.text(&out, text)', '  console.println("{}", json.finish(&out) catch "")', '}', '',
          'fn main() {']
source += [f'  show({literal(case)})' for case in cases]
# Invalid UTF-8 at every position, with escapes before and after it: the
# writer fails and the array's buffer keeps only its "[".
bad = [b'\xff', b'\xc0\x80', b'\xed\xa0\x80', b'\xe2\x82', b'\xf5\x80\x80\x80', b'\x80']
invalid = []
for k in range(40):
    head = ''.join(random.choice(pieces) for _ in range(random.randrange(0, 20))).encode()
    tail = ''.join(random.choice(pieces) for _ in range(random.randrange(0, 20))).encode()
    invalid.append(head + random.choice(bad) + tail)
for case in invalid:
    source.append('  {')
    source.append('    storage: [512]u8')
    source.append('    out := json.writer(storage[..])')
    source.append('    json.array_begin(&out)')
    source.append('    json.text(&out, ' + '"' + ''.join('\\x%02x' % b for b in case) + '"' + ')')
    source.append('    console.println("{} {}", json.finish(&out) catch "failed", out.buffer.length)')
    source.append('  }')
# Exact storage succeeds; one byte short fails.
fits = cases[::7]
for case in fits:
    size = len(escape(case).encode())
    for room in (size, size - 1):
        source.append('  {')
        source.append(f'    storage: [{max(room, 1)}]u8')
        source.append(f'    out := json.writer(storage[..{room}])')
        source.append(f'    json.text(&out, {literal(case)})')
        source.append('    console.println("{}", json.finish(&out) catch "short")')
        source.append('  }')
source += ['}', '']
expected = ''.join(escape(case) + '\n' for case in cases)
expected += 'failed 1\n' * len(invalid)
for case in fits:
    expected += escape(case) + '\nshort\n'
cases = cases + [repr(case) for case in invalid] + [case for case in fits for _ in (0, 1)]
with tempfile.TemporaryDirectory(prefix='dyn-json-writer-text-') as temporary:
    work = Path(temporary)
    (work / 'project').mkdir()
    (work / 'project' / 'main.dyn').write_text('\n'.join(source))
    for mode in ('--debug', '--release'):
        subprocess.run([DYN, 'build', str(work / 'project'), mode, '--quiet', '--no-cache', '--output', str(work / 'program')],
                       check=True, timeout=300)
        output = subprocess.run([str(work / 'program')], capture_output=True, check=True, timeout=60).stdout.decode()
        for got, want, case in zip(output.split('\n'), expected.split('\n'), cases):
            assert got == want, (mode, repr(case), got, want)
        assert output == expected
print(f'PASS json.text: {len(cases)} strings match the Python oracle (debug/release)')
