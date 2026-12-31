#!/usr/bin/env python3
"""Verify Phase 4 SDK ergonomics: mem.Temp, heap-backed Array/Map, Set, flags.parse_struct,
fs.read_text/open_dir, thread.parallel_for, net.listen_tcp/connect_tcp + websocket,
postgres.decode_rows, http.json_value/read_json."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

SOURCE = r'''#file(raw)
use bytes "core/bytes"
use fmt "core/fmt"
use io "core/io"
use flags "core/flags"
use fs "std/fs"
use net "std/net"
use socket "std/net/socket"
use http "std/net/http"
use ws "std/net/websocket"
use pg "std/db/postgres"
use redis "std/db/redis"
use thread "std/thread"
use console "std/console"

fn check(ok: bool, msg: []const u8) {
  if !ok { #panic(msg) }
}

struct CliArgs {
  host: []const u8,
  port: u16,
  dry_run: bool,
  ratio: f64,
  positionals: [][]const u8,
}

struct UserRow {
  id: i64,
  name: []const u8,
  active: bool,
  score: f64,
}

struct Payload {
  title: []const u8,
  count: i32,
}

struct ParallelCtx {
  data: []u64,
}

fn fill_squares(ctx: *const ParallelCtx, start: usize, end: usize) {
  for i in start..end {
    v := #cast(u64, i)
    ctx.data[i] = v * v
  }
}

struct WsServerCtx {
  listener: *net.Listener,
  ok: bool,
}

fn run_ws_server(ctx: *WsServerCtx) {
  region {
    conn := net.listener_accept(ctx.listener) catch { return }
    defer net.connection_close(&conn)
    sock := ws.accept_connection(&conn) catch { return }
    ev := ws.connection_receive(&sock) catch { return }
    if ev.detail == .Ready && bytes.equal(ev.payload, "hello ws") {
      ws.send_text(&sock, "world ws") catch { return }
      ctx.ok = true
    }
  }
}

fn main() !io.IoErr {
  region app {
    // 1. Nested scratch region
    region scratch {
      tmp := #alloc_many(u8, 1024)
      check(tmp.len == 1024, "scratch push")
    }

    // 2. Dynamic array [..]u64 with growth and clear
    xs: [..]u64
    for i in 0..5000 {
      #push(&xs, #cast(u64, i * 3))
    }
    check(xs.len == 5000, "array len")
    check(xs[4999] == 4999 * 3, "array value")
    #clear(&xs)
    check(xs.len == 0, "array cleared")

    // 3. Built-in map[i64]i64 with growth, lookup, delete, clear
    m: map[i64]i64
    for i in 0..2000 {
      #set(&m, #cast(i64, i), #cast(i64, i * 7))
    }
    check(m.len == 2000, "map len")
    mp := #get(&m, 1234) catch nil
    check(mp != nil && mp.* == 1234 * 7, "map lookup")
    check((#delete(&m, 1234) catch -1) == 1234 * 7, "map remove")
    check(!(1234 in m), "map removed")
    #clear(&m)
    check(m.len == 0, "map cleared")

    // 4. Set via map[K]bool (including str)
    seen: map[str]bool
    check(!("alpha" in seen), "set absent")
    #set(&seen, "alpha", true)
    check("alpha" in seen, "set insert 1")
    #set(&seen, "beta", true)
    check(seen.len == 2, "set len")
    check("beta" in seen, "set contains")
    check(#delete(&seen, "alpha") catch false, "set remove")
    check(seen.len == 1, "set len after remove")
    walked: usize = 0
    for key in seen {
      check(key == "beta", "set walk item")
      walked += 1
    }
    check(walked == 1, "set walk count")

    hset: map[u32]bool
    for i in 0..500 {
      #set(&hset, #cast(u32, i), true)
    }
    check(hset.len == 500 && (499 in hset), "u32 set")

    // 5. Reflection flags.parse_struct<CliArgs>
    argv: [6]str = ["--port", "9090", "--dry-run", "--ratio=2.25", "input.dyn", "extra"]
    cli := flags.parse_struct<CliArgs>(argv[..]) catch { #panic("flags.parse_struct") }
    check(cli.host.len == 0, "flag zero default")
    check(cli.port == 9090, "flag u16")
    check(cli.dry_run, "flag bool kebab")
    check(cli.ratio > 2.24 && cli.ratio < 2.26, "flag f64")
    check(cli.positionals.len == 2 && bytes.equal(cli.positionals[0], "input.dyn"), "flag positionals")

    // 6. fs.read_text and fs.open_dir
    text := try fs.read_text("fixture.txt")
    check(text == "hello dyn sdk\n", "fs.read_text")
    dir := try fs.open_dir(".")
    defer fs.close_directory(&dir)
    found_fixture := false
    for try fs.next_entry(&dir) {
      if dir.item.name == "fixture.txt" { found_fixture = true }
    }
    check(found_fixture, "fs.open_dir")

    // 7. thread.parallel_for
    vals := #alloc_many(u64, 4096)
    pctx := ParallelCtx{ data: vals }
    try thread.parallel_for_raw(vals.len, &pctx, #cast(fn(rawptr, usize, usize), fill_squares))
    for i in 0..vals.len {
      v := #cast(u64, i)
      check(vals[i] == v * v, "parallel_for result")
    }

    // 8. net.listen_tcp + connect_tcp + websocket accept_connection/connect_connection/send_text
    listener := try net.listen_tcp("127.0.0.1:0", 8)
    defer net.listener_close(&listener)
    addr: socket.Address
    try socket.local_address(listener.descriptor, &addr)
    port := socket.address_ip(&addr).port
    addr_buf: [64]u8
    ab := fmt.buffer(addr_buf[..])
    fmt.print(&ab, "127.0.0.1:{}", port)
    ws_addr := fmt.text(&ab)
    sctx := WsServerCtx{ listener: &listener }
    sc := thread.scope()
    try thread.scope_spawn_raw(&sc, #cast(fn(rawptr), run_ws_server), &sctx, thread.SpawnOptions{})
    client_conn := try net.connect_tcp(ws_addr)
    defer net.connection_close(&client_conn)
    cws := try ws.connect_connection(&client_conn, ws_addr, "/chat")
    try ws.send_text(&cws, "hello ws")
    reply := try ws.connection_receive(&cws)
    check(reply.detail == .Ready && bytes.equal(reply.payload, "world ws"), "websocket echo")
    thread.scope_join(&sc)
    check(sctx.ok, "websocket server ok")

    // 9. postgres.decode_rows<UserRow>
    cols: [4]pg.Column = [
      pg.Column{ name: "id" },
      pg.Column{ name: "name" },
      pg.Column{ name: "active" },
      pg.Column{ name: "score" },
    ]
    f0: [4]pg.Field = [
      pg.Field{ value: "42" },
      pg.Field{ value: "ada" },
      pg.Field{ value: "t" },
      pg.Field{ value: "98.5" },
    ]
    rows: [1]pg.Row = [pg.Row{ fields: f0[..] }]
    qr := pg.QueryResult{ columns: cols[..], rows: rows[..] }
    users := try pg.decode_rows<UserRow>(&qr)
    check(users.len == 1 && users[0].id == 42 && bytes.equal(users[0].name, "ada") && users[0].active && users[0].score > 98.4, "postgres.decode_rows")

    // 10. http.read_json<Payload> and redis.Conn type check
    req := http.Request{ body: "{\"title\":\"dyn\",\"count\":7}" }
    decoded := try http.read_json<Payload>(&req)
    check(bytes.equal(decoded.title, "dyn") && decoded.count == 7, "http.read_json")
    _ = redis.close

    console.println("PASS sdk ergonomics")
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-sdk-ergonomics-') as tmp:
    work = Path(tmp)
    (work / 'main.dyn').write_text(SOURCE)
    (work / 'fixture.txt').write_text('hello dyn sdk\n')
    for mode in ('--debug', '--release'):
        out = work / ('prog-' + mode[2:])
        subprocess.run([DYN, 'build', str(work), mode, '--quiet', '--no-cache',
                        '--output', str(out)], cwd=ROOT, env=ENV, check=True, timeout=120)
        res = subprocess.run([str(out)], cwd=work, capture_output=True, text=True, timeout=30)
        assert res.returncode == 0, (mode, res.returncode, res.stdout, res.stderr)
        assert 'PASS sdk ergonomics' in res.stdout, (mode, res.stdout, res.stderr)
print('PASS sdk ergonomics (debug/release)')
