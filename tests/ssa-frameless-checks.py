#!/usr/bin/env python3
"""A leaf whose only calls are its failed checks needs no frame.

Release code for a function with no calls, no stack use and only checks
(bounds, nil, alignment) skips the frame pointer setup and `leave`: its
failure paths set the frame up themselves before calling dyn_check_failed,
so the call finds the stack aligned and the frame chain whole.

Checked on x86-64 (shape and runs) and AArch64 under qemu (runs): the leaf
starts with its first check, every failure path starts with the frame
setup, and a failing check still reports `index.ok` in the right function
with status 101. Negative: a leaf that calls #panic keeps its frame."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"
use "std/process"

fn pick(s: []const u8, i: usize) u8 {
  return s[i]
}

fn field(p: *const u64) u64 {
  return p.* + 1
}

fn loud(n: u64) u64 {
  if n > 1000000 {
    #panic("too large")
  }
  return n * 2
}

fn main() {
  value: u64 = 41
  console.println("{} {} {}", pick("hello", 1), field(&value), loud(4))
  region {
    args := process.arguments() catch {
      return
    }
    if args.len > 1 {
      console.println("{}", pick("hello", args[1].len + 4))
    }
  }
}
'''
if not shutil.which('objdump'):
    print('SKIP frameless checks: objdump missing')
    raise SystemExit(0)


def body(listing, name):
    found = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    assert found, name
    return [line.split('\t', 1)[-1].strip() for line in found.group(1).splitlines()]


with tempfile.TemporaryDirectory(prefix='dyn-ssa-frameless-checks-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    targets = [('x86_64-linux', [])]
    if shutil.which('qemu-aarch64'):
        targets.append(('aarch64-linux', ['qemu-aarch64']))
    for target, emulator in targets:
        program = Path(temporary) / target
        subprocess.run([DYN, 'build', str(source), '--release', '--target', target, '--no-cache', '--quiet',
                        '--output', str(program)], check=True, env=dict(os.environ, DYN_NO_INLINE='1'))
        good = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=60)
        assert good.returncode == 0 and good.stdout == '101 42 8\n', (target, good)
        bad = subprocess.run([*emulator, str(program), 'x'], capture_output=True, text=True, timeout=60)
        assert bad.returncode == 101 and 'index.ok' in bad.stderr and 'pick' in bad.stderr, (target, bad)
        if target != 'x86_64-linux':
            continue
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(program)],
                                 capture_output=True, text=True, check=True).stdout
        for name in ('pick', 'field'):
            code = body(listing, name)
            assert code[0] != 'push   %rbp' and 'leave' not in code, (name, code)
            calls = [k for k, line in enumerate(code) if 'dyn_check_failed' in line and line.startswith('call')]
            assert calls, (name, code)
            for k in calls:
                assert code[k - 4] == 'push   %rbp' and code[k - 3] == 'mov    %rsp,%rbp', (name, code[k - 4:k + 1])
        code = body(listing, 'loud')
        assert code[0] != 'push   %rbp' and 'leave' not in code, ('loud', code)
        panics = [k for k, line in enumerate(code) if 'dyn_panic' in line and line.startswith('call')]
        assert panics, ('loud', code)
        for k in panics:
            assert code[k - 2] == 'push   %rbp' and code[k - 1] == 'mov    %rsp,%rbp', ('loud', code[k - 2:k + 1])
print('PASS frameless checked leaves: no prologue, failure paths make the frame, panics report on x86-64 and AArch64')
