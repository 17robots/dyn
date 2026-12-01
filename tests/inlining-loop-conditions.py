#!/usr/bin/env python3
"""Calls in a `for condition` loop's condition inline like any statement's.

The inliner treats `for condition { body }` as `for { if condition {} else
{ break } body }`, so a small function the condition calls is expanded on
every target, `continue` still evaluates the condition next, and a condition
with effects runs once per iteration, in order."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

checks: u64

fn below(i: u64, n: u64) bool {
  return i * 3 < n
}

fn counted(i: u64, n: u64) bool {
  checks += 1
  return i < n
}

fn count(n: u64) u64 {
  i: u64 = 0
  total: u64 = 0
  for below(i, n) {
    i += 1
    if i % 7 == 0 { continue }
    if i == 100000 { break }
    total += i
  }
  return total
}

fn nested(n: u64) u64 {
  total: u64 = 0
  outer: u64 = 0
  for counted(outer, n) {
    inner: u64 = 0
    for counted(inner, outer) {
      inner += 1
      if inner % 2 == 0 { continue }
      total += inner
    }
    outer += 1
  }
  return total
}

fn main() {
  console.println("{} {}", count(1000), count(1000000))
  console.println("{} {}", nested(30), checks)
}
'''
EXPECTED = '48049 4285685715\n2255 496\n'
TARGETS = (('x86_64-linux', None), ('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64'))


def disassemble(path, symbol):
    text = subprocess.run(['llvm-objdump', '-d', '--no-show-raw-insn', str(path)],
                          capture_output=True, text=True, check=True).stdout
    match = re.search(r'<' + symbol + r'>:\n(.*?)(?=\n\n|\Z)', text, re.S)
    assert match, (path, symbol)
    return match[1]


with tempfile.TemporaryDirectory(prefix='dyn-loop-condition-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(SOURCE)
    for target, runner in TARGETS:
        for name, flags in (('debug', ['--debug']), ('o2', ['--release', '--opt-level', '2']),
                            ('o3', ['--release', '--opt-level', '3'])):
            program = work / f'{target}-{name}'
            subprocess.run([DYN, 'build', str(work), '--target', target, *flags, '--quiet', '--no-cache',
                            '--output', str(program)], check=True, timeout=120)
            if runner and subprocess.run(['which', runner], capture_output=True).returncode:
                continue
            command = [runner, str(program)] if runner else [str(program)]
            result = subprocess.run(command, capture_output=True, text=True, timeout=60, check=True)
            assert result.stdout == EXPECTED, (target, name, result.stdout)
        for name in ('o2', 'o3'):
            body = disassemble(work / f'{target}-{name}', 'count')
            assert not re.search(r'<below>', body), (target, name, 'below stayed a call', body)
            body = disassemble(work / f'{target}-{name}', 'nested')
            assert not re.search(r'<counted>', body), (target, name, 'counted stayed a call', body)
print('PASS loop conditions: calls inline on x86_64/aarch64/riscv64; continue and order kept')
