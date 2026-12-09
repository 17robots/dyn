#!/usr/bin/env python3
"""Verify register-resident first-class SIMD promotion (SC_V128 / SC_V256),
hoisted vzeroupper, multi-slot vector spilling and call-saves, and aligned
strided bounds-check elimination + coalescing."""

import os
import platform
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

# Overflow checks are on by default. This test is about the code the optimizer
# and backend emit for arithmetic that may wrap, so its builds pass
# --no-check-overflow and keep testing what they tested before the default
# changed.
ROOT = Path(__file__).resolve().parent.parent
DYN = Path(os.environ.get("DYN", str(ROOT / "build" / "dyn-release"))).resolve()
if not DYN.exists():
    DYN = ROOT / "build" / "dyn"
ENV = {**os.environ, "DYN_SDK": str(ROOT)}

SOURCE = r'''use "core/simd"
use "std/console"
use "std/process"
use "heap/mem"

fn sink(x: f32) f32 {
  return x + 1.0
}

fn dot_v4(a: []const f32x4, b: []const f32x4, n: usize) f32 {
  if a.len < n || b.len < n { return 0.0 }
  acc: f32x4 = [0.0, 0.0, 0.0, 0.0]
  for j in 0..n {
    acc += a[j] * b[j]
  }
  return (acc[0] + acc[1]) + (acc[2] + acc[3])
}

fn dot_unaligned_v4(a: []const f32, b: []const f32) f32 {
  acc: f32x4 = [0.0, 0.0, 0.0, 0.0]
  n := a.len
  if b.len < n { n = b.len }
  j: usize = 0
  for j + 4 <= n {
    va := simd.load_f32x4(a[j..])
    vb := simd.load_f32x4(b[j..])
    acc = acc + va * vb
    j += 4
  }
  return (acc[0] + acc[1]) + (acc[2] + acc[3])
}

fn dot_v8(a: []const f32x8, b: []const f32x8, n: usize) f32 {
  if a.len < n || b.len < n { return 0.0 }
  acc: f32x8
  for j in 0..n {
    acc += a[j] * b[j]
  }
  return ((acc[0] + acc[1]) + (acc[2] + acc[3])) + ((acc[4] + acc[5]) + (acc[6] + acc[7]))
}

// Exercises SC_V128 and SC_V256 live across calls AND spilling (>13 live vectors).
fn spill_and_call_v4(x: f32x4, y: f32x4) f32 {
  v0 := x + y
  v1 := v0 + x
  v2 := v1 + y
  v3 := v2 + x
  v4 := v3 + y
  v5 := v4 + x
  v6 := v5 + y
  v7 := v6 + x
  v8 := v7 + y
  v9 := v8 + x
  v10 := v9 + y
  v11 := v10 + x
  v12 := v11 + y
  v13 := v12 + x
  v14 := v13 + y
  v15 := v14 + x
  f: fn(f32) f32 = sink
  k := f(v0[0])
  s := v0 + v1 + v2 + v3 + v4 + v5 + v6 + v7 + v8 + v9 + v10 + v11 + v12 + v13 + v14 + v15
  return s[0] + s[1] + s[2] + s[3] + k
}

fn spill_and_call_v8(x: f32x8, y: f32x8) f32 {
  v0 := x + y
  v1 := v0 + x
  v2 := v1 + y
  v3 := v2 + x
  v4 := v3 + y
  v5 := v4 + x
  v6 := v5 + y
  v7 := v6 + x
  v8 := v7 + y
  v9 := v8 + x
  v10 := v9 + y
  v11 := v10 + x
  v12 := v11 + y
  v13 := v12 + x
  v14 := v13 + y
  v15 := v14 + x
  f: fn(f32) f32 = sink
  k := f(v0[0])
  s := v0 + v1 + v2 + v3 + v4 + v5 + v6 + v7 + v8 + v9 + v10 + v11 + v12 + v13 + v14 + v15
  return s[0] + s[1] + s[2] + s[3] + s[4] + s[5] + s[6] + s[7] + k
}

fn strided_dot(w: []const f32, x: []const f32, row_idx: usize, n: usize) f32 {
  row := w[row_idx * n..row_idx * n + n]
  s0: f32 = 0.0
  s1: f32 = 0.0
  s2: f32 = 0.0
  s3: f32 = 0.0
  j: usize = 0
  limit := n & ~#cast(usize, 3)
  for j < limit {
    s0 += row[j] * x[j]
    s1 += row[j + 1] * x[j + 1]
    s2 += row[j + 2] * x[j + 2]
    s3 += row[j + 3] * x[j + 3]
    j += 4
  }
  val := (s0 + s1) + (s2 + s3)
  for j < n {
    val += row[j] * x[j]
    j += 1
  }
  return val
}

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

fn main() {
  arena := mem.arena_alloc(mem.MiB)
  a4 := mem.push_array<f32x4>(arena, 16)
  b4 := mem.push_array<f32x4>(arena, 16)
  for i in 0..16 {
    a4[i] = [1.0, 2.0, 3.0, 4.0]
    b4[i] = [2.0, 3.0, 4.0, 5.0]
  }
  f4: fn([]const f32x4, []const f32x4, usize) f32 = dot_v4
  check(f4(a4, b4, 16) == 640.0, "dot_v4")

  a8 := mem.push_array<f32x8>(arena, 8)
  b8 := mem.push_array<f32x8>(arena, 8)
  for i in 0..8 {
    a8[i] = [1.0, 2.0, 3.0, 4.0, 1.0, 2.0, 3.0, 4.0]
    b8[i] = [2.0, 3.0, 4.0, 5.0, 2.0, 3.0, 4.0, 5.0]
  }
  f8: fn([]const f32x8, []const f32x8, usize) f32 = dot_v8
  check(f8(a8, b8, 8) == 640.0, "dot_v8")

  fs4: fn(f32x4, f32x4) f32 = spill_and_call_v4
  // x=[1,1,1,1], y=[2,2,2,2]: v0=3, v1=4, v2=6, v3=7, v4=9, v5=10, ..., v15=25 -> lane sum = 224 -> 4*224 + 4 = 900
  check(fs4([1.0, 1.0, 1.0, 1.0], [2.0, 2.0, 2.0, 2.0]) == 900.0, "spill_and_call_v4")

  fs8: fn(f32x8, f32x8) f32 = spill_and_call_v8
  check(fs8([1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0], [2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0]) == 1796.0, "spill_and_call_v8")

  w := mem.push_array<f32>(arena, 26)
  x := mem.push_array<f32>(arena, 13)
  for i in 0..26 { w[i] = 2.0 }
  for i in 0..13 { x[i] = 3.0 }
  sd: fn([]const f32, []const f32, usize, usize) f32 = strided_dot
  check(sd(w, x, 1, 13) == 78.0, "strided_dot")

  // Unaligned slice SIMD load/store (offset by 1 f32 = 4 bytes, not 16-byte aligned).
  ua: [9]f32 = [99.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0]
  ub: [9]f32 = [99.0, 2.0, 3.0, 4.0, 5.0, 1.0, 1.0, 1.0, 1.0]
  fu: fn([]const f32, []const f32) f32 = dot_unaligned_v4
  check(fu(ua[1..], ub[1..]) == 66.0, "dot_unaligned_v4")
  dst_u: [5]f32
  simd.store_f32x4(dst_u[1..], simd.load_f32x4(ua[1..]) + [10.0, 10.0, 10.0, 10.0])
  check(dst_u[1] == 11.0 && dst_u[2] == 12.0 && dst_u[3] == 13.0 && dst_u[4] == 14.0, "store_f32x4")

  args := process.arguments(arena) catch { return }
  if args.len >= 2 && args[1].len > 0 && args[1][0] == 'o' {
    short_x := mem.push_array<f32>(arena, 6)
    _ = sd(w, short_x, 0, 12)
  }
  console.println("ok")
}
'''


def disasm_fn(binary: Path, name: str) -> str:
    out = subprocess.run(["objdump", "-d", "--no-show-raw-insn", str(binary)],
                         capture_output=True, text=True, check=True).stdout
    m = re.search(rf"<{name}>:\n(.*?)(?:\n\n|\Z)", out, re.S)
    assert m, f"missing function {name}"
    return m.group(1)


def count_index_checks(body: str) -> int:
    lines = body.splitlines()
    stubs = set()
    for at, line in enumerate(lines):
        if re.search(r"mov\s+\$0x7[0-9a-f]{6},%esi", line):
            start = at - 1
            while start > 0 and re.search(r"push\s+%rbp$|mov\s+%rsp,%rbp$", lines[start - 1]):
                start -= 1
            stubs.add(lines[start].split(":")[0].strip())
    return sum(1 for line in lines for stub in stubs if re.search(rf"\bj\w+\s+{stub}\b", line))


with tempfile.TemporaryDirectory(prefix="dyn-simd-promote-") as td:
    td = Path(td)
    src = td / "main.dyn"
    src.write_text(SOURCE)

    for label, flags in [
        ("debug", []),
        ("release", ["--release"]),
        ("native", ["--release", "--cpu", "native"]),
    ]:
        exe = td / label
        subprocess.run([DYN, "build", "--no-check-overflow", "--no-cache", "--quiet", *flags, str(src), "--output", str(exe)],
                       env=ENV, check=True)
        r = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
        assert r.stdout.strip() == "ok", (label, r.stdout, r.stderr)
        oob = subprocess.run([str(exe), "oob"], capture_output=True, text=True)
        assert oob.returncode != 0, (label, "expected OOB trap")

    host_x64 = platform.system() == "Linux" and platform.machine() in ("x86_64", "AMD64")
    if host_x64 and shutil.which("objdump"):
        # Verify dot_v4 keeps accumulator in XMM register (no %rbp vector spill in loop).
        body_v4 = disasm_fn(td / "release", "dot_v4")
        assert "mulps" in body_v4 and "addps" in body_v4, body_v4
        # Extract inner loop between mulps and backward jb.
        m4 = re.search(r"(movups.*?mulps.*?addps.*?\bjb\b)", body_v4, re.S)
        assert m4, body_v4
        assert "%rbp" not in m4.group(1), f"unexpected stack spill in dot_v4 loop:\n{m4.group(1)}"

        # Verify strided_dot eliminates all 4 row checks and coalesces x checks to <=2 total (1 in unrolled + 1 in tail).
        body_sd = disasm_fn(td / "release", "strided_dot")
        checks = count_index_checks(body_sd)
        assert checks <= 2, f"expected <=2 index checks in strided_dot, got {checks}:\n{body_sd}"

        # Verify dot_v8 uses AVX2 register ops and hoisted vzeroupper when host supports AVX2.
        cpuinfo = Path("/proc/cpuinfo").read_text() if Path("/proc/cpuinfo").exists() else ""
        if re.search(r"\bavx2\b", cpuinfo):
            body_v8 = disasm_fn(td / "native", "dot_v8")
            assert "vmulps" in body_v8 and "vaddps" in body_v8, body_v8
            m8 = re.search(r"(vmovups.*?vmulps.*?vaddps.*?\bjb\b)", body_v8, re.S)
            assert m8, body_v8
            assert "vzeroupper" not in m8.group(1), f"vzeroupper inside dot_v8 loop:\n{m8.group(1)}"
            assert "%rbp" not in m8.group(1), f"unexpected stack spill in dot_v8 loop:\n{m8.group(1)}"
            assert body_v8.count("vzeroupper") >= 1, body_v8

    # Verify AArch64 NEON register promotion (SC_V128) + unaligned ldr q when qemu-aarch64 / llvm-objdump exist.
    a64_exe = td / "a64_release"
    subprocess.run([DYN, "build", "--no-check-overflow", "--no-cache", "--quiet", "--release", "--target", "aarch64-linux",
                    str(src), "--output", str(a64_exe)], env=ENV, check=True)
    if shutil.which("qemu-aarch64"):
        r_a64 = subprocess.run(["qemu-aarch64", str(a64_exe)], capture_output=True, text=True, check=True)
        assert r_a64.stdout.strip() == "ok", (r_a64.stdout, r_a64.stderr)
    if shutil.which("llvm-objdump"):
        dis_a64 = subprocess.run(["llvm-objdump", "-d", "--disassemble-symbols=dot_v4", str(a64_exe)],
                                 capture_output=True, text=True, check=True).stdout
        assert "fmul" in dis_a64 and "fadd" in dis_a64 and "eor" in dis_a64, dis_a64
        assert "str\tq" not in dis_a64, f"unexpected vector stack store in AArch64 dot_v4:\n{dis_a64}"

    # Verify aarch64-macos --release does NOT leave a stray *.dynnative.o beside the output.
    mac_exe = td / "mac_release"
    subprocess.run([DYN, "build", "--no-check-overflow", "--no-cache", "--quiet", "--release", "--target", "aarch64-macos",
                    str(src), "--output", str(mac_exe)], env=ENV, check=True)
    assert not (td / "mac_release.dynnative.o").exists(), "release aarch64-macos left .dynnative.o"

print("PASS ssa-simd-promote: register-resident x86-64/AArch64 SIMD, unaligned load/store, hoisted vzeroupper, spills/calls, aligned strided bounds")
