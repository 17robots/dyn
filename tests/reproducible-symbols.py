#!/usr/bin/env python3
"""Readable, reproducible symbols: a module's functions are named by its
import path, heap.console.println and parts.greet.hello, the root module's keep
their own names, and a generic instance appends its type arguments.

The same project built from two different locations (debug and release,
linked and as an object) has identical symbol names, and the bytes of the
release object are identical too. Two project modules with the same name in
different directories still get different names. GNU-syntax assembly calls
a dotted Dyn symbol, a pub one and one no Dyn code calls; a stack trace
shows the readable names."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

MAIN = '''use "std/console"
use "core/math"
use "parts/greet"
use "other/greet"

fn main() {
  console.println("{} {}", greet.hello(), other.hello())
  _ = math.min(#cast(u32, 3), #cast(u32, 4))
  _ = greet.pick<[]const u8>("x")
}
'''
GREET = '''pub fn hello() u32 {
  return 1
}

pub fn pick<T>(value: T) T {
  return value
}

// Called only from assembly.
fn secret() u32 {
  return 40
}
'''
ASM_MAIN = '''#file(raw)
use "std/console"
use "parts/greet"

extern fn from_assembly "from_assembly"() u32

fn main() {
  console.println("{}", from_assembly())
}
'''
# Calls a pub module function and a private one by their dotted symbols.
ASM = '''  .text
  .globl from_assembly
from_assembly:
  pushq %rbx
  call "parts.greet.hello"
  movl %eax, %ebx
  call "parts.greet.secret"
  addl %ebx, %eax
  popq %rbx
  ret
'''
TRACE = '''use "parts/greet"

fn main() {
  greet.fail(3)
}
'''
FAIL = '''pub fn fail(index: usize) {
  items := [1, 2]
  _ = items[index]
}
'''
OTHER = '''pub fn hello() u32 {
  return 2
}
'''


def run(*command):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=180)
    if result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result.stdout


def project(at):
    (at / 'parts/greet').mkdir(parents=True)
    (at / 'other/greet').mkdir(parents=True)
    (at / 'main.dyn').write_text(MAIN.replace('use "other/greet"', 'use other "other/greet"'))
    (at / 'parts/greet/greet.dyn').write_text(GREET)
    (at / 'other/greet/greet.dyn').write_text(OTHER)


def symbols(path):
    # "address type name"; an instance name may contain spaces.
    return sorted(line.split(' ', 2)[-1] if line[0] != ' ' else line.split(None, 1)[-1]
                  for line in run('nm', path).splitlines() if line.strip())


with tempfile.TemporaryDirectory(prefix='dyn-repro-a-') as first, tempfile.TemporaryDirectory(prefix='dyn-repro-b-') as second:
    a = Path(first) / 'x' / 'app'
    b = Path(second) / 'deeper' / 'path' / 'app'
    for at in (a, b):
        project(at)
    outputs = {}
    for at in (a, b):
        for mode in ([], ['--release']):
            tag = 'release' if mode else 'debug'
            exe = at.parent / f'app-{tag}'
            run(DYN, 'build', at, '--quiet', '--no-cache', '--output', exe, *mode)
            assert run(exe) == '1 2\n'
            obj = at.parent / f'obj-{tag}'
            run(DYN, 'build', at, '--quiet', '--no-cache', '--emit-object', '--no-link', '--output', obj, *mode)
            outputs[(at, tag)] = (symbols(exe), symbols(str(obj) + '.o'), Path(str(obj) + '.o'))
    for tag in ('debug', 'release'):
        exe_a, obj_a, file_a = outputs[(a, tag)]
        exe_b, obj_b, file_b = outputs[(b, tag)]
        assert exe_a == exe_b, (tag, set(exe_a) ^ set(exe_b))
        assert obj_a == obj_b, (tag, set(obj_a) ^ set(obj_b))
        assert {'parts.greet.hello', 'other.greet.hello', 'main'} <= set(obj_a), (tag, obj_a)
        assert not any(s.startswith('dyn_m') for s in exe_a), (tag, [s for s in exe_a if s.startswith('dyn_m')])
        assert ('std.console.println' in exe_a if tag == 'debug' else 'std.console.println_plain' in exe_a or 'std.console.println' in exe_a), tag
        if tag == 'debug':
            assert 'core.math.min.u32' in exe_a and 'parts.greet.pick.([]const u8)' in exe_a, [s for s in exe_a if 'pick' in s]
    assert outputs[(a, 'release')][2].read_bytes() == outputs[(b, 'release')][2].read_bytes()

    # Assembly calls Dyn functions by their dotted names; the linker keeps the
    # private one, which no Dyn code calls, and makes it global.
    app = Path(first) / 'asm'
    (app / 'parts/greet').mkdir(parents=True)
    (app / 'main.dyn').write_text(ASM_MAIN)
    (app / 'parts/greet/greet.dyn').write_text(GREET)
    (app / 'call.S').write_text(ASM)
    run('clang', '-c', '--target=x86_64-linux-gnu', app / 'call.S', '-o', app / 'call.o')
    for mode in ([], ['--release']):
        exe = app.parent / ('asm-' + ('release' if mode else 'debug'))
        run(DYN, 'build', app, '--quiet', '--no-cache', '--link', app / 'call.o', '--output', exe, *mode)
        assert run(exe) == '41\n', mode
        assert any(line.endswith((' T parts.greet.secret', ' t parts.greet.secret'))
                   for line in run('nm', exe).splitlines()), mode

    # A stack trace names module functions readably.
    trace = Path(first) / 'trace'
    (trace / 'parts/greet').mkdir(parents=True)
    (trace / 'main.dyn').write_text(TRACE)
    (trace / 'parts/greet/greet.dyn').write_text(FAIL)
    run(DYN, 'build', trace, '--quiet', '--no-cache', '--output', trace.parent / 'trace-debug')
    failed = subprocess.run([trace.parent / 'trace-debug'], capture_output=True, text=True, timeout=60)
    assert failed.returncode and 'in parts.greet.fail' in failed.stderr and 'at parts.greet.fail (' in failed.stderr, failed.stderr
print('PASS readable symbols: identical names from two directories, distinct same-named modules, assembly calls, traces')
