#!/usr/bin/env python3
"""A case on a call expands the call, and its jump table threads past the phi.

`case kind(node)`, with `kind` testing for nil before it reads the field,
expands `kind` (inline_case_scalar), and the jump table on the phi of
`.Missing` and `node.kind` sends the nil path straight to the `.Missing` arm
(ssa_thread_switch). Every other arm is then reached only past the nil test
and the alignment check of the field read, so x86-64 checks `node` once,
not once per arm. Checked: release results against Python and a debug build on x86-64, and
under qemu on AArch64 and RISC-V64 when present, for nil, every kind and a
kind field that reads `.Missing`; `measure` has no call and one alignment
test; a case whose arms bind a payload still runs right."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''#file(raw)
use "std/console"

enum Kind { Missing, Small, Large, Huge, Odd }

struct Node {
  kind: Kind,
  size: u64,
  weight: u64,
}

fn kind(node: *const Node) Kind {
  if node == nil { return .Missing }
  return node.kind
}

export fn measure "measure"(node: *const Node) u64 {
  case kind(node) {
    .Missing => { return 1000 }
    .Small => { return node.size }
    .Large => { return node.size * 2 + node.weight }
    .Huge => { return node.weight * 3 }
    .Odd => { return node.size ^ node.weight }
  }
}

enum Shape { Dot, Line(u64), Box(u64) }

fn shape(node: *const Node) Shape {
  if node == nil { return .Dot }
  if node.kind == .Large { return .Box(node.weight) }
  return .Line(node.size)
}

fn area(node: *const Node) u64 {
  case shape(node) {
    .Dot => { return 7 }
    .Line(length) => { return length }
    .Box(side) => { return side * side }
  }
}

fn main() {
  nodes: [5]Node
  nodes[0] = Node{ kind: .Small, size: 3, weight: 4 }
  nodes[1] = Node{ kind: .Large, size: 5, weight: 6 }
  nodes[2] = Node{ kind: .Huge, size: 7, weight: 8 }
  nodes[3] = Node{ kind: .Odd, size: 9, weight: 10 }
  nodes[4] = Node{ kind: .Missing, size: 11, weight: 12 }
  total: u64 = measure(nil) + area(nil)
  for i in 0..5 {
    total = total * 31 + measure(&nodes[i]) * 7 + area(&nodes[i])
  }
  console.println("{}", total)
}
'''


def expected():
    nodes = [('Small', 3, 4), ('Large', 5, 6), ('Huge', 7, 8), ('Odd', 9, 10), ('Missing', 11, 12)]
    def measure(n):
        if n is None or n[0] == 'Missing': return 1000
        k, size, weight = n
        return {'Small': size, 'Large': size * 2 + weight, 'Huge': weight * 3, 'Odd': size ^ weight}[k]
    def area(n):
        if n is None: return 7
        return n[2] * n[2] if n[0] == 'Large' else n[1]
    total = measure(None) + area(None)
    for n in nodes:
        total = (total * 31 + measure(n) * 7 + area(n)) % 2 ** 64
    return f'{total}\n'


with tempfile.TemporaryDirectory(prefix='dyn-ssa-switch-thread-') as temporary:
    path = Path(temporary) / 'main.dyn'
    path.write_text(SOURCE)
    outputs = {}
    for label, flags in (('ssa', ['--release']), ('debug', [])):
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', str(path), *flags, '--no-cache', '--quiet', '--output', str(program)], check=True)
        outputs[label] = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=60).stdout
    for target, emulator in (('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')):
        if not shutil.which(emulator):
            continue
        program = Path(temporary) / target
        subprocess.run([DYN, 'build', str(path), '--release', '--no-cache', '--quiet', '--target', target,
                        '--output', str(program)], check=True)
        outputs[target] = subprocess.run([emulator, str(program)], capture_output=True, text=True, check=True,
                                         timeout=60).stdout
    assert set(outputs.values()) == {expected()}, (outputs, expected())
    if shutil.which('objdump'):
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'ssa')],
                                 capture_output=True, text=True, check=True).stdout
        found = re.search(r'<measure>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
        assert found, 'measure'
        body = [line.split('\t', 1)[-1].strip() for line in found.group(1).splitlines()]
        assert not any(line.startswith('call') and 'kind' in line for line in body), body
        assert sum(1 for line in body if re.match(r'test\s+\$0x7,', line)) == 1, body
        assert sum(1 for line in body if re.match(r'test\s+%rdi,%rdi', line)) == 1, body
print('PASS switch threading: case on an expanded call checks its pointer once')
