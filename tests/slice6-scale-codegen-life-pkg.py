#!/usr/bin/env python3
"""End-to-end verification for Slice 6:
1. Compiler scale: >32,768 structs (35,000 structs) + DWARF hash table (--debug-info)
2. Slice-loop auto-vectorization (SO_SVECTOR): u32/u64/f32/f64, tail, in-place, overlap guard, opt-remarks, cross-targets
3. Intra-function CFG arena-lifetime analysis (valid pre-mark vs invalid post-release/reset/rewind/branch/loop)
4. Transitive `dyn get` dependency resolution + SHA-256 lockfile + conflict & cycle detection
"""

from __future__ import annotations

import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
DYN = pathlib.Path(os.environ.get("DYN", str(ROOT / "build" / "dyn-release"))).resolve()
if not DYN.exists():
    DYN = ROOT / "build" / "dyn"


def run(cmd: list[str], *, expect_ok: bool = True, **kwargs) -> subprocess.CompletedProcess:
    res = subprocess.run(cmd, capture_output=True, text=True, **kwargs)
    if expect_ok and res.returncode != 0:
        raise AssertionError(
            f"command failed ({res.returncode}): {' '.join(cmd)}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    if not expect_ok and res.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {' '.join(cmd)}\nSTDOUT:\n{res.stdout}")
    return res


def test_scale_35k_structs() -> None:
    print("  [1/4] Compiler scale: 35,000 distinct structs + --debug-info...")
    with tempfile.TemporaryDirectory(prefix="dyn-scale-") as td:
        d = pathlib.Path(td)
        lines = [f"struct S{i} {{ v: i32 }}" for i in range(35000)]
        lines.append(
            """
fn main() {
  a := S0{ v: 10 }
  b := S34999{ v: 32 }
  if a.v + b.v != 42 { #panic("bad scale sum") }
}
"""
        )
        (d / "main.dyn").write_text("\n".join(lines))
        exe = d / "scale"
        run([str(DYN), "build", str(d), "--debug-info", "--no-cache", "--output", str(exe)])
        run([str(exe)])


def test_slice_autovec() -> None:
    print("  [2/4] Slice-loop auto-vectorization (SO_SVECTOR) + opt-remarks + cross-targets...")
    with tempfile.TemporaryDirectory(prefix="dyn-svec-") as td:
        d = pathlib.Path(td)
        (d / "main.dyn").write_text(
            """use console "std/console"

pub fn add_u32(dst: []u32, a: []const u32, b: []const u32, n: usize) {
  for i in 0..n {
    dst[i] = #wrapping(a[i] + b[i])
  }
}

pub fn xor_u64(dst: []u64, a: []const u64, b: []const u64, n: usize) {
  for i in 0..n {
    dst[i] = a[i] ^ b[i]
  }
}

pub fn mul_f32(dst: []f32, a: []const f32, b: []const f32, n: usize) {
  for i in 0..n {
    dst[i] = a[i] * b[i]
  }
}

pub fn add_f64(dst: []f64, a: []const f64, b: []const f64, n: usize) {
  for i in 0..n {
    dst[i] = a[i] + b[i]
  }
}

fn main() {
  a: [19]u32
  b: [19]u32
  c: [19]u32
  for i in 0..19 {
    a[i] = #cast(u32, i * 3)
    b[i] = #cast(u32, i + 10)
  }
  add_u32(c[..], a[..], b[..], 19)
  for i in 0..19 {
    if c[i] != #cast(u32, i * 4 + 10) { #panic("add_u32 mismatch") }
  }
  // In-place update: dst == lhs
  add_u32(a[..], a[..], b[..], 19)
  for i in 0..19 {
    if a[i] != #cast(u32, i * 4 + 10) { #panic("in-place mismatch") }
  }
  // Forward overlapping slice: dst[i] = src[i] + src[i] where dst = buf[1..17], src = buf[0..16]
  ov: [20]u32
  ov[0] = 1
  for i in 1..20 { ov[i] = 0 }
  add_u32(ov[1..17], ov[0..16], ov[0..16], 16)
  // Exact scalar semantics: ov[k] = 2^k
  if ov[1] != 2 || ov[4] != 16 || ov[10] != 1024 { #panic("overlap guard failed") }

  x64: [9]u64
  y64: [9]u64
  z64: [9]u64
  for i in 0..9 {
    x64[i] = #cast(u64, i) * 0x10001
    y64[i] = 0xff00ff
  }
  xor_u64(z64[..], x64[..], y64[..], 9)
  for i in 0..9 {
    if z64[i] != (x64[i] ^ y64[i]) { #panic("xor_u64 mismatch") }
  }

  fa: [13]f32
  fb: [13]f32
  fc: [13]f32
  for i in 0..13 {
    fa[i] = #cast(f32, i + 1)
    fb[i] = 2.5
  }
  mul_f32(fc[..], fa[..], fb[..], 13)
  if fc[0] != 2.5 || fc[12] != 32.5 { #panic("mul_f32 mismatch") }

  da: [7]f64
  db: [7]f64
  dc: [7]f64
  for i in 0..7 {
    da[i] = #cast(f64, i)
    db[i] = 10.5
  }
  add_f64(dc[..], da[..], db[..], 7)
  if dc[0] != 10.5 || dc[6] != 16.5 { #panic("add_f64 mismatch") }

  console.println("SVEC_OK")
}
"""
        )
        exe = d / "svec"
        res = run([str(DYN), "build", str(d), "--release", "--opt-remarks", "--no-cache", "--output", str(exe)])
        assert "vectorized slice element loop" in res.stderr, f"expected vectorization remark:\n{res.stderr}"
        out = run([str(exe)])
        assert "SVEC_OK" in out.stdout, out.stdout
        # Cross-build release objects for AArch64 NEON and Win64
        for target in ("aarch64-linux", "x86_64-windows"):
            obj = d / f"svec_{target}.o"
            run([str(DYN), "build", str(d), "--release", "--target", target, "--no-link", "--emit-object", "--no-cache", "--output", str(obj)])


def test_cfg_arena_lifetime() -> None:
    print("  [3/4] Intra-function CFG arena-lifetime analysis...")
    with tempfile.TemporaryDirectory(prefix="dyn-life-") as td:
        d = pathlib.Path(td)

        # Positive case: pre-mark allocation remains valid after arena_rewind
        good = d / "good"
        good.mkdir()
        (good / "main.dyn").write_text(
            """use mem "heap/mem"
struct Box { x: i64 }
fn main() {
  arena := mem.arena_alloc(4096)
  defer mem.arena_release(arena)
  outer := mem.push<Box>(arena)
  outer.x = 42
  mark := mem.arena_mark(arena)
  inner := mem.push<Box>(arena)
  inner.x = 7
  mem.arena_rewind(arena, mark)
  if outer.x != 42 { #panic("bad outer") }
}
"""
        )
        good_vet = run([str(DYN), "vet", str(good), "--no-cache"])
        assert "arena" not in good_vet.stderr.lower() and "storage" not in good_vet.stderr.lower(), (
            f"unexpected vet warning on valid arena use:\n{good_vet.stderr}"
        )

        # Negative cases: must be warned by `dyn vet` (both straight-line and CFG branch/loop)!
        bad_cases = {
            "after_release": """use mem "heap/mem"
struct Box { x: i64 }
fn main() {
  arena := mem.arena_alloc(4096)
  p := mem.push<Box>(arena)
  mem.arena_release(arena)
  _ = p.x
}
""",
            "after_reset_branch": """use mem "heap/mem"
fn bad(cond: bool) u8 {
  arena := mem.arena_alloc(4096)
  defer mem.arena_release(arena)
  buf := mem.push_bytes(arena, 16)
  if cond {
    mem.arena_reset(arena)
  }
  return buf[0]
}
fn main() { _ = bad(true) }
""",
            "after_rewind_post_mark": """use mem "heap/mem"
struct Box { x: i64 }
fn main() {
  arena := mem.arena_alloc(4096)
  defer mem.arena_release(arena)
  mark := mem.arena_mark(arena)
  inner := mem.push<Box>(arena)
  mem.arena_rewind(arena, mark)
  _ = inner.x
}
""",
            "loop_rewind": """use mem "heap/mem"
struct Box { x: i64 }
fn main() {
  arena := mem.arena_alloc(4096)
  defer mem.arena_release(arena)
  mark := mem.arena_mark(arena)
  p := mem.push<Box>(arena)
  for i in 0..2 {
    _ = p.x
    mem.arena_rewind(arena, mark)
  }
}
""",
        }
        for name, src in bad_cases.items():
            sub = d / name
            sub.mkdir()
            (sub / "main.dyn").write_text(src)
            res = run([str(DYN), "vet", str(sub), "--no-cache"], expect_ok=False)
            lower = res.stderr.lower()
            assert "warning:" in lower and ("storage" in lower or "arena" in lower), (
                f"{name}: expected vet warning, got stderr:\n{res.stderr}"
            )


def test_transitive_dyn_get() -> None:
    print("  [4/4] Transitive `dyn get` + SHA-256 lockfile + conflict & cycle detection...")
    with tempfile.TemporaryDirectory(prefix="dyn-pkg-") as td:
        work = pathlib.Path(td)
        cache = work / "cache"
        env = dict(os.environ, DYN_CACHE_DIR=str(cache))

        def git(repo: pathlib.Path, *args: str) -> None:
            run(
                ["git", "-c", "user.name=Test", "-c", "user.email=test@example.invalid", *args],
                cwd=repo,
                env=env,
            )

        # Create leaf repo
        leaf = work / "leaf"
        leaf.mkdir()
        git(leaf, "init", "-q")
        (leaf / "leaf.dyn").write_text("pub fn answer() i64 {\n  return 42\n}\n")
        git(leaf, "add", ".")
        git(leaf, "commit", "-qm", "leaf v1")

        # Create mid repo depending on leaf
        mid = work / "mid"
        mid.mkdir()
        git(mid, "init", "-q")
        (mid / "mid.dyn").write_text('use leaf "deps/leaf"\npub fn compute() i64 {\n  return leaf.answer()\n}\n')
        (mid / "dyn.dcf").write_text(f'dependencies {{\n  leaf {{ git = "{leaf}" }}\n}}\n')
        git(mid, "add", ".")
        git(mid, "commit", "-qm", "mid v1")

        # Create app depending ONLY on mid (leaf is transitive!)
        app = work / "app"
        app.mkdir()
        (app / "dyn.dcf").write_text(f'dependencies {{\n  mid {{ git = "{mid}" }}\n}}\n')
        (app / "main.dyn").write_text(
            'use mid "deps/mid"\nfn main() {\n  if mid.compute() != 42 { #panic("bad transitive") }\n}\n'
        )
        run([str(DYN), "get", str(app)], env=env)
        assert (app / "deps" / "mid" / "mid.dyn").is_file()
        assert (app / "deps" / "leaf" / "leaf.dyn").is_file()
        lock_text = (app / "dyn.lock").read_text()
        assert "mid" in lock_text and "leaf" in lock_text and "sha256:" in lock_text
        run([str(DYN), "get", "--check", str(app)], env=env)
        run([str(DYN), "get", "--offline", str(app)], env=env)
        run([str(DYN), "run", str(app)], env=env)

        # Conflict detection: mid2 asks for a different leaf URL
        mid2 = work / "mid2"
        mid2.mkdir()
        git(mid2, "init", "-q")
        (mid2 / "mid2.dyn").write_text("pub fn y() i64 { return 1 }\n")
        (mid2 / "dyn.dcf").write_text('dependencies {\n  leaf { git = "https://example.invalid/other_leaf" }\n}\n')
        git(mid2, "add", ".")
        git(mid2, "commit", "-qm", "mid2")

        app_conflict = work / "app_conflict"
        app_conflict.mkdir()
        (app_conflict / "dyn.dcf").write_text(
            f'dependencies {{\n  mid {{ git = "{mid}" }}\n  mid2 {{ git = "{mid2}" }}\n}}\n'
        )
        res = run([str(DYN), "get", str(app_conflict)], expect_ok=False, env=env)
        assert "conflict" in res.stderr.lower(), res.stderr

        # Cycle detection: cyc_a -> cyc_b -> cyc_a
        cyc_a = work / "cyc_a"
        cyc_b = work / "cyc_b"
        cyc_a.mkdir()
        cyc_b.mkdir()
        git(cyc_a, "init", "-q")
        git(cyc_b, "init", "-q")
        (cyc_a / "a.dyn").write_text("pub fn a() i64 { return 1 }\n")
        (cyc_a / "dyn.dcf").write_text(f'dependencies {{\n  cyc_b {{ git = "{cyc_b}" }}\n}}\n')
        (cyc_b / "b.dyn").write_text("pub fn b() i64 { return 2 }\n")
        (cyc_b / "dyn.dcf").write_text(f'dependencies {{\n  cyc_a {{ git = "{cyc_a}" }}\n}}\n')
        git(cyc_a, "add", ".")
        git(cyc_a, "commit", "-qm", "a")
        git(cyc_b, "add", ".")
        git(cyc_b, "commit", "-qm", "b")

        app_cycle = work / "app_cycle"
        app_cycle.mkdir()
        (app_cycle / "dyn.dcf").write_text(f'dependencies {{\n  cyc_a {{ git = "{cyc_a}" }}\n}}\n')
        res = run([str(DYN), "get", str(app_cycle)], expect_ok=False, env=env)
        assert "cycle" in res.stderr.lower(), res.stderr


def main() -> int:
    test_scale_35k_structs()
    test_slice_autovec()
    test_cfg_arena_lifetime()
    test_transitive_dyn_get()
    print("PASS slice6-scale-codegen-life-pkg")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
