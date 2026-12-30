#!/usr/bin/env python3
"""#init(p) under parallel body checking (src/sema_parallel.inc), with
workers forced for a small program (DYN_SEMA_PARALLEL=1 and =4):

  - on a struct with no field defaults, #init(p) becomes `p.* = T{}` with
    no items, whose item index must not point past the merged program's
    items (it used to fail with "failed to lower typed Dyn IR");
  - on any other type it assigns a hidden local declared before the
    statement; the function is checked again serially, and that
    declaration's local must move down with the function's other locals
    (the native backend used to reject the function).

Each build prints what the serial build prints, in debug and release."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

struct Gpu {
  count: u32,
  slots: [4096]u16,
}

struct Plain {
  a: bool,
  b: u32,
}

fn reset(gpu: *Gpu) {
  gpu.count = 0
  zero: [4096]u16
  gpu.slots = zero
}

fn plain(p: *Plain) {
  p.* = Plain{}
}

fn number(n: *u64) {
  n.* = 0
}

fn main() {
  gpu := Gpu{}
  gpu.slots[7] = 3
  gpu.count = 2
  reset(&gpu)
  p := Plain{ a: true, b: 5 }
  plain(&p)
  n: u64 = 9
  number(&n)
  console.println("{} {} {} {} {}", gpu.count, gpu.slots[7], p.a, p.b, n)
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-sema-parallel-init-') as temporary:
    project = Path(temporary) / 'init'
    project.mkdir()
    (project / 'main.dyn').write_text(SOURCE)
    for workers in ('0', '1', '4'):
        for mode in ('--debug', '--release'):
            program = Path(temporary) / f'init-{workers}{mode}'
            env = dict(os.environ, DYN_SDK=str(ROOT), DYN_SEMA_PARALLEL=workers)
            built = subprocess.run([DYN, 'build', str(project), mode, '--quiet', '--no-cache', '--output', str(program)],
                                   capture_output=True, text=True, timeout=180, env=env)
            assert built.returncode == 0, (workers, mode, built.stderr)
            output = subprocess.run([str(program)], capture_output=True, text=True, timeout=30).stdout
            assert output == '0 0 false 0 0\n', (workers, mode, output)
print('PASS sema parallel #init: struct and non-struct #init under 0, 1 and 4 workers, debug and release')
