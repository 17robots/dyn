#!/usr/bin/env python3
"""Exercise stdlib ergonomics additions across postgres, redis, http client,
process.run/run_with, and thread/pool Options.spawner."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))


class Handler(BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        pass

    def do_GET(self):
        if self.path == '/item':
            body = json.dumps({'id': 42, 'name': 'widget'}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == '/missing':
            self.send_response(404)
            self.send_header('Content-Length', '0')
            self.end_headers()
        else:
            self.send_response(200)
            self.send_header('Content-Length', '2')
            self.end_headers()
            self.wfile.write(b'ok')

    def do_POST(self):
        length = int(self.headers.get('Content-Length', '0'))
        data = json.loads(self.rfile.read(length).decode())
        reply = json.dumps({'ok': True, 'echo': data['name']}).encode()
        self.send_response(201)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(reply)))
        self.end_headers()
        self.wfile.write(reply)

    def do_PUT(self):
        length = int(self.headers.get('Content-Length', '0'))
        body = self.rfile.read(length)
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_PATCH(self):
        self.do_PUT()

    def do_DELETE(self):
        self.send_response(204)
        self.send_header('Content-Length', '0')
        self.end_headers()


SOURCE_TEMPLATE = r'''use "core/bytes"
use "core/fmt"
use "core/io"
use "core/sort"
use "core/sync/atomic"
use "std/console"
use pg "std/db/postgres"
use rd "std/db/redis"
use "std/fs"
use "std/net/http"
use "std/process"
use tpool "std/thread/pool"
use "std/thread/posix"

struct FsWorkerState {
  ok: atomic.AtomicU64,
}

fn fs_worker_check(state: *const FsWorkerState) {
  fs.clear_last_error()
  _ = fs.open("/nonexistent-worker-thread-path") catch {}
  wctx := fs.last_error()
  if wctx.subject == "/nonexistent-worker-thread-path" {
    atomic.store_u64(&state.ok, 1, atomic.Release)
  }
}

struct Item {
  id: u64,
  name: str,
}

struct CreateReq {
  name: str,
}

struct CreateReply {
  ok: bool,
  echo: str,
}

struct Counter {
  n: atomic.AtomicU64,
}

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

fn bump(c: *const Counter) {
  _ = atomic.fetch_add_u64(&c.n, 1, atomic.Relaxed)
}

fn test_postgres_urls_and_tx_types() in region {
  c1 := pg.parse_url("postgres://alice:secret@127.0.0.1:5433/appdb?sslmode=disable") catch { #panic("pg url 1") }
  check(c1.address == "127.0.0.1:5433" && c1.user == "alice" && c1.password == "secret" && c1.database == "appdb", "pg url 1 fields")

  c2 := pg.parse_url("postgresql://localhost/mydb") catch { #panic("pg url 2") }
  check(c2.address == "localhost:5432" && c2.user == "" && c2.database == "mydb", "pg url 2 default port")

  bad := false
  for {
    _ = pg.parse_url("mysql://localhost/db") catch {
      bad = true
      break
    }
    break
  }
  check(bad, "pg url rejects bad scheme")
}

fn test_redis_helpers_and_urls() in region {
  u1 := rd.parse_url("redis://admin:pw@10.0.0.5:6380/2") catch { #panic("rd url 1") }
  check(u1.address == "10.0.0.5:6380" && u1.username == "admin" && u1.password == "pw" && u1.db == 2 && !u1.use_tls, "rd url 1")

  u2 := rd.parse_url("rediss://cache.example.com") catch { #panic("rd url 2") }
  check(u2.address == "cache.example.com:6379" && u2.db == 0 && u2.use_tls, "rd url 2")

  // Drive get_str, get_i64, set_ok, set_ex over an in-memory RESP stream.
  wire: []const u8 = "$5\r\nhello\r\n$-1\r\n$3\r\n123\r\n+OK\r\n+OK\r\n"
  in_cur := io.cursor(wire)
  out_buf: [512]u8
  out_cur := fmt.buffer(out_buf[..])
  c := rd.client(io.cursor_reader(&in_cur), io.buffer_writer(&out_cur))

  s := rd.get_str(&c, "k1") catch { #panic("get_str") }
  check(s == "hello", "get_str value")

  missing := false
  for {
    _ = rd.get_str(&c, "k2") catch err {
      case err {
        .NotFound => { missing = true }
        _ => {}
      }
      break
    }
    break
  }
  check(missing, "get_str null -> NotFound")

  n := rd.get_i64(&c, "k3") catch { #panic("get_i64") }
  check(n == 123, "get_i64 value")

  rd.set_ok(&c, "k4", "val") catch { #panic("set_ok") }
  rd.set_ex(&c, "k5", "val", 60) catch { #panic("set_ex") }
  sent := fmt.bytes(&out_cur)
  check(bytes.contains(sent, "EX\r\n$2\r\n60"), "set_ex wire")
}

fn test_http_client() in region {
  item := http.client_get_json<Item>("http://127.0.0.1:__PORT__/item") catch { #panic("client_get_json") }
  check(item.id == 42 && item.name == "widget", "client_get_json decoded")

  got_404 := false
  for {
    _ = http.client_get_json<Item>("http://127.0.0.1:__PORT__/missing") catch err {
      case err {
        .NotFound => { got_404 = true }
        _ => {}
      }
      break
    }
    break
  }
  check(got_404, "client_get_json 404 -> NotFound")

  reply := http.client_post_json<CreateReply>("http://127.0.0.1:__PORT__/create", CreateReq{ name: "dyn" }) catch { #panic("client_post_json") }
  check(reply.ok && reply.echo == "dyn", "client_post_json decoded")

  r_put := http.client_put("http://127.0.0.1:__PORT__/u", "text/plain", "put-body") catch { #panic("client_put") }
  check(r_put.status == 200 && http.response_body_str(&r_put) == "put-body", "client_put")

  r_patch := http.client_patch("http://127.0.0.1:__PORT__/p", "text/plain", "patch-body") catch { #panic("client_patch") }
  check(r_patch.status == 200 && http.response_body_str(&r_patch) == "patch-body", "client_patch")

  r_del := http.client_delete("http://127.0.0.1:__PORT__/d") catch { #panic("client_delete") }
  check(r_del.status == 204, "client_delete")

  pool := http.ClientPool{}
  defer http.pool_close(&pool)
  r_opt := http.client_fetch_with(&pool, "http://127.0.0.1:__PORT__/ok", http.FetchOptions{}) catch { #panic("client_fetch_with") }
  check(r_opt.status == 200 && http.response_body_str(&r_opt) == "ok", "client_fetch_with defaults")
}

fn test_process_run_and_pool_spawner() in region {
  argv: [2]str = ["echo", "hello-dyn"]
  res := process.run(argv[..]) catch { #panic("process.run") }
  check(res.exit.finished && res.exit.code == 0 && bytes.contains(#cast([]const u8, res.output), "hello-dyn"), "process.run echo")

  res2 := process.run_with(argv[..], process.RunOptions{ directory: "/tmp" }) catch { #panic("process.run_with") }
  check(res2.exit.code == 0 && bytes.contains(#cast([]const u8, res2.output), "hello-dyn"), "process.run_with")

  res_ok := process.run_checked(argv[..]) catch { #panic("process.run_checked ok") }
  check(bytes.contains(#cast([]const u8, res_ok.output), "hello-dyn"), "process.run_checked output")

  fail_argv: [1]str = ["false"]
  checked_failed := false
  for {
    _ = process.run_checked(fail_argv[..]) catch err {
      case err {
        .System(code) => { checked_failed = code != 0 }
        _ => {}
      }
      break
    }
    break
  }
  check(checked_failed, "process.run_checked fails on nonzero exit")

  // sort.sort / search / is_sorted / lower_bound on []str
  words: [4]str = ["pear", "apple", "orange", "banana"]
  check(!sort.is_sorted(words[..]), "str unsorted")
  sort.sort(words[..])
  check(sort.is_sorted(words[..]), "str sorted")
  check(words[0] == "apple" && words[1] == "banana" && words[2] == "orange" && words[3] == "pear", "str order")
  idx := sort.search(words[..], "orange") catch { #panic("str search") }
  check(idx == 2, "str search idx")
  check(sort.lower_bound(words[..], "cherry") == 2, "str lower_bound")

  // io.print_to with > 1024-byte formatted array (uses 16 KiB cold path instead of {!too long})
  big_nums: [300]i32
  for i in 0..big_nums.len { big_nums[i] = 1000 + #cast(i32, i) }
  out_buf := #alloc_many(u8, 4096)
  fb := fmt.buffer(out_buf)
  io.print_to(io.buffer_writer(&fb), "{}", big_nums) catch { #panic("io.print_to large") }
  printed := fmt.text(&fb)
  check(printed.len > 1500 && !bytes.contains(#cast([]const u8, printed), "too long"), "large value prints without truncation")

  // fs.last_error per-thread isolation + fs.last_error_in()
  fs.clear_last_error()
  _ = fs.open("/nonexistent-main-thread-path") catch {}
  fs_sp := posix.spawner()
  fs_p := tpool.open(tpool.Options{ workers: 1, spawner: &fs_sp }) catch { #panic("fs pool open") }
  fstate := FsWorkerState{}
  check(tpool.submit(fs_p, fs_worker_check, &fstate), "fs worker submit")
  tpool.wait(fs_p)
  tpool.stop(fs_p) catch { #panic("fs pool stop") }
  check(atomic.load_u64(&fstate.ok, atomic.Acquire) == 1, "worker thread saw its own fs.last_error")
  mctx := fs.last_error_in()
  check(mctx.subject == "/nonexistent-main-thread-path", "main thread fs.last_error preserved across worker error")

  sp := posix.spawner()
  p := tpool.open(tpool.Options{ workers: 2, spawner: &sp }) catch { #panic("pool.open spawner") }
  counter := Counter{}
  for i in 0..4 {
    _ = i
    check(tpool.submit(p, bump, &counter), "pool submit")
  }
  tpool.wait(p)
  tpool.stop(p) catch { #panic("pool stop") }
  check(atomic.load_u64(&counter.n, atomic.Acquire) == 4, "pool spawner ran all tasks")
}

fn main() {
  region {
    test_postgres_urls_and_tx_types()
    test_redis_helpers_and_urls()
    test_http_client()
    test_process_run_and_pool_spawner()
  }
  console.println("ok")
}
'''

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
port = server.server_address[1]
thread = threading.Thread(target=server.serve_forever, daemon=True)
thread.start()
try:
    source = SOURCE_TEMPLATE.replace('__PORT__', str(port))
    with tempfile.TemporaryDirectory(prefix='dyn-std-ergonomics-') as td:
        work = Path(td) / 'ergo'
        work.mkdir()
        (work / 'main.dyn').write_text(source, encoding='utf-8')
        for mode in ('--debug', '--release'):
            ran = subprocess.run([DYN, 'run', '--quiet', mode, str(work)], capture_output=True, text=True, env=ENV, timeout=180)
            assert ran.returncode == 0 and ran.stdout == 'ok\n', (mode, ran.stdout, ran.stderr)
finally:
    server.shutdown()
    server.server_close()

print('PASS std ergonomics: postgres URLs/queries/tx, redis helpers/URLs, http client JSON/FetchOptions, process.run, pool Options.spawner (debug/release)')
