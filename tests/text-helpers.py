#!/usr/bin/env python3
"""Text and encoding helpers: json kind/length/at and indented Writer, codec _len/_into, wire encoded_size/encode_into, utf8 valid_prefix/boundary, slice move/zero, parse digit_value."""
import base64
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

def literal(data):
    return '"' + ''.join('\\x%02x' % b for b in data) + '"'

raw = bytes(range(0, 256, 7))
codec_checks = []
for name, encoded in (('hex', raw.hex().encode()), ('base64', base64.b64encode(raw)), ('base32', base64.b32encode(raw))):
    codec_checks.append(f'''  if true {{
    raw := {literal(raw)}
    want := {literal(encoded)}
    expect({name}.encoded_len(raw.len) == want.len, "{name} encoded_len")
    expect((({name}.decoded_len(want)) catch 0) == raw.len, "{name} decoded_len")
    text_storage: [200]u8
    expect(bytes.equal({name}.encode_into(text_storage[..], raw), want), "{name} encode_into")
    out: [100]u8
    decoded := {name}.decode_into(out[..], want) catch {{ #panic("{name} decode_into") }}
    expect(bytes.equal(decoded, raw), "{name} decode_into bytes")
    bad: [100]u8
    for i in 0..bad.len {{ bad[i] = 7 }}
    broken := text_storage[..want.len]
    broken[3] = '!'
    failure: usize = 999
    for {{
      _ = {name}.decode_into(bad[..], broken) catch err {{
        failure = parse.offset(err)
        break
      }}
      break
    }}
    expect(failure == 3, "{name} offset")
    for b in bad {{ expect(b == 7, "{name} untouched") }}
  }}''')

SOURCE = '''use json "std/encoding/json"
use hex "std/encoding/hex"
use base64 "std/encoding/base64"
use base32 "std/encoding/base32"
use cbor "std/encoding/cbor"
use msgpack "std/encoding/msgpack"
use protobuf "std/encoding/protobuf"
use utf8 "std/unicode/utf8"
use slice "std/slice"
use parse "std/parse"
use mem "std/mem"
use io "std/io"
use "std/bytes"
fn expect(ok: bool, message: []const u8) { if !ok { #panic(message) } }
fn count_write(data: rawptr, source: []const u8) usize!io.IoErr {
  total := #cast(*usize, data)
  total.* += source.len
  return source.len
}
fn main() {
  arena := mem.arena_alloc(0)
  root := json.parse(arena, "{\\"a\\":[1,2,3],\\"s\\":\\"h\\\\u00e9\\",\\"o\\":{\\"x\\":null}}") catch { #panic("parse") }
  expect(json.kind(root) == json.Kind.Object && json.length(root) == 3, "object kind/length")
  items := json.object_get(root, "a")
  expect(json.kind(items) == json.Kind.Array && json.length(items) == 3 && json.array_length(items) == 3, "array")
  expect(bytes.equal(json.at(items, 2).text, "3") && json.at(items, 3) == &json.nil_value && json.array_get(items, 1) == json.at(items, 1), "at")
  expect(json.length(json.object_get(root, "s")) == 3 && json.kind(nil) == json.Kind.Missing && json.length(nil) == 0, "string length, nil")
  expect(json.at(root, 0) == &json.nil_value && json.array_length(root) == 0, "at on an object")
  // A missing value has no JSON form.
  total: usize = 0
  failed := false
  json.write(io.Writer{ data: &total, write: count_write }, json.object_get(root, "nope")) catch { failed = true }
  expect(failed, "write of a missing value fails")
  expect(bytes.equal(json.write_string(arena, "\\x08\\x0c\\x01"), "\\"\\\\b\\\\f\\\\u0001\\""), "short escapes")
  // Writer with indent matches encode_pretty.
  storage: [256]u8
  w := json.writer(storage[..])
  w.indent = 2
  json.object_begin(&w)
  json.key(&w, "a")
  json.array_begin(&w)
  json.integer(&w, 1)
  json.integer(&w, 2)
  json.integer(&w, 3)
  json.array_end(&w)
  json.key(&w, "s")
  json.text(&w, "h\\xc3\\xa9")
  json.key(&w, "o")
  json.object_begin(&w)
  json.key(&w, "x")
  json.null(&w)
  json.object_end(&w)
  json.object_end(&w)
  written := json.finish(&w) catch { #panic("writer") }
  expect(bytes.equal(written, json.encode_pretty(arena, root, 2)), "indented writer")
  // Deep nesting: 256 levels fit the Writer.
  deep_storage: [600]u8
  deep := json.writer(deep_storage[..])
  for i in 0..json.MaxDepth { json.array_begin(&deep) }
  expect(!deep.invalid && !deep.buffer.broken, "MaxDepth levels")
  json.array_begin(&deep)
  expect(deep.invalid, "past MaxDepth")
''' + '\n'.join(codec_checks) + '''
  expect(bytes.equal(hex.encode_upper(arena, "\\xab\\x01"), "AB01") && bytes.equal(hex.encode(arena, "\\xab", true), "AB"), "hex upper")
  empty: []u8
  tokens: [3]cbor.Token = [cbor.Token{ kind: .Array, value: 2 }, cbor.Token{ kind: .Unsigned, value: 500 }, cbor.Token{ kind: .Text, bytes: "hi" }]
  size := cbor.encoded_size(tokens[..]) catch 0
  out: [32]u8
  encoded := cbor.encode_into(out[..], tokens[..]) catch { #panic("cbor into") }
  expect(size == 7 && bytes.equal(encoded, cbor.encode(arena, tokens[..]) catch empty), "cbor encode_into")
  packs: [2]msgpack.Token = [msgpack.Token{ kind: .Array, value: 1 }, msgpack.Token{ kind: .Unsigned, value: 300 }]
  packed_bytes := msgpack.encode_into(out[..], packs[..]) catch { #panic("msgpack into") }
  expect((msgpack.encoded_size(packs[..]) catch 0) == 4 && bytes.equal(packed_bytes, msgpack.encode(arena, packs[..]) catch empty), "msgpack encode_into")
  fields: [2]protobuf.Field = [protobuf.Field{ number: 1, wire: .Varint, value: 150 }, protobuf.Field{ number: 2, wire: .Bytes, bytes: "ab" }]
  wire := protobuf.encode_into(out[..], fields[..]) catch { #panic("protobuf into") }
  expect(bytes.equal(wire, "\\x08\\x96\\x01\\x12\\x02ab") && (protobuf.encoded_size(fields[..]) catch 0) == 7, "protobuf encode_into")
  expect(utf8.valid_prefix("abc\\xc3\\xa9d") == 6 && utf8.valid_prefix("ab\\xffc") == 2 && utf8.valid_prefix("x\\xe2\\x82") == 1, "valid_prefix")
  expect(utf8.boundary("a\\xc3\\xa9", 1) && !utf8.boundary("a\\xc3\\xa9", 2) && utf8.boundary("a\\xc3\\xa9", 3) && !utf8.boundary("a", 2), "boundary")
  numbers: [6]u32 = [1, 2, 3, 4, 5, 6]
  expect(slice.move(numbers[1..], numbers[..5]) == 5 && numbers[1] == 1 && numbers[5] == 5, "move overlap")
  expect(slice.move(numbers[..2], numbers[3..]) == 2 && numbers[0] == 3 && numbers[1] == 4, "move truncates")
  slice.zero(numbers[..3])
  expect(numbers[0] == 0 && numbers[2] == 0 && numbers[3] == 3, "zero")
  expect(parse.digit_value('7') == 7 && parse.digit_value('f') == 15 && parse.digit_value('Z') == 35 && parse.digit_value('-') == 255, "digit_value")
  expect((parse.u64_decimal("18446744073709551616") catch err { parse.offset(err) == 19 ? 1 : 0 }) == 1, "u64 offset")
}
'''
SOURCE = SOURCE.replace('(parse.u64_decimal("18446744073709551616") catch err { parse.offset(err) == 19 ? 1 : 0 }) == 1', 'u64_offset() == 19')
SOURCE += '''fn u64_offset() usize {
  _ = parse.u64_decimal("18446744073709551616") catch err { return parse.offset(err) }
  return 0
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-text-helpers-') as tmp:
    directory = Path(tmp) / 'app'
    directory.mkdir()
    (directory / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        output = Path(tmp) / ('app' + mode)
        build = subprocess.run([DYN, 'build', mode, str(directory), '--output', str(output)], capture_output=True, text=True)
        assert build.returncode == 0, build.stdout + build.stderr
        result = subprocess.run([str(output)], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
print('PASS text helpers: json kind/length/at and indented Writer, codec and wire _into, utf8 prefixes, slice move/zero (debug/release)')
