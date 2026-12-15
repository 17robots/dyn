#!/usr/bin/env python3
"""str helpers across std/fs (read_text_bounded), heap/encoding/base64 (encode_str/decode_str),
and vendor/sqlite (*_str wrappers)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

PROGRAM = r'''use "core/bytes"
use "heap/mem"
use "heap/encoding/base64"
use "heap/encoding/hex"
use "std/fs"
use "std/console"
use "std/net/http"
use "std/process"
use sqlite "vendor/sqlite"

fn main() {
  prog := process.start()
  if prog.args.len == 2 && prog.args[1] == "--echo-text" {
    console.print("hi-text")
    return
  }
  if prog.args.len == 2 && prog.args[1] == "--echo-raw" {
    console.print("hi-raw")
    return
  }
  arena := mem.arena_alloc(64 * mem.KiB)
  defer mem.arena_release(arena)

  // fs.read_text_bounded
  fs.write_text("sample.txt", "hello bounded") catch { #panic("write_text") }
  got := fs.read_text_bounded(arena, "sample.txt", 32) catch { #panic("read_text_bounded ok") }
  if got != "hello bounded" { #panic("read_text_bounded mismatch") }
  too_big := false
  _ = fs.read_text_bounded(arena, "sample.txt", 4) catch {
    too_big = true
    break ""
  }
  if !too_big { #panic("read_text_bounded should reject oversized file") }

  // base64.encode_str / decode_str + hex.encode_str / encode_upper_str + str -> []const u8
  msg: str = "hello world"
  enc := base64.encode_str(arena, msg)
  if enc != "aGVsbG8gd29ybGQ=" { #panic("encode_str mismatch") }
  dec := base64.decode_str(arena, enc) catch { #panic("decode_str") }
  if !bytes.equal(dec, msg) { #panic("decode_str mismatch") }
  hx := hex.encode_str(arena, msg)
  if hx != "68656c6c6f20776f726c64" { #panic("hex.encode_str mismatch") }
  hxu := hex.encode_upper_str(arena, msg)
  if hxu != "68656C6C6F20776F726C64" { #panic("hex.encode_upper_str mismatch") }
  hdec := hex.decode(arena, hx) catch { #panic("hex.decode str") }
  if !bytes.equal(hdec, msg) { #panic("hex.decode mismatch") }

  // http request_body_str / response_body_str
  req := http.Request{ body: msg }
  if http.request_body_str(&req) != msg { #panic("request_body_str") }
  resp_buf := mem.push_bytes(arena, 2)
  resp_buf[0] = 'o'
  resp_buf[1] = 'k'
  cresp := http.ClientResponse{ body: resp_buf, status: 200 }
  if http.response_body_str(&cresp) != "ok" { #panic("response_body_str") }

  // process.capture_text / output_str / errors_str
  ct := process.capture_text(arena, prog.args[0], [prog.args[0], "--echo-text"], .{}, .{}) catch { #panic("capture_text") }
  if ct.output != "hi-text" || ct.errors != "" { #panic("capture_text output") }
  cr := process.capture(arena, prog.args[0], [prog.args[0], "--echo-raw"], .{}, .{}) catch { #panic("capture") }
  if process.output_str(&cr) != "hi-raw" || process.errors_str(&cr) != "" { #panic("output_str") }

  // vendor/sqlite *_str helpers + i64 busy_timeout
  db := sqlite.open_schema_str("str.db", ["CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT NOT NULL)"]) catch { #panic("open_schema_str") }
  defer sqlite.close(db)
  timeout_ms: i64 = 1000
  sqlite.busy_timeout(db, timeout_ms) catch { #panic("busy_timeout i64") }
  sqlite.execute_str(db, "DELETE FROM kv") catch { #panic("delete") }
  cache := sqlite.cache(db)
  defer sqlite.cache_close(&cache)
  ins := sqlite.cached_str(&cache, "INSERT INTO kv (k, v) VALUES (?1, ?2)") catch { #panic("cached_str ins") }
  sqlite.bind_str(ins, 1, "greeting") catch { #panic("bind_str 1") }
  sqlite.bind_str(ins, 2, "hola") catch { #panic("bind_str 2") }
  if (sqlite.step(ins) catch { #panic("step ins") }) != .Done { #panic("step ins done") }
  sqlite.done(ins)

  sel := sqlite.cached_str(&cache, "SELECT v FROM kv WHERE k = ?1") catch { #panic("cached_str sel") }
  if !(sqlite.first(sel, "greeting") catch { #panic("first") }) { #panic("expected row") }
  if sqlite.borrowed_str(sel, 0) != "hola" { #panic("borrowed_str") }
  if sqlite.text_str(arena, sel, 0) != "hola" { #panic("text_str") }
  sqlite.done(sel)

  console.println("STR_HELPERS_OK")
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-str-helpers-') as tmp:
    work = Path(tmp)
    (work / 'main.dyn').write_text(PROGRAM)
    for flags in ([], ['--check-memory']):
        r = subprocess.run([DYN, 'run', '--quiet', *flags, str(work)], cwd=work, capture_output=True, text=True, timeout=120, env={**os.environ, 'DYN_SDK': str(ROOT)})
        assert r.returncode == 0, (flags, r.stdout, r.stderr)
        assert r.stdout.strip() == 'STR_HELPERS_OK', (flags, r.stdout)
print('PASS str helpers: fs.read_text_bounded, base64.encode_str/decode_str, vendor/sqlite *_str')
