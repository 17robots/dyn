#!/usr/bin/env python3
"""A branch whose comparison a dominating branch already decided folds.

`if text.len > room { ... return }` followed by a copy's own
`if destination.len < source.len { #panic(...) }` on the same values (a
writer's put once it expands) tests one relation twice; ssa_prove now folds
an SB_IF whose comparison, or its negation, a dominating branch edge or an
earlier check establishes (ssa_established), with operands in either order.
Checked: results for 0..5 x 0..5 operand pairs against Python on x86-64 and,
under qemu, AArch64 and RISC-V64; on x86-64 `decide` compares its operands
once."""
import os
from pathlib import Path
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
SOURCE = '''#file(raw)
use "std/console"

export fn decide "decide"(a: u64, b: u64) u64 {
  if a > b { return 1 }
  if b < a { return 2 }
  if a <= b {
    if b >= a { return 3 }
    return 4
  }
  return 5
}

fn main() {
  total: u64 = 0
  for a in 0..6 {
    for b in 0..6 { total = total * 7 + decide(#cast(u64, a), #cast(u64, b)) }
  }
  console.println("{}", total)
}
'''


def expected():
    total = 0
    for a in range(6):
        for b in range(6):
            total = (total * 7 + (1 if a > b else 3)) % 2 ** 64
    return f'{total}\n'


with tempfile.TemporaryDirectory(prefix='dyn-ssa-branch-facts-') as temporary:
    path = Path(temporary) / 'main.dyn'
    path.write_text(SOURCE)
    outputs = {}
    for label, target, emulator in (('x86', None, None), ('aarch64', 'aarch64-linux', 'qemu-aarch64'),
                                    ('riscv64', 'riscv64-linux', 'qemu-riscv64')):
        if emulator and not shutil.which(emulator):
            continue
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', '--no-check-overflow', str(path), '--release', *(['--target', target] if target else []), '--no-cache',
                        '--quiet', '--output', str(program)], check=True)
        run = [emulator, str(program)] if emulator else [str(program)]
        outputs[label] = subprocess.run(run, capture_output=True, text=True, check=True, timeout=60).stdout
    assert set(outputs.values()) == {expected()}, (outputs, expected())
    if shutil.which('objdump'):
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'x86')],
                                 capture_output=True, text=True, check=True).stdout
        found = re.search(r'<decide>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
        assert found, 'decide'
        body = [line.split('\t', 1)[-1].strip() for line in found.group(1).splitlines()]
        assert sum(1 for line in body if re.match(r'cmp\s', line)) == 1, body
print('PASS branch facts: a comparison a dominating branch decided folds')
