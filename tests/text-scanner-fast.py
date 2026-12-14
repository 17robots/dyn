#!/usr/bin/env python3
"""text/scanner: find_byte line scanning, next_until and line/column tracking against a byte-at-a-time model."""
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = r'''use scanner "core/text/scanner"
use "core/bytes"
fn expect(ok: bool, message: []const u8) { if !ok { #panic(message) } }
// The byte-at-a-time model: offset, line and column after each consumed byte.
struct Model { source: []const u8, offset: usize, line: usize, column: usize }
fn step(model: *Model, end: usize) {
  for model.offset < end {
    if model.source[model.offset] == '\n' {
      model.line += 1
      model.column = 0
    } else {
      model.column += 1
    }
    model.offset += 1
  }
}
fn same(state: *const scanner.Scanner, model: *const Model) bool {
  return state.offset == model.offset && state.line == model.line && state.column == model.column
}
fn blank(byte: u8) bool { return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' }
fn main() {
  seed: u32 = 7
  storage: [200]u8
  alphabet := "ab \t\n\r,"
  for trial in 0..40000 {
    seed = #wrapping(seed * 1664525 + 1013904223)
    size := #cast(usize, (seed >> 8) % 200)
    for i in 0..size {
      seed = #wrapping(seed * 1664525 + 1013904223)
      storage[i] = alphabet[#cast(usize, (seed >> 24) % 7)]
    }
    text := storage[..size]
    state := scanner.scanner(#cast(str, text))
    model := Model{ source: text }
    for !state.ended {
      seed = #wrapping(seed * 1664525 + 1013904223)
      choice := (seed >> 24) % 4
      start := model.offset
      if choice == 0 {
        line := scanner.next_line(&state)
        if start == text.len {
          expect(state.ended && line.len == 0, "line end")
        } else {
          found := bytes.find_byte(text[start..], '\n') catch text.len - start
          want := text[start..start + found]
          if want.len > 0 && want[want.len - 1] == '\r' { want = want[..want.len - 1] }
          expect(bytes.equal(#cast([]const u8, line), want), "line text")
          if start + found < text.len { step(&model, start + found + 1) } else { step(&model, text.len) }
        }
      } else if choice == 1 {
        piece := scanner.next_until(&state, ',')
        if start == text.len {
          expect(state.ended && piece.len == 0, "until end")
        } else {
          found := bytes.find_byte(text[start..], ',') catch text.len - start
          expect(bytes.equal(#cast([]const u8, piece), text[start..start + found]), "until text")
          if start + found < text.len { step(&model, start + found + 1) } else { step(&model, text.len) }
        }
      } else if choice == 2 {
        field := scanner.next_field(&state)
        at := start
        for at < text.len && blank(text[at]) { at += 1 }
        begin := at
        for at < text.len && !blank(text[at]) { at += 1 }
        step(&model, at)
        expect(bytes.equal(#cast([]const u8, field), text[begin..at]) && (begin < at || state.ended), "field")
      } else {
        amount := #cast(usize, (seed >> 8) % 9)
        ok := scanner.advance(&state, amount)
        expect(ok == (amount <= text.len - start), "advance bound")
        if ok { step(&model, start + amount) }
        if model.offset == text.len && !ok { _ = scanner.next_line(&state) }
      }
      expect(same(&state, &model), "position")
    }
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-text-scanner-') as tmp:
    directory = Path(tmp) / 'app'
    directory.mkdir()
    (directory / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        output = Path(tmp) / ('app' + mode)
        subprocess.run([DYN, 'build', mode, str(directory), '--output', str(output)], check=True,
                       stdout=subprocess.DEVNULL)
        result = subprocess.run([str(output)], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
print('PASS text scanner: next_line, next_until, next_field and advance keep offset, line and column (debug/release)')
