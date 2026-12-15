#!/usr/bin/env python3
"""str helpers across std/fs (read_text_bounded), heap/encoding/base64 (encode_str/decode_str),
and vendor/sqlite (*_str wrappers)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

PROGRAM = '''use "core/bytes"
use "heap/mem"
use "heap/encoding/base64"
use "std/fs"
use "std/console"
use sqlite "vendor/sqlite"

fn main() {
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

  // base64.encode_str / decode_str
  enc := base64.encode_str(arena, "hello world")
  if enc != "aGVsbG8gd29ybGQ=" { #panic("encode_str mismatch") }
  dec := base64.decode_str(arena, enc) catch { #panic("decode_str") }
  if !bytes.equal(dec, "hello world") { #panic("decode_str mismatch") }

  // vendor/sqlite *_str helpers
  db := sqlite.open_schema_str("str.db", ["CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT NOT NULL)"]) catch { #panic("open_schema_str") }
  defer sqlite.close(db)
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
