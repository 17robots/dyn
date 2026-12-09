#!/usr/bin/env python3
"""Word-at-a-time bytes.equal/compare, backward KMP find_last, find-based count_occurrences and ASCII helpers against scalar oracles."""
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = r'''use "core/bytes"
fn expect(ok: bool, message: []const u8) { if !ok { #panic(message) } }
fn scalar_last(h: []const u8, n: []const u8) usize {
  if n.len == 0 || n.len > h.len { return h.len }
  i := h.len - n.len + 1
  for i > 0 {
    i -= 1
    matched := true
    for j in 0..n.len {
      if h[i + j] != n[j] {
        matched = false
        break
      }
    }
    if matched { return i }
  }
  return h.len
}
fn scalar_compare(l: []const u8, r: []const u8) i32 {
  n := l.len
  if r.len < n { n = r.len }
  for i in 0..n {
    if l[i] < r[i] { return -1 }
    if l[i] > r[i] { return 1 }
  }
  if l.len < r.len { return -1 }
  if l.len > r.len { return 1 }
  return 0
}
fn scalar_count(h: []const u8, n: []const u8) usize {
  if n.len == 0 { return h.len + 1 }
  c: usize = 0
  o: usize = 0
  for o + n.len <= h.len {
    matched := true
    for j in 0..n.len {
      if h[o + j] != n[j] {
        matched = false
        break
      }
    }
    if matched {
      c += 1
      o += n.len
    } else {
      o += 1
    }
  }
  return c
}
fn main() {
  seed: u32 = 99
  h: [300]u8
  n: [300]u8
  for trial in 0..200000 {
    seed = #wrapping(seed * 1664525 + 1013904223)
    size := #cast(usize, (seed >> 8) % 120)
    seed = #wrapping(seed * 1664525 + 1013904223)
    nsize := #cast(usize, (seed >> 8) % 12)
    if trial % 97 == 0 { nsize = #cast(usize, (seed >> 4) % 280) }
    seed = #wrapping(seed * 1664525 + 1013904223)
    alphabet := (seed >> 24) % 3 + 1
    for i in 0..size {
      seed = #wrapping(seed * 1664525 + 1013904223)
      h[i] = #cast(u8, 'a' + (seed >> 24) % alphabet)
    }
    for i in 0..nsize {
      seed = #wrapping(seed * 1664525 + 1013904223)
      n[i] = #cast(u8, 'a' + (seed >> 24) % alphabet)
    }
    hay := h[..size]
    needle := n[..nsize]
    expect((bytes.find_last(hay, needle) catch hay.len) == scalar_last(hay, needle), "find_last")
    expect(bytes.count_occurrences(hay, needle) == scalar_count(hay, needle), "count")
    expect(bytes.compare(hay, needle) == scalar_compare(hay, needle), "compare")
    expect(bytes.equal(hay, needle) == (scalar_compare(hay, needle) == 0), "equal")
    if size > 0 {
      expect((bytes.find_last_byte(hay, hay[size / 2]) catch hay.len) == scalar_last(hay, hay[size / 2..size / 2 + 1]), "find_last_byte")
    }
    copy: [300]u8
    for i in 0..size { copy[i] = h[i] }
    expect(bytes.equal(hay, copy[..size]) && bytes.compare(hay, copy[..size]) == 0, "equal copy")
    if size > 0 {
      at := #cast(usize, seed % #cast(u32, size))
      copy[at] = copy[at] + 1
      expect(!bytes.equal(hay, copy[..size]) && bytes.compare(hay, copy[..size]) == -1, "differ")
    }
  }
  expect(bytes.equal_ascii_fold("Content-Length", "content-LENGTH"), "fold")
  expect(!bytes.equal_ascii_fold("a[", "A{"), "fold punct")
  expect(!bytes.equal_ascii_fold("abc", "abcd"), "fold len")
  t: [5]u8 = ['A', 'b', 'Z', '1', 200]
  bytes.ascii_lower_in_place(t[..])
  expect(t[0] == 'a' && t[1] == 'b' && t[2] == 'z' && t[3] == '1' && t[4] == 200, "lower")
  expect(bytes.equal(bytes.trim(" \t x y \r\n"), "x y"), "trim")
  expect(bytes.equal(bytes.trim("   "), ""), "trim empty")
  expect(bytes.equal(bytes.strip_suffix("line\r", "\r"), "line"), "strip")
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-bytes-words-') as tmp:
    directory = Path(tmp) / 'app'
    directory.mkdir()
    (directory / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        output = Path(tmp) / ('app' + mode)
        subprocess.run([DYN, 'build', mode, str(directory), '--output', str(output)], check=True,
                       stdout=subprocess.DEVNULL)
        result = subprocess.run([str(output)], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
print('PASS bytes words: equal, compare, find_last, count_occurrences, ASCII fold and trim match scalar oracles (debug/release)')
