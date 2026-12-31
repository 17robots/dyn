#!/usr/bin/env python3
"""End-to-end tests for Phase 4:
- slice.swap_remove(&arr, idx) -> T O(1) unordered removal on [..]T
- Hardware SIMD builtins (#simd_min, #simd_max, #simd_shuffle, #simd_movemask,
  #simd_eq, #simd_lt, #sqrt/#floor/#ceil/#trunc/#round/#fma on f32x4/f64x2)
  and core/simd integration (abs, select, sum, hmin, hmax, dot)."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

SOURCE = '''use "core/simd"
use "core/slice"
use "std/console"

fn test_swap_remove() {
  region r {
    xs: [..]i32
    #push(&xs, 10)
    #push(&xs, 20)
    #push(&xs, 30)
    #push(&xs, 40)
    // Remove middle: 20 replaced by 40 -> [10, 40, 30]
    r1 := slice.swap_remove(&xs, 1)
    console.println("sd1: {} {} {} {} | {}", xs.len, xs[0], xs[1], xs[2], r1)
    // Remove last: [10, 40]
    r2 := slice.swap_remove(&xs, 2)
    console.println("sd2: {} {} {} | {}", xs.len, xs[0], xs[1], r2)
    // Remove first: [40]
    r3 := slice.swap_remove(&xs, 0)
    console.println("sd3: {} {} | {}", xs.len, xs[0], r3)
    // Remove only element: []
    r4 := slice.swap_remove(&xs, 0)
    console.println("sd4: {} | {}", xs.len, r4)
  }
}

fn test_simd_builtins() {
  a: f32x4 = [ -4.0, 9.0, -16.0, 25.0 ]
  b: f32x4 = [ 1.0, 2.0, 3.0, 4.0 ]
  twos: f32x4 = [ 2.0, 2.0, 2.0, 2.0 ]
  ones: f32x4 = [ 1.0, 1.0, 1.0, 1.0 ]
  mn := #simd(.min, a, b)
  mx := #simd(.max, a, b)
  ab := simd.abs_f32x4(a)
  sq := #sqrt(ab)
  fm := #fma(b, twos, ones)
  sh := #simd(.shuffle, b, b, 3, 2, 1, 0)
  lt := #simd(.lt, a, b)
  sel := simd.select_f32x4(lt, b, ab)
  c_eq: f32x4 = [ 1.0, 0.0, 3.0, 0.0 ]
  c_le: f32x4 = [ 1.0, 1.0, 3.0, 5.0 ]
  c_gt: f32x4 = [ 0.0, 2.0, 2.0, 5.0 ]
  c_ge: f32x4 = [ 1.0, 3.0, 3.0, 4.0 ]
  eq := #simd(.eq, b, c_eq)
  le := #simd(.lt, b, c_le) | #simd(.eq, b, c_le)
  gt := #simd(.lt, c_gt, b)
  ge := #simd(.lt, c_ge, b) | #simd(.eq, c_ge, b)
  console.println("min: {} {} {} {}", mn[0], mn[1], mn[2], mn[3])
  console.println("max: {} {} {} {}", mx[0], mx[1], mx[2], mx[3])
  console.println("abs: {} {} {} {}", ab[0], ab[1], ab[2], ab[3])
  console.println("sqrt: {} {} {} {}", sq[0], sq[1], sq[2], sq[3])
  console.println("fma: {} {} {} {}", fm[0], fm[1], fm[2], fm[3])
  console.println("shuf: {} {} {} {}", sh[0], sh[1], sh[2], sh[3])
  console.println("sel: {} {} {} {}", sel[0], sel[1], sel[2], sel[3])
  console.println("cmp: {} {} {} {}", eq[0], le[1], gt[2], ge[3])

  d: f64x2 = [ 4.0, 9.0 ]
  d2: f64x2 = [ 2.0, 3.0 ]
  d1: f64x2 = [ 1.0, 1.0 ]
  dsq := #sqrt(d)
  dfm := #fma(d, d2, d1)
  console.println("f64x2: {} {} {} {}", dsq[0], dsq[1], dfm[0], dfm[1])

  // Also verify core/simd helpers backed by hardware builtins
  cv: f32x4 = [ -1.0, 0.5, 2.0, 0.25 ]
  clo: f32x4 = [ 0.0, 0.0, 0.0, 0.0 ]
  chi: f32x4 = [ 1.0, 1.0, 1.0, 1.0 ]
  cl := simd.clamp_f32x4(cv, clo, chi)
  console.println("core: {} {} {} {}", cl[0], cl[1], cl[2], cl[3])

  // Integer SIMD register-promoted ops: i32x4/u32x4 min, max, abs, cmp, select
  ia: i32x4 = [ -10, 20, -30, 40 ]
  ib: i32x4 = [ 5, -5, -20, 40 ]
  imn := #simd(.min, ia, ib)
  imx := #simd(.max, ia, ib)
  iab := simd.abs_i32x4(ia)
  ilt := #simd(.lt, ia, ib)
  isel := simd.select_i32x4(ilt, ib, ia)
  ua: u32x4 = [ 10, 3000000000, 5, 4000000000 ]
  ub: u32x4 = [ 20, 2000000000, 3500000000, 100 ]
  umn := #simd(.min, ua, ub)
  umx := #simd(.max, ua, ub)
  console.println("i32: {} {} {} {} | {} {} {} {}", imn[0], imx[1], iab[2], isel[0], umn[1], umx[2], umn[3], umx[3])

  // Hardware movemask, byte-table shuffle, two-vector constant shuffle, u8x16 eq, horizontal reductions, dot
  tbl: u8x16 = [ 10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160 ]
  idx: u8x16 = [ 15, 0, 0x80, 3, 16, 17, 0xff, 7, 8, 9, 10, 11, 12, 13, 14, 1 ]
  sb := #simd(.lookup, tbl, idx)
  eqb := #simd(.eq, tbl, tbl)
  eqb2 := simd.cmp_eq_u8x16(tbl, idx)
  mm_u8 := #simd(.movemask, eqb)
  mm_u8_2 := simd.movemask_u8x16(sb)
  mm_u32 := #simd(.movemask, lt)
  mm_f32 := #simd(.movemask, a)
  df: f64x2 = [ -1.0, 2.0 ]
  mm_f64 := #simd(.movemask, df)
  sh2 := #simd(.shuffle, a, b, 0, 2, 5, 7)
  ha_f := simd.sum_f32x4(b)
  ha_d := simd.sum_f64x2(d)
  ha_i := simd.sum_i32x4(ia)
  uu: u32x4 = [ 100, 200, 300, 400 ]
  ha_u := simd.sum_u32x4(uu)
  hmn_f := simd.hmin_f32x4(a)
  hmx_f := simd.hmax_f32x4(a)
  hmn_d := simd.hmin_f64x2(d)
  hmx_d := simd.hmax_f64x2(d)
  hmn_i := simd.hmin_i32x4(ia)
  hmx_i := simd.hmax_i32x4(ia)
  hmn_u := simd.hmin_u32x4(ua)
  hmx_u := simd.hmax_u32x4(ua)
  dt_f := simd.dot_f32x4(b, twos)
  dt_d := simd.dot_f64x2(d, d2)
  console.println("sb: {} {} {} {} {} {}", sb[0], sb[1], sb[2], sb[3], sb[4], sb[6])
  console.println("mm: {} {} {} {} {} {}", mm_u8, mm_u8_2, mm_u32, mm_f32, mm_f64, eqb2[0])
  console.println("sh2: {} {} {} {}", sh2[0], sh2[1], sh2[2], sh2[3])
  console.println("red: {} {} {} {} | {} {} {} {} | {} {} {} {} | {} {}", ha_f, ha_d, ha_i, ha_u, hmn_f, hmx_f, hmn_d, hmx_d, hmn_i, hmx_i, hmn_u, hmx_u, dt_f, dt_d)

  // Uniform #simd_eq and #simd_lt across all 10 SIMD types
  s_u8: u8x16 = [ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 ]
  s_u8b: u8x16 = [ 2, 2, 1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 ]
  if #simd(.lt, s_u8, s_u8b)[0] != 0xff || #simd(.lt, s_u8, s_u8b)[2] != 0 { #panic("u8x16 lt") }
  s_i8: i8x16 = [ -5, 0, 5, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 ]
  s_i8b: i8x16 = [ -1, 0, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 ]
  if #simd(.eq, s_i8, s_i8b)[1] != 0xff || #simd(.lt, s_i8, s_i8b)[0] != 0xff || #simd(.lt, s_i8, s_i8b)[2] != 0 { #panic("i8x16 cmp") }
  s_u16: u16x8 = [ 10, 20, 30, 40, 50, 60, 70, 80 ]
  s_u16b: u16x8 = [ 20, 20, 10, 40, 50, 60, 70, 80 ]
  if #simd(.eq, s_u16, s_u16b)[1] != 0xffff || #simd(.lt, s_u16, s_u16b)[0] != 0xffff || #simd(.lt, s_u16, s_u16b)[2] != 0 { #panic("u16x8 cmp") }
  s_i16: i16x8 = [ -10, 20, 30, 40, 50, 60, 70, 80 ]
  s_i16b: i16x8 = [ -5, 20, 10, 40, 50, 60, 70, 80 ]
  if #simd(.eq, s_i16, s_i16b)[1] != 0xffff || #simd(.lt, s_i16, s_i16b)[0] != 0xffff || #simd(.lt, s_i16, s_i16b)[2] != 0 { #panic("i16x8 cmp") }
  s_u64: u64x2 = [ 100, 300 ]
  s_u64b: u64x2 = [ 200, 300 ]
  if #simd(.eq, s_u64, s_u64b)[1] != 0xffffffffffffffff || #simd(.lt, s_u64, s_u64b)[0] != 0xffffffffffffffff || #simd(.lt, s_u64, s_u64b)[1] != 0 { #panic("u64x2 cmp") }
  s_i64: i64x2 = [ -100, 300 ]
  s_i64b: i64x2 = [ 50, 300 ]
  if #simd(.eq, s_i64, s_i64b)[1] != 0xffffffffffffffff || #simd(.lt, s_i64, s_i64b)[0] != 0xffffffffffffffff || #simd(.lt, s_i64, s_i64b)[1] != 0 { #panic("i64x2 cmp") }
  s_f64: f64x2 = [ 1.5, 3.0 ]
  s_f64b: f64x2 = [ 2.5, 3.0 ]
  if #simd(.eq, s_f64, s_f64b)[1] != 0xffffffffffffffff || #simd(.lt, s_f64, s_f64b)[0] != 0xffffffffffffffff || #simd(.lt, s_f64, s_f64b)[1] != 0 { #panic("f64x2 cmp") }
  if #simd(.eq, ua, ub)[0] != 0 || #simd(.lt, ua, ub)[0] != 0xffffffff || #simd(.lt, ua, ub)[1] != 0 { #panic("u32x4 cmp") }
}

fn main() {
  test_swap_remove()
  test_simd_builtins()
}
'''

EXPECTED = (
    'sd1: 3 10 40 30 | 20\n'
    'sd2: 2 10 40 | 30\n'
    'sd3: 1 40 | 10\n'
    'sd4: 0 | 40\n'
    'min: -4 2 -16 4\n'
    'max: 1 9 3 25\n'
    'abs: 4 9 16 25\n'
    'sqrt: 2 3 4 5\n'
    'fma: 3 5 7 9\n'
    'shuf: 4 3 2 1\n'
    'sel: 1 9 3 25\n'
    'cmp: 4294967295 0 4294967295 4294967295\n'
    'f64x2: 2 3 9 28\n'
    'core: 0 0.5 1 0.25\n'
    'i32: -10 20 30 5 | 2000000000 3500000000 100 4000000000\n'
    'sb: 160 10 0 40 10 0\n'
    'mm: 65535 28673 5 5 1 0\n'
    'sh2: -4 -16 2 4\n'
    'red: 10 13 20 1000 | -16 25 4 9 | -30 40 5 4000000000 | 20 35\n'
)

OOB_SOURCE = '''use "core/slice"

fn main() {
  region r {
    xs: [..]i32
    #push(&xs, 1)
    _ = slice.swap_remove(&xs, 5)
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-p4-') as temporary:
    work = Path(temporary)
    good = work / 'good'
    good.mkdir()
    (good / 'main.dyn').write_text(SOURCE)
    for mode, flags in (('debug', ['--debug']), ('release', ['--release']), ('native', ['--release', '--cpu', 'native'])):
        exe = work / f'good-{mode}'
        res = subprocess.run(
            [DYN, 'build', str(good), *flags, '--no-cache', '--quiet', '--output', str(exe)],
            capture_output=True, text=True, timeout=180,
        )
        assert res.returncode == 0, f'{mode} build failed:\n{res.stderr}\n{res.stdout}'
        run = subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=60)
        assert run.stdout == EXPECTED, (mode, run.stdout, EXPECTED)

    # Verify x86-64 release emits real SSE vector instructions
    if platform.machine() == 'x86_64' and shutil.which('objdump'):
        listing = subprocess.run(
            ['objdump', '-d', '--no-show-raw-insn', str(work / 'good-release')],
            capture_output=True, text=True, check=True,
        ).stdout
        for instr in ('minps', 'maxps', 'sqrtps', 'cmp', 'pmovmskb', 'movmskps', 'pshufd', 'shufps'):
            assert instr in listing, f'expected hardware SSE instruction {instr!r} in release binary'
        native_listing = subprocess.run(
            ['objdump', '-d', '--no-show-raw-insn', str(work / 'good-native')],
            capture_output=True, text=True, check=True,
        ).stdout
        assert 'pshufb' in native_listing, 'expected hardware pshufb/vpshufb in --cpu native binary'

    # Verify out-of-bounds slice.swap_remove panics cleanly
    oob = work / 'oob'
    oob.mkdir()
    (oob / 'main.dyn').write_text(OOB_SOURCE)
    oob_exe = work / 'oob-bin'
    subprocess.run(
        [DYN, 'build', str(oob), '--debug', '--no-cache', '--quiet', '--output', str(oob_exe)],
        check=True, timeout=180,
    )
    oob_run = subprocess.run([str(oob_exe)], capture_output=True, text=True, timeout=60)
    assert oob_run.returncode != 0, 'out-of-bounds slice.swap_remove should panic'

print('PASS hardware SIMD builtins and slice.swap_remove')
