#!/usr/bin/env python3
"""Tests for padded struct map keys and hardened custom map[K, hash, eq]V."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())


def run_dyn(source: str, extra_args=()):
    with tempfile.TemporaryDirectory(prefix='dyn-mapkeys-') as td:
        p = Path(td) / 'main.dyn'
        out = Path(td) / 'prog'
        p.write_text(source, encoding='utf-8')
        build = subprocess.run(
            [DYN, 'build', '--no-cache', *extra_args, str(p), '-o', str(out)],
            capture_output=True, text=True, timeout=60,
        )
        assert build.returncode == 0, f'build failed:\n{build.stdout}\n{build.stderr}'
        return subprocess.run([str(out)], capture_output=True, text=True, timeout=30)


def check_dyn(source: str):
    with tempfile.TemporaryDirectory(prefix='dyn-mapkeys-') as td:
        p = Path(td) / 'main.dyn'
        p.write_text(source, encoding='utf-8')
        return subprocess.run(
            [DYN, 'check', '--no-cache', str(p)],
            capture_output=True, text=True, timeout=30,
        )


class MapCustomKeysTests(unittest.TestCase):
    def test_padded_struct_and_inline_fn_literal_custom_map(self):
        src = r'''use "std/console"

struct PaddedKey {
  tag: u8,
  id: u32,
  active: bool,
  seq: u64,
}

struct StrPair {
  ns: str,
  name: str,
}

fn hash_pair(seed: u64, k: StrPair) u64 {
  h := seed
  for b in k.ns {
    h = #wrapping((h ^ #cast(u64, b)) * 0x100000001b3)
  }
  h = #wrapping(h ^ 0xff)
  for b in k.name {
    h = #wrapping((h ^ #cast(u64, b)) * 0x100000001b3)
  }
  return h
}

fn eq_pair(a, b: StrPair) bool {
  return a.ns == b.ns && a.name == b.name
}

fn main() {
  region {
    // Padded struct key (has padding bytes between tag/id and active/seq)
    m: map[PaddedKey]i32
    k1 := PaddedKey{ tag: 1, id: 100, active: true, seq: 9001 }
    k2 := PaddedKey{ tag: 1, id: 100, active: false, seq: 9001 }
    k3 := PaddedKey{ tag: 2, id: 100, active: true, seq: 9001 }
    #set(&m, k1, 10)
    #set(&m, k2, 20)
    #set(&m, k3, 30)
    p1 := #get(&m, k1) catch nil
    p2 := #get(&m, k2) catch nil
    p3 := #get(&m, k3) catch nil
    console.println("padded={},{},{}", p1.*, p2.*, p3.*)

    // Array of padded structs as key
    am: map[[2]PaddedKey]i32
    ak := [k1, k2]
    #set(&am, ak, 77)
    pa := #get(&am, [k1, k2]) catch nil
    console.println("arr={}", pa.*)

    // Named custom hash + eq for struct containing str fields
    sm: map[StrPair, hash_pair, eq_pair]i32
    #set(&sm, StrPair{ ns: "app", name: "port" }, 8080)
    #set(&sm, StrPair{ ns: "db", name: "port" }, 5432)
    ps1 := #get(&sm, StrPair{ ns: "app", name: "port" }) catch nil
    ps2 := #get(&sm, StrPair{ ns: "db", name: "port" }) catch nil
    console.println("named={},{}", ps1.*, ps2.*)

    // Inline function literals directly inside map[K, hash_fn, eq_fn]V
    im: map[f32, fn(x: f32) u64 {
      v := x
      if v == 0.0 { v = 0.0 }
      return #cast(u64, #bitcast(u32, v))
    }, fn(a, b: f32) bool {
      return a == b
    }]i32
    #set(&im, 1.5, 15)
    #set(&im, 0.0, 100)
    pi1 := #get(&im, 1.5) catch nil
    pi2 := #get(&im, -0.0) catch nil
    console.println("inline={},{}", pi1.*, pi2.*)
  }
}
'''
        expected = 'padded=10,20,30\narr=77\nnamed=8080,5432\ninline=15,100\n'
        for mode in ((), ('--release',)):
            r = run_dyn(src, mode)
            self.assertEqual(r.returncode, 0, f'mode={mode} stderr={r.stderr}')
            self.assertEqual(r.stdout, expected, f'mode={mode}')

    def test_reject_invalid_custom_hash_eq(self):
        src_generic = '''fn h<T>(x: T) u64 { return 0 }
fn e(a, b: f32) bool { return a == b }
fn main() {
  region {
    m: map[f32, h, e]i32
    _ = m.len
  }
}
'''
        r = check_dyn(src_generic)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('map hash function cannot be generic', r.stderr, r.stderr)

        src_region = '''fn h(x: f32) u64 in region { return 0 }
fn e(a, b: f32) bool { return a == b }
fn main() {
  region {
    m: map[f32, h, e]i32
    _ = m.len
  }
}
'''
        r2 = check_dyn(src_region)
        self.assertNotEqual(r2.returncode, 0)
        self.assertIn("cannot be variadic or require 'in region'", r2.stderr, r2.stderr)


if __name__ == '__main__':
    unittest.main()
