#!/usr/bin/env python3
"""Regressions for checked integer auto-vectorization, invariant-step / <= scalar
unrolling, --strip ELF linking, and lean console/runtime binary sizing."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve()

VEC_SOURCE = r'''
use "std/console"
use "std/process"

fn sum_i32_to_i64(a: []const i32, init: i64) i64 {
  sum: i64 = init
  for i in 0..a.len {
    sum += #cast(i64, a[i])
  }
  return sum
}

fn sum_u32_to_u64(a: []const u32, init: u64) u64 {
  sum: u64 = init
  for i in 0..a.len {
    sum += #cast(u64, a[i])
  }
  return sum
}

fn add_i32(dst: []i32, a: []const i32, b: []const i32) {
  for i in 0..dst.len {
    dst[i] = a[i] + b[i]
  }
}

fn sub_i32(dst: []i32, a: []const i32, b: []const i32) {
  for i in 0..dst.len {
    dst[i] = a[i] - b[i]
  }
}

fn add_u32(dst: []u32, a: []const u32, b: []const u32) {
  for i in 0..dst.len {
    dst[i] = a[i] + b[i]
  }
}

fn sub_u32(dst: []u32, a: []const u32, b: []const u32) {
  for i in 0..dst.len {
    dst[i] = a[i] - b[i]
  }
}

fn add_i64(dst: []i64, a: []const i64, b: []const i64) {
  for i in 0..dst.len {
    dst[i] = a[i] + b[i]
  }
}

fn sub_i64(dst: []i64, a: []const i64, b: []const i64) {
  for i in 0..dst.len {
    dst[i] = a[i] - b[i]
  }
}

fn add_u64(dst: []u64, a: []const u64, b: []const u64) {
  for i in 0..dst.len {
    dst[i] = a[i] + b[i]
  }
}

fn sub_u64(dst: []u64, a: []const u64, b: []const u64) {
  for i in 0..dst.len {
    dst[i] = a[i] - b[i]
  }
}

fn strided_lt(a: []const u64, step: usize) u64 {
  acc: u64 = 0
  i: usize = 0
  for i < a.len {
    acc = #wrapping(acc ^ a[i])
    i += step
  }
  return acc
}

fn count_le(n: usize, step: usize) u64 {
  acc: u64 = 0
  i: usize = 0
  for i <= n {
    acc = #wrapping(acc * 31 + #cast(u64, i))
    i += step
  }
  return acc
}

fn main() {
  region {
    args := process.arguments() catch { #panic("args") }
    mode := ""
    if args.len > 1 { mode = args[1] }

    n: usize = 131
    ai32 := #alloc_many(i32, n)
    bi32 := #alloc_many(i32, n)
    di32 := #alloc_many(i32, n)
    au32 := #alloc_many(u32, n)
    bu32 := #alloc_many(u32, n)
    du32 := #alloc_many(u32, n)
    ai64 := #alloc_many(i64, n)
    bi64 := #alloc_many(i64, n)
    di64 := #alloc_many(i64, n)
    au64 := #alloc_many(u64, n)
    bu64 := #alloc_many(u64, n)
    du64 := #alloc_many(u64, n)

    for i in 0..n {
      ai32[i] = #cast(i32, i) - 50
      bi32[i] = #cast(i32, i * 3) - 100
      au32[i] = #cast(u32, i * 1000 + 500)
      bu32[i] = #cast(u32, i * 7 + 10)
      ai64[i] = #cast(i64, i) * 1000000000 - 50000000000
      bi64[i] = #cast(i64, i) * 300000000 - 10000000000
      au64[i] = #cast(u64, i) * 1000000000 + 500000
      bu64[i] = #cast(u64, i) * 7 + 10
    }

    if mode == "ovf_add_i32" {
      ai32[73] = 2147483647
      bi32[73] = 1
      add_i32(di32, ai32, bi32)
      return
    }
    if mode == "ovf_sub_i32" {
      ai32[73] = -2147483648
      bi32[73] = 1
      sub_i32(di32, ai32, bi32)
      return
    }
    if mode == "ovf_add_u32" {
      au32[73] = 4294967295
      bu32[73] = 1
      add_u32(du32, au32, bu32)
      return
    }
    if mode == "ovf_sub_u32" {
      au32[73] = 5
      bu32[73] = 6
      sub_u32(du32, au32, bu32)
      return
    }
    if mode == "ovf_add_i64" {
      ai64[73] = 9223372036854775807
      bi64[73] = 1
      add_i64(di64, ai64, bi64)
      return
    }
    if mode == "ovf_sub_i64" {
      ai64[73] = -9223372036854775807 - 1
      bi64[73] = 1
      sub_i64(di64, ai64, bi64)
      return
    }
    if mode == "ovf_add_u64" {
      au64[73] = 18446744073709551615
      bu64[73] = 1
      add_u64(du64, au64, bu64)
      return
    }
    if mode == "ovf_sub_u64" {
      au64[73] = 5
      bu64[73] = 6
      sub_u64(du64, au64, bu64)
      return
    }
    if mode == "ovf_sum_i32" {
      _ = sum_i32_to_i64(ai32, 9223372036854775800)
      return
    }
    if mode == "ovf_sum_u32" {
      _ = sum_u32_to_u64(au32, 18446744073709551610)
      return
    }

    ai32[17] = 2147483647
    bi32[17] = 0
    ai32[18] = -2147483648
    bi32[18] = 0
    au32[17] = 4294967295
    bu32[17] = 0
    ai64[17] = 9223372036854775807
    bi64[17] = 0
    au64[17] = 18446744073709551615
    bu64[17] = 0

    s1 := sum_i32_to_i64(ai32, -100)
    s2 := sum_u32_to_u64(au32, 42)
    add_i32(di32, ai32, bi32)
    sub_i32(di32, di32, bi32)
    for i in 0..n { if di32[i] != ai32[i] { #panic("i32 mismatch") } }

    add_u32(du32, au32, bu32)
    sub_u32(du32, du32, bu32)
    for i in 0..n { if du32[i] != au32[i] { #panic("u32 mismatch") } }

    add_i64(di64, ai64, bi64)
    sub_i64(di64, di64, bi64)
    for i in 0..n { if di64[i] != ai64[i] { #panic("i64 mismatch") } }

    add_u64(du64, au64, bu64)
    sub_u64(du64, du64, bu64)
    for i in 0..n { if du64[i] != au64[i] { #panic("u64 mismatch") } }

    u1 := strided_lt(au64, 3)
    u2 := count_le(130, 3)
    console.println("{} {} {} {}", s1, s2, u1, u2)
  }
}
'''

SMALL_SOURCE = r'''
use "std/console"

fn fib(n: i64) i64 {
  if n <= 1 { return n }
  return fib(n - 1) + fib(n - 2)
}

fn main() {
  console.println("{}", fib(10))
}
'''


def elf_sections(path: Path) -> dict[str, tuple[int, int]]:
    data = path.read_bytes()
    assert data[:4] == b'\x7fELF' and data[4] == 2
    e_shoff = struct.unpack_from('<Q', data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHH', data, 58)
    str_off, str_sz = struct.unpack_from('<QQ', data, e_shoff + e_shstrndx * e_shentsize + 24)
    shstr = data[str_off:str_off + str_sz]
    out = {}
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, sh_type = struct.unpack_from('<II', data, off)
        sh_size = struct.unpack_from('<Q', data, off + 32)[0]
        end = shstr.index(b'\0', sh_name)
        name = shstr[sh_name:end].decode('ascii', errors='replace')
        out[name] = (sh_type, sh_size)
    return out


def run(cmd, env=None, check=True):
    return subprocess.run(cmd, env=env, text=True, capture_output=True, check=check)


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-checked-vec-') as tmp:
        td = Path(tmp)
        vec_src = td / 'vec.dyn'
        vec_src.write_text(VEC_SOURCE)

        env = dict(os.environ)
        env['DYN_NO_INLINE'] = '1'
        env['DYN_VERIFY_SSA'] = '1'

        dbg = td / 'vec_dbg'
        sse = td / 'vec_sse'
        nat = td / 'vec_nat'
        run([str(DYN), 'build', str(vec_src), '--debug', '--no-cache', '--output', str(dbg), '--quiet'], env=env)
        r_sse = run([str(DYN), 'build', str(vec_src), '--release', '--opt-remarks', '--no-cache', '--output', str(sse), '--quiet'], env=env)
        r_nat = run([str(DYN), 'build', str(vec_src), '--release', '--cpu', 'native', '--opt-remarks', '--no-cache', '--output', str(nat), '--quiet'], env=env)

        expected_vec = ['sum_i32_to_i64', 'sum_u32_to_u64', 'add_i32', 'sub_i32', 'add_u32', 'sub_u32',
                        'add_i64', 'sub_i64', 'add_u64', 'sub_u64']
        for fn in expected_vec:
            assert f'remark: {fn}: vectorized ' in r_sse.stderr, f'SSE2 did not vectorize {fn}:\n{r_sse.stderr}'
            assert f'remark: {fn}: vectorized ' in r_nat.stderr, f'native did not vectorize {fn}:\n{r_nat.stderr}'
        for fn in ['strided_lt', 'count_le']:
            assert f'remark: {fn}: unrolled scalar inner loop by 4' in r_sse.stderr, f'did not unroll {fn}:\n{r_sse.stderr}'

        out_dbg = run([str(dbg)]).stdout.strip()
        assert run([str(sse)]).stdout.strip() == out_dbg
        assert run([str(nat)]).stdout.strip() == out_dbg

        modes = ['ovf_add_i32', 'ovf_sub_i32', 'ovf_add_u32', 'ovf_sub_u32',
                 'ovf_add_i64', 'ovf_sub_i64', 'ovf_add_u64', 'ovf_sub_u64',
                 'ovf_sum_i32', 'ovf_sum_u32']
        for binary in (sse, nat):
            for mode in modes:
                res = run([str(binary), mode], check=False)
                assert res.returncode != 0, f'{binary.name} {mode} failed to panic'

        # Verify --strip and lean console/runtime sizing (including build cache isolation).
        small_src = td / 'small.dyn'
        small_src.write_text(SMALL_SOURCE)
        plain_bin = td / 'small_plain'
        strip_bin = td / 'small_strip'
        cache_dir = td / 'cache'
        cenv = dict(os.environ)
        cenv['DYN_CACHE_DIR'] = str(cache_dir)
        run([str(DYN), 'build', str(small_src), '--release', '--output', str(plain_bin), '--quiet'], env=cenv)
        run([str(DYN), 'build', str(small_src), '--release', '--strip', '--output', str(strip_bin), '--quiet'], env=cenv)
        assert run([str(plain_bin)]).stdout.strip() == '55'
        assert run([str(strip_bin)]).stdout.strip() == '55'

        if sys.platform.startswith('linux'):
            s_plain = elf_sections(plain_bin)
            s_strip = elf_sections(strip_bin)
            assert '.symtab' in s_plain and '.strtab' in s_plain
            assert '.symtab' not in s_strip and '.strtab' not in s_strip
            assert strip_bin.stat().st_size < plain_bin.stat().st_size
            assert s_plain['.bss'][1] < 2048, f'expected .bss GC (<2 KiB), got {s_plain[".bss"][1]}'
            assert plain_bin.stat().st_size < 24576, f'expected lean unstripped binary (<24 KiB), got {plain_bin.stat().st_size}'
            assert strip_bin.stat().st_size < 20480, f'expected lean stripped binary (<20 KiB), got {strip_bin.stat().st_size}'


if __name__ == '__main__':
    main()
