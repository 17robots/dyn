#!/usr/bin/env python3
"""dyn run --check-memory does not report process.start()'s arena.

That arena lives for the whole program and is released when it ends, so a
program that only uses it reports nothing, and an arena the program makes
and never releases is still reported."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
CLEAN = '''use "heap/mem"
use "std/process"

fn main() {
  program := process.start()
  _ = mem.push_bytes(program.arena, 32)
}
'''
LEAKING = '''use "heap/mem"
use "std/process"

fn main() {
  program := process.start()
  _ = mem.push_bytes(program.arena, 32)
  arena := mem.arena_alloc(0)
  mem.arena_label(arena, "cache")
  _ = mem.push_bytes(arena, 16)
}
'''
REPORT = 'was never released'


def run(source):
    with tempfile.TemporaryDirectory(prefix='dyn-program-arena-') as temporary:
        project = Path(temporary)
        (project / 'main.dyn').write_text(source)
        return subprocess.run([DYN, 'run', str(project), '--check-memory'], env=ENV,
                              capture_output=True, text=True, timeout=300)


result = run(CLEAN)
assert result.returncode == 0, (result.stdout, result.stderr)
assert REPORT not in result.stderr, result.stderr
result = run(LEAKING)
assert result.returncode == 0, (result.stdout, result.stderr)
reports = [line for line in result.stderr.splitlines() if REPORT in line]
assert reports == ["warning: arena 'cache' was never released (16 bytes in use)"], result.stderr
print('PASS dyn run --check-memory: the process.start() arena is not reported; a leaked arena is')
