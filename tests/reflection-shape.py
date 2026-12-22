#!/usr/bin/env python3
"""TypeInfo's shape (src/prelude.dyn): signed for integers,
a function's result in element_id, and the Rawptr and Any kinds, at compile time
and at run time, in debug and release."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

type Meters = i32

fn half(x: i32) u8 {
  return #cast(u8, x / 2)
}

fn main() {
  meters := #typeof(Meters)
  small := #typeof(u16)
  function := #typeof(half)
  boxed: any = #cast(i8, -3)
  console.println("{} {}", meters.signed, small.signed)
  console.println("{} {}", function.element_id == #typeof(u8).id, function.arguments.len)
  console.println("{} {}", #typeof(rawptr).kind == .Rawptr, #typeof(any).kind == .Any)
  console.println("{} {}", #typeof(boxed).signed, #typeof(boxed).kind == .Integer)
  if #typeof(Meters).signed && !#typeof(u64).signed {
    console.println("constant")
  }
}
'''
EXPECTED = 'true false\ntrue 1\ntrue true\ntrue true\nconstant\n'
with tempfile.TemporaryDirectory(prefix='dyn-reflection-shape-') as temporary:
    work = Path(temporary) / 'shape'
    work.mkdir()
    (work / 'main.dyn').write_text(SOURCE)
    for flags in (['--debug'], ['--release']):
        program = Path(temporary) / flags[0][2:]
        subprocess.run([DYN, 'build', str(work), *flags, '--no-cache', '--quiet', '--output', str(program)],
                       check=True, timeout=180)
        output = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=60).stdout
        assert output == EXPECTED, (flags, output)
print('PASS reflection shape: signed, function results, Rawptr and Any')
