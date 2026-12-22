#!/usr/bin/env python3
"""Debug panics: the check message names the statement's file and line and, for
an index, the index and the length; the stack trace, walked from frame
pointers, names each caller's call line."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())
if platform.system() != 'Linux' or platform.machine() != 'x86_64':
    print('SKIP debug panics: Linux x86-64 execution')
    raise SystemExit(0)
SOURCE = '''use "std/console"
use "std/process"

fn get(values: []i32, at: i64) i32 {
  next := at + 1
  return values[#cast(usize, next)]
}

fn middle(values: []i32, at: i64) i32 {
  console.println("calling")
  return get(values, at)
}

fn cleaned(values: []i32, at: usize) i32 {
  defer console.println("cleanup")
  return values[at]
}

fn main() {
  program := process.start()
  values: [4]i32
  if program.args.len > 1 {
    _ = cleaned(values[..], 6)
  }
  _ = middle(values[..], 8)
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-debug-panics-') as directory:
    work = Path(directory)
    main = work / 'main.dyn'
    main.write_text(SOURCE)
    output = work / 'ssa'
    built = subprocess.run([DYN, 'build', '--no-cache', str(work), '--output', str(output)],
                           capture_output=True, text=True, timeout=120)
    assert built.returncode == 0, built.stderr
    result = subprocess.run([str(output)], capture_output=True, text=True, timeout=30)
    assert result.returncode == 101, result
    lines = result.stderr.splitlines()
    assert lines[0] == f'index out of bounds (index.ok) in get at {main}:6: index 9, length 4', lines
    assert lines[1:5] == ['stack trace:', f'  at get ({main}:6)', f'  at middle ({main}:11)',
                          f'  at main ({main}:25)'], lines
    # A pending defer does not run on a failed check, and the report
    # still carries the values.
    result = subprocess.run([str(output), 'x'], capture_output=True, text=True, timeout=30)
    expected = f'index out of bounds (index.ok) in cleaned at {main}:16: index 6, length 4'
    assert result.stdout == '' and result.stderr.splitlines()[0] == expected, result
    assert result.stderr.splitlines()[1:4] == ['stack trace:', f'  at cleaned ({main}:16)',
                                               f'  at main ({main}:23)'], result
# A deep stack keeps its 48 innermost and 16 outermost frames and counts the
# rest: deep's own failing line, its 70 recursive calls, then main.
DEEP = '''use "std/console"

fn shallow(n: u64) u64 {
  return n + 1
}

fn deep(n: u64, values: []u64) u64 {
  if n == 0 {
    return values[#cast(usize, n) + 3]
  }
  return deep(n - 1, values) + 1
}

fn main() {
  values: [2]u64 = [1, 2]
  total: u64 = 0
  for i in 0..100 {
    total += shallow(#cast(u64, i))
  }
  console.println("{}", total)
  console.println("{}", deep(70, values[..]))
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-debug-deep-') as directory:
    work = Path(directory)
    main = work / 'main.dyn'
    main.write_text(DEEP)
    output = work / 'ssa'
    built = subprocess.run([DYN, 'build', '--no-cache', str(work), '--output', str(output)],
                           capture_output=True, text=True, timeout=120)
    assert built.returncode == 0, built.stderr
    result = subprocess.run([str(output)], capture_output=True, text=True, timeout=30)
    lines = result.stderr.splitlines()
    assert result.returncode == 101 and result.stdout == '5050\n', result
    trace = lines[lines.index('stack trace:') + 1:]
    recursive = f'  at deep ({main}:11)'
    assert trace == [f'  at deep ({main}:9)'] + [recursive] * 47 + ['  ... 8 more frames'] + \
        [recursive] * 15 + [f'  at main ({main}:21)'], lines
print('PASS debug panics: located checks, index and length, call lines in traces')
