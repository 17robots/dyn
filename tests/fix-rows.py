#!/usr/bin/env python3
"""`dyn fix` rows beyond module and member moves (docs/guide/stability.md):

  - renamed struct fields and enum variants (src/renamed_members.inc), in
    field reads, struct literals, qualified
    variants and .Variant shorthand;
  - calls whose shape changed (pattern_apis): the call is rewritten from a
    template, with $1.. for its arguments, $T for its type argument and $&1
    for an argument without its leading &;
  - `try` and `catch` on a call that can no longer fail lose the handler;
  - Enum.Variant becomes .Variant where exactly that enum is expected
    (rule 5), and `_ = f()` of a call that returns nothing becomes `f()`, so
    one spelling remains. check never reports these two.

DYN_TEST_MOVES adds rows for this test alone (see tests/moved-modules.py):

  field|MODULE|TYPE|OLD|NEW
  variant|MODULE|TYPE|OLD|NEW
  pattern|MODULE|MEMBER|ARGUMENTS|PATTERN|HINT"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
MOVES = '\n'.join([
    'pattern|core/math|old_wrap|2|#wrapping($1 + $2)|use #wrapping(a + b)',
    'pattern|core/math|old_max|0|#max($T)|use #max(T)',
    'pattern|core/text/scanner|old_done|1|$&1.ended|read scanner.ended',
    'field|heap/encoding/json|Value|oldkind|kind',
    'variant|heap/encoding/json|Kind|Gone|Missing',
])
ENV = dict(os.environ, DYN_SDK=str(ROOT), DYN_TEST_MOVES=MOVES)


def run(*arguments, env=ENV):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=120, env=env)


SOURCE = '''use "core/math"
use "core/text/scanner"
use "heap/encoding/json"
use "heap/io"

enum Color { Red, Green }
enum Shape { Dot(i32), Line }

fn quiet() {}

fn pick(c: Color) Color {
  return Color.Red
}

fn work(n: i32) !io.IoErr {
  try quiet()
  if n > 2 { fail io.IoErr.NotFound }
}

fn main() {
  a: u32 = 4
  b := math.old_wrap(a, #cast(u32, 9))
  c := math.old_max<i64>()
  text := scanner.scanner("x")
  ended := scanner.old_done(&text)
  v: json.Value
  v.oldkind = json.Kind.Gone
  k := json.Value{oldkind: .Gone}
  quiet() catch {}
  _ = quiet()
  color: Color = Color.Green
  other := Color.Red
  shape: Shape = Shape.Dot(3)
  if color == Color.Green { color = Color.Red }
  case pick(color) {
    Color.Red => { io.println("r") }
    Color.Green => { io.println("g") }
  }
  work(3) catch err {
    case err {
      io.IoErr.NotFound => { io.println("nf") }
      _ => {}
    }
  }
  _ = other
  _ = shape
  io.println("{} {} {} {} {}", b, c, ended, v.kind == json.Kind.Missing, k.kind == json.Kind.Missing)
}
'''
FIXED = '''use "core/math"
use "core/text/scanner"
use "heap/encoding/json"
use "heap/io"

enum Color { Red, Green }
enum Shape { Dot(i32), Line }

fn quiet() {}

fn pick(c: Color) Color {
  return .Red
}

fn work(n: i32) !io.IoErr {
  quiet()
  if n > 2 { fail .NotFound }
}

fn main() {
  a: u32 = 4
  b := #wrapping(a + #cast(u32, 9))
  c := #max(i64)
  text := scanner.scanner("x")
  ended := text.ended
  v: json.Value
  v.kind = .Missing
  k := json.Value{kind: .Missing}
  quiet()
  quiet()
  color: Color = .Green
  other := Color.Red
  shape: Shape = .Dot(3)
  if color == .Green { color = .Red }
  case pick(color) {
    .Red => { io.println("r") }
    .Green => { io.println("g") }
  }
  work(3) catch err {
    case err {
      .NotFound => { io.println("nf") }
      _ => {}
    }
  }
  _ = other
  _ = shape
  io.println("{} {} {} {} {}", b, c, ended, v.kind == .Missing, k.kind == .Missing)
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-fix-rows-') as temporary:
    directory = Path(temporary) / 'rows'
    directory.mkdir()
    main = directory / 'main.dyn'
    main.write_text(SOURCE)
    checked = run('check', str(directory))
    assert checked.returncode == 1, checked.stderr
    for expected in (
            "error: 'math.old_wrap' was removed: use #wrapping(a + b)",
            " fix: replace 'math.old_wrap(a, #cast(u32, 9))' with '#wrapping(a + #cast(u32, 9))'",
            " fix: replace 'math.old_max<i64>()' with '#max(i64)'",
            " fix: replace 'scanner.old_done(&text)' with 'text.ended'"):
        assert expected in checked.stderr, (expected, checked.stderr)
    # Type errors come once the module references resolve.
    staged = SOURCE.replace('math.old_wrap(a, #cast(u32, 9))', '#wrapping(a + #cast(u32, 9))')
    staged = staged.replace('math.old_max<i64>()', '#max(i64)').replace('scanner.old_done(&text)', 'text.ended')
    main.write_text(staged)
    checked = run('check', str(directory))
    assert checked.returncode == 1, checked.stderr
    for expected in (
            "error: field 'oldkind' of Value was renamed 'kind'",
            "error: variant 'Gone' of Kind was renamed 'Missing'",
            "error: 'try' requires a fallible expression",
            "error: 'catch' requires a fallible expression"):
        assert expected in checked.stderr, (expected, checked.stderr)
    # check never asks for the shorthand: both spellings are valid.
    assert '.Variant' not in checked.stderr and 'discards' not in checked.stderr, checked.stderr
    main.write_text(SOURCE)
    fixed = run('fix', str(directory))
    assert fixed.returncode == 0, fixed.stdout + fixed.stderr
    assert main.read_text() == FIXED, main.read_text()
    ran = run('run', '--quiet', str(directory))
    assert ran.returncode == 0 and ran.stdout == 'r\nnf\n13 9223372036854775807 false true true\n', ran.stdout + ran.stderr
    # Without the test rows the removed names are ordinary errors with no fix.
    main.write_text(SOURCE)
    plain = run('check', str(directory), env=dict(ENV, DYN_TEST_MOVES=''))
    assert "has no pub member 'old_wrap'" in plain.stderr, plain.stderr
    assert "renamed" not in plain.stderr, plain.stderr

    # A case on an error union names each enum, so its patterns stay whole.
    union = ('use "core/parse"\nuse "heap/io"\n\nfn work() !io.IoErr | parse.ParseErr {\n'
             '  fail io.IoErr.NotFound\n}\n\nfn main() {\n  work() catch err {\n    case err {\n'
             '      io.IoErr.NotFound => { io.println("nf") }\n      _ => {}\n    }\n  }\n}\n')
    main.write_text(union)
    fixed = run('fix', str(directory))
    assert fixed.returncode == 0, fixed.stdout + fixed.stderr
    assert main.read_text() == union.replace('fail io.IoErr.NotFound', 'fail .NotFound') or main.read_text() == union, main.read_text()
    assert '      io.IoErr.NotFound => {' in main.read_text(), main.read_text()

    # The shipped rows: an operand that is itself an operation keeps its
    # parentheses, so the meaning stays.
    main.write_text('use "core/math"\n\nfn main() {\n  a: u32 = 3\n  b := math.wrapping_mul(a, a + 1)\n'
                    '  c := math.max_value<u8>()\n  _ = b\n  _ = c\n}\n')
    fixed = run('fix', str(directory))
    assert fixed.returncode == 0, fixed.stdout + fixed.stderr
    assert '  b := #wrapping(a * (a + 1))\n  c := #max(u8)\n' in main.read_text(), main.read_text()

    # A pattern row applies only to a call with the arguments it names.
    main.write_text('use "core/math"\n\nfn main() {\n  _ = math.old_wrap(1)\n}\n')
    checked = run('check', str(directory))
    assert "error: 'math.old_wrap' was removed: use #wrapping(a + b)" in checked.stderr, checked.stderr
    assert ' fix:' not in checked.stderr, checked.stderr
    # A moved type in a struct literal moves too, and a file with no use yet
    # gets its use after a leading #target line.
    main.write_text('use "std/net"\n\nfn main() {\n  a := net.Address{}\n  _ = a\n  _ = helper()\n}\n')
    helper = directory / 'helper.dyn'
    helper.write_text('#target(pointer_bits: 64)\nfn helper() i16 {\n  return net.PollReadable\n}\n')
    fixed = run('fix', str(directory))
    assert fixed.returncode == 0, fixed.stdout + fixed.stderr
    assert '  a := socket.Address{}\n' in main.read_text(), main.read_text()
    assert helper.read_text().startswith('#target(pointer_bits: 64)\nuse "std/net/socket"\nfn helper'), helper.read_text()
    assert run('check', str(directory)).returncode == 0
    helper.unlink()
print('PASS fix rows')
