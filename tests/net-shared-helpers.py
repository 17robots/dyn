#!/usr/bin/env python3
"""The helpers std/net modules share: HPACK prefixed integers and strings,
WebSocket frame heads, url.percent_decode_to, file URI escapes, the io.Writer
HTML escaper, and std/event's readiness bits, which are net's poll bits."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

SOURCE = r'''use bytes "core/bytes"
use hpack "core/net/http/hpack"
use html "core/html"
use io "core/io"
use "std/console"
use mem "heap/mem"
use "core/slice"
use "std/net/socket"
use parse "core/parse"
use url "heap/net/url"
use websocket "std/net/websocket"

fn check(ok: bool, what: []const u8) {
  if !ok {
    console.println("FAIL {}", what)
  }
}

fn offset_of(err: parse.ParseErr) []const u8 {
  case err {
    .Invalid(at) => { if at == 2 { return "Invalid(2)" } else if at == 9 { return "Invalid(9)" } }
    .TooLarge(at) => { if at == 3 { return "TooLarge(3)" } }
    _ => {}
  }
  return "other"
}

fn decode_failure(destination: []u8, source: []const u8) []const u8 {
  _ = url.percent_decode_to(destination, source, false) catch err { return offset_of(err) }
  return "none"
}

fn file_failure(arena: *mem.Arena, uri: []const u8) []const u8 {
  _ = url.path_from_file_uri(arena, uri, url.PathStyle.Posix) catch err { return offset_of(err) }
  return "none"
}

struct Capture { data: [256]u8, used: usize, fail_after: usize }
fn capture_write(data: rawptr, source: []const u8) usize!io.IoErr {
  capture := #cast(*Capture, data)
  if capture.used + source.len > capture.fail_after { fail .Capacity }
  _ = slice.copy(capture.data[capture.used..], source)
  capture.used += source.len
  return source.len
}

fn integer_fails(block: []const u8, prefix: u8) bool {
  _ = hpack.read_integer(block, prefix) catch { return true }
  return false
}

fn string_fails(block: []const u8, prefix: u8, destination: []u8) bool {
  _ = hpack.read_string(block, prefix, destination) catch { return true }
  return false
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  storage: [64]u8
  // Prefixed integers round-trip for every prefix, with flags kept.
  values: [6]usize = [0, 1, 30, 31, 127, 1048576]
  for prefix in 3..9 {
    for value in values {
      length := hpack.write_integer(storage[..], 0xe0 & ~#cast(u8, (1 << prefix) - 1) & 0xff, #cast(u8, prefix), value)
      read := hpack.read_integer(storage[..length], #cast(u8, prefix)) catch { #panic("integer round trip") }
      check(length > 0 && read.value == value && read.consumed == length, "integer round trip")
    }
  }
  check(hpack.write_integer(storage[..1], 0, 5, 1000) == 0, "integer that does not fit")
  check(integer_fails(storage[..0], 5), "empty integer")
  // Strings: Huffman when shorter, names folded, the prefix moving the flag.
  decoded: [64]u8
  for prefix in [3, 5, 7] {
    length := hpack.write_string(storage[..], 0, #cast(u8, prefix), "Content-Type", true)
    text := hpack.read_string(storage[..length], #cast(u8, prefix), decoded[..]) catch { #panic("string round trip") }
    check(text.consumed == length && bytes.equal(decoded[..text.length], "content-type"), "string round trip")
  }
  check(string_fails(storage[..1], 7, decoded[..]), "truncated string")

  // A frame head is the start of the whole frame, for each length form.
  lengths: [5]usize = [0, 125, 126, 65535, 65536]
  payload := mem.push_bytes(arena, 65536)
  for length in lengths {
    for masked in [false, true] {
      head := websocket.write_frame_head(storage[..], 2, length, true, masked, 0x01020304)
      frame := websocket.write_frame(arena, 2, payload[..length], true, masked, 0x01020304)
      check(head.len > 0 && bytes.starts_with(frame, head) && frame.len == head.len + length, "frame head")
      parsed := websocket.parse_frame(frame) catch websocket.WebSocketFrame{}
      check(parsed.complete && parsed.payload.len == length && parsed.masked == masked, "frame parse")
    }
  }
  check(websocket.write_frame_head(storage[..], 3, 0, true, false, 0).len == 0, "reserved opcode")
  check(websocket.write_frame_head(storage[..], 9, 126, true, false, 0).len == 0, "long ping")
  check(websocket.write_frame_head(storage[..], 8, 2, false, false, 0).len == 0, "fragmented close")
  check(websocket.write_frame_head(storage[..3], 2, 126, true, false, 0).len == 0, "short destination")

  // One percent decoder: '+' as asked, failures at their offsets.
  out: [16]u8
  plain := url.percent_decode_to(out[..], "a%20b+c", false) catch out[..0]
  check(bytes.equal(plain, "a b+c"), "percent decode")
  form := url.percent_decode_to(out[..], "a%20b+c", true) catch out[..0]
  check(bytes.equal(form, "a b c"), "form decode")
  check(bytes.equal(decode_failure(out[..], "ab%2"), "Invalid(2)"), "bad escape offset")
  check(bytes.equal(decode_failure(out[..3], "abcd"), "TooLarge(3)"), "capacity offset")
  // A file URI fails at its first bad byte, a NUL escape or a malformed one.
  check(bytes.equal(file_failure(arena, "file:///a%zz%00"), "Invalid(9)"), "bad escape before NUL")
  check(bytes.equal(file_failure(arena, "file:///a%00%zz"), "Invalid(9)"), "NUL before bad escape")
  decoded_path := url.path_from_file_uri(arena, "file:///a%20b/c", url.PathStyle.Posix) catch out[..0]
  check(bytes.equal(decoded_path, "/a b/c"), "file URI decode")

  // The io.Writer escaper matches the buffer one, and passes failures on.
  capture := Capture{ fail_after: 256 }
  text := "Tom & Jerry <b>\"hi\"</b> it's"
  html.write_escaped_to(io.Writer{ data: &capture, write: capture_write }, text) catch { check(false, "escape write") }
  check(bytes.equal(capture.data[..capture.used], "Tom &amp; Jerry &lt;b&gt;&quot;hi&quot;&lt;/b&gt; it&#39;s"), "escape to writer")
  failing := Capture{ fail_after: 4 }
  failed := false
  html.write_escaped_to(io.Writer{ data: &failing, write: capture_write }, text) catch { failed = true }
  check(failed, "escape write failure")
  console.println("ok")
}
'''

EVENT = r'''use "std/net/socket"
use event "std/event"
use "std/console"
fn main() {
  if event.Readable != 1 || event.Writable != 4 || event.Error != 8 || event.Hangup != 16 { console.println("FAIL event bits") }
  if event.Readable != #cast(u32, socket.PollReadable) || event.Hangup != #cast(u32, socket.PollHangup) { console.println("FAIL poll bits") }
  console.println("ok")
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-net-helpers-') as temporary:
    work = Path(temporary)
    programs = [('helpers', SOURCE), ('event', EVENT)]
    for name, source in programs:
        directory = work / name
        directory.mkdir()
        (directory / 'main.dyn').write_text(source)
        program = work / (name + '.bin')
        subprocess.run([DYN, 'build', str(directory), '--quiet', '--no-cache', '--output', str(program)], check=True,
                       timeout=300)
        result = subprocess.run([str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == 'ok\n', (name, result.returncode, result.stdout, result.stderr)
print('PASS net shared helpers: HPACK coders, WebSocket frame heads, percent decoding, HTML escaping to a writer')
