#!/usr/bin/env python3
"""End-to-end tests for const generics (<T, const N: usize>) and the
stack-backed containers SmallVec<T, N>, BitSet<N>, and FixedRing<T, N>."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = r'''
use "core/container/small_vec"
use "core/container/bitset"
use "core/container/fixed_ring"
use "core/panic"
use "std/console"

const DefaultCap: usize = 8

struct Matrix<T, const R: usize, const C: usize> {
  data: [R * C]T,
}

struct DefaultBuf<T, const N: usize = 16> {
  data: [N]T,
}

struct NestedWrap<T, const N: usize> {
  inner: small_vec.SmallVec<T, N>,
}

// Array-length inference from [N]f32 + #for i in 0..N
fn dot<const N: usize>(a, b: [N]f32) f32 {
  acc: f32 = 0.0
  #for i in 0..N {
    acc += a[i] * b[i]
  }
  return acc
}

// Explicit const param + bool const param + #if specialization
fn scale_or_negate<const FACTOR: i32, const NEGATE: bool>(x: i32) i32 {
  #if NEGATE {
    return -(x * FACTOR)
  } else {
    return x * FACTOR
  }
}

// Explicit local [N]T array inside const-generic function
fn fill_array<T, const N: usize>(v: T) [N]T {
  out: [N]T
  for i in 0..N {
    out[i] = v
  }
  return out
}

fn mat_sum<const R: usize, const C: usize>(m: *const Matrix<i32, R, C>) i32 {
  total: i32 = 0
  for i in 0..m.data.len {
    total += m.data[i]
  }
  return total
}

fn main() {
  // 1. SmallVec<T, N> with automatic T and N inference
  sv: small_vec.SmallVec<i32, 4>
  panic.assert(small_vec.capacity(&sv) == 4 && small_vec.is_empty(&sv), "sv init")
  small_vec.push(&sv, 10) catch { #panic("push 1") }
  small_vec.push(&sv, 20) catch { #panic("push 2") }
  small_vec.push(&sv, 30) catch { #panic("push 3") }
  small_vec.push(&sv, 40) catch { #panic("push 4") }
  panic.assert(small_vec.is_full(&sv), "sv full")
  full_err := false
  small_vec.push(&sv, 50) catch { full_err = true }
  panic.assert(full_err, "sv overflow")
  small_vec.swap_delete(&sv, 1) catch { #panic("swap_delete") }
  panic.assert(sv.len == 3 && sv.data[1] == 40, "sv swap_delete")
  popped := small_vec.pop(&sv) catch { #panic("pop") }
  panic.assert(popped == 30 && sv.len == 2, "sv pop")

  // 2. BitSet<N> with arithmetic extent [(N + 63) / 64]u64 + hardware #popcnt/#ctz
  bs: bitset.BitSet<200>
  panic.assert(bs.words.len == 4, "bitset 200 -> 4 u64 words")
  panic.assert(bitset.is_empty(&bs), "bs empty")
  bitset.set(&bs, 3)
  bitset.set(&bs, 64)
  bitset.set(&bs, 199)
  panic.assert(bitset.count(&bs) == 3, "bs count")
  panic.assert(bitset.test(&bs, 64) && !bitset.test(&bs, 65), "bs test")
  b0 := bitset.first_set(&bs) catch { #panic("first_set") }
  b1 := bitset.next_set(&bs, b0 + 1) catch { #panic("next_set 1") }
  b2 := bitset.next_set(&bs, b1 + 1) catch { #panic("next_set 2") }
  panic.assert(b0 == 3 && b1 == 64 && b2 == 199, "bs iter")
  req: bitset.BitSet<200>
  bitset.set(&req, 3)
  bitset.set(&req, 199)
  panic.assert(bitset.contains_all(&bs, &req), "bs contains_all")

  // 3. FixedRing<T, N> with constant identifier arg & overwrite mode
  ring: fixed_ring.FixedRing<i32, DefaultCap>
  for i in 0..4 {
    fixed_ring.push(&ring, #cast(i32, i * 10)) catch { #panic("ring push") }
  }
  r0 := fixed_ring.pop(&ring) catch { #panic("ring pop") }
  panic.assert(r0 == 0 && ring.len == 3, "ring fifo")
  r3: fixed_ring.FixedRing<i32, 3>
  fixed_ring.push_overwrite(&r3, 1)
  fixed_ring.push_overwrite(&r3, 2)
  fixed_ring.push_overwrite(&r3, 3)
  fixed_ring.push_overwrite(&r3, 4) // overwrites 1
  p0 := fixed_ring.pop(&r3) catch { #panic("r3 pop") }
  panic.assert(p0 == 2, "ring overwrite")

  // 4. Multi-const arithmetic extent Matrix<T, R, C> & defaults & nested >>
  mat := Matrix<i32, 2, 3>{ data: [1, 2, 3, 4, 5, 6] }
  panic.assert(mat.data.len == 6 && mat_sum(&mat) == 21, "matrix 2x3")

  dbuf: DefaultBuf<u8>
  panic.assert(dbuf.data.len == 16, "default const param")

  nested: NestedWrap<small_vec.SmallVec<u8, 4>, 2>
  panic.assert(nested.inner.data.len == 2 && nested.inner.data[0].data.len == 4, "nested >>")

  // 5. Array length inference + #for + bool const param + explicit const args
  va: [4]f32 = [1.0, 2.0, 3.0, 4.0]
  vb: [4]f32 = [5.0, 6.0, 7.0, 8.0]
  panic.assert(dot(va, vb) == 70.0, "dot inferred N=4")

  panic.assert(scale_or_negate<3, false>(7) == 21, "const bool false")
  panic.assert(scale_or_negate<3, true>(7) == -21, "const bool true")

  arr := fill_array<i32, 5>(9)
  panic.assert(arr.len == 5 && arr[0] == 9 && arr[4] == 9, "fill_array")

  // Verify ordinary comparisons still parse cleanly alongside const generics
  x := 3
  y := 5
  panic.assert(x < 4 && y > 4 && (x < y), "comparisons intact")

  console.println("const generics ok")
}
'''

BAD_MISMATCH = r'''
fn dot<const N: usize>(a, b: [N]f32) f32 {
  return a[0] + b[0]
}
fn main() {
  a: [3]f32 = [1.0, 2.0, 3.0]
  b: [4]f32 = [1.0, 2.0, 3.0, 4.0]
  _ = dot(a, b)
}
'''

BAD_TYPE_AS_CONST = r'''
struct Buf<const N: usize> { data: [N]u8 }
fn main() {
  b: Buf<i32>
  _ = b
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-const-generics-') as d:
        proj = pathlib.Path(d) / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        for mode in ('--debug', '--release'):
            out = pathlib.Path(d) / f'prog{mode}'
            subprocess.run(
                [DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                env=ENV, check=True,
            )
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'const generics ok' in res.stdout, res.stdout

        # Negative tests
        for name, bad_code in (('mismatch', BAD_MISMATCH), ('type_as_const', BAD_TYPE_AS_CONST)):
            bdir = pathlib.Path(d) / name
            bdir.mkdir()
            (bdir / 'main.dyn').write_text(bad_code)
            r = subprocess.run([DYN, 'check', str(bdir)], env=ENV, capture_output=True, text=True)
            assert r.returncode != 0, f'expected failure for {name}'

    print('PASS const generics (<T, const N: usize>) + SmallVec, BitSet, FixedRing (debug/release)')


if __name__ == '__main__':
    main()
