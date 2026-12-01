#!/usr/bin/env python3
"""core/crypto/core's 128-bit products and core/crypto/curve25519's field
arithmetic against Python integers, on every implementation of the product:
the #asm forms (x86_64 System V and Windows, aarch64, riscv64) and the
32-bit one (wasm32-wasi). Random operands, the largest limbs the field code
allows, and the values near p that encode must reduce."""
import os
from pathlib import Path
import random
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))
P = 2**255 - 19
M64 = 2**64 - 1
random.seed(25519)

SOURCE = '''use "std/console"
use core "core/crypto/core"
use field "core/crypto/curve25519"

const Words: [WORDS]u64 = [WORD_LIST]
const Limbs: [LIMBS]u64 = [LIMB_LIST]
const Bytes: [BYTES]u8 = [BYTE_LIST]

fn show(value: field.Field) {
  encoded: [32]u8
  field.encode(encoded[..], value)
  for i in 0..32 {
    console.print("{}", encoded[31 - i] >> 4 & 15)
    console.print("{}", encoded[31 - i] & 15)
  }
  console.println("")
}

fn element(at: usize) field.Field {
  result: field.Field
  for i in 0..5 {
    result.limbs[i] = Limbs[at * 5 + i]
  }
  return result
}

fn main() {
  for at in 0..Words.len / 4 {
    w := core.multiply_add(core.Wide{ low: Words[at * 4], high: Words[at * 4 + 1] }, Words[at * 4 + 2], Words[at * 4 + 3])
    p := core.multiply_wide(Words[at * 4 + 2], Words[at * 4 + 3])
    s := core.add_wide(w, p)
    console.println("{} {} {} {} {}", w.low, w.high, p.low, p.high, core.shift_right(s, 51))
  }
  for at in 0..Limbs.len / 10 {
    a := element(at * 2)
    b := element(at * 2 + 1)
    r: field.Field
    field.multiply_to(&r, &a, &b)
    show(r)
    field.square_to(&r, &a)
    show(r)
    field.add_to(&r, &a, &b)
    show(r)
    field.sub_to(&r, &a, &b)
    show(r)
    field.multiply_small_to(&r, &a, 121665)
    show(r)
    show(field.inverse(a))
  }
  for at in 0..Bytes.len / 32 {
    show(field.decode(Bytes[at * 32..at * 32 + 32]))
  }
}
'''


def nibbles(value):
    return ''.join(str(int(c, 16)) for c in '%064x' % value)


words = []
expected = []
specials = [0, 1, M64, M64 - 1, 2**63, 2**32 - 1, 2**32, 0x7ffffffffffff]
for k in range(200):
    if k < 64:
        low, high, a, b = (random.choice(specials) for _ in range(4))
    else:
        low, high, a, b = (random.getrandbits(64) for _ in range(4))
    words += [low, high, a, b]
    w = (low + (high << 64) + a * b) % 2**128
    p = a * b
    s = (w + p) % 2**128
    expected.append(f'{w & M64} {w >> 64} {p & M64} {p >> 64} {(s >> 51) & M64}')

limbs = []
LIMIT = 2**52 - 1
for k in range(120):
    pair = []
    for _ in range(2):
        if k < 8:
            element = [random.choice([0, 1, LIMIT, 2**51 - 1, 2**51, 2**51 - 19]) for _ in range(5)]
        else:
            element = [random.randrange(2**52) for _ in range(5)]
        limbs += element
        pair.append(sum(l << (51 * i) for i, l in enumerate(element)))
    a, b = pair
    expected += [nibbles(a * b % P), nibbles(a * a % P), nibbles((a + b) % P), nibbles((a - b) % P),
                 nibbles(a * 121665 % P), nibbles(pow(a, P - 2, P))]

encodings = [P - 1, P, P + 1, P + 18, 2**255 - 1, 0, 19, 2**256 - 1] + [random.getrandbits(256) for _ in range(8)]
data = []
for value in encodings:
    data += list(value.to_bytes(32, 'little'))
    expected.append(nibbles((value % 2**255) % P))

source = SOURCE
for name, values in (('WORD', words), ('LIMB', limbs), ('BYTE', data)):
    source = source.replace(name + 'S', str(len(values))).replace(name + '_LIST', ', '.join(map(str, values)))
want = '\n'.join(expected) + '\n'

with tempfile.TemporaryDirectory(prefix='dyn-crypto-wide-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(source)
    runs = [('x86_64-linux', ['--release'], None), ('x86_64-linux', ['--debug'], None),
            ('aarch64-linux', ['--release'], 'qemu-aarch64'), ('aarch64-linux', ['--debug'], 'qemu-aarch64'),
            ('riscv64-linux', ['--release'], 'qemu-riscv64'), ('riscv64-linux', ['--debug'], 'qemu-riscv64'),
            ('x86_64-windows', ['--release'], 'wine'), ('wasm32-wasi', ['--release'], 'node')]
    checked = []
    for target, mode, emulator in runs:
        output = work / f'{target}{mode[0]}'
        subprocess.run([DYN, 'build', str(work), '--target', target, *mode, '--quiet', '--no-cache', '--output',
                        str(output)], check=True, timeout=300, env=ENV)
        if emulator and not shutil.which(emulator):
            print(f'SKIP {target}: no {emulator}')
            continue
        if emulator == 'node':
            script = ("const {WASI}=require('node:wasi'),fs=require('fs');(async()=>{const wasi=new WASI({version:"
                      "'preview1',returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync("
                      "process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);"
                      "})().catch(e=>{console.error(e);process.exit(1)});")
            command = ['node', '--no-warnings', '-e', script, str(output)]
        else:
            command = ([emulator] if emulator else []) + [str(output)]
        result = subprocess.run(command, capture_output=True, text=True, timeout=300,
                                env=dict(os.environ, WINEDEBUG='-all'))
        assert result.returncode == 0, f'{target} {mode}: exit {result.returncode}\n{result.stderr}'
        got = result.stdout.replace('\r\n', '\n')
        if got != want:
            for n, (g, w) in enumerate(zip(got.splitlines(), want.splitlines())):
                assert g == w, f'{target} {mode}: line {n + 1}: got {g}, want {w}'
            raise AssertionError(f'{target} {mode}: {len(got.splitlines())} lines, want {len(want.splitlines())}')
        checked.append(f'{target}{mode[0].replace("--", " ")}')
print('PASS crypto wide products and curve25519 field: ' + ', '.join(checked))
