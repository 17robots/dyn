#!/usr/bin/env python3
"""Comprehensive performance benchmark for Dyn pluggable type checkers.

Compares baseline (`build/dyn-baseline`) vs pluggable (`build/dyn-release`):
1. 0-checker zero-overhead check on 36k-LOC and 100k-LOC generated scale projects
   (interleaved median of N runs, cold `--no-cache`, check + build --release).
2. Active pluggable checker scaling on 36k-LOC and 100k-LOC projects:
   - 1 active checker (`std/taint`): cold .so compile vs warm cached .so (`check` & `build --release`)
   - 4 active checkers in parallel (`taint` + `effects` + `units` + `sync_check`): warm (`check` & `build --release`)
3. In-process `dyn lsp` warm edit latency on a 10k-LOC project (0 checkers vs 1 vs 4).
4. Compiler binary size delta and user output binary size delta.
"""
import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
BASELINE = ROOT / "build/dyn-baseline"
CANDIDATE = ROOT / "build/dyn-release"
GEN_SCALE = ROOT / "tools/generate-scale.py"


def run_timed(cmd, env):
    t0 = time.perf_counter()
    p = subprocess.run(cmd, env=env, capture_output=True, text=True)
    dt = (time.perf_counter() - t0) * 1000.0
    if p.returncode != 0:
        raise RuntimeError(f"Command failed ({p.returncode}): {' '.join(cmd)}\n{p.stderr}")
    return dt


def bench_interleaved(cmd_a, cmd_b, env_a, env_b, reps=9):
    times_a, times_b = [], []
    # Warmup
    run_timed(cmd_a, env_a)
    run_timed(cmd_b, env_b)
    for i in range(reps):
        if i % 2 == 0:
            times_a.append(run_timed(cmd_a, env_a))
            times_b.append(run_timed(cmd_b, env_b))
        else:
            times_b.append(run_timed(cmd_b, env_b))
            times_a.append(run_timed(cmd_a, env_a))
    return statistics.median(times_a), statistics.median(times_b)


def bench_single(cmd, env, reps=9):
    run_timed(cmd, env)
    ts = [run_timed(cmd, env) for _ in range(reps)]
    return statistics.median(ts)


def count_lines(directory: Path) -> int:
    return sum(p.read_text(encoding="utf-8").count("\n") for p in directory.rglob("*.dyn"))


def inject_checkers(proj_dir: Path, mode: str):
    """Add 1 or 4 active checkers to a generated scale project without changing its size."""
    main_file = proj_dir / "main.dyn"
    orig = main_file.read_text(encoding="utf-8")
    if mode == "1chk":
        header = 'use "std/taint"\n'
        extra = """
fn bench_sql_sink(sql: str #meta(taint.SqlSink)) usize { return sql.len }
fn bench_sanitize(s: str) str #meta(taint.Sanitized) { return s }
fn bench_user_in(s: str) taint.UserStr { return s }
fn bench_taint_flow(x: str) usize {
  u := bench_user_in(x)
  c := bench_sanitize(u)
  return bench_sql_sink(c)
}
"""
    elif mode == "4chk":
        header = (
            'use "std/taint"\n'
            'use "std/effects"\n'
            'use "std/units"\n'
            'use "std/sync_check"\n'
        )
        extra = """
fn bench_sql_sink(sql: str #meta(taint.SqlSink)) usize { return sql.len }
fn bench_sanitize(s: str) str #meta(taint.Sanitized) { return s }
fn bench_user_in(s: str) taint.UserStr { return s }
fn bench_taint_flow(x: str) usize {
  u := bench_user_in(x)
  c := bench_sanitize(u)
  return bench_sql_sink(c)
}
fn bench_pure_math(a: i32, b: i32) i32 #meta(effects.NoPanic, effects.NoAlloc) {
  return a * 3 + b * 7
}
fn bench_speed(d: units.Meters, t: units.Seconds) units.MetersPerSec {
  return d / t
}
struct BenchMutex #meta(sync_check.TrustedSync) { state: u64 }
fn bench_share<S>(s: S #meta(sync_check.Sync)) { _ = s }
fn bench_call_all() {
  _ = bench_taint_flow("ok")
  _ = bench_pure_math(3, 4)
  d: units.Meters = 10.0
  t: units.Seconds = 2.0
  _ = bench_speed(d, t)
  bench_share(BenchMutex{ state: 0 })
}
"""
    else:
        return
    main_file.write_text(header + orig + extra, encoding="utf-8")


def lsp_send(proc, obj):
    body = json.dumps(obj).encode("utf-8")
    proc.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    proc.stdin.flush()


def lsp_recv(proc, timeout=10.0):
    headers = b""
    while b"\r\n\r\n" not in headers:
        ch = proc.stdout.read(1)
        if not ch:
            return None
        headers += ch
    length = 0
    for line in headers.decode("ascii").split("\r\n"):
        if line.lower().startswith("content-length:"):
            length = int(line.split(":", 1)[1].strip())
    return json.loads(proc.stdout.read(length).decode("utf-8"))


def bench_lsp(proj_dir: Path, env, reps=9):
    main_file = proj_dir / "main.dyn"
    uri = main_file.resolve().as_uri()
    text = main_file.read_text(encoding="utf-8")
    proc = subprocess.Popen(
        [str(CANDIDATE), "lsp"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
    )
    try:
        lsp_send(proc, {
            "jsonrpc": "2.0", "id": 1, "method": "initialize",
            "params": {"processId": None, "rootUri": proj_dir.resolve().as_uri(), "capabilities": {}},
        })
        lsp_recv(proc)
        lsp_send(proc, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
        lsp_send(proc, {
            "jsonrpc": "2.0", "method": "textDocument/didOpen",
            "params": {"textDocument": {"uri": uri, "languageId": "dyn", "version": 1, "text": text}},
        })
        while True:
            m = lsp_recv(proc)
            if m and m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri:
                break

        times = []
        for i in range(reps + 1):
            edited = text + f"\n// edit {i}\n"
            t0 = time.perf_counter()
            lsp_send(proc, {
                "jsonrpc": "2.0", "method": "textDocument/didChange",
                "params": {"textDocument": {"uri": uri, "version": i + 2}, "contentChanges": [{"text": edited}]},
            })
            while True:
                m = lsp_recv(proc)
                if m and m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri:
                    break
            dt = (time.perf_counter() - t0) * 1000.0
            if i > 0:
                times.append(dt)
        return statistics.median(times)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()


def main():
    tmp = Path(tempfile.mkdtemp(prefix="dyn-pluggable-bench-"))
    cache_dir = tmp / "checker-cache"
    cache_dir.mkdir()
    env = dict(os.environ)
    env["DYN_SDK"] = str(ROOT)
    env["DYN_CHECKER_CACHE"] = str(cache_dir)
    base_sdk = ROOT.parent / "compiler"
    env_base = dict(env)
    if base_sdk.exists():
        env_base["DYN_SDK"] = str(base_sdk)

    try:
        # Binary sizes
        base_sz = BASELINE.stat().st_size
        cand_sz = CANDIDATE.stat().st_size
        print("=== 1. Compiler Binary Size ===")
        print(f"  baseline : {base_sz:,} bytes ({base_sz / 1024:.1f} KiB)")
        print(f"  pluggable: {cand_sz:,} bytes ({cand_sz / 1024:.1f} KiB)")
        print(f"  delta    : {cand_sz - base_sz:+,} bytes ({(cand_sz - base_sz) / base_sz * 100:+.2f}%)\n")

        print("=== 2. Zero-Overhead Benchmark (0 checkers, interleaved median of 9, --no-cache) ===")
        for size in (36_000, 100_000):
            proj = tmp / f"scale_{size}"
            subprocess.run([sys.executable, str(GEN_SCALE), "--lines", str(size), str(proj)], check=True, capture_output=True)
            loc = count_lines(proj)

            b_chk, c_chk = bench_interleaved(
                [str(BASELINE), "check", "--no-cache", str(proj)],
                [str(CANDIDATE), "check", "--no-cache", str(proj)],
                env_base, env, reps=9,
            )
            out_b = tmp / f"out_b_{size}.o"
            out_c = tmp / f"out_c_{size}.o"
            b_rel, c_rel = bench_interleaved(
                [str(BASELINE), "build", "--release", "--emit-object", "--no-cache", str(proj), "-o", str(out_b)],
                [str(CANDIDATE), "build", "--release", "--emit-object", "--no-cache", str(proj), "-o", str(out_c)],
                env_base, env, reps=7,
            )
            print(f"  {loc:,} LOC:")
            print(f"    check          : baseline {b_chk:6.2f} ms | pluggable {c_chk:6.2f} ms | delta {c_chk - b_chk:+6.2f} ms ({(c_chk - b_chk)/b_chk*100:+.2f}%)")
            print(f"    build --release: baseline {b_rel:6.2f} ms | pluggable {c_rel:6.2f} ms | delta {c_rel - b_rel:+6.2f} ms ({(c_rel - b_rel)/b_rel*100:+.2f}%)")
            print(f"    output .o size : baseline {out_b.stat().st_size:,} B | pluggable {out_c.stat().st_size:,} B (delta {out_c.stat().st_size - out_b.stat().st_size:+,} B)")

        print("\n=== 3. Active Pluggable Checkers Scaling (36k & 100k LOC, --no-cache) ===")
        for size in (36_000, 100_000):
            base_proj = tmp / f"scale_{size}"
            loc = count_lines(base_proj)
            t0_chk = bench_single([str(CANDIDATE), "check", "--no-cache", str(base_proj)], env, reps=7)
            t0_rel = bench_single([str(CANDIDATE), "build", "--release", "--emit-object", "--no-cache", str(base_proj), "-o", str(tmp / f"r0_{size}.o")], env, reps=5)

            p1 = tmp / f"scale_{size}_1chk"
            shutil.copytree(base_proj, p1)
            inject_checkers(p1, "1chk")
            # Cold (fresh cache compile of taint_checker.dyn)
            cold_cache = tmp / f"cold1_{size}"
            cold_cache.mkdir()
            env_cold = dict(env)
            env_cold["DYN_CHECKER_CACHE"] = str(cold_cache)
            t1_cold = run_timed([str(CANDIDATE), "check", "--no-cache", str(p1)], env_cold)
            # Warm (cached .so)
            t1_chk = bench_single([str(CANDIDATE), "check", "--no-cache", str(p1)], env_cold, reps=7)
            t1_rel = bench_single([str(CANDIDATE), "build", "--release", "--emit-object", "--no-cache", str(p1), "-o", str(tmp / f"r1_{size}.o")], env_cold, reps=5)

            p4 = tmp / f"scale_{size}_4chk"
            shutil.copytree(base_proj, p4)
            inject_checkers(p4, "4chk")
            cold4_cache = tmp / f"cold4_{size}"
            cold4_cache.mkdir()
            env_cold4 = dict(env)
            env_cold4["DYN_CHECKER_CACHE"] = str(cold4_cache)
            t4_cold = run_timed([str(CANDIDATE), "check", "--no-cache", str(p4)], env_cold4)
            t4_chk = bench_single([str(CANDIDATE), "check", "--no-cache", str(p4)], env_cold4, reps=7)
            t4_rel = bench_single([str(CANDIDATE), "build", "--release", "--emit-object", "--no-cache", str(p4), "-o", str(tmp / f"r4_{size}.o")], env_cold4, reps=5)

            print(f"  {loc:,} LOC:")
            print(f"    0 checkers             : check {t0_chk:6.2f} ms | build --release {t0_rel:6.2f} ms")
            print(f"    1 checker (taint)      : cold  {t1_cold:6.2f} ms | warm check {t1_chk:6.2f} ms ({t1_chk - t0_chk:+5.2f} ms) | build --release {t1_rel:6.2f} ms ({t1_rel - t0_rel:+5.2f} ms)")
            print(f"    4 checkers (parallel)  : cold  {t4_cold:6.2f} ms | warm check {t4_chk:6.2f} ms ({t4_chk - t0_chk:+5.2f} ms) | build --release {t4_rel:6.2f} ms ({t4_rel - t0_rel:+5.2f} ms)")

        print("\n=== 4. In-Process `dyn lsp` Warm Edit Latency (10k LOC, 0 vs 1 vs 4 checkers) ===")
        lsp0 = tmp / "lsp_10k_0"
        subprocess.run([sys.executable, str(GEN_SCALE), "--lines", "10000", str(lsp0)], check=True, capture_output=True)
        lsp1 = tmp / "lsp_10k_1"
        shutil.copytree(lsp0, lsp1)
        inject_checkers(lsp1, "1chk")
        lsp4 = tmp / "lsp_10k_4"
        shutil.copytree(lsp0, lsp4)
        inject_checkers(lsp4, "4chk")
        l0 = bench_lsp(lsp0, env, reps=7)
        l1 = bench_lsp(lsp1, env, reps=7)
        l4 = bench_lsp(lsp4, env, reps=7)
        print(f"  10k-LOC warm LSP edit:")
        print(f"    0 checkers: {l0:6.2f} ms")
        print(f"    1 checker : {l1:6.2f} ms ({l1 - l0:+5.2f} ms)")
        print(f"    4 checkers: {l4:6.2f} ms ({l4 - l0:+5.2f} ms)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
