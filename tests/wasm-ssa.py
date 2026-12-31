#!/usr/bin/env python3
"""Verify WebAssembly SSA backend correctness, codegen quality, and debug/release parity."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn'))

SOURCE = r'''
#file(raw)
use "core/math"
use "core/simd"

struct Vec2 { x: f64, y: f64 }
struct WrapI32 { v: i32 }
enum Msg {
  Empty,
  Num(i64),
  Pair(Vec2),
}

extern fn note "note"(x: i32)

pub fn phi_swap(n: u32) i64 {
  a: i64 = 1
  b: i64 = 2
  c: i64 = 3
  for i in 0..n {
    tmp := a
    a = b
    b = c
    c = #wrapping(tmp + 1)
  }
  return #wrapping(a * 100 + b * 10 + c)
}

pub fn tail_sum(n: u64, acc: u64) u64 {
  if n == 0 { return acc }
  return tail_sum(n - 1, #wrapping(acc + n))
}

pub fn dense_switch(n: u32) i64 {
  acc: i64 = 0
  for i in 0..n {
    case i & 7 {
      0 => acc = #wrapping(acc + 3)
      1 => acc = #wrapping(acc + 7)
      2 => acc = #wrapping(acc - 5)
      3 => acc = acc ^ 13
      4 => acc = #wrapping(acc + 11)
      5 => acc = #wrapping(acc - 2)
      6 => acc = #wrapping(acc + 19)
      _ => acc = acc ^ 29
    }
  }
  return acc
}

pub fn sparse_switch(x: i64) i32 {
  case x {
    10 => return 1
    100 => return 2
    1000 => return 3
    5000..=5010 => return 4
    10000 => return 5
    50000 => return 6
    100000 => return 7
    _ => return 0
  }
}

pub fn select_max(a: i32, b: i32) i32 {
  r := b
  if a > b { r = a }
  return r
}

pub fn select_f64(flag: i32, a: f64, b: f64) f64 {
  r := b
  if flag != 0 { r = a }
  return r
}

pub fn nested_break_continue(n: u32) u32 {
  total: u32 = 0
  for i in 0..n {
    if i == 7 { break }
    for j in 0..n {
      if (j & 1) == 0 { continue }
      if j >= 5 { break }
      total += i * 10 + j
    }
  }
  return total
}

pub fn rot_u64(x: u64, k: u64) u64 {
  s := k & 63
  if s == 0 { return x }
  return #wrapping(x << s) | (x >> (64 - s))
}

pub fn rot_u32(x: u32, k: u32) u32 {
  s := k & 31
  if s == 0 { return x }
  return #wrapping(x << s) | (x >> (32 - s))
}

pub fn math_ops(x: f64, y: f64) f64 {
  return math.sqrt(x) + math.floor(y) + math.ceil(y) + math.trunc(y) + math.copysign(x, -y)
}

fn make_vec(x: f64, y: f64) Vec2 {
  return Vec2{ x: x, y: y }
}

fn unwrap_i32(w: WrapI32) WrapI32 {
  return WrapI32{ v: w.v + 5 }
}

pub fn abi_structs_enums(a: f64, b: f64) f64 {
  v := make_vec(a, b)
  w := unwrap_i32(WrapI32{ v: 10 })
  m := Msg.Pair(v)
  case m {
    Msg.Empty => return 0.0
    Msg.Num(k) => return #cast(f64, k)
    Msg.Pair(p) => return p.x + p.y + #cast(f64, w.v)
  }
}

fn sum_variadic(base: i32, vals: ...i32) i32 {
  acc := base
  for x in vals { acc += x }
  return acc
}

pub fn call_variadic() i32 {
  return sum_variadic(100, 1, 2, 3, 4, 5)
}

fn add_cb(a: i32, b: i32) i32 { return a + b }
fn mul_cb(a: i32, b: i32) i32 { return a * b }
pub fn call_indirect_test(sel: i32, a: i32, b: i32) i32 {
  f: fn(i32, i32) i32 = add_cb
  if sel != 0 { f = mul_cb }
  return f(a, b)
}

pub fn wide128(a: u64, b: u64) u64 {
  x := #cast(u128, a) * #cast(u128, b)
  y := (x >> 64) + (x & 0xffffffffffffffff)
  return #cast(u64, y)
}

pub fn simd_f32x4(x: f32) f32 {
  a: f32x4 = #cast(f32x4, x)
  b: f32x4 = #cast(f32x4, 2.0)
  acc: f32x4 = #cast(f32x4, 0.0)
  for i in 0..8 {
    acc = acc + a * b
  }
  return acc[0] + acc[1] + acc[2] + acc[3]
}

pub fn simd_ext_ops(x: f32) u32 {
  a: f32x4 = [ -x, x, 4.0, 9.0 ]
  b: f32x4 = [ 1.0, 2.0, 3.0, 10.0 ]
  ab := simd.abs_f32x4(a)
  lo := #simd(.min, ab, b)
  hi := #simd(.max, ab, b)
  sq := #sqrt(hi)
  mask := #simd(.lt, lo, sq)
  sel := simd.select_f32x4(mask, lo, sq)
  m_f := #simd(.movemask, #simd(.lt, #cast(f32x4, 1.5), sel))
  tbl: u8x16 = [ 10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160 ]
  idx: u8x16 = [ 3, 2, 1, 0, 128, 15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 ]
  sh := #simd(.lookup, tbl, idx)
  exp: u8x16 = [ 40, 30, 20, 10, 0, 160, 10, 10, 10, 10, 10, 10, 10, 10, 10, 10 ]
  eq := #simd(.eq, sh, exp)
  m_b := #simd(.movemask, eq)
  return (m_f << 16) | m_b
}

pub fn defer_normal(x: i32) i32 {
  defer { note(x + 1) }
  return x * 2
}

pub fn defer_trap(x: i32) i32 {
  defer { note(99) }
  return 100 / x
}
'''

JS = r'''
const assert = require('node:assert/strict');
const fs = require('node:fs');
(async () => {
  const bytes = fs.readFileSync(process.argv[1]);
  const notes = [];
  const load = async () => {
    notes.length = 0;
    const {instance} = await WebAssembly.instantiate(bytes, {env: {note: x => notes.push(x)}});
    instance.exports.dyn_initialize();
    return instance.exports;
  };
  const e = await load();
  const results = {
    phi_swap: String(e.phi_swap(25)),
    tail_sum: String(e.tail_sum(200n, 0n)),
    dense_switch: String(e.dense_switch(1000)),
    sparse_switch: [10n, 100n, 1000n, 5005n, 10000n, 50000n, 100000n, 42n].map(v => e.sparse_switch(v)),
    select_max: [e.select_max(10, 20), e.select_max(30, -5)],
    select_f64: [e.select_f64(1, 3.5, 9.25), e.select_f64(0, 3.5, 9.25)],
    nested_break_continue: e.nested_break_continue(12),
    rot_u64: String(e.rot_u64(0x0123456789abcdefn, 13n)),
    rot_u32: e.rot_u32(0x12345678, 7),
    math_ops: e.math_ops(9.0, 2.75),
    abi_structs_enums: e.abi_structs_enums(1.5, 2.5),
    call_variadic: e.call_variadic(),
    call_indirect: [e.call_indirect_test(0, 6, 7), e.call_indirect_test(1, 6, 7)],
    wide128: String(e.wide128(0x100000001n, 0x200000003n)),
    simd_f32x4: e.simd_f32x4(1.5),
    simd_ext_ops: e.simd_ext_ops(2.5),
    defer_normal: e.defer_normal(5),
    notes_normal: [...notes],
  };
  if (process.argv[2] === 'deep') {
    assert.equal(e.tail_sum(100000n, 0n), 5000050000n);
  }
  const e2 = await load();
  assert.throws(() => e2.defer_trap(0), WebAssembly.RuntimeError);
  assert.deepEqual(notes, []);
  console.log(JSON.stringify(results));
})().catch(err => { console.error(err); process.exit(1); });
'''

with tempfile.TemporaryDirectory(prefix='dyn-wasm-ssa-') as td:
    root = Path(td)
    proj = root / 'proj'
    proj.mkdir()
    (proj / 'main.dyn').write_text(SOURCE)
    env = dict(os.environ, DYN_VERIFY_SSA='1')

    # Build debug (tree emitter) and release (Wasm SSA backend + assembly).
    dbg_wasm = root / 'dbg.wasm'
    rel_wasm = root / 'rel.wasm'
    subprocess.run([DYN, 'build', str(proj), '--target', 'wasm32-browser', '--shared',
                    '--no-cache', '--output', str(dbg_wasm)], cwd=ROOT, env=env, check=True)
    subprocess.run([DYN, 'build', str(proj), '--target', 'wasm32-browser', '--shared',
                    '--release', '--emit-asm', '--no-cache', '--output', str(rel_wasm)],
                   cwd=ROOT, env=env, check=True)

    # Verify Wasm SSA codegen quality in the emitted assembly.
    asm = Path(str(rel_wasm) + '.s').read_text()
    def fn_body(name):
        marker = f'\n{name}:\n'
        start = asm.find(marker)
        assert start >= 0, f'missing function {name}'
        end = asm.find('\tend_function', start)
        assert end >= 0, f'missing end_function for {name}'
        return asm[start:end]

    for frameless in ('phi_swap', 'tail_sum', 'dense_switch', 'sparse_switch',
                      'select_max', 'select_f64', 'nested_break_continue', 'rot_u64', 'rot_u32'):
        body = fn_body(frameless)
        assert '__stack_pointer' not in body, f'{frameless} unexpectedly allocated a stack frame:\n{body}'

    assert 'br_table' in fn_body('dense_switch'), 'dense_switch should emit br_table'
    assert 'i32.select' in fn_body('select_max'), 'select_max should emit i32.select'
    assert 'f64.select' in fn_body('select_f64'), 'select_f64 should emit f64.select'
    assert 'call tail_sum' not in fn_body('tail_sum'), 'tail_sum should lower self tail call to a loop'
    assert 'f32x4.add' in fn_body('simd_f32x4') and 'f32x4.mul' in fn_body('simd_f32x4'), \
        'simd_f32x4 should emit Wasm SIMD v128 arithmetic'
    ext_body = fn_body('simd_ext_ops')
    for op in ('f32x4.min', 'f32x4.max', 'f32x4.sqrt', 'i8x16.swizzle', 'i8x16.eq', 'i8x16.bitmask'):
        assert op in ext_body, f'simd_ext_ops missing {op}:\n{ext_body}'

    # Execute debug and release in Node.js and assert exact parity.
    out_dbg = subprocess.check_output(['node', '-e', JS, str(dbg_wasm)], text=True)
    out_rel = subprocess.check_output(['node', '-e', JS, str(rel_wasm), 'deep'], text=True)
    assert out_dbg == out_rel, f'debug/release mismatch:\ndbg={out_dbg}\nrel={out_rel}'

print('PASS Wasm SSA backend: frameless loops, phi cycles, br_table, select, tail calls, v128 SIMD, ABI and debug/release parity')
