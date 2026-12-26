#!/usr/bin/env python3
"""End-to-end compile & run tests (debug and --release) for scientific & ML
computing libraries in core/math, core/math/linalg, core/math/stats, and
core/rand (PCG64).
"""
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def find_dyn():
    if 'DYN' in os.environ:
        return str(Path(os.environ['DYN']).resolve())
    for candidate in (ROOT.parent / 'build/dyn-release', ROOT / 'build/dyn-release',
                      ROOT.parent / 'build/dyn', ROOT / 'build/dyn'):
        if candidate.is_file():
            return str(candidate.resolve())
    return str((ROOT / 'build/dyn-release').resolve())


DYN = find_dyn()
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}


def f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


def fmt_f64_list(vals):
    return ', '.join(f'{v:.17e}' for v in vals)


def fmt_f32_list(vals):
    return ', '.join(f'{f32(v):.9e}' for v in vals)


def build_source():
    lines = [
        'use math "core/math"',
        'use linalg "core/math/linalg"',
        'use stats "core/math/stats"',
        'use rand "core/rand"',
        '',
        'fn check_f64(got, expected, tol: f64, msg: []const u8) {',
        '  if !math.is_finite(got) || math.abs(got - expected) > tol {',
        '    #panic(msg)',
        '  }',
        '}',
        '',
        'fn check_f32(got, expected, tol: f32, msg: []const u8) {',
        '  if !math.is_finite(got) || math.abs(got - expected) > tol {',
        '    #panic(msg)',
        '  }',
        '}',
        '',
        'fn test_float_extra() {',
    ]

    # Hyperbolics, expm1, log1p, cbrt, erf, erfc
    for x in (-10.0, -2.5, -0.5, -1e-6, -1e-12, 0.0, 1e-12, 1e-6, 0.5, 2.5, 10.0):
        for name, fn in (
            ('sinh', math.sinh),
            ('cosh', math.cosh),
            ('tanh', math.tanh),
            ('asinh', math.asinh),
            ('cbrt', math.cbrt),
            ('expm1', math.expm1),
            ('erf', math.erf),
            ('erfc', math.erfc),
        ):
            expected = fn(x)
            tol64 = 1e-12 * max(1.0, abs(expected))
            lines.append(
                f'  check_f64(math.{name}(#cast(f64, {x:.17e})), {expected:.17e}, {tol64:.17e}, "{name} f64 at {x}")'
            )
            if abs(x) <= 5.0:
                xf = f32(x)
                ef = f32(fn(xf))
                tol32 = 1e-6 * max(1.0, abs(ef))
                lines.append(
                    f'  check_f32(math.{name}(#cast(f32, {xf:.9e})), {ef:.9e}, {tol32:.9e}, "{name} f32 at {x}")'
                )

    for x in (-0.99, -0.5, -1e-6, -1e-12, 0.0, 1e-12, 1e-6, 0.2, 0.5, 5.0, 1e6):
        expected = math.log1p(x)
        tol64 = 1e-12 * max(1.0, abs(expected))
        lines.append(
            f'  check_f64(math.log1p(#cast(f64, {x:.17e})), {expected:.17e}, {tol64:.17e}, "log1p f64 at {x}")'
        )

    for x in (1.0, 1.0 + 1e-9, 1.5, 2.0, 10.0, 1e5, 1e10):
        expected = math.acosh(x)
        tol64 = 1e-12 * max(1.0, abs(expected))
        lines.append(
            f'  check_f64(math.acosh(#cast(f64, {x:.17e})), {expected:.17e}, {tol64:.17e}, "acosh f64 at {x}")'
        )

    for x in (-0.999, -0.5, -1e-8, 0.0, 1e-8, 0.5, 0.999):
        expected = math.atanh(x)
        tol64 = 1e-12 * max(1.0, abs(expected))
        lines.append(
            f'  check_f64(math.atanh(#cast(f64, {x:.17e})), {expected:.17e}, {tol64:.17e}, "atanh f64 at {x}")'
        )

    lines.extend([
        '  // Large erfc relative accuracy check',
        f'  check_f64(math.erfc(5.0), {math.erfc(5.0):.17e}, {1e-12 * math.erfc(5.0):.17e}, "erfc(5.0)")',
        f'  check_f64(math.erfc(10.0), {math.erfc(10.0):.17e}, {1e-12 * math.erfc(10.0):.17e}, "erfc(10.0)")',
        '  // Special values & domain errors',
        '  if !math.is_nan(math.acosh(0.5)) { #panic("acosh domain") }',
        '  if !math.is_nan(math.atanh(1.5)) { #panic("atanh domain") }',
        '  if !math.is_nan(math.log1p(-2.0)) { #panic("log1p domain") }',
        '  if !math.is_inf(math.log1p(-1.0)) { #panic("log1p(-1)") }',
        '  if !math.is_inf(math.atanh(1.0)) { #panic("atanh(1)") }',
        '  check_f64(math.cbrt(-27.0), -3.0, 1e-14, "cbrt(-27)")',
        f'  check_f64(math.cbrt(1.0e-312), {math.cbrt(1.0e-312):.17e}, {1e-14 * math.cbrt(1.0e-312):.17e}, "cbrt subnormal")',
        '  // Angles and approx_eq',
        '  check_f64(math.to_radians(180.0), math.Pi, 1e-14, "to_radians")',
        '  check_f64(math.to_degrees(math.Pi), 180.0, 1e-13, "to_degrees")',
        '  if !math.approx_eq(1.0, 1.0 + 1e-9, 1e-8) { #panic("approx_eq true") }',
        '  if math.approx_eq(1.0, 1.1, 1e-3) { #panic("approx_eq false") }',
        '  if math.approx_eq(math.nan(), math.nan(), 1.0) { #panic("approx_eq nan") }',
        '}',
        '',
        'fn test_bf16_and_slices() {',
        '  // Exact bf16 roundtrips',
        '  if math.bf16_from_f32(1.0) != 0x3f80 { #panic("bf16 1.0") }',
        '  if math.bf16_from_f32(-2.0) != 0xc000 { #panic("bf16 -2.0") }',
        '  if math.bf16_from_f32(0.0) != 0x0000 { #panic("bf16 +0.0") }',
        '  if math.bf16_from_f32(-0.0) != 0x8000 { #panic("bf16 -0.0") }',
        '  if math.bf16_to_f32(0x3f80) != 1.0 { #panic("bf16_to_f32 1.0") }',
        '  if math.bf16_to_f32(0xc000) != -2.0 { #panic("bf16_to_f32 -2.0") }',
        '  // Round-to-nearest-even ties: 0x3f808000 -> 0x3f80 (even), 0x3f818000 -> 0x3f82 (even)',
        '  if math.bf16_from_f32(#bitcast(f32, #cast(u32, 0x3f808000))) != 0x3f80 { #panic("bf16 rne even") }',
        '  if math.bf16_from_f32(#bitcast(f32, #cast(u32, 0x3f818000))) != 0x3f82 { #panic("bf16 rne odd") }',
        '  // Inf & NaN preservation',
        '  if math.bf16_from_f32(#cast(f32, math.inf())) != 0x7f80 { #panic("bf16 +inf") }',
        '  if math.bf16_from_f32(#cast(f32, -math.inf())) != 0xff80 { #panic("bf16 -inf") }',
        '  nan_bf := math.bf16_from_f32(#cast(f32, math.nan()))',
        '  if !math.is_nan(math.bf16_to_f32(nan_bf)) { #panic("bf16 nan") }',
        '  // Bulk slice conversions',
        '  src: [7]f32 = [-3.5, -1.0, -0.25, 0.0, 0.5, 1.5, 42.0]',
        '  h16: [7]u16',
        '  hb16: [7]u16',
        '  dst16: [7]f32',
        '  dstb16: [7]f32',
        '  math.f32_to_f16_slice(src[..], h16[..])',
        '  math.f16_to_f32_slice(h16[..], dst16[..])',
        '  math.f32_to_bf16_slice(src[..], hb16[..])',
        '  math.bf16_to_f32_slice(hb16[..], dstb16[..])',
        '  for i in 0..7 {',
        '    check_f32(dst16[i], src[i], 1e-3, "f16 slice roundtrip")',
        '    check_f32(dstb16[i], src[i], 1e-2, "bf16 slice roundtrip")',
        '  }',
        '}',
        '',
    ])

    # Precompute reference ML & linalg results in Python
    # 1) Larger blocked GEMM test: (37 x 69) * (69 x 41)
    m, k_dim, n = 37, 69, 41
    def a_val(i, k): return ((i * 7 + k * 13) % 19 - 9) * 0.125
    def b_val(k, j): return ((k * 11 + j * 5) % 17 - 8) * 0.125
    ref_gemm_spot = {}
    for (ri, rj) in ((0, 0), (1, 3), (17, 29), (36, 40), (35, 39)):
        ref_gemm_spot[(ri, rj)] = sum(a_val(ri, kk) * b_val(kk, rj) for kk in range(k_dim))

    # 2) ML kernel reference values
    sm_in = [1000.0, 1001.0, 999.0, 1002.0, 998.5]
    sm_max = max(sm_in)
    sm_exp = [math.exp(x - sm_max) for x in sm_in]
    sm_sum = sum(sm_exp)
    sm_ref = [e / sm_sum for e in sm_exp]

    rms_x = [1.0, -2.0, 3.0, -4.0, 0.5]
    rms_w = [1.5, 0.5, 2.0, 1.0, -1.0]
    rms_eps = 1e-5
    inv_rms = 1.0 / math.sqrt(sum(v * v for v in rms_x) / len(rms_x) + rms_eps)
    rms_ref = [x * inv_rms * w for x, w in zip(rms_x, rms_w)]

    ln_b = [0.1, -0.2, 0.3, -0.4, 0.5]
    ln_mean = sum(rms_x) / len(rms_x)
    ln_var = sum((v - ln_mean) ** 2 for v in rms_x) / len(rms_x)
    inv_std = 1.0 / math.sqrt(ln_var + rms_eps)
    ln_ref = [(x - ln_mean) * inv_std * w + b for x, w, b in zip(rms_x, rms_w, ln_b)]

    act_in = [-3.0, -1.0, -0.25, 0.0, 0.5, 1.5, 3.0]
    gelu_ref = [0.5 * x * (1.0 + math.erf(x / math.sqrt(2.0))) for x in act_in]
    silu_ref = [x / (1.0 + math.exp(-x)) for x in act_in]

    lines.extend([
        'fn test_linalg() {',
        '  // BLAS-1: dot & axpy (length 11 exercises 8-wide, 4-wide, and scalar tail)',
        '  va: [11]f32 = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0]',
        '  vb: [11]f32 = [2.0, -1.0, 0.5, 3.0, -2.0, 1.0, 0.25, -0.5, 4.0, -3.0, 2.0]',
        '  check_f32(linalg.dot_f32(va[..], vb[..]), 35.25, 1e-5, "dot_f32")',
        '  da: [5]f64 = [1.5, -2.5, 3.0, 4.5, -1.0]',
        '  db: [5]f64 = [2.0, 4.0, -1.0, 2.0, 5.0]',
        '  check_f64(linalg.dot_f64(da[..], db[..]), -6.0, 1e-13, "dot_f64")',
        '  ay: [11]f32 = [1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0]',
        '  linalg.axpy_f32(2.5, va[..], ay[..])',
        '  for i in 0..11 {',
        '    check_f32(ay[i], 1.0 + 2.5 * va[i], 1e-5, "axpy_f32")',
        '  }',
        '  // BLAS-2: gemv_f32',
        '  gv_a: [6]f32 = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0]',
        '  gv_x: [3]f32 = [10.0, 20.0, 30.0]',
        '  gv_y: [2]f32',
        '  linalg.gemv_f32(linalg.mat_f32(gv_a[..], 2, 3), gv_x[..], gv_y[..]) catch { #panic("gemv") }',
        '  check_f32(gv_y[0], 140.0, 1e-5, "gemv[0]")',
        '  check_f32(gv_y[1], 320.0, 1e-5, "gemv[1]")',
        '  // BLAS-3: cache-blocked SIMD gemm_f32 & gemm_f64 on (37 x 69) * (69 x 41)',
        f'  a32: [{m * k_dim}]f32',
        f'  b32: [{k_dim * n}]f32',
        f'  c32: [{m * n}]f32',
        f'  a64: [{m * k_dim}]f64',
        f'  b64: [{k_dim * n}]f64',
        f'  c64: [{m * n}]f64',
        f'  for i in 0..{m} {{',
        f'    for k in 0..{k_dim} {{',
        '      v := #cast(f64, #cast(i64, (i * 7 + k * 13) % 19) - 9) * 0.125',
        f'      a32[i * {k_dim} + k] = #cast(f32, v)',
        f'      a64[i * {k_dim} + k] = v',
        '    }',
        '  }',
        f'  for k in 0..{k_dim} {{',
        f'    for j in 0..{n} {{',
        '      v := #cast(f64, #cast(i64, (k * 11 + j * 5) % 17) - 8) * 0.125',
        f'      b32[k * {n} + j] = #cast(f32, v)',
        f'      b64[k * {n} + j] = v',
        '    }',
        '  }',
        f'  linalg.gemm_f32(linalg.mat_f32(a32[..], {m}, {k_dim}), linalg.mat_f32(b32[..], {k_dim}, {n}), linalg.mat_mut_f32(c32[..], {m}, {n})) catch {{ #panic("gemm_f32") }}',
        f'  linalg.gemm_f64(linalg.mat_f64(a64[..], {m}, {k_dim}), linalg.mat_f64(b64[..], {k_dim}, {n}), linalg.mat_mut_f64(c64[..], {m}, {n})) catch {{ #panic("gemm_f64") }}',
    ])
    for (ri, rj), val in ref_gemm_spot.items():
        lines.append(f'  check_f32(linalg.at_f32(linalg.mat_f32(c32[..], {m}, {n}), {ri}, {rj}), {f32(val):.9e}, 1e-4, "gemm_f32[{ri},{rj}]")')
        lines.append(f'  check_f64(linalg.at_f64(linalg.mat_f64(c64[..], {m}, {n}), {ri}, {rj}), {val:.17e}, 1e-12, "gemm_f64[{ri},{rj}]")')

    lines.extend([
        '  // Transpose (19 x 23, larger than 16x16 tile)',
        '  t_src: [437]f32',
        '  t_dst: [437]f32',
        '  for i in 0..437 { t_src[i] = #cast(f32, i) * 0.5 }',
        '  linalg.transpose_f32(linalg.mat_f32(t_src[..], 19, 23), linalg.mat_mut_f32(t_dst[..], 23, 19)) catch { #panic("transpose_f32") }',
        '  if t_dst[7 * 19 + 13] != t_src[13 * 23 + 7] { #panic("transpose_f32 value") }',
        '  // LU decomposition & solve with mandatory partial pivoting (leading 0.0)',
        '  lu_orig: [9]f64 = [0.0, 2.0, 1.0, 1.0, -2.0, -3.0, -1.0, 1.0, 2.0]',
        '  lu_work: [9]f64 = [0.0, 2.0, 1.0, 1.0, -2.0, -3.0, -1.0, 1.0, 2.0]',
        '  lu_piv: [3]usize',
        '  lu_rhs: [3]f64 = [7.0, -11.0, 6.0]',
        '  lu_x: [3]f64',
        '  lu_mat := linalg.mat_mut_f64(lu_work[..], 3, 3)',
        '  linalg.lu_decompose(lu_mat, lu_piv[..]) catch { #panic("lu_decompose") }',
        '  linalg.lu_solve(linalg.as_const_f64(lu_mat), lu_piv[..], lu_rhs[..], lu_x[..]) catch { #panic("lu_solve") }',
        '  for r in 0..3 {',
        '    ax := lu_orig[r * 3] * lu_x[0] + lu_orig[r * 3 + 1] * lu_x[1] + lu_orig[r * 3 + 2] * lu_x[2]',
        '    check_f64(ax, lu_rhs[r], 1e-12, "lu_solve residual")',
        '  }',
        '  // Singular matrix must fail with Singular',
        '  sing: [4]f64 = [1.0, 2.0, 2.0, 4.0]',
        '  spiv: [2]usize',
        '  sing_ok := false',
        '  linalg.lu_decompose(linalg.mat_mut_f64(sing[..], 2, 2), spiv[..]) catch err {',
        '    if err == .Singular { sing_ok = true }',
        '  }',
        '  if !sing_ok { #panic("expected Singular") }',
        '  // Cholesky decomposition & solve (4x4 SPD)',
        '  spd_orig: [16]f64 = [4.0, 12.0, -16.0, 2.0, 12.0, 37.0, -43.0, 7.0, -16.0, -43.0, 98.0, -5.0, 2.0, 7.0, -5.0, 10.0]',
        '  spd_work: [16]f64 = [4.0, 12.0, -16.0, 2.0, 12.0, 37.0, -43.0, 7.0, -16.0, -43.0, 98.0, -5.0, 2.0, 7.0, -5.0, 10.0]',
        '  chol_rhs: [4]f64 = [1.0, 2.0, 3.0, 4.0]',
        '  chol_x: [4]f64',
        '  chol_mat := linalg.mat_mut_f64(spd_work[..], 4, 4)',
        '  linalg.cholesky(chol_mat) catch { #panic("cholesky") }',
        '  linalg.cholesky_solve(linalg.as_const_f64(chol_mat), chol_rhs[..], chol_x[..]) catch { #panic("cholesky_solve") }',
        '  for r in 0..4 {',
        '    ax: f64 = 0.0',
        '    for c in 0..4 { ax += spd_orig[r * 4 + c] * chol_x[c] }',
        '    check_f64(ax, chol_rhs[r], 1e-11, "cholesky_solve residual")',
        '  }',
        '  // Non-PD matrix must fail with NotPositiveDefinite',
        '  npd: [4]f64 = [1.0, 2.0, 2.0, 1.0]',
        '  npd_ok := false',
        '  linalg.cholesky(linalg.mat_mut_f64(npd[..], 2, 2)) catch err {',
        '    if err == .NotPositiveDefinite { npd_ok = true }',
        '  }',
        '  if !npd_ok { #panic("expected NotPositiveDefinite") }',
        '  // QR decomposition (5x3 rectangular)',
        '  qr_a: [15]f64 = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 10.0, 2.0, -1.0, 3.0, -2.0, 4.0, 1.0]',
        '  qr_q: [15]f64',
        '  qr_r: [9]f64',
        '  linalg.qr_decompose(linalg.mat_f64(qr_a[..], 5, 3), linalg.mat_mut_f64(qr_q[..], 5, 3), linalg.mat_mut_f64(qr_r[..], 3, 3)) catch { #panic("qr") }',
        '  // Verify Q^T * Q = I_3',
        '  for i in 0..3 {',
        '    for j in 0..3 {',
        '      dot: f64 = 0.0',
        '      for k in 0..5 { dot += qr_q[k * 3 + i] * qr_q[k * 3 + j] }',
        '      want: f64 = 0.0',
        '      if i == j { want = 1.0 }',
        '      check_f64(dot, want, 1e-12, "QR Q^T Q")',
        '    }',
        '  }',
        '  // Verify Q * R = A',
        '  qr_prod: [15]f64',
        '  linalg.gemm_f64(linalg.mat_f64(qr_q[..], 5, 3), linalg.mat_f64(qr_r[..], 3, 3), linalg.mat_mut_f64(qr_prod[..], 5, 3)) catch { #panic("qr gemm") }',
        '  for i in 0..15 { check_f64(qr_prod[i], qr_a[i], 1e-12, "QR reconstruct") }',
        '  // ML kernels: argmax, softmax, rmsnorm, layernorm, gelu, silu',
        f'  sm: [5]f32 = [{fmt_f32_list(sm_in)}]',
        '  if linalg.argmax_f32(sm[..]) != 3 { #panic("argmax_f32") }',
        '  linalg.softmax_f32(sm[..])',
        f'  sm_exp: [5]f32 = [{fmt_f32_list(sm_ref)}]',
        '  sm_total: f32 = 0.0',
        '  for i in 0..5 {',
        '    check_f32(sm[i], sm_exp[i], 1e-6, "softmax_f32")',
        '    sm_total += sm[i]',
        '  }',
        '  check_f32(sm_total, 1.0, 1e-6, "softmax sum")',
        f'  rx: [5]f32 = [{fmt_f32_list(rms_x)}]',
        f'  rw: [5]f32 = [{fmt_f32_list(rms_w)}]',
        f'  rb: [5]f32 = [{fmt_f32_list(ln_b)}]',
        '  rdst: [5]f32',
        f'  rms_want: [5]f32 = [{fmt_f32_list(rms_ref)}]',
        f'  linalg.rmsnorm_f32(rx[..], rw[..], {rms_eps:.9e}, rdst[..]) catch {{ #panic("rmsnorm") }}',
        '  for i in 0..5 { check_f32(rdst[i], rms_want[i], 1e-5, "rmsnorm_f32") }',
        f'  ln_want: [5]f32 = [{fmt_f32_list(ln_ref)}]',
        f'  linalg.layernorm_f32(rx[..], rw[..], rb[..], {rms_eps:.9e}, rdst[..]) catch {{ #panic("layernorm") }}',
        '  for i in 0..5 { check_f32(rdst[i], ln_want[i], 1e-5, "layernorm_f32") }',
        f'  gv: [7]f32 = [{fmt_f32_list(act_in)}]',
        f'  gw: [7]f32 = [{fmt_f32_list(gelu_ref)}]',
        '  linalg.gelu_f32(gv[..])',
        '  for i in 0..7 { check_f32(gv[i], gw[i], 1e-6, "gelu_f32") }',
        f'  sv: [7]f32 = [{fmt_f32_list(act_in)}]',
        f'  sw: [7]f32 = [{fmt_f32_list(silu_ref)}]',
        '  linalg.silu_f32(sv[..])',
        '  for i in 0..7 { check_f32(sv[i], sw[i], 1e-6, "silu_f32") }',
        '}',
        '',
    ])

    # Stats reference values
    s_xs = [2.0, 4.0, 4.0, 4.0, 5.0, 5.0, 7.0, 9.0]
    s_ys = [3.0, 6.5, 7.5, 7.0, 9.5, 9.0, 13.0, 17.5]
    mx = sum(s_xs) / len(s_xs)
    my = sum(s_ys) / len(s_ys)
    var_pop = sum((x - mx) ** 2 for x in s_xs) / len(s_xs)
    var_smp = sum((x - mx) ** 2 for x in s_xs) / (len(s_xs) - 1)
    cov = sum((x - mx) * (y - my) for x, y in zip(s_xs, s_ys)) / (len(s_xs) - 1)
    sxx = sum((x - mx) ** 2 for x in s_xs)
    syy = sum((y - my) ** 2 for y in s_ys)
    sxy = sum((x - mx) * (y - my) for x, y in zip(s_xs, s_ys))
    corr = sxy / math.sqrt(sxx * syy)
    slope = sxy / sxx
    intercept = my - slope * mx
    r2 = (sxy * sxy) / (sxx * syy)

    lines.extend([
        'fn test_stats() {',
        f'  xs: [8]f64 = [{fmt_f64_list(s_xs)}]',
        f'  ys: [8]f64 = [{fmt_f64_list(s_ys)}]',
        f'  check_f64(stats.mean(xs[..]), {mx:.17e}, 1e-13, "mean")',
        f'  check_f64(stats.variance(xs[..]), {var_smp:.17e}, 1e-13, "variance")',
        f'  check_f64(stats.variance_pop(xs[..]), {var_pop:.17e}, 1e-13, "variance_pop")',
        f'  check_f64(stats.stddev(xs[..]), {math.sqrt(var_smp):.17e}, 1e-13, "stddev")',
        f'  check_f64(stats.covariance(xs[..], ys[..]), {cov:.17e}, 1e-13, "covariance")',
        f'  check_f64(stats.correlation(xs[..], ys[..]), {corr:.17e}, 1e-13, "correlation")',
        '  mm := stats.min_max(xs[..])',
        '  check_f64(mm.min, 2.0, 1e-14, "min")',
        '  check_f64(mm.max, 9.0, 1e-14, "max")',
        '  check_f64(stats.median_sorted(xs[..]), 4.5, 1e-14, "median even")',
        '  odd: [5]f64 = [10.0, 20.0, 30.0, 40.0, 50.0]',
        '  check_f64(stats.median_sorted(odd[..]), 30.0, 1e-14, "median odd")',
        '  check_f64(stats.percentile_sorted(odd[..], 0.0), 10.0, 1e-14, "p0")',
        '  check_f64(stats.percentile_sorted(odd[..], 25.0), 20.0, 1e-14, "p25")',
        '  check_f64(stats.percentile_sorted(odd[..], 50.0), 30.0, 1e-14, "p50")',
        '  check_f64(stats.percentile_sorted(odd[..], 75.0), 40.0, 1e-14, "p75")',
        '  check_f64(stats.percentile_sorted(odd[..], 95.0), 48.0, 1e-14, "p95")',
        '  check_f64(stats.percentile_sorted(odd[..], 100.0), 50.0, 1e-14, "p100")',
        '  // Online Welford + Chan parallel merge (exact unshifted + shifted stability)',
        '  wu_a := stats.Welford{}',
        '  wu_b := stats.Welford{}',
        '  for i in 0..4 { stats.welford_push(&wu_a, xs[i]) }',
        '  for i in 4..8 { stats.welford_push(&wu_b, xs[i]) }',
        '  wu_m := stats.welford_merge(wu_a, wu_b)',
        '  if wu_m.count != 8 { #panic("welford count") }',
        f'  check_f64(wu_m.mean, {mx:.17e}, 1e-13, "welford merged mean")',
        f'  check_f64(stats.welford_variance(&wu_m), {var_smp:.17e}, 1e-13, "welford merged var")',
        f'  check_f64(stats.welford_stddev(&wu_m), {math.sqrt(var_smp):.17e}, 1e-13, "welford merged std")',
        '  wa := stats.Welford{}',
        '  wb := stats.Welford{}',
        '  for i in 0..4 { stats.welford_push(&wa, xs[i] + 1.0e9) }',
        '  for i in 4..8 { stats.welford_push(&wb, xs[i] + 1.0e9) }',
        '  wm := stats.welford_merge(wa, wb)',
        f'  check_f64(wm.mean, {mx + 1e9:.17e}, 1e-6, "welford shifted mean")',
        f'  check_f64(stats.welford_variance(&wm), {var_smp:.17e}, 1e-5, "welford shifted var")',
        '  // OLS linear regression',
        '  fit := stats.linear_regression(xs[..], ys[..])',
        f'  check_f64(fit.slope, {slope:.17e}, 1e-12, "ols slope")',
        f'  check_f64(fit.intercept, {intercept:.17e}, 1e-12, "ols intercept")',
        f'  check_f64(fit.r2, {r2:.17e}, 1e-12, "ols r2")',
        '}',
        '',
        'fn test_pcg64() {',
        '  a := rand.pcg64(42)',
        '  b := rand.pcg64(42)',
        '  c := rand.pcg64(43)',
        '  same_with_diff_seed := true',
        '  for _ in 0..64 {',
        '    va := rand.pcg_u64(&a)',
        '    vb := rand.pcg_u64(&b)',
        '    vc := rand.pcg_u64(&c)',
        '    if va != vb { #panic("pcg64 determinism") }',
        '    if va != vc { same_with_diff_seed = false }',
        '  }',
        '  if same_with_diff_seed { #panic("pcg64 distinct seeds") }',
        '  // Range checks for f32, f64, range_f64, u32',
        '  for _ in 0..1000 {',
        '    _ = rand.pcg_u32(&a)',
        '    f3 := rand.pcg_f32(&a)',
        '    if f3 < 0.0 || f3 >= 1.0 { #panic("pcg_f32 bounds") }',
        '    f6 := rand.pcg_f64(&a)',
        '    if f6 < 0.0 || f6 >= 1.0 { #panic("pcg_f64 bounds") }',
        '    rf := rand.pcg_range_f64(&a, -5.0, 12.0)',
        '    if rf < -5.0 || rf >= 12.0 { #panic("pcg_range_f64 bounds") }',
        '  }',
        '  // Normal distribution moments (mean=10.0, stddev=2.5, 4000 samples)',
        '  wn := stats.Welford{}',
        '  for _ in 0..4000 {',
        '    stats.welford_push(&wn, rand.pcg_normal(&a, 10.0, 2.5))',
        '  }',
        '  check_f64(wn.mean, 10.0, 0.25, "pcg_normal mean")',
        '  check_f64(stats.welford_stddev(&wn), 2.5, 0.25, "pcg_normal stddev")',
        '  // Exponential distribution (lambda=2.0 => mean=0.5, 4000 samples)',
        '  we := stats.Welford{}',
        '  for _ in 0..4000 {',
        '    ev := rand.pcg_exponential(&a, 2.0)',
        '    if ev < 0.0 { #panic("pcg_exponential negative") }',
        '    stats.welford_push(&we, ev)',
        '  }',
        '  check_f64(we.mean, 0.5, 0.05, "pcg_exponential mean")',
        '  // Bernoulli (p=0.3, 4000 samples)',
        '  hits: u64 = 0',
        '  for _ in 0..4000 {',
        '    if rand.pcg_bernoulli(&a, 0.3) { hits += 1 }',
        '  }',
        '  check_f64(#cast(f64, hits) / 4000.0, 0.3, 0.03, "pcg_bernoulli rate")',
        '  // Fisher-Yates shuffle preserves exact set and permutes order',
        '  deck: [32]u32',
        '  for i in 0..32 { deck[i] = #cast(u32, i) }',
        '  rand.shuffle(&a, deck[..])',
        '  seen: [32]bool',
        '  moved := false',
        '  for i in 0..32 {',
        '    v := deck[i]',
        '    if v >= 32 || seen[v] { #panic("shuffle duplicate or out of range") }',
        '    seen[v] = true',
        '    if v != #cast(u32, i) { moved = true }',
        '  }',
        '  if !moved { #panic("shuffle did not permute") }',
        '}',
        '',
        'fn main() {',
        '  test_float_extra()',
        '  test_bf16_and_slices()',
        '  test_linalg()',
        '  test_stats()',
        '  test_pcg64()',
        '}',
    ])
    return '\n'.join(lines) + '\n'


def main():
    source = build_source()
    with tempfile.TemporaryDirectory(prefix='dyn-scientific-ml-') as directory:
        work = Path(directory)
        (work / 'main.dyn').write_text(source)
        for mode in ('debug', 'release'):
            binary = work / mode
            flags = ['--release'] if mode == 'release' else []
            res = subprocess.run(
                [DYN, 'build', str(work), *flags, '--quiet', '--no-cache', '--output', str(binary)],
                env=ENV, capture_output=True, text=True, timeout=180,
            )
            if res.returncode != 0:
                sys.stderr.write(f'FAIL build ({mode}):\n{res.stdout}{res.stderr}\n')
                return 1
            run = subprocess.run([str(binary)], env=ENV, capture_output=True, text=True, timeout=30)
            if run.returncode != 0:
                sys.stderr.write(f'FAIL run ({mode}):\n{run.stdout}{run.stderr}\n')
                return 1
            print(f'PASS scientific-ml ({mode}): float_extra, bf16/f16 slices, linalg, stats, pcg64', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
