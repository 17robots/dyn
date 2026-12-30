#!/usr/bin/env python3
"""End-to-end compile & run tests (debug + release + embedded target checks)
for comptime #for/#meta codecs across all 7 core/encoding/ formats:
cbor, msgpack, toml, csv, protobuf, binary, xml.
"""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT.parent / 'build/dyn-release'))
if not pathlib.Path(DYN).exists():
    DYN = str(ROOT / 'build/dyn-release')
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

CORE_TEST_SRC = r'''
use "core/bytes"
use "core/fmt"
use "core/io"
use "core/math"
use "core/panic"
use "core/strings"
use cbor "core/encoding/cbor"
use msgpack "core/encoding/msgpack"
use toml "core/encoding/toml"
use csv "core/encoding/csv"
use protobuf "core/encoding/protobuf"
use binary "core/encoding/binary"
use xml "core/encoding/xml"

// ---- Shared test types ----

enum Level {
  Low,
  Medium,
  High,
}

enum Event {
  Ping,
  Score(i32),
  Message(str),
}

// ---- 1. CBOR types ----

struct CborMeta {
  key: str,
  val: i32,
}

struct CborRecord {
  id: i64 #meta(cbor.Name{ text: "rec_id" }),
  neg_min: i64,
  uval: u64,
  ratio: f64,
  half: f32,
  flag: bool,
  title: str,
  raw: []const u8,
  skip_me: i32 #meta(cbor.Skip),
  opt_note: str #meta(cbor.OmitEmpty),
  opt_count: i32 #meta(cbor.OmitEmpty),
  fixed: [3]i16,
  items: []const CborMeta,
  level: Level,
  ev: Event,
  ptr_str: *const str,
}

fn test_cbor() {
  region {
    note: str = "pointer-text"
    items: [_]CborMeta = [
      CborMeta{ key: "a", val: 1 },
      CborMeta{ key: "b", val: -2 },
    ]
    raw_bytes: [4]u8 = [0xde, 0xad, 0xbe, 0xef]
    rec := CborRecord{
      id: -42,
      neg_min: math.min_value<i64>(),
      uval: 0x123456789abcdef0,
      ratio: 3.14159265358979,
      half: 1.5,
      flag: true,
      title: "hello CBOR",
      raw: raw_bytes[..],
      skip_me: 999,
      opt_note: "",
      opt_count: 0,
      fixed: [-10, 0, 32000],
      items: items[..],
      level: .High,
      ev: .Score(77),
      ptr_str: &note,
    }
    encoded := cbor.marshal(rec) catch { #panic("cbor marshal") }
    back := cbor.unmarshal<CborRecord>(encoded) catch { #panic("cbor unmarshal") }
    panic.assert(back.id == -42, "cbor id")
    panic.assert(back.neg_min == math.min_value<i64>(), "cbor min i64")
    panic.assert(back.uval == 0x123456789abcdef0, "cbor u64")
    panic.assert(back.ratio == 3.14159265358979, "cbor f64")
    panic.assert(back.half == 1.5, "cbor f32")
    panic.assert(back.flag == true, "cbor bool")
    panic.assert(back.title == "hello CBOR", "cbor str")
    panic.assert(bytes.equal(back.raw, raw_bytes[..]), "cbor bytes")
    panic.assert(back.skip_me == 0, "cbor skip")
    panic.assert(back.opt_note == "", "cbor omit empty str")
    panic.assert(back.opt_count == 0, "cbor omit empty int")
    panic.assert(back.fixed[0] == -10 && back.fixed[1] == 0 && back.fixed[2] == 32000, "cbor fixed")
    panic.assert(back.items.len == 2 && back.items[1].key == "b" && back.items[1].val == -2, "cbor items")
    panic.assert(back.level == .High, "cbor unit enum")
    ok_ev := false
    case back.ev {
      .Score(n) => { ok_ev = n == 77 }
      _ => {}
    }
    panic.assert(ok_ev, "cbor payload enum Score")
    panic.assert(back.ptr_str != nil && back.ptr_str.* == "pointer-text", "cbor ptr")

    // Unit variant of payload enum + nil pointer + non-empty OmitEmpty
    rec2 := CborRecord{
      id: 1,
      title: "second",
      opt_note: "present",
      opt_count: 5,
      ev: .Ping,
      ptr_str: nil,
    }
    enc2 := cbor.marshal(rec2) catch { #panic("cbor marshal 2") }
    back2 := cbor.unmarshal<CborRecord>(enc2) catch { #panic("cbor unmarshal 2") }
    panic.assert(back2.opt_note == "present" && back2.opt_count == 5, "cbor omit present")
    panic.assert(back2.ptr_str == nil, "cbor nil ptr")
    ok_ping := false
    case back2.ev {
      .Ping => { ok_ping = true }
      _ => {}
    }
    panic.assert(ok_ping, "cbor Ping")

    // Unknown map key skipped cleanly
    toks: [_]cbor.Token = [
      cbor.Token{ kind: .Map, value: 3 },
      cbor.Token{ kind: .Text, bytes: "unknown_nested" },
      cbor.Token{ kind: .Array, value: 2 },
      cbor.Token{ kind: .Unsigned, value: 1 },
      cbor.Token{ kind: .Text, bytes: "ignored" },
      cbor.Token{ kind: .Text, bytes: "rec_id" },
      cbor.Token{ kind: .Unsigned, value: 123 },
      cbor.Token{ kind: .Text, bytes: "title" },
      cbor.Token{ kind: .Text, bytes: "ok" },
    ]
    raw_extra := cbor.encode(toks[..]) catch { #panic("cbor encode extra") }
    back3 := cbor.unmarshal<CborRecord>(raw_extra) catch { #panic("cbor unmarshal extra") }
    panic.assert(back3.id == 123 && back3.title == "ok" && back3.flag == false, "cbor unknown skip")
  }
}

// ---- 2. MessagePack types ----

struct MpItem {
  tag: str,
  weight: u16,
}

struct MpRecord {
  id: i64 #meta(msgpack.Name{ text: "item_id" }),
  small_neg: i8,
  med_neg: i32,
  big_u: u64,
  pi: f64,
  f: f32,
  ok: bool,
  name: str,
  blob: []const u8,
  ignored: i32 #meta(msgpack.Skip),
  alias: str #meta(msgpack.OmitEmpty),
  nums: [3]u32,
  items: []const MpItem,
  level: Level,
  ev: Event,
}

fn test_msgpack() {
  region {
    items: [_]MpItem = [
      MpItem{ tag: "x", weight: 10 },
      MpItem{ tag: "y", weight: 20 },
    ]
    blob: [3]u8 = [0x01, 0x02, 0xff]
    rec := MpRecord{
      id: -9876543210,
      small_neg: -7,
      med_neg: -50000,
      big_u: 0xfedcba9876543210,
      pi: 3.14159,
      f: -2.25,
      ok: true,
      name: "msgpack-test",
      blob: blob[..],
      ignored: 777,
      alias: "",
      nums: [100, 200, 300],
      items: items[..],
      level: .Medium,
      ev: .Message("hi mp"),
    }
    encoded := msgpack.marshal(rec) catch { #panic("mp marshal") }
    back := msgpack.unmarshal<MpRecord>(encoded) catch { #panic("mp unmarshal") }
    panic.assert(back.id == -9876543210, "mp id")
    panic.assert(back.small_neg == -7, "mp i8")
    panic.assert(back.med_neg == -50000, "mp i32")
    panic.assert(back.big_u == 0xfedcba9876543210, "mp u64")
    panic.assert(back.pi == 3.14159, "mp f64")
    panic.assert(back.f == -2.25, "mp f32")
    panic.assert(back.ok == true, "mp bool")
    panic.assert(back.name == "msgpack-test", "mp str")
    panic.assert(bytes.equal(back.blob, blob[..]), "mp bin")
    panic.assert(back.ignored == 0, "mp skip")
    panic.assert(back.alias == "", "mp omit empty")
    panic.assert(back.nums[0] == 100 && back.nums[2] == 300, "mp fixed")
    panic.assert(back.items.len == 2 && back.items[0].tag == "x" && back.items[1].weight == 20, "mp items")
    panic.assert(back.level == .Medium, "mp unit enum")
    ok_msg := false
    case back.ev {
      .Message(s) => { ok_msg = s == "hi mp" }
      _ => {}
    }
    panic.assert(ok_msg, "mp payload enum Message")

    // Unknown map key skipped cleanly
    toks: [_]msgpack.Token = [
      msgpack.Token{ kind: .Map, value: 2 },
      msgpack.Token{ kind: .Text, bytes: "extra" },
      msgpack.Token{ kind: .Map, value: 1 },
      msgpack.Token{ kind: .Text, bytes: "k" },
      msgpack.Token{ kind: .Signed, integer: -1 },
      msgpack.Token{ kind: .Text, bytes: "item_id" },
      msgpack.Token{ kind: .Unsigned, value: 55 },
    ]
    raw_extra := msgpack.encode(toks[..]) catch { #panic("mp encode extra") }
    back2 := msgpack.unmarshal<MpRecord>(raw_extra) catch { #panic("mp unmarshal extra") }
    panic.assert(back2.id == 55 && back2.ok == false, "mp unknown skip")
  }
}

// ---- 3. TOML types ----

struct TomlServer {
  host: str,
  port: u16,
  tls: bool,
}

struct TomlEndpoint {
  name: str,
  weight: i32,
}

struct TomlConfig {
  title: str #meta(toml.Name{ text: "app-title" }),
  version: i32,
  ratio: f64,
  enabled: bool,
  level: Level,
  secret: i32 #meta(toml.Skip),
  optional_tag: str #meta(toml.OmitEmpty),
  ports: [3]u16,
  tags: []const str,
  server: TomlServer,
  endpoints: []const TomlEndpoint,
}

fn test_toml() {
  region {
    tags: [_]str = ["alpha", "beta"]
    eps: [_]TomlEndpoint = [
      TomlEndpoint{ name: "primary", weight: 10 },
      TomlEndpoint{ name: "backup", weight: 2 },
    ]
    cfg := TomlConfig{
      title: "Dyn Service",
      version: 3,
      ratio: 2.0,
      enabled: true,
      level: .High,
      secret: 42,
      optional_tag: "",
      ports: [80, 443, 8080],
      tags: tags[..],
      server: TomlServer{ host: "127.0.0.1", port: 9000, tls: false },
      endpoints: eps[..],
    }
    text := toml.marshal(cfg) catch { #panic("toml marshal") }
    panic.assert(!strings.contains(text, "secret"), "toml skip omitted")
    panic.assert(!strings.contains(text, "optional_tag"), "toml omit empty")
    panic.assert(strings.contains(text, "[server]"), "toml section header")

    back := toml.unmarshal_strict<TomlConfig>(text) catch { #panic("toml unmarshal_strict") }
    panic.assert(back.title == "Dyn Service", "toml title")
    panic.assert(back.version == 3, "toml version")
    panic.assert(back.ratio == 2.0, "toml float 2.0")
    panic.assert(back.enabled == true, "toml bool")
    panic.assert(back.level == .High, "toml enum")
    panic.assert(back.secret == 0, "toml skip zero")
    panic.assert(back.ports[0] == 80 && back.ports[2] == 8080, "toml fixed array")
    panic.assert(back.tags.len == 2 && back.tags[1] == "beta", "toml slice")
    panic.assert(back.server.host == "127.0.0.1" && back.server.port == 9000 && !back.server.tls, "toml nested struct")
    panic.assert(back.endpoints.len == 2 && back.endpoints[1].name == "backup", "toml struct slice")

    // Parse handwritten TOML with [[endpoints]], hex/underscores, and unknown key
    handwritten := `
app-title = "Handwritten"
version = 1_000
ratio = 1.25
level = "Low"
extra_unknown = "ignored in non-strict"

[server]
host = "localhost"
port = 0x1f90

[[endpoints]]
name = "e1"
weight = 5
`
    loose := toml.unmarshal<TomlConfig>(handwritten) catch { #panic("toml loose") }
    panic.assert(loose.title == "Handwritten" && loose.version == 1000 && loose.server.port == 8080, "toml handwritten")
    panic.assert(loose.endpoints.len == 1 && loose.endpoints[0].name == "e1", "toml table array")

    // Strict mode MUST reject unknown keys (top-level and nested)
    strict_failed := false
    for {
      _ = toml.unmarshal_strict<TomlConfig>(handwritten) catch {
        strict_failed = true
        break
      }
      break
    }
    panic.assert(strict_failed, "toml strict top-level unknown")

    nested_bad := `
app-title = "X"
[server]
host = "h"
bogus = 1
`
    root_bad := toml.parse(#cast([]const u8, nested_bad)) catch { #panic("toml parse nested_bad") }
    nested_strict_failed := false
    for {
      _ = toml.decode_strict<TomlConfig>(root_bad) catch {
        nested_strict_failed = true
        break
      }
      break
    }
    panic.assert(nested_strict_failed, "toml decode_strict nested unknown")
  }
}

// ---- 4. CSV types ----

struct CsvUser {
  id: i64 #meta(csv.Col{ name: "user_id" }),
  name: str,
  score: f64,
  active: bool,
  level: Level,
  internal: i32 #meta(csv.Skip),
}

fn test_csv() {
  region {
    rows: [_]CsvUser = [
      CsvUser{ id: 1, name: "Ada, Lovelace", score: 99.5, active: true, level: .High, internal: 11 },
      CsvUser{ id: 2, name: "Grace \"Hopper\"", score: 100.0, active: false, level: .Medium, internal: 22 },
    ]
    text := csv.marshal_rows<CsvUser>(rows[..]) catch { #panic("csv marshal_rows") }
    panic.assert(strings.starts_with(text, "user_id,name,score,active,level\r\n"), "csv header")
    panic.assert(!strings.contains(text, "internal"), "csv skip")

    // Also test streaming write_header + write_row directly
    b := strings.make_builder(64)
    w := csv.writer(strings.writer(&b))
    csv.write_header<CsvUser>(&w) catch { #panic("csv write_header") }
    csv.write_row(&w, rows[0]) catch { #panic("csv write_row 0") }
    csv.write_row(&w, rows[1]) catch { #panic("csv write_row 1") }
    panic.assert(strings.text(&b) == text, "csv write_header/row matches marshal_rows")

    back := csv.unmarshal_rows<CsvUser>(text) catch { #panic("csv unmarshal_rows") }
    panic.assert(back.len == 2, "csv row count")
    panic.assert(back[0].id == 1 && back[0].name == "Ada, Lovelace" && back[0].score == 99.5 && back[0].active && back[0].level == .High && back[0].internal == 0, "csv row 0")
    panic.assert(back[1].id == 2 && back[1].name == "Grace \"Hopper\"" && back[1].score == 100.0 && !back[1].active && back[1].level == .Medium, "csv row 1")

    // Reordered columns + unknown column + omitted column (stays zero active=false)
    reordered := "level,extra_col,name,user_id,score\nLow,ignored,\"Line1\nLine2\",42,12.5\n"
    back2 := csv.unmarshal_rows<CsvUser>(reordered) catch { #panic("csv reordered") }
    panic.assert(back2.len == 1, "csv reordered len")
    panic.assert(back2[0].id == 42 && back2[0].name == "Line1\nLine2" && back2[0].score == 12.5 && back2[0].active == false && back2[0].level == .Low, "csv reordered values")
  }
}

// ---- 5. Protobuf types ----

struct ProtoSub {
  label: str,
  count: u32,
}

struct ProtoMsg {
  id: u64 #meta(protobuf.Tag{ number: 1 }),
  delta: i64 #meta(protobuf.Tag{ number: 2 }, protobuf.ZigZag),
  magic: u32 #meta(protobuf.Tag{ number: 3 }, protobuf.Fixed),
  ts: i64 #meta(protobuf.Tag{ number: 4 }, protobuf.Fixed),
  temp: f32 #meta(protobuf.Tag{ number: 5 }),
  precise: f64 #meta(protobuf.Tag{ number: 6 }),
  ok: bool #meta(protobuf.Tag{ number: 7 }),
  name: str #meta(protobuf.Tag{ number: 8 }),
  payload: []const u8 #meta(protobuf.Tag{ number: 9 }),
  sub: ProtoSub #meta(protobuf.Tag{ number: 10 }),
  nums: []const i32 #meta(protobuf.Tag{ number: 11 }, protobuf.ZigZag),
  subs: []const ProtoSub #meta(protobuf.Tag{ number: 12 }),
  level: Level #meta(protobuf.Tag{ number: 13 }),
  cached: i32 #meta(protobuf.Skip),
}

// Also test 1-based field index fallback (no Tag meta)
struct ProtoAuto {
  first: str,
  second: i32,
  third: bool,
}

fn test_protobuf() {
  region {
    nums: [_]i32 = [-100, 0, 50, -1]
    subs: [_]ProtoSub = [
      ProtoSub{ label: "s1", count: 1 },
      ProtoSub{ label: "s2", count: 2 },
    ]
    raw_payload: [3]u8 = [0xaa, 0xbb, 0xcc]
    msg := ProtoMsg{
      id: 9999999999,
      delta: -123456,
      magic: 0x12345678,
      ts: -999999999999,
      temp: 36.5,
      precise: -123.456789,
      ok: true,
      name: "proto-v3",
      payload: raw_payload[..],
      sub: ProtoSub{ label: "nested", count: 7 },
      nums: nums[..],
      subs: subs[..],
      level: .High,
      cached: 555,
    }
    wire := protobuf.marshal(msg) catch { #panic("proto marshal") }
    back := protobuf.unmarshal<ProtoMsg>(wire) catch { #panic("proto unmarshal") }
    panic.assert(back.id == 9999999999, "proto id")
    panic.assert(back.delta == -123456, "proto zigzag delta")
    panic.assert(back.magic == 0x12345678, "proto fixed32")
    panic.assert(back.ts == -999999999999, "proto fixed64")
    panic.assert(back.temp == 36.5, "proto f32")
    panic.assert(back.precise == -123.456789, "proto f64")
    panic.assert(back.ok == true, "proto bool")
    panic.assert(back.name == "proto-v3", "proto str")
    panic.assert(bytes.equal(back.payload, raw_payload[..]), "proto bytes")
    panic.assert(back.sub.label == "nested" && back.sub.count == 7, "proto sub")
    panic.assert(back.nums.len == 4 && back.nums[0] == -100 && back.nums[3] == -1, "proto repeated zigzag")
    panic.assert(back.subs.len == 2 && back.subs[1].label == "s2" && back.subs[1].count == 2, "proto repeated structs")
    panic.assert(back.level == .High, "proto enum")
    panic.assert(back.cached == 0, "proto skip")

    // Verify unknown fields (including unknown group!) are cleanly skipped
    extra_fields: [_]protobuf.Field = [
      protobuf.Field{ number: 99, wire: .Varint, value: 12345 },
      protobuf.Field{ number: 100, wire: .Bytes, bytes: "unknown-bytes" },
      protobuf.Field{ number: 101, wire: .StartGroup },
      protobuf.Field{ number: 1, wire: .Varint, value: 77777 },
      protobuf.Field{ number: 101, wire: .EndGroup },
    ]
    unknown_wire := protobuf.encode(extra_fields[..]) catch { #panic("proto encode unknown") }
    combined := #alloc_many(u8, wire.len + unknown_wire.len)
    for i in 0..wire.len { combined[i] = wire[i] }
    for i in 0..unknown_wire.len { combined[wire.len + i] = unknown_wire[i] }
    back_u := protobuf.unmarshal<ProtoMsg>(combined) catch { #panic("proto unmarshal unknown") }
    panic.assert(back_u.id == 9999999999 && back_u.name == "proto-v3", "proto unknown group did not overwrite field 1")

    // Verify 1-based field index fallback
    auto_v := ProtoAuto{ first: "auto", second: -9, third: true }
    auto_wire := protobuf.marshal(auto_v) catch { #panic("proto auto marshal") }
    auto_back := protobuf.unmarshal<ProtoAuto>(auto_wire) catch { #panic("proto auto unmarshal") }
    panic.assert(auto_back.first == "auto" && auto_back.second == -9 && auto_back.third, "proto auto fallback")

    // Verify packed repeated zigzag field on decode
    packed_buf := strings.make_builder(16)
    vbuf: [10]u8
    strings.push_bytes(&packed_buf, binary.uleb128_encode(vbuf[..], protobuf.zigzag(-5)))
    strings.push_bytes(&packed_buf, binary.uleb128_encode(vbuf[..], protobuf.zigzag(12)))
    packed_fields: [_]protobuf.Field = [
      protobuf.Field{ number: 11, wire: .Bytes, bytes: strings.bytes(&packed_buf) },
    ]
    packed_wire := protobuf.encode(packed_fields[..]) catch { #panic("proto packed encode") }
    packed_back := protobuf.unmarshal<ProtoMsg>(packed_wire) catch { #panic("proto packed unmarshal") }
    panic.assert(packed_back.nums.len == 2 && packed_back.nums[0] == -5 && packed_back.nums[1] == 12, "proto packed decode")
  }
}

// ---- 6. Binary types ----

struct BinInner {
  x: i16,
  y: i16,
}

struct BinPacket {
  magic: u32 #meta(binary.BigEndian),
  version: u8,
  flags: u16 #meta(binary.LittleEndian),
  offset: i32,
  timestamp: i64,
  scale: f32,
  precise: f64,
  active: bool,
  level: Level,
  inner: BinInner,
  coords: [2]u16,
  scratch: i64 #meta(binary.Skip),
}

fn test_binary() {
  region {
    // Test load/store helpers for signed & float
    buf: [8]u8
    binary.store_i16_le(buf[..2], -12345)
    panic.assert(binary.load_i16_le(buf[..2]) == -12345, "i16 le")
    binary.store_i16_be(buf[..2], -12345)
    panic.assert(binary.load_i16_be(buf[..2]) == -12345, "i16 be")
    binary.store_i32_le(buf[..4], -123456789)
    panic.assert(binary.load_i32_le(buf[..4]) == -123456789, "i32 le")
    binary.store_i32_be(buf[..4], -123456789)
    panic.assert(binary.load_i32_be(buf[..4]) == -123456789, "i32 be")
    binary.store_i64_le(buf[..], -123456789012345)
    panic.assert(binary.load_i64_le(buf[..]) == -123456789012345, "i64 le")
    binary.store_i64_be(buf[..], -123456789012345)
    panic.assert(binary.load_i64_be(buf[..]) == -123456789012345, "i64 be")
    binary.store_f32_le(buf[..4], -12.5)
    panic.assert(binary.load_f32_le(buf[..4]) == -12.5, "f32 le")
    binary.store_f32_be(buf[..4], -12.5)
    panic.assert(binary.load_f32_be(buf[..4]) == -12.5, "f32 be")
    binary.store_f64_le(buf[..], 98765.4321)
    panic.assert(binary.load_f64_le(buf[..]) == 98765.4321, "f64 le")
    binary.store_f64_be(buf[..], 98765.4321)
    panic.assert(binary.load_f64_be(buf[..]) == 98765.4321, "f64 be")

    // Test SLEB128 edge cases
    sleb_vals: [_]i64 = [0, 1, -1, 63, 64, -64, -65, 123456, -123456, math.max_value<i64>(), math.min_value<i64>()]
    sbuf: [16]u8
    for v in sleb_vals {
      enc := binary.sleb128_encode(sbuf[..], v)
      panic.assert(enc.len == binary.sleb128_len(v), "sleb len")
      dec := binary.sleb128_decode(enc) catch { #panic("sleb decode") }
      panic.assert(dec.value == v && dec.consumed == enc.len, "sleb roundtrip")
    }

    // Test pack_le / unpack_le & mixed endianness tags
    pkt := BinPacket{
      magic: 0x01020304,
      version: 7,
      flags: 0xabcd,
      offset: -999,
      timestamp: -1234567890123,
      scale: 2.5,
      precise: -0.125,
      active: true,
      level: .High,
      inner: BinInner{ x: -10, y: 20 },
      coords: [1000, 2000],
      scratch: 999999,
    }
    le_bytes := binary.pack_le(pkt) catch { #panic("pack_le") }
    // Verify magic is BigEndian [0x01, 0x02, 0x03, 0x04] and flags is LittleEndian [0xcd, 0xab]
    panic.assert(le_bytes[0] == 0x01 && le_bytes[1] == 0x02 && le_bytes[2] == 0x03 && le_bytes[3] == 0x04, "magic BE")
    panic.assert(le_bytes[4] == 7, "version")
    panic.assert(le_bytes[5] == 0xcd && le_bytes[6] == 0xab, "flags LE")

    back_le := binary.unpack_le<BinPacket>(le_bytes) catch { #panic("unpack_le") }
    panic.assert(back_le.magic == 0x01020304 && back_le.version == 7 && back_le.flags == 0xabcd, "unpack_le header")
    panic.assert(back_le.offset == -999 && back_le.timestamp == -1234567890123, "unpack_le ints")
    panic.assert(back_le.scale == 2.5 && back_le.precise == -0.125 && back_le.active, "unpack_le floats/bool")
    panic.assert(back_le.level == .High && back_le.inner.x == -10 && back_le.inner.y == 20, "unpack_le enum/inner")
    panic.assert(back_le.coords[0] == 1000 && back_le.coords[1] == 2000 && back_le.scratch == 0, "unpack_le array/skip")

    // Test pack_be / unpack_be (flags still LittleEndian!)
    be_bytes := binary.pack_be(pkt) catch { #panic("pack_be") }
    panic.assert(be_bytes[5] == 0xcd && be_bytes[6] == 0xab, "flags still LE in pack_be")
    back_be := binary.unpack_be<BinPacket>(be_bytes) catch { #panic("unpack_be") }
    panic.assert(back_be.offset == -999 && back_be.coords[1] == 2000 && back_be.precise == -0.125, "unpack_be")

    // Test Cursor sequential reads + EOF failure
    c := binary.cursor(le_bytes)
    panic.assert(binary.remaining(&c) == le_bytes.len, "cursor remaining")
    m := binary.read_u32_be(&c) catch { #panic("cursor u32 be") }
    v := binary.read_u8(&c) catch { #panic("cursor u8") }
    fl := binary.read_u16_le(&c) catch { #panic("cursor u16 le") }
    panic.assert(m == 0x01020304 && v == 7 && fl == 0xabcd, "cursor values")
    rest := binary.read_bytes(&c, binary.remaining(&c)) catch { #panic("cursor rest") }
    panic.assert(rest.len == le_bytes.len - 7 && binary.remaining(&c) == 0, "cursor drained")

    eof_failed := false
    for {
      _ = binary.read_u8(&c) catch {
        eof_failed = true
        break
      }
      break
    }
    panic.assert(eof_failed, "cursor eof fails")
  }
}

// ---- 7. XML types ----

struct XmlAuthor {
  id: u32 #meta(xml.Attr),
  name: str #meta(xml.CharData),
}

struct XmlBook {
  isbn: str #meta(xml.Attr, xml.Name{ text: "id" }),
  edition: u16 #meta(xml.Attr),
  title: str,
  price: f64,
  available: bool,
  level: Level,
  author: XmlAuthor,
  tags: []const str #meta(xml.Name{ text: "tag" }),
  chapters: []const XmlAuthor #meta(xml.Name{ text: "chapter" }),
  optional_note: str #meta(xml.OmitEmpty),
  internal_id: i64 #meta(xml.Skip),
}

struct XmlEmptyTag {
  code: str #meta(xml.Attr),
  note: str #meta(xml.OmitEmpty),
}

fn test_xml() {
  region {
    tags: [_]str = ["systems", "compilers & tools"]
    chapters: [_]XmlAuthor = [
      XmlAuthor{ id: 1, name: "Intro <1>" },
      XmlAuthor{ id: 2, name: "Codegen & SSA" },
    ]
    book := XmlBook{
      isbn: "978-0-12345",
      edition: 2,
      title: "Dyn <Language> & \"More\"",
      price: 49.95,
      available: true,
      level: .High,
      author: XmlAuthor{ id: 7, name: "Ada & Grace" },
      tags: tags[..],
      chapters: chapters[..],
      optional_note: "",
      internal_id: 9999,
    }
    doc_text := xml.marshal("book", book) catch { #panic("xml marshal") }
    panic.assert(strings.contains(doc_text, `<book id="978-0-12345" edition="2">`), "xml root attrs")
    panic.assert(!strings.contains(doc_text, "optional_note"), "xml omit empty")
    panic.assert(!strings.contains(doc_text, "internal_id"), "xml skip")

    back := xml.unmarshal<XmlBook>(doc_text) catch { #panic("xml unmarshal") }
    panic.assert(back.isbn == "978-0-12345" && back.edition == 2, "xml attrs back")
    panic.assert(back.title == "Dyn <Language> & \"More\"", "xml entity unescape")
    panic.assert(back.price == 49.95 && back.available && back.level == .High, "xml scalars/enum")
    panic.assert(back.author.id == 7 && back.author.name == "Ada & Grace", "xml nested attr + chardata")
    panic.assert(back.tags.len == 2 && back.tags[1] == "compilers & tools", "xml repeated scalar children")
    panic.assert(back.chapters.len == 2 && back.chapters[0].id == 1 && back.chapters[0].name == "Intro <1>" && back.chapters[1].name == "Codegen & SSA", "xml repeated struct children")
    panic.assert(back.internal_id == 0 && back.optional_note == "", "xml skip/omit")

    // Self-closing tag when body is empty + decode from Element node directly
    et := XmlEmptyTag{ code: "OK", note: "" }
    et_xml := xml.marshal("status", et) catch { #panic("xml empty marshal") }
    panic.assert(et_xml == `<status code="OK"/>`, "xml self closing")
    parsed_doc := xml.parse(#cast([]const u8, et_xml)) catch { #panic("xml parse") }
    et_back := xml.decode<XmlEmptyTag>(xml.child(parsed_doc, "status")) catch { #panic("xml decode elem") }
    panic.assert(et_back.code == "OK" && et_back.note == "", "xml decode elem back")
  }
}

pub fn run_all() {
  test_cbor()
  test_msgpack()
  test_toml()
  test_csv()
  test_protobuf()
  test_binary()
  test_xml()
}
'''

HOST_MAIN = r'''
use "std/console"

fn main() {
  run_all()
  console.println("all 7 encoding codecs ok")
}
'''

EMBEDDED_MAIN = r'''
fn main() {
  run_all()
}
'''


def main():
    # 1. Lint check
    subprocess.run(['python3', str(ROOT / 'tools/std-lint.py')], env=ENV, check=True)

    with tempfile.TemporaryDirectory(prefix='dyn-encoding-codecs-') as d:
        # 2. Host debug + release end-to-end execution
        host_proj = pathlib.Path(d) / 'host'
        host_proj.mkdir()
        (host_proj / 'codecs.dyn').write_text(CORE_TEST_SRC)
        (host_proj / 'main.dyn').write_text(HOST_MAIN)
        for mode in ('--debug', '--release'):
            out = pathlib.Path(d) / f'prog{mode}'
            subprocess.run(
                [DYN, 'build', str(host_proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                env=ENV, check=True,
            )
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'all 7 encoding codecs ok' in res.stdout, res.stdout

        # 3. Embedded freestanding targets (monomorphized codecs + all 7 core packages)
        emb_proj = pathlib.Path(d) / 'embedded'
        emb_proj.mkdir()
        (emb_proj / 'codecs.dyn').write_text(CORE_TEST_SRC)
        (emb_proj / 'main.dyn').write_text(EMBEDDED_MAIN)
        for target in ('riscv64-none', 'riscv32-none', 'thumbv7em-none'):
            subprocess.run(
                [DYN, 'check', str(emb_proj), '--target', target, '--no-cache'],
                env=ENV, check=True,
            )

    print('PASS all 7 encoding comptime codecs (debug/release + riscv64/riscv32/thumbv7em + std-lint)')


if __name__ == '__main__':
    main()
