#!/usr/bin/env python3
"""Tests rich error context across core/io, std/fs, std/net/http, std/net/tls13,
std/db/postgres, std/db/redis, and vendor/sqlite, plus bare-metal core/io checks."""
import http.server
import os
import pathlib
import socketserver
import subprocess
import tempfile
import threading

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

BARE_METAL_SRC = r'''
use "core/fmt"
use "core/io"

pub fn check_bare_metal() usize {
  empty := io.ErrorContext{}
  if io.error_has_context(empty) { return 1 }
  ctx := io.error_context(.NotFound, "fs.open", "/boot/config", -2, "missing")
  if !io.error_has_context(ctx) { return 2 }
  storage: [128]u8
  buf := fmt.buffer(storage[..])
  io.write_error_context(io.buffer_writer(&buf), ctx) catch { return 3 }
  return fmt.bytes(&buf).len
}

fn main() {
  _ = check_bare_metal()
}
'''

HOST_SRC_TEMPLATE = r'''
use "core/bytes"
use "core/crypto/x509"
use "core/fmt"
use "core/io"
use "core/panic"
use "std/console"
use "std/fs"
use "std/net/http"
use tls13 "std/net/tls"
use pg "std/db/postgres"
use "std/db/redis"
use "vendor/sqlite"

struct Item {
  name: str,
  count: i64,
}

struct PgRow {
  id: i64,
  score: i32,
}

struct SqlRow {
  label: str,
  tiny: u8,
}

fn sink_write(_data: rawptr, source: []const u8) usize!io.IoErr {
  return source.len
}

fn test_core_io() {
  region {
    empty := io.ErrorContext{}
    panic.assert(!io.error_has_context(empty), "empty context should be false")
    plain_buf: [128]u8
    plain_text := io.format_error_context_to(plain_buf[..], io.error_context(.NotFound, "", "", 0, "")) catch {
      #panic("format plain")
    }
    panic.assert(plain_text == "not found", "plain format mismatch")

    ctx := io.error_context(.NotFound, "fs.open", "/etc/missing.conf", -2, "enoent")
    panic.assert(io.error_has_context(ctx), "non-empty context")
    buf_storage: [256]u8
    buf := fmt.buffer(buf_storage[..])
    io.write_error_context(io.buffer_writer(&buf), ctx) catch { #panic("write_error_context") }
    written := fmt.text(&buf)
    fmt_buf: [256]u8
    formatted := io.format_error_context_to(fmt_buf[..], ctx) catch { #panic("format_error_context") }
    panic.assert(written == formatted, "write vs format mismatch")
    panic.assert(formatted == "fs.open /etc/missing.conf: not found (code -2): enoent", "formatted text mismatch")
  }
}

fn expect_fs_open_not_found(path: str) bool {
  f := fs.open(path) catch err {
    return err == .NotFound
  }
  fs.close(&f)
  return false
}

fn expect_fs_read_fail(path: str) bool in region {
  _ = fs.read_all(path, 1024) catch { return true }
  return false
}

fn expect_fs_meta_fail(path: str) bool {
  _ = fs.metadata(path) catch { return true }
  return false
}

fn expect_http_get_json_fail(url: str) bool in region {
  _ = http.client_get_json<Item>(url) catch { return true }
  return false
}

fn expect_http_get_fail(url: str) bool in region {
  _ = http.client_get(url) catch { return true }
  return false
}

fn expect_pg_decode_fail(res: *const pg.QueryResult) bool in region {
  _ = pg.decode_rows<PgRow>(res) catch { return true }
  return false
}

fn expect_redis_get_str_fail(c: *redis.Client, key: str) bool in region {
  _ = redis.get_str(c, key) catch { return true }
  return false
}

fn expect_redis_incr_fail(c: *redis.Client, key: str) bool {
  _ = redis.incr(c, key) catch { return true }
  return false
}

fn expect_sqlite_query_one_fail(stmt: *sqlite.Statement) bool in region {
  _ = sqlite.query_one<SqlRow>(stmt) catch { return true }
  return false
}

fn test_fs() {
  region {
    fs.clear_last_error()
    panic.assert(!io.error_has_context(fs.last_error()), "cleared fs error")

    missing := "/nonexistent/dyn_err_ctx_file_98765"
    panic.assert(expect_fs_open_not_found(missing), "fs.open missing should fail NotFound")
    ctx := fs.last_error()
    panic.assert(ctx.err == .NotFound, "fs.open ctx.err")
    panic.assert(ctx.op == "fs.open", "fs.open ctx.op")
    panic.assert(ctx.subject == missing, "fs.open ctx.subject")
    panic.assert(ctx.code < 0, "fs.open ctx.code")

    panic.assert(expect_fs_read_fail("/nonexistent/dyn_err_ctx_read_98765"), "fs.read_all fail")
    rctx := fs.last_error()
    panic.assert(rctx.err == .NotFound, "fs.read_all ctx.err")
    panic.assert(rctx.op == "fs.read_all", "fs.read_all ctx.op")
    panic.assert(rctx.subject == "/nonexistent/dyn_err_ctx_read_98765", "fs.read_all ctx.subject")
    panic.assert(rctx.code < 0, "fs.read_all ctx.code")

    panic.assert(expect_fs_meta_fail("/nonexistent/dyn_err_ctx_meta_98765"), "fs.metadata fail")
    mctx := fs.last_error()
    panic.assert(mctx.op == "fs.metadata", "fs.metadata ctx.op")
    panic.assert(mctx.subject == "/nonexistent/dyn_err_ctx_meta_98765", "fs.metadata ctx.subject")

    fs.remove("/nonexistent/dyn_err_ctx_rm_98765") catch {}
    rmctx := fs.last_error()
    panic.assert(rmctx.op == "fs.remove", "fs.remove ctx.op")
    panic.assert(rmctx.subject == "/nonexistent/dyn_err_ctx_rm_98765", "fs.remove ctx.subject")

    fs.rename("/nonexistent/dyn_err_ctx_src_98765", "/nonexistent/dyn_err_ctx_dst_98765") catch {}
    rnctx := fs.last_error()
    panic.assert(rnctx.op == "fs.rename", "fs.rename ctx.op")
    panic.assert(rnctx.subject == "/nonexistent/dyn_err_ctx_src_98765", "fs.rename ctx.subject")

    fs.make_directory_all("") catch {}
    mdctx := fs.last_error()
    panic.assert(mdctx.op == "fs.make_directory_all", "fs.make_directory_all ctx.op")
    panic.assert(mdctx.err == .InvalidInput, "fs.make_directory_all ctx.err")

    fs_buf: [256]u8
    fs_text := io.format_error_context_to(fs_buf[..], rctx) catch { #panic("format fs ctx") }
    panic.assert(fs_text.len > 0, "fs formatted len")
  }
}

fn test_http() {
  region {
    // 422 status preserved in client_last_error
    http.client_clear_last_error()
    panic.assert(expect_http_get_json_fail("__BASE_URL__/status/422"), "422 should fail")
    d422 := http.client_last_error()
    panic.assert(d422.status == 422, "status 422")
    panic.assert(d422.op == "http.get_json", "op get_json")
    panic.assert(d422.host == "127.0.0.1", "host 127.0.0.1")

    // 429 & 503 statuses preserved
    panic.assert(expect_http_get_json_fail("__BASE_URL__/status/429"), "429 should fail")
    panic.assert(http.client_last_error().status == 429, "status 429")
    panic.assert(expect_http_get_json_fail("__BASE_URL__/status/503"), "503 should fail")
    panic.assert(http.client_last_error().status == 503, "status 503")

    // JSON decode parse_offset preserved
    panic.assert(expect_http_get_json_fail("__BASE_URL__/bad-json"), "bad json should fail")
    dj := http.client_last_error()
    panic.assert(dj.status == 200, "bad json status 200")
    panic.assert(dj.op == "http.get_json", "bad json op")
    panic.assert(dj.parse_offset == 24, "bad json parse_offset")

    // client_fetch_json preserves status & raw_body on non-2xx and decodes 2xx
    pool := http.ClientPool{}
    defer http.pool_close(&pool)
    jr_err := http.client_fetch_json<Item>(&pool, "__BASE_URL__/status/422", http.FetchOptions{}) catch {
      #panic("fetch_json 422 transport")
    }
    panic.assert(!jr_err.ok && jr_err.status == 422 && jr_err.raw_body == "{\"error\":\"invalid\"}", "fetch_json 422")

    jr_ok := http.client_fetch_json<Item>(&pool, "__BASE_URL__/good-json", http.FetchOptions{}) catch {
      #panic("fetch_json good")
    }
    panic.assert(jr_ok.ok && jr_ok.status == 200 && jr_ok.value.name == "dyn" && jr_ok.value.count == 42, "fetch_json good")

    // pool_connect_tcp failure records host
    panic.assert(expect_http_get_fail("http://127.0.0.1:1/"), "connect to port 1 should fail")
    dc := http.client_last_error()
    panic.assert(dc.op == "http.connect", "connect op")
    panic.assert(dc.host == "127.0.0.1", "connect host")
  }
}

fn test_tls13() {
  panic.assert(tls13.cert_error_text(.Expired) == "certificate expired", "expired text")
  panic.assert(tls13.cert_error_text(.Hostname) == "certificate hostname mismatch", "hostname text")
  panic.assert(tls13.cert_error_text(.Untrusted) == "untrusted certificate chain", "untrusted text")
  panic.assert(tls13.cert_error_text(.Signature) == "invalid certificate signature", "signature text")
  panic.assert(tls13.cert_error_text(.NotYetValid) == "certificate not yet valid", "notyetvalid text")
  panic.assert(tls13.cert_error_text(.TooDeep) == "certificate chain too deep", "toodeep text")

  empty_ders: []const []const u8
  dummy_one: [1][]const u8 = ["\x30\x00"]

  tls13.verify_cert_chain_at(empty_ders, dummy_one[..], "example.com", 1700000000) catch {}
  panic.assert(tls13.has_last_cert_error(), "has cert err 1")
  panic.assert(tls13.last_cert_error() == .Malformed, "empty chain -> Malformed")

  tls13.verify_cert_chain_at(dummy_one[..], empty_ders, "example.com", 1700000000) catch {}
  panic.assert(tls13.last_cert_error() == .Untrusted, "empty anchors -> Untrusted")

  tls13.verify_cert_chain_at(dummy_one[..], dummy_one[..], "", 1700000000) catch {}
  panic.assert(tls13.last_cert_error() == .Hostname, "empty hostname -> Hostname")

  tls13.verify_cert_chain_at(dummy_one[..], dummy_one[..], "example.com", 1700000000) catch {}
  panic.assert(tls13.last_cert_error() == .Malformed, "garbage der -> Malformed")
}

fn test_postgres() {
  // Build raw Postgres ErrorResponse payload with all 8 fields
  payload: []const u8 = "C23505\x00Mduplicate key value\x00DKey (email)=(a@b) already exists.\x00HUse ON CONFLICT\x00nusers_email_key\x00tusers\x00cemail\x00P42\x00\x00"
  parsed := pg.parse_error_response(payload)
  panic.assert(parsed.code == "23505", "pg code")
  panic.assert(parsed.message == "duplicate key value", "pg message")
  panic.assert(parsed.detail == "Key (email)=(a@b) already exists.", "pg detail")
  panic.assert(parsed.hint == "Use ON CONFLICT", "pg hint")
  panic.assert(parsed.constraint == "users_email_key", "pg constraint")
  panic.assert(parsed.table == "users", "pg table")
  panic.assert(parsed.column == "email", "pg column")
  panic.assert(parsed.position == "42", "pg position")

  // Frame ErrorResponse ('E') + ReadyForQuery ('Z') into an io.Cursor
  wire: [512]u8
  wpos: usize = 0
  wire[wpos] = 'E'
  wpos += 1
  elen := #cast(u32, payload.len + 4)
  wire[wpos] = #cast(u8, (elen >> 24) & 0xff)
  wire[wpos + 1] = #cast(u8, (elen >> 16) & 0xff)
  wire[wpos + 2] = #cast(u8, (elen >> 8) & 0xff)
  wire[wpos + 3] = #cast(u8, elen & 0xff)
  wpos += 4
  for b in payload {
    wire[wpos] = b
    wpos += 1
  }
  // ReadyForQuery ('Z', len 5, 'I')
  wire[wpos] = 'Z'
  wire[wpos + 1] = 0
  wire[wpos + 2] = 0
  wire[wpos + 3] = 0
  wire[wpos + 4] = 5
  wire[wpos + 5] = 'I'
  wpos += 6

  cur := io.cursor(wire[..wpos])
  c := pg.client(io.cursor_reader(&cur), io.Writer{ data: nil, write: sink_write })
  region query_mem {
    res := pg.query(&c, "INSERT INTO users(email) VALUES ('a@b')") catch { #panic("pg query wire") }
    panic.assert(res.has_error, "res.has_error")
    panic.assert(res.error_message == "duplicate key value", "res.error_message")
    panic.assert(res.error.code == "23505", "res.error.code")
    panic.assert(res.error.constraint == "users_email_key", "res.error.constraint")
  }
  // Must remain lifetime-safe after query_mem region has exited!
  le := pg.last_error(&c)
  panic.assert(le.code == "23505", "last_error code after region")
  panic.assert(le.message == "duplicate key value", "last_error message after region")
  panic.assert(le.detail == "Key (email)=(a@b) already exists.", "last_error detail after region")
  panic.assert(le.hint == "Use ON CONFLICT", "last_error hint after region")
  panic.assert(le.constraint == "users_email_key", "last_error constraint after region")
  panic.assert(le.table == "users", "last_error table after region")
  panic.assert(le.column == "email", "last_error column after region")
  panic.assert(le.position == "42", "last_error position after region")

  // Row decode error records failing column name
  region dec_mem {
    cols: [2]pg.Column = [pg.Column{ name: "id" }, pg.Column{ name: "score" }]
    fields: [2]pg.Field = [pg.Field{ value: "7" }, pg.Field{ value: "not_an_int" }]
    rows: [1]pg.Row = [pg.Row{ fields: fields[..] }]
    bad_res := pg.QueryResult{ columns: cols[..], rows: rows[..] }
    panic.assert(expect_pg_decode_fail(&bad_res), "bad pg decode should fail")
    de := pg.last_decode_error()
    panic.assert(de.column == "score", "decode error column")
    panic.assert(de.detail == "not_an_int", "decode error detail")
  }
}

fn test_redis() {
  region {
    replies: []const u8 = "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n-ERR value is not an integer or out of range\r\n+OK\r\n"
    cur := io.cursor(replies)
    c := redis.client(io.cursor_reader(&cur), io.Writer{ data: nil, write: sink_write })

    panic.assert(expect_redis_get_str_fail(&c, "myhash"), "redis get_str should fail on -WRONGTYPE")
    panic.assert(redis.last_error(&c) == "WRONGTYPE Operation against a key holding the wrong kind of value", "redis last_error 1")

    panic.assert(expect_redis_incr_fail(&c, "mytext"), "redis incr should fail on -ERR")
    panic.assert(redis.last_error(&c) == "ERR value is not an integer or out of range", "redis last_error 2")

    redis.set_ok(&c, "k", "v") catch { #panic("redis set_ok should succeed") }
    panic.assert(redis.last_error(&c) == "", "redis last_error cleared after OK")
  }
}

fn test_sqlite() {
  region {
    db := sqlite.open(":memory:") catch { #panic("sqlite open") }
    defer sqlite.close(db)

    sqlite.clear_error_detail()
    prep_failed := false
    sqlite.execute(db, "SELECT FROM BAD SYNTAX") catch { prep_failed = true }
    panic.assert(prep_failed, "bad sql should fail")
    pd := sqlite.last_error_detail()
    panic.assert(pd.op == "sqlite.prepare", "sqlite prepare op")
    panic.assert(pd.code == 1, "sqlite prepare code SQLITE_ERROR")
    panic.assert(pd.column_index == -1, "sqlite prepare col_index")

    sqlite.execute(db, "CREATE TABLE uniq_t(id INTEGER PRIMARY KEY, label TEXT, tiny INTEGER)") catch {
      #panic("sqlite create")
    }
    sqlite.execute(db, "INSERT INTO uniq_t VALUES(1, 'ok', 999)") catch { #panic("sqlite insert 1") }

    ins := sqlite.prepare(db, "INSERT INTO uniq_t VALUES(?, ?, ?)") catch { #panic("sqlite prep ins") }
    istmt := ins.statement
    defer sqlite.finalize(&istmt)
    step_failed := false
    sqlite.run(&istmt, 1, "dup", 10) catch err {
      step_failed = sqlite.constraint(err)
    }
    panic.assert(step_failed, "sqlite unique violation")
    sd := sqlite.last_error_detail()
    panic.assert(sd.op == "sqlite.step", "sqlite step op")
    panic.assert(sd.code == 19, "sqlite step primary SQLITE_CONSTRAINT")
    panic.assert((sd.extended_code & 255) == 19, "sqlite step extended code")

    sel := sqlite.prepare(db, "SELECT label, tiny FROM uniq_t") catch { #panic("sqlite prep sel") }
    sstmt := sel.statement
    defer sqlite.finalize(&sstmt)
    panic.assert(expect_sqlite_query_one_fail(&sstmt), "sqlite scan overflow u8 should fail")
    scd := sqlite.last_error_detail()
    panic.assert(scd.op == "sqlite.scan", "sqlite scan op")
    panic.assert(scd.column_index == 1, "sqlite scan column_index == 1")
  }
}

fn main() {
  test_core_io()
  test_fs()
  test_http()
  test_tls13()
  test_postgres()
  test_redis()
  test_sqlite()
  console.println("error context ok")
}
'''


class TestHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        pass

    def do_GET(self):
        if self.path == '/status/422':
            body = b'{"error":"invalid"}'
            self.send_response(422)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == '/status/429':
            body = b'rate limited'
            self.send_response(429)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == '/status/503':
            body = b'unavailable'
            self.send_response(503)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == '/bad-json':
            # Byte offset 24 is 'o' in oops
            body = b'{"name": "ok", "count": oops}'
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == '/good-json':
            body = b'{"name": "dyn", "count": 42}'
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.send_header('Content-Length', '0')
            self.end_headers()


class ReusableTCPServer(socketserver.TCPServer):
    allow_reuse_address = True


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-error-context-') as d:
        # 1. Bare-metal check for core/io ErrorContext on riscv64-none, riscv32-none, thumbv7em-none
        bm = pathlib.Path(d) / 'baremetal'
        bm.mkdir()
        (bm / 'main.dyn').write_text(BARE_METAL_SRC)
        for target in ('riscv64-none', 'riscv32-none', 'thumbv7em-none'):
            res = subprocess.run(
                [DYN, 'check', '--target', target, str(bm)],
                env=ENV, capture_output=True, text=True, timeout=60,
            )
            assert res.returncode == 0, f'bare-metal check failed for {target}:\n{res.stderr}'

        # 2. Host integration test with local HTTP server (debug + release)
        httpd = ReusableTCPServer(('127.0.0.1', 0), TestHandler)
        port = httpd.server_address[1]
        thread = threading.Thread(target=httpd.serve_forever, daemon=True)
        thread.start()
        try:
            proj = pathlib.Path(d) / 'host'
            proj.mkdir()
            src = HOST_SRC_TEMPLATE.replace('__BASE_URL__', f'http://127.0.0.1:{port}')
            (proj / 'main.dyn').write_text(src)
            for mode in ('--debug', '--release'):
                out = pathlib.Path(d) / f'prog{mode}'
                build = subprocess.run(
                    [DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                    env=ENV, capture_output=True, text=True, timeout=120,
                )
                assert build.returncode == 0, f'build {mode} failed:\n{build.stderr}'
                run = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, timeout=60)
                assert run.returncode == 0, f'run {mode} failed (rc={run.returncode}):\nstdout={run.stdout}\nstderr={run.stderr}'
                assert 'error context ok' in run.stdout, run.stdout
        finally:
            httpd.shutdown()
            httpd.server_close()

    print('PASS rich error context (core/io bare-metal + fs + http + tls13 + postgres + redis + sqlite)')


if __name__ == '__main__':
    main()
