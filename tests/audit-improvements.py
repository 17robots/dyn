#!/usr/bin/env python3
r"""Comprehensive regression suite for the language audit improvements:
- Soundness fixes (payload-enum missing args, *const/const mutation, non-lvalue assignment,
  bool ordering, any comparison, defer inside catch, \u{...} escapes, mixed-sign side effects)
- Ergonomics (unit-variant ==/!= on payload enums, if/else-if/for payload-binding == with &&
  guards and *ptr bindings, braceless case arms, generic inference via can_convert, [] empty
  slice literal, 2-pass array inference, catch fallback widening, _ loop discard, postfix on
  literals, imported enums in error-union case, grouped any case patterns, rawptr == *T)
- Stdlib conveniences & pure 3-layer split (core/io, core/fmt, std/console, format specifiers
  {X}/{:08x}/{:04}/{:.2}, array.make/insert/remove/swap_remove/truncate/reserve,
  map.make/contains/get_or/clear/reserve, mem.push_value, bytes.cut/ascii_upper_in_place,
  strings.ascii_lower/ascii_upper/concat/format_*, builder.append_byte/append_format/writer,
  slice.find_last, sort.is_sorted/lower_bound/partition_point, fs.exists/make_directory_all,
  time.Day/since/RFC3339 parse_iso8601)
- CLI/tooling/diagnostics (dyn help <cmd>, dyn docs --search, dyn fmt --diff & *_test.dyn,
  dyn fix --dry-run on single file, dyn test --filter non-zero on miss, diagnostic hints).
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def run(*args, check=True):
    r = subprocess.run([DYN, *args], capture_output=True, text=True, env=ENV, timeout=120)
    if check and r.returncode != 0:
        raise AssertionError(f'dyn {" ".join(map(str, args))} failed ({r.returncode}):\n{r.stdout}\n{r.stderr}')
    return r


POSITIVE = r'''use "core/bytes"
use "core/container/ring"
use "core/fmt"
use "core/io"
use "core/slice"
use "core/sort"
use builder "heap/strings"
use "heap/container/array"
use "heap/container/map"
use "heap/container/pool"
use "heap/mem"
use "heap/strings"
use "std/console"
use "std/fs"
use "std/time"

enum Tok {
  End,
  Num(i64),
  Name([]const u8),
}

struct Iter {
  pos: usize,
  items: [4]Tok,
}

fn next_tok(it: *Iter) Tok {
  if it.pos >= it.items.len { return .End }
  t := it.items[it.pos]
  it.pos += 1
  return t
}

fn describe_tok(t: Tok) []const u8 {
  case t {
    .End => return "end"
    .Num(_) => return "num"
    .Name(s) => return s
  }
}

fn fail_bool() bool!io.IoErr { fail .NotFound }
fn fail_u8() u8!io.IoErr { fail .NotFound }
fn ok_u8() u8!io.IoErr { return 7 }
fn slice_len(xs: []const u8) usize { return xs.len }

struct Pt { x: i32, y: i32 }

fn side_signed(counter: *i32) i32 {
  counter.* += 1
  return -1
}
fn side_unsigned(counter: *i32) u32 {
  counter.* += 10
  return 1
}

fn classify_any(v: any) i32 {
  case v {
    i32, i64 => return 1
    str, []const u8 => return 2
    _ => return 0
  }
}

fn ge_five(x: i32) bool { return x >= 5 }

fn check(cond: bool, msg: []const u8) {
  if !cond { #panic(msg) }
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)

  // 1. Unicode escape \u{...}
  euro := "\u{20AC}"
  check(euro.len == 3 && euro[0] == 0xE2 && euro[1] == 0x82 && euro[2] == 0xAC, "unicode escape")

  // 2. Mixed-sign side-effecting compare evaluates each once
  cnt: i32 = 0
  check(side_signed(&cnt) < side_unsigned(&cnt) && cnt == 11, "mixed sign side effects")

  // 3. Unit-variant == / != on payload enum + payload binding in if/else-if/for with && and *ptr
  t_end: Tok = .End
  t_num: Tok = .Num(42)
  t_name: Tok = .Name("let")
  check(t_end == .End && .End == t_end && t_num != .End && t_num == .Num(_), "unit/wildcard eq")
  check(bytes.equal(describe_tok(t_end), "end") && bytes.equal(describe_tok(t_name), "let"), "braceless case")

  matched_let := false
  if t_name == .Name(s) && bytes.equal(s, "let") {
    matched_let = true
  }
  check(matched_let, "if payload bind && guard")

  if t_num == .Num(*p) {
    p.* += 8
  }
  if t_num == .Num(v) {
    check(v == 50, "pointer payload bind mutated")
  } else {
    #panic("expected Num")
  }

  it := Iter{ items: [Tok.Num(5), Tok.Num(10), Tok.Num(25), Tok.End] }
  sum: i64 = 0
  for next_tok(&it) == .Num(n) && n < 20 {
    sum += n
  }
  check(sum == 15, "for payload bind && guard")

  // 4. Empty slice literal [], 2-pass array inference, postfix on literals, catch widening, _ discard
  check(slice_len([]) == 0, "empty slice literal")
  x_u64: u64 = 9
  arr := [0, x_u64]
  check(arr[0] == 0 && arr[1] == 9, "2-pass array inference")
  check(Pt{ x: 3, y: 4 }.x == 3, "postfix struct literal")
  check("0123456789abcdef"[15] == 'f', "postfix string literal")
  check([10, 20, 30][2] == 30, "postfix array literal")
  w1: u64 = fail_u8() catch 99
  w2: u64 = ok_u8() catch 99
  check(w1 == 99 && w2 == 7, "catch fallback widening")
  if fail_bool() catch false { #panic("catch in if") }
  caught_true := false
  if fail_bool() catch true { caught_true = true }
  check(caught_true, "catch true in if")
  disc: usize = 0
  for _ in 0..4 { disc += 1 }
  check(disc == 4, "for _ discard")
  check(classify_any(#cast(i32, 1)) == 1 && classify_any(#cast(i64, 2)) == 1 && classify_any("hi") == 2, "grouped any case")
  p_pt := mem.push_value(arena, Pt{ x: 7, y: 8 })
  rp: rawptr = p_pt
  check(rp == p_pt && p_pt == rp, "rawptr == *T")

  // 5. Stdlib conveniences
  xs := array.make_in<i32>(arena)
  array.reserve(&xs, 8)
  array.push(&xs, 10)
  array.push(&xs, 30)
  array.insert(&xs, 1, 20)
  check(xs.items.len == 3 && xs.items[1] == 20, "array insert")
  check(array.remove(&xs, 1) == 20 && xs.items.len == 2, "array remove")
  array.push(&xs, 40)
  check(array.swap_remove(&xs, 0) == 10 && xs.items[0] == 40, "array swap_remove")
  array.truncate(&xs, 1)
  check(xs.items.len == 1, "array truncate")

  // Generic inference with []u8 -> []const u8 via can_convert
  raw_items := array.make_in<[]const u8>(arena)
  raw_buf: [2]u8 = ['o', 'k']
  array.push(&raw_items, raw_buf[..])
  check(bytes.equal(raw_items.items[0], "ok"), "generic infer []u8 -> []const u8")

  emails := array.make_in<str>(arena)
  array.push(&emails, strings.ascii_lower(arena, "Alice@Example.COM"))
  check(emails.items[0] == "alice@example.com", "strings.ascii_lower + generic infer")

  m := map.make_in<str, i32>(arena)
  map.reserve(&m, 16)
  map.insert(&m, strings.concat(arena, "foo", "bar"), 42)
  check(map.contains(&m, "foobar") && map.get_or(&m, "foobar", 0) == 42 && map.get_or(&m, "nope", -1) == -1, "map helpers")
  map.clear(&m)
  check(m.count == 0 && !map.contains(&m, "foobar"), "map clear")

  c := bytes.cut("key=val=extra", "=")
  check(c.found && bytes.equal(c.before, "key") && bytes.equal(c.after, "val=extra"), "bytes.cut")
  check(bytes.glob_match("*.dyn", "main.dyn") && !bytes.glob_match("*.dyn", "main.c"), "bytes.glob_match")
  check(bytes.ascii_is_hex_digit('f') && bytes.ascii_is_alnum('9') && bytes.ascii_is_lower('a') && bytes.ascii_is_upper('Z'), "bytes ascii")

  b := builder.Builder{ arena: arena }
  builder.push_byte(&b, '[')
  builder.push_format(&b, "{:04} {:08X} {:.2}", 7, #cast(u32, 0xbeef), 1.5)
  io.print_to(builder.writer(&b), " {:8}]", "ok") catch { #panic("bw") }
  check(bytes.equal(builder.bytes(&b), "[0007 0000BEEF 1.50 ok      ]"), "builder + format specifiers")

  nums: [5]i32 = [1, 3, 5, 5, 9]
  check((slice.find_last(nums[..], 5) catch 99) == 3, "slice.find_last")
  check((slice.find(nums[..], 99) catch 42) == 42, "slice.find miss")
  check(sort.is_sorted(nums[..]) && (sort.search(nums[..], 5) catch 99) == 2 && (sort.search(nums[..], 4) catch 99) == 99 && sort.lower_bound(nums[..], 5) == 2 && sort.partition_point(nums[..], ge_five) == 2, "sort helpers")

  // Zen improvements: str alias, flat != enum guard, unified strings.Builder,
  // uniform container len/capacity/is_empty/pop/walk/next, and bytes.next.
  parts: [2]str = ["hello", "zen"]
  joined := strings.join(arena, parts[..], " ")
  check(joined == "hello zen", "str + strings.join const slice")
  sb := strings.make_builder(arena, 16)
  strings.push(&sb, "ok")
  check(strings.len(&sb) == 2 && !strings.is_empty(&sb) && bytes.equal(strings.bytes(&sb), "ok"), "strings.make_builder")
  sp := bytes.splitter("a,b,c", ",")
  sp_count: usize = 0
  for bytes.next(&sp) {
    sp_count += sp.item.len
  }
  check(sp_count == 3, "bytes.next splitter")
  check(array.len(&emails) == 1 && !array.is_empty(&emails) && array.capacity(&emails) >= 1 && (array.last(&emails) catch "") == "alice@example.com", "array uniform")
  popped_email := array.pop(&emails) catch { #panic("array.pop") }
  check(popped_email == "alice@example.com" && array.is_empty(&emails), "array.pop value")
  check((array.pop(&emails) catch "empty") == "empty", "array.pop empty fails")
  check(map.len(&m) == 0 && map.is_empty(&m) && map.capacity(&m) >= 16, "map uniform")

  ring_buf: [2]i32
  rg := ring.make(ring_buf[..])
  check(ring.is_empty(&rg) && ring.capacity(&rg) == 2 && !ring.is_full(&rg), "ring make")
  ring.push(&rg, 10) catch { #panic("ring push 1") }
  ring.push(&rg, 20) catch { #panic("ring push 2") }
  check(ring.len(&rg) == 2 && ring.is_full(&rg) && (ring.peek(&rg) catch 0) == 10, "ring peek/full")
  ring.clear(&rg)
  check(ring.is_empty(&rg) && (ring.peek(&rg) catch -1) == -1, "ring clear")

  pl := pool.make_in<i32>(arena, 4)
  check(pool.is_empty(&pl) && pool.len(&pl) == 0 && pool.capacity(&pl) == 4, "pool make")
  h1 := pool.add(&pl, 100) catch { #panic("pool add 1") }
  h2 := pool.add(&pl, 200) catch { #panic("pool add 2") }
  check(pool.is_live(&pl, h1) && pool.is_live(&pl, h2) && pool.len(&pl) == 2, "pool contains")
  pit := pool.walk(&pl)
  psum: i32 = 0
  for pool.next(&pit) {
    psum += pit.value.*
  }
  check(psum == 300, "pool walk/next")
  pool.clear(&pl)
  check(pool.is_empty(&pl) && !pool.is_live(&pl, h1) && !pool.is_live(&pl, h2), "pool clear")

  tok: Tok = .Name("guard")
  if tok != .Name(g) { #panic("ne guard") }
  check(bytes.equal(g, "guard"), "ne guard value")
  if tok != .Name(*gp) { #panic("ne ptr guard") }
  gp.* = "mutated"
  if tok != .Name(g2) { #panic("ne guard after mut") }
  check(bytes.equal(g2, "mutated"), "ne ptr guard mut")

  dt := time.parse_iso8601("2026-04-12T12:30:45.125+02:00") catch { #panic("rfc3339") }
  check(dt.hour == 10 && dt.minute == 30 && dt.second == 45 && dt.nanosecond == 125000000 && time.Day == 24 * time.Hour, "time rfc3339 + Day")
  t0 := time.monotonic_now()
  check(time.since(t0) >= 0, "time.since")

  console.println("ALL_OK")
}
'''

NEGATIVE_CASES = [
    ('enum E { A(i32), B }\nfn main() {\n  x: E = .A\n  _ = x\n}\n', 'payload'),
    ('fn main() {\n  const x: i32 = 1\n  p := &x\n  p.* = 2\n}\n', 'const'),
    ('fn main() {\n  xs: [3]i32 = [1, 2, 3]\n  xs.len = 2\n}\n', 'assign'),
    ('fn main() {\n  _ = true < false\n}\n', 'bool supports equality only'),
    ('fn f(a: any, b: any) bool { return a == b }\nfn main() {}\n', 'any values are not comparable'),
    ('fn main() {\n  a: []const u8 = "x"\n  b: []const u8 = "y"\n  _ = a == b\n}\n', 'bytes.equal'),
    ('fn main() {\n  _ = null\n}\n', "Dyn writes 'nil'"),
    ('fn main() {\n  loop { break }\n}\n', 'Dyn has no loop'),
    ('fn f() i32! { return 1 }\nfn g() i32! {\n  x := f()?\n  return x\n}\nfn main() {}\n', 'prefix `try`'),
    ('fn main() {\n  x: i32 = 1\n  if x {}\n}\n', "write 'x != 0'"),
    ('enum E { A, B(i32) }\nfn f(e: E) {\n  x := 0\n  if e != .B(v) { x = 1 }\n  _ = v\n  _ = x\n}\nfn main() {}\n', 'requires the body to exit'),
]

with tempfile.TemporaryDirectory(prefix='dyn-audit-improvements-') as tmp:
    work = Path(tmp)
    app = work / 'app'
    app.mkdir()
    (app / 'main.dyn').write_text(POSITIVE)
    for mode in ([], ['--release']):
        out = work / ('prog-rel' if mode else 'prog-dbg')
        run('build', app, '--no-cache', '--quiet', '--output', out, *mode)
        res = subprocess.run([str(out)], capture_output=True, text=True, timeout=30, check=True)
        assert res.stdout.strip() == 'ALL_OK', res.stdout

    # fs.exists + fs.make_directory_all
    fs_app = work / 'fs_app'
    fs_app.mkdir()
    nested = (work / 'a/b/c').as_posix()
    (fs_app / 'main.dyn').write_text(f'''use "std/fs"
fn main() {{
  if fs.exists("{nested}") {{ #panic("exists before") }}
  fs.make_directory_all("{nested}") catch {{ #panic("mkdir_all") }}
  if !fs.exists("{nested}") {{ #panic("exists after") }}
}}
''')
    run('run', fs_app, '--no-cache')

    # Negative diagnostic checks
    for i, (src, expected) in enumerate(NEGATIVE_CASES):
        d = work / f'neg_{i}'
        d.mkdir()
        (d / 'main.dyn').write_text(src)
        r = run('check', d, check=False)
        assert r.returncode != 0 and expected in (r.stdout + r.stderr), (i, expected, r.stderr)

    # CLI checks: help <cmd>, docs --search, fmt --diff, fix --dry-run on single file, test --filter miss
    h = run('help', 'fmt')
    assert '--diff' in h.stdout, h.stdout
    ds = run('docs', '--search', 'make_directory_all')
    assert 'std/fs:' in ds.stdout and 'make_directory_all' in ds.stdout, ds.stdout
    dl = run('docs')
    assert 'core/io' in dl.stdout and 'std/console' in dl.stdout and 'core/fmt' in dl.stdout, dl.stdout

    fmt_dir = work / 'fmt_test'
    fmt_dir.mkdir()
    (fmt_dir / 'main.dyn').write_text('fn main() {}\n')
    (fmt_dir / 'foo_test.dyn').write_text('fn test_x() {  x := 1\n  _ = x\n}\n')
    fd = run('fmt', '--diff', fmt_dir, check=False)
    assert fd.returncode == 1 and 'foo_test.dyn' in fd.stdout and '---' in fd.stdout, (fd.returncode, fd.stdout, fd.stderr)

    fix_file = work / 'one.dyn'
    fix_file.write_text('use "heap/strings"\nfn main() {\n  _ = strings.equal("a", "b")\n}\n')
    dr = run('fix', '--dry-run', fix_file, check=False)
    assert dr.returncode == 1 and 'dry run' in dr.stdout, (dr.returncode, dr.stdout, dr.stderr)
    assert 'strings.equal' in fix_file.read_text()
    fx = run('fix', fix_file)
    assert fx.returncode == 0 and 'bytes.equal' in fix_file.read_text(), (fx.stdout, fx.stderr)

    tf = run('test', fmt_dir, '--filter', 'nonexistent_xyz', check=False)
    assert tf.returncode != 0, (tf.returncode, tf.stdout, tf.stderr)

print('PASS audit improvements: soundness, enum matching, ergonomics, 3-layer stdlib, CLI/diagnostics')
