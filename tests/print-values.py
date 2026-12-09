#!/usr/bin/env python3
"""{c} prints an integer as its character; u128 and i128 print in decimal;
arrays and slices print as [a, b, c] with each element as {} prints it, in
debug and release. dyn vet checks {c} like {x}, and warns on a pointer,
which has no text form."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "heap/mem"
use "heap/strings"
use "std/console"

struct Point { x: i32, y: i32 }

fn main() {
  grid: [2][3]u8 = [['#', '.', '#'], ['.', '#', '.']]
  console.println("{}", grid)
  console.println("{c}{c} [{:3c}] [{:<3c}] {c}", grid[0][0], 'a', '#', 233, -1)
  big: u128 = 1 << 100
  low: i128 = -170141183460469231731687303715884105728
  console.println("{} {} {}", big, low, #cast(u128, 0))
  values: [_]i64 = [3, -4, 5]
  console.println("{} {} {}", values, values[..2], values[..0])
  points: [_]Point = [Point{ x: 1, y: 2 }, Point{ x: 3, y: 4 }]
  console.println("{}", points)
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  console.println("{}", strings.format(arena, "{c}{c}", 0x1F600, 0xD800))
  console.println("{c}", "x")
}
'''
EXPECTED = '''[[35, 46, 35], [46, 35, 46]]
#a [  #] [é ] �
1267650600228229401496703205376 -170141183460469231731687303715884105728 0
[3, -4, 5] [3, -4] []
[Point{x: 1, y: 2}, Point{x: 3, y: 4}]
\U0001F600�
{!spec 'c' on text: x}
'''

with tempfile.TemporaryDirectory(prefix='dyn-print-values-') as temporary:
    project = Path(temporary) / 'app'
    project.mkdir()
    (project / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        program = Path(temporary) / mode.strip('-')
        subprocess.run([DYN, 'build', str(project), mode, '--no-cache', '--quiet', '--output', str(program)], check=True,
                       timeout=300)
        result = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and result.stdout == EXPECTED, (mode, result)
    vet = subprocess.run([DYN, 'vet', str(project)], capture_output=True, text=True, timeout=120)
    assert "format spec '{c}' needs an integer, but the value is []const u8" in vet.stderr, vet.stderr
    assert "unknown format spec" not in vet.stderr, vet.stderr
    (project / 'main.dyn').write_text('use "std/console"\n\nstruct Node { value: i32 }\n\n'
                                      'fn show(node: *Node) {\n  console.println("{} {}", node, node.*)\n}\n\n'
                                      'fn main() {\n  node := Node{}\n  show(&node)\n}\n')
    vet = subprocess.run([DYN, 'vet', str(project)], capture_output=True, text=True, timeout=120)
    assert '*Node has no text form and prints {!no text: *Node}' in vet.stderr, vet.stderr
    assert vet.stderr.count('no text form') == 1, vet.stderr
print('PASS print values: {c}, 128-bit integers, arrays and slices; vet on {c} and pointers')
