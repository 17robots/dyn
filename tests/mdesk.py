#!/usr/bin/env python3
"""Metadesk parsing: labels, groups, tags, nil-node lookups and errors, debug/release."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = r'''use "core/parse"
use "core/bytes"
use "heap/encoding/mdesk"
use "heap/mem"

fn expect(condition: bool, message: []const u8) {
  if !condition {
    #panic(message)
  }
}

// message names the problem for a reader; the failure carries only offset.
fn fails(arena: *mem.Arena, source: []const u8, message: []const u8, offset: usize) {
  mark := mem.arena_mark(arena)
  _ = mdesk.parse(arena, source) catch err {
    case err {
      .Invalid(at) => { expect(at == offset, message) }
      _ => { #panic(message) }
    }
    expect(mem.arena_mark(arena) == mark, "rewind on failure")
    return
  }
  #panic(message)
}

fn main() {
  arena := mem.arena_alloc(mem.MiB)
  defer mem.arena_release(arena)
  source := #load("types.mdesk")
  root := mdesk.parse(arena, source) catch { #panic("parse types.mdesk") }
  expect(root.kind == mdesk.Kind.Root && mdesk.child_count(root) == 6, "root children")

  types := mdesk.child(root, "Types")
  expect(types.kind == mdesk.Kind.Main && types.group == '{' && mdesk.child_count(types) == 3, "Types group")
  table := mdesk.tag(types, "table")
  expect(mdesk.has_tag(types, "table") && table.group == '(', "table tag")
  expect(bytes.equal(mdesk.child_at(table, 1).string, "size"), "tag arguments")
  row := mdesk.child_at(types, 1)
  expect(row.label == mdesk.Label.None && row.group == '{', "unlabeled row")
  expect(bytes.equal(mdesk.child_at(row, 0).string, "Double"), "row name")
  expect(mdesk.child_at(row, 1).label == mdesk.Label.Number, "row size")
  half := mdesk.child_at(types, 2)
  expect(mdesk.has_tag(half, "hidden") && bytes.equal(mdesk.child_at(half, 1).string, "2.5"), "tagged row")

  title := mdesk.child(root, "title")
  expect(bytes.equal(mdesk.child_at(title, 0).string, "Hello, world"), "string")
  expect(bytes.equal(mdesk.child_at(mdesk.child(root, "path"), 0).string, "a \"b\" c"), "triple string")
  empty_string := mdesk.child_at(mdesk.child(root, "empty"), 0)
  expect(empty_string.label == mdesk.Label.String && empty_string.string.len == 0, "empty string")
  nested := mdesk.parse(arena, "op: + version: 1.2.3 a: b: c") catch { #panic("parse nested") }
  expect(mdesk.child_count(nested) == 3, "chained children")
  expect(mdesk.child_at(mdesk.child(nested, "op"), 0).label == mdesk.Label.Symbol, "symbol")
  expect(bytes.equal(mdesk.child(mdesk.child(mdesk.child(nested, "a"), "b"), "c").string, "c"), "a: b: c")

  missing := mdesk.child(mdesk.child_at(mdesk.child(root, "Nope"), 4), "deeper")
  expect(mdesk.is_missing(missing) && missing == &mdesk.Nil, "nil chain")
  expect(missing.string.len == 0 && mdesk.child_count(missing) == 0 && !mdesk.has_tag(missing, "x"), "nil reads")
  expect(mdesk.line_of(source, types.offset) == 3, "line_of")

  fails(arena, "a: {b c", "unclosed scope", 3)
  fails(arena, "a }", "unexpected token", 2)
  fails(arena, "a: \"open", "unterminated string", 3)
  fails(arena, "/* open", "unterminated comment", 0)
  fails(arena, "@ x", "missing tag name", 0)
  fails(arena, "a:", "unexpected token", 2)
}
'''
DATA = """// Sizes of the scalar types.
@table(name, size)
Types: {
  {Float, 4}
  {Double, 8}; @hidden {Half 2.5},
}
/* block */ title: "Hello, world" path: '''a "b" c''' empty: ``
op: + version: 1.2.3
"""

with tempfile.TemporaryDirectory(prefix='dyn-mdesk-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(SOURCE)
    (project / 'types.mdesk').write_text(DATA)
    for mode in ('--debug', '--release'):
        output = project / mode.strip('-')
        subprocess.run([DYN, 'build', str(project), mode, '--no-cache', '--quiet', '--output', str(output)],
                       cwd=ROOT, check=True, timeout=120)
        subprocess.run([str(output)], check=True, timeout=10)
print('PASS Metadesk labels, groups, tags, nil-node lookups and errors (debug/release)')
