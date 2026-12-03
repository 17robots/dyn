#!/usr/bin/env python3
"""Exercise progressive-disclosure defaults: stateless HTTP routing/listen,
socket.parse_ipv4, fs.IoErr, thread.run/scope_run, thread/pool.open, and
fiber.pool_open."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

SOURCE = """use "core/bytes"
use "core/fmt"
use "core/io"
use "core/sync/atomic"
use "heap/mem"
use "std/fiber"
use "std/fs"
use "std/net/http"
use "std/net/http/evented"
use "std/net/socket"
use "std/thread"
use tpool "std/thread/pool"

fn hello(res: *http.Response, req: *const http.Request) !http.IoErr {
  _ = req
  try http.text(res, 200, "hello")
}

fn greet(res: *http.Response, req: *const http.Request) !http.IoErr {
  name := try http.param(req, "name")
  try http.text(res, 200, name)
}

struct Counter {
  total: atomic.AtomicU64,
}

fn bump(c: *Counter) {
  _ = atomic.fetch_add_u64(&c.total, 1, atomic.Relaxed)
}

fn bump_fiber(c: *Counter) {
  fiber.pool_yield()
  _ = atomic.fetch_add_u64(&c.total, 1, atomic.Relaxed)
}

fn check_missing_file(path: str) !fs.IoErr {
  f := try fs.open(path)
  defer fs.close(&f)
}

fn test_parse_ipv4() {
  any := socket.parse_ipv4(":8080") catch { #panic("any") }
  if any.bytes[4] != 0 || any.bytes[7] != 0 || any.bytes[2] != 0x1f || any.bytes[3] != 0x90 {
    #panic("any bytes")
  }
  local := socket.parse_ipv4("localhost:3000") catch { #panic("localhost") }
  if local.bytes[4] != 127 || local.bytes[7] != 1 { #panic("localhost ip") }
  exact := socket.parse_ipv4("10.0.1.42:443") catch { #panic("exact") }
  if exact.bytes[4] != 10 || exact.bytes[6] != 1 || exact.bytes[7] != 42 { #panic("exact ip") }
  bad := ["", "127.0.0.1", "127.0.0.1:", "127.0.0.1:70000", "256.0.0.1:80", "1.2.3:80", "1.2.3.4.5:80", "a:b:80"]
  for text in bad {
    _ = socket.parse_ipv4(text) catch { continue }
    #panic("accepted bad ipv4")
  }
}

fn test_stateless_http() {
  routes := [
    http.handle_get("/", hello),
    http.handle_get("/hi/:name", greet),
  ]
  table := http.plain_router(routes[..])
  if table.failed { #panic("valid plain_router failed") }

  bad_routes := [http.handle_get("no-slash", hello)]
  bad_table := http.plain_router(bad_routes[..])
  if !bad_table.failed { #panic("bad plain_router accepted") }

  // listen refuses bad address or bad routes before binding.
  bad_addr_ok := true
  evented.listen("not-an-address", routes[..], evented.ListenOptions{}) catch { bad_addr_ok = false }
  if bad_addr_ok { #panic("listen accepted bad address") }

  bad_route_ok := true
  evented.listen("127.0.0.1:0", bad_routes[..], evented.ListenOptions{}) catch { bad_route_ok = false }
  if bad_route_ok { #panic("listen accepted bad route") }

  // Dispatch directly in memory via http.server / io.Reader + io.Writer.
  req_bytes := "GET /hi/dyn HTTP/1.1\\r\\nHost: localhost\\r\\n\\r\\n"
  in_cursor := io.cursor(req_bytes)
  out_buf: [512]u8
  out_cursor := fmt.buffer(out_buf[..])
  storage: [1024]u8
  srv := http.server(io.cursor_reader(&in_cursor), io.buffer_writer(&out_cursor), storage[..])
  rec := http.receive(&srv) catch { #panic("receive failed") }
  http.dispatch_plain(&table, &rec.response, &rec.request) catch { #panic("dispatch_plain failed") }
  written := fmt.bytes(&out_cursor)
  if !bytes.contains(written, "200 OK") || !bytes.contains(written, "dyn") {
    #panic("unexpected stateless dispatch output")
  }
}

fn test_fs_alias() {
  failed := false
  check_missing_file("/definitely-missing-dyn-ergonomic-test") catch { failed = true }
  if !failed { #panic("missing file succeeded") }
}

fn test_thread_and_pools() {
  arena := mem.arena_alloc(256 * mem.KiB)
  defer mem.arena_release(arena)

  // thread.run + join
  c := Counter{}
  t := thread.run(arena, bump, &c, thread.SpawnOptions{}) catch { #panic("thread.run") }
  thread.join(t) catch { #panic("thread.join") }

  // thread.scope_run
  scope := thread.scope(arena)
  for i in 0..4 {
    _ = i
    thread.scope_run(&scope, bump, &c, thread.SpawnOptions{}) catch { #panic("scope_run") }
  }
  thread.scope_join(&scope)

  // std/thread/pool.open
  p := tpool.open(arena, tpool.Options{ workers: 2 }) catch { #panic("pool.open") }
  for i in 0..6 {
    _ = i
    if !tpool.submit(p, bump, &c) { #panic("pool.submit") }
  }
  tpool.wait(p)
  tpool.stop(p) catch { #panic("pool.stop") }

  // std/fiber.pool_open + inferred pool_submit
  fp := fiber.pool_open(arena, fiber.PoolOptions{ workers: 2 }) catch { #panic("fiber.pool_open") }
  defer fiber.pool_shutdown(fp)
  for i in 0..5 {
    _ = i
    fiber.pool_submit(fp, bump_fiber, &c) catch { #panic("fiber.pool_submit") }
  }
  fiber.pool_wait_idle(fp)

  got := atomic.load_u64(&c.total, atomic.Acquire)
  if got != 16 { #panic("wrong total count") }
}

fn main() {}
"""

with tempfile.TemporaryDirectory(prefix='dyn-ergonomics-') as tmp:
    mod = Path(tmp)
    (mod / 'main.dyn').write_text(SOURCE, encoding='utf-8')
    res = subprocess.run([DYN, 'test', str(mod)], capture_output=True, text=True, env=ENV, timeout=120)
    assert res.returncode == 0, res.stdout + res.stderr
    assert '4 passed; 0 failed' in res.stdout, res.stdout
print('PASS ergonomic defaults: parse_ipv4, stateless HTTP/listen, fs.IoErr, thread.run/scope_run, pool.open, fiber.pool_open')
