#!/usr/bin/env python3
"""Format specs at run time: {:<N} and {:>N} on every value with a text form
(numbers right by default, everything else left, as in Rust and Python),
{:0N} and {:N.P} on numbers, enums with a payload as Variant(payload), an
error union as the member it holds, io.IoErr as its text also with a width
and inside a union, and a bad spec in a run-time template written in place
of its value; through std/console, core/fmt and heap/strings, debug and
release, with and without the SSA backend."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"
use "core/fmt"
use "core/io"
use "core/parse"
use "heap/mem"
use "heap/strings"

enum Shape { Dot, Circle(f64), Box(Size) }
enum(u8) Small { Zero, One }
enum StoreErr { BadLine(usize), Full }
struct Size { w: u16, h: u16 }
struct Part { name: []const u8, shape: Shape }

fn load(n: i32) !(io.IoErr | StoreErr) {
  if n == 0 { fail io.IoErr.NotFound }
  if n == 1 { fail StoreErr.BadLine(7) }
  fail StoreErr.Full
}

fn main() {
  x: f64 = 3.14159
  console.println("[{:<10}] [{:>10.2}] [{:10.2}] [{:.3}]", "ab", x, x, x)
  console.println("[{:6}] [{:>6}] [{:6}] [{:<6}] [{:06}] [{:06.1}]", "ab", "ab", 42, 42, -42, -2.25)
  console.println("[{:7}] [{:>7}] [{:<6x}] [{:08X}] [{:4}]", true, false, 255, 255, 123456)
  console.println("{} {} {} {}", parse.ParseErr.Invalid(4), Shape.Circle(1.5), Shape.Dot, Small.One)
  console.println("{} [{:<14}] [{:>14}]", Part{ name: "lid", shape: Shape.Box(Size{ w: 2, h: 3 }) }, Shape.Circle(2.0), Shape.Dot)
  console.println("[{:12}] [{:>12}] {}", io.IoErr.NotFound, io.IoErr.PermissionDenied, io.IoErr.Library(3))
  load(0) catch err { console.println("err: {} [{:>12}]", err, err) }
  load(1) catch err { console.println("err: {}", err) }
  load(2) catch err { console.println("err: {}", err) }
  made := "[{:<x10}] [{}] [{name}] [{:x}] {"
  console.println(made, 1, 2, 3, 4)
  storage: [128]u8
  b := fmt.buffer(storage[..])
  fmt.print(&b, "[{:<5}|{:>5}|{:5}] {} {}", "a", "b", 3, io.IoErr.System(-5), StoreErr.BadLine(2))
  console.println("{}", fmt.bytes(&b))
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  console.println("{}", strings.format(arena, "[{:>4}|{:<4}|{:04}]", "z", 7, 7))
  long := "abcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghijabcdefghij"
  console.println("[{:>132}]", long)
}
'''
EXPECTED = (
    '[ab        ] [      3.14] [      3.14] [3.142]\n'
    '[ab    ] [    ab] [    42] [42    ] [-00042] [-002.3]\n'
    '[true   ] [  false] [ff    ] [000000FF] [123456]\n'
    'Invalid(4) Circle(1.5) Dot One\n'
    'Part{name: lid, shape: Box(Size{w: 2, h: 3})} [Circle(2)     ] [           Dot]\n'
    '[not found   ] [permission denied] library error\n'
    'err: not found [   not found]\n'
    'err: BadLine(7)\n'
    'err: Full\n'
    '[{:<x10}] [2] [{name}] [{:x}] {\n'
    '[a    |    b|    3] System(-5) BadLine(2)\n'
    '[   z|7   |0007]\n'
    '[  ' + 'abcdefghij' * 13 + ']\n')

with tempfile.TemporaryDirectory(prefix='dyn-format-specs-') as temporary:
    work = Path(temporary)
    (work / 'app').mkdir()
    (work / 'app' / 'main.dyn').write_text(SOURCE)
    for name, flags, env in (('debug', ['--debug'], {}), ('release', ['--release'], {}),
                             ('tree', ['--release'], {'DYN_NO_SSA': '1'})):
        program = work / name
        subprocess.run([DYN, 'build', str(work / 'app'), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=180, env={**os.environ, **env})
        result = subprocess.run([str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == EXPECTED, (name, result.stdout, EXPECTED)
print('PASS format specs: alignment, payload enums, unions and io.IoErr text on every backend')
