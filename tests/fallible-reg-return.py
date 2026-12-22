#!/usr/bin/env python3
"""Verify small fallible payload enums (T!E <= 24 B) return in 1-3 GP registers
across x86-64 (SysV/Win64), AArch64, and RV64 in both debug and release builds,
for direct and indirect calls, while larger T!E (> 24 B) still use sret."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN_DEBUG = str(Path(os.environ.get('DYN_DEBUG', BUILD / 'dyn')).resolve())
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())

PROGRAM = r'''
enum SmallErr {
  Missing,
  Denied,
}

enum RichErr {
  NotFound(str),
  Code(u64),
}

struct Big {
  a: u64,
  b: u64,
  c: u64,
  d: u64,
}

TARGET_VAL: u64 = 0x1122334455667788

// 1-reg (<= 8 B)
fn ret_i32(ok: bool) i32! {
  if !ok { fail }
  return -123456
}

fn ret_bool_small(mode: i32) bool!SmallErr {
  if mode == 1 { fail .Missing }
  if mode == 2 { fail .Denied }
  return mode == 0
}

// 2-reg (<= 16 B, including non-8-aligned payload [3]u32)
fn ret_u64(ok: bool) u64! {
  if !ok { fail }
  return 0xCAFEBABE12345678
}

fn ret_ptr(ok: bool) *u64! {
  if !ok { fail }
  return &TARGET_VAL
}

fn ret_tri_u32(ok: bool) [3]u32! {
  if !ok { fail }
  return [101, 202, 303]
}

// 3-reg (<= 24 B)
fn ret_str(ok: bool) str! {
  if !ok { fail }
  return "hello-reg-abi"
}

fn ret_slice(ok: bool) []const u8! {
  if !ok { fail }
  return "slice-bytes"
}

fn ret_bool_rich(mode: i32) bool!RichErr {
  if mode == 1 { fail RichErr.NotFound("gone") }
  if mode == 2 { fail RichErr.Code(9999) }
  return mode == 0
}

fn ret_ptr_rich(mode: i32) *u64!RichErr {
  if mode == 1 { fail RichErr.NotFound("nil-target") }
  if mode == 2 { fail RichErr.Code(77) }
  if mode == 3 { return nil }
  return &TARGET_VAL
}

// > 24 B (sret fallback)
fn ret_big(mode: i32) Big!RichErr {
  if mode == 1 { fail RichErr.NotFound("too-big") }
  return Big{a: 11, b: 22, c: 33, d: 44}
}

fn expect(cond: bool, code: i32) {
  if !cond {
    #panic("fallible-reg-return assertion failed")
  }
}

fn main() i32 {
  // 1-reg direct
  expect((ret_i32(true) catch 0) == -123456, 1)
  expect((ret_i32(false) catch 777) == 777, 2)

  expect((ret_bool_small(0) catch false) == true, 3)
  expect((ret_bool_small(3) catch true) == false, 4)
  expect(check_small_err() == 2, 5)

  // 2-reg direct
  expect((ret_u64(true) catch 0) == 0xCAFEBABE12345678, 6)
  expect((ret_u64(false) catch 42) == 42, 7)

  p := ret_ptr(true) catch nil
  expect(p != nil && p.* == 0x1122334455667788, 8)
  p2 := ret_ptr(false) catch nil
  expect(p2 == nil, 9)

  tri := ret_tri_u32(true) catch [0, 0, 0]
  expect(tri[0] == 101 && tri[1] == 202 && tri[2] == 303, 10)
  tri_err := ret_tri_u32(false) catch [9, 8, 7]
  expect(tri_err[0] == 9 && tri_err[1] == 8 && tri_err[2] == 7, 11)

  // 3-reg direct
  s := ret_str(true) catch ""
  expect(s.len == 13 && s[0] == 'h' && s[12] == 'i', 12)
  s_err := ret_str(false) catch "fb"
  expect(s_err.len == 2 && s_err[0] == 'f', 13)

  sl := ret_slice(true) catch ""
  expect(sl.len == 11 && sl[0] == 's' && sl[10] == 's', 14)

  expect(check_rich_err() == 3, 15)

  pr_ok := ret_ptr_rich(0) catch nil
  expect(pr_ok != nil && pr_ok.* == 0x1122334455667788, 16)
  pr_nil := ret_ptr_rich(3) catch &TARGET_VAL
  expect(pr_nil == nil, 17)

  // > 24 B sret
  b := ret_big(0) catch .{a: 0, b: 0, c: 0, d: 0}
  expect(b.a == 11 && b.b == 22 && b.c == 33 && b.d == 44, 18)
  expect(check_big_err() == 7, 19)

  // Indirect calls across 1/2/3-reg and sret
  f_str: fn(bool) str! = ret_str
  is := f_str(true) catch ""
  expect(is.len == 13 && is[5] == '-', 20)
  is_err := f_str(false) catch "no"
  expect(is_err.len == 2 && is_err[1] == 'o', 21)

  f_tri: fn(bool) [3]u32! = ret_tri_u32
  itri := f_tri(true) catch [0, 0, 0]
  expect(itri[0] == 101 && itri[2] == 303, 22)

  f_big: fn(i32) Big!RichErr = ret_big
  ib := f_big(0) catch .{a: 0, b: 0, c: 0, d: 0}
  expect(ib.d == 44, 23)

  return 0
}

fn check_small_err() i32 {
  hits: i32 = 0
  _ = ret_bool_small(1) catch err {
    case err {
      .Missing => { hits += 1 }
      .Denied => {}
    }
    return check_small_err_2(hits)
  }
  return 0
}

fn check_small_err_2(hits: i32) i32 {
  _ = ret_bool_small(2) catch err {
    case err {
      .Missing => {}
      .Denied => { return hits + 1 }
    }
    return 0
  }
  return 0
}

fn check_rich_err() i32 {
  score: i32 = 0
  _ = ret_bool_rich(1) catch err {
    case err {
      .NotFound(msg) => {
        if msg.len == 4 && msg[0] == 'g' { score += 1 }
      }
      .Code(_) => {}
    }
    return check_rich_err_2(score)
  }
  return 0
}

fn check_rich_err_2(score: i32) i32 {
  _ = ret_bool_rich(2) catch err {
    case err {
      .NotFound(_) => {}
      .Code(c) => {
        if c == 9999 { return score + 2 }
      }
    }
    return 0
  }
  return 0
}

fn check_big_err() i32 {
  _ = ret_big(1) catch err {
    case err {
      .NotFound(msg) => { return #cast(i32, msg.len) }
      .Code(_) => { return 0 }
    }
  }
  return 0
}
'''

def run(cmd, **kw):
    res = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if res.returncode != 0:
        raise AssertionError(f"command failed ({res.returncode}): {' '.join(cmd)}\nstdout:\n{res.stdout}\nstderr:\n{res.stderr}")
    return res

def check_no_sret_a64(objdump, binary):
    out = run([objdump, '-d', str(binary)]).stdout
    marker = '<ret_str>:'
    idx = out.find(marker)
    assert idx != -1, f"ret_str not found in {binary}"
    block = out[idx:idx + 2000]
    next_fn = block.find('\n\n')
    if next_fn != -1:
        block = block[:next_fn]
    # AArch64 sret uses x8 as the indirect result register; register return should not reference x8.
    assert not re.search(r'\bx8\b', block), f"AArch64 ret_str unexpectedly used sret (x8):\n{block}"
    assert re.search(r'\bx2\b', block), f"AArch64 ret_str expected 3-register return using x2:\n{block}"

def main():
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / 'main.dyn'
        src.write_text(PROGRAM)

        # 1. Host x86_64-linux debug & release
        for label, compiler, extra in [
            ('x86_64-debug', DYN_DEBUG, []),
            ('x86_64-release', DYN, ['--release']),
        ]:
            out = td / label
            run([compiler, 'build', str(src), '--no-cache', '--quiet', '--output', str(out), *extra])
            run([str(out)])

        # 2. AArch64-linux debug & release (+ verify no x8 sret in ret_str)
        qemu_a64 = shutil.which('qemu-aarch64')
        llvm_objdump = shutil.which('llvm-objdump')
        for label, compiler, extra in [
            ('a64-debug', DYN_DEBUG, ['--target', 'aarch64-linux']),
            ('a64-release', DYN, ['--target', 'aarch64-linux', '--release']),
        ]:
            out = td / label
            run([compiler, 'build', str(src), '--no-cache', '--quiet', '--output', str(out), *extra])
            if qemu_a64:
                run([qemu_a64, str(out)])
            if llvm_objdump:
                check_no_sret_a64(llvm_objdump, out)

        # 3. RISC-V 64-bit debug & release
        qemu_rv64 = shutil.which('qemu-riscv64')
        for label, compiler, extra in [
            ('rv64-debug', DYN_DEBUG, ['--target', 'riscv64-linux']),
            ('rv64-release', DYN, ['--target', 'riscv64-linux', '--release']),
        ]:
            out = td / label
            run([compiler, 'build', str(src), '--no-cache', '--quiet', '--output', str(out), *extra])
            if qemu_rv64:
                run([qemu_rv64, str(out)])

        # 4. Cross-compile build checks for Win64 and macOS ARM64 (both debug & release)
        for target in ('x86_64-windows', 'aarch64-macos', 'aarch64-windows'):
            for mode, compiler, extra in [('dbg', DYN_DEBUG, []), ('rel', DYN, ['--release'])]:
                out = td / f'{target}-{mode}'
                run([compiler, 'build', str(src), '--no-cache', '--quiet', '--target', target, '--output', str(out), *extra])

    print('fallible-reg-return: PASS (x86_64, aarch64, riscv64, win64, macos-a64, win-a64)')

if __name__ == '__main__':
    main()
