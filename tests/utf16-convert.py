#!/usr/bin/env python3
"""utf16.from_utf8 and utf16.to_utf8: NUL termination, failures and exact fits."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())

SOURCE = r'''use utf16 "core/unicode/utf16"
use bytes "core/bytes"
fn require(ok: bool, message: []const u8) { if !ok { #panic(message) } }
fn main() i32 {
  wide: [8]u16
  require(utf16.from_utf8(wide[..], "") == 1 && wide[0] == 0, "empty is one NUL")
  require(utf16.from_utf8(wide[..], "a\xc3\xa9\xf0\x9f\x98\x80") == 5, "units and NUL")
  require(wide[0] == 97 && wide[1] == 233 && wide[2] == 55357 && wide[3] == 56832 && wide[4] == 0, "units")
  require(utf16.from_utf8(wide[..4], "abc") == 4, "exact fit with NUL")
  require(utf16.from_utf8(wide[..3], "abc") == 0, "no room for NUL")
  require(utf16.from_utf8(wide[..2], "a\xf0\x9f\x98\x80") == 0, "no room for a pair")
  require(utf16.from_utf8(wide[..], "a\x00b") == 0, "NUL rejected")
  require(utf16.from_utf8(wide[..], "a\xffb") == 0, "invalid UTF-8 rejected")
  require(utf16.from_utf8(wide[..], "\xed\xa0\x80") == 0, "encoded surrogate rejected")
  empty: []u16
  require(utf16.from_utf8(empty, "") == 0, "no room at all")

  units: [5]u16 = [104, 233, 55357, 56832, 0]
  text: [16]u8
  count := utf16.to_utf8(text[..], units[..])
  require(bytes.equal(text[..count], "h\xc3\xa9\xf0\x9f\x98\x80\x00"), "to_utf8 bytes")
  require(utf16.to_utf8(text[..7], units[..4]) == 7, "exact fit")
  require(utf16.to_utf8(text[..6], units[..4]) == 0, "short destination")
  lone: [2]u16 = [55357, 65]
  require(utf16.to_utf8(text[..], lone[..]) == 0, "unpaired high surrogate")
  low: [1]u16 = [56832]
  require(utf16.to_utf8(text[..], low[..]) == 0, "unpaired low surrogate")
  none: []u16
  require(utf16.to_utf8(text[..], none) == 0, "empty source")
  return 0
}
'''

with tempfile.TemporaryDirectory() as temporary:
    root = Path(temporary)
    (root / 'main.dyn').write_text(SOURCE)
    for release in (False, True):
        output = root / ('release' if release else 'debug')
        subprocess.run([DYN, 'build', str(root), '--output', str(output), *(['--release'] if release else [])],
                       check=True, timeout=120)
        subprocess.run([str(output)], check=True, timeout=30)
print('PASS utf16 conversions')
