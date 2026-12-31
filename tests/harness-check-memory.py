#!/usr/bin/env python3
"""dyn test, bench and fuzz --check-memory run clean tests without warnings
and fault when a test reads a region page after the region exits."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
CLEAN = '''use "std/testing"

fn test_nothing() {
  region {
    buf := #alloc_many(u8, 16)
    buf[0] = 7
    testing.expect(buf[0] == 7, "region alloc")
  }
}

fn bench_nothing() {}

fn fuzz_nothing(input: []const u8) {
  _ = input.len
}
'''
STALE = '''#file(raw)
use "std/testing"

fn test_stale_region() {
  saved: usize = 0
  region {
    buf := #alloc_many(u8, 16)
    buf[0] = 42
    saved = #cast(usize, &buf[0])
  }
  // Under --check-memory, freed region pages are retired so reading saved faults.
  v := #cast(*u8, saved).*
  testing.expect(v == 42, "stale")
}
'''


def run(command, project):
    return subprocess.run([DYN, command, str(project), '--check-memory', '--iterations', '10'], env=ENV,
                          capture_output=True, text=True, timeout=300)


with tempfile.TemporaryDirectory(prefix='dyn-harness-check-memory-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text('fn main() {}\n')
    (project / 'main_test.dyn').write_text(CLEAN)
    for command, ran in (('test', 'PASS test_nothing'), ('bench', 'BENCH bench_nothing'),
                         ('fuzz', 'FUZZ fuzz_nothing: OK')):
        result = run(command, project)
        assert result.returncode == 0, (command, result.stdout, result.stderr)
        assert ran in result.stdout, (command, result.stdout)
        assert 'warning:' not in result.stderr, (command, result.stderr)
    (project / 'stale_test.dyn').write_text(STALE)
    result = run('test', project)
    assert result.returncode != 0, (result.stdout, result.stderr)
    assert 'memory fault' in result.stderr, (result.stdout, result.stderr)
print('PASS dyn test/bench/fuzz --check-memory: clean region tests pass; stale region access faults')
