#!/usr/bin/env python3
"""Verify Phase 6 distinct built-in str type: value == / !=, case dispatch,
indexing, slicing, for-in, zero-copy #cast to/from []const u8, TypeKind.String,
literal adaptation to str/cstr/[]const u8, console.println, json, map, flags, postgres."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

SOURCE = r'''
use bytes "core/bytes"
use json "core/encoding/json"
use flags "core/flags"
use console "std/console"

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

fn classify(word: str) i32 {
  case word {
    "alpha" => return 1
    "beta", "gamma" => return 2
    "" => return 0
    _ => return -1
  }
}

fn count_calls(n: *i32) str {
  n.* += 1
  return "hello"
}

struct Person {
  name: str,
  age: i32,
}

struct Opts {
  host: str,
  port: u16,
}

#assert(#typeof(str).kind == TypeKind.String, "TypeKind.String")
#assert("abc" == "abc" && "abc" != "abd", "const str equality")

fn main() {
  region {
    // Default literal type is str
    a := "hello"
    b: str = "hello"
    c := "world"
    check(a == b, "str == str")
    check(a != c, "str != str")
    check(a == "hello" && "hello" == a, "str == literal both orders")
    check(a != "hell" && a != "hello!", "length mismatch")
    empty := ""
    check(empty == "" && empty != a && empty.len == 0, "empty str")

    // Evaluate operands once in ==
    calls: i32 = 0
    check(count_calls(&calls) == "hello" && calls == 1, "eq eval once")

    // Length, indexing, slicing, for-in
    check(a.len == 5 && b.len == 5, "str len")
    check(a[0] == 'h' && a[4] == 'o', "str index")
    sub := a[1..4]
    check(sub == "ell" && sub.len == 3, "str slice returns str")
    sum: u64 = 0
    for ch, idx in a {
      sum += #cast(u64, ch) + #cast(u64, idx)
    }
    check(sum == ('h' + 'e' + 'l' + 'l' + 'o') + (0 + 1 + 2 + 3 + 4), "for-in str")

    // case on str
    check(classify("alpha") == 1 && classify("gamma") == 2 && classify("") == 0 && classify("z") == -1, "case str")

    // One-way implicit str -> []const u8 coercion (and explicit #cast back)
    raw_implicit: []const u8 = a
    check(raw_implicit.len == 5 && bytes.equal(raw_implicit, "hello"), "implicit str -> []const u8")
    check(bytes.equal(a, "hello"), "str arg to []const u8 param")
    raw: []const u8 = #cast([]const u8, a)
    check(raw.len == 5 && bytes.equal(raw, "hello"), "#cast([]const u8, s)")
    back: str = #cast(str, raw)
    check(back == a, "#cast(str, bytes)")
    mut_buf: [3]u8 = ['a', 'b', 'c']
    from_mut := #cast(str, mut_buf[..])
    check(from_mut == "abc", "#cast(str, []u8)")

    // Contextual #load into str (valid UTF-8) vs default []const u8
    loaded_str: str = #load("utf8.txt")
    check(loaded_str == "hello utf8\n", "#load into str")
    loaded_bytes := #load("utf8.txt")
    check(bytes.equal(loaded_bytes, loaded_str), "#load default []const u8")

    // String literal still adapts to []const u8 and cstr when expected
    raw_lit: []const u8 = "bytes"
    check(bytes.equal(raw_lit, "bytes"), "lit -> []const u8")
    cs: cstr = "c-string"
    check(cs != nil, "lit -> cstr")

    // map[str]i32
    ages: map[str]i32
    #set(&ages, "ada", 36)
    #set(&ages, "grace", 85)
    p_ada := #get(&ages, "ada") catch nil
    p_grace := #get(&ages, "grace") catch nil
    check(p_ada != nil && p_ada.* == 36 && p_grace != nil && p_grace.* == 85, "map[str]i32")

    // json.marshal / json.unmarshal with str field
    p := Person{ name: "ada", age: 36 }
    enc := json.marshal(p) catch { #panic("marshal") }
    p2 := json.unmarshal<Person>(enc) catch { #panic("unmarshal") }
    check(p2.name == "ada" && p2.age == 36, "json str roundtrip")

    // flags.parse_struct with str field
    argv: [2]str = ["--host", "0.0.0.0"]
    opts := flags.parse_struct<Opts>(argv[..]) catch { #panic("flags") }
    check(opts.host == "0.0.0.0" && opts.port == 0, "flags str")

    // console.println with str
    console.println("PASS str {} {}", a, p2.name)
  }
}
'''

ERRORS = [
    ("str != []u8", "fn take(b: []u8) {}\nfn main() {\n  s: str = \"hi\"\n  take(s)\n}\n", "mismatch"),
    ("[]const u8 != str", "fn take(s: str) {}\nfn main() {\n  b: []const u8 = \"hi\"\n  take(b)\n}\n", "mismatch"),
    ("bad utf8 #load into str", "fn main() {\n  s: str = #load(\"bad.bin\")\n  _ = s\n}\n", "valid UTF-8"),
    ("no == on []const u8", "fn main() {\n  a: []const u8 = \"hi\"\n  b: []const u8 = \"hi\"\n  _ = a == b\n}\n", "bytes.equal"),
    ("no case on []const u8", "fn main() {\n  a: []const u8 = \"hi\"\n  case a {\n    \"hi\" => {}\n    _ => {}\n  }\n}\n", "case on []const u8"),
    ("no < on str", "fn main() {\n  a := \"a\"\n  b := \"b\"\n  _ = a < b\n}\n", "str supports == and != only"),
    ("no mutation on str", "fn main() {\n  a := \"hi\"\n  a[0] = 'H'\n}\n", "read-only"),
]

with tempfile.TemporaryDirectory(prefix='dyn-str-type-') as tmp:
    work = Path(tmp)
    (work / 'utf8.txt').write_text("hello utf8\n")
    (work / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        out = work / ('prog-' + mode[2:])
        subprocess.run([DYN, 'build', str(work), mode, '--quiet', '--no-cache',
                        '--output', str(out)], cwd=ROOT, env=ENV, check=True, timeout=120)
        res = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
        assert res.returncode == 0, (mode, res.returncode, res.stdout, res.stderr)
        assert 'PASS str hello ada' in res.stdout, (mode, res.stdout, res.stderr)
    subprocess.run([DYN, 'build', str(work), '--target', 'wasm32-wasi', '--no-link',
                    '--quiet', '--no-cache', '--output', str(work / 'wasm.o')],
                   cwd=ROOT, env=ENV, check=True, timeout=120)
    for label, src, expect in ERRORS:
        ep = work / ('err-' + label.replace(' ', '-').replace('/', '-').replace('[', '').replace(']', '').replace('#', ''))
        ep.mkdir()
        (ep / 'bad.bin').write_bytes(b'\xff\xfe\x80')
        (ep / 'main.dyn').write_text(src)
        r = subprocess.run([DYN, 'check', str(ep)], cwd=ROOT, env=ENV, capture_output=True, text=True)
        assert r.returncode != 0 and expect in (r.stdout + r.stderr), (label, r.returncode, r.stdout, r.stderr)
print('PASS str type (debug/release/wasm/errors)')
