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
  pattern|MODULE|MEMBER|ARGUMENTS|PATTERN|HINT|TO_MODULE

TO_MODULE (may be empty) names the module $M stands for; the fix adds its
`use` when the file lacks one. The real std/sync atomic and mem.clear rows
are checked at the end."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
MOVES = '\n'.join([
    'pattern|core/math|old_wrap|2|#wrapping($1 + $2)|use #wrapping(a + b)|',
    'pattern|core/math|old_max|0|#max($T)|use #max(T)|',
    'pattern|core/text/scanner|old_done|1|$&1.ended|read scanner.ended|',
    'field|heap/encoding/json|Value|oldkind|kind',
    'variant|heap/encoding/json|Kind|Gone|Missing',
])
ENV = dict(os.environ, DYN_SDK=str(ROOT), DYN_TEST_MOVES=MOVES)


def run(*arguments, env=ENV):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=120, env=env)


SOURCE = '''use "core/math"
use "core/text/scanner"
use "heap/encoding/json"
use "core/io"
use "std/console"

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
    Color.Red => { console.println("r") }
    Color.Green => { console.println("g") }
  }
  work(3) catch err {
    case err {
      io.IoErr.NotFound => { console.println("nf") }
      _ => {}
    }
  }
  _ = other
  _ = shape
  console.println("{} {} {} {} {}", b, c, ended, v.kind == json.Kind.Missing, k.kind == json.Kind.Missing)
}
'''
FIXED = '''use "core/math"
use "core/text/scanner"
use "heap/encoding/json"
use "core/io"
use "std/console"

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
    .Red => { console.println("r") }
    .Green => { console.println("g") }
  }
  work(3) catch err {
    case err {
      .NotFound => { console.println("nf") }
      _ => {}
    }
  }
  _ = other
  _ = shape
  console.println("{} {} {} {} {}", b, c, ended, v.kind == .Missing, k.kind == .Missing)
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
    union = ('use "core/parse"\nuse "core/io"\nuse "std/console"\n\nfn work() !io.IoErr | parse.ParseErr {\n'
             '  fail io.IoErr.NotFound\n}\n\nfn main() {\n  work() catch err {\n    case err {\n'
             '      io.IoErr.NotFound => { console.println("nf") }\n      _ => {}\n    }\n  }\n}\n')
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
    # std/sync's atomic operations: the call names SeqCst, and the file gets
    # `use "core/sync/atomic"` once, beside its other uses. A file that
    # already imports the module under another name keeps that name.
    main.write_text('use "core/io"\nuse "std/console"\nuse "std/sync"\n\nfn main() {\n  cell := sync.atomic_u32(1)\n'
                    '  wide := sync.atomic_u64(2)\n  sync.store_u32(&cell, 5)\n  old := sync.fetch_add_u32(&cell, 2)\n'
                    '  swapped := sync.compare_exchange_u32(&cell, 7, 9)\n  was := sync.exchange_u64(&wide, 4)\n'
                    '  _ = sync.fetch_add_u64(&wide, 1)\n'
                    '  console.println("{} {} {} {} {}", old, swapped, sync.load_u32(&cell), was, sync.load_u64(&wide))\n}\n')
    fixed = run('fix', str(directory))
    assert fixed.returncode == 0, fixed.stdout + fixed.stderr
    text = main.read_text()
    assert text.count('use "core/sync/atomic"\n') == 1, text
    for expected in (
            '  cell := atomic.atomic_u32(1)\n',
            '  atomic.store_u32(&cell, 5, atomic.SeqCst)\n',
            '  old := atomic.fetch_add_u32(&cell, 2, atomic.SeqCst)\n',
            '  swapped := atomic.compare_exchange_u32(&cell, 7, 9, atomic.SeqCst)\n',
            '  was := atomic.exchange_u64(&wide, 4, atomic.SeqCst)\n',
            '  _ = atomic.fetch_add_u64(&wide, 1, atomic.SeqCst)\n',
            'atomic.load_u32(&cell, atomic.SeqCst), was, atomic.load_u64(&wide, atomic.SeqCst))'):
        assert expected in text, (expected, text)
    assert 'sync.' not in text, text
    ran = run('run', '--quiet', str(directory))
    assert ran.returncode == 0 and ran.stdout == '5 true 9 2 5\n', ran.stdout + ran.stderr
    aliased = ('use at "core/sync/atomic"\nuse "std/sync"\n\ncell: at.AtomicU32\n\nfn main() {\n'
               '  sync.store_u32(&cell, 1)\n}\n')
    main.write_text(aliased)
    fixed = run('fix', str(directory))
    assert fixed.returncode == 0, fixed.stdout + fixed.stderr
    assert '  at.store_u32(&cell, 1, at.SeqCst)\n' in main.read_text(), main.read_text()
    assert main.read_text().count('core/sync/atomic') == 1, main.read_text()
    # A local named atomic: the hint alone, no rewrite.
    taken = 'use "std/sync"\n\nfn main() {\n  atomic := 3\n  cell := sync.atomic_u32(1)\n  sync.store_u32(&cell, 1)\n  _ = atomic\n}\n'
    main.write_text(taken)
    checked = run('check', str(directory))
    assert "'sync.store_u32' was removed: moved to core/sync/atomic: write atomic.store_u32(cell, value, atomic.SeqCst)" in checked.stderr, checked.stderr
    assert "with 'atomic.store_u32" not in checked.stderr, checked.stderr

    # mem.clear(p) is #init(p).
    main.write_text('use "core/io"\nuse "std/console"\nuse "heap/mem"\n\nstruct Pair { a: i32, b: i32 }\n\nfn main() {\n'
                    '  p := Pair{ a: 1, b: 2 }\n  mem.clear(&p)\n  console.println("{} {}", p.a, p.b)\n}\n')
    fixed = run('fix', str(directory))
    assert fixed.returncode == 0, fixed.stdout + fixed.stderr
    assert '  #init(&p)\n' in main.read_text(), main.read_text()
    ran = run('run', '--quiet', str(directory))
    assert ran.returncode == 0 and ran.stdout == '0 0\n', ran.stdout + ran.stderr

    # Containers own their memory: make takes no arena. The array row
    # rewrites to make_in; the map row, with two type arguments, only hints.
    # init is gone and names its replacement.
    main.write_text('use "heap/container/map"\nuse arr "heap/container/array"\nuse "std/console"\nuse "heap/mem"\n\n'
                    'fn main() {\n  arena := mem.arena_alloc(0)\n  m := map.make<u64, u64>(arena)\n'
                    '  a := arr.make<u8>(arena)\n  b: arr.Array<u8>\n  arr.init(&b, arena, 4)\n'
                    '  map.insert(&m, 1, 2)\n  arr.push(&a, 5)\n'
                    '  console.println("{} {}", m.count, a.items.len)\n}\n')
    checked = run('check', str(directory))
    assert checked.returncode == 1, checked.stderr
    for expected in (
            "error: 'map.make' takes different arguments now: maps own their memory now: map.make<K, V>() takes "
            "OS pages, map.make_in<K, V>(arena) takes blocks from arena",
            "error: 'arr.make' takes different arguments now: arrays own their memory now",
            " fix: replace 'arr.make<u8>(arena)' with 'arr.make_in<u8>(arena)'",
            "'arr.init' was removed: arrays own their memory now: a := array.make<T>(), or array.make_in<T>(arena)"):
        assert expected in checked.stderr, (expected, checked.stderr)
    assert checked.stderr.count('error:') == 3, checked.stderr
    fixed = run('fix', str(directory))
    assert 'arr.make_in<u8>(arena)' in main.read_text(), main.read_text()
    main.write_text(main.read_text().replace('map.make<u64, u64>(arena)', 'map.make_in<u64, u64>(arena)')
                    .replace('  b: arr.Array<u8>\n  arr.init(&b, arena, 4)\n', ''))
    ran = run('run', '--quiet', str(directory))
    assert ran.returncode == 0 and ran.stdout == '1 1\n', ran.stdout + ran.stderr
print('PASS fix rows')
