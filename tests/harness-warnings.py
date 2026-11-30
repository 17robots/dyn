#!/usr/bin/env python3
"""dyn test, bench and fuzz warn about a prefixed function they cannot call.

A test_ function with parameters or a result, a fallible bench_, or a fuzz_
without its one input parameter is not run. Each command names it with a
warning at its declaration, runs the rest, and keeps its exit status."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
SOURCE = '''fn add(a: i32, b: i32) i32 {
  return a + b
}

fn test_add() {
  if add(1, 2) != 3 { #panic("add") }
}

fn test_with_input(x: i32) {
  _ = x
}

fn test_value() i32 {
  return 1
}

fn bench_add() {
  _ = add(3, 4)
}

fn bench_fallible() ! {
  if add(1, 1) != 2 { fail }
}

fn fuzz_bytes(input: []const u8) {
  _ = input.len
}

fn fuzz_nothing() {}

fn main() {}
'''
EXPECTED = {
    'test': (['test_with_input', 'test_value'], 'PASS test_add'),
    'bench': (['bench_fallible'], 'BENCH bench_add'),
    'fuzz': (['fuzz_nothing'], 'FUZZ fuzz_bytes: OK'),
}

with tempfile.TemporaryDirectory(prefix='dyn-harness-warnings-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(SOURCE)
    for command, (skipped, ran) in EXPECTED.items():
        result = subprocess.run([DYN, command, str(project), '--iterations', '10'], env=ENV, capture_output=True,
                                text=True, timeout=300)
        assert result.returncode == 0, (command, result.stdout, result.stderr)
        assert ran in result.stdout, (command, result.stdout)
        warnings = [line for line in result.stderr.splitlines() if ': warning: ' in line]
        assert len(warnings) == len(skipped), (command, result.stderr)
        for name, warning in zip(skipped, warnings):
            assert f"dyn {command} does not run '{name}'" in warning, (command, warning)
            line = SOURCE[:SOURCE.index(f'fn {name}')].count('\n') + 1
            assert warning.startswith(f'{project / "main.dyn"}:{line}:4:'), (command, warning)
print('PASS dyn test/bench/fuzz: functions they cannot call are named with a warning; the rest run')
