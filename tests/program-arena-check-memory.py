#!/usr/bin/env python3
"""dyn run --check-memory runs cleanly with process.start()'s Program.mem region.

Program.mem auto-releases when main exits, and lexical regions auto-release on
scope exit, leaving zero leaks under --check-memory."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
CLEAN = '''use "std/process"

fn main() {
  program := process.start()
  in program.mem {
    bytes := #alloc_many(u8, 32)
    bytes[0] = 7
  }
}
'''
SCOPED = '''use "std/process"

fn main() {
  program := process.start()
  in program.mem {
    _ = #alloc_many(u8, 32)
  }
  region cache {
    buf := #alloc_many(u8, 16)
    buf[0] = 42
  }
}
'''
REPORT = 'was never released'


def run(source):
    with tempfile.TemporaryDirectory(prefix='dyn-program-arena-') as temporary:
        project = Path(temporary)
        (project / 'main.dyn').write_text(source)
        return subprocess.run([DYN, 'run', str(project), '--check-memory'], env=ENV,
                              capture_output=True, text=True, timeout=300)


for label, src in (('clean', CLEAN), ('scoped', SCOPED)):
    result = run(src)
    assert result.returncode == 0, (label, result.stdout, result.stderr)
    assert REPORT not in result.stderr, (label, result.stderr)
print('PASS dyn run --check-memory: process.start() Program.mem and scoped regions auto-release cleanly')
