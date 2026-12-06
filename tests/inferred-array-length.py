#!/usr/bin/env python3
"""Tests inferred fixed-array length [_]T across locals, consts, globals, generics, fmt, and negative checks."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

OK_SRC = '''use "core/bytes"
use "core/panic"
use "std/console"

struct Item {
  name: []const u8,
  weight: u16,
}

const Labels: [_][]const u8 = ["alpha", "beta", "gamma"]
items: [_]Item = [
  Item{ name: "a", weight: 10 },
  Item{ name: "b", weight: 20 },
]

fn second<T>(a: T, b: T) T {
  pair: [_]T = [a, b]
  return pair[1]
}

fn main() {
  nums: [_]i32 = [1, 2, 3, 4]
  const bytes_arr: [_]u8 = [10, 20, 30]
  panic.assert(Labels.len == 3 && bytes.equal(Labels[2], "gamma"), "const global")
  panic.assert(items.len == 2 && items[1].weight == 20, "global")
  panic.assert(nums.len == 4 && nums[3] == 4, "local")
  panic.assert(bytes_arr.len == 3 && bytes_arr[0] == 10, "local const")
  panic.assert(second<i64>(5, 9) == 9, "generic")
  console.println("inferred array ok")
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-inferred-array-') as d:
        base = pathlib.Path(d)
        ok_dir = base / 'ok'
        ok_dir.mkdir()
        (ok_dir / 'main.dyn').write_text(OK_SRC)

        fmt = subprocess.run([DYN, 'fmt', '-'], input=OK_SRC, capture_output=True, text=True, env=ENV, check=True)
        assert '[_]' in fmt.stdout, fmt.stdout

        for mode in ('--debug', '--release'):
            out = base / f'prog{mode}'
            subprocess.run([DYN, 'build', str(ok_dir), mode, '--no-cache', '--quiet', '--output', str(out)],
                           env=ENV, check=True)
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'inferred array ok' in res.stdout, res.stdout

        negatives = [
            ('no_init', 'fn main() {\n  x: [_]i32\n  _ = x\n}\n', 'requires an array literal'),
            ('non_lit', 'fn main() {\n  a: [2]i32 = [1, 2]\n  x: [_]i32 = a\n  _ = x\n}\n', 'requires an array literal'),
            ('param', 'fn f(x: [_]i32) { _ = x }\nfn main() {}\n', 'only allowed in a variable or constant'),
            ('field', 'struct S { x: [_]i32 }\nfn main() {}\n', 'only allowed in a variable or constant'),
            ('ret', 'fn f() [_]i32 {\n  a: [1]i32 = [0]\n  return a\n}\nfn main() {}\n', 'only allowed in a variable or constant'),
        ]
        for name, code, expect in negatives:
            nd = base / name
            nd.mkdir()
            (nd / 'main.dyn').write_text(code)
            r = subprocess.run([DYN, 'check', str(nd), '--no-cache'], capture_output=True, text=True, env=ENV)
            combined = r.stdout + r.stderr
            assert r.returncode != 0 and expect in combined, (name, combined)

    print('PASS inferred array length [_]T positive, fmt, and negative diagnostics (debug/release)')


if __name__ == '__main__':
    main()
