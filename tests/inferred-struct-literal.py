#!/usr/bin/env python3
"""Target-typed struct literals `.{ ... }`: locals, defaults, nested structs,
arrays/slices, call args, returns, enum payloads, &.{...}, generics, catch, fmt."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

PROGRAM = '''use "core/bytes"
use "core/io"

struct Point {
  x: i32 = 10,
  y: i32 = 20,
}

struct Outer {
  inner: Point,
  label: []const u8,
}

struct Col {
  name: []const u8,
  pk: bool,
}

struct Table {
  name: []const u8,
  cols: []const Col,
}

enum Shape {
  Empty,
  Box(Point),
}

struct Wrap<T> {
  value: T,
  ok: bool = true,
}

fn sum_point(p: Point) i32 {
  return p.x + p.y
}

fn make_point(x: i32) Point {
  return .{ x: x }
}

fn read_ptr(p: *const Point) i32 {
  return p.x * 100 + p.y
}

fn maybe_point(fail_it: bool) Point!io.IoErr {
  if fail_it { fail .NotFound }
  return .{ x: 3, y: 4 }
}

fn describe_table(t: Table) usize {
  total := t.name.len
  for c in t.cols {
    total += c.name.len
    if c.pk { total += 10 }
  }
  return total
}

fn main() {
  // Typed local and defaults
  p: Point = .{ x: 1 }
  if p.x != 1 || p.y != 20 { #panic("local defaults") }

  // Empty inferred struct literal
  d: Point = .{}
  if d.x != 10 || d.y != 20 { #panic("empty defaults") }

  // Reassignment
  p = .{ y: 99 }
  if p.x != 10 || p.y != 99 { #panic("assign") }

  // Nested inferred struct literals
  o: Outer = .{ inner: .{ x: 5, y: 6 }, label: "hi" }
  if o.inner.x != 5 || o.inner.y != 6 || !bytes.equal(o.label, "hi") { #panic("nested") }

  // Call argument and return value
  if sum_point(.{ x: 2, y: 3 }) != 5 { #panic("call arg") }
  r := make_point(7)
  if r.x != 7 || r.y != 20 { #panic("return") }

  // Fixed array literal and order-independent array element inference
  pts: [2]Point = [.{ x: 1 }, .{ y: 2 }]
  if pts[0].x != 1 || pts[0].y != 20 || pts[1].x != 10 || pts[1].y != 2 { #panic("array") }
  mixed := [.{ x: 8 }, Point{ y: 9 }]
  if mixed[0].x != 8 || mixed[0].y != 20 || mixed[1].x != 10 || mixed[1].y != 9 { #panic("mixed array") }

  // Slice literal inside nested struct call argument
  score := describe_table(.{
    name: "users",
    cols: [
      .{ name: "id", pk: true },
      .{ name: "email" },
    ],
  })
  if score != 5 + 2 + 10 + 5 { #panic("slice in struct") }

  // Enum payload
  s: Shape = .Box(.{ x: 11, y: 12 })
  case s {
    .Empty => { #panic("empty") }
    .Box(v) => {
      if v.x != 11 || v.y != 12 { #panic("enum payload") }
    }
  }

  // Address of inferred struct literal
  if read_ptr(&.{ x: 4, y: 5 }) != 405 { #panic("addr") }

  // Generic struct
  w: Wrap<i32> = .{ value: 42 }
  if w.value != 42 || !w.ok { #panic("generic") }

  // Catch fallback
  fb := maybe_point(true) catch .{ x: 50 }
  if fb.x != 50 || fb.y != 20 { #panic("catch fallback") }
  ok := maybe_point(false) catch .{}
  if ok.x != 3 || ok.y != 4 { #panic("catch ok") }
}
'''


def run(cmd, cwd):
  return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def main():
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    proj = root / 'app'
    proj.mkdir()
    src = proj / 'main.dyn'
    src.write_text(PROGRAM)

    for mode in ([], ['--release']):
      exe = root / ('out_rel' if mode else 'out_dbg')
      r = run([DYN, 'build', str(proj), '--no-cache', '--output', str(exe), *mode], ROOT)
      assert r.returncode == 0, f'build {mode} failed:\n{r.stderr}\n{r.stdout}'
      r = run([str(exe)], ROOT)
      assert r.returncode == 0, f'run {mode} failed:\n{r.stderr}\n{r.stdout}'

    # Formatter test
    fmt_dir = root / 'fmt_app'
    fmt_dir.mkdir()
    fmt_file = fmt_dir / 'main.dyn'
    fmt_file.write_text('struct P { x: i32 }\nfn main() {\n  a: P = .{x: 1}\n  b: P = .{}\n  _ = a\n  _ = b\n}\n')
    r = run([DYN, 'fmt', str(fmt_file)], ROOT)
    assert r.returncode == 0, f'fmt failed: {r.stderr}'
    formatted = fmt_file.read_text()
    assert 'a: P = .{ x: 1 }' in formatted and 'b: P = .{}' in formatted, f'unexpected fmt:\n{formatted}'

    # Negative: missing expected struct type
    neg1 = root / 'neg1'
    neg1.mkdir()
    (neg1 / 'main.dyn').write_text('struct P { x: i32 }\nfn main() {\n  a := .{ x: 1 }\n  _ = a\n}\n')
    r = run([DYN, 'check', str(neg1)], ROOT)
    assert r.returncode != 0 and 'inferred struct literal requires expected struct type' in (r.stderr + r.stdout), (
        f'expected inferred error, got:\n{r.stderr}\n{r.stdout}'
    )

    # Negative: non-struct expected type
    neg2 = root / 'neg2'
    neg2.mkdir()
    (neg2 / 'main.dyn').write_text('fn main() {\n  a: i32 = .{ x: 1 }\n  _ = a\n}\n')
    r = run([DYN, 'check', str(neg2)], ROOT)
    assert r.returncode != 0, f'expected error for non-struct target'

    # Negative: bare .{ in if header rejected
    neg3 = root / 'neg3'
    neg3.mkdir()
    (neg3 / 'main.dyn').write_text('struct P { x: i32 }\nfn main() {\n  if .{ x: 1 }.x == 1 {}\n}\n')
    r = run([DYN, 'check', str(neg3)], ROOT)
    assert r.returncode != 0, f'expected error for bare .{{ in if header'

  print('PASS inferred struct literals (debug/release/fmt/errors)')


if __name__ == '__main__':
  main()
