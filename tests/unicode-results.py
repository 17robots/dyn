#!/usr/bin/env python3
"""Bounded public Unicode result/arena contracts; independent fixed goldens."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())


def literal(value):
    if isinstance(value, str):
        value = value.encode('utf-8')
    return '"' + ''.join('\\x%02x' % byte for byte in value) + '"'


SOURCE = '''use text "core/unicode"
use "core/slice"
use bytes "core/bytes"
use parse "core/parse"
fn require(ok: bool, message: []const u8) { if !ok { #panic(message) } }
enum Kind { Ok, InvalidInput, Capacity, Unsupported }
struct Failure { kind: Kind, offset: usize }
fn failure_of(err: parse.ParseErr) Failure {
 case err {
  .Invalid(at) => { return Failure{ kind: Kind.InvalidInput, offset: at } }
  .TooLarge(at) => { return Failure{ kind: Kind.Capacity, offset: at } }
  .Unsupported(at) => { return Failure{ kind: Kind.Unsupported, offset: at } }
 }
}
struct Converted { value: []u8, offset: usize, failure: Failure }
struct Grapheme { value: []const u8, found: bool, offset: usize, failure: Failure }
fn next_grapheme(g: *text.Graphemes) Grapheme {
 found := text.next_grapheme(g) catch err {
  failure := failure_of(err)
  return Grapheme{ found: false, offset: failure.offset, failure: failure }
 }
 return Grapheme{ value: g.item, found: found }
}
fn converted(r: Converted, expected: []const u8) {
 require(r.failure.kind == Kind.Ok && bytes.equal(r.value, expected), "conversion golden")
 require(r.failure.kind == Kind.Ok && r.offset == 0, "success diagnostics")
}
fn failed(err: parse.ParseErr) Converted {
 failure := failure_of(err)
 return Converted{ offset: failure.offset, failure: failure }
}
fn convert(input: []const u8, mode: usize) Converted in region {
 if mode == 4 {
  folded := text.case_fold(input) catch err { return failed(err) }
  return Converted{ value: folded }
 }
 form := text.Form.NFD
 if mode == 1 { form = text.Form.NFC } else if mode == 2 { form = text.Form.NFKD } else if mode == 3 { form = text.Form.NFKC }
 value := text.normalize(input, form) catch err { return failed(err) }
 return Converted{ value: value }
}
fn good(input: []const u8, expected: []const u8, mode: usize) {
 backing: [8192]u8
 slice.fill(backing[..], 99)
 region backing[..] {
  prefix := #alloc([]u8, 7)
  slice.fill(prefix, 99)
  r := convert(input, mode)
  converted(r, expected)
  for c in prefix { require(c == 99, "prefix preserved") }
 }
}
fn chained(input: []const u8, expected: []const u8, mode: usize, prior: bool) {
 region {
  prefix := #alloc([]u8, 3)
  slice.fill(prefix, 91)
  guard: []u8
  if prior {
   guard = #alloc([]u8, 257)
   slice.fill(guard, 73)
  }
  owned_input := #alloc([]u8, input.len)
  _ = slice.copy(owned_input, input)
  r := convert(owned_input, mode)
  converted(r, expected)
  require(bytes.equal(owned_input, input), "live input preserved across region")
  for value in prefix { require(value == 91, "prefix canary") }
  for value in guard { require(value == 73, "earlier guard canary") }
 }
}
fn bad(input: []const u8, off: usize) {
 for mode in 0..5 {
  backing: [256]u8
  slice.fill(backing[..], 99)
  region backing[..] {
   prefix := #alloc([]u8, 7)
   slice.fill(prefix, 99)
   r := convert(input, mode)
   require(r.failure.kind != Kind.Ok && r.value.len == 0 && r.failure.kind == Kind.InvalidInput && r.offset == off, "invalid diagnostics")
   for c in prefix { require(c == 99, "prefix preserved on invalid") }
  }
  empty: [1]u8
  region empty[..0] {
   r := convert(input, mode)
   require(r.failure.kind != Kind.Ok && r.offset == off && r.failure.kind == Kind.InvalidInput && r.value.len == 0, "validate before allocation")
  }
 }
}
fn end(r: Grapheme) {
 require(!r.found && r.value.len == 0 && r.failure.kind == Kind.Ok && r.offset == 0, "ordinary EOF")
}
fn cluster(r: Grapheme, expected: []const u8) {
 require(r.found && bytes.equal(r.value, expected) && r.failure.kind == Kind.Ok && r.offset == 0, "grapheme value")
}
fn sticky(input: []const u8, off: usize, start: usize) {
 g := text.graphemes(input)
 g.offset = start
 for repeat in 0..3 {
  r := next_grapheme(&g)
  require(r.failure.kind != Kind.Ok && r.value.len == 0 && r.failure.kind == Kind.InvalidInput && r.offset == off, "sticky error diagnostics")
  require(g.offset == start && g.failed && parse.offset(g.failure) == off, "sticky iterator state")
 }
}
fn main() {
 end(Grapheme{})
 empty := text.graphemes("")
 end(next_grapheme(&empty))
 end(next_grapheme(&empty))
'''


def source():
    # Explicit goldens do not depend on the host Python Unicode database version.
    goldens = [
        ('Straße İ Σς', 'strasse i\u0307 σσ', 4), ('ﬃK', 'ffik', 4),
        ('é', 'e\u0301', 0), ('e\u0301', 'é', 1),
        ('각', '\u1100\u1161\u11a8', 0), ('\u1100\u1161\u11a8', '각', 1),
        ('a\u0315\u0300', 'a\u0300\u0315', 0),
        ('ﬃ①Ａ', 'ffi1A', 2), ('ﬃ①Ａ', 'ffi1A', 3),
        ('ﬃ①Ａ', 'ﬃ①Ａ', 0), ('ﬃ①Ａ', 'ﬃ①Ａ', 1),
    ] + [('', '', mode) for mode in range(5)]
    program = SOURCE
    for raw, expected, mode in goldens:
        program += f'good({literal(raw)}, {literal(expected)}, {mode})\n'
        for prior in (False, True):
            program += f'chained({literal(raw)}, {literal(expected)}, {mode}, {str(prior).lower()})\n'
    for raw, expected, mode in [('é' * 160, 'e\u0301' * 160, 0),
                                 ('a\u0315\u0300' * 80, 'a\u0300\u0315' * 80, 0),
                                 ('ﬃ①Ａ' * 80, 'ffi1A' * 80, 2),
                                 ('Straße' * 100, 'strasse' * 100, 4)]:
        for prior in (False, True):
            program += f'chained({literal(raw)}, {literal(expected)}, {mode}, {str(prior).lower()})\n'
    malformed = [b'\x80', b'\xc0\xaf', b'\xc1\xbf', b'\xc2', b'\xe0\x80\x80',
                 b'\xed\xa0\x80', b'\xf0\x80\x80\x80', b'\xf4\x90\x80\x80',
                 b'\xf5\x80\x80\x80', b'\xff', b'\xe2\x82', b'\xe2A\xac']
    for prefix in [b'', b'abc', 'é🙂'.encode()]:
        for invalid in malformed:
            program += f'bad({literal(prefix + invalid + b"Z")}, {len(prefix)})\n'
    clusters = ['a\u0301', '\r\n', '🇺🇸', '👩\u200d💻', '각']
    program += f'g := text.graphemes({literal("".join(clusters))})\n'
    for value in clusters:
        program += f'cluster(next_grapheme(&g), {literal(value)})\n'
    program += 'end(next_grapheme(&g))\nend(next_grapheme(&g))\n'
    program += f'partial := text.graphemes({literal(b"ab" + bytes([255]))})\n'
    program += 'cluster(next_grapheme(&partial), "a")\n'
    program += '''for repeat in 0..3 {
 r := next_grapheme(&partial)
 require(r.failure.kind != Kind.Ok && r.value.len == 0 && r.failure.kind == Kind.InvalidInput && r.offset == 2 && partial.offset == 1, "sticky after success")
}
'''
    for raw, off, start in [(b'\xff', 0, 0), (b'a\xff', 1, 0),
                            (b'ab\xff', 2, 1), ('é'.encode()+b'\xff', 2, 0)]:
        program += f'sticky({literal(raw)}, {off}, {start})\n'
    return program + '}\n', len(goldens), len(malformed) * 3


def build(work, mode, tree=False):
    env = dict(os.environ, DYN_SDK=str(ROOT))
    if tree:
        env["DYN_NO_SSA"] = "1"
    else:
        env.pop("DYN_NO_SSA", None)
    subprocess.run([DYN, 'build', str(work), '--' + mode, '--quiet', '--no-cache',
                    '--output', str(work / 'run')], cwd=ROOT, env=env, check=True, timeout=120)


def main():
    program, goldens, invalid = source()
    with tempfile.TemporaryDirectory(prefix='dyn-unicode-results-') as tmp:
        work = Path(tmp)
        for mode in ('debug', 'release'):
            for tree in (False, True):
                (work / 'main.dyn').write_text(program)
                build(work, mode, tree)
                subprocess.run([str(work / 'run')], check=True, capture_output=True, timeout=30)
                print(f'PASS Unicode {mode} {"tree" if tree else "SSA"}: {goldens} goldens, {invalid} invalid UTF-8 cases × 5 operations; 120 chained conversions, overlap, zero, grapheme EOF/sticky', flush=True)
                for operation in ['text.case_fold("ABCD")', 'text.normalize("ABCD", text.Form.NFD)']:
                    (work / 'main.dyn').write_text('''use text "core/unicode"
    fn main() {
     backing: [1]u8
     region backing[..] {
      _ = OPERATION catch { #panic("failed") }
     }
    }
    '''.replace('OPERATION', operation))
                    build(work, mode, tree)
                    result = subprocess.run([str(work / 'run')], capture_output=True, timeout=10)
                    assert result.returncode != 0 and b'fixed buffer capacity exceeded' in result.stderr, (mode, operation, result)
                print(f'PASS Unicode exhaustion panics {mode} {"tree" if tree else "SSA"}: fold/normalize', flush=True)

if __name__ == '__main__':
    main()
