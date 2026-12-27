#!/usr/bin/env python3
"""Tests for bounded pure-function CTFE in const declarations and #assert."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())


def run_dyn(source: str, extra_args=()):
    with tempfile.TemporaryDirectory(prefix='dyn-ctfe-') as td:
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
    with tempfile.TemporaryDirectory(prefix='dyn-ctfe-') as td:
        p = Path(td) / 'main.dyn'
        p.write_text(source, encoding='utf-8')
        return subprocess.run(
            [DYN, 'check', '--no-cache', str(p)],
            capture_output=True, text=True, timeout=30,
        )


class CtfeConstTests(unittest.TestCase):
    def test_crc32_lex_twiddle_and_struct_tables(self):
        src = r'''use "std/console"
use "core/math"

fn make_crc32_table() [256]u32 {
  table: [256]u32
  for i in 0..256 {
    c := #cast(u32, i)
    for _ in 0..8 {
      if (c & 1) != 0 {
        c = (c >> 1) ^ 0xedb88320
      } else {
        c = c >> 1
      }
    }
    table[i] = c
  }
  return table
}

const Crc32Table := make_crc32_table()
#assert(Crc32Table[0] == 0)
#assert(Crc32Table[1] == 0x77073096)
#assert(Crc32Table[255] == 0x2d02ef8d)

fn crc32_ieee(data: []const u8) u32 {
  crc: u32 = 0xffffffff
  for b in data {
    idx := #cast(usize, (crc ^ #cast(u32, b)) & 0xff)
    crc = (crc >> 8) ^ Crc32Table[idx]
  }
  return crc ^ 0xffffffff
}

struct Twiddle {
  re: f64,
  im: f64,
}

fn make_twiddles() [8]Twiddle {
  out: [8]Twiddle
  for k in 0..8 {
    angle := -2.0 * math.Pi * #cast(f64, k) / 8.0
    out[k] = Twiddle{ re: math.cos(angle), im: math.sin(angle) }
  }
  return out
}

const Twiddles: [8]Twiddle = make_twiddles()

fn make_ascii_class() [128]u8 {
  t: [128]u8
  for i in 0..128 {
    b := #cast(u8, i)
    if (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_' {
      t[i] = 1
    } else if b >= '0' && b <= '9' {
      t[i] = 2
    }
  }
  return t
}

const AsciiClass := make_ascii_class()

fn factorial(n: u64) u64 {
  if n <= 1 { return 1 }
  return n * factorial(n - 1)
}

const Fact10 := factorial(10)
#assert(Fact10 == 3628800)
#assert(factorial(6) == 720)

fn main() {
  got := crc32_ieee("123456789")
  console.println("crc={}", got)
  console.println("fact10={}", Fact10)
  console.println("cls={},{},{}", AsciiClass[#cast(usize, 'Z')], AsciiClass[#cast(usize, '5')], AsciiClass[#cast(usize, '!')])
  // Twiddles[2] = cos(-pi/2), sin(-pi/2) = (0, -1)
  ok_tw := math.abs(Twiddles[2].re) < 1e-12 && math.abs(Twiddles[2].im + 1.0) < 1e-12
  console.println("tw={}", ok_tw)
}
'''
        expected = f'crc={0xCBF43926}\nfact10=3628800\ncls=1,2,0\ntw=true\n'
        for mode in ((), ('--release',)):
            r = run_dyn(src, mode)
            self.assertEqual(r.returncode, 0, f'mode={mode} stderr={r.stderr}')
            self.assertEqual(r.stdout, expected, f'mode={mode}')

    def test_cross_module_pub_const_ctfe(self):
        with tempfile.TemporaryDirectory(prefix='dyn-ctfe-mod-') as td:
            root = Path(td)
            (root / 'lut').mkdir()
            (root / 'lut' / 'lut.dyn').write_text('''fn build_squares() [16]u32 {
  t: [16]u32
  for i in 0..16 {
    x := #cast(u32, i)
    t[i] = x * x
  }
  return t
}

pub const Squares: [16]u32 = build_squares()
''', encoding='utf-8')
            (root / 'main.dyn').write_text(r'''use "./lut"
use "std/console"

#assert(lut.Squares[12] == 144)

fn main() {
  console.println("sq={}", lut.Squares[15])
}
''', encoding='utf-8')
            out = root / 'prog'
            build = subprocess.run(
                [DYN, 'build', '--no-cache', str(root / 'main.dyn'), '-o', str(out)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stdout, 'sq=225\n')

    def test_ctfe_safety_rejections(self):
        # 1. Overflow without #wrapping
        r = check_dyn('''fn bad() u8 {
  x: u8 = 200
  return x + 100
}
const X := bad()
fn main() { _ = X }
''')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('overflow in compile-time evaluation', r.stderr, r.stderr)

        # 2. Mutable global access
        r2 = check_dyn('''mut_g: i32 = 5
fn bad() i32 { return mut_g }
const X := bad()
fn main() { _ = X }
''')
        self.assertNotEqual(r2.returncode, 0)
        self.assertIn('mutable global', r2.stderr, r2.stderr)

        # 3. Infinite loop hits step limit
        r3 = check_dyn('''fn spin() i32 {
  for {}
  return 0
}
const X := spin()
fn main() { _ = X }
''')
        self.assertNotEqual(r3.returncode, 0)
        self.assertIn('step limit', r3.stderr, r3.stderr)

        # 4. #panic reached
        r4 = check_dyn('''fn boom() i32 {
  #panic("nope")
}
const X := boom()
fn main() { _ = X }
''')
        self.assertNotEqual(r4.returncode, 0)
        self.assertIn('#panic reached during compile-time evaluation', r4.stderr, r4.stderr)

    def test_ctfe_emit_c(self):
        src = '''fn make_pow2() [8]u32 {
  t: [8]u32
  for i in 0..8 {
    t[i] = #cast(u32, 1) << #cast(u32, i)
  }
  return t
}
const Pow2 := make_pow2()
fn main() {
  if Pow2[7] != 128 { #panic("bad") }
}
'''
        with tempfile.TemporaryDirectory(prefix='dyn-ctfe-c-') as td:
            p = Path(td) / 'main.dyn'
            cfile = Path(td) / 'out.c'
            exe = Path(td) / 'prog'
            p.write_text(src, encoding='utf-8')
            res = subprocess.run(
                [DYN, 'build', '--emit-c', '--no-cache', str(p), '-o', str(cfile)],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            ctext = cfile.read_text(encoding='utf-8')
            self.assertIn('128', ctext)
            cc = subprocess.run(['cc', '-std=c11', str(cfile), '-lm', '-o', str(exe)],
                                capture_output=True, text=True, timeout=30)
            self.assertEqual(cc.returncode, 0, cc.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_ctfe_for_in_str_slice_and_array(self):
        src = r'''use "std/console"

fn build_lut() [256]u8 {
  t: [256]u8
  special := "<>&\"'"
  for b in special {
    t[#cast(usize, b)] = 1
  }
  // Indexed iteration over slice of a local array
  extra: [3]u8 = ['a', 'b', 'c']
  for b, i in extra[..] {
    t[#cast(usize, b)] = #cast(u8, i + 2)
  }
  // Pointer iteration mutating an array in place
  nums: [4]u8 = [1, 2, 3, 4]
  for *n in nums {
    n.* *= 10
  }
  t[0] = nums[0] + nums[3]
  // Rvalue array literal iteration
  sum: u8 = 0
  for v in [3, 4, 5] {
    sum += #cast(u8, v)
  }
  t[1] = sum
  return t
}

const Lut := build_lut()
#assert(Lut[#cast(usize, '<')] == 1)
#assert(Lut[#cast(usize, '&')] == 1)
#assert(Lut[#cast(usize, 'a')] == 2)
#assert(Lut[#cast(usize, 'c')] == 4)
#assert(Lut[0] == 50)
#assert(Lut[1] == 12)

fn main() {
  console.println("ok={},{},{},{}", Lut[#cast(usize, '<')], Lut[#cast(usize, 'c')], Lut[0], Lut[1])
}
'''
        for mode in ((), ('--release',)):
            r = run_dyn(src, mode)
            self.assertEqual(r.returncode, 0, f'mode={mode} stderr={r.stderr}')
            self.assertEqual(r.stdout, 'ok=1,4,50,12\n', f'mode={mode}')


if __name__ == '__main__':
    unittest.main()
