#!/usr/bin/env python3
r"""Regression tests for six language, stdlib, and workspace ergonomic improvements:
1. Array literals [a, b] coercing directly to []const T slices (including enum shorthand,
   const globals, struct fields, function arguments, and field defaults).
2. Struct literals in struct field defaults (including nested struct defaults and tagged-union defaults).
3. Generic variadic functions (fn f<T>(..., args: ...any) and fn f<T>(..., xs: ...T),
   explicit and inferred type arguments, >64 variadic args, and rejection of variadic fn pointers).
4. Enum shorthand .Variant(...) not colliding with imported types/functions of the same name.
5. Workspace root discovery via parent dyn.dcf / dyn.project for `dyn test/check ./subdir`.
6. strings.Builder arena binding via make_builder + push / push_byte / push_format.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def run(*args, check=True, cwd=None):
    r = subprocess.run([DYN, *args], capture_output=True, text=True, env=ENV, timeout=120, cwd=cwd)
    if check and r.returncode != 0:
        raise AssertionError(f'dyn {" ".join(map(str, args))} failed ({r.returncode}):\n{r.stdout}\n{r.stderr}')
    return r


def test_array_to_const_slice(tmp: Path):
    d = tmp / 'slice_coerce'
    d.mkdir()
    (d / 'main.dyn').write_text(r'''use "core/bytes"
use "std/console"

enum JoinKind { Inner, Left }

struct Join {
  kind: JoinKind = .Inner,
  table: []const u8,
}

struct Query {
  cols: []const []const u8 = [],
  joins: []const Join = [],
  kinds: []const JoinKind = [.Inner, .Left],
}

const DEFAULT_COLS: []const []const u8 = ["id", "title"]
const DEFAULT_KINDS: []const JoinKind = [.Left, .Inner]

fn sum(xs: []const i64) i64 {
  total: i64 = 0
  for x in xs {
    total += x
  }
  return total
}

fn check(cond: bool, msg: []const u8) {
  if !cond { #panic(msg) }
}

fn main() {
  // Function arg coercion + untyped integer literal promotion to i64
  check(sum([1, 2, 3, 4]) == 10, "arg slice coercion")
  check(sum([]) == 0, "empty arg slice")

  // Local with explicit []const T
  xs: []const i32 = [10, 20, 30]
  check(xs.len == 3 && xs[2] == 30, "local slice coercion")

  // Const globals with coerced slices + enum shorthand
  check(DEFAULT_COLS.len == 2 && bytes.equal(DEFAULT_COLS[1], "title"), "const global slice")
  check(DEFAULT_KINDS.len == 2 && DEFAULT_KINDS[0] == .Left && DEFAULT_KINDS[1] == .Inner, "const enum slice")

  // Option struct with coerced slice fields + enum shorthand inside slice
  q := Query{
    cols: ["a", "b", "c"],
    joins: [Join{ kind: .Left, table: "users" }, Join{ table: "tags" }],
    kinds: [.Left, .Inner, .Left],
  }
  check(q.cols.len == 3 && bytes.equal(q.cols[0], "a"), "struct slice field")
  check(q.joins.len == 2 && q.joins[0].kind == .Left && q.joins[1].kind == .Inner, "struct slice of structs")
  check(q.kinds.len == 3 && q.kinds[2] == .Left, "struct enum slice")

  // Defaulted slice field in struct
  q0 := Query{}
  check(q0.cols.len == 0 && q0.kinds.len == 2 && q0.kinds[1] == .Left, "defaulted slice field")

  console.println("SLICE_OK")
}
''')
    r = run('run', str(d))
    assert r.stdout.strip() == 'SLICE_OK', r.stdout

    # Mutable []i32 must NOT accept an array literal directly (remains read-only).
    bad = tmp / 'slice_coerce_mut_bad'
    bad.mkdir()
    (bad / 'main.dyn').write_text('fn main() {\n  xs: []i32 = [1, 2, 3]\n  _ = xs\n}\n')
    r = run('check', str(bad), check=False)
    assert r.returncode != 0, 'expected mutable []i32 to reject array literal'


def test_struct_literal_defaults(tmp: Path):
    d = tmp / 'struct_defaults'
    d.mkdir()
    (d / 'main.dyn').write_text(r'''use "core/bytes"
use "std/console"

struct Col {
  table: []const u8,
  name: []const u8,
}

enum DefaultVal {
  None,
  Text([]const u8),
}

struct PostsTable {
  table: []const u8 = "posts",
  id: Col = Col{ table: "posts", name: "id" },
  title: Col = Col{ table: "posts", name: "title" },
  fallback: DefaultVal = .Text("untitled"),
}

const Posts := PostsTable{}

fn check(cond: bool, msg: []const u8) {
  if !cond { #panic(msg) }
}

fn main() {
  check(bytes.equal(Posts.table, "posts"), "const table")
  check(bytes.equal(Posts.id.table, "posts") && bytes.equal(Posts.id.name, "id"), "const Col default")
  check(bytes.equal(Posts.title.name, "title"), "const title default")

  // Partial override + defaulted sibling struct fields
  p := PostsTable{ table: "articles" }
  check(bytes.equal(p.table, "articles"), "override table")
  check(bytes.equal(p.id.table, "posts") && bytes.equal(p.id.name, "id"), "kept Col default")
  check(bytes.equal(p.title.name, "title"), "kept title default")
  case p.fallback {
    .Text(s) => check(bytes.equal(s, "untitled"), "enum payload default")
    .None => #panic("expected .Text default")
  }

  // Zero-init local with nested struct defaults
  q: PostsTable
  check(bytes.equal(q.id.name, "id") && bytes.equal(q.title.name, "title"), "local default")

  console.println("DEFAULTS_OK")
}
''')
    r = run('run', str(d))
    assert r.stdout.strip() == 'DEFAULTS_OK', r.stdout


def test_generic_variadic(tmp: Path):
    d = tmp / 'generic_variadic'
    d.mkdir()
    (d / 'main.dyn').write_text(r'''use "core/bytes"
use "std/console"

struct Row {
  tag: []const u8,
  count: usize,
  first_int: i64,
}

fn query_any<T>(tag: []const u8, args: ...any) T {
  first: i64 = 0
  if args.len > 0 {
    case args[0] {
      i32(v) => first = #cast(i64, v)
      i64(v) => first = v
      _ => first = -1
    }
  }
  return T{ tag: tag, count: args.len, first_int: first }
}

fn sum_var<T>(init: T, xs: ...T) T {
  acc := init
  for x in xs {
    acc += x
  }
  return acc
}

fn count_only<T>(xs: ...T) usize {
  return xs.len
}

fn check(cond: bool, msg: []const u8) {
  if !cond { #panic(msg) }
}

fn main() {
  // Explicit <T> with ...any (0 args and multiple mixed args)
  r0 := query_any<Row>("empty")
  check(bytes.equal(r0.tag, "empty") && r0.count == 0 && r0.first_int == 0, "0 args")

  r1 := query_any<Row>("select {} {}", 42, "hello", true)
  check(r1.count == 3 && r1.first_int == 42, "3 mixed any args")

  // Inferred <T> with ...T
  check(sum_var(#cast(i64, 10), 1, 2, 3, 4) == 20, "inferred i64 sum_var")
  check(sum_var<i32>(5) == 5, "0 variadic args")
  check(count_only(1, 2, 3, 4, 5) == 5, "inferred from variadic pack")
  check(count_only<u8>() == 0, "explicit empty pack")

  // >64 variadic args (tests dynamic buffer path past 64)
  big := count_only<i32>(
    1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
    17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,
    33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,
    49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,
    65,66,67,68,69,70)
  check(big == 70, ">64 variadic args")

  console.println("GENVAR_OK")
}
''')
    r = run('run', str(d))
    assert r.stdout.strip() == 'GENVAR_OK', r.stdout

    # Generic variadic function pointer must be rejected cleanly.
    bad = tmp / 'generic_variadic_fnptr'
    bad.mkdir()
    (bad / 'main.dyn').write_text('fn f<T>(xs: ...T) usize { return xs.len }\nfn main() { p := f<i32>\n _ = p }\n')
    r = run('check', str(bad), check=False)
    assert r.returncode != 0 and 'native variadic function pointers are not supported' in r.stderr, r.stderr


def test_enum_shorthand_import_collision(tmp: Path):
    d = tmp / 'enum_collision'
    (d / 'dep').mkdir(parents=True)
    (d / 'dep' / 'dep.dyn').write_text(r'''pub struct Blob {
  size: usize,
}
pub fn Make(n: usize) Blob {
  return Blob{ size: n }
}
''')
    (d / 'main.dyn').write_text(r'''use "core/bytes"
use "std/console"
use "./dep"

enum Value {
  Null,
  Blob([]const u8),
  Make(i32),
}

fn wrap_blob(b: []const u8) Value {
  return .Blob(b)
}

fn wrap_make(n: i32) Value {
  return .Make(n)
}

fn main() {
  b := dep.Make(3)
  if b.size != 3 { #panic("dep.Make") }
  v := wrap_blob("xyz")
  case v {
    .Blob(s) => if !bytes.equal(s, "xyz") { #panic("blob mismatch") }
    _ => #panic("expected .Blob")
  }
  m := wrap_make(7)
  case m {
    .Make(n) => if n != 7 { #panic("make mismatch") }
    _ => #panic("expected .Make")
  }
  console.println("ENUM_COLLISION_OK")
}
''')
    r = run('run', str(d))
    assert r.stdout.strip() == 'ENUM_COLLISION_OK', r.stdout


def test_workspace_root_discovery(tmp: Path):
    ws = tmp / 'ws_root'
    (ws / 'orm').mkdir(parents=True)
    (ws / 'driver').mkdir(parents=True)
    (ws / 'dyn.dcf').write_text('// workspace marker\n')
    (ws / 'orm' / 'orm.dyn').write_text('pub fn answer() i32 { return 42 }\n')
    (ws / 'driver' / 'driver.dyn').write_text('use orm "../orm"\npub fn doubled() i32 { return orm.answer() * 2 }\n')
    (ws / 'driver' / 'driver_test.dyn').write_text('''use "std/testing"
fn test_doubled() {
  testing.expect(doubled() == 84, "doubled")
}
''')
    r = run('check', str(ws / 'driver'))
    r = run('test', str(ws / 'driver'))
    assert '1 passed; 0 failed' in r.stdout, r.stdout

    # Bare non-relative imports inside an entry subdir (e.g. `src/` with `use "sub"`)
    # still resolve against the entry dir first, even when dyn.dcf is in the parent workspace.
    (ws / 'src' / 'sub').mkdir(parents=True)
    (ws / 'src' / 'sub' / 'sub.dyn').write_text('pub fn seven() i32 { return 7 }\n')
    (ws / 'src' / 'main.dyn').write_text('use "sub"\nfn main() { if sub.seven() != 7 { #panic("sub") } }\n')
    run('run', str(ws / 'src'))

    # Escaping ABOVE workspace root must STILL be rejected!
    outside = tmp / 'outside_pkg'
    outside.mkdir()
    (outside / 'out.dyn').write_text('pub fn nope() i32 { return 1 }\n')
    (ws / 'bad_driver').mkdir()
    (ws / 'bad_driver' / 'main.dyn').write_text('use out "../../outside_pkg"\nfn main() { _ = out.nope() }\n')
    r = run('check', str(ws / 'bad_driver'), check=False)
    assert r.returncode != 0 and 'does not resolve inside project root' in r.stderr, r.stderr


def test_strings_builder_push(tmp: Path):
    d = tmp / 'builder_push'
    d.mkdir()
    (d / 'main.dyn').write_text(r'''use "core/bytes"
use "heap/mem"
use "heap/strings"
use "std/console"

fn check(cond: bool, msg: []const u8) {
  if !cond { #panic(msg) }
}

fn main() {
  buf: [4096]u8
  arena := mem.arena_from_buffer(buf[..])

  b := strings.make_builder(arena, 8)
  strings.push(&b, "SELECT ")
  strings.push_byte(&b, '*')
  strings.push_format(&b, " FROM {} LIMIT {}", "posts", 20)
  check(bytes.equal(strings.bytes(&b), "SELECT * FROM posts LIMIT 20"), "push/push_byte/push_format")

  // Backwards compatibility: zero-init Builder{} + append still works and binds arena
  b2: strings.Builder
  strings.append(arena, &b2, "hi")
  strings.push_byte(&b2, '!')
  check(bytes.equal(strings.bytes(&b2), "hi!"), "append then push_byte")

  console.println("BUILDER_OK")
}
''')
    r = run('run', str(d))
    assert r.stdout.strip() == 'BUILDER_OK', r.stdout


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-ergonomics-orm-') as td:
        tmp = Path(td)
        test_array_to_const_slice(tmp)
        print('PASS 1/6 array literal -> []const T slice coercion')
        test_struct_literal_defaults(tmp)
        print('PASS 2/6 struct literals in struct field defaults')
        test_generic_variadic(tmp)
        print('PASS 3/6 generic variadic functions')
        test_enum_shorthand_import_collision(tmp)
        print('PASS 4/6 enum shorthand import collision')
        test_workspace_root_discovery(tmp)
        print('PASS 5/6 workspace root discovery via dyn.dcf')
        test_strings_builder_push(tmp)
        print('PASS 6/6 strings.Builder push ergonomics')
    print('PASS ergonomics-orm')


if __name__ == '__main__':
    main()
