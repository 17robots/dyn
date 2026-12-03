#!/usr/bin/env python3
"""testing.expect_equal reports the message, the expected value and the
actual one, as console.println prints them, with text quoted."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
CASES = {
    'testing.expect_equal(2 + 2, 5, "sum")': 'sum\n  expected: 5\n  actual:   4\n',
    'testing.expect_equal<[]const u8>("dyn", "dun", "name")': 'name\n  expected: "dun"\n  actual:   "dyn"\n',
    'testing.expect_equal(Color.Red, Color.Blue, "color")': 'color\n  expected: Blue\n  actual:   Red\n',
    'testing.expect_equal(1.5, 1.5, "same")\n  testing.expect_equal(true, false, "flag")': 'flag\n  expected: false\n  actual:   true\n',
}

with tempfile.TemporaryDirectory(prefix='dyn-expect-equal-') as temporary:
    for index, (call, expected) in enumerate(CASES.items()):
        source = Path(temporary) / f'case{index}.dyn'
        source.write_text('use testing "std/testing"\n\nenum Color { Red, Blue }\n\n'
                          f'fn main() {{\n  {call}\n}}\n')
        for mode in ([], ['--release']):
            result = subprocess.run([DYN, 'run', *mode, '--no-cache', str(source)], env=ENV, capture_output=True,
                                    text=True, timeout=120)
            assert result.returncode == 101, (call, mode, result.stdout, result.stderr)
            assert result.stderr.startswith(expected), (call, mode, result.stderr)
print('PASS testing.expect_equal reports the expected and actual values')
