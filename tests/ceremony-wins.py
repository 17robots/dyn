#!/usr/bin/env python3
"""Verify non-breaking ceremony wins: yield, expression if/case, field punning
(L2), braceless catch control-flow (L3), [N]T/[..]T -> []const T (L4), vet_cast
(L5), return-type generic inference (L7), generic callback wrappers (L12), and
io/bufio/fs/process/http/evented convenience additions."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

PROGRAM = '''use io "core/io"
use fmt "core/fmt"
use bufio "core/bufio"
use parse "core/parse"
use fs "std/fs"
use process "std/process"
use testing "std/testing"
use http "std/net/http"
use evented "std/net/http/evented"
use sw "core/ui/software"
use layout "core/text/layout"

enum Err { Bad, Stop }
enum Mode { Dev, Prod(u16) }
struct Cfg { port: u16, tls: bool }

fn may_fail(n: i64) u16!Err {
  if n == 0 { fail .Stop }
  if n < 0 { fail .Bad }
  return #cast(u16, n)
}

fn sum(xs: []const i64) i64 {
  total: i64 = 0
  for x in xs { total += x }
  return total
}

fn test_l3_return(n: i64) i64 {
  v := may_fail(n) catch return -1
  return #cast(i64, v)
}

fn test_l3_err_fail(n: i64) u16!Err {
  return may_fail(n) catch err fail err
}

fn parse_port(raw: str) u16!parse.ParseErr {
  port: u16 = try parse.value(raw)
  return port
}

struct PropCtx { cap: usize }
fn prop_cb(ctx: *PropCtx, data: []const u8) bool { return data.len <= ctx.cap }
fn prop_plain(data: []const u8) bool { return data.len <= 64 }

struct FontCtx { w: i32 }
fn sw_g(ctx: *FontCtx, cp: u32) sw.Glyph {
  _ = cp
  return sw.Glyph{ advance: ctx.w }
}
fn lay_a(ctx: *FontCtx, cp: u32) f64 {
  _ = cp
  return #cast(f64, ctx.w)
}
fn lay_k(ctx: *FontCtx, a: u32, b: u32) f64 {
  _ = ctx
  _ = a
  _ = b
  return 0.0
}

struct SrvState { hits: i64 }
fn srv_handler(resp: *http.Response, req: *const http.Request, st: *SrvState) !io.IoErr {
  _ = req
  st.hits += 1
  try http.respond(resp, "ok", http.ResponseOptions{ status: http.StatusOk, close_connection: true })
}

fn main() {
  // yield + expr if/case + defer order + loop break non-collision
  log: i64 = 0
  y := may_fail(-1) catch err {
    defer { log = log * 10 + 2 }
    if err == .Bad {
      log = log * 10 + 1
      yield 99
    }
    yield 0
  }
  if y != 99 || log != 12 { #panic("yield defer") }

  loop_sum: i64 = 0
  for i: i64 in -2..3 {
    v := may_fail(i) catch err {
      if err == .Stop { break }
      yield 10
    }
    loop_sum += #cast(i64, v)
  }
  if loop_sum != 20 { #panic("loop break vs yield") }

  // L2: struct literal field punning + expr case + expr if
  port: u16 = if true { 443 } else { 80 }
  tls := true
  c := Cfg{ port, tls }
  c2: Cfg = .{ port, tls: false }
  if c.port != 443 || !c.tls || c2.port != 443 || c2.tls { #panic("L2") }

  m := Mode.Prod(0)
  eff: u16 = case m {
    .Dev => 8080
    .Prod(p) => {
      chosen := if p == 0 { 443 } else { p }
      yield chosen
    }
  }
  if eff != 443 { #panic("expr case/if") }

  // L3: braceless catch control flow
  if test_l3_return(-1) != -1 || test_l3_return(7) != 7 { #panic("L3 return") }
  if (test_l3_err_fail(-1) catch 55) != 55 { #panic("L3 err fail") }

  // L4: [N]T and [..]T -> []const T
  fixed: [3]i64 = [10, 20, 30]
  if sum(fixed) != 60 { #panic("L4 fixed") }
  region {
    dyn_arr: [..]i64
    #push(&dyn_arr, 1)
    #push(&dyn_arr, 2)
    #push(&dyn_arr, 3)
    if sum(dyn_arr) != 6 || sum(&dyn_arr) != 6 { #panic("L4 dyn_arr") }

    // L7: return-type generic inference
    p1 := parse_port("8080") catch 0
    p2: u16 = parse.value("8443") catch 0
    if p1 != 8080 || p2 != 8443 { #panic("L7") }

    // C1: io + bufio
    cur := io.str_cursor("alpha\\nbeta-long-line-beyond-small-buf\\r\\n")
    br := bufio.reader_alloc(io.cursor_reader(&cur), 8)
    l1 := bufio.read_line_alloc(&br, 1024) catch #panic("l1")
    l2 := bufio.read_line_alloc(&br, 1024) catch #panic("l2")
    l3 := bufio.read_line_alloc(&br, 1024) catch #panic("l3")
    if l1.text != "alpha" || l2.text != "beta-long-line-beyond-small-buf" || !l3.eof { #panic("bufio") }

    // L12: testing + ui + http.serve_stream_with (zero #raw)
    work: [64]u8
    pctx := PropCtx{ cap: 64 }
    r1 := testing.check_property_with(testing.PropertyOptions{ seed: 1, cases: 8 }, work[..], prop_cb, &pctx)
    r2 := testing.check_property_stateless(testing.PropertyOptions{ seed: 1, cases: 8 }, work[..], prop_plain)
    if !r1.passed || !r2.passed { #panic("L12 testing") }

    fctx := FontCtx{ w: 8 }
    _ = sw.font(&fctx, sw_g, 16)
    _ = layout.font(&fctx, lay_a, lay_k, 16)

    req_cur := io.str_cursor("GET / HTTP/1.1\\r\\nHost: localhost\\r\\nConnection: close\\r\\n\\r\\n")
    out_buf: [1024]u8
    out_fmt := fmt.buffer(out_buf[..])
    st := SrvState{}
    scratch: [1024]u8
    http.serve_stream_with(io.cursor_reader(&req_cur), io.buffer_writer(&out_fmt), scratch[..], srv_handler, &st) catch #panic("serve_stream_with")
    if st.hits != 1 { #panic("L12 http") }

    // N1: enable_http2
    ecfg := evented.default_config()
    evented.enable_http2(&ecfg)
    if ecfg.receive_size < 32 * 1024 { #panic("N1") }

    // C3 & C4: fs + process
    _ = fs.is_dir(".")
    true_args: [1]str = ["true"]
    ex := process.status(true_args) catch #panic("status")
    if ex.code != 0 { #panic("status code") }
  }
}
'''

NEGATIVES = [
    ('l4_escape_fixed', 'fn bad() []const i64 {\n  a: [3]i64 = [1, 2, 3]\n  return a\n}\nfn main() { _ = bad() }\n', 'local storage'),
    ('l4_borrow_mut', 'fn main() {\n  region {\n    a: [..]i64\n    #push(&a, 1)\n    s: []const i64 = a\n    #push(&a, 2)\n    _ = s\n  }\n}\n', 'borrow'),
    ('l4_no_mut_slice', 'fn f(xs: []i64) { _ = xs }\nfn main() {\n  a: [2]i64 = [1, 2]\n  f(a)\n}\n', 'mismatch'),
    ('yield_in_defer', 'enum E { A }\nfn f() i64!E { fail .A }\nfn main() { x := f() catch { defer { yield 1 }\nyield 2 }\n_ = x }\n', 'deferred block'),
    ('yield_escape_region', 'fn main() { x := if true { region { p := #alloc(i64)\nyield p } } else { return }\n_ = x }\n', 'escapes its enclosing region'),
]

VET_SRC = '''fn take_bytes(b: []const u8) { _ = b }
fn take_ptr(p: *const i64) { _ = p }
fn main() {
  s := "hi"
  take_bytes(#cast([]const u8, s))
  x: i64 = 1
  p := &x
  take_ptr(#cast(*const i64, p))
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-ceremony-wins-') as temporary:
    root = Path(temporary)
    proj = root / 'app'
    proj.mkdir()
    (proj / 'main.dyn').write_text(PROGRAM)
    for name, flags in (('debug', ['--debug']), ('release', ['--release'])):
        exe = root / name
        subprocess.run([DYN, 'build', str(proj), *flags, '--quiet', '--no-cache', '--output', str(exe)],
                       check=True, timeout=120, env=ENV)
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0, (name, r.stdout, r.stderr)

    for name, code, needle in NEGATIVES:
        d = root / name
        d.mkdir()
        (d / 'main.dyn').write_text(code)
        r = subprocess.run([DYN, 'check', str(d)], capture_output=True, text=True, timeout=60, env=ENV)
        out = (r.stderr + r.stdout).lower()
        assert r.returncode != 0 and needle.lower() in out, (name, r.returncode, r.stderr, r.stdout)

    vet_dir = root / 'vet_case'
    vet_dir.mkdir()
    (vet_dir / 'main.dyn').write_text(VET_SRC)
    vr = subprocess.run([DYN, 'vet', str(vet_dir)], capture_output=True, text=True, timeout=60, env=ENV)
    vout = vr.stdout + vr.stderr
    assert vout.count('cast is implicit here') >= 2, vout

print('PASS ceremony-wins: yield, expr if/case, L2-L7, L12, stdlib wins, safety & vet checks')
