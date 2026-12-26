#!/usr/bin/env python3
"""Verify Stage 10 across-the-board general optimizations:
1. Register SIMD splats (SO_VOP aux2=-1) across x86-64, AArch64, and Wasm, plus
   generalized 128-bit SLP (uniform splats, unary neg/not, commutative alignment,
   and disjoint load/store interleaving for in-place struct math).
2. Broader ssa_vloops across x86-64 (SSE2/AVX2/AVX-512), AArch64 NEON, and Wasm v128:
   - 64-bit integer reductions (add/sub/xor/or/and) and 32-bit bitwise reductions
   - vector shifts by invariant constant count (shl/shr/sar)
   - Wasm integer multiply (i32x4.mul, i64x2.mul) + Clang --emit-asm roundtrip.
3. Loop-contiguous hot-chain block layout & static branch heuristics (guard chains,
   early-exit loops without stray alignment NOPs or extra back-edge jmp).
4. Wasm local.tee peephole, fused SO_CHECK / SO_SELECT / br_if condition lowering,
   cross-load stackification, and scalar SSA SO_SELECT / SO_CMP algebraic folding.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = dict(os.environ, DYN_VERIFY_SSA='1')

STAGE10_SRC = r'''
use "std/console"

struct Vec4 { x: f32, y: f32, z: f32, w: f32 }
struct IVec4 { x: i32, y: i32, z: i32, w: i32 }
struct Pair { a: i32, b: i32 }

pub fn slp_splat_f32_inplace(v: *Vec4, k: f32) {
  v.x = -(v.x * k + 1.5)
  v.y = -(k * v.y + 1.5)
  v.z = -(v.z * k + 1.5)
  v.w = -(k * v.w + 1.5)
}

pub fn slp_splat_i32_inplace(v: *IVec4, k: i32) {
  v.x = ~(#wrapping(v.x + k))
  v.y = ~(#wrapping(k + v.y))
  v.z = ~(#wrapping(v.z + k))
  v.w = ~(#wrapping(k + v.w))
}

pub fn vloop_i64_red(a: []const i64) i64 {
  s: i64 = 100
  for i in 0..a.len { s = #wrapping(s + a[i]) }
  return s
}

pub fn vloop_i64_sub_red(a: []const i64) i64 {
  s: i64 = 5000
  for i in 0..a.len { s = #wrapping(s - a[i]) }
  return s
}

pub fn vloop_u64_bit_red(a: []const u64) u64 {
  x: u64 = 0x123456789abcdef0
  o: u64 = 0x11
  n: u64 = 0xffffffffffffffff
  for i in 0..a.len {
    v := a[i]
    x = x ^ v
    o = o | v
    n = n & v
  }
  return x ^ o ^ n
}

pub fn vloop_u32_bit_red(a: []const u32) u32 {
  x: u32 = 0x13579bdf
  o: u32 = 0x3
  n: u32 = 0xffffffff
  for i in 0..a.len {
    v := a[i]
    x = x ^ v
    o = o | v
    n = n & v
  }
  return x ^ o ^ n
}

pub fn vloop_shifts_u32(a: []const u32, out: []u32) {
  n := a.len
  if out.len < n { n = out.len }
  for i in 0..n {
    v := a[i]
    out[i] = #wrapping(((v << 3) ^ (v >> 5)) + (v * 7))
  }
}

pub fn vloop_shifts_i32(a: []const i32, out: []i32) {
  n := a.len
  if out.len < n { n = out.len }
  for i in 0..n {
    v := a[i]
    out[i] = #wrapping((v >> 2) + (v << 1))
  }
}

pub fn vloop_shifts_u64(a: []const u64, out: []u64) {
  n := a.len
  if out.len < n { n = out.len }
  for i in 0..n {
    v := a[i]
    out[i] = #wrapping((v << 5) ^ (v >> 7))
  }
}

pub fn vloop_mul_u64(a: []const u64, out: []u64) {
  n := a.len
  if out.len < n { n = out.len }
  for i in 0..n {
    out[i] = #wrapping(a[i] * 3 + 1)
  }
}

pub fn guard_chain(a: i64, b: i64, c: i64, d: i64) i64 {
  if a < 0 { return -1 }
  if b < 0 { return -2 }
  if c < 0 { return -3 }
  if d < 0 { return -4 }
  return #wrapping(a * 3 + b * 5 + c * 7 + d * 11)
}

pub fn loop_early_exit(xs: []const i64) i64 {
  sum: i64 = 0
  for i in 0..xs.len {
    v := xs[i]
    if v < 0 { return -1 }
    if v == 999999 { return -2 }
    sum = #wrapping(sum + v)
  }
  return sum
}

pub fn sum_pair(p: *const Pair, q: *const Pair) i32 {
  return #wrapping(p.a + q.a + p.b + q.b)
}

pub fn select_fold(a: i64, b: i64, c: i64) i64 {
  x: i64 = b
  if a == b { x = a }
  inner: i64 = 99
  if a < b { inner = c }
  y: i64 = 7
  if a < b { y = inner }
  flag: i64 = 1
  if a > b { flag = 0 }
  bonus: i64 = 20
  if flag == 0 { bonus = 10 }
  return #wrapping(x + y + bonus)
}

fn main() {
  vf: Vec4 = Vec4{x: 1.0, y: 2.0, z: 3.0, w: 4.0}
  f_slp_f: fn(*Vec4, f32) = slp_splat_f32_inplace
  f_slp_f(&vf, 2.5)

  vi: IVec4 = IVec4{x: 10, y: -20, z: 30, w: -40}
  f_slp_i: fn(*IVec4, i32) = slp_splat_i32_inplace
  f_slp_i(&vi, 7)

  b64: [37]i64
  u64s: [37]u64
  u64o: [37]u64
  u64m: [37]u64
  u32s: [37]u32
  u32o: [37]u32
  i32s: [37]i32
  i32o: [37]i32
  for i in 0..37 {
    b64[i] = #wrapping(#cast(i64, i) * 1000000007 - 500000000)
    u64s[i] = #wrapping(#cast(u64, i) * 0x9e3779b97f4a7c15) | 0x5500550055005501
    u32s[i] = #wrapping(#cast(u32, i) * 2654435761) ^ 0xa5a5a5a5
    i32s[i] = #wrapping((#cast(i32, i) - 18) * 131071)
  }
  f_r64: fn([]const i64) i64 = vloop_i64_red
  f_sub64: fn([]const i64) i64 = vloop_i64_sub_red
  f_b64: fn([]const u64) u64 = vloop_u64_bit_red
  f_b32: fn([]const u32) u32 = vloop_u32_bit_red
  f_su32: fn([]const u32, []u32) = vloop_shifts_u32
  f_si32: fn([]const i32, []i32) = vloop_shifts_i32
  f_su64: fn([]const u64, []u64) = vloop_shifts_u64
  f_mu64: fn([]const u64, []u64) = vloop_mul_u64
  f_gc: fn(i64, i64, i64, i64) i64 = guard_chain
  f_le: fn([]const i64) i64 = loop_early_exit
  f_sp: fn(*const Pair, *const Pair) i32 = sum_pair
  f_sf: fn(i64, i64, i64) i64 = select_fold

  s64 := f_r64(b64[..])
  sub64 := f_sub64(b64[..])
  bit64 := f_b64(u64s[..])
  bit32 := f_b32(u32s[..])
  f_su32(u32s[..], u32o[..])
  f_si32(i32s[..], i32o[..])
  f_su64(u64s[..], u64o[..])
  f_mu64(u64s[..], u64m[..])
  acc: u64 = 0
  for i in 0..37 {
    acc = #wrapping(acc + #cast(u64, u32o[i]) + #cast(u64, #cast(i64, i32o[i])) + u64o[i] + u64m[i])
  }
  arr_ok: [8]i64 = [1, 2, 3, 4, 5, 6, 7, 8]
  arr_bad: [4]i64 = [1, 2, -5, 4]
  arr_hit: [4]i64 = [1, 999999, 3, 4]
  p1: Pair = Pair{a: 11, b: 22}
  p2: Pair = Pair{a: 33, b: 44}
  console.println("{} {} {} {}", vf.x, vf.y, vf.z, vf.w)
  console.println("{} {} {} {}", vi.x, vi.y, vi.z, vi.w)
  console.println("{} {} {} {} {}", s64, sub64, bit64, bit32, acc)
  console.println("{} {} {} {} {}", f_gc(1, 2, 3, 4), f_gc(1, -2, 3, 4), f_le(arr_ok[..]), f_le(arr_bad[..]), f_le(arr_hit[..]))
  console.println("{} {} {} {}", f_sp(&p1, &p2), f_sf(3, 5, 42), f_sf(5, 3, 42), f_sf(4, 4, 42))
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-stage10-') as td:
    root = Path(td)
    src = root / 'stage10.dyn'
    src.write_text(STAGE10_SRC)

    # 1. Native x86-64 debug vs release parity + layout assertions
    r_dbg = subprocess.check_output([DYN, 'run', str(src)], text=True, env=ENV)
    bin_rel = root / 'stage10_rel'
    subprocess.run([DYN, 'build', '--release', '-o', str(bin_rel), str(src)], check=True, env=ENV)
    r_rel = subprocess.check_output([str(bin_rel)], text=True)
    assert r_dbg == r_rel, f'Native debug/release mismatch:\nDBG:\n{r_dbg}\nREL:\n{r_rel}'

    if shutil.which('objdump'):
        dis = subprocess.check_output(['objdump', '-d', str(bin_rel)], text=True)
        gi = dis.find('<guard_chain>:')
        gj = dis.find('\n\n', gi)
        assert gi >= 0 and 'nopl' not in dis[gi:gj] and 'nopw' not in dis[gi:gj], \
            'guard_chain should have no stray loop-alignment NOPs'
        li = dis.find('<loop_early_exit>:')
        lj = dis.find('\n\n', li)
        lbody = dis[li:lj]
        assert li >= 0 and '\tjmp ' not in lbody, \
            f'loop_early_exit should fall through to exit without unconditional jmp:\n{lbody}'

    # 2. AArch64 NEON parity under qemu-aarch64 (when available)
    if shutil.which('qemu-aarch64'):
        a64_bin = root / 'stage10_a64'
        subprocess.run([DYN, 'build', '--release', '--target', 'aarch64-linux', '-o', str(a64_bin), str(src)],
                       check=True, env=ENV)
        r_a64 = subprocess.check_output(['qemu-aarch64', str(a64_bin)], text=True)
        assert r_a64 == r_dbg, f'AArch64 mismatch:\nDBG:\n{r_dbg}\nA64:\n{r_a64}'

    # 3. WebAssembly SSA parity + opcodes + local.tee/check fusion + Clang asm roundtrip
    w_ssa = root / 'stage10_ssa.wasm'
    w_tree = root / 'stage10_tree.wasm'
    subprocess.run([DYN, 'build', '--release', '--target', 'wasm32-wasi', '--emit-asm',
                    '-o', str(w_ssa), str(src)], check=True, env=ENV)
    subprocess.run([DYN, 'build', '--release', '--target', 'wasm32-wasi',
                    '-o', str(w_tree), str(src)], check=True, env=dict(ENV, DYN_WASM_SSA='0'))
    asm = Path(str(w_ssa) + '.s').read_text()
    for op in ('i64x2.add', 'i64x2.sub', 'i64x2.mul', 'i64x2.shl', 'i64x2.shr_u',
               'i32x4.shl', 'i32x4.shr_u', 'i32x4.shr_s', 'i32x4.mul',
               'f32x4.splat', 'f32x4.neg', 'v128.not', 'local.tee'):
        assert op in asm, f'missing Stage 10 Wasm opcode {op}'

    # Verify Wasm check fusion & select_fold zero-local emission
    si = asm.find('\nsum_pair:\n')
    sj = asm.find('\tend_function', si)
    assert si >= 0 and 'i32.eqz\n\ti32.eqz' not in asm[si:sj], 'sum_pair should not emit double i32.eqz'
    assert 'i32.const 0\n\ti32.ne\n\ti32.eqz' not in asm[si:sj], 'sum_pair should fuse null check to i32.eqz'

    fi = asm.find('\nselect_fold:\n')
    fj = asm.find('\tend_function', fi)
    assert fi >= 0 and '.local ' not in asm[fi:fj], f'select_fold should be zero-local pure stack:\n{asm[fi:fj]}'

    if shutil.which('clang'):
        subprocess.run(['clang', '--target=wasm32', '-mbulk-memory', '-msimd128',
                        '-mnontrapping-fptoint', '-c',
                        str(w_ssa) + '.s', '-o', str(root / 'rt.o')], check=True)

    if shutil.which('node'):
        js = ("const fs=require('fs');const {WASI}=require('wasi');"
              "const wasi=new WASI({version:'preview1'});"
              "const mod=new WebAssembly.Module(fs.readFileSync(process.argv[1]));"
              "const inst=new WebAssembly.Instance(mod,wasi.getImportObject());"
              "wasi.start(inst);")
        w_out = subprocess.check_output(['node', '-e', js, str(w_ssa)], text=True)
        t_out = subprocess.check_output(['node', '-e', js, str(w_tree)], text=True)
        assert w_out == r_dbg and t_out == r_dbg, f'Wasm mismatch:\nDBG:\n{r_dbg}\nSSA:\n{w_out}\nTREE:\n{t_out}'

print('PASS Stage 10: register SIMD splats, generalized SLP, broader vloops (i64/bit/shifts), hot-chain block layout, Wasm local.tee/check fusion, and SSA select/cmp folding')
