#!/usr/bin/env python3
"""dyn test runs each test in its own process: a panic ends only its own
test, the run ends with the failing names and a summary, the command fails,
and stack traces stop at the test (no harness frames). dyn fuzz keeps going
past a failing target too."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
MAIN = '''pub fn add(a: i32, b: i32) i32 {
  return a + b
}

pub enum Problem { Broken }

fn main() {
}

fn fuzz_short(input: []const u8) {
  if input.len > 40 { #panic("too long") }
}

fn fuzz_any(input: []const u8) {
  _ = input
}
'''
TESTS = '''use process "std/process"
use testing "std/testing"

fn test_add() {
  testing.expect_equal(add(2, 2), 4, "2 + 2")
}

fn test_add_wrong() {
  testing.expect_equal(add(2, 2), 5, "2 + 2 is not 5")
}

fn test_returns_failure() !Problem {
  fail .Broken
}

fn test_after_failures() {
  testing.expect(add(1, 1) == 2, "1 + 1")
}

fn test_arguments() {
  testing.expect_equal(process.start().args.len, 1, "a test gets no arguments")
}
'''


def run(*arguments):
    return subprocess.run([DYN, *arguments], env=ENV, capture_output=True, text=True, timeout=300)


with tempfile.TemporaryDirectory(prefix='dyn-test-isolation-') as temporary:
    module = Path(temporary) / 'math'
    module.mkdir()
    (module / 'main.dyn').write_text(MAIN)
    (module / 'math_test.dyn').write_text(TESTS)
    def strip_timing(lines):
        return [re.sub(r' \(\d+ms\)$', '', line) for line in lines]

    for mode in ([], ['--release']):
        result = run('test', str(module), *mode)
        assert result.returncode == 1, (mode, result.stdout, result.stderr)
        raw_lines = result.stdout.splitlines()
        assert re.search(r'^PASS test_add \(\d+ms\)$', raw_lines[0]), raw_lines[0]
        assert re.search(r'^test result: FAILED\. 3 passed; 2 failed \(\d+ms\)$', raw_lines[-1]), raw_lines[-1]
        lines = strip_timing(raw_lines)
        assert lines == ['PASS test_add', 'FAIL test_add_wrong', 'error: Broken', 'FAIL test_returns_failure',
                         'PASS test_after_failures', 'PASS test_arguments', '', 'failures:', '  test_add_wrong',
                         '  test_returns_failure', 'test result: FAILED. 3 passed; 2 failed'], (mode, result.stdout)
        assert '2 + 2 is not 5\n  expected: 5\n  actual:   4\n' in result.stderr, (mode, result.stderr)
        assert '__dyn' not in result.stderr, (mode, result.stderr)
        if not mode:
            assert 'at test_add_wrong (' in result.stderr and 'math_test.dyn:9)' in result.stderr, result.stderr
    passing = run('test', str(module), '--filter', 'test_add')
    assert passing.returncode == 1 and 'test result: FAILED. 1 passed; 1 failed' in passing.stdout, passing.stdout
    passing = run('test', str(module), '--filter', 'after')
    assert passing.returncode == 0, passing.stdout
    assert strip_timing(passing.stdout.splitlines()) == ['PASS test_after_failures', 'test result: ok. 1 passed; 0 failed'], passing.stdout
    fuzz = run('fuzz', str(module), '--iterations', '200')
    assert fuzz.returncode == 1, (fuzz.stdout, fuzz.stderr)
    assert fuzz.stdout.splitlines() == ['FUZZ fuzz_short: FAILED', 'FUZZ fuzz_any: OK (200 iterations)'], fuzz.stdout
    assert 'too long' in fuzz.stderr and '__dyn' not in fuzz.stderr, fuzz.stderr
print('PASS dyn test runs each test alone, reports every failure and summarizes; fuzz continues past a failure')
