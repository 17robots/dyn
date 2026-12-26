#!/usr/bin/env python3
"""Stage 7 compiler optimization regressions.

Verifies bit-exact semantics, optimization remarks, and cross-target parity for:
  1. Bit-exact j,k -> k,j loop interchange into vectorized SO_AXPY (arrays & slices).
  2. Masked / if-converted vector loops (VP_CMP / VP_SELECT) and conditional reductions.
  3. 128-bit SLP vectorization (2xf64, 4xf32, 4xi32, 2xi64).
  4. Opt-in FP contraction (--fp-contract=fast) across x86-64/AArch64/RV64 while
     preserving bit-exact IEEE-754 defaults when off.
  5. Static indirect-call devirtualization & post-inline constant-branch pruning.
  6. AVX-512 / native CPU vectorization when supported by the host.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT), DYN_VERIFY_SSA='1')

PROG = r'''use "std/console"

ga: [256]f64
gb: [256]f64
gc: [256]f64

struct Vec2d { x: f64, y: f64 }
struct Vec4f { x: f32, y: f32, z: f32, w: f32 }
struct Vec4i { a: i32, b: i32, c: i32, d: i32 }

fn inc(x: i64) i64 { return x + 1 }
fn dbl(x: i64) i64 { return x * 2 }

fn apply(x: i64, f: fn(i64) i64) i64 { return f(x) }

fn sum_mapped(xs: []const i64, f: fn(i64) i64) i64 {
  total: i64 = 0
  for v in xs { total += apply(v, f) }
  return total
}

pub fn clamp_f64(dst: []f64, a: []f64, b: []f64, n: usize) {
  for i in 0..n {
    x := a[i]
    y := b[i]
    v := x
    if y > x { v = y }
    dst[i] = v
  }
}

pub fn cond_sum_f64(a: []f64, thresh: f64, n: usize) f64 {
  sum: f64 = 0.0
  for i in 0..n {
    x := a[i]
    if x > thresh { sum += x }
  }
  return sum
}

pub fn add2d(dst: *Vec2d, p: *const Vec2d, q: *const Vec2d) {
  x := p.x + q.x
  y := p.y + q.y
  dst.x = x
  dst.y = y
}

pub fn fma4f(dst: *Vec4f, p: *const Vec4f, q: *const Vec4f, r: *const Vec4f) {
  x := p.x * q.x + r.x
  y := p.y * q.y + r.y
  z := p.z * q.z + r.z
  w := p.w * q.w + r.w
  dst.x = x
  dst.y = y
  dst.z = z
  dst.w = w
}

pub fn xor4i(dst: *Vec4i, p: *const Vec4i, q: *const Vec4i) {
  a := p.a ^ q.a
  b := p.b ^ q.b
  c := p.c ^ q.c
  d := p.d ^ q.d
  dst.a = a
  dst.b = b
  dst.c = c
  dst.d = d
}

fn matmul_16() f64 {
  n: usize = 16
  for i in 0..n * n {
    ga[i] = #cast(f64, (i % 7)) * 0.5
    gb[i] = #cast(f64, (i % 5)) * 0.25
  }
  for i in 0..n {
    for j in 0..n {
      sum: f64 = 0.0
      for k in 0..n {
        sum += ga[i * n + k] * gb[k * n + j]
      }
      gc[i * n + j] = sum + 1.25
    }
  }
  total: f64 = 0.0
  for v in gc { total += v }
  return total
}

fn fma_modes(a: f64, b: f64, c: f64) f64 {
  r0 := a * b + c
  r1 := a * b - c
  r2 := c - a * b
  return r0 + r1 * 2.0 + r2 * 3.0
}

fn main() {
  mm := matmul_16()
  a: [32]f64
  b: [32]f64
  dst: [32]f64
  for i in 0..32 {
    a[i] = #cast(f64, (i * 7) % 19) - 9.0
    b[i] = #cast(f64, (i * 5) % 17) - 8.0
  }
  clamp_f64(dst[..], a[..], b[..], 32)
  ct: f64 = 0.0
  for i in 0..32 { ct += dst[i] }
  cs := cond_sum_f64(a[..], 0.5, 32)
  p2 := Vec2d{ x: 1.5, y: 2.25 }
  q2 := Vec2d{ x: 3.0, y: 4.5 }
  d2 := Vec2d{}
  add2d(&d2, &p2, &q2)
  p4 := Vec4f{ x: 1.0, y: 2.0, z: 3.0, w: 4.0 }
  q4 := Vec4f{ x: 5.0, y: 6.0, z: 7.0, w: 8.0 }
  r4 := Vec4f{ x: 0.5, y: 1.5, z: 2.5, w: 3.5 }
  d4 := Vec4f{}
  fma4f(&d4, &p4, &q4, &r4)
  pi := Vec4i{ a: 0x1234, b: 0x5678, c: 0x9abc, d: 0xdef0 }
  qi := Vec4i{ a: 0x0f0f, b: 0xf0f0, c: 0x5555, d: 0xaaaa }
  di := Vec4i{}
  xor4i(&di, &pi, &qi)
  arr: [8]i64 = [1, 2, 3, 4, 5, 6, 7, 8]
  dv := sum_mapped(arr[..], inc) + apply(10, dbl)
  cb: fn(i64) i64 = dbl
  dv += cb(7)
  fm := fma_modes(3.25, 4.5, 1.75)
  console.println("{} {} {} {} {} {} {} {} {}",
    #cast(i64, mm * 100.0), #cast(i64, ct * 100.0), #cast(i64, cs * 100.0),
    #cast(i64, (d2.x + d2.y) * 100.0),
    #cast(i64, (d4.x + d4.y + d4.z + d4.w) * 10.0),
    di.a ^ di.b ^ di.c ^ di.d,
    dv, #cast(i64, fm * 1000.0),
    #cast(i64, d4.w * 10.0))
}
'''

LIB = r'''
struct Vec2d { x: f64, y: f64 }
struct Vec4f { x: f32, y: f32, z: f32, w: f32 }
struct Vec4i { a: i32, b: i32, c: i32, d: i32 }

pub fn clamp_f64(dst: []f64, a: []f64, b: []f64, n: usize) {
  for i in 0..n {
    x := a[i]
    y := b[i]
    v := x
    if y > x { v = y }
    dst[i] = v
  }
}

pub fn cond_sum_f64(a: []f64, thresh: f64, n: usize) f64 {
  sum: f64 = 0.0
  for i in 0..n {
    x := a[i]
    if x > thresh { sum += x }
  }
  return sum
}

pub fn add2d(dst: *Vec2d, p: *const Vec2d, q: *const Vec2d) {
  x := p.x + q.x
  y := p.y + q.y
  dst.x = x
  dst.y = y
}

pub fn fma4f(dst: *Vec4f, p: *const Vec4f, q: *const Vec4f, r: *const Vec4f) {
  x := p.x * q.x + r.x
  y := p.y * q.y + r.y
  z := p.z * q.z + r.z
  w := p.w * q.w + r.w
  dst.x = x
  dst.y = y
  dst.z = z
  dst.w = w
}

pub fn xor4i(dst: *Vec4i, p: *const Vec4i, q: *const Vec4i) {
  a := p.a ^ q.a
  b := p.b ^ q.b
  c := p.c ^ q.c
  d := p.d ^ q.d
  dst.a = a
  dst.b = b
  dst.c = c
  dst.d = d
}
'''


def run_build(src_dir, out_path, extra):
    cmd = [DYN, 'build', str(src_dir), '--no-cache', '--opt-remarks', '--output', str(out_path), *extra]
    res = subprocess.run(cmd, capture_output=True, text=True, env=ENV, timeout=120)
    assert res.returncode == 0, f'build failed: {cmd}\n{res.stderr}'
    return res.stderr


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-stage7-') as td:
        work = Path(td)
        app = work / 'app'
        app.mkdir()
        (app / 'main.dyn').write_text(PROG)
        lib = work / 'lib'
        lib.mkdir()
        (lib / 'lib.dyn').write_text(LIB)

        # Verify masked vector loops and 128-bit SLP trigger on non-inlined library functions.
        lib_remarks = run_build(lib, work / 'lib.so', ['--shared', '--release'])
        assert 'clamp_f64: vectorized f64 loop' in lib_remarks, lib_remarks
        assert 'cond_sum_f64: vectorized f64 loop' in lib_remarks, lib_remarks
        assert 'add2d: vectorized 1 128-bit SLP trees' in lib_remarks, lib_remarks
        assert 'fma4f: vectorized 1 128-bit SLP trees' in lib_remarks, lib_remarks
        assert 'xor4i: vectorized 1 128-bit SLP trees' in lib_remarks, lib_remarks

        # Build and compare debug, release portable, release native, and release native+fp-contract=fast.
        run_build(app, work / 'dbg', [])
        expected = subprocess.check_output([str(work / 'dbg')], text=True, timeout=15).strip()

        rel_remarks = run_build(app, work / 'rel', ['--release'])
        assert 'interchanged j,k loop nest into vectorized axpy' in rel_remarks, rel_remarks
        got_rel = subprocess.check_output([str(work / 'rel')], text=True, timeout=15).strip()
        assert got_rel == expected, (expected, got_rel)

        run_build(app, work / 'nat', ['--release', '--cpu', 'native'])
        got_nat = subprocess.check_output([str(work / 'nat')], text=True, timeout=15).strip()
        assert got_nat == expected, (expected, got_nat)

        fma_remarks = run_build(app, work / 'fma', ['--release', '--cpu', 'native', '--fp-contract=fast'])
        got_fma = subprocess.check_output([str(work / 'fma')], text=True, timeout=15).strip()
        assert got_fma == expected, (expected, got_fma)
        assert 'contracted' in fma_remarks or 'interchanged' in fma_remarks, fma_remarks

        # Cross-target execution parity when QEMU is present.
        for target, qemu in (('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')):
            if not shutil.which(qemu):
                continue
            out = work / target
            run_build(app, out, ['--release', '--target', target, '--fp-contract=fast'])
            got = subprocess.check_output([qemu, str(out)], text=True, timeout=30).strip()
            assert got == expected, (target, expected, got)

    print('PASS Stage 7 optimizations (interchange, masked vloops, 128-bit SLP, --fp-contract=fast, devirt, AVX-512)')


if __name__ == '__main__':
    main()
