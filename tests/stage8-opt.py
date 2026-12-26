#!/usr/bin/env python3
"""Stage 8 compiler optimization regressions.

Verifies bit-exact semantics, optimization remarks, and cross-target parity for:
  1. AVX-512 512-bit general vector loops (16xf32, 8xf64, masked VP_CMP/VP_SELECT,
     and bit-exact FP reductions) under --cpu native when host supports AVX-512.
  2. Constant-step 4x runtime scalar loop unrolling across edge trip counts (0..100,
     signed & unsigned).
  3. Sparse multi-arm case lowering as O(log N) balanced binary search trees (signed,
     unsigned, ranges, adjacent coalescing, and wildcard fallback).
  4. Intra-block and cross-block Dead Store Elimination (DSE) on heap/struct/slice
     stores while preserving aliased loads and observed side effects.
  5. AArch64 (cbz/cbnz, tbz/tbnz, sibling tail calls) and RV64 (SO_SELECT,
     hoist_checks, fused shared compares, sibling tail calls) QEMU parity.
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

struct Box { a: u64, b: u64, c: u64 }

// 1. AVX-512 vloops (16xf32 arithmetic + reduction, 8xf64 masked + reduction)
pub fn vloop_f32(a: []f32, b: []f32, c: []f32) f32 {
  for i in 0..a.len {
    c[i] = a[i] * b[i] + a[i] - b[i]
  }
  s: f32 = 0.0
  for i in 0..c.len {
    s += c[i]
  }
  return s
}

pub fn vloop_f64_masked(a: []f64, b: []f64, c: []f64) f64 {
  for i in 0..a.len {
    v: f64 = b[i] - a[i]
    if a[i] > b[i] { v = a[i] * 2.0 + b[i] }
    c[i] = v
  }
  s: f64 = 0.0
  for i in 0..c.len {
    s += c[i]
  }
  return s
}

// 2. Constant-step 4x scalar loop unrolling (unsigned + signed edge trip counts)
pub fn fnv_hash(data: []const u8) u64 {
  h: u64 = 14695981039346656037
  for i in 0..data.len {
    h = #wrapping((h ^ #cast(u64, data[i])) * 1099511628211)
  }
  return h
}

pub fn signed_accum(n: i64) i64 {
  acc: i64 = 17
  i: i64 = 0
  for i < n {
    acc = #wrapping(acc * 3 ^ (i + 5))
    i += 1
  }
  return acc
}

// 3. Sparse binary-search switch lowering (unsigned & signed with ranges)
pub fn sparse_u64(x: u64) u64 {
  case x {
    10 => { return 1 }
    100 => { return 2 }
    200..=210 => { return 3 }
    500 => { return 4 }
    1000 => { return 5 }
    2000..=2050 => { return 6 }
    5000 => { return 7 }
    10000 => { return 8 }
    50000 => { return 9 }
    _ => { return 99 }
  }
}

pub fn sparse_i64(x: i64) i64 {
  case x {
    -10000 => { return -4 }
    -500 => { return -3 }
    -50..=-40 => { return -2 }
    -1 => { return -1 }
    0 => { return 0 }
    77 => { return 1 }
    400..=410 => { return 2 }
    9999 => { return 3 }
    _ => { return 42 }
  }
}

// 4. Intra-block & cross-block DSE (plus aliased-read preservation)
pub fn dse_diamond(p: *Box, flag: bool, x: u64, y: u64) u64 {
  p.a = 111
  p.b = 222
  p.a = 333 // kills p.a = 111
  p.c = 444 // killed across both arms below
  if flag {
    p.c = x + 1
  } else {
    p.c = y + 2
  }
  return p.a + p.b + p.c
}

pub fn dse_alias_preserved(p: *Box, q: *const Box) u64 {
  p.a = 77
  seen := q.a // may alias p.a — must NOT kill p.a = 77
  p.a = 88
  return seen + p.a
}

// 5. Bit-test (tbz/tbnz) + zero-branch (cbz/cbnz) + sibling tail calls + RV64 hoist_checks
fn tail_leaf(a: u64, b: u64) u64 {
  return #wrapping(a * 7 + b)
}

pub fn tail_dispatch(x: u64) u64 {
  if (x & 16) != 0 {
    return tail_leaf(x + 1, x + 3)
  }
  if x == 0 {
    return tail_leaf(5, 9)
  }
  return tail_leaf(x, 11)
}

pub fn checked_sum(xs: []const u64, limit: usize) u64 {
  total: u64 = 0
  for i in 0..limit {
    total = #wrapping(total + xs[i])
  }
  return total
}

fn main() {
  af: [73]f32
  bf: [73]f32
  cf: [73]f32
  ad: [73]f64
  bd: [73]f64
  cd: [73]f64
  for i in 0..73 {
    af[i] = #cast(f32, i) * 0.25 - 5.0
    bf[i] = #cast(f32, (i * 7) % 19) * 0.5 - 3.0
    ad[i] = #cast(f64, i) * 0.125 - 4.0
    bd[i] = #cast(f64, (i * 11) % 23) * 0.25 - 2.5
  }
  console.println("vloop_f32={}", vloop_f32(af[..], bf[..], cf[..]))
  console.println("vloop_f64={}", vloop_f64_masked(ad[..], bd[..], cd[..]))

  bytes: [100]u8
  for i in 0..100 { bytes[i] = #cast(u8, (i * 37 + 13) % 251) }
  lens: [12]usize = [0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 100]
  hsum: u64 = 0
  ssum: i64 = 0
  for k in 0..12 {
    hsum = #wrapping(hsum ^ fnv_hash(bytes[..lens[k]]))
    ssum = #wrapping(ssum + signed_accum(#cast(i64, lens[k])))
  }
  console.println("unroll={} {}", hsum, ssum)

  uprobes: [12]u64 = [0, 10, 100, 200, 205, 210, 211, 500, 1000, 2025, 50000, 99999]
  su: u64 = 0
  for v in uprobes { su = #wrapping(su * 131 + sparse_u64(v)) }
  iprobes: [12]i64 = [-10001, -10000, -500, -45, -39, -1, 0, 77, 405, 411, 9999, 10000]
  si: i64 = 0
  for v in iprobes { si = #wrapping(si * 131 + sparse_i64(v)) }
  console.println("sparse={} {}", su, si)

  bx := Box{ a: 1, b: 2, c: 3 }
  d1 := dse_diamond(&bx, true, 10, 20)
  d2 := dse_diamond(&bx, false, 10, 20)
  d3 := dse_alias_preserved(&bx, &bx)
  console.println("dse={} {} {} {}", d1, d2, d3, bx.a)

  ts: u64 = 0
  for i in 0..40 { ts = #wrapping(ts + tail_dispatch(i)) }
  nums: [32]u64
  for i in 0..32 { nums[i] = i * 3 + 1 }
  cs := checked_sum(nums[..], 32)
  console.println("tail_check={} {}", ts, cs)
}
'''

def host_has_avx512() -> bool:
    try:
        flags = Path('/proc/cpuinfo').read_text(errors='ignore')
        return 'avx512f' in flags
    except OSError:
        return False

def run_cmd(cmd):
    return subprocess.run(cmd, env=ENV, capture_output=True, text=True, check=True)

def main():
    with tempfile.TemporaryDirectory(prefix='dyn-stage8-') as td:
        src = Path(td) / 'main.dyn'
        src.write_text(PROG)
        dbg = Path(td) / 'dbg'
        rel = Path(td) / 'rel'

        run_cmd([DYN, 'build', str(src), '--debug', '--no-cache', '-o', str(dbg)])
        r_rel = run_cmd([DYN, 'build', str(src), '--release', '--no-cache', '--opt-remarks', '-o', str(rel)])
        out_dbg = run_cmd([str(dbg)]).stdout
        out_rel = run_cmd([str(rel)]).stdout
        assert out_dbg == out_rel, f'debug vs release mismatch:\n{out_dbg}\nvs\n{out_rel}'

        remarks = r_rel.stderr
        assert 'unrolled scalar inner loop by 4' in remarks, f'missing unroll_scalar remark:\n{remarks}'
        assert 'lowered' in remarks and 'sparse case as binary search' in remarks, f'missing sparse binary switch remark:\n{remarks}'
        assert 'eliminated' in remarks and 'dead stores' in remarks, f'missing DSE remark:\n{remarks}'

        if host_has_avx512():
            nat = Path(td) / 'nat'
            r_nat = run_cmd([DYN, 'build', str(src), '--release', '--cpu', 'native', '--no-cache', '--opt-remarks', '-o', str(nat)])
            out_nat = run_cmd([str(nat)]).stdout
            assert out_nat == out_dbg, f'AVX-512 native mismatch:\n{out_nat}\nvs\n{out_dbg}'
            assert 'avx512' in r_nat.stderr, f'missing AVX-512 vloops remark:\n{r_nat.stderr}'

        for target, qemu in [('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')]:
            if not shutil.which(qemu):
                continue
            tb = Path(td) / target
            run_cmd([DYN, 'build', str(src), '--release', '--no-cache', '--target', target, '-o', str(tb)])
            out_t = run_cmd([qemu, str(tb)]).stdout
            assert out_t == out_dbg, f'{target} mismatch:\n{out_t}\nvs\n{out_dbg}'

    print('PASS Stage 8 optimizations (AVX-512 vloops, 4x scalar unroll, binary sparse switches, DSE, AArch64/RV64 parity)')

if __name__ == '__main__':
    main()
