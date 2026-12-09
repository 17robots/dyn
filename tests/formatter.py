#!/usr/bin/env python3
"""dyn fmt: canonical indentation, } else { joining, operator and colon spacing,
brace spacing, parentheses around a whole condition, --diff hunks,
idempotence, comment preservation, clean std."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())


def fmt(directory, *options):
    return subprocess.run([DYN, 'fmt', *options, str(directory)], capture_output=True, text=True, timeout=60)


def comments(text):
    return sorted(m.group(0).strip() for m in re.finditer(r'//[^\n]*|/\*.*?\*/', text, re.S))


MESSY = '''fn add(
        left: i64,
          right: i64) i64 {
      total := left +
right
         /* block
     comment kept verbatim */
  return total // trailing
}
fn main() {
        if add(1, 2) == 3 &&
    add(2, 2) == 4 {
x := [1, 2,
  3]
          _ = x
    }
       else {
  #panic("add")
        }
  _ = pick(true)
}
fn pick(wide: bool) i64 {
  if wide { return 8 } else { return 4 }
}
'''
EXPECTED = '''fn add(
  left: i64,
  right: i64) i64 {
  total := left +
    right
  /* block
     comment kept verbatim */
  return total // trailing
}
fn main() {
  if add(1, 2) == 3 &&
    add(2, 2) == 4 {
    x := [1, 2,
      3]
    _ = x
  } else {
    #panic("add")
  }
  _ = pick(true)
}
fn pick(wide: bool) i64 {
  if wide { return 8 } else { return 4 }
}
'''

SPACING = '''struct Point { x:i32, y:i32 = 3 }
const Limit:i32 = 10
fn add(a, b:i32, c:*const u8, rest:...any) i32 {
  total:i32=a+b*2
  other:=total-1 // a-b stays in comments
  if total!=other&&a<=b { total+=1 }
  p := Point{x:1, y:total%-4}
  q := &p
  _ = "x:=y+1"
  _ = q.x>>1
  return total*-other+p.x
}
fn main() { _ = add(1, 2, nil) }
'''
SPACED = '''struct Point { x: i32, y: i32 = 3 }
const Limit: i32 = 10
fn add(a, b: i32, c: *const u8, rest: ...any) i32 {
  total: i32 = a + b * 2
  other := total - 1 // a-b stays in comments
  if total != other && a <= b { total += 1 }
  p := Point{ x: 1, y: total % -4 }
  q := &p
  _ = "x:=y+1"
  _ = q.x >> 1
  return total * -other + p.x
}
fn main() { _ = add(1, 2, nil) }
'''

BRACES = '''struct P{x: i32}
enum E{A, B}
fn read() i32!E{
  return 1
}
fn main(){
  p := P{x: 1}
  empty := P{}
  _ = empty
  if (p.x > 2) {
    return
  }
  if(p.x > 3){
    return
  }
  for ( p.x < 0 ) {
  }
  if (read() catch 0) == 1 {
  }
  if (P{x: 1}.x == 1) {
  }
  if #wrapping(p.x + 1) == 0 {
  }
  case p.x{
    1 => {}
    _ => {return}
  }
}
'''
BRACED = '''struct P { x: i32 }
enum E { A, B }
fn read() i32!E {
  return 1
}
fn main() {
  p := P{ x: 1 }
  empty := P{}
  _ = empty
  if p.x > 2 { return }
  if p.x > 3 { return }
  for p.x < 0 {
  }
  if (read() catch 0) == 1 {
  }
  if (P{ x: 1 }.x == 1) {
  }
  if #wrapping(p.x + 1) == 0 {
  }
  case p.x {
    1 => {}
    _ => { return }
  }
}
'''
# A call, struct or array literal nested in a split argument list indents
# one level past the line that opens it, and its closer lines up with that line.
NESTED = '''struct Point { x: i64, y: i64 }
fn pair(a: i64, b: i64) i64 { return a + b }
fn sum(values: []const i64) i64 {
  total: i64 = 0
  for v in values { total += v }
  return total
}
fn x_of(p: Point) i64 { return p.x }
fn make() i64 {
return pair(
1,
pair(
2,
pair(
3,
4,
),
),
)
}
fn main() {
total := pair(
pair(
1,
2,
),
x_of(
Point{
x: 3,
y: 4,
},
),
)
listed := pair(
sum(
[
1,
2,
],
),
5,
)
_ = pair(
pair(1,
2),
3)
if total + listed + make() != 24 {
#panic("sum")
}
}
'''
NESTED_EXPECTED = '''struct Point { x: i64, y: i64 }
fn pair(a: i64, b: i64) i64 { return a + b }
fn sum(values: []const i64) i64 {
  total: i64 = 0
  for v in values { total += v }
  return total
}
fn x_of(p: Point) i64 { return p.x }
fn make() i64 {
  return pair(
    1,
    pair(
      2,
      pair(
        3,
        4,
      ),
    ),
  )
}
fn main() {
  total := pair(
    pair(
      1,
      2,
    ),
    x_of(
      Point{
        x: 3,
        y: 4,
      },
    ),
  )
  listed := pair(
    sum(
      [
        1,
        2,
      ],
    ),
    5,
  )
  _ = pair(
    pair(1,
      2),
    3)
  if total + listed + make() != 24 {
    #panic("sum")
  }
}
'''
DIFF_BEFORE = ''.join(f'// line {n}\n' for n in range(1, 9)) + 'fn main(){\n}\n' + ''.join(f'// tail {n}\n' for n in range(1, 9))
DIFF_HUNK = '''@@ -6,7 +6,7 @@
 // line 6
 // line 7
 // line 8
-fn main(){
+fn main() {
 }
 // tail 1
 // tail 2
'''

with tempfile.TemporaryDirectory(prefix='dyn-formatter-') as temporary:
    work = Path(temporary)
    project = work / 'messy'
    project.mkdir()
    (project / 'main.dyn').write_text(MESSY)
    assert fmt(project, '--check').returncode == 1
    assert fmt(project).returncode == 0
    formatted = (project / 'main.dyn').read_text()
    assert formatted == EXPECTED, formatted
    assert fmt(project, '--check').returncode == 0
    built = subprocess.run([DYN, 'build', str(project), '--quiet', '--no-cache', '--output', str(work / 'program')],
                           capture_output=True, text=True, timeout=120)
    assert built.returncode == 0, built.stderr
    assert subprocess.run([str(work / 'program')], timeout=10).returncode == 0

    # Binary operators, assignments and := get a space on each side, a declared
    # name one after its colon. Unary operators, pointer types, generics,
    # strings and comments keep their text.
    spacing = work / 'spacing'
    spacing.mkdir()
    (spacing / 'main.dyn').write_text(SPACING)
    assert fmt(spacing).returncode == 0
    assert (spacing / 'main.dyn').read_text() == SPACED, (spacing / 'main.dyn').read_text()
    assert fmt(spacing, '--check').returncode == 0
    assert subprocess.run([DYN, 'check', str(spacing), '--quiet'], capture_output=True).returncode == 0

    # A space before a block's or declaration's brace and inside a struct
    # literal's; parentheses around a whole condition go unless the
    # condition needs them (a catch, a struct literal).
    braces = work / 'braces'
    braces.mkdir()
    (braces / 'main.dyn').write_text(BRACES)
    assert subprocess.run([DYN, 'check', str(braces), '--quiet'], capture_output=True).returncode == 0
    assert fmt(braces).returncode == 0
    assert (braces / 'main.dyn').read_text() == BRACED, (braces / 'main.dyn').read_text()
    assert fmt(braces, '--check').returncode == 0
    checked = subprocess.run([DYN, 'check', str(braces), '--quiet'], capture_output=True, text=True)
    assert checked.returncode == 0, checked.stderr

    # Nested split argument lists: each level adds two spaces.
    nested = work / 'nested'
    nested.mkdir()
    (nested / 'main.dyn').write_text(NESTED)
    assert fmt(nested).returncode == 0
    assert (nested / 'main.dyn').read_text() == NESTED_EXPECTED, (nested / 'main.dyn').read_text()
    assert fmt(nested, '--check').returncode == 0
    built = subprocess.run([DYN, 'build', str(nested), '--quiet', '--no-cache', '--output', str(work / 'nested-program')],
                           capture_output=True, text=True, timeout=120)
    assert built.returncode == 0, built.stderr
    assert subprocess.run([str(work / 'nested-program')], timeout=10).returncode == 0

    # --diff prints unified hunks with three lines of context.
    diffed = work / 'diffed'
    diffed.mkdir()
    (diffed / 'main.dyn').write_text(DIFF_BEFORE)
    shown = fmt(diffed, '--diff')
    assert shown.returncode == 1, shown.stderr
    path = str(diffed / 'main.dyn')
    assert shown.stdout == f'--- {path}\n+++ {path}\n' + DIFF_HUNK, shown.stdout
    assert (diffed / 'main.dyn').read_text() == DIFF_BEFORE

    # Every std, runtime and vendor module stays formatted. Flattening their
    # indentation and reformatting reproduces them exactly, keeping comments.
    directories = sorted({path.parent for top in ('core', 'heap', 'std', 'runtime', 'vendor')
                          for path in (ROOT / top).rglob('*.dyn')})
    for index, directory in enumerate(directories):
        check = fmt(directory, '--check')
        assert check.returncode == 0, (directory, check.stderr)
        copy = work / str(index)
        shutil.copytree(directory, copy)
        originals = {path.name: path.read_text() for path in copy.glob('*.dyn')}
        for path in copy.glob('*.dyn'):
            text = originals[path.name]
            # Block comment interiors keep their own indentation, so only flatten code lines.
            flattened, inside = [], False
            for line in text.split('\n'):
                flattened.append(line if inside else '      ' + line.lstrip(' '))
                if '/*' in line and '*/' not in line.split('/*', 1)[1]:
                    inside = True
                elif '*/' in line:
                    inside = False
            path.write_text('\n'.join(flattened))
        assert fmt(copy).returncode == 0
        for path in copy.glob('*.dyn'):
            again = path.read_text()
            assert again == originals[path.name], (directory / path.name)
            assert comments(again) == comments(originals[path.name]), (directory / path.name)
print(f'PASS dyn fmt indentation, idempotence and comments; {len(directories)} std/runtime/vendor modules formatted')
