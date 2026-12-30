#!/usr/bin/env python3
"""Exercise std/testing allocation assertions (alloc_begin, alloc_used,
expect_no_alloc, expect_alloc_at_most) and value assertions (expect_not_equal,
expect_contains, expect_bytes_contains, expect_empty)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

PASS_SOURCE = r'''use "std/testing"

fn test_assertions_pass() {
  testing.expect_not_equal(1, 2, "ints differ")
  testing.expect_not_equal("alpha", "beta", "strings differ")
  a: []const u8 = "abc"
  b: []const u8 = "xyz"
  testing.expect_not_equal(a, b, "bytes differ")
  testing.expect_contains("hello dyn world", "dyn", "substring present")
  testing.expect_bytes_contains("HTTP/1.1 200 OK", "200 OK", "bytes present")
  testing.expect_empty("", "empty string")
}

fn test_alloc_budget_pass() {
  region {
    // Hot path allocating zero bytes.
    m0 := testing.alloc_begin()
    sum: usize = 0
    for i in 0..10 { sum += i }
    testing.expect_equal(sum, 45, "loop sum")
    testing.expect_no_alloc(m0, "pure loop must not allocate")

    // Bounded allocation budget.
    m1 := testing.alloc_begin()
    _ = #alloc_many(u8, 64)
    used := testing.alloc_used(m1)
    testing.expect(used >= 64, "at least 64 bytes used")
    testing.expect_alloc_at_most(m1, 128, "small allocation fits budget")
  }
}

fn main() {}
'''

FAIL_ALLOC_SOURCE = r'''use "std/testing"

fn main() {
  region {
    m := testing.alloc_begin()
    _ = #alloc_many(u8, 32)
    testing.expect_no_alloc(m, "hot path leaked bytes")
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-testing-helpers-') as td:
    ok_dir = Path(td) / 'ok'
    ok_dir.mkdir()
    (ok_dir / 'main.dyn').write_text(PASS_SOURCE, encoding='utf-8')
    r = subprocess.run([DYN, 'test', str(ok_dir)], capture_output=True, text=True, env=ENV, timeout=120)
    assert r.returncode == 0 and '2 passed; 0 failed' in r.stdout, r.stdout + r.stderr

    fail_dir = Path(td) / 'fail_alloc'
    fail_dir.mkdir()
    (fail_dir / 'main.dyn').write_text(FAIL_ALLOC_SOURCE, encoding='utf-8')
    rf = subprocess.run([DYN, 'run', '--quiet', str(fail_dir)], capture_output=True, text=True, env=ENV, timeout=120)
    assert rf.returncode != 0 and 'hot path leaked bytes' in rf.stderr and 'max bytes: 0' in rf.stderr, (rf.returncode, rf.stdout, rf.stderr)

print('PASS std/testing: alloc_begin, expect_no_alloc, expect_alloc_at_most, expect_not_equal, expect_contains, expect_empty')
