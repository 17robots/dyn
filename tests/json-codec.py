#!/usr/bin/env python3
"""Tests arena-growing json.marshal/marshal_pretty/write_value and reflection-based json.decode/unmarshal."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = r'''
use "core/bytes"
use "core/fmt"
use "core/io"
use "core/panic"
use "heap/encoding/json"
use "heap/mem"
use "std/console"

distinct type Port = u16

enum Role {
  Viewer,
  Admin,
}

struct Tag {
  key: []const u8,
  value: []const u8,
}

struct User {
  id: i64,
  name: []const u8,
  active: bool = true,
  role: Role,
  port: Port,
  scores: [3]i32,
  tags: []const Tag,
  note: *const []const u8,
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)

  note_val: []const u8 = "line1\nline2"
  tags: [_]Tag = [
    Tag{ key: "env", value: "prod" },
    Tag{ key: "team", value: "core" },
  ]
  u := User{
    id: 42,
    name: "Ada",
    active: true,
    role: .Admin,
    port: 8080,
    scores: [10, 20, 30],
    tags: tags[..],
    note: &note_val,
  }

  raw := json.marshal(arena, u) catch { #panic("marshal") }
  pretty := json.marshal_pretty(arena, u, 2) catch { #panic("marshal_pretty") }
  panic.assert(bytes.contains(pretty, "\n  \"name\": \"Ada\""), "pretty")

  // Streaming write_value into a buffer writer
  stream_buf: [1024]u8
  fb := fmt.buffer(stream_buf[..])
  json.write_value(io.buffer_writer(&fb), u) catch { #panic("write_value") }
  panic.assert(bytes.equal(fmt.bytes(&fb), raw), "write_value matches marshal")

  u2 := json.unmarshal<User>(arena, raw) catch { #panic("unmarshal") }
  panic.assert(u2.id == 42, "id")
  panic.assert(bytes.equal(u2.name, "Ada"), "name")
  panic.assert(u2.active == true, "active")
  panic.assert(u2.role == .Admin, "role")
  panic.assert(u2.port == 8080, "port")
  panic.assert(u2.scores[0] == 10 && u2.scores[1] == 20 && u2.scores[2] == 30, "scores")
  panic.assert(u2.tags.len == 2 && bytes.equal(u2.tags[1].value, "core"), "tags")
  panic.assert(u2.note != nil && bytes.equal(u2.note.*, "line1\nline2"), "note")

  // Partial JSON keeps struct defaults and ignores extra keys
  u3 := json.unmarshal<User>(arena, `{"id": 7, "name": "Lin", "extra": [1,2,3], "note": null}`) catch { #panic("partial") }
  panic.assert(u3.id == 7 && bytes.equal(u3.name, "Lin") && u3.active == true && u3.note == nil, "defaults")

  // Type mismatch fails cleanly
  bad_ok := false
  _ = json.unmarshal<User>(arena, `{"id": "not-a-number"}`) catch {
    bad_ok = true
    break User{}
  }
  panic.assert(bad_ok, "expected error on wrong field type")

  // Large payload (> 100 KiB) without fixed-buffer sizing
  big := mem.push_array<Tag>(arena, 3000)
  for i in 0..3000 {
    big[i] = Tag{ key: "k", value: "0123456789abcdef0123456789abcdef" }
  }
  big_json := json.marshal(arena, big) catch { #panic("big marshal") }
  panic.assert(big_json.len > 100000, "big size")
  big_back := json.unmarshal<[]Tag>(arena, big_json) catch { #panic("big unmarshal") }
  panic.assert(big_back.len == 3000 && bytes.equal(big_back[2999].value, "0123456789abcdef0123456789abcdef"), "big back")

  console.println("json codec ok")
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-json-codec-') as d:
        proj = pathlib.Path(d) / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        for mode in ('--debug', '--release'):
            out = pathlib.Path(d) / f'prog{mode}'
            subprocess.run([DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                           env=ENV, check=True)
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'json codec ok' in res.stdout, res.stdout
    print('PASS json marshal/unmarshal/write_value reflection codec (debug/release)')


if __name__ == '__main__':
    main()
