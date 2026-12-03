#!/usr/bin/env python3
"""Type parameters: inference, explicit type arguments, instances across
modules, diagnostics, and cache reuse when generic bodies or callers change."""
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT/'build/dyn-release')).resolve())

UTIL = '''pub struct Pair { a: i64, b: i64 }

fn helper(x: usize) usize {
  return x * 2
}

pub fn double_size<T>() usize {
  return helper(#sizeof(T))
}

pub fn fill<T>(items: []T, value: T) {
  for *item in items {
    item.* = value
  }
}

pub fn largest<T>(items: []const T) T {
  best := items[0]
  for item in items {
    if item > best { best = item }
  }
  return best
}

pub fn min<T>(a, b: T) T {
  if a < b { return a }
  return b
}

pub fn swap<T>(a, b: *T) {
  t := a.*
  a.* = b.*
  b.* = t
}

pub fn zero<T>(value: *T) {
  empty: T
  value.* = empty
}

pub fn total<T>(items: []const T) T {
  sum: T = 0
  for item in items {
    sum += item
  }
  return sum
}

pub fn count_down<T>(n: T) T {
  if n == 0 { return 0 }
  return count_down(n - 1) + 1
}
'''

MAIN = '''use "core/io"
use "std/console"
use "util"

struct Cell { ch: u32, fg: u32 }

fn main() {
  out := console.stdout()
  cells: [3]Cell = [Cell{ch: 1}, Cell{ch: 2}, Cell{ch: 3}]
  util.fill(cells[..], Cell{ch: 9, fg: 1})
  io.println_to(out, "{} {}", cells[2].ch, cells[0].fg) catch {}
  io.println_to(out, "{} {} {}", util.double_size<Cell>(), util.double_size<util.Pair>(), util.double_size<*Cell>()) catch {}
  nums: [3]i32 = [4, -2, 11]
  io.println_to(out, "{} {}", util.largest(nums[..]), util.total(nums[..])) catch {}
  x: u32 = 7
  io.println_to(out, "{} {}", util.min(x, 3), util.min(2.5, 1.5)) catch {}
  a: i64 = 1
  b: i64 = 2
  util.swap(&a, &b)
  io.println_to(out, "{} {}", a, b) catch {}
  util.zero(&cells[1])
  io.println_to(out, "{} {}", cells[1].ch, util.count_down(5)) catch {}
}
'''
EXPECTED = '9 1\n16 32 16\n11 13\n3 1.5\n2 1\n0 5'

STD = '''use "core/io"
use "std/console"
use "heap/mem"
use "core/slice"
use "core/math"
use "core/sort"

struct Node { value: i32, next: *Node }

fn main() {
  out := console.stdout()
  backing: [4096]u8
  arena := mem.arena_from_buffer(backing[..])
  node := mem.push<Node>(arena)
  nodes := mem.push_array<Node>(arena, 4)
  nodes[3].value = 7
  node.value = 9
  #init(node)
  one := mem.push<i64>(arena)
  many := mem.push_array<u16>(arena, 3)
  bytes := mem.push_bytes(arena, 8)
  slice.fill(bytes, 5)
  io.println_to(out, "{} {} {} {} {}", node.value, nodes[3].value, one.*, many[2], bytes[7]) catch {}
  xs: [4]i32 = [1, 2, 3, 4]
  _ = slice.move(xs[1..], xs[..3])
  slice.swap(&xs[0], &xs[3])
  slice.zero(nodes)
  io.println_to(out, "{} {} {} {}", xs[0], xs[3], slice.equal(xs[1..3], xs[2..4]), nodes[3].value) catch {}
  x: u32 = 7
  io.println_to(out, "{} {} {} {} {}", math.min(x, 3), math.max(2.5, 4.0), math.clamp(15, 0, 10), math.abs(-4), math.narrow<u8>(200)) catch {}
  big: [40]i64
  for i in 0..40 { big[i] = #cast(i64, ((i * 37) % 40)) - 20 }
  sort.sort(big[..])
  small: [5]f32 = [3.0, 1.0, 2.0, 5.0, 4.0]
  sort.sort(small[..])
  io.println_to(out, "{} {} {} {} {}", big[0], big[39], small[4], sort.search(big[..], 7) catch big.len,
    (sort.search(big[..], 7) catch big.len) < big.len) catch {}
}
'''
STD_EXPECTED = '0 7 0 0 5\n3 1 false 0\n3 4 10 4 200\n-20 19 5 27 true'
STD_ERRORS = {
    'in instance min(Node) required here': '  _ = math.min(Node{}, Node{})',
}

PRELUDE = '''struct Rect { w: i32 }
fn min<T>(a, b: T) T {
  if a < b { return a }
  return b
}
fn make<T>() T {
  v: T
  return v
}
fn deep<T>(x: T) {
  deep(&x)
}
'''
ERRORS = {
    'aggregate values are not comparable': '  r := Rect{w: 1}\n  _ = min(r, r)',
    'in instance min(Rect) required here': '  r := Rect{w: 1}\n  _ = min(r, r)',
    'T is u64 from `x`, but this argument makes it i64': '  x: u64 = 1\n  y: i64 = 2\n  _ = min(x, y)',
    'function argument count mismatch': '  _ = make<i32>(3)',
    'cannot infer T from the arguments': '  _ = make()',
    'a generic function used as a value needs a function type': '  f := min',
    'generic instances nest too deeply': '  deep(1)',
}


def run(*args, env=None):
    return subprocess.run([DYN, *args], capture_output=True, text=True, timeout=300, env=env)


with tempfile.TemporaryDirectory(prefix='dyn-generics-') as temporary:
    root = Path(temporary)
    project = root/'project'
    (project/'util').mkdir(parents=True)
    (project/'util/util.dyn').write_text(UTIL)
    (project/'main.dyn').write_text(MAIN)
    for release in (False, True):
        output = project/('release' if release else 'debug')
        built = run('build', str(project), '--quiet', '--no-cache', '--output', str(output),
                    *(['--release'] if release else []))
        assert built.returncode == 0, built.stderr
        result = subprocess.run([str(output)], capture_output=True, text=True, timeout=30)
        assert result.stdout.strip() == EXPECTED, (release, result.stdout, result.stderr)

    for message, body in ERRORS.items():
        case = root/'errors'
        case.mkdir(exist_ok=True)
        (case/'main.dyn').write_text(PRELUDE + 'fn main() {\n' + body + '\n}\n')
        checked = run('check', str(case))
        assert checked.returncode != 0 and message in checked.stderr, (message, checked.stderr)

    # The chain of instance notes follows the calls that made each instance:
    # map_put has three instances on one source span, and the note names the
    # call that required the failing one, not the first.
    case = root/'chain'
    case.mkdir()
    (case/'main.dyn').write_text('struct Point { x: i32, y: i32 }\nfn key_hash<K>(key: K) u64 {\n'
                                 '  return #cast(u64, key)\n}\nfn map_put<K, V>(key: K, value: V) u64 {\n'
                                 '  _ = value\n  return key_hash(key)\n}\nfn main() {\n  _ = map_put(1.5, 2)\n'
                                 '  _ = map_put(7, 2)\n  _ = map_put(Point{x: 1, y: 2}, 2)\n}\n')
    checked = run('check', str(case))
    notes = [line.split('main.dyn:', 1)[1] for line in checked.stderr.splitlines() if ': note: ' in line]
    assert notes == ['7:10: note: in instance key_hash(Point) required here',
                     '12:7: note: in instance map_put(Point, i32) required here'], checked.stderr

    case = root/'repeated'
    case.mkdir()
    (case/'main.dyn').write_text('fn same<T>(a: T, b: T) T {\n  return a\n}\nfn main() {\n  _ = same(1, 2)\n}\n')
    checked = run('check', str(case))
    assert checked.returncode == 0, checked.stderr
    (case/'main.dyn').write_text('fn same(a: $T, b: T) T {\n  return a\n}\nfn main() {\n  _ = same(1, 2)\n}\n')
    checked = run('check', str(case))
    assert checked.returncode != 0 and '$T generics were removed' in checked.stderr, checked.stderr

    # A generic body edit changes the output; a new instance does too.
    env = dict(os.environ, DYN_CACHE_DIR=str(root/'cache'))
    output = project/'cached'
    def build_and_run():
        built = run('build', str(project), '--quiet', '--output', str(output), env=env)
        assert built.returncode == 0, built.stderr
        return subprocess.run([str(output)], capture_output=True, text=True, timeout=30).stdout.strip()
    assert build_and_run() == EXPECTED
    util = project/'util/util.dyn'
    util.write_text(UTIL.replace('return helper(#sizeof(T))', 'return helper(#sizeof(T)) + 1'))
    assert build_and_run().splitlines()[1] == '17 33 17'
    main = project/'main.dyn'
    main.write_text(MAIN.replace('util.min(2.5, 1.5)', 'util.min(#cast(i8, 2), 1)'))
    assert build_and_run().splitlines()[3] == '3 1'

    # In a module split into chunks, an instance lives in its generic's chunk.
    # A new instance or a generic body edit must not reuse a stale chunk.
    big = root/'big'
    big.mkdir()
    def filler(prefix):
        return ''.join(f'fn {prefix}_{i}(x: i64) i64 {{\n  return x + {i}\n}}\n' for i in range(400))
    (big/'part0.dyn').write_text('fn pick<T>(a, b: T) T {\n  return a + b\n}\n' + filler('p0'))
    for n in range(1, 8):
        (big/f'part{n}.dyn').write_text(f'fn value{n}() i64 {{\n  return {n}\n}}\n' + filler(f'p{n}'))
    (big/'part3.dyn').write_text('fn value3() i64 {\n  return pick(1, 2)\n}\n' + filler('p3'))
    (big/'main.dyn').write_text('use "core/io"\nuse "std/console"\nfn main() {\n  total := ' +
                                ' + '.join(f'value{n}()' for n in range(1, 8)) +
                                '\n  console.println("{}", total)\n}\n')
    def build_big():
        # Native whole-program caching must never reuse stale generic instances.
        built = subprocess.run([DYN, 'build', str(big), '--verbose', '--backend', 'native', '--output', str(big/'program')],
                               capture_output=True, text=True, timeout=300, env=env)
        assert built.returncode == 0, built.stderr
        out = subprocess.run([str(big/'program')], capture_output=True, text=True, timeout=30)
        return int(out.stdout), built.stderr.count('cached module')
    assert build_big()[0] == 28
    (big/'part5.dyn').write_text('fn value5() i64 {\n  return #cast(i64, pick(#cast(i32, 2), 3))\n}\n' + filler('p5'))
    total, cached = build_big()
    assert total == 28 , (total, cached)
    part0 = big/'part0.dyn'
    part0.write_text(part0.read_text().replace('return a + b', 'return a + b + 1'))
    total, cached = build_big()
    assert total == 30 , (total, cached)

    # Generic std helpers over integer, float, struct and slice types.
    std = root/'std-helpers'
    std.mkdir()
    (std/'main.dyn').write_text(STD)
    for release in (False, True):
        output = std/('release' if release else 'debug')
        built = run('build', str(std), '--quiet', '--no-cache', '--output', str(output),
                    *(['--release'] if release else []))
        assert built.returncode == 0, built.stderr
        result = subprocess.run([str(output)], capture_output=True, text=True, timeout=30)
        assert result.stdout.strip() == STD_EXPECTED, (release, result.stdout, result.stderr)
    for message, body in STD_ERRORS.items():
        (std/'main.dyn').write_text('use "heap/mem"\nuse "core/math"\nstruct Node { value: i32 }\nfn main() {\n' + body + '\n}\n')
        checked = run('check', str(std))
        assert checked.returncode != 0 and message in checked.stderr, (message, checked.stderr)
    (std/'main.dyn').write_text('use "core/math"\nfn main() {\n  _ = math.narrow<u8>(300)\n}\n')
    result = run('run', str(std))
    assert result.returncode != 0 and 'at core.math.narrow.u8.i32 (' in result.stderr, result.stderr

print('PASS generics: inference, type arguments, cross-module instances, diagnostics, cache, std helpers')
