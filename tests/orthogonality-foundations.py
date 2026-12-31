#!/usr/bin/env python3
"""Phase 1 foundations: single-eval struct ==/!= and mixed-sign <, eager #typeof(T)
constant folding (const, [N]T, align, #assert, #asm), and CTFE reflection/u128."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN_DEBUG = str(Path(os.environ.get('DYN_DEBUG', BUILD / 'dyn')).resolve())
DYN_RELEASE = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())

SOURCE = r'''
use "core/mem"
use "core/encoding/json"
use "core/encoding/toml"
use "core/encoding/xml"
use "core/encoding/csv"
use "core/encoding/base64"
use "core/encoding/ini"
use "core/encoding/mdesk"
use "core/image/png"
use "core/compress/gzip"
use "core/compress/deflate"
use "core/parse"
use "core/strings"
use "std/console"

struct CsvRow { a: str, b: i32 }
struct TwoLists { a: [..]i32, b: [..]i32 }
fn inspect_list(xs: *const [..]i32) usize { return xs.len }

struct Inner { a: i32, b: str }
struct Pair { x: i32, y: Inner }
enum Value { Empty, Count(i64), Label(str), PairVal(Pair), Nums([]i32) }
struct EnumState { val: Value, count: i32 }
align(#typeof(u64).alignment) struct AlignedBuf { data: [#typeof(u64).size * 4]u8 }

enum Dir { North, East, South, West }

const PairSize: usize = #typeof(Pair).size
const PairAlign: usize = #typeof(Pair).alignment
const DirCount: usize = #typeof(Dir).variants.len
const FirstOff: u64 = #typeof(Pair).fields[0].value
#assert(#typeof(Pair).size == PairSize)
#assert(#typeof(Pair).alignment == PairAlign)
#assert(#typeof(Pair).fields.len == 2)
#assert(#typeof(Dir).variants.len == 4)
#assert(#typeof(Pair).fields[0].value == 0)
#assert(#typeof(AlignedBuf).alignment >= #typeof(u64).alignment)

fn field_offset<T>(name: str) usize {
  for f in #typeof(T).fields {
    if f.name == name { return #cast(usize, f.value) }
  }
  #panic("unknown field")
}

fn all_variants<E: enum>() []const E {
  const table := (fn() [#typeof(E).variants.len]E {
    out: [#typeof(E).variants.len]E
    #for v, i in #typeof(out[0]).variants {
      out[i] = #variant(v)
    }
    return out
  })()
  return table[..]
}

fn max_u128() u128 { return ~#cast(u128, 0) }
fn min_i128() i128 { return #cast(i128, #cast(u128, 1) << 127) }

const YOff: usize = field_offset<Pair>("y")
const MaxU128: u128 = max_u128()
const MinI128: i128 = min_i128()
#assert(field_offset<Pair>("y") == YOff && YOff > 0)
#assert(Pair{ x: 1, y: Inner{ a: 2, b: "hi" } } == Pair{ x: 1, y: Inner{ a: 2, b: "hi" } })
#assert(Pair{ x: 1, y: Inner{ a: 2, b: "hi" } } != Pair{ x: 1, y: Inner{ a: 2, b: "no" } })

calls: i32 = 0
order: i32 = 0

struct Uuid { bytes: [16]u8 }
struct Doc { title: str, mem: region }

fn make_uuid(tag: i32, b0: u8) Uuid {
  calls += 1
  order = order * 10 + tag
  u: Uuid
  u.bytes[0] = b0
  u.bytes[15] = b0 + 1
  return u
}

fn map_key_count<T>(m: *const T) usize {
  const info := #typeof(T)
  #case info.kind {
    .Map => {
      type K = #type(info.key_id)
      type V = #type(info.element_id)
      #if #typeof(K).size > 0 && #typeof(V).size > 0 {
        sample_k: K
        sample_v: V
        _ = sample_k
        _ = sample_v
        return m.len
      } else {
        return 0
      }
    }
    _ => return 0
  }
}

fn make_pair(tag: i32, x: i32, s: str) Pair {
  calls += 1
  order = order * 10 + tag
  return Pair{ x: x, y: Inner{ a: x * 2, b: s } }
}

fn make_signed(v: i64) i64 {
  calls += 1
  return v
}

fn make_unsigned(v: u64) u64 {
  calls += 1
  return v
}

fn main() {
  buf: [#typeof(Pair).size]u8
  if buf.len != PairSize { #panic("buf len") }
  if !(make_pair(1, 3, "ok") == make_pair(2, 3, "ok")) { #panic("eq failed") }
  if calls != 2 || order != 12 { #panic("struct == eval count/order") }
  if make_pair(3, 3, "a") == make_pair(4, 3, "b") { #panic("ne failed") }
  if calls != 4 || order != 1234 { #panic("struct == eval count/order 2") }
  if !(make_pair(5, 3, "a") != make_pair(6, 3, "b")) { #panic("!= failed") }
  if calls != 6 { #panic("struct != eval count") }

  if !(make_signed(-1) < make_unsigned(0)) { #panic("mixed <") }
  if calls != 8 { #panic("mixed < eval count") }

  dirs := all_variants<Dir>()
  if dirs.len != 4 || dirs[0] != Dir.North || dirs[3] != Dir.West { #panic("all_variants") }
  if MaxU128 != ~#cast(u128, 0) { #panic("u128") }
  if MinI128 >= 0 { #panic("i128") }
  if #typeof(Pair).name != "Pair" { #panic("typeof name") }
  if #typeof(Dir).variants[0].name != "North" { #panic("variant name") }
  region outer {
    cloned_empty: Value
    cloned_label: Value
    cloned_pair: Value
    cloned_nums: Value
    region inner {
      s := mem.clone("hello-enum")
      nums := #alloc_many(i32, 3)
      nums[0] = 10
      nums[1] = 20
      nums[2] = 30
      in outer {
        cloned_empty = mem.clone(Value.Empty)
        cloned_label = mem.clone(Value.Label(s))
        cloned_pair = mem.try_clone(Value.PairVal(Pair{ x: 7, y: Inner{ a: 9, b: s } })) catch { #panic("try_clone") }
        cloned_nums = mem.clone(Value.Nums(nums))
      }
      nums[0] = 999
    }
    case cloned_empty {
      .Empty => {}
      _ => #panic("cloned empty")
    }
    case cloned_label {
      .Label(txt) => if txt != "hello-enum" { #panic("cloned label") }
      _ => #panic("cloned label tag")
    }
    case cloned_pair {
      .PairVal(p) => if p.x != 7 || p.y.a != 9 || p.y.b != "hello-enum" { #panic("cloned pair") }
      _ => #panic("cloned pair tag")
    }
    case cloned_nums {
      .Nums(xs) => if xs.len != 3 || xs[0] != 10 || xs[1] != 20 || xs[2] != 30 { #panic("cloned nums") }
      _ => #panic("cloned nums tag")
    }
  }

  // 1. #set returning *V (including nocopy [..]i32 values) + local type aliases
  region r {
    type Bucket = [..]i32
    groups: map[str]Bucket
    empty: Bucket
    slot := #set(&groups, "a", #take(&empty))
    #push(slot, 10)
    #push(slot, 20)
    got := #get(&groups, "a") catch { #panic("get a") }
    if got.len != 2 || got.*[0] != 10 || got.*[1] != 20 { #panic("set ptr push") }
    if map_key_count(&groups) != 1 { #panic("local alias in generic #case/#if") }

    // Sibling blocks may reuse a local type alias name once the earlier block ends
    {
      type Tmp = i32
      a: Tmp = 7
      if a != 7 { #panic("local alias 1") }
    }
    {
      type Tmp = i64
      b: Tmp = 9
      if b != 9 { #panic("local alias 2") }
    }

    // 2. Fixed-array == / != standalone, nested, and inside structs (single-eval)
    a4: [4]u8 = [1, 2, 3, 4]
    b4: [4]u8 = [1, 2, 3, 4]
    c4: [4]u8 = [1, 2, 3, 5]
    if !(a4 == b4) || a4 != b4 || a4 == c4 || !(a4 != c4) { #panic("array eq") }
    s2a: [2]str = ["hi", "there"]
    s2b: [2]str = ["hi", "there"]
    s2c: [2]str = ["hi", "other"]
    if !(s2a == s2b) || s2a == s2c { #panic("str array eq") }
    calls_before := calls
    if !(make_uuid(1, 42) == make_uuid(2, 42)) { #panic("uuid eq") }
    if calls != calls_before + 2 { #panic("uuid single eval") }
    if make_uuid(3, 42) == make_uuid(4, 43) { #panic("uuid ne") }
    calls = calls_before

    // 3. #remove(&xs, i) -> T for copyable and nocopy region-owning structs
    nums: [..]i32
    #push(&nums, 100)
    #push(&nums, 200)
    #push(&nums, 300)
    mid := #remove(&nums, 1)
    if mid != 200 || nums.len != 2 || nums[0] != 100 || nums[1] != 300 { #panic("remove int") }

    docs: [..]Doc
    d0 := Doc{ mem: region(label: "d0") }
    in d0.mem { d0.title = mem.clone("first") }
    d1 := Doc{ mem: region(label: "d1") }
    in d1.mem { d1.title = mem.clone("second") }
    #push(&docs, #take(&d0))
    #push(&docs, #take(&d1))
    taken := #remove(&docs, 0)
    if taken.title != "first" || docs.len != 1 || docs[0].title != "second" { #panic("remove nocopy") }
    // Discarded #remove on region-owning element still compiles and auto-releases
    #remove(&docs, 0)
    if docs.len != 0 { #panic("remove discard") }

    // 3b. #delete(&m, k) -> V! moving out nocopy region-owning structs + discarded catch {}
    doc_map: map[str]Doc
    m0 := Doc{ mem: region(label: "m0") }
    in m0.mem { m0.title = mem.clone("map-first") }
    m1 := Doc{ mem: region(label: "m1") }
    in m1.mem { m1.title = mem.clone("map-second") }
    #set(&doc_map, "a", #take(&m0))
    #set(&doc_map, "b", #take(&m1))
    moved_doc := #delete(&doc_map, "a") catch { #panic("delete missing a") }
    if moved_doc.title != "map-first" || doc_map.len != 1 { #panic("delete nocopy") }
    // Discarded #delete on region-owning value auto-releases; missing key falls through cleanly
    del_b := true
    _ = #delete(&doc_map, "b") catch { del_b = false }
    del_miss := true
    _ = #delete(&doc_map, "missing") catch { del_miss = false }
    if !del_b || del_miss || doc_map.len != 0 { #panic("delete discard") }
    // Discarded #pop catch {} works without fabricating a fallback value
    _ = #pop(&nums) catch {}
    _ = #pop(&nums) catch {}
    _ = #pop(&nums) catch {}
    if nums.len != 0 { #panic("pop discard") }
  }

  // 4. SIMD #floor/#ceil/#trunc/#round on f32x4/f64x2 and #simd_movemask on u16x8/i16x8
  vf: f32x4 = [-1.7, -1.2, 1.2, 1.7]
  fl4 := #floor(vf)
  ce4 := #ceil(vf)
  tr4 := #trunc(vf)
  rd4 := #round(vf)
  if fl4[0] != -2.0 || fl4[3] != 1.0 { #panic("floor f32x4") }
  if ce4[0] != -1.0 || ce4[2] != 2.0 { #panic("ceil f32x4") }
  if tr4[0] != -1.0 || tr4[3] != 1.0 { #panic("trunc f32x4") }
  if rd4[0] != -2.0 || rd4[1] != -1.0 || rd4[2] != 1.0 || rd4[3] != 2.0 { #panic("round f32x4") }
  vd: f64x2 = [-2.5, 2.5]
  fl2 := #floor(vd)
  ce2 := #ceil(vd)
  tr2 := #trunc(vd)
  rd2 := #round(vd)
  if fl2[0] != -3.0 || fl2[1] != 2.0 { #panic("floor f64x2") }
  if ce2[0] != -2.0 || ce2[1] != 3.0 { #panic("ceil f64x2") }
  if tr2[0] != -2.0 || tr2[1] != 2.0 { #panic("trunc f64x2") }
  if rd2[0] != -3.0 || rd2[1] != 3.0 { #panic("round f64x2") }
  u16m: u16x8 = [0x8000, 0x0001, 0xFFFF, 0x0000, 0x8001, 0x7FFF, 0x0000, 0x8000]
  if #simd(.movemask, u16m) != 0b10010101 { #panic("movemask u16x8") }
  i16m: i16x8 = [-1, 1, -2, 0, 5, -3, 0, -4]
  if #simd(.movemask, i16m) != 0b10100101 { #panic("movemask i16x8") }

  // 5. Enum payload pointer borrow: in-place mutation, sibling field mutation, and post-use overwrite stay valid
  es := EnumState{ val: Value.Count(10), count: 0 }
  case es.val {
    .Count(*p) => {
      es.count += 1
      p.* += 5
      es.val = .Empty
    }
    _ => {}
  }
  if es.count != 1 || es.val != .Empty { #panic("enum payload borrow valid case") }

  // 6. Capped region(limit:) + fixed buffer: json.parse / gzip.decompress / deflate.decompress fail cleanly with TooLarge instead of panicking
  region build_inputs {
    sb := strings.make_builder(8192)
    strings.push(&sb, "[")
    for i in 0..2000 {
      if i > 0 { strings.push(&sb, ",") }
      strings.push(&sb, "1")
    }
    strings.push(&sb, "]")
    big_json := strings.text(&sb)

    // Oversized JSON inside a tight fixed stack buffer returns ParseErr.TooLarge cleanly
    tiny_buf: [2048]u8
    json_too_large := false
    region tiny_json(tiny_buf[..]) {
      _ = json.parse(big_json) catch err {
        if err == .TooLarge(_) { json_too_large = true }
      }
    }
    if !json_too_large { #panic("json.parse should fail TooLarge in tiny buffer") }

    // Oversized JSON borrowed inside tiny buffer also fails TooLarge cleanly
    borrowed_too_large := false
    region tiny_borrowed(tiny_buf[..]) {
      _ = json.parse_borrowed(big_json) catch err {
        if err == .TooLarge(_) { borrowed_too_large = true }
      }
    }
    if !borrowed_too_large { #panic("json.parse_borrowed should fail TooLarge in tiny buffer") }

    // Small valid JSON succeeds inside a small fixed buffer
    small_ok := false
    region small_json(tiny_buf[..]) {
      doc := json.parse(`{"ok":true,"n":42}`) catch { #panic("small json failed") }
      if (json.get<i64>(doc, "n") catch 0) == 42 { small_ok = true }
    }
    if !small_ok { #panic("small json in fixed buffer") }

    // Highly compressible 128 KiB payload ("mini bomb") -> gzip & deflate fail TooLarge inside 16 KiB fixed buffer
    raw_zeros := #alloc_many(u8, 128 * 1024)
    gz := gzip.compress(raw_zeros, 6)
    df := deflate.compress(raw_zeros, 6)

    small_buf: [16 * 1024]u8
    gz_too_large := false
    region tiny_gz(small_buf[..]) {
      _ = gzip.decompress(gz) catch err {
        if err == .TooLarge(_) { gz_too_large = true }
      }
    }
    if !gz_too_large { #panic("gzip.decompress should fail TooLarge in small buffer") }

    df_too_large := false
    region tiny_df(small_buf[..]) {
      _ = deflate.decompress(df) catch err {
        if err == .TooLarge(_) { df_too_large = true }
      }
    }
    if !df_too_large { #panic("deflate.decompress should fail TooLarge in small buffer") }

    // Small valid gzip/deflate succeeds inside a small fixed buffer
    small_gz := gzip.compress(#cast([]const u8, "hello bounded region"), 6)
    gz_ok := false
    region small_gz_reg(small_buf[..]) {
      out := gzip.decompress(small_gz) catch { #panic("small gzip failed") }
      if #cast(str, out.value) == "hello bounded region" { gz_ok = true }
    }
    if !gz_ok { #panic("small gzip in fixed buffer") }

    // Legal for-in mutations: sibling fields, element writes, map value writes, const borrows
    tl: TwoLists
    #push(&tl.a, 10)
    #push(&tl.a, 20)
    for x in tl.a { #push(&tl.b, x + 1) }
    for *x in tl.b { x.* += 1 }
    for x, i in tl.b { tl.b[i] = x * 2 }
    seen_len: usize = 0
    for _ in tl.b { seen_len += inspect_list(&tl.b) }
    if tl.b[0] != 24 || tl.b[1] != 44 || seen_len != 4 { #panic("for-in legal mutations") }

    mp: map[i32]i32
    _ = #set(&mp, 1, 5)
    for _, *v in mp { v.* += 3 }
    if (#get(&mp, 1) catch { #panic("map missing") }).* != 8 { #panic("map value mutation") }

    // Legal if-pattern *p mutation after last use
    ev := Value.Count(5)
    if ev == .Count(*p) {
      p.* += 2
      if p.* != 7 { #panic("if ptr bind") }
      ev = .Empty
    }
    if ev != .Empty { #panic("if ptr bind post-reset") }

    // Hardened untrusted-input decoders fail with TooLarge in tiny fixed buffer
    tiny64: [64]u8
    toml_oom := false
    region r_toml(tiny64[..]) {
      _ = toml.parse("a = \"12345678901234567890\"\nb = \"12345678901234567890\"\n") catch err {
        if err == .TooLarge(_) { toml_oom = true }
      }
    }
    if !toml_oom { #panic("toml.parse should fail TooLarge") }

    xml_oom := false
    region r_xml(tiny64[..]) {
      _ = xml.parse("<root><a/><b/><c/></root>") catch err {
        if err == .TooLarge(_) { xml_oom = true }
      }
    }
    if !xml_oom { #panic("xml.parse should fail TooLarge") }

    csv_oom := false
    region r_csv(tiny64[..]) {
      _ = csv.unmarshal_rows<CsvRow>("a,b\nhello_world_long_string,1\nsecond_row,2\n") catch err {
        if err == .TooLarge(_) { csv_oom = true }
      }
    }
    if !csv_oom { #panic("csv.unmarshal_rows should fail TooLarge") }

    b64_in := base64.encode(raw_zeros[..256])
    b64_oom := false
    region r_b64(tiny64[..]) {
      _ = base64.decode(b64_in) catch err {
        if err == .TooLarge(_) { b64_oom = true }
      }
    }
    if !b64_oom { #panic("base64.decode should fail TooLarge") }

    ini_oom := false
    region r_ini(tiny64[..]) {
      _ = ini.parse("a=1\nb=2\nc=3\nd=4\n") catch err {
        if err == .TooLarge(_) { ini_oom = true }
      }
    }
    if !ini_oom { #panic("ini.parse should fail TooLarge") }

    mdesk_oom := false
    region r_mdesk(tiny64[..]) {
      _ = mdesk.parse("a b c d e f g") catch err {
        if err == .TooLarge(_) { mdesk_oom = true }
      }
    }
    if !mdesk_oom { #panic("mdesk.parse should fail TooLarge") }

    png_pixels := #alloc_many(u8, 64 * 64 * 4)
    png_bytes := png.encode(png_pixels, 64, 64, 4) catch { #panic("png.encode") }
    png_oom := false
    region r_png(tiny64[..]) {
      _ = png.decode(png_bytes) catch err {
        if err == .TooLarge(_) { png_oom = true }
      }
    }
    if !png_oom { #panic("png.decode should fail TooLarge") }
  }

  console.println("ok:{},{},{}", calls, dirs.len, YOff)
}
'''

NEG_CASES = [
    (
        'cstr-struct-eq',
        'struct Bad { p: cstr }\nfn main() {\n  a: Bad\n  b: Bad\n  _ = a == b\n}\n',
        'not comparable with ==',
    ),
    (
        'set-borrow-invalidated',
        'fn main() {\n  region {\n    m: map[str]i32\n    p := #set(&m, "a", 1)\n    #set(&m, "b", 2)\n    p.* = 3\n  }\n}\n',
        'invalidated',
    ),
    (
        'local-alias-shadow-local',
        'fn main() {\n  x := 1\n  type x = i32\n  _ = x\n}\n',
        'shadow',
    ),
    (
        'local-local-shadow-alias',
        'fn main() {\n  type Local = i32\n  Local := 1\n  _ = Local\n}\n',
        'shadow',
    ),
    (
        'discard-catch-fallback-rejected',
        'fn f() i32! { return 1 }\nfn main() {\n  _ = f() catch 0\n}\n',
        'discarded fallible call cannot use a value fallback',
    ),
    (
        'value-catch-fallthrough-still-rejected',
        'fn f() i32! { return 1 }\nfn main() {\n  x := f() catch {}\n  _ = x\n}\n',
        'must exit',
    ),
    (
        'enum-payload-ptr-overwrite-local',
        'enum N { A, B(i32) }\nfn main() {\n  x := N.B(1)\n  case x {\n    .B(*p) => {\n      x = .A\n      p.* = 2\n    }\n    _ => {}\n  }\n}\n',
        'borrowed reference cannot be used after its enum was modified',
    ),
    (
        'enum-payload-ptr-overwrite-field',
        'enum N { A, B(i32) }\nstruct S { n: N }\nfn main() {\n  s := S{ n: N.B(1) }\n  case s.n {\n    .B(*p) => {\n      s.n = .A\n      p.* = 2\n    }\n    _ => {}\n  }\n}\n',
        'borrowed reference cannot be used after its enum was modified',
    ),
    (
        'enum-payload-ptr-mut-call',
        'enum N { A, B(i32) }\nfn reset(n: *N) { n.* = .A }\nfn main() {\n  x := N.B(1)\n  case x {\n    .B(*p) => {\n      reset(&x)\n      p.* = 2\n    }\n    _ => {}\n  }\n}\n',
        'borrowed reference cannot be used after its enum was modified',
    ),
    (
        'enum-payload-ptr-transitive-alias',
        'enum N { A, B(i32) }\nfn main() {\n  x := N.B(1)\n  case x {\n    .B(*p) => {\n      q := p\n      x = .A\n      q.* = 2\n    }\n    _ => {}\n  }\n}\n',
        'borrowed reference cannot be used after its enum was modified',
    ),
    (
        'any-escape-return-struct',
        'struct W { v: any }\nfn bad() W {\n  return W{ v: 42 }\n}\nfn main() { _ = bad() }\n',
        'returns the address of function-local storage',
    ),
    (
        'any-escape-return-local-in-struct',
        'struct W { v: any }\nfn bad() W {\n  a: any = 42\n  return W{ v: a }\n}\nfn main() { _ = bad() }\n',
        'returns the address of function-local storage',
    ),
    (
        'any-escape-global-struct',
        'struct W { v: any }\ng: W\nfn main() {\n  g = W{ v: 42 }\n}\n',
        'stores the address of function-local storage in a global',
    ),
    (
        'any-escape-global-field',
        'struct W { v: any }\ng: W\nfn main() {\n  g.v = 42\n}\n',
        'stores the address of function-local storage in a global',
    ),
    (
        'any-escape-push-param',
        'fn bad(out: *[..]any) in region {\n  #push(out, 42)\n}\nfn main() {\n  region {\n    xs: [..]any\n    bad(&xs)\n  }\n}\n',
        '#push value references function-local storage',
    ),
    (
        'any-escape-set-param',
        'fn bad(m: *map[i32]any) in region {\n  #set(m, 1, 42)\n}\nfn main() {\n  region {\n    m: map[i32]any\n    bad(&m)\n  }\n}\n',
        '#set entry references function-local storage',
    ),
    (
        'iter-dyn-array-push',
        'fn main() {\n  region {\n    xs: [..]i32\n    #push(&xs, 1)\n    for x in xs { #push(&xs, x) }\n  }\n}\n',
        'cannot modify a dynamic array while iterating over it',
    ),
    (
        'iter-dyn-array-remove',
        'fn main() {\n  region {\n    xs: [..]i32\n    #push(&xs, 1)\n    for *x in xs {\n      _ = #remove(&xs, 0)\n      _ = x\n    }\n  }\n}\n',
        'cannot modify a dynamic array while iterating over it',
    ),
    (
        'iter-dyn-array-slice-clear',
        'fn main() {\n  region {\n    xs: [..]i32\n    #push(&xs, 1)\n    for _ in xs[..] { #clear(&xs) }\n  }\n}\n',
        'cannot modify a dynamic array while iterating over it',
    ),
    (
        'iter-dyn-array-swap-remove',
        'use "core/slice"\nfn main() {\n  region {\n    xs: [..]i32\n    #push(&xs, 1)\n    for _ in xs { _ = slice.swap_remove(&xs, 0) }\n  }\n}\n',
        'cannot modify a dynamic array while iterating over it',
    ),
    (
        'iter-dyn-array-field-parent-call',
        'struct S { items: [..]i32 }\nfn reset(s: *S) { #clear(&s.items) }\nfn main() {\n  region {\n    s: S\n    #push(&s.items, 1)\n    for _ in s.items { reset(&s) }\n  }\n}\n',
        'cannot modify a dynamic array while iterating over it',
    ),
    (
        'iter-dyn-array-take',
        'fn main() {\n  region {\n    xs: [..]i32\n    #push(&xs, 1)\n    for _ in xs { _ = #take(&xs) }\n  }\n}\n',
        'cannot modify a dynamic array while iterating over it',
    ),
    (
        'iter-map-set',
        'fn main() {\n  region {\n    m: map[i32]i32\n    _ = #set(&m, 1, 2)\n    for k, _ in m { _ = #set(&m, k + 1, 3) }\n  }\n}\n',
        'cannot modify a map while iterating over it',
    ),
    (
        'iter-map-delete',
        'fn main() {\n  region {\n    m: map[i32]i32\n    _ = #set(&m, 1, 2)\n    for k, *v in m {\n      _ = #delete(&m, k) catch {}\n      _ = v\n    }\n  }\n}\n',
        'cannot modify a map while iterating over it',
    ),
    (
        'if-enum-ptr-borrow-eq',
        'enum N { A, B(i32) }\nfn main() {\n  x := N.B(1)\n  if x == .B(*p) {\n    x = .A\n    p.* = 2\n  }\n}\n',
        'borrowed reference cannot be used after its enum was modified',
    ),
    (
        'if-enum-ptr-borrow-ne-guard',
        'enum N { A, B(i32) }\nfn main() {\n  x := N.B(1)\n  if x != .B(*p) { return }\n  x = .A\n  p.* = 2\n}\n',
        'borrowed reference cannot be used after its enum was modified',
    ),
    (
        'enum-ptr-borrow-take',
        'enum N { A, B(i32) }\nfn main() {\n  x := N.B(1)\n  if x == .B(*p) {\n    _ = #take(&x)\n    p.* = 2\n  }\n}\n',
        'borrowed reference cannot be used after its enum was modified',
    ),
]

with tempfile.TemporaryDirectory(prefix='dyn-ortho-') as td:
    d = Path(td)
    (d / 'main.dyn').write_text(SOURCE)
    env = dict(os.environ, DYN_SDK=str(ROOT))
    for label, comp, extra in [('debug', DYN_DEBUG, []), ('release', DYN_RELEASE, ['--release'])]:
        out = d / f'prog_{label}'
        res = subprocess.run([comp, 'build', str(d), '--no-cache', '--quiet', '--output', str(out)] + extra,
                             env=env, capture_output=True, text=True, timeout=60)
        assert res.returncode == 0, f'{label} compile failed:\n{res.stdout}\n{res.stderr}'
        run = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, f'{label} run failed:\n{run.stdout}\n{run.stderr}'
        assert run.stdout.strip() == 'ok:8,4,8', f'{label} unexpected stdout: {run.stdout!r}'

    for name, src, needle in NEG_CASES:
        nd = d / name
        nd.mkdir()
        (nd / 'main.dyn').write_text(src)
        res = subprocess.run([DYN_RELEASE, 'check', str(nd), '--no-cache'],
                             env=env, capture_output=True, text=True, timeout=60)
        combined = res.stdout + res.stderr
        assert res.returncode != 0, f'negative case {name} unexpectedly succeeded'
        assert needle in combined, f'negative case {name} missing {needle!r} in:\n{combined}'

print('PASS orthogonality foundations: single-eval ==/<, eager #typeof folding, CTFE reflection/128-bit')
