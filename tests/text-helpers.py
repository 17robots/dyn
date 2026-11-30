#!/usr/bin/env python3
"""Text and encoding helpers: json kind/length/at and indented Writer, codec _len/_to, wire encoded_size/encode_to, utf8 valid_prefix/boundary, slice move/zero, parse digit_value."""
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
    expect(bytes.equal({name}.encode_to(text_storage[..], raw), want), "{name} encode_to")
    out: [100]u8
    decoded := {name}.decode_to(out[..], want) catch {{ #panic("{name} decode_to") }}
    expect(bytes.equal(decoded, raw), "{name} decode_to bytes")
    bad: [100]u8
    for i in 0..bad.len {{ bad[i] = 7 }}
    broken := text_storage[..want.len]
    broken[3] = '!'
    failure: usize = 999
    for {{
      _ = {name}.decode_to(bad[..], broken) catch err {{
        failure = parse.offset(err)
        break
      }}
      break
    }}
    expect(failure == 3, "{name} offset")
    for b in bad {{ expect(b == 7, "{name} untouched") }}
  }}''')

SOURCE = '''use json "heap/encoding/json"
use hex "heap/encoding/hex"
use base64 "heap/encoding/base64"
use base32 "heap/encoding/base32"
use cbor "heap/encoding/cbor"
use msgpack "heap/encoding/msgpack"
use protobuf "heap/encoding/protobuf"
use utf8 "core/unicode/utf8"
use slice "core/slice"
use parse "core/parse"
use mem "heap/mem"
use io "heap/io"
use "core/bytes"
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
  // Closing a container restores the kind of the one around it.
  mixed_storage: [64]u8
  mixed := json.writer(mixed_storage[..])
  json.object_begin(&mixed)
  json.key(&mixed, "a")
  json.array_begin(&mixed)
  json.object_begin(&mixed)
  json.key(&mixed, "b")
  json.array_begin(&mixed)
  json.integer(&mixed, 1)
  json.object_begin(&mixed)
  json.object_end(&mixed)
  json.array_end(&mixed)
  json.object_end(&mixed)
  json.integer(&mixed, 2)
  json.array_end(&mixed)
  json.key(&mixed, "c")
  json.integer(&mixed, 3)
  json.object_end(&mixed)
  mixed_text := json.finish(&mixed) catch { #panic("mixed nesting") }
  expect(bytes.equal(mixed_text, "{\\"a\\":[{\\"b\\":[1,{}]},2],\\"c\\":3}"), "mixed nesting")
  wrong := json.writer(mixed_storage[..])
  json.array_begin(&wrong)
  json.object_begin(&wrong)
  json.array_end(&wrong)
  expect(wrong.invalid, "mismatched close")
  deep_storage: [600]u8
  deep := json.writer(deep_storage[..])
  for i in 0..json.MaxDepth { json.array_begin(&deep) }
  expect(!deep.invalid && !deep.buffer.broken, "MaxDepth levels")
  json.array_begin(&deep)
  expect(deep.invalid, "past MaxDepth")
''' + '\n'.join(codec_checks) + '''
  expect(bytes.equal(hex.encode_upper(arena, "\\xab\\x01"), "AB01") && bytes.equal(hex.encode(arena, "\\xab"), "ab"), "hex upper")
  empty: []u8
  tokens: [3]cbor.Token = [cbor.Token{ kind: .Array, value: 2 }, cbor.Token{ kind: .Unsigned, value: 500 }, cbor.Token{ kind: .Text, bytes: "hi" }]
  size := cbor.encoded_size(tokens[..]) catch 0
  out: [32]u8
  encoded := cbor.encode_to(out[..], tokens[..]) catch { #panic("cbor encode_to") }
  expect(size == 7 && bytes.equal(encoded, cbor.encode(arena, tokens[..]) catch empty), "cbor encode_to")
  packs: [2]msgpack.Token = [msgpack.Token{ kind: .Array, value: 1 }, msgpack.Token{ kind: .Unsigned, value: 300 }]
  packed_bytes := msgpack.encode_to(out[..], packs[..]) catch { #panic("msgpack encode_to") }
  expect((msgpack.encoded_size(packs[..]) catch 0) == 4 && bytes.equal(packed_bytes, msgpack.encode(arena, packs[..]) catch empty), "msgpack encode_to")
  fields: [2]protobuf.Field = [protobuf.Field{ number: 1, wire: .Varint, value: 150 }, protobuf.Field{ number: 2, wire: .Bytes, bytes: "ab" }]
  wire := protobuf.encode_to(out[..], fields[..]) catch { #panic("protobuf encode_to") }
  expect(bytes.equal(wire, "\\x08\\x96\\x01\\x12\\x02ab") && (protobuf.encoded_size(fields[..]) catch 0) == 7, "protobuf encode_to")
  // A failed reader keeps its failure in error and repeats it.
  deep_cbor: [70]u8
  for i in 0..deep_cbor.len { deep_cbor[i] = 0x82 }
  cbor_reader := cbor.reader(deep_cbor[..])
  for !cbor_reader.ended { _ = cbor.next(&cbor_reader) catch cbor.Token{} }
  expect(cbor_reader.failed && too_large(cbor_reader.error) == 64 && too_large(cbor_failure(&cbor_reader)) == 64, "cbor reader error")
  pack_reader := msgpack.reader("\\xc1")
  _ = msgpack.next(&pack_reader) catch msgpack.Token{}
  expect(pack_reader.failed && invalid(pack_reader.error) == 0, "msgpack reader error")
  wire_reader := protobuf.reader("\\x08")
  _ = protobuf.next(&wire_reader) catch protobuf.Field{}
  expect(wire_reader.failed && invalid(wire_reader.error) == 1, "protobuf reader error")
  expect(utf8.valid_prefix("abc\\xc3\\xa9d") == 6 && utf8.valid_prefix("ab\\xffc") == 2 && utf8.valid_prefix("x\\xe2\\x82") == 1, "valid_prefix")
  expect(utf8.boundary("a\\xc3\\xa9", 1) && !utf8.boundary("a\\xc3\\xa9", 2) && utf8.boundary("a\\xc3\\xa9", 3) && !utf8.boundary("a", 2), "boundary")
  numbers: [6]u32 = [1, 2, 3, 4, 5, 6]
  expect(slice.move(numbers[1..], numbers[..5]) == 5 && numbers[1] == 1 && numbers[5] == 5, "move overlap")
  expect(slice.move(numbers[..2], numbers[3..5]) == 2 && numbers[0] == 3 && numbers[1] == 4, "move a prefix")
  slice.zero(numbers[..3])
  expect(numbers[0] == 0 && numbers[2] == 0 && numbers[3] == 3, "zero")
  expect(parse.digit_value('7') == 7 && parse.digit_value('f') == 15 && parse.digit_value('Z') == 35 && parse.digit_value('-') == 255, "digit_value")
  expect((parse.u64_decimal("18446744073709551616") catch err { parse.offset(err) == 19 ? 1 : 0 }) == 1, "u64 offset")
}
'''
SOURCE = SOURCE.replace('(parse.u64_decimal("18446744073709551616") catch err { parse.offset(err) == 19 ? 1 : 0 }) == 1', 'u64_offset() == 19')
SOURCE += '''fn too_large(err: parse.ParseErr) usize {
  case err {
    .TooLarge(at) => { return at }
    _ => { return 999 }
  }
}
fn invalid(err: parse.ParseErr) usize {
  case err {
    .Invalid(at) => { return at }
    _ => { return 999 }
  }
}
fn cbor_failure(state: *cbor.Reader) parse.ParseErr {
  _ = cbor.next(state) catch err { return err }
  return parse.ParseErr.Unsupported(999)
}
fn u64_offset() usize {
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
print('PASS text helpers: json kind/length/at and indented Writer, codec and wire _to, utf8 prefixes, slice move/zero (debug/release)')
