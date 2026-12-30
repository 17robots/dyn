#!/usr/bin/env python3
"""End-to-end tests for TypeKind/TypeInfo completeness, nocopy zero-copy any boxing,
DynArray/Map fmt printing, local const TypeInfo propagation, comptime #case pruning,
#type(id), #field(x, f), #variant(E, v), and suggest_name OOB regression."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

PROGRAM = r'''use "core/panic"
use "std/console"

nocopy struct Handle { fd: i32 }
union Bits { i: u32, f: f32 }
struct Pair { a: i32, b: i64 }
enum Color { Red, Green, Blue }
enum Shape { Point, Circle(i32) }

fn make_for<T>(n: usize) T in region {
  const info := #typeof(T)
  #case info.kind {
    .Slice => {
      elems := #alloc_many(#type(info.element_id), n)
      return elems
    }
    .Pointer => {
      ptr := #alloc(#type(info.element_id))
      return ptr
    }
    .DynArray => {
      out: [..]#type(info.element_id)
      item: #type(info.element_id)
      #push(&out, item)
      return #take(&out)
    }
    .Map => {
      out: map[#type(info.key_id)]#type(info.element_id)
      k: #type(info.key_id)
      v: #type(info.element_id)
      #set(&out, k, v)
      return #take(&out)
    }
    _ => {
      out: T
      return out
    }
  }
}

fn sum_and_bump<T: struct>(p: *T) i64 {
  const info := #typeof(T)
  total: i64 = 0
  #for f in info.fields {
    tmp: #type(f.type_id) = #field(p, f)
    total += #cast(i64, tmp)
    #field(p, f) = #cast(#type(f.type_id), #cast(i64, tmp) + 1)
  }
  return total
}

fn find_enum<E: enum>(want: str) E! {
  const info := #typeof(E)
  #for v in info.variants {
    #if v.type_id == 0 {
      if #cast(str, v.name) == want {
        return #variant(E, v)
      }
    }
  }
  fail
}

fn make_payload_enum<E: enum>(want: str) E! {
  const info := #typeof(E)
  #for v in info.variants {
    #if v.type_id != 0 {
      if #cast(str, v.name) == want {
        return #variant(E, v)()
      }
    }
  }
  fail
}

fn int_comptime_case() i32 {
  const N: i32 = 2
  #case N {
    1 => return 10
    2 => return 20
    _ => return 99
  }
}

fn main() {
  #assert(#typeof([..]i32).kind == TypeKind.DynArray, "DynArray kind")
  #assert(#typeof([..]i32).element_id == #typeof(i32).id, "DynArray element_id")
  panic.assert(#typeof([..]i32).fields.len == 0, "DynArray hides internal fields")
  #assert(#typeof(map[str]i64).kind == TypeKind.Map, "Map kind")
  #assert(#typeof(map[str]i64).key_id == #typeof(str).id, "Map key_id")
  #assert(#typeof(map[str]i64).element_id == #typeof(i64).id, "Map element_id")
  panic.assert(#typeof(map[str]i64).fields.len == 0, "Map hides internal fields")
  #assert(#typeof(region).kind == TypeKind.Region, "Region kind")
  #assert(#typeof(Bits).kind == TypeKind.Union, "Union kind")
  #assert(#typeof(f32x4).kind == TypeKind.Simd, "Simd kind")
  #assert(#typeof(f32x4).length == 4, "Simd lanes")
  #assert(#typeof([]const u8).is_const, "const slice is_const")
  #assert(!#typeof([]u8).is_const, "mut slice !is_const")
  #assert(#typeof(*const i32).is_const, "const ptr is_const")
  #assert(!#typeof(*i32).is_const, "mut ptr !is_const")
  #assert(#typeof(str).is_const, "str is_const")

  region {
    sl := make_for<[]i32>(3)
    ptr := make_for<*i64>(0)
    da := make_for<[..]u16>(0)
    mp := make_for<map[i32]i64>(0)
    pair := Pair{ a: 10, b: 20 }
    s := sum_and_bump(&pair)
    c := find_enum<Color>("Green") catch .Red
    sh := make_payload_enum<Shape>("Circle") catch .Point
    nums: [..]i32
    #push(&nums, 10)
    #push(&nums, 20)
    m: map[str]i32
    #set(&m, "k", 7)
    h := Handle{ fd: 3 }
    console.println("{} {} {} {} {} {} {} {} {} {}", sl.len, ptr.*, da.len, mp.len, s, pair.a, pair.b, c, sh, int_comptime_case())
    console.println("{} {} {}", nums, m, h)
  }
}
'''

EXPECTED = '3 0 1 1 30 11 21 Green Circle(0) 20\n[10, 20] {k: 7} Handle{fd: 3}\n'

NEGATIVES = [
    # 1. Local `x: any = nocopy_val` must still fail (Rule 27).
    (
        'nocopy struct Handle { fd: i32 }\nfn main() {\n  h := Handle{ fd: 3 }\n  x: any = h\n  _ = x\n}\n',
        'nocopy',
    ),
    # 2. Copying a nocopy type out of `any` in a `case` arm must still fail.
    (
        'nocopy struct Handle { fd: i32 }\nfn inspect(v: any) {\n  case v {\n    Handle(h) => { _ = h }\n    _ => {}\n  }\n}\nfn main() {\n  h := Handle{ fd: 1 }\n  inspect(h)\n}\n',
        'cannot copy nocopy type',
    ),
    # 3. #type(0) must fail cleanly.
    (
        'fn main() {\n  x: #type(#typeof(i32).element_id)\n  _ = x\n}\n',
        'invalid or absent type_id',
    ),
    # 4. suggest_name regression: unknown name in a file importing a std module must diagnose cleanly without crashing.
    (
        'use "std/console"\nfn main() {\n  console.println("{}", totally_unknown_name)\n}\n',
        "unknown name 'totally_unknown_name'",
    ),
]

with tempfile.TemporaryDirectory(prefix='dyn-reflection-ergonomics-') as td:
    tmp = Path(td)
    ok_dir = tmp / 'ok'
    ok_dir.mkdir()
    (ok_dir / 'main.dyn').write_text(PROGRAM)
    for flags in (['--debug'], ['--release']):
        exe = tmp / flags[0][2:]
        subprocess.run([DYN, 'build', str(ok_dir), *flags, '--no-cache', '--quiet', '--output', str(exe)],
                       env=ENV, check=True, timeout=180)
        out = subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=60).stdout
        assert out == EXPECTED, (flags, out)

    for idx, (src, needle) in enumerate(NEGATIVES):
        ndir = tmp / f'neg{idx}'
        ndir.mkdir()
        (ndir / 'main.dyn').write_text(src)
        r = subprocess.run([DYN, 'check', str(ndir), '--no-cache'], env=ENV, capture_output=True, text=True, timeout=60)
        assert r.returncode == 1 and needle in r.stderr, (idx, r.returncode, r.stderr)

    # Dead-stripping of comptime-only `const info := #typeof(T)` locals:
    # unused field names must not be emitted into the binary, while runtime
    # escapes of `const info := #typeof(T)` still preserve their TypeInfo table.
    strip_dir = tmp / 'strip'
    strip_dir.mkdir()
    (strip_dir / 'main.dyn').write_text(
        'use "std/console"\n'
        'struct SecretCfg { used_flag: bool, secret_comptime_only_field_xyz: u64 }\n'
        'fn sum_bools(c: *const SecretCfg) i32 {\n'
        '  const info := #typeof(SecretCfg)\n'
        '  n: i32 = 0\n'
        '  #for f in info.fields {\n'
        '    #if f.type_id == #typeof(bool).id {\n'
        '      if #field(c, f) { n += 1 }\n'
        '    }\n'
        '  }\n'
        '  return n\n'
        '}\n'
        'fn main() {\n'
        '  c := SecretCfg{ used_flag: true, secret_comptime_only_field_xyz: 7 }\n'
        '  console.println("{}", sum_bools(&c))\n'
        '}\n'
    )
    strip_exe = tmp / 'strip_exe'
    subprocess.run([DYN, 'build', str(strip_dir), '--release', '--no-cache', '--quiet', '--output', str(strip_exe)],
                   env=ENV, check=True, timeout=180)
    out = subprocess.run([str(strip_exe)], capture_output=True, text=True, check=True, timeout=60).stdout
    assert out == '1\n', out
    assert b'secret_comptime_only_field_xyz' not in strip_exe.read_bytes(), 'comptime-only TypeInfo leaked into binary'

    keep_dir = tmp / 'keep'
    keep_dir.mkdir()
    (keep_dir / 'main.dyn').write_text(
        'use "std/console"\n'
        'struct KeptCfg { kept_runtime_field_xyz: u64 }\n'
        'fn get_info() TypeInfo {\n'
        '  const info := #typeof(KeptCfg)\n'
        '  return info\n'
        '}\n'
        'fn main() {\n'
        '  ti := get_info()\n'
        '  console.println("{} {}", ti.fields.len, ti.fields[0].name)\n'
        '}\n'
    )
    keep_exe = tmp / 'keep_exe'
    subprocess.run([DYN, 'build', str(keep_dir), '--release', '--no-cache', '--quiet', '--output', str(keep_exe)],
                   env=ENV, check=True, timeout=180)
    out = subprocess.run([str(keep_exe)], capture_output=True, text=True, check=True, timeout=60).stdout
    assert out == '1 kept_runtime_field_xyz\n', out

print('PASS reflection ergonomics (TypeKind/TypeInfo, nocopy any, DynArray/Map fmt, comptime #case, #type/#field/#variant, TypeInfo dead-strip, suggest_name)')
