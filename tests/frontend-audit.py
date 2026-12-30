#!/usr/bin/env python3
"""Frontend regressions for declaration order, dependency cycles and type IDs."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())


def project(root, name, source):
    directory = root / name
    directory.mkdir()
    (directory / 'main.dyn').write_text(source)
    return directory


def check(directory, expected=None):
    result = subprocess.run([DYN, 'check', str(directory)], capture_output=True,
                            text=True, timeout=60)
    if expected is None:
        assert result.returncode == 0, (directory.name, result.stderr)
    else:
        assert result.returncode == 1, (directory.name, result.returncode, result.stderr)
        assert expected in result.stderr, (directory.name, result.stderr)


def run(directory):
    for release in (False, True):
        output = directory / ('run-release' if release else 'run-debug')
        result = subprocess.run(
            [DYN, 'build', str(directory), '--quiet', '--no-cache', '--output', str(output)]
            + (['--release'] if release else []), capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, (directory.name, release, result.stderr)
        result = subprocess.run([str(output)], capture_output=True, text=True, timeout=10)
        assert result.returncode == 0, (directory.name, release, result.stderr)


with tempfile.TemporaryDirectory(prefix='dyn-frontend-audit-') as temporary:
    root = Path(temporary)
    run(project(root, 'forward-layout', '''struct Wrapper { value: Later }
struct Early { kind: Later, value: Wrapper }
enum Later { Value }
fn main() {
  value := Early{value: Wrapper{value: Later.Value}}
  if value.value.value != Later.Value { #panic("layout") }
}
'''))
    run(project(root, 'forward-globals', '''const a := b + 1
const b := c
const c := 41
struct Defaults { value: i64 }
fn main() {
  value := Defaults{ value: a }
  if a != 42 || b != 41 || value.value != 42 { #panic("forward global") }
}
'''))
    # Both directions must work, including globals with explicit types.
    run(project(root, 'backward-globals', '''const c: i64 = 41
const b := c
const a := b + 1
fn main() { if a != 42 { #panic("backward global") } }
'''))
    check(project(root, 'inferred-cycle', '''const a := b
const b := a
fn main() {}
'''), 'cyclic inferred global type dependency')
    check(project(root, 'typed-cycle', '''const a: i64 = b
const b: i64 = a
fn main() {}
'''), 'constant initializer must be compile-time expression')
    check(project(root, 'layout-cycle', '''struct Wrapper { value: Recursive }
struct Recursive { value: Wrapper }
fn main() {}
'''), 'contains itself by value')
    check(project(root, 'pointer-layout-cycle', '''struct Node { next: *Node }
fn main() {}
'''))
    # Type IDs use a 27-bit stride (134M per kind), so > 32,512 structs succeed.
    declarations = ''.join(f'struct S{i} {{}}\n' for i in range(32513))
    check(project(root, 'struct-capacity-past-32k', declarations + 'fn main() {}\n'))
    embedded = project(root, 'load', '''use lib "./lib"
const LOCAL: []const u8 = #load("assets/data.bin")
fn main() {
  if LOCAL.len != 4 || LOCAL[1] != 0 || lib.size() != 3 { #panic("load") }
}
''')
    (embedded / 'assets').mkdir()
    (embedded / 'assets/data.bin').write_bytes(b'a\x00b\n')
    (embedded / 'lib').mkdir()
    (embedded / 'lib/lib.dyn').write_text('pub const DATA: []const u8 = #load("d.txt")\n'
                                          'pub fn size() usize { return DATA.len }\n')
    (embedded / 'lib/d.txt').write_text('xyz')
    run(embedded)
    # Cached builds must notice edits to loaded files, including in imports.
    cached = embedded / 'cached'
    for data, code in ((b'xyz', 0), (b'xyzw', 101)):
        (embedded / 'lib/d.txt').write_bytes(data)
        subprocess.run([DYN, 'build', str(embedded), '--quiet', '--output', str(cached)],
                       check=True, timeout=60)
        assert subprocess.run([str(cached)], capture_output=True, timeout=10).returncode == code, data
    (embedded / 'lib/d.txt').write_text('xyz')
    check(project(root, 'load-parent', '''const A: []const u8 = #load("../secret")
fn main() {}
'''), "#load path must be relative without '..'")
    check(project(root, 'load-missing', '''const A: []const u8 = #load("missing.bin")
fn main() {}
'''), '#load cannot read file')
    check(project(root, 'use-list', '''use memory "heap/mem", "core/bytes",
  m "core/math"
fn main() {
  if memory.KiB != 1024 || !bytes.equal("a", "a") || m.min(2, 3) != 2 { #panic("imports") }
}
'''), 'one module per use: write each import on its own line')
    check(project(root, 'step-removed', '''fn main() {
  for i in #step(0..10, 2) { _ = i }
}
'''), '#step was removed: write a condition loop')
    check(project(root, 'pub-main', '''pub fn main() {}
'''), 'main is never pub: write fn main()')
    check(project(root, 'vector-name', '''fn main() {
  u32x4 := 1
  _ = u32x4
}
'''), "'u32x4' is reserved for a vector type")
    check(project(root, 'use-list-duplicate', '''use a "heap/mem"
use a "core/strings"
fn main() {}
'''), "duplicate import alias 'a'")
    run(project(root, 'assert-pass', '''#assert(#typeof(Header).size == 12 && #typeof(Header).alignment == 1, "packed header")
packed struct Header { tag: u32, size: u64 }
const COUNT: usize = 4
const OFFSET: i32 = -3
#assert(COUNT * #typeof(u32).size <= 16)
#assert(OFFSET < 0 && !(OFFSET * 2 > -6))
fn main() {}
'''))
    check(project(root, 'assert-fail', '''struct Header { tag: u32, size: u64 }
#assert(#typeof(Header).size == 12, "header layout changed")
fn main() {}
'''), '#assert failed: header layout changed')
    check(project(root, 'assert-runtime', '''state: i32 = 1
#assert(answer() == 1)
fn answer() i32 { return state }
fn main() {}
'''), 'cannot access mutable global during compile-time evaluation')
    run(project(root, 'offsetof', '''use "core/reflect"
struct Header { tag: u8, size: u64, flags: u16 }
packed struct Packed { tag: u8, size: u64 }
#assert(reflect.field_offset<Header>("size") == 8 && reflect.field_offset<Header>("flags") == 16)
#assert(reflect.field_offset<Packed>("size") == 1)
fn main() {
  h: Header
  if #cast(usize, &h.flags) - #cast(usize, &h) != reflect.field_offset<Header>("flags") { #panic("offset") }
  p: Packed
  if #cast(usize, &p.size) - #cast(usize, &p) != reflect.field_offset<Packed>("size") { #panic("packed") }
}
'''))
    check(project(root, 'offsetof-field', '''use "core/reflect"
struct A { x: u8 }
#assert(reflect.field_offset<A>("y") == 0)
fn main() {}
'''), 'unknown field')
    check(project(root, 'offsetof-type', '''use "core/reflect"
#assert(reflect.field_offset<u8>("x") == 0)
fn main() {}
'''), 'reflect.field_offset requires a struct or union type')
    check(project(root, 'assert-type', '''#assert(#typeof(u8).size)
fn main() {}
'''), '#assert condition must be bool')

print('PASS frontend audit: declaration order, cycles, type capacity, #assert, #offsetof, use lists, #load')
