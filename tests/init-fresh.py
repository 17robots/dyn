#!/usr/bin/env python3
"""#init(p) makes *p a fresh value, zero then field defaults, for every type,
over dirty memory, in debug and release and on the tree code generator."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

enum Color { Red, Green, Blue }
enum Shape { Dot, Circle(f64) }
struct Settings { size: i32 = 7, name: []const u8 = "x", flags: u64 }

fn dirty<T>() *T in region {
  value := #alloc(T)
  bytes := #slice(#cast(*u8, value), #sizeof(T))
  for i in 0..bytes.len { bytes[i] = 0xab }
  return value
}

fn main() {
  region {
    s := dirty<Settings>()
    #init(s)
    n := dirty<u64>()
    #init(n)
    a := dirty<[5]u16>()
    #init(a)
    t := dirty<[]const u8>()
    #init(t)
    c := dirty<Color>()
    #init(c)
    p := dirty<Shape>()
    #init(p)
    f := dirty<f64>()
    #init(f)
    pushed := #alloc(Settings)
    console.println("{} {} {} {} {} {} {} {} {}", s.size, s.name, s.flags, n.*, a.*[4], t.*.len, c.* == Color.Red, f.*, pushed.size)
    case p.* {
      Shape.Dot => { console.println("dot") }
      _ => { console.println("not dot") }
    }
  }
}
'''
EXPECTED = '7 x 0 0 0 0 true 0 7\ndot\n'
with tempfile.TemporaryDirectory(prefix='dyn-init-fresh-') as temporary:
    project = Path(temporary) / 'project'
    project.mkdir()
    (project / 'main.dyn').write_text(SOURCE)
    for name, flags, env in (('debug', ['--debug'], {}), ('release', ['--release'], {}),
                             ('tree', ['--release'], {'DYN_NO_SSA': '1'})):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(project), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=180, env={**os.environ, **env})
        output = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=30).stdout
        assert output == EXPECTED, (name, output)
print('PASS #init: zero then defaults for structs, numbers, arrays, slices, enums (debug, release, tree)')
