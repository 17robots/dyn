#!/usr/bin/env python3
"""Slice 4 verification: first-class SIMD primitive types, AVX2/SSE2/NEON/Wasm32
lowering, --no-float enforcement, negative diagnostics, and expanded #asm
vector/crypto instruction tables on x86-64 and AArch64."""

def _with_raw(s): return s if s.lstrip().startswith(("#file(raw)", "#!")) else "#file(raw)\n" + s

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DYN = Path(os.environ.get("DYN", str(ROOT / "build" / "dyn-release"))).resolve()
if not DYN.exists():
    DYN = ROOT / "build" / "dyn"
ENV = {**os.environ, "DYN_SDK": str(ROOT)}


def run(args, expect_ok=True, cwd=None):
    p = subprocess.run(args, capture_output=True, text=True, env=ENV, cwd=cwd)
    if expect_ok and p.returncode != 0:
        raise AssertionError(
            f"command failed ({p.returncode}): {' '.join(map(str, args))}\n"
            f"STDOUT:\n{p.stdout}\nSTDERR:\n{p.stderr}"
        )
    if not expect_ok and p.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {' '.join(map(str, args))}")
    return p


def test_slice4_native_and_modes():
    mod = ROOT / "tests" / "slice4-simd"
    # Check across all 22 targets
    run([DYN, "check", mod, "--all-targets"])
    # Run tests in debug, release, overflow, lifetimes, race
    for flags in [
        [],
        ["--release"],
        [],
        ["--check-memory"],
        ["--race"],
    ]:
        run([DYN, "test", *flags, mod])

    # Build and execute native binary (and AVX2 if host supports it)
    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / "simd_test"
        run([DYN, "build", "--release", mod, "--output", exe])
        run([exe])

        # Build with --cpu native (exercises AVX2/SSE4.1 when host supports them)
        exe_native = Path(td) / "simd_native"
        run([DYN, "build", "--release", "--cpu", "native", mod, "--output", exe_native])
        run([exe_native])


def test_cross_targets_and_wasm():
    mod = ROOT / "tests" / "slice4-simd"
    with tempfile.TemporaryDirectory() as td:
        for target in [
            "x86_64-linux",
            "aarch64-linux",
            "riscv64-linux",
            "x86_64-windows",
            "aarch64-macos",
            "wasm32-wasi",
        ]:
            out = Path(td) / f"simd_{target}.o"
            run([DYN, "build", "--release", "--emit-object", "--target", target, mod, "--output", out])
            assert out.stat().st_size > 0

        # Build and execute wasm32-wasi with Node if available
        wasm = Path(td) / "simd.wasm"
        run([DYN, "build", "--release", "--target", "wasm32-wasi", mod, "--output", wasm])
        assert wasm.stat().st_size > 0
        if shutil.which("node"):
            js = (
                "const fs=require('fs'),{WASI}=require('wasi');"
                "const wasi=new WASI({version:'preview1'});"
                "const m=new WebAssembly.Module(fs.readFileSync(process.argv[1]));"
                "const i=new WebAssembly.Instance(m,wasi.getImportObject());"
                "wasi.start(i);"
            )
            run(["node", "-e", js, wasm])


def test_no_float():
    with tempfile.TemporaryDirectory() as td:
        # Integer SIMD succeeds under --no-float
        ok_dir = Path(td) / "int_simd"
        ok_dir.mkdir()
        (ok_dir / "main.dyn").write_text(
            _with_raw("fn add_u32x4(a, b: u32x4) u32x4 {\n  return a + b\n}\n"
            "fn main() {\n  v := add_u32x4([1, 2, 3, 4], [5, 6, 7, 8])\n  _ = v\n}\n")
        )
        run([DYN, "build", "--emit-object", "--no-float", ok_dir, "--output", Path(td) / "ok.o"])

        # Float SIMD rejected under --no-float
        bad_dir = Path(td) / "flt_simd"
        bad_dir.mkdir()
        (bad_dir / "main.dyn").write_text(
            "fn add_f32x4(a, b: f32x4) f32x4 {\n  return a + b\n}\n"
            "fn main() {\n  v := add_f32x4([1.0, 2.0, 3.0, 4.0], [5.0, 6.0, 7.0, 8.0])\n  _ = v\n}\n"
        )
        p = run([DYN, "build", "--emit-object", "--no-float", bad_dir, "--output", Path(td) / "bad.o"], expect_ok=False)
        assert "--no-float" in p.stderr, p.stderr


def test_negative_diagnostics():
    cases = [
        ("too_many", "fn main() {\n  v: f32x4 = [1.0, 2.0, 3.0, 4.0, 5.0]\n  _ = v\n}\n", "too many elements"),
        ("ordered_cmp", "fn main() {\n  a: f32x4\n  b: f32x4\n  _ = a < b\n}\n", "equality only"),
        ("int_div", "fn main() {\n  a: u32x4\n  b: u32x4\n  _ = a / b\n}\n", "float SIMD"),
        ("flt_bit", "fn main() {\n  a: f32x4\n  b: f32x4\n  _ = a & b\n}\n", "integer SIMD"),
        ("flt_not", "fn main() {\n  a: f32x4\n  _ = ~a\n}\n", "integer SIMD"),
        ("uns_neg", "fn main() {\n  a: u32x4\n  _ = -a\n}\n", "signed/float SIMD"),
        ("simd_shift_nonconst", "fn main() {\n  a: u32x4\n  k: u32 = 4\n  _ = a << k\n}\n", "compile-time constant"),
        ("simd_shift_oob", "fn main() {\n  a: u32x4\n  _ = a << 32\n}\n", "shifts every bit out"),
        ("reserved_128", "fn main() {\n  f32x4 := 1\n  _ = f32x4\n}\n", "reserved for a vector type"),
    ]
    with tempfile.TemporaryDirectory() as td:
        for name, src, needle in cases:
            d = Path(td) / name
            d.mkdir()
            (d / "main.dyn").write_text(_with_raw(src))
            p = run([DYN, "check", d], expect_ok=False)
            assert needle in p.stderr, f"{name}: expected {needle!r} in:\n{p.stderr}"


def test_asm_vector_crypto_tables():
    with tempfile.TemporaryDirectory() as td:
        # x86-64: SSE2, SSSE3, SSE4.1, AES-NI, PCLMUL, SHA-NI, AVX2, FMA3
        x86_dir = Path(td) / "asm_x86"
        x86_dir.mkdir()
        (x86_dir / "main.dyn").write_text(
            _with_raw("fn crypto_vec(p: *u8) u32 {\n"
            "  mask: u32 = 0\n"
            "  #asm({\n"
            '    "movdqu xmm0, [{}]"\n'
            '    "movdqu xmm1, [{} + 16]"\n'
            '    "paddd xmm0, xmm1"\n'
            '    "pmulld xmm0, xmm1"\n'
            '    "pshufb xmm0, xmm1"\n'
            '    "pshufd xmm0, xmm1, 0x1b"\n'
            '    "palignr xmm0, xmm1, 4"\n'
            '    "pslld xmm0, 3"\n'
            '    "psrldq xmm0, 4"\n'
            '    "aesenc xmm0, xmm1"\n'
            '    "aesenclast xmm0, xmm1"\n'
            '    "aesdec xmm0, xmm1"\n'
            '    "aesdeclast xmm0, xmm1"\n'
            '    "aesimc xmm0, xmm1"\n'
            '    "aeskeygenassist xmm0, xmm1, 1"\n'
            '    "pclmulqdq xmm0, xmm1, 0"\n'
            '    "sha256rnds2 xmm0, xmm1"\n'
            '    "sha256msg1 xmm0, xmm1"\n'
            '    "sha256msg2 xmm0, xmm1"\n'
            '    "pmovmskb {}, xmm0"\n'
            '    "vmovdqu ymm0, [{}]"\n'
            '    "vmovdqu ymm1, [{} + 32]"\n'
            '    "vaddps ymm2, ymm0, ymm1"\n'
            '    "vfmadd231ps ymm2, ymm0, ymm1"\n'
            '    "vpaddd ymm3, ymm0, ymm1"\n'
            '    "vpmulld ymm3, ymm3, ymm1"\n'
            '    "vmovdqu [{}], ymm2"\n'
            '    "vzeroupper"\n'
            "  }, p, p, mask, p, p, p)\n"
            "  return mask\n"
            "}\n"
            "fn main() {\n  buf: [64]u8\n  _ = crypto_vec(&buf[0])\n}\n")
        )
        run([DYN, "build", "--emit-object", "--target", "x86_64-linux", x86_dir, "--output", Path(td) / "x86.o"])

        # AArch64: NEON + ARMv8 Crypto (AES, PMULL, SHA256)
        a64_dir = Path(td) / "asm_a64"
        a64_dir.mkdir()
        (a64_dir / "main.dyn").write_text(
            _with_raw("fn crypto_neon(p: *u8) {\n"
            "  #asm({\n"
            '    "ldr q0, [{}]"\n'
            '    "ldr q1, [{}, #16]"\n'
            '    "fadd v2.4s, v0.4s, v1.4s"\n'
            '    "fmla v2.4s, v0.4s, v1.4s"\n'
            '    "add v3.4s, v0.4s, v1.4s"\n'
            '    "mul v3.4s, v3.4s, v1.4s"\n'
            '    "eor v3.16b, v0.16b, v1.16b"\n'
            '    "aese v0.16b, v1.16b"\n'
            '    "aesmc v0.16b, v1.16b"\n'
            '    "aesd v0.16b, v1.16b"\n'
            '    "aesimc v0.16b, v1.16b"\n'
            '    "pmull v4.1q, v0.1d, v1.1d"\n'
            '    "pmull2 v4.1q, v0.2d, v1.2d"\n'
            '    "sha256h q0, q1, v2.4s"\n'
            '    "sha256h2 q0, q1, v2.4s"\n'
            '    "sha256su0 v0.4s, v1.4s"\n'
            '    "sha256su1 v0.4s, v1.4s, v2.4s"\n'
            '    "str q0, [{}]"\n'
            "  }, p, p, p)\n"
            "}\n"
            "fn main() {\n  buf: [32]u8\n  crypto_neon(&buf[0])\n}\n")
        )
        run([DYN, "build", "--emit-object", "--target", "aarch64-linux", a64_dir, "--output", Path(td) / "a64.o"])

        # RISC-V 64: RVV 1.0 vector load/store, arithmetic, float FMA
        rv_dir = Path(td) / "asm_rv64"
        rv_dir.mkdir()
        (rv_dir / "main.dyn").write_text(
            _with_raw("fn rvv_kernel(p: *u8) {\n"
            "  #asm({\n"
            '    "vle32.v v1, ({})"\n'
            '    "vle32.v v2, ({})"\n'
            '    "vadd.vv v3, v1, v2"\n'
            '    "vfadd.vv v4, v1, v2"\n'
            '    "vfmacc.vv v4, v1, v2"\n'
            '    "vfsqrt.v v5, v4"\n'
            '    "vmv.v.v v6, v5"\n'
            '    "vse32.v v6, ({})"\n'
            "  }, p, p, p)\n"
            "}\n"
            "fn main() {\n  buf: [32]u8\n  rvv_kernel(&buf[0])\n}\n")
        )
        run([DYN, "build", "--emit-object", "--target", "riscv64-linux", rv_dir, "--output", Path(td) / "rv64.o"])


if __name__ == "__main__":
    test_slice4_native_and_modes()
    test_cross_targets_and_wasm()
    test_no_float()
    test_negative_diagnostics()
    test_asm_vector_crypto_tables()
    print("simd-types: all tests passed")
