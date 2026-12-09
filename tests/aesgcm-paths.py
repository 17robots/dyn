#!/usr/bin/env python3
"""AES-GCM: the instruction paths and the portable path agree with each other
and with the Python cryptography package.

core/crypto/aesgcm uses AES-NI/PCLMULQDQ on x86_64 and AES/PMULL on aarch64
when the CPU has them and bitsliced AES with integer-multiply GHASH
otherwise. One program seals 480 cases (payloads of 0 to 4101 bytes across
block and four-block boundaries, additional data of 0 to 20 bytes, nonces
of 1 to 128 bytes), opens each again, seals in place, and prints every
ciphertext and tag. Every run below must print the same text, and the cases
with nonces of 8 bytes or more must match cryptography's AESGCM:
- native x86_64 (instructions when the CPU has them), debug and release;
- qemu-x86_64 -cpu qemu64, which has no AES-NI (portable path), and
  -cpu max (instructions; also qemu-user's default);
- qemu-aarch64 (instructions) and qemu-riscv64 (portable)."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
PAYLOADS = [0, 1, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129, 130, 255, 256, 257, 1000, 4101]
AADS = [0, 1, 16, 20]
NONCES = [12, 1, 8, 16, 60, 128]

SOURCE = r'''use "std/console"
use gcm "core/crypto/aesgcm"
use bytes "core/bytes"

state: u64 = 88172645463325252
key: [32]u8
nonce: [128]u8
aad: [20]u8
payload: [4101]u8
cipher: [4101]u8
opened: [4101]u8
tag: [16]u8
const Payloads: [20]usize = [PAYLOADS]
const Aads: [4]usize = [AADS]
const Nonces: [6]usize = [NONCES]

fn next() u8 {
  state ^= #wrapping(state << 13)
  state ^= state >> 7
  state ^= #wrapping(state << 17)
  return #cast(u8, state & 255)
}
fn fill(destination: []u8) {
  for i in 0..destination.len {
    destination[i] = next()
  }
}
fn hex(source: []const u8) {
  digits := "0123456789abcdef"
  line: [8300]u8
  for i in 0..source.len {
    line[2 * i] = digits[source[i] >> 4]
    line[2 * i + 1] = digits[source[i] & 15]
  }
  console.print("{}", line[..2 * source.len])
}
fn main() {
  for p in Payloads {
    for a in Aads {
      for n in Nonces {
        fill(key[..])
        fill(nonce[..n])
        fill(aad[..a])
        fill(payload[..p])
        gcm.seal(cipher[..p], tag[..], payload[..p], aad[..a], key[..], nonce[..n]) catch { #panic("seal") }
        gcm.open(opened[..p], cipher[..p], tag[..], aad[..a], key[..], nonce[..n]) catch { #panic("open") }
        if !bytes.equal(opened[..p], payload[..p]) { #panic("round trip") }
        in_place_tag: [16]u8
        gcm.seal(opened[..p], in_place_tag[..], opened[..p], aad[..a], key[..], nonce[..n]) catch { #panic("in place") }
        if !bytes.equal(opened[..p], cipher[..p]) || !bytes.equal(in_place_tag[..], tag[..]) { #panic("in place") }
        hex(cipher[..p])
        console.print(" ")
        hex(tag[..])
        console.println("")
      }
    }
  }
}
'''.replace('PAYLOADS', ', '.join(map(str, PAYLOADS))).replace('AADS', ', '.join(map(str, AADS))).replace(
    'NONCES', ', '.join(map(str, NONCES)))


def expected():
    """The cases with nonces of at least 8 bytes, from cryptography, or None
    when it is not installed."""
    try:
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError:
        return None
    state = 88172645463325252
    mask = (1 << 64) - 1

    def fill(count):
        nonlocal state
        out = bytearray()
        for _ in range(count):
            state ^= (state << 13) & mask
            state ^= state >> 7
            state ^= (state << 17) & mask
            out.append(state & 255)
        return bytes(out)
    lines = []
    for p in PAYLOADS:
        for a in AADS:
            for n in NONCES:
                key, nonce, aad, payload = fill(32), fill(n), fill(a), fill(p)
                if n < 8:
                    lines.append(None)
                    continue
                sealed = AESGCM(key).encrypt(nonce, payload, aad)
                lines.append(f'{sealed[:-16].hex()} {sealed[-16:].hex()}')
    return lines


with tempfile.TemporaryDirectory(prefix='dyn-aesgcm-paths-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(SOURCE)
    oracle = expected()
    outputs = {}
    host = platform.machine() in ('x86_64', 'AMD64')
    for mode in ('--debug', '--release'):
        program = work / f'x86_64{mode}'
        subprocess.run([DYN, 'build', str(work), mode, '--quiet', '--no-cache', '--output', str(program)], check=True,
                       timeout=300)
        if host:
            outputs[f'native {mode}'] = [program]
            if shutil.which('qemu-x86_64'):
                outputs[f'qemu-x86_64 -cpu qemu64 {mode}'] = ['qemu-x86_64', '-cpu', 'qemu64', program]
                outputs[f'qemu-x86_64 -cpu max {mode}'] = ['qemu-x86_64', '-cpu', 'max', program]
    for target, emulator in (('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')):
        if shutil.which(emulator):
            program = work / target
            subprocess.run([DYN, 'build', str(work), '--release', '--target', target, '--quiet', '--no-cache',
                            '--output', str(program)], check=True, timeout=300)
            outputs[f'{emulator} release'] = [emulator, program]
    results = {}
    for name, command in outputs.items():
        results[name] = subprocess.run([str(c) for c in command], capture_output=True, text=True, check=True,
                                       timeout=600).stdout.splitlines()
    first_name, first = next(iter(results.items()))
    assert len(first) == len(PAYLOADS) * len(AADS) * len(NONCES), (first_name, len(first))
    for name, lines in results.items():
        assert lines == first, f'{name} differs from {first_name}'
    checked = 0
    if oracle is not None:
        for got, want in zip(first, oracle):
            if want is not None:
                assert got == want, (got[:80], want[:80])
                checked += 1
compared = f'{checked} match cryptography' if oracle is not None else 'cryptography is not installed'
print(f'PASS AES-GCM paths: {len(results)} runs agree on {len(first)} cases; {compared}')
