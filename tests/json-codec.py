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
use "core/strings"
use "core/fmt"
use "core/io"
use "core/panic"
use "core/encoding/json"
use "std/console"

type Port = u16

enum Role {
  Viewer,
  Admin,
}

struct Tag {
  key: str,
  value: str,
}

struct User {
  id: i64,
  name: str,
  active: bool,
  role: Role,
  port: Port,
  scores: [3]i32,
  tags: []const Tag,
  note: *const str,
}

enum Action {
  Idle,
  Move(i32),
  Say(str),
}

struct MetaRecord {
  id: i64 #meta(json.Name{ text: "record_id" }),
  secret: fn() #meta(json.Skip),
  alias: str #meta(json.OmitEmpty),
  retries: i32 #meta(json.OmitEmpty),
  action: Action,
}

nocopy struct RichDoc {
  title: str,
  nums: [..]i64,
  labels: map[str]str,
  empty_list: [..]i64 #meta(json.OmitEmpty),
  empty_map: map[str]i64 #meta(json.OmitEmpty),
  mem: region,
}

fn noop_fn() {}

fn main() {
  region {
    note_val: str = "line1\nline2"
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

    raw := json.marshal(u) catch { #panic("marshal") }
    pretty := json.marshal_pretty(u, 2) catch { #panic("marshal_pretty") }
    panic.assert(strings.contains(pretty, "\n  \"name\": \"Ada\""), "pretty")

    // Streaming write_value into a buffer writer
    stream_buf: [1024]u8
    fb := fmt.buffer(stream_buf[..])
    json.write_value(io.buffer_writer(&fb), u) catch { #panic("write_value") }
    panic.assert(fmt.text(&fb) == raw, "write_value matches marshal")

    u2 := json.unmarshal<User>(raw) catch { #panic("unmarshal") }
    panic.assert(u2.id == 42, "id")
    panic.assert(u2.name == "Ada", "name")
    panic.assert(u2.active == true, "active")
    panic.assert(u2.role == .Admin, "role")
    panic.assert(u2.port == 8080, "port")
    panic.assert(u2.scores[0] == 10 && u2.scores[1] == 20 && u2.scores[2] == 30, "scores")
    panic.assert(u2.tags.len == 2 && u2.tags[1].value == "core", "tags")
    panic.assert(u2.note != nil && u2.note.* == "line1\nline2", "note")

    // Partial JSON keeps zero values and ignores extra keys
    u3 := json.unmarshal<User>(`{"id": 7, "name": "Lin", "extra": [1,2,3], "note": null}`) catch { #panic("partial") }
    panic.assert(u3.id == 7 && u3.name == "Lin" && u3.active == false && u3.note == nil, "defaults")

    // Type mismatch fails cleanly
    bad_ok := false
    for {
      _ = json.unmarshal<User>(`{"id": "not-a-number"}`) catch {
        bad_ok = true
        break
      }
      break
    }
    panic.assert(bad_ok, "expected error on wrong field type")

    // Large payload (> 100 KiB) without fixed-buffer sizing
    big := #alloc_many(Tag, 3000)
    for i in 0..3000 {
      big[i] = Tag{ key: "k", value: "0123456789abcdef0123456789abcdef" }
    }
    big_json := json.marshal(big) catch { #panic("big marshal") }
    panic.assert(big_json.len > 100000, "big size")
    big_back := json.unmarshal<[]Tag>(big_json) catch { #panic("big unmarshal") }
    panic.assert(big_back.len == 3000 && big_back[2999].value == "0123456789abcdef0123456789abcdef", "big back")

    // #meta(json.Name / Skip / OmitEmpty) + payload enum serialization
    mr1 := MetaRecord{
      id: 99,
      secret: noop_fn,
      alias: "",
      retries: 0,
      action: .Move(12),
    }
    mr1_json := json.marshal(mr1) catch { #panic("meta marshal 1") }
    panic.assert(mr1_json == `{"record_id":99,"action":{"Move":12}}`, "meta json 1")

    mr2 := MetaRecord{
      id: 100,
      secret: noop_fn,
      alias: "zed",
      retries: 3,
      action: .Idle,
    }
    mr2_json := json.marshal(mr2) catch { #panic("meta marshal 2") }
    panic.assert(mr2_json == `{"record_id":100,"alias":"zed","retries":3,"action":"Idle"}`, "meta json 2")

    mr_back := json.unmarshal<MetaRecord>(`{"record_id":55,"alias":"neo","retries":2,"action":"Idle"}`) catch { #panic("meta unmarshal") }
    panic.assert(mr_back.id == 55 && mr_back.alias == "neo" && mr_back.retries == 2 && mr_back.action == .Idle && mr_back.secret == nil, "meta back")

    // Dynamic arrays [..]T, maps map[str]V, and nocopy structs (with mem: region)
    doc: RichDoc
    doc.title = "spec"
    #push(&doc.nums, 10)
    #push(&doc.nums, 20)
    #push(&doc.nums, 30)
    _ = #set(&doc.labels, "env", "prod")
    doc_json := json.marshal(&doc) catch { #panic("rich marshal") }
    panic.assert(doc_json == `{"title":"spec","nums":[10,20,30],"labels":{"env":"prod"}}`, "rich json")

    doc_back := json.unmarshal<RichDoc>(`{"title":"roundtrip","nums":[7,8,9],"labels":{"a":"one","b":"two"}}`) catch { #panic("rich unmarshal") }
    panic.assert(doc_back.title == "roundtrip", "rich title")
    panic.assert(doc_back.nums.len == 3 && doc_back.nums[0] == 7 && doc_back.nums[2] == 9, "rich nums")
    v_a := #get(&doc_back.labels, "a") catch { #panic("rich label a") }
    v_b := #get(&doc_back.labels, "b") catch { #panic("rich label b") }
    panic.assert(v_a.* == "one" && v_b.* == "two", "rich labels")

    console.println("json codec ok")
  }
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
