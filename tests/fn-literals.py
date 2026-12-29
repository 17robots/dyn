#!/usr/bin/env python3
"""Tests for non-capturing inline function literals fn(...) R { ... }."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())


def run_dyn(source: str, extra_args=()):
    with tempfile.TemporaryDirectory(prefix='dyn-fnlit-') as td:
        p = Path(td) / 'main.dyn'
        out = Path(td) / 'prog'
        p.write_text(source, encoding='utf-8')
        build = subprocess.run(
            [DYN, 'build', '--no-cache', *extra_args, str(p), '-o', str(out)],
            capture_output=True, text=True, timeout=60,
        )
        assert build.returncode == 0, f'build failed:\n{build.stdout}\n{build.stderr}'
        run = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
        return run


def check_dyn(source: str):
    with tempfile.TemporaryDirectory(prefix='dyn-fnlit-') as td:
        p = Path(td) / 'main.dyn'
        p.write_text(source, encoding='utf-8')
        return subprocess.run(
            [DYN, 'check', '--no-cache', str(p)],
            capture_output=True, text=True, timeout=30,
        )


class FnLiteralTests(unittest.TestCase):
    def test_callbacks_generics_const_region_and_nested(self):
        src = r'''use "std/console"
use "core/fmt"

struct Op {
  apply: fn(i32, i32) i32,
}

const Ops := [
  Op{ apply: fn(a, b: i32) i32 { return a + b } },
  Op{ apply: fn(a, b: i32) i32 { return a * b } },
]

fn sort_by<T>(xs: []T, less: fn(T, T) bool) {
  n := xs.len
  for i in 0..n {
    for j in (i + 1)..n {
      if less(xs[j], xs[i]) {
        tmp := xs[i]
        xs[i] = xs[j]
        xs[j] = tmp
      }
    }
  }
}

fn sort_desc<T>(xs: []T) {
  sort_by(xs, fn(a, b: T) bool { return a > b })
}

fn make_pair(a: i32, b: i32) []i32 in region {
  f := fn(x, y: i32) []i32 in region {
    s := #alloc_many(i32, 2)
    s[0] = x
    s[1] = y
    return s
  }
  return f(a, b)
}

fn main() {
  // Callback with grouped params
  xs: [5]i32 = [4, 1, 5, 2, 3]
  sort_by(xs[..], fn(a, b: i32) bool { return a < b })
  #assert(#typeof(fn(i32) i32).size == #typeof(rawptr).size)
  console.println("{},{},{},{},{}", xs[0], xs[1], xs[2], xs[3], xs[4])

  // Inside generic function using T
  sort_desc(xs[..])
  console.println("{},{},{},{},{}", xs[0], xs[1], xs[2], xs[3], xs[4])

  // Immediate call and if condition
  v := fn(x: i32) i32 { return x * 3 }(14)
  if fn(x: i32) bool { return x == 42 }(v) {
    console.println("imm={}", v)
  }

  // Const table of fn literals
  console.println("ops={},{}", Ops[0].apply(3, 4), Ops[1].apply(3, 4))

  // Nested inline fn literals
  outer := fn(x: i32) i32 {
    inner := fn(y: i32) i32 { return y + 10 }
    return inner(x) * 2
  }
  console.println("nested={}", outer(5))

  // in region fn literal
  region {
    pair := make_pair(7, 9)
    console.println("region={},{}", pair[0], pair[1])
  }
}
'''
        expected = '1,2,3,4,5\n5,4,3,2,1\nimm=42\nops=7,12\nnested=30\nregion=7,9\n'
        for mode in ((), ('--release',)):
            r = run_dyn(src, mode)
            self.assertEqual(r.returncode, 0, f'mode={mode} stderr={r.stderr}')
            self.assertEqual(r.stdout, expected, f'mode={mode}')

    def test_forbid_capture_local_and_param(self):
        src = '''fn foo(p: i32) i32 {
  x := 10
  f := fn(a: i32) i32 { return a + x }
  return f(p)
}
fn main() {
  _ = foo(1)
}
'''
        r = check_dyn(src)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("function literal cannot capture enclosing local 'x'", r.stderr, r.stderr)

        src2 = '''fn foo(p: i32) i32 {
  f := fn(a: i32) i32 { return a + p }
  return f(1)
}
fn main() {
  _ = foo(1)
}
'''
        r2 = check_dyn(src2)
        self.assertNotEqual(r2.returncode, 0)
        self.assertIn("function literal cannot capture enclosing local 'p'", r2.stderr, r2.stderr)

    def test_emit_c(self):
        src = '''fn apply(x: i32, f: fn(i32) i32) i32 {
  return f(x)
}
fn main() {
  v := apply(20, fn(n: i32) i32 { return n + 22 })
  if v != 42 { #panic("bad") }
}
'''
        with tempfile.TemporaryDirectory(prefix='dyn-fnlit-c-') as td:
            p = Path(td) / 'main.dyn'
            cfile = Path(td) / 'out.c'
            p.write_text(src, encoding='utf-8')
            res = subprocess.run(
                [DYN, 'build', '--emit-c', '--no-cache', str(p), '-o', str(cfile)],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            exe = Path(td) / 'cprog'
            cc = subprocess.run(['cc', '-std=c11', str(cfile), '-lm', '-o', str(exe)],
                                capture_output=True, text=True, timeout=30)
            self.assertEqual(cc.returncode, 0, cc.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == '__main__':
    unittest.main()
