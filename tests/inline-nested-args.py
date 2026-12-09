#!/usr/bin/env python3
"""Verify nested direct-call argument inlining and 64-bit SSA div/rem reuse parity."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get("DYN", ROOT / "build/dyn-release")).resolve()
ENV = {**os.environ, "DYN_SDK": str(ROOT)}

SOURCE = r'''
use "std/console"

struct Rng { state: u64 }

fn next_rand(rng: *Rng) u64 {
  x := rng.state
  x = x ^ (x >> 12)
  x = x ^ #wrapping(x << 25)
  x = x ^ (x >> 27)
  rng.state = x
  return #wrapping(x * 2685821657736338717)
}

fn step(log: *u64, tag: u64) u64 {
  log.* = #wrapping(log.* * 10 + tag)
  return log.*
}

// Intentionally large so the inliner keeps it as a direct call while still
// inlining tiny argument calls such as next_rand(&rng) and step(&log, k).
fn large_sink(a, b, c: u64) u64 {
  acc := a ^ #wrapping(b * 3 + c * 7)
  for i in 0..8 {
    acc = #wrapping(acc * 6364136223846793005 + 1442695040888963407)
    acc = acc ^ (acc >> 17)
    if (acc & 3) == 1 { acc = #wrapping(acc + i) }
    if (acc & 7) == 3 { acc = acc ^ #wrapping(acc << 9) }
    if (acc & 15) == 5 { acc = #wrapping(acc - i * 3) }
    if (acc & 31) == 7 { acc = acc ^ (acc >> 11) }
    if (acc & 63) == 9 { acc = #wrapping(acc + (b >> 3)) }
    if (acc & 127) == 11 { acc = acc ^ (c + i) }
    if (acc & 255) == 13 { acc = #wrapping(acc + i * 7) }
    if (acc & 511) == 15 { acc = acc ^ #wrapping(acc << 5) }
    if (acc & 1023) == 17 { acc = #wrapping(acc - i * 11) }
    if (acc & 2047) == 19 { acc = acc ^ (acc >> 13) }
    if (acc & 4095) == 21 { acc = #wrapping(acc + a) }
    if (acc & 8191) == 23 { acc = acc ^ (b ^ i) }
  }
  return acc
}

pub fn divrem_pair(x, d: u64) u64 {
  q := x / d
  r := x % d
  return #wrapping(q * 31 + r)
}

fn main() {
  rng := Rng{ state: 123456789 }
  log: u64 = 0
  total: u64 = 0
  for i in 0..8 {
    // Left-to-right side-effect order across mixed non-expanding and expanding args.
    total = #wrapping(total + large_sink(step(&log, 1), log + i, next_rand(&rng)))
    total = #wrapping(total + large_sink(log, step(&log, 2), step(&log, 3)))
  }
  console.println("{} {} {}", total, log, divrem_pair(1000003, 97))
}
'''


def run(*args):
    p = subprocess.run(args, env=ENV, capture_output=True, text=True)
    if p.returncode != 0:
        raise AssertionError(f"failed ({p.returncode}): {args}\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}")
    return p


def main():
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        proj = tmp / "proj"
        proj.mkdir()
        (proj / "main.dyn").write_text(SOURCE)

        dbg = tmp / "dbg"
        rel = tmp / "rel"
        run(str(DYN), "build", str(proj), "--debug", "--no-cache", "--output", str(dbg))
        run(str(DYN), "build", str(proj), "--release", "--no-cache", "--output", str(rel))
        out_dbg = run(str(dbg)).stdout.strip()
        out_rel = run(str(rel)).stdout.strip()
        assert out_dbg == out_rel, f"debug ({out_dbg}) != release ({out_rel})"

        # Verify next_rand was inlined into main while large_sink stayed a call.
        objdump = shutil.which("objdump") or shutil.which("llvm-objdump")
        if objdump:
            dis = run(objdump, "-d", str(rel)).stdout
            m = re.search(r"<main>:(.*?)(?:\n\n|\Z)", dis, re.S)
            assert m, "main symbol not found in disassembly"
            main_asm = m.group(1)
            assert "<large_sink>" in main_asm, "expected large_sink to remain a direct call"
            assert "<next_rand>" not in main_asm, f"expected next_rand to be inlined:\n{main_asm}"
            assert "<step>" not in main_asm, f"expected step to be inlined:\n{main_asm}"

        # Verify AArch64 and RISC-V64 div/rem reuse emits a single division instruction.
        llvm_objdump = shutil.which("llvm-objdump")
        for target, div_re in [
            ("aarch64-linux", r"\budiv\b"),
            ("riscv64-linux", r"\bdivu\b|02b55633"),
        ]:
            obj = tmp / f"{target}.o"
            run(str(DYN), "build", str(proj), "--target", target, "--release", "--no-cache",
                "--emit-object", "--output", str(obj))
            if llvm_objdump:
                dis = run(llvm_objdump, "-d", str(obj)).stdout
                m = re.search(r"<divrem_pair>:(.*?)(?:\n\n|\Z)", dis, re.S)
                assert m, f"divrem_pair missing in {target}"
                body = m.group(1)
                divs = re.findall(div_re, body)
                assert len(divs) == 1, f"expected 1 division in {target} divrem_pair, got {len(divs)}:\n{body}"
                assert not re.search(r"\bremu\b", body), f"unexpected remu in {target} divrem_pair:\n{body}"


if __name__ == "__main__":
    main()
