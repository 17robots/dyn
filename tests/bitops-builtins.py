#!/usr/bin/env python3
"""Tests hardware bit-scan / bit-count builtins (#clz, #ctz, #popcnt) and
core/math wrappers across debug, release, --cpu native, --emit-c, AArch64, and WASM."""
import os
import pathlib
import shutil
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = r'''
use "core/math"
use "core/panic"
use "std/console"

fn check_u8(x: u8, exp_clz: u32, exp_ctz: u32, exp_pop: u32) {
  panic.assert(#clz(x) == exp_clz, "u8 clz")
  panic.assert(#ctz(x) == exp_ctz, "u8 ctz")
  panic.assert(#popcnt(x) == exp_pop, "u8 popcnt")
  panic.assert(math.leading_zeros(x) == exp_clz, "math u8 clz")
  panic.assert(math.trailing_zeros(x) == exp_ctz, "math u8 ctz")
  panic.assert(math.count_ones(x) == exp_pop, "math u8 popcnt")
}

fn check_i8(x: i8, exp_clz: u32, exp_ctz: u32, exp_pop: u32) {
  panic.assert(#clz(x) == exp_clz, "i8 clz")
  panic.assert(#ctz(x) == exp_ctz, "i8 ctz")
  panic.assert(#popcnt(x) == exp_pop, "i8 popcnt")
}

fn check_u16(x: u16, exp_clz: u32, exp_ctz: u32, exp_pop: u32) {
  panic.assert(#clz(x) == exp_clz, "u16 clz")
  panic.assert(#ctz(x) == exp_ctz, "u16 ctz")
  panic.assert(#popcnt(x) == exp_pop, "u16 popcnt")
}

fn check_u32(x: u32, exp_clz: u32, exp_ctz: u32, exp_pop: u32) {
  panic.assert(#clz(x) == exp_clz, "u32 clz")
  panic.assert(#ctz(x) == exp_ctz, "u32 ctz")
  panic.assert(#popcnt(x) == exp_pop, "u32 popcnt")
}

fn check_i32(x: i32, exp_clz: u32, exp_ctz: u32, exp_pop: u32) {
  panic.assert(#clz(x) == exp_clz, "i32 clz")
  panic.assert(#ctz(x) == exp_ctz, "i32 ctz")
  panic.assert(#popcnt(x) == exp_pop, "i32 popcnt")
}

fn check_u64(x: u64, exp_clz: u32, exp_ctz: u32, exp_pop: u32) {
  panic.assert(#clz(x) == exp_clz, "u64 clz")
  panic.assert(#ctz(x) == exp_ctz, "u64 ctz")
  panic.assert(#popcnt(x) == exp_pop, "u64 popcnt")
}

fn check_i64(x: i64, exp_clz: u32, exp_ctz: u32, exp_pop: u32) {
  panic.assert(#clz(x) == exp_clz, "i64 clz")
  panic.assert(#ctz(x) == exp_ctz, "i64 ctz")
  panic.assert(#popcnt(x) == exp_pop, "i64 popcnt")
}

fn sum_set_bits(mask_in: u64) u32 {
  mask := mask_in
  acc: u32 = 0
  for mask != 0 {
    bit := #ctz(mask)
    acc += bit
    mask &= mask - 1
  }
  return acc
}

fn main() {
  // Constant-folded cases
  panic.assert(#clz(#cast(u32, 0)) == 32, "const clz 0")
  panic.assert(#ctz(#cast(u32, 0)) == 32, "const ctz 0")
  panic.assert(#popcnt(#cast(u32, 0)) == 0, "const popcnt 0")
  panic.assert(#clz(#cast(u32, 16)) == 27, "const clz 16")
  panic.assert(#ctz(#cast(u32, 16)) == 4, "const ctz 16")
  panic.assert(#popcnt(#cast(u32, 0xaaaaaaaa)) == 16, "const popcnt alt")
  panic.assert(#clz(#cast(u64, 1) << 63) == 0, "const clz hi64")
  panic.assert(#ctz(#cast(u64, 1) << 63) == 63, "const ctz hi64")
  panic.assert(#popcnt(#cast(u64, 0xffffffffffffffff)) == 64, "const popcnt all64")

  // Runtime calls across all widths
  check_u8(0, 8, 8, 0)
  check_u8(1, 7, 0, 1)
  check_u8(0x80, 0, 7, 1)
  check_u8(0x55, 1, 0, 4)
  check_u8(0xff, 0, 0, 8)

  check_i8(0, 8, 8, 0)
  check_i8(-1, 0, 0, 8)
  check_i8(-128, 0, 7, 1)
  check_i8(12, 4, 2, 2)

  check_u16(0, 16, 16, 0)
  check_u16(1, 15, 0, 1)
  check_u16(0x8000, 0, 15, 1)
  check_u16(0x0f0f, 4, 0, 8)

  check_u32(0, 32, 32, 0)
  check_u32(1, 31, 0, 1)
  check_u32(0x80000000, 0, 31, 1)
  check_u32(0x00f00000, 8, 20, 4)

  check_i32(0, 32, 32, 0)
  check_i32(-1, 0, 0, 32)
  check_i32(0x00010000, 15, 16, 1)

  check_u64(0, 64, 64, 0)
  check_u64(1, 63, 0, 1)
  check_u64(#cast(u64, 1) << 63, 0, 63, 1)
  check_u64(0x0123456789abcdef, 7, 0, 32)

  check_i64(0, 64, 64, 0)
  check_i64(-1, 0, 0, 64)
  check_i64(0x0000010000000000, 23, 40, 1)

  // ECS / SIMD movemask bit-loop pattern
  mask: u64 = (#cast(u64, 1) << 2) | (#cast(u64, 1) << 7) | (#cast(u64, 1) << 41)
  panic.assert(sum_set_bits(mask) == 50, "sum_set_bits")
  panic.assert(#popcnt(mask) == 3, "mask popcnt")

  console.println("bitops ok")
}
'''

BAD_SRC = r'''
fn main() {
  _ = #clz(1.5)
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-bitops-') as d:
        proj = pathlib.Path(d) / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        for flags in (['--debug'], ['--release'], ['--release', '--cpu', 'native']):
            out = pathlib.Path(d) / ('prog_' + '_'.join(f.strip('-') for f in flags))
            subprocess.run(
                [DYN, 'build', str(proj), *flags, '--no-cache', '--quiet', '--output', str(out)],
                env=ENV, check=True,
            )
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'bitops ok' in res.stdout, res.stdout

        # --emit-c check
        out_c = pathlib.Path(d) / 'prog.c'
        subprocess.run(
            [DYN, 'build', str(proj), '--emit-c', '--no-cache', '--quiet', '--output', str(out_c)],
            env=ENV, check=True,
        )
        assert out_c.exists() and out_c.stat().st_size > 0

        # AArch64 cross-compile check
        out_a64 = pathlib.Path(d) / 'prog_a64'
        subprocess.run(
            [DYN, 'build', str(proj), '--release', '--target', 'aarch64-linux', '--no-cache', '--quiet', '--output', str(out_a64)],
            env=ENV, check=True,
        )
        assert out_a64.exists()

        # WASM cross-compile check (+ run if wasmtime available)
        out_wasm = pathlib.Path(d) / 'prog.wasm'
        subprocess.run(
            [DYN, 'build', str(proj), '--release', '--target', 'wasm32-wasi', '--no-cache', '--quiet', '--output', str(out_wasm)],
            env=ENV, check=True,
        )
        assert out_wasm.exists()
        if shutil.which('wasmtime'):
            res = subprocess.run(['wasmtime', str(out_wasm)], capture_output=True, text=True, check=True)
            assert 'bitops ok' in res.stdout, res.stdout

        # Negative test: float rejected cleanly
        bad = pathlib.Path(d) / 'bad'
        bad.mkdir()
        (bad / 'main.dyn').write_text(BAD_SRC)
        neg = subprocess.run([DYN, 'check', str(bad)], env=ENV, capture_output=True, text=True)
        assert neg.returncode != 0 and '#clz takes an integer' in (neg.stderr + neg.stdout), neg.stderr

    print('PASS #clz/#ctz/#popcnt hardware builtins across debug, release, native, emit-c, aarch64, wasm')


if __name__ == '__main__':
    main()
