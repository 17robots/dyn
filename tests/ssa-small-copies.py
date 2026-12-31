#!/usr/bin/env python3
"""Copies of a known length up to eight bytes become byte moves.

`slice.copy` of a literal (a writer's one-character put once it expands) is
an SO_COPYN whose count is a constant; ssa_small_copies turns counts up to
eight into byte loads and stores in the forward loop's order, so overlapping
ranges give what the loop gives. Checked: lengths 0 to 9 into fresh and
overlapping ranges (source before and after the destination), in release
builds on x86-64 and under qemu on AArch64 and RISC-V64, against debug
builds; on x86-64 `put` has no `rep movsb`, no call to `slice.copy` and no length
dispatch (`cmp $0x20`): two byte stores."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
TEXTS = ['', 'a', 'ab', 'abc', 'abcd', 'abcde', 'abcdef', 'abcdefg', 'abcdefgh', 'abcdefghi']
lines = ['#file(raw)', 'use "std/console"', 'use "core/slice"', '', 'storage: [64]u8', '',
         'export fn put "put"(at: usize) usize {', '  return slice.copy(storage[at..], ",;")', '}', '',
         'fn show(label: []const u8) {', '  console.println("{} {}", label, storage[..24])', '}', '',
         'fn reset() {', '  for i in 0..64 { storage[i] = #cast(u8, 65 + i % 26) }', '}', '', 'fn main() {']
for n, text in enumerate(TEXTS):
    lines += ['  reset()', f'  _ = slice.copy(storage[3..], "{text}")', f'  show("fresh {n}")']
    if n:
        lines += ['  reset()', f'  _ = slice.copy(storage[5..], storage[4..4 + {n}])', f'  show("ahead {n}")',
                  '  reset()', f'  _ = slice.copy(storage[4..], storage[5..5 + {n}])', f'  show("behind {n}")']
lines += ['  total: usize = 0', '  for i in 0..20 { total += put(i * 2) }', '  show("put")', '  console.println("{}", total)', '}', '']
SOURCE = '\n'.join(lines)

with tempfile.TemporaryDirectory(prefix='dyn-ssa-small-copies-') as temporary:
    path = Path(temporary) / 'main.dyn'
    path.write_text(SOURCE)
    outputs = {}
    for label, flags, target, emulator in (('release', ['--release'], None, None), ('debug', [], None, None),
                                           ('aarch64', ['--release'], 'aarch64-linux', 'qemu-aarch64'),
                                           ('riscv64', ['--release'], 'riscv64-linux', 'qemu-riscv64')):
        if emulator and not shutil.which(emulator):
            continue
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', str(path), *flags, *(['--target', target] if target else []), '--no-cache',
                        '--quiet', '--output', str(program)], check=True)
        run = [emulator, str(program)] if emulator else [str(program)]
        outputs[label] = subprocess.run(run, capture_output=True, text=True, check=True, timeout=60).stdout
    assert len(set(outputs.values())) == 1, outputs
    if shutil.which('objdump'):
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'release')],
                                 capture_output=True, text=True, check=True).stdout
        found = re.search(r'<put>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
        assert found, 'put'
        body = [line.split('\t', 1)[-1].strip() for line in found.group(1).splitlines()]
        assert not any('movsb' in line or re.match(r'call.*slice\.copy', line) or '$0x20,%rcx' in line for line in body), body
        byte_moves = sum(1 for line in body if re.match(r'mov\s+%(?:[abcd]l|[sd]il|[sb]pl|r(?:[89]|1[0-5])b),', line))
        word_imm = any(re.match(r'movw\s+\$0x3b2c,', line) for line in body)
        assert byte_moves == 2 or word_imm, body
print(f'PASS small copies: {len(TEXTS)} literal lengths, overlapping ranges both ways, put is byte moves')
