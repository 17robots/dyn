#!/usr/bin/env python3
"""Phase 3C hardening verification:
1. Wasm32 SIMD128 (v128) native lowering + Node.js V8 execution + WAT opcode check.
2. Windows .pdb verification with llvm-pdbutil (MSF 7.00, streams, S_PUB32 publics).
3. tools/dyn-bind.py stress test on real system headers (/usr/include/sqlite3.h,
   /usr/include/zlib.h) and multi-header C11 structs/unions/bitfields with --run-layout.
4. Bare-metal riscv64-none QEMU verification with -monitor none."""

import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get("DYN", ROOT / "build/dyn-release")).resolve())


def run(cmd, **kwargs):
    r = subprocess.run([str(x) for x in cmd], capture_output=True, text=True, timeout=120, **kwargs)
    assert r.returncode == 0, (cmd, r.returncode, r.stdout, r.stderr)
    return r


def test_wasm_simd128():
    print("  [1/4] Wasm32 SIMD128 (v128) native lowering + Node.js V8 execution...")
    with tempfile.TemporaryDirectory(prefix="dyn-wasm-simd128-") as td:
        w = Path(td)
        mod = w / "simd"
        mod.mkdir()
        (mod / "main.dyn").write_text(
            '''export fn test_simd "test_simd"() i32 {
  // 128-bit integer ops
  a: i32x4 = [10, 20, 30, 40]
  b: i32x4 = #cast(i32x4, #cast(i32, 3))
  c := a + b
  d := (c * b) - a
  // d = [(13*3)-10, (23*3)-20, (33*3)-30, (43*3)-40] = [29, 49, 69, 89]
  if d[0] != 29 || d[1] != 49 || d[2] != 69 || d[3] != 89 { return 1 }

  // 128-bit bitwise & unary
  m1: u32x4 = [0x0f0f0f0f, 0xaaaaaaaa, 0x12345678, 0xffffffff]
  m2: u32x4 = [0x00ff00ff, 0x55555555, 0x87654321, 0x0000ffff]
  mx := (m1 ^ m2) & ~m2
  if mx[1] != 0xaaaaaaaa || mx[3] != 0xffff0000 { return 2 }

  // 128-bit f32x4 & f64x2
  fa: f32x4 = [1.5, 2.5, 4.0, 8.0]
  fb: f32x4 = #cast(f32x4, #cast(f32, 2.0))
  fc := -(fa * fb) / fb
  if fc[0] != -1.5 || fc[3] != -8.0 { return 3 }

  da: f64x2 = [9.0, 15.0]
  db: f64x2 = [3.0, 5.0]
  dc := da / db + db
  if dc[0] != 6.0 || dc[1] != 8.0 { return 4 }

  // 256-bit f32x8 & u32x8 (lowered as 2x v128 chunks)
  va: f32x8 = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0]
  vb: f32x8 = #cast(f32x8, #cast(f32, 10.0))
  vc := va + vb
  if vc[0] != 11.0 || vc[7] != 18.0 { return 5 }

  // 128-bit u8x16 add/sub
  ba: u8x16 = #cast(u8x16, #cast(u8, 100))
  bb: u8x16 = #cast(u8x16, #cast(u8, 25))
  bc := ba + bb - bb
  if bc[0] != 100 || bc[15] != 100 { return 6 }

  return 42
}

fn main() {}
'''
        )
        wasm_out = w / "simd.wasm"
        run([DYN, "build", mod, "--target", "wasm32-browser", "--release", "--no-cache", "--quiet",
             "--output", wasm_out])
        asm_out = w / "simd_asm"
        run([DYN, "build", mod, "--target", "wasm32-browser", "--release", "--no-cache", "--quiet",
             "--no-link", "--emit-asm", "--output", asm_out])
        asm_text = asm_out.with_suffix(".s").read_text()
        for op in ("v128.load", "v128.store", "i32x4.add", "i32x4.mul", "i32x4.splat",
                   "v128.xor", "v128.not", "f32x4.mul", "f32x4.div", "f32x4.neg",
                   "f64x2.div", "i8x16.add"):
            assert op in asm_text, f"missing Wasm SIMD128 opcode {op} in assembly"

        # Verify raw 0xfd SIMD128 prefix bytes exist in linked .wasm
        wasm_bytes = wasm_out.read_bytes()
        assert b"\xfd\x00" in wasm_bytes and b"\xfd\x0b" in wasm_bytes, "missing v128.load/store in .wasm"

        if shutil.which("node"):
            js = f"""
const fs = require('fs');
(async () => {{
  const bytes = fs.readFileSync({json.dumps(str(wasm_out))});
  const {{ instance }} = await WebAssembly.instantiate(bytes);
  instance.exports.dyn_initialize();
  const r = instance.exports.test_simd();
  if (r !== 42) {{ console.error('FAIL', r); process.exit(1); }}
  console.log('WASM_SIMD128_OK');
}})();
"""
            r = run(["node", "-e", js])
            assert "WASM_SIMD128_OK" in r.stdout, r.stdout


def test_windows_pdb_with_llvm_pdbutil():
    if not shutil.which("llvm-pdbutil"):
        print("  [2/4] SKIP llvm-pdbutil not installed")
        return
    print("  [2/4] Windows .pdb verification with llvm-pdbutil...")
    with tempfile.TemporaryDirectory(prefix="dyn-pdb-llvm-") as td:
        w = Path(td)
        mod = w / "app"
        mod.mkdir()
        (mod / "main.dyn").write_text(
            '''pub fn pdb_marker_fn(x: i64) i64 { return x * 3 + 7 }
fn main() {
  if pdb_marker_fn(5) != 22 { #panic("math") }
}
'''
        )
        exe = w / "app.exe"
        run([DYN, "build", mod, "--target", "x86_64-windows", "--debug-info", "--no-cache", "--quiet",
             "--output", exe])
        pdb = w / "app.pdb"
        assert pdb.is_file(), "expected sidecar app.pdb"
        summary = run(["llvm-pdbutil", "dump", "-summary", str(pdb)]).stdout
        assert "Block Size:" in summary and "Has Types: true" in summary and "Has Publics: true" in summary, summary
        types = run(["llvm-pdbutil", "dump", "-types", str(pdb)]).stdout
        assert "LF_ARGLIST" in types and "LF_PROCEDURE" in types, types
        mods = run(["llvm-pdbutil", "dump", "-modules", "-files", "-l", "-symbols", "-section-contribs", str(pdb)]).stdout
        assert "Mod 0000" in mods and "main.dyn" in mods and "S_GPROC32" in mods and "pdb_marker_fn" in mods and "line/addr entries =" in mods, mods
        publics = run(["llvm-pdbutil", "dump", "-publics", str(pdb)]).stdout
        assert "pdb_marker_fn" in publics, f"pdb_marker_fn not in llvm-pdbutil publics:\n{publics}"


def test_dyn_bind_real_headers():
    print("  [3/4] tools/dyn-bind.py real-world C11 header stress test...")
    with tempfile.TemporaryDirectory(prefix="dyn-bind-stress-") as td:
        w = Path(td)
        # 1. Real system headers (zlib.h & sqlite3.h) if present
        for hdr_path, name in [("/usr/include/zlib.h", "zlib"), ("/usr/include/sqlite3.h", "sqlite3")]:
            if not Path(hdr_path).is_file():
                continue
            out_dyn = w / f"{name}.dyn"
            rep = w / f"{name}.json"
            run(["python3", str(ROOT / "tools/dyn-bind.py"), hdr_path, "-I", "/usr/include",
                 "-o", out_dyn, "--report", rep])
            txt = out_dyn.read_text()
            assert "extern fn " in txt, f"{name}: expected extern fn bindings"
            # Verify generated bindings typecheck cleanly with `dyn check`!
            pkg = w / f"pkg_{name}"
            pkg.mkdir()
            (pkg / "bindings.dyn").write_text(txt)
            (pkg / "main.dyn").write_text("fn main() {}\n")
            run([DYN, "check", pkg, "--no-cache"])

        # 2. Complex multi-header Vulkan/SDL-style C11 header with --verify-layout --run-layout
        inc = w / "inc"
        inc.mkdir()
        (inc / "defs.h").write_text(
            """#pragma once
#define VK_MAKE_VERSION(maj, min) (((maj) << 16) | (min))
#define DECL_FIELD(ty, nm) ty field_##nm
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef signed char int8_t;
"""
        )
        (inc / "gpu.h").write_text(
            """#include "defs.h"
enum GpuFormat {
  GPU_FMT_RGBA8 = 1,
  GPU_FMT_BGRA8 = 1 + 1,
  GPU_FMT_VER = VK_MAKE_VERSION(1, 3),
};
typedef void (*GpuCallback)(uint32_t code, void *user);
union GpuClearValue {
  float color[4];
  uint32_t raw[4];
  uint64_t packed;
};
struct __attribute__((aligned(32))) GpuSubmitInfo {
  DECL_FIELD(uint32_t, flags);
  uint32_t count;
  union GpuClearValue clear;
  GpuCallback on_done;
};
#pragma pack(push, 1)
struct GpuPacketHeader {
  uint32_t kind : 4;
  uint32_t priority : 4;
  uint32_t length : 24;
  uint32_t crc;
};
#pragma pack(pop)
int gpu_submit(const struct GpuSubmitInfo *info, const struct GpuPacketHeader *hdr);
"""
        )
        out_gpu = w / "gpu.dyn"
        rep_gpu = w / "gpu.json"
        run(["python3", str(ROOT / "tools/dyn-bind.py"), str(inc / "gpu.h"), "-I", str(inc),
             "-o", out_gpu, "--report", rep_gpu,
             "--verify-layout", "x86_64-linux", "--cc", "cc", "--dyn", DYN, "--run-layout"])
        rep_data = json.loads(rep_gpu.read_text())
        lv = rep_data["layout_verification"]
        assert lv["status"] == "executed" and lv["records"] == 3 and lv["checks"] >= 10, lv


def test_qemu_baremetal_riscv64():
    if not shutil.which("qemu-system-riscv64"):
        print("  [4/4] SKIP qemu-system-riscv64 not installed")
        return
    print("  [4/4] Bare-metal riscv64-none QEMU verification (-monitor none)...")
    with tempfile.TemporaryDirectory(prefix="dyn-qemu-rv64-") as td:
        w = Path(td)
        mod = w / "rv"
        mod.mkdir()
        (mod / "main.dyn").write_text(
            '''use "std/console"
fn main() {
  console.println("RV64_BAREMETAL_OK")
}
'''
        )
        elf = w / "rv.elf"
        run([DYN, "build", mod, "--target", "riscv64-none", "--release", "--no-cache", "--quiet",
             "--output", elf])
        r = subprocess.run(
            ["qemu-system-riscv64", "-machine", "virt", "-bios", "none",
             "-display", "none", "-serial", "stdio", "-monitor", "none",
             "-kernel", str(elf)],
            stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=15,
        )
        assert r.returncode == 0 and "RV64_BAREMETAL_OK" in r.stdout, (r.returncode, r.stdout, r.stderr)


if __name__ == "__main__":
    test_wasm_simd128()
    test_windows_pdb_with_llvm_pdbutil()
    test_dyn_bind_real_headers()
    test_qemu_baremetal_riscv64()
    print("PASS hardening-platform")
