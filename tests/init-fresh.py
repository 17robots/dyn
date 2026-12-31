#!/usr/bin/env python3
"""Fresh initialization (zero + compile-time struct field defaults) over dirty
memory, #alloc/#try_alloc/#take, zeroed bulk #alloc_many/[N]T, and removed #init."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''#file(raw)
use "std/console"

enum Color { Red, Green, Blue }
enum Shape { Dot, Circle(f64) }
struct Settings { size: i32 = 7, name: []const u8 = "x", flags: u64 }

g_settings: Settings

fn dirty<T>() *T in region {
  value := #alloc(T)
  bytes := #slice(#cast(*u8, value), #typeof(T).size)
  for i in 0..bytes.len { bytes[i] = 0xab }
  return value
}

fn zero_out<T>(p: *T) {
  z: T
  p.* = z
}

fn main() {
  region {
    s := dirty<Settings>()
    s.* = .{}
    n := dirty<u64>()
    zero_out(n)
    a := dirty<[5]u16>()
    zero_out(a)
    t := dirty<[]const u8>()
    zero_out(t)
    c := dirty<Color>()
    zero_out(c)
    p := dirty<Shape>()
    zero_out(p)
    f := dirty<f64>()
    zero_out(f)
    pushed := #alloc(Settings)
    tried := #try_alloc(Settings) catch { #panic("try_alloc failed") }
    bulk := #alloc_many(Settings, 2)
    arr: [2]Settings
    loc := Settings{ size: 99, flags: 3 }
    taken := #take(&loc)
    console.println("{} {} {} {} {} {} {} {} {} {} {} {} {} {} {}",
      s.size, s.name, s.flags, n.*, a.*[4], t.*.len, c.* == Color.Red, f.*,
      pushed.size, tried.size, bulk[0].size, arr[0].size, taken.size, loc.size, g_settings.size)
    case p.* {
      Shape.Dot => { console.println("dot") }
      _ => { console.println("not dot") }
    }
  }
}
'''
EXPECTED = '7 x 0 0 0 0 true 0 7 7 0 0 99 7 7\ndot\n'
with tempfile.TemporaryDirectory(prefix='dyn-init-fresh-') as temporary:
    project = Path(temporary) / 'project'
    project.mkdir()
    (project / 'main.dyn').write_text(SOURCE)
    for name, flags in (('debug', ['--debug']), ('release', ['--release'])):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(project), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=180)
        output = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=30).stdout
        assert output == EXPECTED, (name, output)

    # Removed #init diagnostic
    (project / 'main.dyn').write_text('fn main() {\n  x: i32 = 1\n  #init(&x)\n}\n')
    r = subprocess.run([DYN, 'check', str(project), '--no-cache'], capture_output=True, text=True, timeout=30)
    assert r.returncode != 0 and '#init was removed' in r.stderr, r.stderr
print('PASS fresh init with struct defaults, zero bulk, and removed #init diagnostic (debug, release)')
