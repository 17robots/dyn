#!/usr/bin/env python3
"""TypeInfo.has_pointers, nocopy and unique_bytes fold at compile time, so a library
#assert can refuse types; nocopy also applies to enums and distinct types."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

GOOD = '''use "std/console"

struct Plain { a: i32, b: [4]u8 }
struct Gap { a: u8, b: u32 }
struct Real { x: f32 }
enum(u8) Dir { Up, Down }
struct Step { at: [2]i16, dir: Dir, done: bool, pad: [2]u8 }
struct Holds { name: []const u8 }
enum Shape { Dot, Line(Holds) }
nocopy distinct type Fd = i32
nocopy enum Handle { None, Open(i32) }

fn plain_only<T>(value: T) T {
  #assert(!#typeof(T).has_pointers, "plain values only")
  return value
}

fn main() {
  console.println("{} {} {} {}", #typeof(Plain).has_pointers, #typeof(Holds).has_pointers, #typeof(Shape).has_pointers, #typeof(*i32).has_pointers)
  console.println("{} {} {}", #typeof(Fd).nocopy, #typeof(Handle).nocopy, #typeof(Plain).nocopy)
  console.println("{} {} {} {} {}", #typeof(Plain).unique_bytes, #typeof(Step).unique_bytes, #typeof(Fd).unique_bytes, #typeof(*i32).unique_bytes, #typeof(Dir).unique_bytes)
  console.println("{} {} {} {} {}", #typeof(Gap).unique_bytes, #typeof(Real).unique_bytes, #typeof(Holds).unique_bytes, #typeof(Shape).unique_bytes, #typeof(f64).unique_bytes)
  _ = plain_only(Plain{a: 1})
  f: Fd = 3
  g := #take(&f)
  console.println("{} {}", #cast(i32, g), #cast(i32, f))
}
'''
EXPECTED = 'false true true true\ntrue true false\ntrue true true true true\nfalse false false false false\n3 0\n'

BAD = (
    ('nocopy distinct type Fd = i32\nfn main() {\n  f: Fd = 3\n  g := f\n  _ = g\n}\n', "cannot copy nocopy type 'Fd'"),
    ('nocopy enum H { A, B(i32) }\nfn main() {\n  h := H.A\n  k := h\n  _ = k\n}\n', "cannot copy nocopy type 'H'"),
    ('nocopy type Fd = i32\nfn main() {}\n', 'nocopy needs a distinct type'),
    ('struct Holds { name: []const u8 }\nfn plain_only<T>(value: T) T {\n  #assert(!#typeof(T).has_pointers, "plain values only")\n  return value\n}\nfn main() {\n  _ = plain_only(Holds{})\n}\n', 'plain values only'),
)

with tempfile.TemporaryDirectory(prefix='dyn-reflection-memory-') as temporary:
    work = Path(temporary)
    (work / 'good.dyn').write_text(GOOD)
    result = subprocess.run([DYN, 'run', str(work / 'good.dyn')], capture_output=True, text=True, env=ENV, timeout=120)
    assert result.returncode == 0 and result.stdout == EXPECTED, (result.stdout, result.stderr)
    for index, (source, message) in enumerate(BAD):
        path = work / f'bad{index}.dyn'
        path.write_text(source)
        result = subprocess.run([DYN, 'check', str(path)], capture_output=True, text=True, env=ENV, timeout=120)
        assert result.returncode != 0 and message in result.stdout + result.stderr, (source, result.stdout, result.stderr)
print('PASS reflection memory facts: has_pointers, nocopy and unique_bytes fold; nocopy enums and distinct types move only')
