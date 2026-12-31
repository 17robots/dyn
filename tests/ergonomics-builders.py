#!/usr/bin/env python3
"""Tests for Stream-A strings.Builder, growable json.region_writer / sink_writer,
fmt.format_into / format_buf, and sqlite.Gate (debug/release/race/vet)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

SOURCE = r'''#file(raw)
use "core/fmt"
use "core/strings"
use json "core/encoding/json"
use "std/console"
use "std/thread"
use sq "vendor/sqlite"

struct DbCtx {
  gate: sq.Gate,
  db: sq.Database,
  stmts: sq.Cache,
  inserted: i64,
}

fn db_worker(ctx: *DbCtx) {
  for i in 0..25 {
    region scratch {
      sq.checkout(&ctx.gate)
      defer sq.checkin(&ctx.gate)
      ins := sq.cached_str(&ctx.stmts, "INSERT INTO items(name) VALUES(?1)") catch { #panic("ins") }
      buf: [64]u8
      label := fmt.format_to(buf[..], "item-{}", i) catch { #panic("fmt") }
      sq.run(ins, label) catch { #panic("run") }
      sel := sq.cached_str(&ctx.stmts, "SELECT name FROM items ORDER BY id DESC LIMIT 1") catch { #panic("sel") }
      if (sq.first(sel) catch false) {
        got := sq.text_str(sel, 0)
        sq.done(sel)
        if got != label { #panic("mismatch") }
      }
      ctx.inserted += 1
    }
  }
}

fn main() {
  // 1. fmt.format_to
  small: [12]u8
  ok := fmt.format_to(small[..], "v={}", 42) catch { #panic("format_to") }
  if ok != "v=42" { #panic("format_to value") }
  ov := fmt.format_to(small[..], "this string is definitely too long {}", 1) catch "OVERFLOW"
  if ov != "OVERFLOW" { #panic("expected overflow") }
  fit := fmt.format_to(small[..], "ok-{}", 7) catch ""
  if fit != "ok-7" { #panic("format_to fit") }

  // 2. Stream-A strings.Builder: grow, self-alias push, clear, writer, push_format
  region builder_reg {
    b := strings.make_builder(16)
    strings.push(&b, "hello")
    strings.push_byte(&b, ',')
    // Self-aliasing push when growing past 16 bytes
    strings.push(&b, strings.text(&b))
    strings.push(&b, strings.text(&b))
    if strings.text(&b) != "hello,hello,hello,hello," { #panic("builder alias") }
    strings.clear(&b)
    if !strings.is_empty(&b) || strings.len(&b) != 0 { #panic("builder clear") }
    for i in 0..40 {
      strings.push_format(&b, "[{}]", i)
    }
    if strings.len(&b) == 0 { #panic("builder push_format") }

    // 3. json.region_writer: grows past initial 64 B capacity with escapes and fast-path text
    w := json.region_writer(64)
    json.object_begin(&w)
    json.key(&w, "items")
    json.array_begin(&w)
    for i in 0..60 {
      json.object_begin(&w)
      json.field(&w, "id", i)
      json.field(&w, "plain", "alpha-beta-gamma")
      json.field(&w, "escaped", "line1\n\"quoted\"\\tail")
      json.object_end(&w)
    }
    json.array_end(&w)
    json.object_end(&w)
    out := json.finish(&w) catch { #panic("region_writer finish") }
    if out.len < 3000 || out[0] != '{' || out[out.len - 1] != '}' { #panic("region_writer out") }

    // 4. json.sink_writer into strings.Builder writer
    sb := strings.make_builder(64)
    scratch_buf: [64]u8
    sw := json.sink_writer(scratch_buf[..], strings.writer(&sb))
    json.object_begin(&sw)
    json.field(&sw, "ok", true)
    json.field(&sw, "msg", "streamed-through-tiny-buffer-to-builder")
    json.object_end(&sw)
    json.finish_sink(&sw) catch { #panic("finish_sink") }
    if strings.text(&sb) != "{\"ok\":true,\"msg\":\"streamed-through-tiny-buffer-to-builder\"}" {
      #panic("sink_writer output")
    }
  }

  // 5. sqlite.Gate under 4 contending threads
  db := sq.open_str(":memory:") catch { #panic("sqlite open") }
  defer sq.close(db)
  sq.execute_str(db, "CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT NOT NULL)") catch { #panic("create") }
  ctx := DbCtx{
    gate: sq.gate(),
    db: db,
    stmts: sq.cache(db),
    inserted: 0,
  }
  defer sq.cache_close(&ctx.stmts)
  region {
    sc := thread.scope()
    for _ in 0..4 {
      thread.scope_spawn_raw(&sc, #cast(fn(rawptr), db_worker), &ctx, thread.SpawnOptions{}) catch { #panic("spawn") }
    }
    thread.scope_join(&sc)
  }
  if ctx.inserted != 100 { #panic("inserted count") }
  console.println("PASS")
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-ergonomics-builders-') as tmp:
    proj = Path(tmp) / 'proj'
    proj.mkdir()
    (proj / 'main.dyn').write_text(SOURCE)

    vet = subprocess.run([DYN, 'vet', str(proj)], cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert vet.returncode == 0, f'dyn vet failed:\n{vet.stdout}\n{vet.stderr}'

    for label, flags in (
        ('debug', ['--debug']),
        ('release', ['--release']),
        ('race', ['--debug', '--race']),
    ):
        bin_path = Path(tmp) / f'out-{label}'
        subprocess.run([DYN, 'build', str(proj), *flags, '--no-cache', '--quiet', '--output', str(bin_path)],
                       cwd=ROOT, check=True, timeout=180)
        res = subprocess.run([str(bin_path)], capture_output=True, text=True, timeout=60)
        assert res.returncode == 0 and res.stdout.strip() == 'PASS', (label, res.returncode, res.stdout, res.stderr)

print('PASS ergonomics builders, json.region_writer, fmt.format_into, sqlite.Gate (debug/release/race/vet)')
