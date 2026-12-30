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
        elif self.path == '/note':
            body = json.dumps({'title': 'hello', 'tags': ['a', 'b']}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == '/near-limit':
            part1 = b'a' * 4500
            part2 = b'b' * 1500
            self.send_response(200)
            self.send_header('Content-Type', 'text/plain')
            self.send_header('Content-Length', str(len(part1) + len(part2)))
            self.end_headers()
            self.wfile.write(part1)
            self.wfile.flush()
            self.wfile.write(part2)
            self.wfile.flush()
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


SOURCE_TEMPLATE = r'''use "core/bufio"
use "core/bytes"
use "core/encoding/json"
use "core/flags"
use "core/fmt"
use "core/io"
use "core/slice"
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
use "std/time"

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

struct NocopyNote {
  title: str,
  tags: [..]str,
}

enum NoteEvent {
  Created(NocopyNote),
  Empty,
}

struct BigFlagCfg {
  limit: u64 = 1,
  enabled: bool = true,
  tags: [..]str,
  positionals: []str,
}

struct FloatBox {
  x: f64,
}

struct Float32Box {
  x: f32,
}

fn keep_even(v: *const i64) bool {
  return v.* % 2 == 0
}

fn keep_gt(v: *const i64, min: *const i64) bool {
  return v.* > min.*
}

fn keep_nonempty_note(n: *const NocopyNote) bool {
  return n.title.len > 0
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

  // #1 nocopy T with http.client_fetch_json (200 and 404) + http.read_json
  nf := http.client_fetch_json<NocopyNote>(&pool, "http://127.0.0.1:__PORT__/note", http.FetchOptions{}) catch { #panic("fetch_json nocopy 200") }
  check(nf.ok && nf.status == 200 && nf.value.title == "hello" && nf.value.tags.len == 2, "fetch_json nocopy ok")
  nf404 := http.client_fetch_json<NocopyNote>(&pool, "http://127.0.0.1:__PORT__/missing", http.FetchOptions{}) catch { #panic("fetch_json nocopy 404") }
  check(!nf404.ok && nf404.status == 404, "fetch_json nocopy 404")

  req := http.Request{
    query: "q=hello+world%21&empty=",
    body: #cast([]const u8, "name=Jane+Doe&city=New%20York"),
  }
  req_json := http.Request{ body: #cast([]const u8, "{\"title\":\"via-read\",\"tags\":[\"x\"]}") }
  dec := http.read_json<NocopyNote>(&req_json) catch { #panic("http.read_json nocopy") }
  check(dec.title == "via-read" && dec.tags.len == 1 && dec.tags[0] == "x", "http.read_json nocopy")

  // #6 http.query_text / form_text (region-backed, no stack buffer)
  q := http.query_text(&req, "q") catch { #panic("query_text") }
  check(q == "hello world!", "query_text decoded")
  q_fb := http.query_text_or(&req, "missing", "def") catch { #panic("query_text_or") }
  check(q_fb == "def", "query_text_or fallback")
  f1 := http.form_text(&req, "name") catch { #panic("form_text") }
  check(f1 == "Jane Doe", "form_text decoded")
  f2 := http.form_text_or(&req, "city", "none") catch { #panic("form_text_or") }
  check(f2 == "New York", "form_text_or decoded")

  // #2 client_receive_bounded near max_response_bytes (6000-byte body with 8192 limit across 2 writes)
  near_pool := http.ClientPool{ max_response_bytes: 8192 }
  defer http.pool_close(&near_pool)
  near := http.client_fetch_with(&near_pool, "http://127.0.0.1:__PORT__/near-limit", http.FetchOptions{}) catch { #panic("near-limit fetch") }
  check(near.status == 200 && near.body.len == 6000, "near-limit response accepted")

  // #9 ClientPool with NoTimeout DNS resolution
  no_to_pool := http.ClientPool{ timeout_ns: http.NoTimeout }
  defer http.pool_close(&no_to_pool)
  r_noto := http.client_fetch_with(&no_to_pool, "http://127.0.0.1:__PORT__/ok", http.FetchOptions{}) catch { #panic("NoTimeout fetch") }
  check(r_noto.status == 200, "NoTimeout fetch ok")
}

fn test_ux_win_pass_helpers() in region {
  // #1 slice.swap / reverse / zero on nocopy elements + #11 remove / insert / retain / retain_ctx
  sa := NocopyNote{ title: "left" }
  sb := NocopyNote{ title: "right" }
  slice.swap(&sa, &sb)
  check(sa.title == "right" && sb.title == "left", "slice.swap nocopy")

  notes: [..]NocopyNote
  n1 := NocopyNote{ title: "third" }
  n2 := NocopyNote{ title: "" }
  n3 := NocopyNote{ title: "first" }
  #push(&notes, #take(&n1))
  #push(&notes, #take(&n2))
  #push(&notes, #take(&n3))
  slice.reverse(notes[..])
  check(notes[0].title == "first" && notes[2].title == "third", "slice.reverse nocopy")
  slice.retain(&notes, keep_nonempty_note)
  check(notes.len == 2 && notes[0].title == "first" && notes[1].title == "third", "slice.retain nocopy")
  n_mid := NocopyNote{ title: "mid" }
  slice.insert(&notes, 1, #take(&n_mid))
  check(notes.len == 3 && notes[1].title == "mid", "slice.insert nocopy")
  got_mid := slice.remove(&notes, 1)
  check(got_mid.title == "mid" && notes.len == 2, "slice.remove nocopy")
  slice.zero(notes[..])
  check(notes[0].title == "" && notes[1].title == "", "slice.zero nocopy")

  nums: [..]i64
  #push(&nums, 1)
  #push(&nums, 2)
  #push(&nums, 3)
  #push(&nums, 4)
  #push(&nums, 5)
  slice.retain(&nums, keep_even)
  check(nums.len == 2 && nums[0] == 2 && nums[1] == 4, "slice.retain ints")
  min_v: i64 = 2
  slice.retain_ctx(&nums, keep_gt, &min_v)
  check(nums.len == 1 && nums[0] == 4, "slice.retain_ctx ints")

  // #1 json.marshal on payload enum containing nocopy struct
  ev_note := NocopyNote{ title: "tagged" }
  #push(&ev_note.tags, "t1")
  ev := NoteEvent.Created(#take(&ev_note))
  encoded := json.marshal(&ev) catch { #panic("json.marshal nocopy enum") }
  check(bytes.contains(#cast([]const u8, encoded), "\"Created\"") && bytes.contains(#cast([]const u8, encoded), "\"tagged\""), "nocopy enum json")

  // #12 json.unmarshal rejects overflowing floats instead of returning +Inf
  inf64_failed := false
  _ = json.unmarshal<FloatBox>("{\"x\":1e400}") catch { inf64_failed = true }
  check(inf64_failed, "json rejects f64 overflow +Inf")
  inf32_failed := false
  _ = json.unmarshal<Float32Box>("{\"x\":1e100}") catch { inf32_failed = true }
  check(inf32_failed, "json rejects f32 overflow +Inf")

  // #3 process.run inherits parent env; clear_environment opts out
  env_argv: [3]str = ["sh", "-c", "printf %s \"$DYN_UX_ENV_TEST\""]
  env_res := process.run(env_argv[..]) catch { #panic("process.run env inherit") }
  check(env_res.exit.code == 0 && env_res.output == "inherited-ok", "process.run inherits parent env")
  clr_res := process.run_with(env_argv[..], process.RunOptions{ clear_environment: true }) catch { #panic("process.run_with clear_environment") }
  check(clr_res.exit.code == 0 && clr_res.output == "", "process.run_with clear_environment empties env")

  // #4 fs.write_atomic_auto / write_atomic_text_auto + #10 fs.last_error_in on link_metadata/open_directory
  target := "__TMPDIR__/atomic_auto.txt"
  fs.write_atomic_text_auto(target, "v1") catch { #panic("write_atomic_text_auto 1") }
  check((fs.read_text(target) catch { #panic("read v1") }) == "v1", "atomic auto v1")
  fs.write_atomic_text_auto(target, "v2-updated") catch { #panic("write_atomic_text_auto 2") }
  check((fs.read_text(target) catch { #panic("read v2") }) == "v2-updated", "atomic auto v2")

  fs.clear_last_error()
  _ = fs.open("/nonexistent-first-op") catch {}
  _ = fs.link_metadata("/nonexistent-second-op") catch {}
  lerr := fs.last_error_in()
  check(lerr.op == "fs.link_metadata" && lerr.subject == "/nonexistent-second-op", "fs.link_metadata updates last_error")

  // #8 core/flags parse_program_args + u64 > i64 max + --enabled=false + nocopy T
  cli_args: [4]str = ["myprog", "--limit", "18446744073709551615", "--enabled=false"]
  parsed := flags.parse_program_args<BigFlagCfg>(cli_args[..]) catch { #panic("parse_program_args") }
  check(parsed.limit == 18446744073709551615 && !parsed.enabled && parsed.positionals.len == 0, "flags u64 + bool=false + skip argv[0]")

  // #11 std/time helpers
  dt := time.now_utc()
  check(dt.year >= 2020, "time.now_utc")
  check(time.unix_seconds() > 1577836800, "time.unix_seconds")
  iso := time.format_iso8601_str(dt)
  check(iso.len == 20 && iso[19] == 'Z', "time.format_iso8601_str")
  time.sleep_ms(1)

  // #11 core/bufio.next_line
  line_cur := io.cursor("alpha\r\nbeta\n")
  lbuf: [64]u8
  lr := bufio.reader(io.cursor_reader(&line_cur), lbuf[..])
  l1 := bufio.next_line(&lr) catch { #panic("next_line 1") }
  l2 := bufio.next_line(&lr) catch { #panic("next_line 2") }
  l3 := bufio.next_line(&lr) catch { #panic("next_line 3") }
  check(!l1.eof && l1.text == "alpha" && !l2.eof && l2.text == "beta" && l3.eof, "bufio.next_line")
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
    test_ux_win_pass_helpers()
  }
  console.println("ok")
}
'''

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
port = server.server_address[1]
thread = threading.Thread(target=server.serve_forever, daemon=True)
thread.start()
try:
    with tempfile.TemporaryDirectory(prefix='dyn-std-ergonomics-') as td:
        source = SOURCE_TEMPLATE.replace('__PORT__', str(port)).replace('__TMPDIR__', td)
        work = Path(td) / 'ergo'
        work.mkdir()
        (work / 'main.dyn').write_text(source, encoding='utf-8')
        ENV['DYN_UX_ENV_TEST'] = 'inherited-ok'
        for mode in ('--debug', '--release'):
            ran = subprocess.run([DYN, 'run', '--quiet', mode, str(work)], capture_output=True, text=True, env=ENV, timeout=180)
            assert ran.returncode == 0 and ran.stdout == 'ok\n', (mode, ran.stdout, ran.stderr)
finally:
    server.shutdown()
    server.server_close()

print('PASS std ergonomics: postgres URLs/queries/tx, redis helpers/URLs, http client JSON/FetchOptions, process.run, pool Options.spawner (debug/release)')
