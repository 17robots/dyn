#!/usr/bin/env python3
"""Tests for SSA codegen optimizations: IEEE-exact scalar min/max, 128-bit vector FMA,
VP_FNEG/VP_SQRT auto-vectorization, float constant folding, and 16-field SROA."""
import os
import platform
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())

SRC = '''use "std/console"

fn fmin32(a, b: f32) f32 {
  if a < b { return a }
  return b
}

fn fmax32(a, b: f32) f32 {
  if a > b { return a }
  return b
}

fn fmin64_swapped(a, b: f64) f64 {
  if a > b { return b }
  return a
}

fn fmax64_swapped(a, b: f64) f64 {
  if a < b { return b }
  return a
}

fn clamp_slice32(dst: []f32, src: []const f32, lo, hi: f32) {
  for i in 0..dst.len {
    v := src[i]
    v = fmax32(v, lo)
    v = fmin32(v, hi)
    dst[i] = v
  }
}

fn clamp_slice64(dst: []f64, src: []const f64, lo, hi: f64) {
  for i in 0..dst.len {
    v := src[i]
    v = fmax64_swapped(v, lo)
    v = fmin64_swapped(v, hi)
    dst[i] = v
  }
}

fn vec_fma_loop(dst: []f32, a: []const f32, b: []const f32, scale: f32) {
  sv: f32x4 = [scale, scale, scale, scale]
  i: usize = 0
  for i + 4 <= dst.len {
    va: f32x4 = [a[i], a[i + 1], a[i + 2], a[i + 3]]
    vb: f32x4 = [b[i], b[i + 1], b[i + 2], b[i + 3]]
    vr := va * sv + vb
    dst[i] = vr[0]
    dst[i + 1] = vr[1]
    dst[i + 2] = vr[2]
    dst[i + 3] = vr[3]
    i += 4
  }
}

fn neg_and_sqrt_loop(dst: []f32, src: []const f32) {
  for i in 0..dst.len {
    dst[i] = -#sqrt(src[i])
  }
}

fn fold_const_floats() f64 {
  a: f64 = #cast(f64, 3) * 4.5 + 1.5
  b: f32 = #cast(f32, a) / 3.0
  if b == 5.0 {
    return #cast(f64, b) * 2.0
  }
  return -1.0
}

struct Mat4Local {
  m0, m1, m2, m3: f32,
  m4, m5, m6, m7: f32,
  m8, m9, m10, m11: f32,
  m12, m13, m14, m15: f32,
}

fn sroa_16_fields(k: f32) f32 {
  m := Mat4Local{
    m0: k, m1: 1.0, m2: 2.0, m3: 3.0,
    m4: 4.0, m5: k, m6: 6.0, m7: 7.0,
    m8: 8.0, m9: 9.0, m10: k, m11: 11.0,
    m12: 12.0, m13: 13.0, m14: 14.0, m15: k,
  }
  return m.m0 + m.m5 + m.m10 + m.m15 + m.m3 + m.m12
}

fn main() {
  // 1. IEEE-754 exact min/max including NaN and -0.0 / +0.0 ties
  pz32: f32 = 0.0
  nz32: f32 = -0.0
  nan32: f32 = pz32 / pz32
  pz64: f64 = 0.0
  nz64: f64 = -0.0
  nan64: f64 = pz64 / pz64

  // Tie semantics: a < b ? a : b returns 2nd operand on equal (including -0 vs +0) and NaN.
  b1 := #bitcast(u32, fmin32(pz32, nz32))  // must be -0.0 (0x80000000)
  b2 := #bitcast(u32, fmin32(nz32, pz32))  // must be +0.0 (0x00000000)
  b3 := #bitcast(u32, fmin32(nan32, 3.5))  // must be 3.5
  b4 := #bitcast(u32, fmax32(nan32, 4.5))  // must be 4.5
  b5 := #bitcast(u32, fmin32(2.0, 5.0))    // 2.0
  b6 := #bitcast(u32, fmax32(2.0, 5.0))    // 5.0
  b7 := #bitcast(u64, fmin64_swapped(pz64, nz64)) // a > b false -> returns a (+0.0)
  b8 := #bitcast(u64, fmin64_swapped(nz64, pz64)) // a > b false -> returns a (-0.0)
  b9 := #bitcast(u64, fmax64_swapped(nan64, 9.0)) // a < b false -> returns a (NaN -> != itself)
  b10 := #bitcast(u64, fmax64_swapped(9.0, nan64)) // a < b false -> returns a (9.0)

  // Runtime clamp loops (non-constant inputs so minss/maxss/minsd/maxsd are emitted)
  c32_in: [8]f32 = [-5.0, -1.0, 0.0, 2.5, 5.0, 9.0, 12.0, -0.0]
  c32_out: [8]f32
  clamp_slice32(c32_out[..], c32_in[..], 0.0, 5.0)
  c64_in: [8]f64 = [-5.0, -1.0, 0.0, 2.5, 5.0, 9.0, 12.0, -0.0]
  c64_out: [8]f64
  clamp_slice64(c64_out[..], c64_in[..], 0.0, 5.0)
  c_sum: f64 = 0.0
  for i in 0..8 { c_sum += #cast(f64, c32_out[i]) + c64_out[i] }

  // 2. Vector FMA loop
  a: [16]f32 = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
  b: [16]f32 = [10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160]
  out: [16]f32
  vec_fma_loop(out[..], a[..], b[..], 2.5)
  fma_sum: f32 = 0.0
  for i in 0..16 { fma_sum += out[i] }

  // 3. Auto-vectorized VP_FNEG + VP_SQRT loop
  sq_in: [32]f32
  sq_out: [32]f32
  for i in 0..32 { sq_in[i] = #cast(f32, (i + 1) * (i + 1)) }
  neg_and_sqrt_loop(sq_out[..], sq_in[..])
  sq_sum: f32 = 0.0
  for i in 0..32 { sq_sum += sq_out[i] }

  // 4. Constant float folding & 16-field SROA
  cf := fold_const_floats()
  sr := sroa_16_fields(2.5)

  is_nan9: i32 = 0
  if #bitcast(f64, b9) != #bitcast(f64, b9) { is_nan9 = 1 }
  console.println("b1={} b2={} b3={} b4={} b5={} b6={} b7={} b8={} nan9={} b10={} fma={} sq={} cf={} sr={} csum={}",
    b1, b2, b3, b4, b5, b6, b7, b8, is_nan9, b10,
    #cast(i64, fma_sum), #cast(i64, sq_sum), #cast(i64, cf), #cast(i64, sr), #cast(i64, c_sum))
}
'''


class SsaCodegenGapsTests(unittest.TestCase):
    def test_debug_release_and_fp_contract_parity(self):
        with tempfile.TemporaryDirectory(prefix='dyn-ssa-gaps-') as td:
            p = Path(td) / 'main.dyn'
            p.write_text(SRC, encoding='utf-8')
            outputs = {}
            for label, flags in [
                ('debug', []),
                ('release', ['--release']),
                ('release-fma', ['--release', '--fp-contract=fast']),
            ]:
                out_bin = Path(td) / f'app-{label}'
                b = subprocess.run(
                    [DYN, 'build', '--no-cache', *flags, str(p), '-o', str(out_bin)],
                    capture_output=True, text=True, timeout=60,
                )
                self.assertEqual(b.returncode, 0, f'{label} build failed:\n{b.stderr}')
                r = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, f'{label} run failed:\n{r.stderr}')
                outputs[label] = r.stdout.strip()

            # Exact debug == release == release-fma output parity
            self.assertEqual(outputs['debug'], outputs['release'])
            self.assertEqual(outputs['debug'], outputs['release-fma'])
            # Sanity-check values:
            # b1 = 0x80000000 = 2147483648, b2 = 0, b7 = 0, b8 = 0x8000000000000000 = 9223372036854775808
            # fma_sum = (2.5 + 10) * (16*17/2) = 12.5 * 136 = 1700
            # sq_sum = -(1+2+...+32) = -528
            # cf = 10, sr = 2.5*4 + 3 + 12 = 25
            self.assertIn('b1=2147483648 b2=0', outputs['release'])
            self.assertIn('nan9=1', outputs['release'])
            self.assertIn('fma=1700 sq=-528 cf=10 sr=25', outputs['release'])

            # On x86-64 with objdump, verify hardware minss/maxss/minsd/maxsd & sqrtps/vsqrtps are emitted.
            if platform.machine() in ('x86_64', 'AMD64') and shutil.which('objdump'):
                lib_src = Path(td) / 'lib.dyn'
                lib_src.write_text('''
pub fn fmin32(a, b: f32) f32 {
  r := b
  if a < b { r = a }
  return r
}
pub fn fmax32(a, b: f32) f32 {
  r := b
  if a > b { r = a }
  return r
}
pub fn fmin64(a, b: f64) f64 {
  r := a
  if a > b { r = b }
  return r
}
pub fn fmax64(a, b: f64) f64 {
  r := a
  if a < b { r = b }
  return r
}
pub fn neg_sqrt(dst: []f32, src: []const f32) {
  for i in 0..dst.len {
    dst[i] = -#sqrt(src[i])
  }
}
''', encoding='utf-8')
                lib_so = Path(td) / 'lib.so'
                lb = subprocess.run(
                    [DYN, 'build', '--release', '--shared', '--no-cache', str(lib_src), '-o', str(lib_so)],
                    capture_output=True, text=True, timeout=60,
                )
                self.assertEqual(lb.returncode, 0, lb.stderr)
                dis = subprocess.run(
                    ['objdump', '-d', str(lib_so)],
                    capture_output=True, text=True, timeout=30,
                ).stdout
                self.assertRegex(dis, r'\bv?minss\b', 'expected hardware minss/vminss for scalar f32 min')
                self.assertRegex(dis, r'\bv?maxss\b', 'expected hardware maxss/vmaxss for scalar f32 max')
                self.assertRegex(dis, r'\bv?minsd\b', 'expected hardware minsd/vminsd for scalar f64 min')
                self.assertRegex(dis, r'\bv?maxsd\b', 'expected hardware maxsd/vmaxsd for scalar f64 max')
                self.assertRegex(dis, r'\bv?sqrtps\b', 'expected vectorized sqrtps/vsqrtps for neg_sqrt')


if __name__ == '__main__':
    unittest.main()
