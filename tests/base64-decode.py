#!/usr/bin/env python3
"""heap/encoding/base64's eight-at-a-time decoder against Python's codec:
random lengths, every byte value at every position of an eight-character
block and of the group after it, and invalid input, whose failure offset
must be the one the group-at-a-time rules give (as before the word-at-a-time
decoder). Debug and release, x86_64 and, when qemu-user runs them, aarch64
and riscv64."""
import base64
import os
from pathlib import Path
import random
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))
ALPHABET = b'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'
random.seed(64)


def value(byte):
    return ALPHABET.index(byte) if byte in ALPHABET else -1


def offset(source):
    """The failure offset of the group-at-a-time rules, or None if valid."""
    if len(source) % 4:
        return len(source)
    for at in range(0, len(source), 4):
        last = at + 4 == len(source)
        g = source[at:at + 4]
        if g[0] == 61 or g[1] == 61:
            return at if g[0] == 61 else at + 1
        if not last and (g[2] == 61 or g[3] == 61):
            return at + 2 if g[2] == 61 else at + 3
        if g[2] == 61 and g[3] != 61:
            return at + 3
        values = [value(g[0]), value(g[1]), 0 if g[2] == 61 else value(g[2]), 0 if g[3] == 61 else value(g[3])]
        for k in range(4):
            if values[k] < 0:
                return at + k
        if g[2] == 61 and values[1] % 16:
            return at + 1
        if g[3] == 61 and g[2] != 61 and values[2] % 4:
            return at + 2
    return None


cases = []
for length in list(range(0, 40)) + [random.randrange(40, 400) for _ in range(60)]:
    cases.append(base64.b64encode(random.randbytes(length)))
# Every byte value at every position of a 16-character input: two blocks of
# eight, or a block, a group and the last group.
for size in (16, 12, 20):
    for position in range(size - 4):
        for byte in range(256):
            text = bytearray(base64.b64encode(random.randbytes(size // 4 * 3)))
            text[position] = byte
            cases.append(bytes(text))
for _ in range(300):
    text = bytearray(base64.b64encode(random.randbytes(random.randrange(1, 90))))
    for _ in range(random.randrange(1, 3)):
        text[random.randrange(len(text))] = random.choice(b'=-_ \n\x00\x80\xff.A')
    cases.append(bytes(text))

expected = []
for text in cases:
    failure = offset(text)
    if failure is None:
        expected.append('ok ' + base64.b64decode(text, validate=True).hex())
    else:
        expected.append(f'bad {failure}')

SOURCE = '''use "std/console"
use parse "core/parse"
use base64 "heap/encoding/base64"

const Data: [DATA]u8 = [DATA_LIST]
const Ends: [ENDS]usize = [ENDS_LIST]

fn main() {
  output: [512]u8
  start: usize = 0
  for end in Ends {
    text := Data[start..end]
    start = end
    decoded := base64.decode_to(output[..], text) catch err {
      case err {
        .Invalid(at) => { console.println("bad {}", at) }
        _ => { console.println("other") }
      }
      continue
    }
    console.print("ok ")
    digits: []const u8 = "0123456789abcdef"
    for byte in decoded {
      console.print("{}{}", digits[byte >> 4 .. (byte >> 4) + 1], digits[byte & 15 .. (byte & 15) + 1])
    }
    console.println("")
  }
}
'''
data = b''.join(cases)
ends = []
total = 0
for text in cases:
    total += len(text)
    ends.append(total)
source = SOURCE.replace('DATA_LIST', ', '.join(map(str, data))).replace('DATA', str(len(data)))
source = source.replace('ENDS_LIST', ', '.join(map(str, ends))).replace('ENDS', str(len(ends)))
want = '\n'.join(expected) + '\n'

with tempfile.TemporaryDirectory(prefix='dyn-base64-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(source)
    checked = []
    for target, emulator in (('x86_64-linux', None), ('aarch64-linux', 'qemu-aarch64'),
                             ('riscv64-linux', 'qemu-riscv64')):
        if emulator and not shutil.which(emulator):
            print(f'SKIP {target}: no {emulator}')
            continue
        for mode in ('--release', '--debug'):
            program = work / f'{target}{mode}'
            subprocess.run([DYN, 'build', str(work), '--target', target, mode, '--quiet', '--no-cache', '--output',
                            str(program)], check=True, timeout=300, env=ENV)
            result = subprocess.run(([emulator] if emulator else []) + [str(program)], capture_output=True,
                                    text=True, timeout=300)
            assert result.returncode == 0, f'{target} {mode}: {result.stderr}'
            for n, (got, wanted) in enumerate(zip(result.stdout.splitlines(), want.splitlines())):
                assert got == wanted, f'{target} {mode}: case {n} {cases[n]!r}: got {got}, want {wanted}'
            assert result.stdout == want, f'{target} {mode}: output length differs'
            checked.append(f'{target} {mode[2:]}')
print(f'PASS base64 decode: {len(cases)} cases, ' + ', '.join(checked))
