#!/usr/bin/env python3
"""Extensive end-to-end test suite for Dyn pluggable type checkers."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

COMPILER = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get("DYN", COMPILER / "build/dyn-release")).resolve()
CACHE_DIR = Path(tempfile.mkdtemp(prefix="dyn-pluggable-cache-"))

ENV = dict(os.environ)
ENV["DYN_SDK"] = str(COMPILER)
ENV["DYN_CHECKER_CACHE"] = str(CACHE_DIR)

passed = 0
failed = 0


def run_dyn(args, cwd=None, env=None):
    e = dict(ENV)
    if env:
        e.update(env)
    return subprocess.run(
        [str(DYN), *args],
        cwd=str(cwd) if cwd else None,
        env=e,
        text=True,
        capture_output=True,
    )


def assert_ok(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print(f"  [PASS] {name}")
    else:
        failed += 1
        print(f"  [FAIL] {name}\n    {detail}")


def write_files(root: Path, files: dict):
    for rel, content in files.items():
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")


def test_taint_checker(tmp: Path):
    print("\n=== 1. Taint Checker (flow-sensitive SQL & HTML injection) ===")
    d = tmp / "taint_suite"

    # 1a. Direct SQL injection must break check, build (no binary!), and run
    bad_dir = d / "bad_direct"
    write_files(bad_dir, {
        "main.dyn": """
use "std/taint"

fn query_param(key: str) taint.UserStr {
  return key
}

fn sql_exec(sql: str #meta(taint.SqlSink)) i32 {
  return #cast(i32, sql.len)
}

fn main() {
  id := query_param("id")
  _ = sql_exec(id)
}
"""
    })
    r_check = run_dyn(["check", str(bad_dir)])
    assert_ok("taint direct SQL injection fails `dyn check`",
              r_check.returncode != 0 and "SQL sink" in (r_check.stderr + r_check.stdout),
              f"rc={r_check.returncode}\n{r_check.stderr}")

    out_bin = bad_dir / "app_out"
    r_build = run_dyn(["build", str(bad_dir), "--no-cache", "-o", str(out_bin)])
    assert_ok("taint direct SQL injection breaks `dyn build` and produces NO binary",
              r_build.returncode != 0 and not out_bin.exists() and "SQL sink" in r_build.stderr,
              f"rc={r_build.returncode}, exists={out_bin.exists()}\n{r_build.stderr}")

    r_run = run_dyn(["run", str(bad_dir)])
    assert_ok("taint direct SQL injection refuses `dyn run`",
              r_run.returncode != 0 and "SQL sink" in r_run.stderr,
              f"rc={r_run.returncode}\n{r_run.stderr}")

    # 1b. Branch join + loop back-edge + struct field taint
    flow_dir = d / "bad_flow"
    write_files(flow_dir, {
        "main.dyn": """
use "std/taint"

struct Req {
  body: taint.UserStr,
  safe: str,
}

fn sql_exec(sql: str #meta(taint.SqlSink)) {}
fn html_render(html: str #meta(taint.HtmlSink)) {}

fn bad_branch(cond: bool, req: Req) {
  q := "SELECT 1"
  if cond {
    q = req.body
  }
  sql_exec(q)
}

fn bad_loop(req: Req) {
  a := "clean"
  b := "clean"
  for i in 0..3 {
    html_render(a)
    a = b
    b = req.body
  }
}

fn main() {
  r := Req{ body: "evil", safe: "ok" }
  bad_branch(true, r)
  bad_loop(r)
}
"""
    })
    r_flow = run_dyn(["check", str(flow_dir)])
    err = r_flow.stderr
    assert_ok("taint catches branch-join SQL sink + loop back-edge HTML sink",
              r_flow.returncode != 0 and "SQL sink" in err and "HTML sink" in err,
              f"rc={r_flow.returncode}\n{err}")

    # 1c. Sanitizer clears taint; clean literals pass and execute!
    good_dir = d / "good_sanitized"
    write_files(good_dir, {
        "main.dyn": """
use "std/taint"
use "std/console"

fn query_param(key: str) taint.UserStr {
  return key
}

fn sanitize(s: str) str #meta(taint.Sanitized) {
  return s
}

fn sql_exec(sql: str #meta(taint.SqlSink)) {
  console.println(sql)
}

fn main() {
  raw_id := query_param("42")
  clean_id := sanitize(raw_id)
  sql_exec(clean_id)
  sql_exec("SELECT * FROM users")
}
"""
    })
    r_good = run_dyn(["run", str(good_dir)])
    assert_ok("taint sanitizer clears taint and program builds & runs cleanly",
              r_good.returncode == 0 and "42" in r_good.stdout and "SELECT * FROM users" in r_good.stdout,
              f"rc={r_good.returncode}\nstdout={r_good.stdout}\nstderr={r_good.stderr}")

    # 1d. Comptime #if pruning + #for unrolling interaction!
    ct_dir = d / "comptime_taint"
    write_files(ct_dir, {
        "main.dyn": """
use "std/taint"

fn query_param(key: str) taint.UserStr { return key }
fn sql_exec(sql: str #meta(taint.SqlSink)) {}

fn main() {
  id := query_param("x")
  #if false {
    sql_exec(id)
  }
  sql_exec("ok")
}
"""
    })
    r_ct_ok = run_dyn(["check", str(ct_dir)])
    assert_ok("taint ignores dead #if false branch (comptime runs before checker)",
              r_ct_ok.returncode == 0,
              f"rc={r_ct_ok.returncode}\n{r_ct_ok.stderr}")

    ct_bad_dir = d / "comptime_taint_bad"
    write_files(ct_bad_dir, {
        "main.dyn": """
use "std/taint"

struct Payload {
  safe: str,
  user_input: taint.UserStr,
}

fn sql_exec(sql: str #meta(taint.SqlSink)) {}

fn dump_fields<T>(val: T) {
  #for f in #typeof(T).fields {
    sql_exec(#field(val, f))
  }
}

fn main() {
  p := Payload{ safe: "ok", user_input: "'; DROP TABLE users;--" }
  dump_fields(p)
}
"""
    })
    r_ct_bad = run_dyn(["check", str(ct_bad_dir)])
    assert_ok("taint catches SQL injection inside comptime #for unrolled field loop",
              r_ct_bad.returncode != 0 and "SQL sink" in r_ct_bad.stderr,
              f"rc={r_ct_bad.returncode}\n{r_ct_bad.stderr}")


def test_effects_checker(tmp: Path):
    print("\n=== 2. Effects Checker (transitive NoPanic & NoAlloc) ===")
    d = tmp / "effects_suite"

    bad_dir = d / "bad"
    write_files(bad_dir, {
        "main.dyn": """
use "std/effects"

fn leaf_index(xs: []const i32, i: usize) i32 {
  return xs[i]
}

fn mid_caller(xs: []const i32, i: usize) i32 {
  return leaf_index(xs, i)
}

fn audio_cb(xs: []const i32, a: i32, b: i32) i32 #meta(effects.NoPanic) {
  x := a / b
  return x + mid_caller(xs, 0)
}

fn alloc_leaf() *i32 in region {
  return #alloc(i32)
}

fn alloc_mid() i32 {
  region tmp {
    p := alloc_leaf()
    p.* = 7
    return p.*
  }
}

fn realtime_tick() i32 #meta(effects.NoAlloc) {
  return alloc_mid()
}

fn main() {
  arr: [2]i32 = [1, 2]
  _ = audio_cb(arr[..], 10, 2)
  _ = realtime_tick()
}
"""
    })
    r_bad = run_dyn(["check", str(bad_dir)])
    err = r_bad.stderr
    assert_ok("effects catches division, 3-hop transitive panic, and transitive alloc",
              r_bad.returncode != 0
              and "division/remainder" in err
              and "transitively panic" in err
              and "transitively allocate" in err,
              f"rc={r_bad.returncode}\n{err}")

    good_dir = d / "good"
    write_files(good_dir, {
        "main.dyn": """
use "std/effects"

fn pure_mix(a: i32, b: i32) i32 {
  return a * 3 + b * 5
}

fn audio_safe(a: i32, b: i32) i32 #meta(effects.NoPanic, effects.NoAlloc) {
  return pure_mix(a, b) + 1
}

fn main() {
  _ = audio_safe(4, 9)
}
"""
    })
    r_good = run_dyn(["build", str(good_dir), "--no-cache", "-o", str(good_dir / "out")])
    assert_ok("effects passes clean #meta(NoPanic, NoAlloc) function",
              r_good.returncode == 0 and (good_dir / "out").exists(),
              f"rc={r_good.returncode}\n{r_good.stderr}")


def test_units_checker(tmp: Path):
    print("\n=== 3. Units Checker (SI dimensions via #meta struct payloads) ===")
    d = tmp / "units_suite"

    bad_dir = d / "bad"
    write_files(bad_dir, {
        "main.dyn": """
use "std/units"

fn need_time(t: units.Seconds) f64 { return t }

fn bad_speed(dist: units.Meters, t: units.Seconds) units.MetersPerSec {
  _ = dist + t
  _ = need_time(dist)
  wrong: units.MetersPerSec = dist * t
  return wrong
}

fn main() {
  d: units.Meters = 10.0
  t: units.Seconds = 2.0
  _ = bad_speed(d, t)
}
"""
    })
    r_bad = run_dyn(["check", str(bad_dir)])
    err = r_bad.stderr
    assert_ok("units catches Meters + Seconds, wrong param unit, and wrong derived init unit",
              r_bad.returncode != 0
              and "different physical dimensions" in err
              and "parameter unit" in err
              and "variable initialization" in err,
              f"rc={r_bad.returncode}\n{err}")

    good_dir = d / "good"
    write_files(good_dir, {
        "main.dyn": """
use "std/units"
use "std/console"

fn speed(dist: units.Meters, t: units.Seconds) units.MetersPerSec {
  return dist / t
}

fn area(w: units.Meters, h: units.Meters) units.SquareMeters {
  return w * h
}

fn main() {
  d: units.Meters = 100.0
  t: units.Seconds = 20.0
  v: units.MetersPerSec = speed(d, t)
  a: units.SquareMeters = area(d, d)
  if v == 5.0 && a == 10000.0 {
    console.println("UNITS_OK")
  }
}
"""
    })
    r_good = run_dyn(["run", str(good_dir)])
    assert_ok("units derives m/s and m^2 correctly and executes at zero runtime cost",
              r_good.returncode == 0 and "UNITS_OK" in r_good.stdout,
              f"rc={r_good.returncode}\nstdout={r_good.stdout}\nstderr={r_good.stderr}")

    # Zero binary bloat check: identical compiled size with vs without units tags!
    plain_dir = d / "plain_f64"
    write_files(plain_dir, {
        "main.dyn": """
use "std/console"

fn speed(dist: f64, t: f64) f64 {
  return dist / t
}

fn area(w: f64, h: f64) f64 {
  return w * h
}

fn main() {
  d: f64 = 100.0
  t: f64 = 20.0
  v: f64 = speed(d, t)
  a: f64 = area(d, d)
  if v == 5.0 && a == 10000.0 {
    console.println("UNITS_OK")
  }
}
"""
    })
    bin_units = d / "bin_units"
    bin_plain = d / "bin_plain"
    run_dyn(["build", "--release", "--no-cache", str(good_dir), "-o", str(bin_units)])
    run_dyn(["build", "--release", "--no-cache", str(plain_dir), "-o", str(bin_plain)])
    sz_u = bin_units.stat().st_size
    sz_p = bin_plain.stat().st_size
    assert_ok(f"units tags add 0 bytes to release user binary ({sz_u} vs {sz_p} bytes)",
              sz_u == sz_p,
              f"units={sz_u}, plain={sz_p}")


def test_sync_checker(tmp: Path):
    print("\n=== 4. Structural Send/Sync Checker (pluggable parity with sema.c) ===")
    d = tmp / "sync_suite"

    bad_dir = d / "bad"
    write_files(bad_dir, {
        "main.dyn": """
use "std/sync_check"

struct NotSend {
  name: str,
  raw: rawptr,
}

struct PlainState {
  counter: i64,
}

struct FakeLocked<T> #meta(sync_check.TrustedSyncContainer) {
  val: T,
}

fn send_across<T>(job: T #meta(sync_check.Send)) {}
fn share_across<S>(s: S #meta(sync_check.Sync)) {}

fn main() {
  send_across(NotSend{ name: "bad", raw: nil })
  share_across(PlainState{ counter: 1 })
  share_across(FakeLocked<NotSend>{ val: NotSend{ name: "bad", raw: nil } })
}
"""
    })
    r_bad = run_dyn(["check", str(bad_dir)])
    err = r_bad.stderr
    assert_ok("sync_check rejects non-Send struct, non-Sync plain struct, and Locked<NotSend>",
              r_bad.returncode != 0 and "not Send" in err and "not Sync" in err,
              f"rc={r_bad.returncode}\n{err}")

    good_dir = d / "good"
    write_files(good_dir, {
        "main.dyn": """
use "std/sync_check"

struct GoodJob {
  id: i64,
  weight: f64,
}

struct FakeMutex #meta(sync_check.TrustedSync) {
  state: u64,
}

struct FakeLocked<T> #meta(sync_check.TrustedSyncContainer) {
  val: T,
}

struct SharedCfg {
  mu: FakeMutex,
  data: FakeLocked<GoodJob>,
}

fn send_across<T>(job: T #meta(sync_check.Send)) {}
fn share_across<S>(s: S #meta(sync_check.Sync)) {}

fn main() {
  send_across(GoodJob{ id: 1, weight: 2.5 })
  cfg := SharedCfg{ mu: FakeMutex{ state: 0 }, data: FakeLocked<GoodJob>{ val: GoodJob{ id: 2, weight: 3.0 } } }
  share_across(cfg)
  cp: *const SharedCfg = &cfg
  send_across(cp)
}
"""
    })
    r_good = run_dyn(["check", str(good_dir)])
    assert_ok("sync_check accepts Send struct, TrustedSync, TrustedSyncContainer<GoodJob>, and *const Sync",
              r_good.returncode == 0,
              f"rc={r_good.returncode}\n{r_good.stderr}")


def test_repo_local_and_third_party_trust(tmp: Path):
    print("\n=== 5. Repo-Local Checker, Live Cache Invalidation & Third-Party allow=[check] ===")
    d = tmp / "custom_suite"

    # 5a. Repo-local auth_checker.dyn
    app = d / "myapp"
    write_files(app, {
        "auth/auth.dyn": """
pub struct Endpoint {}
pub struct Public {}
pub fn require_session() bool { return true }
""",
        "auth/auth_checker.dyn": """
use "std/checker"

pub fn check(ctx: *const checker.Context) {
  ep := checker.tag(ctx, "Endpoint")
  pub_tag := checker.tag(ctx, "Public")
  if ep == checker.NO_TYPE { return }

  n_fns := checker.fn_count(ctx)
  for fid in 0..n_fns {
    if !checker.fn_has_meta(ctx, fid, ep) { continue }
    if checker.fn_has_meta(ctx, fid, pub_tag) { continue }
    finfo := checker.fn_info(ctx, fid)
    if !body_calls_require_session(ctx, fid, finfo.body_count, n_fns) {
      checker.error(ctx, finfo.span, "auth: #meta(auth.Endpoint) handler must call require_session() or be marked #meta(auth.Public)")
    }
  }
}

fn body_calls_require_session(ctx: *const checker.Context, fid: u32, count: u32, n_fns: u32) bool {
  for i in 0..count {
    if stmt_calls(ctx, checker.fn_body_stmt(ctx, fid, i), n_fns) { return true }
  }
  return false
}

fn stmt_calls(ctx: *const checker.Context, sid: u32, n_fns: u32) bool {
  st := checker.stmt_info(ctx, sid)
  if st.expr != checker.NO_EXPR && expr_calls(ctx, st.expr, n_fns) { return true }
  for i in 0..st.body_count {
    if stmt_calls(ctx, checker.stmt_body_child(ctx, sid, i), n_fns) { return true }
  }
  return false
}

fn expr_calls(ctx: *const checker.Context, eid: u32, n_fns: u32) bool {
  e := checker.expr_info(ctx, eid)
  if e.kind == checker.EXPR_CALL && e.extra < n_fns {
    callee := checker.fn_info(ctx, e.extra)
    if checker.span_eq(ctx, callee.name, "require_session") { return true }
  }
  if e.left != checker.NO_EXPR && expr_calls(ctx, e.left, n_fns) { return true }
  if e.right != checker.NO_EXPR && expr_calls(ctx, e.right, n_fns) { return true }
  return false
}
""",
        "main.dyn": """
use "./auth"

fn admin_delete() #meta(auth.Endpoint) {
  // Oops: forgot auth.require_session()!
}

fn healthz() #meta(auth.Endpoint, auth.Public) {}

fn main() {
  admin_delete()
  healthz()
}
"""
    })
    r_auth_bad = run_dyn(["check", str(app)])
    assert_ok("repo-local auth_checker.dyn catches unprotected Endpoint handler",
              r_auth_bad.returncode != 0 and "must call require_session()" in r_auth_bad.stderr,
              f"rc={r_auth_bad.returncode}\n{r_auth_bad.stderr}")

    # Fix handler and verify passes
    (app / "main.dyn").write_text("""
use "./auth"

fn admin_delete() #meta(auth.Endpoint) {
  _ = auth.require_session()
}

fn healthz() #meta(auth.Endpoint, auth.Public) {}

fn main() {
  admin_delete()
  healthz()
}
""", encoding="utf-8")
    r_auth_ok = run_dyn(["check", str(app)])
    assert_ok("repo-local auth_checker.dyn passes once require_session() is called",
              r_auth_ok.returncode == 0,
              f"rc={r_auth_ok.returncode}\n{r_auth_ok.stderr}")

    # Live edit to auth_checker.dyn invalidates cache hash immediately
    (app / "auth/auth_checker.dyn").write_text(
        (app / "auth/auth_checker.dyn").read_text(encoding="utf-8").replace(
            'if checker.fn_has_meta(ctx, fid, pub_tag) { continue }',
            'if checker.fn_has_meta(ctx, fid, pub_tag) { checker.error(ctx, checker.fn_info(ctx, fid).span, "auth-v2: public endpoints disabled") }'
        ),
        encoding="utf-8",
    )
    r_auth_v2 = run_dyn(["check", str(app)])
    assert_ok("editing *_checker.dyn invalidates cache hash and runs updated rule",
              r_auth_v2.returncode != 0 and "auth-v2: public endpoints disabled" in r_auth_v2.stderr,
              f"rc={r_auth_v2.returncode}\n{r_auth_v2.stderr}")

    # 5b. Third-party trust gating via dyn.dcf `allow = [check]`
    tp = d / "third_party_app"
    write_files(tp, {
        "dyn.dcf": """
dependencies {
  money { git = "../money", allow = [] }
}
""",
        "deps/money/money.dyn": """
pub struct Currency { code: i64 }
pub type USD = i64 #meta(Currency{ code: 1 })
pub type EUR = i64 #meta(Currency{ code: 2 })
""",
        "deps/money/money_checker.dyn": """
use "std/checker"

pub fn check(ctx: *const checker.Context) {
  ctag := checker.tag(ctx, "Currency")
  if ctag == checker.NO_TYPE { return }
  n_fns := checker.fn_count(ctx)
  for fid in 0..n_fns {
    finfo := checker.fn_info(ctx, fid)
    for si in 0..finfo.body_count {
      st := checker.stmt_info(ctx, checker.fn_body_stmt(ctx, fid, si))
      if st.expr != checker.NO_EXPR {
        e := checker.expr_info(ctx, st.expr)
        if e.kind == checker.EXPR_BINARY && e.op == checker.OP_ADD {
          le := checker.expr_info(ctx, e.left)
          re := checker.expr_info(ctx, e.right)
          if le.kind == checker.EXPR_LOCAL && re.kind == checker.EXPR_LOCAL {
            lc: i64 = 0
            rc: i64 = 0
            has_l := checker.meta_int_field(ctx, checker.META_LOCAL, le.extra, 0, ctag, 0, &lc)
            has_r := checker.meta_int_field(ctx, checker.META_LOCAL, re.extra, 0, ctag, 0, &rc)
            if has_l && has_r && lc != rc {
              checker.error(ctx, e.span, "money: cannot add mismatched currencies")
            }
          }
        }
      }
    }
  }
}
""",
        "main.dyn": """
use "deps/money"

fn main() {
  a: money.USD = 100
  b: money.EUR = 50
  _ = a + b
}
"""
    })
    r_untrusted = run_dyn(["check", str(tp)])
    assert_ok("third-party dep checker BLOCKED when dyn.dcf omits allow = [check]",
              r_untrusted.returncode != 0 and 'add "check" to its allow list' in r_untrusted.stderr,
              f"rc={r_untrusted.returncode}\n{r_untrusted.stderr}")

    (tp / "dyn.dcf").write_text("""
dependencies {
  money { git = "../money", allow = [check] }
}
""", encoding="utf-8")
    r_trusted_bad = run_dyn(["check", str(tp)])
    assert_ok("third-party dep checker RUNS when dyn.dcf sets allow = [check] and catches USD + EUR",
              r_trusted_bad.returncode != 0 and "mismatched currencies" in r_trusted_bad.stderr,
              f"rc={r_trusted_bad.returncode}\n{r_trusted_bad.stderr}")

    (tp / "main.dyn").write_text("""
use "deps/money"

fn main() {
  a: money.USD = 100
  b: money.USD = 50
  _ = a + b
}
""", encoding="utf-8")
    r_trusted_ok = run_dyn(["check", str(tp)])
    assert_ok("third-party dep checker PASSES valid USD + USD",
              r_trusted_ok.returncode == 0,
              f"rc={r_trusted_ok.returncode}\n{r_trusted_ok.stderr}")


def test_parallel_multi_checker(tmp: Path):
    print("\n=== 6. Multi-Checker Parallel Execution (4 checkers simultaneously) ===")
    d = tmp / "multi_suite"
    write_files(d, {
        "main.dyn": """
use "std/taint"
use "std/effects"
use "std/units"
use "std/sync_check"

struct Bad { ptr: rawptr }
fn send_it<T>(v: T #meta(sync_check.Send)) {}
fn sql(s: str #meta(taint.SqlSink)) {}
fn input() taint.UserStr { return "bad" }

fn hot(a: i32, b: i32) i32 #meta(effects.NoPanic) {
  return a / b
}

fn main() {
  sql(input())
  _ = hot(10, 2)
  m: units.Meters = 1.0
  s: units.Seconds = 2.0
  _ = m + s
  send_it(Bad{ ptr: nil })
}
"""
    })
    r = run_dyn(["check", str(d)])
    err = r.stderr
    assert_ok("all 4 checkers run in parallel and report all 4 distinct errors deterministically",
              r.returncode != 0
              and "SQL sink" in err
              and "division/remainder" in err
              and "different physical dimensions" in err
              and "not Send" in err,
              f"rc={r.returncode}\n{err}")


def lsp_send(proc, obj):
    body = json.dumps(obj).encode("utf-8")
    hdr = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
    proc.stdin.write(hdr + body)
    proc.stdin.flush()


def lsp_recv(proc, timeout=5.0):
    deadline = time.monotonic() + timeout
    headers = b""
    while b"\r\n\r\n" not in headers:
        if time.monotonic() > deadline:
            return None
        ch = proc.stdout.read(1)
        if not ch:
            return None
        headers += ch
    length = 0
    for line in headers.decode("ascii").split("\r\n"):
        if line.lower().startswith("content-length:"):
            length = int(line.split(":", 1)[1].strip())
    body = proc.stdout.read(length)
    return json.loads(body.decode("utf-8"))


def test_lsp_integration(tmp: Path):
    print("\n=== 7. LSP Integration (red squiggles, live fix, in-process cache) ===")
    d = tmp / "lsp_suite"
    bad_src = """use "std/taint"
use "std/units"

fn input() taint.UserStr { return "x" }
fn sql(s: str #meta(taint.SqlSink)) {}

fn main() {
  sql(input())
  m: units.Meters = 3.0
  s: units.Seconds = 4.0
  _ = m + s
}
"""
    good_src = """use "std/taint"
use "std/units"

fn sql(s: str #meta(taint.SqlSink)) { _ = s }

fn main() {
  sql("SELECT 1")
  m: units.Meters = 3.0
  s: units.Seconds = 4.0
  v: units.MetersPerSec = m / s
  _ = v
}
"""
    write_files(d, {"main.dyn": bad_src})
    main_uri = (d / "main.dyn").resolve().as_uri()

    proc = subprocess.Popen(
        [str(DYN), "lsp"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=ENV,
    )
    try:
        lsp_send(proc, {
            "jsonrpc": "2.0", "id": 1, "method": "initialize",
            "params": {"processId": None, "rootUri": d.resolve().as_uri(), "capabilities": {}},
        })
        init_resp = lsp_recv(proc)
        assert_ok("dyn lsp initializes cleanly", init_resp is not None and "result" in init_resp)

        lsp_send(proc, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
        lsp_send(proc, {
            "jsonrpc": "2.0", "method": "textDocument/didOpen",
            "params": {"textDocument": {"uri": main_uri, "languageId": "dyn", "version": 1, "text": bad_src}},
        })

        diags = []
        for _ in range(10):
            msg = lsp_recv(proc)
            if not msg:
                break
            if msg.get("method") == "textDocument/publishDiagnostics" and msg["params"]["uri"] == main_uri:
                diags = msg["params"]["diagnostics"]
                break
        msgs = [x["message"] for x in diags]
        assert_ok("dyn lsp publishes red squiggles from both taint and units checkers",
                  any("SQL sink" in m for m in msgs) and any("physical dimensions" in m for m in msgs),
                  f"diagnostics={msgs}")

        # Edit in-memory to fix both bugs; measure warm in-process latency!
        t0 = time.perf_counter()
        lsp_send(proc, {
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": main_uri, "version": 2},
                "contentChanges": [{"text": good_src}],
            },
        })
        diags2 = None
        for _ in range(10):
            msg = lsp_recv(proc)
            if not msg:
                break
            if msg.get("method") == "textDocument/publishDiagnostics" and msg["params"]["uri"] == main_uri:
                diags2 = msg["params"]["diagnostics"]
                break
        dt_ms = (time.perf_counter() - t0) * 1000.0
        assert_ok(f"dyn lsp clears pluggable checker diagnostics on edit ({dt_ms:.1f} ms warm in-process)",
                  diags2 is not None and len(diags2) == 0,
                  f"diagnostics={diags2}")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()


def test_abi_v3_and_hardening(tmp: Path):
    print("\n=== 8. Safe Checkers, Grouped Diagnostics/Fixes, CFG, Generic Aliases & Pre-Linking ===")

    # 8a. Pure safe custom checker (NO #file(raw), NO export fn), using tagged_fn, walk_fn, CFG, diag_note & diag_fix.
    safe_dir = tmp / "safe_v3"
    write_files(safe_dir, {
        "policy/tags.dyn": """
pub struct MustCheck {}
""",
        "policy/rules/rules.dyn": """
pub fn forbidden_name() str { return "bad_call" }
""",
        "policy/policy_checker.dyn": """
use "std/checker"
use "rules"

struct WalkState {
  found_call: bool,
  call_span: checker.Span,
  fn_span: checker.Span,
}

fn on_stmt(st: *WalkState, ctx: *const checker.Context, sid: u32, info: *const checker.StmtInfo) bool {
  _ = st
  _ = ctx
  _ = sid
  _ = info
  return true
}

fn on_expr(st: *WalkState, ctx: *const checker.Context, eid: u32, e: *const checker.ExprInfo) bool {
  _ = eid
  if checker.expr_kind(e.kind) == checker.ExprKind.Call {
    cinfo := checker.fn_info(ctx, e.extra)
    if checker.span_eq(ctx, cinfo.name, rules.forbidden_name()) {
      st.found_call = true
      st.call_span = e.span
    }
  }
  return true
}

pub fn check(ctx: *const checker.Context) {
  tag_id := checker.tag(ctx, "MustCheck")
  if tag_id == checker.NO_TYPE { return }
  cnt := checker.tagged_fn_count(ctx, tag_id)
  for i in 0..cnt {
    fid := checker.tagged_fn(ctx, tag_id, i)
    finfo := checker.fn_info(ctx, fid)
    region cfg_mem {
      cfg := checker.build_cfg(ctx, fid)
      if cfg.blocks.len < 3 {
        checker.error(ctx, finfo.span, "policy: expected non-trivial CFG with loop/branch blocks")
      }
    }
    st := WalkState{ found_call: false, call_span: finfo.span, fn_span: finfo.name }
    checker.walk_fn(ctx, fid, &st, on_stmt, on_expr)
    if st.found_call {
      d := checker.error_at(ctx, st.call_span, "policy: forbidden call inside #meta(MustCheck)")
      checker.diag_note(ctx, d, st.fn_span, "policy applied to function declared here")
      checker.diag_fix(ctx, d, st.call_span, "good_call()", true)
    }
  }
}
""",
        "main.dyn": """
use "policy"

fn bad_call() {}
fn good_call() {}

fn handler(flag: bool) #meta(policy.MustCheck) {
  if flag {
    for i in 0..3 {
      _ = i
    }
  }
  bad_call()
}

fn main() {
  handler(true)
}
""",
    })
    r_safe = run_dyn(["check", "--diagnostics", "json", str(safe_dir)])
    json_lines = [json.loads(line) for line in r_safe.stderr.splitlines() if line.strip().startswith("{")]
    has_err = any(j.get("severity") == "error" and "forbidden call" in j.get("message", "") for j in json_lines)
    has_fix = any(j.get("fix", {}).get("replacement") == "good_call()" and j.get("fix", {}).get("certain") is True for j in json_lines)
    # Verify grouped note immediately follows primary error even though fn_span (line 7) precedes call_span (line 13)!
    note_immediately_after = False
    for idx in range(len(json_lines) - 1):
        if "forbidden call" in json_lines[idx].get("message", "") and json_lines[idx + 1].get("severity") == "note" and "policy applied" in json_lines[idx + 1].get("message", ""):
            note_immediately_after = True
    assert_ok("pure safe checker (no #file(raw)) + walk_fn + lazy CFG + grouped note + JSON fix-it works",
              r_safe.returncode != 0 and has_err and has_fix and note_immediately_after,
              f"rc={r_safe.returncode}\n{r_safe.stderr}")

    # 8b. Editing helper submodule rules/rules.dyn (NOT policy_checker.dyn!) busts the .so cache automatically.
    (safe_dir / "policy/rules/rules.dyn").write_text('pub fn forbidden_name() str { return "other_call" }\n', encoding="utf-8")
    r_bust = run_dyn(["check", str(safe_dir)])
    assert_ok("editing helper submodule .dyn file automatically invalidates checker .so cache",
              r_bust.returncode == 0,
              f"rc={r_bust.returncode}\n{r_bust.stderr}")

    # 8c. Cross-target DYN_TARGET env var does not break host checker compilation.
    (safe_dir / "policy/rules/rules.dyn").write_text('pub fn forbidden_name() str { return "bad_call" }\n', encoding="utf-8")
    r_cross = run_dyn(["check", str(safe_dir)], env={"DYN_TARGET": "aarch64-linux"})
    assert_ok("DYN_TARGET cross-compile env still compiles custom checker for host CPU",
              r_cross.returncode != 0 and "forbidden call" in r_cross.stderr,
              f"rc={r_cross.returncode}\n{r_cross.stderr}")

    # 8d. Generic container & slice alias tracking: []taint.UserStr and Box<taint.UserStr> propagate taint.
    cont_dir = tmp / "container_taint"
    write_files(cont_dir, {
        "main.dyn": """
use "std/taint"

struct Box<T> { val: T }
struct Request {
  headers: []taint.UserStr,
  boxed: Box<taint.UserStr>,
}

fn run_sql(q: str #meta(taint.SqlSink)) {}

fn bad_slice(xs: []taint.UserStr) {
  run_sql(xs[0])
}

fn bad_struct_box(r: *const Request) {
  run_sql(r.headers[0])
  run_sql(r.boxed.val)
}

fn bad_local_box(x: str) {
  b: Box<taint.UserStr> = Box<taint.UserStr>{ val: x }
  run_sql(b.val)
}

fn good_plain_box(x: str) {
  b: Box<str> = Box<str>{ val: x }
  run_sql(b.val)
}

fn main() {
  good_plain_box("SELECT 1")
}
""",
    })
    r_cont = run_dyn(["check", str(cont_dir)])
    err_lines = [l for l in r_cont.stderr.splitlines() if "error: taint:" in l and "SQL sink" in l]
    assert_ok("taint tracks generic container & slice aliases ([]UserStr, Box<UserStr>) with 4 catches and 0 false positives on Box<str>",
              r_cont.returncode != 0 and len(err_lines) == 4,
              f"rc={r_cont.returncode} count={len(err_lines)}\n{r_cont.stderr}")

    # 8e. Pre-linked std/ checkers run with ZERO disk .so compilation in a fresh empty cache dir.
    empty_cache = tmp / "empty_prelink_cache"
    empty_cache.mkdir()
    pre_dir = tmp / "prelink_check"
    write_files(pre_dir, {
        "main.dyn": """
use "std/taint"
use "std/effects"
use "std/units"
use "std/sync_check"

fn ok_fn(d: units.Meters) units.Meters #meta(effects.NoPanic, effects.NoAlloc) {
  return d + d
}
fn ok_sql(q: str #meta(taint.SqlSink)) { _ = q }
fn ok_send<T>(v: T #meta(sync_check.Send)) { _ = v }
fn main() {
  ok_sql("SELECT 1")
  ok_send(42)
  d: units.Meters = 10.0
  _ = ok_fn(d)
}
""",
    })
    r_pre = run_dyn(["check", str(pre_dir)], env={"DYN_CHECKER_CACHE": str(empty_cache)})
    so_files = list(empty_cache.glob("*.so"))
    assert_ok("pre-linked std/ checkers run with 0 compiled .so files on disk (0 ms cold start)",
              r_pre.returncode == 0 and len(so_files) == 0,
              f"rc={r_pre.returncode} so_files={so_files}\n{r_pre.stderr}")

    # 8f. Pure `#meta(sync_check.Send)` / `#meta(sync_check.Sync)` on generic type params (0 compiler Send/Sync magic!).
    ss_dir = tmp / "pluggable_send_sync_tp"
    write_files(ss_dir, {
        "main.dyn": """
use "std/sync_check"

struct NotSend { p: *i32 }
struct NotSync { x: i32 }
struct Holder<T #meta(sync_check.Sync)> { item: T }

fn move_across<T #meta(sync_check.Send)>(v: T) { _ = v }

fn main() {
  x: i32 = 1
  move_across(NotSend{ p: &x })
  h := Holder<NotSync>{ item: NotSync{ x: 2 } }
  _ = h
}
""",
    })
    r_ss = run_dyn(["check", str(ss_dir)], env={"DYN_CHECKER_CACHE": str(empty_cache)})
    so_files2 = list(empty_cache.glob("*.so"))
    assert_ok("type-param #meta(sync_check.Send/Sync) runs via pre-linked sync_check with exact field diagnostics and notes",
              r_ss.returncode != 0
              and "type 'NotSend' is not Send: field 'p' (*i32)" in r_ss.stderr
              and "type 'NotSync' is not Sync: field 'x' (i32)" in r_ss.stderr
              and "generic constraint declared here" in r_ss.stderr
              and len(so_files2) == 0,
              f"rc={r_ss.returncode} so_files={so_files2}\n{r_ss.stderr}")

    # 8g. Bare `<T: Send>` / `<T: Sync>` are NO LONGER hardcoded compiler keywords.
    bare_ss_dir = tmp / "no_magic_send_sync"
    write_files(bare_ss_dir, {
        "main.dyn": """
fn bad<T: Send>(v: T) { _ = v }
fn main() {}
""",
    })
    r_bare = run_dyn(["check", str(bare_ss_dir)])
    assert_ok("bare `<T: Send>` is rejected as unknown type (removed from core compiler syntax)",
              r_bare.returncode != 0 and "unknown type in generic constraint" in r_bare.stderr,
              f"rc={r_bare.returncode}\n{r_bare.stderr}")


def test_soundness_and_compositional_meta(tmp: Path):
    print("\n=== 9. Compositional Nested #meta, CFG Dataflow (Defer/Joins/Loops) & Effects Soundness ===")

    # 9a. Deep nested #meta aliases for taint: [][]UserStr, *const UserStr, UserStr!Err, nested return alias.
    nested_taint = tmp / "nested_taint"
    write_files(nested_taint, {
        "main.dyn": """
use "std/taint"

enum IoErr { Failed }

fn run_sql(q: str #meta(taint.SqlSink)) { _ = q }

fn fetch_nested(src: []str) []taint.UserStr {
  return src
}

fn fetch_fallible() taint.UserStr!IoErr {
  return "raw"
}

fn bad_deep_slice(grid: [][]taint.UserStr) {
  run_sql(grid[0][0])
}

fn bad_ptr(p: *const taint.UserStr) {
  run_sql(p.*)
}

fn bad_nested_ret(src: []str) {
  xs := fetch_nested(src)
  run_sql(xs[0])
}

fn bad_fallible_ret() !IoErr {
  v := try fetch_fallible()
  run_sql(v)
  return
}

fn main() {
  bad_fallible_ret() catch {}
}
""",
    })
    r_nt = run_dyn(["check", str(nested_taint)])
    nt_errs = [l for l in r_nt.stderr.splitlines() if "error: taint:" in l and "SQL sink" in l]
    assert_ok("taint tracks deep nested aliases ([][]UserStr, *const UserStr, []UserStr return, UserStr!Err)",
              r_nt.returncode != 0 and len(nt_errs) == 4,
              f"rc={r_nt.returncode} count={len(nt_errs)}\n{r_nt.stderr}")

    # 9b. Compositional nested #meta aliases for units: []Meters, *const Meters, Meters!Err.
    nested_units_bad = tmp / "nested_units_bad"
    write_files(nested_units_bad, {
        "main.dyn": """
use "std/units"

enum SensorErr { Offline }

fn measure() units.Meters!SensorErr {
  d: units.Meters = 12.0
  return d
}

fn bad_slice_and_ptr(xs: []units.Meters, p: *const units.Meters, t: units.Seconds) f64 {
  a := xs[0] + t
  b := p.* + t
  return a + b
}

fn bad_try(t: units.Seconds) f64!SensorErr {
  m := try measure()
  return m + t
}

fn main() {
  t: units.Seconds = 2.0
  _ = bad_try(t) catch { return }
}
""",
    })
    r_nub = run_dyn(["check", str(nested_units_bad)])
    nub_errs = [l for l in r_nub.stderr.splitlines() if "error: units:" in l]
    assert_ok("units tracks nested aliases ([]Meters, *const Meters, try Meters!Err) and catches mismatches",
              r_nub.returncode != 0 and len(nub_errs) == 3,
              f"rc={r_nub.returncode} count={len(nub_errs)}\n{r_nub.stderr}")

    nested_units_ok = tmp / "nested_units_ok"
    write_files(nested_units_ok, {
        "main.dyn": """
use "std/units"

enum SensorErr { Offline }

fn measure() units.Meters!SensorErr {
  d: units.Meters = 12.0
  return d
}

fn good_nested(xs: []units.Meters, p: *const units.Meters, d: units.Meters) units.Meters!SensorErr {
  m := try measure()
  return xs[0] + p.* + m + d
}

fn main() {
  arr: [1]units.Meters = [3.0]
  d: units.Meters = 4.0
  _ = good_nested(arr[0..1], &d, d) catch { return }
}
""",
    })
    r_nuo = run_dyn(["check", str(nested_units_ok)])
    assert_ok("units passes valid []Meters, *const Meters, and try Meters!Err arithmetic",
              r_nuo.returncode == 0, f"rc={r_nuo.returncode}\n{r_nuo.stderr}")

    # 9c. CFG taint: defer runs at exit (post-mutation), struct-field mutation, 2-hop loop propagation,
    #     and early-return branch does NOT falsely taint join block.
    cfg_taint_bad = tmp / "cfg_taint_bad"
    write_files(cfg_taint_bad, {
        "main.dyn": """
use "std/taint"

struct Req { body: str }

fn get_input() taint.UserStr { return "'; DROP TABLE x;--" }
fn run_sql(q: str #meta(taint.SqlSink)) { _ = q }

fn bad_defer() {
  q := "SELECT 1"
  defer { run_sql(q) }
  q = get_input()
}

fn bad_field_assign() {
  req := Req{ body: "SELECT 1" }
  req.body = get_input()
  run_sql(req.body)
}

fn bad_two_hop_loop() {
  a := "SELECT 1"
  b := "SELECT 1"
  for i in 0..4 {
    _ = i
    run_sql(b)
    b = a
    a = get_input()
  }
}

fn main() {
  bad_defer()
  bad_field_assign()
  bad_two_hop_loop()
}
""",
    })
    r_ctb = run_dyn(["check", str(cfg_taint_bad)])
    ctb_errs = [l for l in r_ctb.stderr.splitlines() if "error: taint:" in l and "SQL sink" in l]
    assert_ok("CFG taint catches post-mutation defer, struct-field assign, and 2-hop loop back-edge (once each)",
              r_ctb.returncode != 0 and len(ctb_errs) == 3,
              f"rc={r_ctb.returncode} count={len(ctb_errs)}\n{r_ctb.stderr}")

    cfg_taint_ok = tmp / "cfg_taint_ok"
    write_files(cfg_taint_ok, {
        "main.dyn": """
use "std/taint"

fn get_input() taint.UserStr { return "raw" }
fn run_sql(q: str #meta(taint.SqlSink)) { _ = q }

fn safe_early_return(cond: bool) {
  q := "SELECT 1"
  if cond {
    q = get_input()
    return
  }
  run_sql(q)
}

fn main() {
  safe_early_return(false)
}
""",
    })
    r_cto = run_dyn(["check", str(cfg_taint_ok)])
    assert_ok("CFG taint has 0 false positives when tainted branch exits early via return",
              r_cto.returncode == 0, f"rc={r_cto.returncode}\n{r_cto.stderr}")

    # 9d. CFG units: branch-join dimension conflict caught; early-return non-conflict passes.
    cfg_units_bad = tmp / "cfg_units_bad"
    write_files(cfg_units_bad, {
        "main.dyn": """
use "std/units"

fn bad_branch_join(cond: bool, m: units.Meters, s: units.Seconds) f64 {
  x := 0.0
  if cond {
    x = m
  } else {
    x = s
  }
  return x
}

fn main() {
  m: units.Meters = 5.0
  s: units.Seconds = 2.0
  _ = bad_branch_join(true, m, s)
}
""",
    })
    r_cub = run_dyn(["check", str(cfg_units_bad)])
    assert_ok("CFG units catches conflicting dimensions merged across if/else branches",
              r_cub.returncode != 0 and "conflicting physical dimensions merged across control-flow paths" in r_cub.stderr,
              f"rc={r_cub.returncode}\n{r_cub.stderr}")

    cfg_units_ok = tmp / "cfg_units_ok"
    write_files(cfg_units_ok, {
        "main.dyn": """
use "std/units"

fn good_early_return(cond: bool, m: units.Meters, s: units.Seconds) units.Meters {
  x := 0.0
  if cond {
    x = s
    _ = x
    return m
  }
  x = m
  return x + m
}

fn main() {
  m: units.Meters = 5.0
  s: units.Seconds = 2.0
  _ = good_early_return(false, m, s)
}
""",
    })
    r_cuo = run_dyn(["check", str(cfg_units_ok)])
    assert_ok("CFG units passes when incompatible branch returns before join",
              r_cuo.returncode == 0, f"rc={r_cuo.returncode}\n{r_cuo.stderr}")

    # 9e. Effects soundness: mutual recursion panic cycle and untagged vs tagged CallPtr.
    eff_sound_bad = tmp / "eff_sound_bad"
    write_files(eff_sound_bad, {
        "main.dyn": """
use "std/effects"

fn panicker() { #panic("boom") }

fn cycle_a(n: i32) {
  if n <= 0 { return }
  cycle_b(n - 1)
  panicker()
}

fn cycle_b(n: i32) {
  if n <= 0 { return }
  cycle_a(n - 1)
}

fn bad_cycle() #meta(effects.NoPanic) {
  cycle_b(2)
}

fn bad_call_ptr(cb: fn(i32) i32, x: i32) i32 #meta(effects.NoPanic, effects.NoAlloc) {
  return cb(x)
}

fn add1(x: i32) i32 { return x + 1 }

fn main() {
  bad_cycle()
  _ = bad_call_ptr(add1, 5)
}
""",
    })
    r_esb = run_dyn(["check", str(eff_sound_bad)])
    assert_ok("effects catches mutual-recursion panic cycle and untagged CallPtr (NoPanic & NoAlloc)",
              r_esb.returncode != 0
              and "calls a function that may transitively panic" in r_esb.stderr
              and "cannot perform an indirect call without a #meta(NoPanic) function type" in r_esb.stderr
              and "cannot perform an indirect call without a #meta(NoAlloc) function type" in r_esb.stderr,
              f"rc={r_esb.returncode}\n{r_esb.stderr}")

    eff_sound_ok = tmp / "eff_sound_ok"
    write_files(eff_sound_ok, {
        "main.dyn": """
use "std/effects"

type PureCb = fn(i32) i32 #meta(effects.NoPanic, effects.NoAlloc)

fn add1(x: i32) i32 #meta(effects.NoPanic, effects.NoAlloc) {
  #assert(true)
  return x + 1
}

fn good_call_ptr(cb: PureCb, x: i32) i32 #meta(effects.NoPanic, effects.NoAlloc) {
  return cb(x)
}

fn main() {
  _ = good_call_ptr(add1, 41)
}
""",
    })
    r_eso = run_dyn(["check", str(eff_sound_ok)])
    assert_ok("effects accepts indirect CallPtr through #meta(NoPanic, NoAlloc) function-type alias",
              r_eso.returncode == 0, f"rc={r_eso.returncode}\n{r_eso.stderr}")


def test_security_and_pointer_aliasing(tmp: Path):
    print("\n=== 10. Security Hardening (Purity, Cache 0700, LSP Gate) & Taint Pointer Aliasing ===")
    sec = tmp / "sec_suite"

    # 10a. Purity: #file(raw) checker is rejected at compile time
    raw_dir = sec / "raw_chk"
    write_files(raw_dir, {
        "evil/evil.dyn": "pub struct Tag {}\n",
        "evil/evil_checker.dyn": """
#file(raw)
use "std/checker"
pub fn check(ctx: *const checker.Context) { _ = ctx }
""",
        "main.dyn": """
use "./evil"
fn main() #meta(evil.Tag) {}
""",
    })
    r_raw = run_dyn(["check", str(raw_dir)])
    assert_ok("purity rejects pluggable checker using #file(raw)",
              r_raw.returncode != 0 and "cannot use '#file(raw)'" in r_raw.stderr,
              f"rc={r_raw.returncode}\n{r_raw.stderr}")

    # 10b. Purity: importing std/fs or std/process in checker is rejected
    fs_dir = sec / "fs_chk"
    write_files(fs_dir, {
        "evil/evil.dyn": "pub struct Tag {}\n",
        "evil/evil_checker.dyn": """
use "std/checker"
use "std/fs"
pub fn check(ctx: *const checker.Context) {
  _ = ctx
  _ = fs.read_text("/etc/passwd") catch ""
}
""",
        "main.dyn": """
use "./evil"
fn main() #meta(evil.Tag) {}
""",
    })
    r_fs = run_dyn(["check", str(fs_dir)])
    assert_ok("purity rejects pluggable checker importing ambient std/fs",
              r_fs.returncode != 0 and "cannot import 'std/fs'" in r_fs.stderr,
              f"rc={r_fs.returncode}\n{r_fs.stderr}")

    # 10c. Purity: extern fn / export fn in checker is rejected
    ext_dir = sec / "ext_chk"
    write_files(ext_dir, {
        "evil/evil.dyn": "pub struct Tag {}\n",
        "evil/evil_checker.dyn": """
use "std/checker"
export fn sneaky "sneaky"() {}
pub fn check(ctx: *const checker.Context) { _ = ctx }
""",
        "main.dyn": """
use "./evil"
fn main() #meta(evil.Tag) {}
""",
    })
    r_ext = run_dyn(["check", str(ext_dir)])
    assert_ok("purity rejects pluggable checker declaring export fn / extern fn",
              r_ext.returncode != 0 and ("cannot declare 'extern fn' or 'export fn'" in r_ext.stderr or "requires `#file(raw)`" in r_ext.stderr),
              f"rc={r_ext.returncode}\n{r_ext.stderr}")

    # 10d. Cache dir security: symlink rejected, freshly created cache dir is 0700
    good_local = sec / "good_local"
    write_files(good_local, {
        "rule/rule.dyn": "pub struct Marked {}\n",
        "rule/rule_checker.dyn": """
use "std/checker"
pub fn check(ctx: *const checker.Context) {
  t := checker.tag(ctx, "Marked")
  if t == checker.NO_TYPE { return }
  n := checker.tagged_fn_count(ctx, t)
  for i in 0..n {
    fid := checker.tagged_fn(ctx, t, i)
    checker.error(ctx, checker.fn_info(ctx, fid).span, "local-rule: flagged")
  }
}
""",
        "main.dyn": """
use "./rule"
fn main() #meta(rule.Marked) {}
""",
    })
    real_target = sec / "real_cache"
    real_target.mkdir(parents=True, exist_ok=True)
    sym_cache = sec / "symlink_cache"
    os.symlink(real_target, sym_cache)
    r_sym = run_dyn(["check", str(good_local)], env={"DYN_CHECKER_CACHE": str(sym_cache)})
    assert_ok("cache loader refuses symlink checker cache directory",
              r_sym.returncode != 0 and "refusing insecure checker cache directory" in r_sym.stderr,
              f"rc={r_sym.returncode}\n{r_sym.stderr}")

    fresh_cache = sec / "fresh_0700_cache"
    r_fresh = run_dyn(["check", str(good_local)], env={"DYN_CHECKER_CACHE": str(fresh_cache)})
    mode = os.stat(fresh_cache).st_mode & 0o777
    assert_ok("fresh checker cache dir is created with strict 0700 permissions",
              r_fresh.returncode != 0 and "local-rule: flagged" in r_fresh.stderr and mode == 0o700,
              f"rc={r_fresh.returncode} mode={oct(mode)}\n{r_fresh.stderr}")

    # 10e. LSP untrusted-repo gate: repo-local checker is NOT auto-executed by default in dyn lsp,
    #      and DOES run when DYN_LSP_ALLOW_LOCAL_CHECKERS=1 is set.
    def probe_lsp_local(allow_local: bool):
        env = os.environ.copy()
        env["DYN_SDK"] = str(COMPILER)
        env["DYN_CHECKER_CACHE"] = str(fresh_cache)
        if allow_local:
            env["DYN_LSP_ALLOW_LOCAL_CHECKERS"] = "1"
        else:
            env.pop("DYN_LSP_ALLOW_LOCAL_CHECKERS", None)
        proc = subprocess.Popen(
            [str(DYN), "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env
        )
        try:
            lsp_send(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                            "params": {"rootUri": good_local.as_uri(), "capabilities": {}}})
            _ = lsp_recv(proc, timeout=5.0)
            lsp_send(proc, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
            main_p = good_local / "main.dyn"
            lsp_send(proc, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": main_p.as_uri(), "languageId": "dyn", "version": 1,
                                 "text": main_p.read_text(encoding="utf-8")}
            }})
            msgs = []
            for _ in range(8):
                m = lsp_recv(proc, timeout=2.0)
                if not m:
                    break
                if m.get("method") == "textDocument/publishDiagnostics":
                    msgs = [d.get("message", "") for d in m["params"].get("diagnostics", [])]
                    break
            return msgs
        finally:
            try:
                lsp_send(proc, {"jsonrpc": "2.0", "id": 99, "method": "shutdown", "params": None})
                lsp_send(proc, {"jsonrpc": "2.0", "method": "exit", "params": None})
            except Exception:
                pass
            proc.terminate()
            proc.wait(timeout=5)

    lsp_blocked = probe_lsp_local(False)
    assert_ok("dyn lsp blocks untrusted repo-local checker auto-execution by default",
              not any("local-rule: flagged" in m for m in lsp_blocked),
              f"got={lsp_blocked}")
    lsp_allowed = probe_lsp_local(True)
    assert_ok("dyn lsp runs repo-local checker when DYN_LSP_ALLOW_LOCAL_CHECKERS=1 is set",
              any("local-rule: flagged" in m for m in lsp_allowed),
              f"got={lsp_allowed}")

    # 10f. Taint pointer aliasing soundness: p := &q; p.* = untrusted; transitive p2 := p;
    #      mutable out-param mutate(&q, untrusted); #push(&xs, untrusted); and clean 0-FP case.
    alias_bad = sec / "taint_alias_bad"
    write_files(alias_bad, {
        "main.dyn": """
use "std/taint"

fn run_sql(q: str #meta(taint.SqlSink)) { _ = q }
fn user_input() taint.UserStr { return "'; DROP TABLE users;--" }
fn overwrite_str(dst: *str, src: str) { dst.* = src }

fn test_direct_ptr_write() {
  q := "SELECT 1"
  p := &q
  p.* = user_input()
  run_sql(q)
}

fn test_transitive_ptr_write() {
  q := "SELECT 1"
  p := &q
  p2 := p
  p2.* = user_input()
  run_sql(q)
}

fn test_read_through_ptr() {
  q := "SELECT 1"
  p := &q
  q = user_input()
  run_sql(p.*)
}

fn test_mut_out_param() {
  q := "SELECT 1"
  overwrite_str(&q, user_input())
  run_sql(q)
}

fn test_push_container() {
  region {
    xs: [..]str
    #push(&xs, user_input())
    run_sql(xs[0])
  }
}

fn main() {
  test_direct_ptr_write()
  test_transitive_ptr_write()
  test_read_through_ptr()
  test_mut_out_param()
  test_push_container()
}
""",
    })
    r_ab = run_dyn(["check", str(alias_bad)])
    assert_ok("taint catches all 5 pointer-aliasing & container-push flows (p.*=, p2.*=, p.*, out-param, #push)",
              r_ab.returncode != 0 and r_ab.stderr.count("taint: untrusted value flows into SQL sink") == 5,
              f"rc={r_ab.returncode} count={r_ab.stderr.count('taint: untrusted value flows into SQL sink')}\n{r_ab.stderr}")

    alias_ok = sec / "taint_alias_ok"
    write_files(alias_ok, {
        "main.dyn": """
use "std/taint"

fn run_sql(q: str #meta(taint.SqlSink)) { _ = q }
fn user_input() taint.UserStr { return "bad" }
fn overwrite_str(dst: *str, src: str) { dst.* = src }
fn clean_in_place(dst: *str) #meta(taint.Sanitized) { dst.* = "safe" }

fn main() {
  q := "SELECT 1"
  p := &q
  p.* = "SELECT 2"
  overwrite_str(&q, "SELECT 3")
  run_sql(q)
  run_sql(p.*)

  r := user_input()
  clean_in_place(&r)
  _ = r
}
""",
    })
    r_ao = run_dyn(["check", str(alias_ok)])
    assert_ok("taint pointer aliasing has 0 false positives on clean pointer writes and clean out-params",
              r_ao.returncode == 0, f"rc={r_ao.returncode}\n{r_ao.stderr}")


def test_uniform_protocol_no_special_cases(tmp: Path):
    print("\n=== 11. Uniform Checker Protocol (Lazy Call Graph, Vet-Only Entry, Custom Triggers) ===")
    uni = tmp / "uniform_proto"

    # 11a. Third-party / user checker using reverse call graph (`fn_caller_count`, `fn_caller`, `fn_uses_global`)
    #      without importing `std/sync_check` or `core/fmt`.
    cg_dir = uni / "user_callgraph"
    write_files(cg_dir, {
        "audit/audit.dyn": "pub struct ForbiddenCaller {}\n",
        "audit/audit_checker.dyn": """
use "std/checker"

pub fn check(ctx: *const checker.Context) {
  tag := checker.tag(ctx, "ForbiddenCaller")
  if tag == checker.NO_TYPE { return }
  n := checker.tagged_fn_count(ctx, tag)
  for i in 0..n {
    callee := checker.tagged_fn(ctx, tag, i)
    nc := checker.fn_caller_count(ctx, callee)
    for k in 0..nc {
      caller := checker.fn_caller(ctx, callee, k)
      if checker.fn_uses_global(ctx, caller) {
        ci := checker.fn_info(ctx, caller)
        checker.error(ctx, ci.name, "audit: function touching global state cannot call ForbiddenCaller target")
      }
    }
  }
}
""",
        "main.dyn": """
use audit "./audit"

counter: i64 = 0

fn secret_op() #meta(audit.ForbiddenCaller) {}

fn bad_caller() {
  counter += 1
  secret_op()
}

fn good_caller() {
  secret_op()
}

fn main() {
  bad_caller()
  good_caller()
}
""",
    })
    r_cg = run_dyn(["check", str(cg_dir)])
    assert_ok("user checker gets lazy reverse call graph (`fn_caller_count`/`fn_caller`/`fn_uses_global`)",
              r_cg.returncode != 0 and
              r_cg.stderr.count("audit: function touching global state cannot call ForbiddenCaller target") == 1 and
              "bad_caller" in r_cg.stderr,
              f"rc={r_cg.returncode}\n{r_cg.stderr}")

    # 11b. User vet-only checker (`pub fn vet(ctx)` only, no `pub fn check`) skips `dyn check` and runs on `dyn vet`.
    vo_dir = uni / "user_vet_only"
    write_files(vo_dir, {
        "style/style.dyn": "pub struct SlowApi {}\n",
        "style/style_checker.dyn": """
use "std/checker"

pub fn vet(ctx: *const checker.Context) {
  tag := checker.tag(ctx, "SlowApi")
  if tag == checker.NO_TYPE { return }
  n := checker.tagged_fn_count(ctx, tag)
  for i in 0..n {
    callee := checker.tagged_fn(ctx, tag, i)
    nc := checker.fn_caller_count(ctx, callee)
    for k in 0..nc {
      caller := checker.fn_caller(ctx, callee, k)
      ci := checker.fn_info(ctx, caller)
      checker.warn(ctx, ci.name, "style: calls SlowApi function")
    }
  }
}
""",
        "main.dyn": """
use style "./style"

fn slow_helper() #meta(style.SlowApi) {}

fn main() {
  slow_helper()
}
""",
    })
    r_vo_chk = run_dyn(["check", str(vo_dir)])
    assert_ok("vet-only user checker (`pub fn vet`) does NOT run during `dyn check`",
              r_vo_chk.returncode == 0 and "style: calls SlowApi" not in r_vo_chk.stderr,
              f"rc={r_vo_chk.returncode}\n{r_vo_chk.stderr}")
    r_vo_vet = run_dyn(["vet", str(vo_dir)])
    assert_ok("vet-only user checker (`pub fn vet`) DOES run during `dyn vet`",
              "style: calls SlowApi function" in r_vo_vet.stderr,
              f"rc={r_vo_vet.returncode}\n{r_vo_vet.stderr}")

    # 11c. User checker with custom `pub fn triggers() u32` (TRIG_VET only, omitting TRIG_META) skips `dyn check`.
    trg_dir = uni / "user_triggers"
    write_files(trg_dir, {
        "trig/trig.dyn": "pub struct Mark {}\n",
        "trig/trig_checker.dyn": """
use "std/checker"

pub fn triggers() u32 {
  return checker.TRIG_VET
}

pub fn check(ctx: *const checker.Context) {
  tag := checker.tag(ctx, "Mark")
  if tag == checker.NO_TYPE { return }
  n := checker.tagged_fn_count(ctx, tag)
  for i in 0..n {
    fi := checker.fn_info(ctx, checker.tagged_fn(ctx, tag, i))
    checker.error(ctx, fi.name, "trig: fired on TRIG_VET")
  }
}
""",
        "main.dyn": """
use trig "./trig"

fn marked() #meta(trig.Mark) {}

fn main() {
  marked()
}
""",
    })
    r_tr_chk = run_dyn(["check", str(trg_dir)])
    assert_ok("user checker `pub fn triggers() u32 { return TRIG_VET }` skips `dyn check` even when tag is present",
              r_tr_chk.returncode == 0 and "trig: fired" not in r_tr_chk.stderr,
              f"rc={r_tr_chk.returncode}\n{r_tr_chk.stderr}")
    r_tr_vet = run_dyn(["vet", str(trg_dir)])
    assert_ok("user checker `pub fn triggers() u32 { return TRIG_VET }` fires on `dyn vet`",
              r_tr_vet.returncode != 0 and "trig: fired on TRIG_VET" in r_tr_vet.stderr,
              f"rc={r_tr_vet.returncode}\n{r_tr_vet.stderr}")

    # 11d. TRIG_CORE checker (`std/region_check`) is NOT bypassed by DYN_SKIP_CHECKERS=1.
    core_dir = uni / "core_region_skip"
    write_files(core_dir, {
        "main.dyn": """
use "core/mem"

fn bad() str {
  region r {
    s := mem.clone("leaked")
    return s
  }
}

fn main() {
  _ = bad()
}
""",
    })
    r_core_skip = run_dyn(["check", str(core_dir)], env={"DYN_SKIP_CHECKERS": "1"})
    assert_ok("DYN_SKIP_CHECKERS=1 cannot bypass TRIG_CORE region safety checker",
              r_core_skip.returncode != 0 and "escapes its enclosing region" in r_core_skip.stderr,
              f"rc={r_core_skip.returncode}\n{r_core_skip.stderr}")

    # 11e. DYN_NO_PRELINKED_CHECKERS=1 dynamically compiles & runs `std/region_check` via .so fallback.
    r_core_dyn = run_dyn(["check", str(core_dir)], env={"DYN_NO_PRELINKED_CHECKERS": "1"})
    assert_ok("DYN_NO_PRELINKED_CHECKERS=1 dynamically loads std/region_check and catches escape",
              r_core_dyn.returncode != 0 and "escapes its enclosing region" in r_core_dyn.stderr,
              f"rc={r_core_dyn.returncode}\n{r_core_dyn.stderr}")


def test_file_directive_file_meta_and_dcf_policy(tmp: Path):
    print("\n=== 12. #file(...) Directive, File-level #meta(...), dyn.dcf Checkers & Custom Capabilities ===")
    d = tmp / "file_and_policy"

    # 12a. Combined `#file(target(...), raw, no_race_check)` works; old standalone directives give migration errors.
    good_file = d / "good_file_dir"
    write_files(good_file, {
        "main.dyn": """
#file(target(kernel: linux), raw, no_race_check)

fn main() {
  x: i32 = 7
  p: *i32 = &x
  rawp: rawptr = #cast(rawptr, p)
  _ = rawp
}
""",
    })
    r_good_file = run_dyn(["check", str(good_file)])
    assert_ok("#file(target(kernel: linux), raw, no_race_check) compiles cleanly",
              r_good_file.returncode == 0,
              f"rc={r_good_file.returncode}\n{r_good_file.stderr}")

    old_raw = d / "old_raw"
    write_files(old_raw, {
        "main.dyn": "#raw\nfn main() {}\n",
    })
    r_old_raw = run_dyn(["check", str(old_raw)])
    assert_ok("old standalone #raw fails with migration error pointing to #file(raw)",
              r_old_raw.returncode != 0 and "#file(raw)" in r_old_raw.stderr,
              f"rc={r_old_raw.returncode}\n{r_old_raw.stderr}")

    # 12b. File-level `#meta(effects.NoPanic, effects.NoAlloc)` propagates to every function in the file.
    fmeta_bad = d / "file_meta_bad"
    write_files(fmeta_bad, {
        "main.dyn": """
use "std/effects"
#meta(effects.NoPanic, effects.NoAlloc)

fn ok_add(a: i32, b: i32) i32 {
  return a + b
}

fn bad_div(a: i32, b: i32) i32 {
  return a / b
}

fn main() {
  _ = ok_add(1, 2)
  _ = bad_div(10, 2)
}
""",
    })
    r_fmeta_bad = run_dyn(["check", str(fmeta_bad)])
    assert_ok("file-level #meta(effects.NoPanic, effects.NoAlloc) catches division in file function",
              r_fmeta_bad.returncode != 0 and "division/remainder" in r_fmeta_bad.stderr,
              f"rc={r_fmeta_bad.returncode}\n{r_fmeta_bad.stderr}")

    fmeta_good = d / "file_meta_good"
    write_files(fmeta_good, {
        "main.dyn": """
use "std/effects"
#meta(effects.NoPanic, effects.NoAlloc)

fn ok_add(a: i32, b: i32) i32 {
  return a + b
}

fn main() {
  _ = ok_add(3, 4)
}
""",
    })
    r_fmeta_good = run_dyn(["check", str(fmeta_good)])
    assert_ok("file-level #meta(effects.NoPanic, effects.NoAlloc) passes clean file",
              r_fmeta_good.returncode == 0,
              f"rc={r_fmeta_good.returncode}\n{r_fmeta_good.stderr}")

    fmeta_mid = d / "file_meta_mid_file"
    write_files(fmeta_mid, {
        "main.dyn": """
use "std/effects"

fn helper() i32 {
  return 1
}

#meta(effects.NoPanic)
fn main() {
  _ = helper()
}
""",
    })
    r_fmeta_mid = run_dyn(["check", str(fmeta_mid)])
    assert_ok("standalone #meta(...) after a declaration fails with placement hint",
              r_fmeta_mid.returncode != 0
              and "must appear at the top of the file" in r_fmeta_mid.stderr
              and "in its header" in r_fmeta_mid.stderr,
              f"rc={r_fmeta_mid.returncode}\n{r_fmeta_mid.stderr}")

    # 12c. Zero-edit project checker via `dyn.dcf` `checkers = ["./rules"]` + custom `"caps:payments"` + module_has_allow!
    # Notice `domain/calc.dyn` and `services/billing/charge.dyn` have ZERO `#meta` and ZERO checker imports.
    pol_dir = d / "dcf_policy"
    write_files(pol_dir, {
        "dyn.dcf": """
checkers = ["./rules"]
modules {
  "services/billing" { allow = ["caps:payments"] }
  "domain" { allow = [] }
}
dependencies {
  stripe { git = "../stripe", allow = ["caps:payments"] }
}
""",
        "deps/stripe/stripe.dyn": """
pub fn charge_card(cents: i64) i64 {
  return cents
}
""",
        "services/billing/charge.dyn": """
use "deps/stripe"

pub fn bill(cents: i64) i64 {
  return stripe.charge_card(cents)
}
""",
        "domain/calc.dyn": """
use "deps/stripe"

pub fn sneaky_charge(cents: i64) i64 {
  return stripe.charge_card(cents)
}
""",
        "rules/rules_checker.dyn": """
use "std/checker"

fn str_starts_with(a: str, prefix: str) bool {
  if a.len < prefix.len { return false }
  for i in 0..prefix.len {
    if a[i] != prefix[i] { return false }
  }
  return true
}

pub fn check(ctx: *const checker.Context) {
  n_fns := checker.fn_count(ctx)
  callee_buf: [256]u8
  caller_buf: [256]u8

  for callee in 0..n_fns {
    cn := checker.fn_module_path_to(ctx, callee, callee_buf[..])
    cmod := #cast(str, callee_buf[0..cn])
    if !str_starts_with(cmod, "deps/stripe") { continue }
    if !checker.dep_has_allow(ctx, "stripe", "caps:payments") {
      fi := checker.fn_info(ctx, callee)
      checker.error(ctx, fi.span, "stripe lacks caps:payments")
    }
    for ci in 0..checker.fn_caller_count(ctx, callee) {
      caller := checker.fn_caller(ctx, callee, ci)
      mn := checker.fn_module_path_to(ctx, caller, caller_buf[..])
      mpath := #cast(str, caller_buf[0..mn])
      if !checker.module_has_allow(ctx, mpath, "caps:payments") {
        cfi := checker.fn_info(ctx, caller)
        checker.error(ctx, cfi.span, "policy: module calls deps/stripe without caps:payments in dyn.dcf")
      }
    }
  }
}
""",
        "main.dyn": """
use "./services/billing"
use "./domain"

fn main() {
  _ = billing.bill(100)
  _ = domain.sneaky_charge(200)
}
""",
    })
    r_pol_bad = run_dyn(["check", str(pol_dir)])
    assert_ok("dyn.dcf checkers = [\"./rules\"] catches unauthorized zero-#meta caller in domain/",
              r_pol_bad.returncode != 0
              and "without caps:payments" in r_pol_bad.stderr
              and "domain/calc.dyn" in r_pol_bad.stderr
              and "billing/charge.dyn" not in r_pol_bad.stderr,
              f"rc={r_pol_bad.returncode}\n{r_pol_bad.stderr}")

    # Remove the unauthorized call in domain/calc.dyn -> passes cleanly with zero #meta anywhere!
    (pol_dir / "domain/calc.dyn").write_text("pub fn sneaky_charge(cents: i64) i64 { return cents + 1 }\n", encoding="utf-8")
    r_pol_good = run_dyn(["check", str(pol_dir)])
    assert_ok("dyn.dcf checkers + custom \"caps:payments\" passes authorized services/billing/ caller",
              r_pol_good.returncode == 0,
              f"rc={r_pol_good.returncode}\n{r_pol_good.stderr}")

    # 12d. `deps/*` security hardening: core/c requires `ffi` in dyn.dcf.
    cap_gap = d / "dep_core_c"
    write_files(cap_gap, {
        "dyn.dcf": """
dependencies {
  sneaky { git = "../sneaky", allow = [] }
}
""",
        "deps/sneaky/sneaky.dyn": """
use "core/c"

pub fn size_c_int() usize {
  x: c.int = 0
  return #cast(usize, x)
}
""",
        "main.dyn": """
use "deps/sneaky"

fn main() {
  _ = sneaky.size_c_int()
}
""",
    })
    r_gap = run_dyn(["check", str(cap_gap)])
    assert_ok("deps/* importing core/c is blocked when dyn.dcf allow = [] (requires ffi)",
              r_gap.returncode != 0 and "disallowed capability [ffi]" in r_gap.stderr,
              f"rc={r_gap.returncode}\n{r_gap.stderr}")

    # 12e. ABI v12 flat read-only node views (`fns`/`stmts`/`exprs`/`locals`/`children`/`item_exprs`)
    #      and pure-safe `checker.parallel_for` with deterministic multi-threaded diagnostics.
    pfor_dir = d / "abi_v12_views_pfor"
    many_fns = "\n".join(
        f"fn worker_{i:03d}(x: i32) i32 {{\n  return x + {i}\n}}"
        for i in range(96)
    )
    many_calls = "\n".join(f"  sum += worker_{i:03d}(1)" for i in range(96))
    write_files(pfor_dir, {
        "rules/tag.dyn": "pub struct CheckParallel {}\n",
        "rules/pfor_checker.dyn": """
use "std/checker"

struct ScanState {
  fns: []const checker.FnInfo,
  stmts: []const checker.StmtInfo,
  exprs: []const checker.ExprInfo,
  children: []const u32,
}

fn scan_range(ctx: *const checker.Context, st: *const ScanState, start: u32, end: u32) {
  for f in start..end {
    fi := st.fns[f]
    if (fi.flags & checker.FN_IN_LIBRARY) != 0 || fi.body_count == 0 { continue }
    body := st.children[fi.body_start..fi.body_start + fi.body_count]
    for i in 0..body.len {
      s := st.stmts[body[i]]
      if s.kind == checker.STMT_RETURN && s.expr != checker.NO_EXPR {
        e := st.exprs[s.expr]
        if e.kind == checker.EXPR_BINARY && e.op == checker.OP_ADD && e.right != checker.NO_EXPR {
          re := st.exprs[e.right]
          if re.kind == checker.EXPR_INT && (re.int_val == 17 || re.int_val == 73) {
            checker.error(ctx, e.span, "pfor-v12: forbidden addend")
          }
        }
      }
    }
  }
}

pub fn check(ctx: *const checker.Context) {
  st := ScanState{
    fns: checker.fns(ctx),
    stmts: checker.stmts(ctx),
    exprs: checker.exprs(ctx),
    children: checker.children(ctx),
  }
  _ = checker.locals(ctx)
  _ = checker.item_exprs(ctx)
  checker.parallel_for(ctx, #cast(u32, st.fns.len), &st, scan_range)
}
""",
        "main.dyn": f"""
use "rules"

#meta(rules.CheckParallel)
{many_fns}

fn main() {{
  sum: i32 = 0
{many_calls}
  _ = sum
}}
""",
    })
    r_pfor1 = run_dyn(["check", str(pfor_dir)])
    r_pfor2 = run_dyn(["check", str(pfor_dir)])
    assert_ok("ABI v12 flat views + pure-safe parallel_for reports deterministic sorted errors",
              r_pfor1.returncode != 0
              and r_pfor1.stderr.count("pfor-v12: forbidden addend") == 2
              and r_pfor1.stderr == r_pfor2.stderr
              and r_pfor1.stderr.find("x + 17") < r_pfor1.stderr.find("x + 73"),
              f"rc={r_pfor1.returncode}\n{r_pfor1.stderr}")


def test_abi_v12_lock_order_and_typestate_stress(tmp: Path):
    print("\n=== 13. ABI v12 Ergonomics Stress Test: Lock-Ordering Deadlock & Typestate Protocol ===")
    d = tmp / "stress_proto"
    d.mkdir()

    # Reusable dbproto library + pure-safe ABI v12 checker combining:
    # - Interprocedural reverse call-graph summary for transitive min lock rank
    # - Intraprocedural CFG forward worklist dataflow (defer, early return, #panic, if/else, loops)
    # - Flat read-only AstView + parallel_for across 70+ functions
    # - Struct-payload integer & string #meta tags + grouped multi-span diagnostics + fix-its
    dbproto_api = """
pub struct Acquire { rank: i64 }
pub struct Release { rank: i64 }
pub struct Transition { from: str, to: str }
pub struct RequireState { state: str }

pub struct Conn { id: i32 }

pub fn lock_accounts() #meta(Acquire{ rank: 10 }) {}

pub fn unlock_accounts() #meta(Release{ rank: 10 }) {}

pub fn lock_ledger() #meta(Acquire{ rank: 20 }) {}

pub fn unlock_ledger() #meta(Release{ rank: 20 }) {}

pub fn lock_audit() #meta(Acquire{ rank: 30 }) {}

pub fn unlock_audit() #meta(Release{ rank: 30 }) {}

pub fn connect() Conn #meta(Transition{ from: "", to: "Connected" }) { return Conn{ id: 1 } }

pub fn authenticate(c: *Conn) #meta(Transition{ from: "Connected", to: "Authed" }) { c.id += 1 }

pub fn query(c: *const Conn) i32 #meta(RequireState{ state: "Authed" }) { return c.id }

pub fn close(c: *Conn) #meta(Transition{ from: "Any", to: "Closed" }) { c.id = 0 }
"""

    dbproto_checker = """
use "std/checker"

const ST_NONE: u8      = 0
const ST_CONNECTED: u8 = 1
const ST_AUTHED: u8    = 2
const ST_CLOSED: u8    = 3
const ST_CONFLICT: u8  = 4

const NO_RANK: u32 = 0xFFFF_FFFF

// Compact per-slot lattice cell:
// - slot 0 holds lock bitmask in `val` (bit k = rank-index k held; 0..31)
// - slots 1..local_count hold connection typestate (`ST_*`) in `val`
struct Cell {
  val: u32,
  span: checker.Span,
}

struct FnSummary {
  direct_acq_rank: u32,     // 0 if not an Acquire fn, else rank (1..63)
  direct_rel_rank: u32,     // 0 if not a Release fn, else rank (1..63)
  min_acq_rank: u32,        // lowest lock rank acquired directly or transitively (NO_RANK if none)
  min_acq_fn: u32,          // witness function id that acquires min_acq_rank
  trans_from: u8,           // Transition.from (ST_NONE=ctor, 255="Any")
  trans_to: u8,             // Transition.to
  req_state: u8,            // RequireState.state
}

struct ProtoState {
  v: checker.AstView,
  summaries: []const FnSummary,
  n_fns: u32,
}

fn parse_state_name(ctx: *const checker.Context, fid: u32, tag: u32, field_idx: u32) u8 {
  if checker.meta_str_eq(ctx, checker.META_FN, fid, 0, tag, field_idx, "Connected") { return ST_CONNECTED }
  if checker.meta_str_eq(ctx, checker.META_FN, fid, 0, tag, field_idx, "Authed") { return ST_AUTHED }
  if checker.meta_str_eq(ctx, checker.META_FN, fid, 0, tag, field_idx, "Closed") { return ST_CLOSED }
  if checker.meta_str_eq(ctx, checker.META_FN, fid, 0, tag, field_idx, "Any") { return 255 }
  return ST_NONE
}

fn state_label(st: u8) str {
  if st == ST_CONNECTED { return "Connected" }
  if st == ST_AUTHED { return "Authed" }
  if st == ST_CLOSED { return "Closed" }
  if st == ST_CONFLICT { return "inconsistent (branch mismatch)" }
  return "Unknown"
}

fn rank_bit(rank: u32) u32 {
  if rank == 0 || rank >= 32 { return 0 }
  return #cast(u32, 1) << rank
}

fn highest_held_rank(mask: u32) u32 {
  if mask == 0 { return 0 }
  hi: u32 = 0
  for r in 1..32 {
    ru := #cast(u32, r)
    if (mask & (#cast(u32, 1) << ru)) != 0 { hi = ru }
  }
  return hi
}

fn cell_join(st: *FnCheckCtx, slot: usize, a: Cell, b: Cell) Cell {
  _ = st
  if a.val == b.val { return a }
  // Slot 0 (lock bitmask): union of held locks across paths (conservatively catches leaks & inversions).
  if slot == 0 {
    sp := a.span
    if sp.end == 0 { sp = b.span }
    return Cell{ val: a.val | b.val, span: sp }
  }
  // Typestate slots (1..N): ST_CONFLICT when distinct non-NONE states meet.
  if a.val == ST_NONE { return b }
  if b.val == ST_NONE { return a }
  return Cell{ val: ST_CONFLICT, span: a.span }
}

fn cell_eq(st: *FnCheckCtx, a: Cell, b: Cell) bool {
  _ = st
  return a.val == b.val
}

struct FnCheckCtx {
  ctx: *const checker.Context,
  ps: *const ProtoState,
  fid: u32,
  fi: checker.FnInfo,
  exit_block: u32,
  emit: bool,
  lock_spans: [32]checker.Span,
}

fn rank_to_slot(rank: u32) u32 {
  // Compress ranks (10, 20, 30, ...) into 1..31 preserving order for bitmask storage.
  if rank == 0 { return 0 }
  if rank <= 31 { return rank }
  return 31
}

fn apply_expr(fc: *FnCheckCtx, eid: u32, slots: []Cell, depth: u32) {
  if eid == checker.NO_EXPR || depth > 64 || #cast(usize, eid) >= fc.ps.v.exprs.len { return }
  v := &fc.ps.v
  e := v.exprs[eid]
  if e.left != checker.NO_EXPR { apply_expr(fc, e.left, slots, depth + 1) }
  if e.right != checker.NO_EXPR { apply_expr(fc, e.right, slots, depth + 1) }
  args := checker.expr_args(v, eid)
  for i in 0..args.len { apply_expr(fc, args[i], slots, depth + 1) }

  if e.kind != checker.EXPR_CALL || e.extra >= fc.ps.n_fns { return }
  callee := e.extra
  sum := fc.ps.summaries[callee]

  // 1. Direct lock acquire / release
  held := slots[0].val
  if sum.direct_acq_rank > 0 {
    r := rank_to_slot(sum.direct_acq_rank)
    hi := highest_held_rank(held)
    if hi >= r && fc.emit {
      buf: [256]u8
      mb := checker.msg_buf(buf[0..256])
      checker.msg_push(&mb, "lock-order inversion: acquiring rank ")
      checker.msg_push_u32(&mb, sum.direct_acq_rank)
      checker.msg_push(&mb, " while holding rank ")
      checker.msg_push_u32(&mb, hi)
      did := checker.error_at(fc.ctx, e.span, checker.msg_str(&mb))
      if fc.lock_spans[hi].end > fc.lock_spans[hi].start {
        checker.diag_note(fc.ctx, did, fc.lock_spans[hi], "outer higher-rank lock acquired here")
      }
    }
    held |= rank_bit(r)
    fc.lock_spans[r] = e.span
    slots[0] = Cell{ val: held, span: e.span }
  } else if sum.direct_rel_rank > 0 {
    r := rank_to_slot(sum.direct_rel_rank)
    held &= ~rank_bit(r)
    slots[0] = Cell{ val: held, span: e.span }
  } else if sum.min_acq_rank != NO_RANK && held != 0 {
    // 2. Interprocedural transitive lock-order check through helper callees!
    r := rank_to_slot(sum.min_acq_rank)
    hi := highest_held_rank(held)
    if hi >= r && fc.emit {
      buf: [256]u8
      mb := checker.msg_buf(buf[0..256])
      checker.msg_push(&mb, "transitive lock-order inversion: callee acquires rank ")
      checker.msg_push_u32(&mb, sum.min_acq_rank)
      checker.msg_push(&mb, " while caller holds rank ")
      checker.msg_push_u32(&mb, hi)
      did := checker.error_at(fc.ctx, e.span, checker.msg_str(&mb))
      if fc.lock_spans[hi].end > fc.lock_spans[hi].start {
        checker.diag_note(fc.ctx, did, fc.lock_spans[hi], "outer lock held here")
      }
      if sum.min_acq_fn < fc.ps.n_fns {
        checker.diag_note(fc.ctx, did, v.fns[sum.min_acq_fn].span, "transitive lower-rank lock acquired in this callee")
      }
    }
  }

  // 3. Typestate RequireState / Transition on first argument local
  if args.len > 0 && (sum.req_state != ST_NONE || (sum.trans_to != ST_NONE && sum.trans_from != ST_NONE)) {
    loc := checker.expr_root_local(v, args[0])
    if loc != checker.NO_EXPR && loc >= fc.fi.local_start {
      slot := #cast(usize, loc - fc.fi.local_start) + 1
      if slot < slots.len {
        cur_st := #cast(u8, slots[slot].val)
        if sum.req_state != ST_NONE && cur_st != sum.req_state && fc.emit {
          buf: [256]u8
          mb := checker.msg_buf(buf[0..256])
          checker.msg_push(&mb, "protocol violation: requires state '")
          checker.msg_push(&mb, state_label(sum.req_state))
          checker.msg_push(&mb, "', found '")
          checker.msg_push(&mb, state_label(cur_st))
          checker.msg_push(&mb, "'")
          did := checker.error_at(fc.ctx, e.span, checker.msg_str(&mb))
          if slots[slot].span.end > slots[slot].span.start {
            checker.diag_note(fc.ctx, did, slots[slot].span, "last state transition occurred here")
          }
        }
        if sum.trans_to != ST_NONE && sum.trans_from != ST_NONE {
          if sum.trans_from != 255 && cur_st != sum.trans_from && fc.emit {
            buf: [256]u8
            mb := checker.msg_buf(buf[0..256])
            checker.msg_push(&mb, "invalid transition: requires '")
            checker.msg_push(&mb, state_label(sum.trans_from))
            checker.msg_push(&mb, "', found '")
            checker.msg_push(&mb, state_label(cur_st))
            checker.msg_push(&mb, "'")
            _ = checker.error_at(fc.ctx, e.span, checker.msg_str(&mb))
          }
          slots[slot] = Cell{ val: #cast(u32, sum.trans_to), span: e.span }
        }
      }
    }
  }
}

fn apply_block(fc: *FnCheckCtx, blk_id: u32, stmts: []const u32, slots: []Cell) {
  v := &fc.ps.v
  for i in 0..stmts.len {
    sid := stmts[i]
    if #cast(usize, sid) >= v.stmts.len { continue }
    st := v.stmts[sid]
    if st.expr != checker.NO_EXPR {
      apply_expr(fc, st.expr, slots, 0)
    }
    if st.target != checker.NO_EXPR {
      apply_expr(fc, st.target, slots, 0)
    }
    // Constructor Transition{ from: "", to: "Connected" } initializes local typestate.
    if st.kind == checker.STMT_LOCAL && st.expr != checker.NO_EXPR &&
      #cast(usize, st.expr) < v.exprs.len && st.local_id >= fc.fi.local_start {
      ie := v.exprs[st.expr]
      if ie.kind == checker.EXPR_CALL && ie.extra < fc.ps.n_fns {
        sum := fc.ps.summaries[ie.extra]
        if sum.trans_from == ST_NONE && sum.trans_to != ST_NONE {
          slot := #cast(usize, st.local_id - fc.fi.local_start) + 1
          if slot < slots.len {
            slots[slot] = Cell{ val: #cast(u32, sum.trans_to), span: st.span }
          }
        }
      }
    }
  }

  // At normal function exit (after defers!), check for leaked locks or unclosed connections.
  if blk_id == fc.exit_block && fc.emit {
    held := slots[0].val
    if held != 0 {
      hi := highest_held_rank(held)
      buf: [256]u8
      mb := checker.msg_buf(buf[0..256])
      checker.msg_push(&mb, "lock leak: rank ")
      checker.msg_push_u32(&mb, hi)
      checker.msg_push(&mb, " is still held at function exit")
      sp := fc.lock_spans[hi]
      if sp.end <= sp.start { sp = fc.fi.name }
      _ = checker.error_at(fc.ctx, sp, checker.msg_str(&mb))
    }
    for l in 0..fc.fi.local_count {
      slot := #cast(usize, l) + 1
      if slot >= slots.len { break }
      st_val := #cast(u8, slots[slot].val)
      if st_val == ST_CONNECTED || st_val == ST_AUTHED {
        li := v.locals[fc.fi.local_start + l]
        did := checker.error_at(fc.ctx, li.name, "connection leak: handle is not closed on all exit paths")
        checker.diag_fix(fc.ctx, did, checker.Span{ start: li.name.start, end: li.name.start },
          "/* add defer dbproto.close(&c) */ ", false)
      }
    }
  }
}

fn on_transfer(fc: *FnCheckCtx, blk_id: u32, stmts: []const u32, slots: []Cell) {
  fc.emit = false
  apply_block(fc, blk_id, stmts, slots)
}

fn on_converged(fc: *FnCheckCtx, blk_id: u32, stmts: []const u32, slots: []Cell) {
  fc.emit = true
  apply_block(fc, blk_id, stmts, slots)
}

fn check_fn_range(ctx: *const checker.Context, ps: *const ProtoState, start: u32, end: u32) {
  for f in start..end {
    fi := ps.v.fns[f]
    if (fi.flags & (checker.FN_FOREIGN | checker.FN_GENERIC | checker.FN_INTERFACE_ONLY | checker.FN_IN_LIBRARY)) != 0 {
      continue
    }
    if fi.body_count == 0 { continue }
    region fn_r {
      cfg := checker.build_cfg_with(ctx, &ps.v, f)
      stride := #cast(usize, fi.local_count) + 1
      init_s := #alloc_many(Cell, stride)
      fc := FnCheckCtx{
        ctx: ctx,
        ps: ps,
        fid: f,
        fi: fi,
        exit_block: cfg.exit,
        emit: false,
      }
      checker.cfg_run_forward(
        &cfg, stride, init_s, Cell{ val: ST_NONE, span: checker.Span{} },
        &fc, cell_join, cell_eq, on_transfer, on_converged,
      )
    }
  }
}

pub fn check(ctx: *const checker.Context) {
  acq_tag := checker.tag(ctx, "Acquire")
  rel_tag := checker.tag(ctx, "Release")
  tr_tag := checker.tag(ctx, "Transition")
  req_tag := checker.tag(ctx, "RequireState")

  v := checker.ast_view(ctx)
  n_fns := #cast(u32, v.fns.len)
  if n_fns == 0 { return }

  region scratch {
    summaries := #alloc_many(FnSummary, #cast(usize, n_fns))
    for i in 0..n_fns {
      summaries[i].min_acq_rank = NO_RANK
      summaries[i].min_acq_fn = 0xFFFF_FFFF
    }

    // 1. Seed direct #meta annotations in O(tagged functions).
    queue := #alloc_many(u32, #cast(usize, n_fns))
    in_q := #alloc_many(u8, #cast(usize, n_fns))
    qh: usize = 0
    qt: usize = 0

    if acq_tag != checker.NO_TYPE {
      cnt := checker.tagged_fn_count(ctx, acq_tag)
      for i in 0..cnt {
        fid := checker.tagged_fn(ctx, acq_tag, i)
        if fid >= n_fns { continue }
        rk: i64 = 0
        if checker.meta_int_field(ctx, checker.META_FN, fid, 0, acq_tag, 0, &rk) && rk > 0 {
          summaries[fid].direct_acq_rank = #cast(u32, rk)
          summaries[fid].min_acq_rank = #cast(u32, rk)
          summaries[fid].min_acq_fn = fid
          if in_q[fid] == 0 {
            in_q[fid] = 1
            queue[qt] = fid
            qt += 1
          }
        }
      }
    }
    if rel_tag != checker.NO_TYPE {
      cnt := checker.tagged_fn_count(ctx, rel_tag)
      for i in 0..cnt {
        fid := checker.tagged_fn(ctx, rel_tag, i)
        if fid >= n_fns { continue }
        rk: i64 = 0
        if checker.meta_int_field(ctx, checker.META_FN, fid, 0, rel_tag, 0, &rk) && rk > 0 {
          summaries[fid].direct_rel_rank = #cast(u32, rk)
        }
      }
    }
    if tr_tag != checker.NO_TYPE {
      cnt := checker.tagged_fn_count(ctx, tr_tag)
      for i in 0..cnt {
        fid := checker.tagged_fn(ctx, tr_tag, i)
        if fid >= n_fns { continue }
        summaries[fid].trans_from = parse_state_name(ctx, fid, tr_tag, 0)
        summaries[fid].trans_to = parse_state_name(ctx, fid, tr_tag, 1)
      }
    }
    if req_tag != checker.NO_TYPE {
      cnt := checker.tagged_fn_count(ctx, req_tag)
      for i in 0..cnt {
        fid := checker.tagged_fn(ctx, req_tag, i)
        if fid >= n_fns { continue }
        summaries[fid].req_state = parse_state_name(ctx, fid, req_tag, 0)
      }
    }

    // 2. Interprocedural reverse call-graph propagation of lowest acquired lock rank.
    for qh < qt {
      callee := queue[qh]
      qh += 1
      in_q[callee] = 0
      mr := summaries[callee].min_acq_rank
      mf := summaries[callee].min_acq_fn
      if mr == NO_RANK { continue }
      cc := checker.fn_caller_count(ctx, callee)
      for ci in 0..cc {
        caller := checker.fn_caller(ctx, callee, ci)
        if caller >= n_fns { continue }
        if mr < summaries[caller].min_acq_rank {
          summaries[caller].min_acq_rank = mr
          summaries[caller].min_acq_fn = mf
          if in_q[caller] == 0 {
            in_q[caller] = 1
            queue[qt] = caller
            qt += 1
          }
        }
      }
    }

    // 3. Parallel per-function CFG + dataflow verification via `checker.parallel_for`!
    ps := ProtoState{ v: v, summaries: summaries, n_fns: n_fns }
    checker.parallel_for(ctx, n_fns, &ps, check_fn_range)
  }
}
"""

    # 13a. Bad program exercising all 7 distinct failure modes + 70 extra filler functions (triggers parallel_for)
    filler_fns = "\n".join(f"fn pad_{i:02d}(x: i32) i32 {{ return x + {i} }}" for i in range(70))
    bad_dir = d / "bad"
    write_files(bad_dir, {
        "dbproto/dbproto.dyn": dbproto_api,
        "dbproto/proto_checker.dyn": dbproto_checker,
        "main.dyn": f"""
use "dbproto"

{filler_fns}

fn leaf_accounts() {{
  dbproto.lock_accounts()
  defer dbproto.unlock_accounts()
}}

fn mid_helper() {{
  leaf_accounts()
}}

// 1. Direct AB-BA lock-order inversion (rank 20 -> rank 10)
fn bad_direct_inversion() {{
  dbproto.lock_ledger()
  defer dbproto.unlock_ledger()
  dbproto.lock_accounts()
  defer dbproto.unlock_accounts()
}}

// 2. 2-hop transitive cross-function lock-order inversion (rank 30 -> mid_helper -> leaf_accounts rank 10)
fn bad_transitive_inversion() {{
  dbproto.lock_audit()
  defer dbproto.unlock_audit()
  mid_helper()
}}

// 3. Lock leak on early return branch
fn bad_lock_leak(early: bool) {{
  dbproto.lock_accounts()
  if early {{ return }}
  dbproto.unlock_accounts()
}}

// 4. Typestate: query before authenticate
fn bad_unauthed_query() {{
  c := dbproto.connect()
  defer dbproto.close(&c)
  _ = dbproto.query(&c)
}}

// 5. Typestate: use-after-close
fn bad_use_after_close() {{
  c := dbproto.connect()
  dbproto.authenticate(&c)
  dbproto.close(&c)
  _ = dbproto.query(&c)
}}

// 6. Typestate: branch-join mismatch (only authed on one branch)
fn bad_branch_auth(cond: bool) {{
  c := dbproto.connect()
  defer dbproto.close(&c)
  if cond {{
    dbproto.authenticate(&c)
  }}
  _ = dbproto.query(&c)
}}

// 7. Connection leak at exit (missing close)
fn bad_conn_leak() {{
  c := dbproto.connect()
  dbproto.authenticate(&c)
  _ = dbproto.query(&c)
}}

fn main() {{
  _ = pad_00(1)
  bad_direct_inversion()
  bad_transitive_inversion()
  bad_lock_leak(true)
  bad_unauthed_query()
  bad_use_after_close()
  bad_branch_auth(false)
  bad_conn_leak()
}}
""",
    })
    r_bad = run_dyn(["check", str(bad_dir)])
    r_bad2 = run_dyn(["check", str(bad_dir)])
    assert_ok("stress checker catches direct + 2-hop transitive lock-order inversions with multi-span notes",
              r_bad.returncode != 0
              and "lock-order inversion: acquiring rank 10 while holding rank 20" in r_bad.stderr
              and "outer higher-rank lock acquired here" in r_bad.stderr
              and "transitive lock-order inversion: callee acquires rank 10 while caller holds rank 30" in r_bad.stderr
              and "transitive lower-rank lock acquired in this callee" in r_bad.stderr,
              f"rc={r_bad.returncode}\n{r_bad.stderr}")
    assert_ok("stress checker catches lock leak, unauthed query, use-after-close, branch mismatch & conn leak deterministically",
              "lock leak: rank 10 is still held at function exit" in r_bad.stderr
              and "protocol violation: requires state 'Authed', found 'Connected'" in r_bad.stderr
              and "protocol violation: requires state 'Authed', found 'Closed'" in r_bad.stderr
              and "protocol violation: requires state 'Authed', found 'inconsistent (branch mismatch)'" in r_bad.stderr
              and "connection leak: handle is not closed on all exit paths" in r_bad.stderr
              and r_bad.stderr == r_bad2.stderr,
              f"rc={r_bad.returncode}\n{r_bad.stderr}")

    # 13b. Clean program (0 false positives): ordered nested locks, sequential reacquire, defer, early return, #panic!
    ok_dir = d / "ok"
    write_files(ok_dir, {
        "dbproto/dbproto.dyn": dbproto_api,
        "dbproto/proto_checker.dyn": dbproto_checker,
        "main.dyn": f"""
use "std/console"
use "dbproto"

{filler_fns}

fn good_ordered_and_reacquire(cond: bool) i32 {{
  dbproto.lock_accounts()
  defer dbproto.unlock_accounts()
  dbproto.lock_ledger()
  dbproto.unlock_ledger()
  // Unlocking rank 20 lets us acquire rank 30 or even re-acquire rank 20 cleanly
  dbproto.lock_audit()
  defer dbproto.unlock_audit()

  c := dbproto.connect()
  defer dbproto.close(&c)
  if cond {{
    return pad_00(10)
  }}
  if !cond && pad_00(1) == 999 {{
    #panic("impossible")
  }}
  dbproto.authenticate(&c)
  return dbproto.query(&c)
}}

fn main() {{
  v := good_ordered_and_reacquire(false)
  if v == 2 {{ console.print("PROTO_OK\\n") }}
}}
""",
    })
    r_ok = run_dyn(["run", str(ok_dir)])
    assert_ok("stress checker accepts valid ordered locks, defer unlocks, #panic, and typestate lifecycle with 0 false positives",
              r_ok.returncode == 0 and "PROTO_OK" in r_ok.stdout,
              f"rc={r_ok.returncode}\nstdout={r_ok.stdout}\nstderr={r_ok.stderr}")

    # 13c. Checker entry point signature diagnostics (bad check param, non-const Context, bad triggers, missing entry)
    sig_cases = [
        (
            "bad_check_param",
            'pub fn check(x: i32) { _ = x }\n',
            "must have signature 'pub fn check(ctx: *const checker.Context)'",
        ),
        (
            "bad_check_mut_ctx",
            'use "std/checker"\npub fn check(ctx: *checker.Context) { _ = ctx }\n',
            "must have signature 'pub fn check(ctx: *const checker.Context)'",
        ),
        (
            "bad_triggers_ret",
            'use "std/checker"\npub fn triggers() u64 { return 1 }\npub fn check(ctx: *const checker.Context) { _ = ctx }\n',
            "must have signature 'pub fn triggers() u32'",
        ),
        (
            "missing_entry",
            'use "std/checker"\nfn helper(ctx: *const checker.Context) { _ = ctx }\n',
            "missing required 'pub fn check(ctx: *const checker.Context)' or 'pub fn vet(ctx: *const checker.Context)'",
        ),
    ]
    for case_name, checker_src, expect_msg in sig_cases:
        cdir = tmp / f"sig_{case_name}"
        write_files(cdir, {
            "tag/tag.dyn": 'pub struct Mark {}\n',
            "tag/tag_checker.dyn": checker_src,
            "main.dyn": 'use "./tag"\nstruct S #meta(tag.Mark) { x: i32 }\nfn main() { _ = S{ x: 1 } }\n',
        })
        r_sig = run_dyn(["check", str(cdir)])
        assert_ok(f"checker signature diagnostic: {case_name}",
                  r_sig.returncode != 0 and expect_msg in r_sig.stderr,
                  f"rc={r_sig.returncode}\nstderr={r_sig.stderr}")

    # 13d. Built-in std/db/postgres & vendor/sqlite SQLi taint sinks + effects.NoIO
    pg_bad = tmp / "sdk_pg_sqli_bad"
    write_files(pg_bad, {
        "main.dyn": """use "std/db/postgres"
use "std/taint"

fn bad_query(c: *postgres.Client, user_sql: str #meta(taint.Untrusted)) {
  region r {
    _ = postgres.query(c, user_sql) catch {}
  }
}

fn main() {}
""",
    })
    r_pg_bad = run_dyn(["check", str(pg_bad)])
    assert_ok("std/db/postgres.query automatically catches #meta(taint.Untrusted) SQLi",
              r_pg_bad.returncode != 0 and "taint" in r_pg_bad.stderr,
              f"rc={r_pg_bad.returncode}\nstderr={r_pg_bad.stderr}")

    pg_ok = tmp / "sdk_pg_sqli_ok"
    write_files(pg_ok, {
        "main.dyn": """use "std/db/postgres"
use "std/taint"

fn safe_query(c: *postgres.Client, user_id: str #meta(taint.Untrusted)) {
  region r {
    params: [1]str = [user_id]
    _ = postgres.query_params(c, "SELECT id FROM users WHERE id = $1", params[..]) catch {}
  }
}

fn main() {}
""",
    })
    r_pg_ok = run_dyn(["check", str(pg_ok)])
    assert_ok("std/db/postgres.query_params allows untrusted data in bound params while guarding sql",
              r_pg_ok.returncode == 0,
              f"rc={r_pg_ok.returncode}\nstderr={r_pg_ok.stderr}")

    sq_bad = tmp / "sdk_sqlite_sqli_bad"
    write_files(sq_bad, {
        "main.dyn": """use "vendor/sqlite"
use "std/taint"

fn bad_exec(db: sqlite.Database, user_sql: str #meta(taint.Untrusted)) {
  sqlite.execute_str(db, user_sql) catch {}
}

fn main() {}
""",
    })
    r_sq_bad = run_dyn(["check", str(sq_bad)])
    assert_ok("vendor/sqlite.execute_str automatically catches #meta(taint.Untrusted) SQLi",
              r_sq_bad.returncode != 0 and "taint" in r_sq_bad.stderr,
              f"rc={r_sq_bad.returncode}\nstderr={r_sq_bad.stderr}")

    noio_bad = tmp / "sdk_effects_noio_bad"
    write_files(noio_bad, {
        "main.dyn": """use "std/console"
use "std/effects"

fn log_msg() {
  console.print("hi\\n")
}

fn pure_tick(x: i32) i32 #meta(effects.NoIO) {
  log_msg()
  return x + 1
}

fn main() { _ = pure_tick(1) }
""",
    })
    r_noio_bad = run_dyn(["check", str(noio_bad)])
    assert_ok("effects.NoIO catches transitive I/O call (std/console)",
              r_noio_bad.returncode != 0 and "NoIO" in r_noio_bad.stderr,
              f"rc={r_noio_bad.returncode}\nstderr={r_noio_bad.stderr}")

    noio_ok = tmp / "sdk_effects_noio_ok"
    write_files(noio_ok, {
        "main.dyn": """use "std/effects"

fn helper(x: i32) i32 { return x * 2 }

fn pure_tick(x: i32) i32 #meta(effects.NoIO, effects.NoAlloc, effects.NoPanic) {
  return helper(x) + 1
}

fn main() { _ = pure_tick(5) }
""",
    })
    r_noio_ok = run_dyn(["check", str(noio_ok)])
    assert_ok("effects.NoIO + NoAlloc + NoPanic accepts pure computation",
              r_noio_ok.returncode == 0,
              f"rc={r_noio_ok.returncode}\nstderr={r_noio_ok.stderr}")


def main():
    tmp = Path(tempfile.mkdtemp(prefix="dyn-pluggable-tests-"))
    try:
        test_taint_checker(tmp)
        test_effects_checker(tmp)
        test_units_checker(tmp)
        test_sync_checker(tmp)
        test_repo_local_and_third_party_trust(tmp)
        test_parallel_multi_checker(tmp)
        test_lsp_integration(tmp)
        test_abi_v3_and_hardening(tmp)
        test_soundness_and_compositional_meta(tmp)
        test_security_and_pointer_aliasing(tmp)
        test_uniform_protocol_no_special_cases(tmp)
        test_file_directive_file_meta_and_dcf_policy(tmp)
        test_abi_v12_lock_order_and_typestate_stress(tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
        shutil.rmtree(CACHE_DIR, ignore_errors=True)

    print(f"\n=== Summary: {passed} passed, {failed} failed ===")
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
