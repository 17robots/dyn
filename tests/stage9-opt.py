#!/usr/bin/env python3
"""Verify Stage 9 across-the-board optimizations:
1. Runtime alias-check loop versioning (native + Wasm, disjoint + aliasing parity).
2. Wasm v128 auto-vectorization (ssa_vloops f32/i32/stride-2/masked + 128-bit SLP + Clang asm roundtrip).
3. Wasm internal multi-value returns (sret elimination for structs/slices + frameless + tree/SSA parity).
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = dict(os.environ, DYN_VERIFY_SSA='1')

ALIAS_SRC = r'''
fn scale_and_sum(dst: []f32, src: []const f32, scale: *const f32, bias: *const f32, acc: *f32) {
  n := dst.len
  if src.len < n { n = src.len }
  for i in 0..n {
    v := src[i] * scale.* + bias.*
    dst[i] = v
    acc.* = acc.* + v
  }
}

fn int_accum(dst: []i64, mult: *const i64, total: *i64) {
  for i in 0..dst.len {
    v := #wrapping(dst[i] * mult.* + 1)
    dst[i] = v
    total.* = #wrapping(total.* + v)
  }
}

fn main() {
  dst: [8]f32
  src: [8]f32 = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0]
  sc: f32 = 2.0
  bi: f32 = 0.5
  acc: f32 = 0.0
  f1: fn([]f32, []const f32, *const f32, *const f32, *f32) = scale_and_sum
  f1(dst[..], src[..], &sc, &bi, &acc)
  if acc != 76.0 { #panic("disjoint f32 acc mismatch") }

  alias_dst: [8]f32 = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0]
  f1(alias_dst[..], src[..], &alias_dst[2], &bi, &alias_dst[4])
  if alias_dst[4] != 297.0 { #panic("aliasing f32 acc mismatch") }

  arr: [6]i64 = [1, 2, 3, 4, 5, 6]
  m: i64 = 3
  tot: i64 = 0
  f2: fn([]i64, *const i64, *i64) = int_accum
  f2(arr[..], &m, &tot)
  if tot != 69 { #panic("disjoint i64 tot mismatch") }

  arr2: [6]i64 = [1, 2, 3, 4, 5, 6]
  f2(arr2[..], &arr2[1], &arr2[3])
  if arr2[3] != 339 { #panic("aliasing i64 tot mismatch") }
}
'''

WASM_VEC_MV_SRC = r'''
struct Pt { x: f32, y: f32 }
struct Vec4 { x: f32, y: f32, z: f32, w: f32 }
struct Block { hi: u64, lo: u64 }
struct Vec3 { x: f32, y: f32, z: f32 }
struct Span { data: []const u8, tag: u32 }

pub fn axpy_f32(dst: []f32, a: []const f32, b: []const f32, scale: f32) f32 {
  n := dst.len
  if a.len < n { n = a.len }
  if b.len < n { n = b.len }
  sum: f32 = 0.0
  for i in 0..n {
    v := a[i] * scale + b[i]
    dst[i] = v
    sum += v
  }
  return sum
}

pub fn cond_sum_i32(xs: []const i32, thresh: i32) i32 {
  acc: i32 = 0
  for i in 0..xs.len {
    x := xs[i]
    if x > thresh {
      acc = #wrapping(acc + x)
    }
  }
  return acc
}

pub fn scale_pts(pts: []Pt, sx: f32, sy: f32) {
  for i in 0..pts.len {
    pts[i].x = pts[i].x * sx
    pts[i].y = pts[i].y * sy
  }
}

pub fn slp_add4(dst: *Vec4, a: *const Vec4, b: *const Vec4) {
  dst.x = a.x + b.x
  dst.y = a.y + b.y
  dst.z = a.z + b.z
  dst.w = a.w + b.w
}

fn mix_block(a: u64, b: u64, rounds: u32) Block {
  x := a
  y := b
  for i in 0..rounds {
    t := #wrapping(x * 0x9e3779b97f4a7c15 + y + #cast(u64, i))
    x = y ^ (t >> 17)
    y = t
  }
  return Block{ hi: x, lo: y }
}

fn make_vec3(t: f32, n: u32) Vec3 {
  acc := t
  for i in 0..n { acc = acc * 1.01 + 0.5 }
  return Vec3{ x: acc, y: acc * 2.0, z: acc * 3.0 }
}

fn sub_slice(s: []const u8, start: usize, end: usize) []const u8 {
  if start >= end || end > s.len { return s[0..0] }
  return s[start..end]
}

fn make_span(s: []const u8, k: u32) Span {
  sub := sub_slice(s, 1, s.len - 1)
  return Span{ data: sub, tag: k + #cast(u32, sub.len) }
}

pub fn run_all() u64 {
  a: [37]f32
  b: [37]f32
  dst: [37]f32
  for i in 0..37 {
    a[i] = #cast(f32, i) * 0.5
    b[i] = #cast(f32, i) * 0.25 + 1.0
  }
  s := axpy_f32(dst[..], a[..], b[..], 2.0)
  if s != 869.5 { return 1 }

  ov: [37]f32
  for i in 0..37 { ov[i] = 1.0 }
  _ = axpy_f32(ov[1..37], ov[0..36], b[0..36], 1.0)
  if ov[3] != 4.75 { return 2 }

  xs: [21]i32
  for i in 0..21 { xs[i] = #cast(i32, i) - 10 }
  if cond_sum_i32(xs[..], 0) != 55 { return 3 }

  pts: [19]Pt
  for i in 0..19 { pts[i] = Pt{ x: #cast(f32, i), y: #cast(f32, i) + 1.0 } }
  scale_pts(pts[..], 3.0, 2.0)
  if pts[15].x != 45.0 || pts[15].y != 32.0 { return 4 }

  va := Vec4{ x: 1.0, y: 2.0, z: 3.0, w: 4.0 }
  vb := Vec4{ x: 10.0, y: 20.0, z: 30.0, w: 40.0 }
  vc: Vec4
  slp_add4(&vc, &va, &vb)
  if vc.x != 11.0 || vc.w != 44.0 { return 5 }

  b1 := mix_block(1, 2, 20)
  b2 := mix_block(b1.hi, b1.lo, 20)
  v3 := make_vec3(1.5, 20)
  sp := make_span("abcdef", 10)
  if sp.tag != 14 || sp.data.len != 4 || sp.data[0] != 98 { return 6 }
  return #wrapping(b2.hi ^ b2.lo ^ #cast(u64, sp.tag) ^ #cast(u64, #cast(i32, v3.z)))
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-stage9-') as td:
    root = Path(td)

    # 1. Runtime alias-check loop versioning on native and WASI.
    p_alias = root / 'alias'
    p_alias.mkdir()
    (p_alias / 'main.dyn').write_text(ALIAS_SRC)
    nat = root / 'alias-nat'
    r = subprocess.run([DYN, 'build', str(p_alias), '--release', '--opt-remarks', '--no-cache',
                        '--output', str(nat)], cwd=ROOT, env=ENV, capture_output=True, text=True, check=True)
    assert 'versioned loop with' in r.stderr, f'expected alias loop versioning remark:\n{r.stderr}'
    subprocess.run([str(nat)], check=True)

    wasi_bin = root / 'alias.wasm'
    r2 = subprocess.run([DYN, 'build', str(p_alias), '--target', 'wasm32-wasi', '--release',
                         '--opt-remarks', '--no-cache', '--output', str(wasi_bin)],
                        cwd=ROOT, env=ENV, capture_output=True, text=True, check=True)
    assert 'versioned loop with' in r2.stderr, f'expected Wasm alias loop versioning remark:\n{r2.stderr}'
    if shutil.which('node'):
        wasi_js = ("const {WASI}=require('node:wasi'),fs=require('fs');"
                   "(async()=>{const wasi=new WASI({version:'preview1',returnOnExit:true});"
                   "const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),"
                   "{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})"
                   "().catch(e=>{console.error(e);process.exit(1)});")
        subprocess.run(['node', '--no-warnings', '-e', wasi_js, str(wasi_bin)], check=True)

    # 2. Wasm v128 auto-vectorization + internal multi-value returns.
    p_wasm = root / 'wasm_opt'
    p_wasm.mkdir()
    (p_wasm / 'main.dyn').write_text(WASM_VEC_MV_SRC)
    w_ssa = root / 'opt_ssa.wasm'
    w_tree = root / 'opt_tree.wasm'
    subprocess.run([DYN, 'build', str(p_wasm), '--target', 'wasm32-browser', '--shared', '--release',
                    '--emit-asm', '--no-cache', '--output', str(w_ssa)],
                   cwd=ROOT, env=ENV, check=True)
    subprocess.run([DYN, 'build', str(p_wasm), '--target', 'wasm32-browser', '--shared', '--release',
                    '--no-cache', '--output', str(w_tree)],
                   cwd=ROOT, env=dict(ENV, DYN_WASM_SSA='0'), check=True)

    asm = Path(str(w_ssa) + '.s').read_text()
    for op in ('v128.load', 'v128.store', 'f32x4.mul', 'f32x4.add', 'i32x4.gt_s',
               'v128.bitselect', 'i8x16.shuffle', 'f32x4.extract_lane'):
        assert op in asm, f'missing Wasm v128 auto-vectorization opcode {op}'
    assert '.functype mix_block (i64, i64, i32) -> (i64, i64)' in asm, 'mix_block should use multi-value return'
    assert '.functype make_vec3 (f32, i32) -> (f32, f32, f32)' in asm, 'make_vec3 should use multi-value return'
    assert '.functype sub_slice (i32, i32, i32) -> (i32, i32)' in asm, 'sub_slice should use multi-value return'
    assert '.functype make_span (i32, i32) -> (i32, i32, i32)' in asm, 'make_span should use multi-value return'
    for fn in ('mix_block', 'make_vec3', 'sub_slice', 'make_span'):
        i = asm.find(f'\n{fn}:\n')
        assert i >= 0, f'missing function {fn}'
        j = asm.find('\tend_function', i)
        assert '__stack_pointer' not in asm[i:j], f'{fn} should be frameless with multi-value return'

    if shutil.which('clang'):
        subprocess.run(['clang', '--target=wasm32', '-mbulk-memory', '-msimd128',
                        '-mnontrapping-fptoint', '-mmultivalue', '-c',
                        str(w_ssa) + '.s', '-o', str(root / 'rt.o')], check=True)

    if shutil.which('node'):
        js = ("const fs=require('fs');(async()=>{"
              "const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]));"
              "instance.exports.dyn_initialize();console.log(String(instance.exports.run_all()));})"
              "().catch(e=>{console.error(e);process.exit(1);});")
        o_ssa = subprocess.check_output(['node', '-e', js, str(w_ssa)], text=True).strip()
        o_tree = subprocess.check_output(['node', '-e', js, str(w_tree)], text=True).strip()
        assert o_ssa == o_tree and abs(int(o_ssa)) > 10, (o_ssa, o_tree)

print('PASS Stage 9: runtime alias loop versioning, Wasm v128 auto-vectorization (vloops + SLP), and Wasm internal multi-value returns')
