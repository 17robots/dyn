#!/usr/bin/env python3
"""--check-memory gives each call of the program's own functions a debug
frame for the locals whose address it takes: fresh pages, given back when
the call returns and never handed out again. An address that outlives its
call faults at its first use instead of reading whatever the stack holds
next. Without the flag nothing changes. A local declared without a value in
a loop is zeroed on every pass, as on the stack. Targets without page
protection (wasm, bare metal) build as before."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())

PROGRAM = '''use "std/console"

struct Point { x: i32, y: i32 }
struct Holder { p: *Point, items: []i32 }

fn fill(h: *Holder) {
  local := Point{ x: 3, y: 4 }
  storage: [4]i32
  storage[1] = 7
  h.p = &local
  h.items = storage[..]
  console.println("inside {} {}", h.p.x, h.items[1])
}

fn sum(n: usize) i32 {
  total: i32 = 0
  p := &total
  for i in 0..n {
    count: i32
    count += #cast(i32, i)
    p.* += count
  }
  return total
}

fn copy_out() Point {
  local := Point{ x: 5, y: 6 }
  p := &local
  p.y += 1
  return local
}

fn expr_if_case_framed(flag: bool, sel: i32) i32 {
  pt := Point{ x: 11, y: 22 }
  p := &pt
  p.x += 1
  arr: [3]i32 = [10, 20, 30]
  a: i32
  if flag && pt.x == 12 { a = arr[1..2][0] } else { a = pt.y }
  b: i32
  case sel {
    1 => b = pt.x + arr[0]
    _ => b = pt.y + arr[2]
  }
  return a + b
}

fn main() {
  h: Holder
  console.println("sum {}", sum(5))
  point := copy_out()
  console.println("copy {} {}", point.x, point.y)
  console.println("expr {} {}", expr_if_case_framed(true, 1), expr_if_case_framed(false, 2))
  fill(&h)
  console.println("after {}", h.p.x)
}
'''


def run(command, **options):
    return subprocess.run(command, capture_output=True, text=True, timeout=300, **options)


with tempfile.TemporaryDirectory(prefix='dyn-debug-frames-') as temporary:
    work = Path(temporary)
    source = work / 'frames'
    source.mkdir()
    (source / 'main.dyn').write_text(PROGRAM)
    for flags in ([], ['--release']):
        plain = run([DYN, 'run', '--quiet', *flags, str(source)])
        assert plain.returncode == 0, plain
        assert plain.stdout == 'sum 10\ncopy 5 7\nexpr 42 74\ninside 3 7\nafter 3\n', plain.stdout
        checked = run([DYN, 'run', '--quiet', '--check-memory', *flags, str(source)])
        assert checked.returncode != 0, checked
        assert checked.stdout == 'sum 10\ncopy 5 7\nexpr 42 74\ninside 3 7\n', checked.stdout
        if not flags:
            # Debug builds report the fault like a panic; release ones stop.
            assert 'memory fault' in checked.stderr, checked.stderr
            line = PROGRAM.splitlines().index('  console.println("after {}", h.p.x)') + 1
            assert f'main.dyn:{line})' in checked.stderr, (line, checked.stderr)
    for target in ('aarch64-linux', 'x86_64-macos', 'aarch64-macos', 'x86_64-windows', 'wasm32-wasi', 'riscv64-none'):
        built = run([DYN, 'build', '--quiet', '--check-memory', '--target', target, str(source),
                     '--output', str(work / ('frames-' + target))])
        assert built.returncode == 0, (target, built.stderr)
    emulator = shutil.which('qemu-aarch64')
    if emulator and os.uname().sysname == 'Linux':
        arm = run([emulator, str(work / 'frames-aarch64-linux')])
        assert arm.returncode != 0 and arm.stdout.endswith('inside 3 7\n'), arm
print('PASS debug frames: --check-memory faults on a local used after its call returned; plain builds unchanged')
