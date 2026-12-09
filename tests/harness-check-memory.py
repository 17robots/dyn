#!/usr/bin/env python3
"""dyn test, bench and fuzz --check-memory report only the user's arenas.

The harness main reads its target index into a buffer arena on its own
stack, so a clean test, benchmark or fuzz target reports no arena never
released, and one that leaks its own arena still does."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
CLEAN = '''use "std/testing"

fn test_nothing() {
  testing.expect(true, "true")
}

fn bench_nothing() {}

fn fuzz_nothing(input: []const u8) {
  _ = input.len
}
'''
LEAKING = '''use "heap/mem"

fn test_leaks() {
  arena := mem.arena_alloc(0)
  _ = mem.push_bytes(arena, 16)
}
'''
REPORT = 'was never released'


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
        assert REPORT not in result.stderr, (command, result.stderr)
    (project / 'leak_test.dyn').write_text(LEAKING)
    result = run('test', project)
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert 'PASS test_leaks' in result.stdout, result.stdout
    reports = [line for line in result.stderr.splitlines() if REPORT in line]
    assert reports == ['warning: an unnamed arena was never released (16 bytes in use)'], result.stderr
print('PASS dyn test/bench/fuzz --check-memory: the harness releases its arena; a leaking test is reported')
