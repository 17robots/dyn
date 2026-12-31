#!/usr/bin/env python3
"""CSV stream scanners: read-ahead stream_scanner and record-at-a-time buffered_scanner against the byte scanner, over chunked readers."""
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = r'''#file(raw)
use csv "core/encoding/csv"
use io "core/io"
use "core/bytes"
fn expect(ok: bool, message: []const u8) { if !ok { #panic(message) } }
// Hands out at most step bytes per read.
struct Chunks { data: []const u8, at: usize, step: usize }
fn chunk_read(data: rawptr, destination: []u8) usize!io.IoErr {
  state := #cast(*Chunks, data)
  take := state.data.len - state.at
  if take > state.step { take = state.step }
  if take > destination.len { take = destination.len }
  for i in 0..take { destination[i] = state.data[state.at + i] }
  state.at += take
  return take
}
struct Got { field: csv.Field, found: bool, bad: bool }
fn plain_next(state: *csv.Scanner, destination: []u8) Got {
  found := csv.next(state, destination) catch { return Got{ bad: true } }
  return Got{ field: state.item, found: found }
}
fn stream_next(state: *csv.StreamScanner, destination: []u8) Got {
  found := csv.next_stream(state, destination) catch { return Got{ bad: true } }
  return Got{ field: state.item, found: found }
}
fn buffered_next(state: *csv.BufferedScanner) Got {
  found := csv.next_buffered(state) catch { return Got{ bad: true } }
  return Got{ field: state.item, found: found }
}
fn main() {
  seed: u32 = 11
  text: [160]u8
  alphabet := "ab,\"\r\n "
  for trial in 0..30000 {
    seed = #wrapping(seed * 1664525 + 1013904223)
    size := #cast(usize, (seed >> 8) % 160)
    for i in 0..size {
      seed = #wrapping(seed * 1664525 + 1013904223)
      text[i] = alphabet[#cast(usize, (seed >> 24) % 7)]
    }
    seed = #wrapping(seed * 1664525 + 1013904223)
    step := #cast(usize, (seed >> 8) % 9) + 1
    input := text[..size]
    plain := csv.scanner(input)
    feed := Chunks{ data: input, step: step }
    stream := csv.stream_scanner(io.Reader{ data: &feed, read: chunk_read })
    window_feed := Chunks{ data: input, step: step }
    storage: [200]u8
    window := csv.buffered_scanner(io.Reader{ data: &window_feed, read: chunk_read }, storage[..])
    a: [200]u8
    b: [200]u8
    for {
      got := plain_next(&plain, a[..])
      bad := got.bad
      want := got.field
      got_stream := stream_next(&stream, b[..])
      streamed_bad := got_stream.bad
      streamed := got_stream.field
      got_buffered := buffered_next(&window)
      buffered_bad := got_buffered.bad
      buffered := got_buffered.field
      expect(bad == streamed_bad && bad == buffered_bad, "failure agrees")
      if bad { break }
      expect(got.found == got_stream.found && got.found == got_buffered.found, "end agrees")
      if !got.found { break }
      expect(bytes.equal(want.text, streamed.text) && bytes.equal(want.text, buffered.text), "text agrees")
      expect(want.end_record == streamed.end_record && want.end_record == buffered.end_record, "record agrees")
      // The byte scanner knows the input ends when the record does; the
      // stream scanners only once they have read that far.
      expect(!buffered.end_input || want.end_input, "end_input")
    }
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-csv-window-') as tmp:
    directory = Path(tmp) / 'app'
    directory.mkdir()
    (directory / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        output = Path(tmp) / ('app' + mode)
        subprocess.run([DYN, 'build', mode, str(directory), '--output', str(output)], check=True,
                       stdout=subprocess.DEVNULL)
        result = subprocess.run([str(output)], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
print('PASS CSV stream window: stream and buffered scanners match the byte scanner over chunked readers (debug/release)')
