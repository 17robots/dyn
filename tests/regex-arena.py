#!/usr/bin/env python3
"""Arena-owned Thompson regexes; deterministic Python-re subset differential."""
import json
import os
from pathlib import Path
import random
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve()
rng = random.Random(7391)
cases = [('a{0}', ''), ('(a)*', 'aaaa'), ('(a*)a', 'aaaa'),
         ('(a)b|(a)c', 'ac'), ('(a|aa)*b', 'a' * 16),
         ('(a){200}', 'a' * 200), ('(a?)*b', 'aaab')]
for _ in range(160):
    atom = rng.choice(['a', 'b', '[ab]', '[^b]', '.', '(ab|a)', '(a|b)'])
    pattern = rng.choice(['', '^']) + atom + rng.choice(['', '*', '+', '?', '{0}', '{2}', '{1,3}', '{2,}']) + rng.choice(['', 'b', '$'])
    text = ''.join(rng.choice('abc') for _ in range(rng.randrange(15)))
    cases.append((pattern, text))
checks = []
for index, (pattern, text) in enumerate(cases):
    match = re.search(pattern, text)
    expected = 'false' if match is None else 'true'
    span = '' if match is None else f' && r.start == {match.start()} && r.end == {match.end()}'
    checks.append(f'''if true {{
    p := compile(arena, {json.dumps(pattern)})
    require(p.failure.kind == Kind.Ok, "compile {index}")
    before := mem.arena_used(arena)
    for repeat in 0..3 {{
      found := true
      r := regex.find(p.value, {json.dumps(text)}) catch regex.Match{{}}
      if r.start == 0 && r.end == 0 && !regex.matches(p.value, {json.dumps(text)}) {{ found = false }}
      require(found == {expected}{span}, "case {index}")
      require(mem.arena_used(arena) == before, "match allocated")
    }}
  }}''')
source = '''use regex "heap/text/regex"
use mem "heap/mem"
use parse "core/parse"
fn require(ok: bool, message: []const u8) { if !ok { #panic(message) } }
enum Kind { Ok, InvalidInput, Capacity, Unsupported }
struct Failure { kind: Kind, offset: usize }
fn failure_of(err: parse.ParseErr) Failure {
 case err {
  .Invalid(at) => { return Failure{ kind: Kind.InvalidInput, offset: at } }
  .TooLarge(at) => { return Failure{ kind: Kind.Capacity, offset: at } }
  .Unsupported(at) => { return Failure{ kind: Kind.Unsupported, offset: at } }
 }
}
fn find(program: regex.Program, text: []const u8) regex.Match {
  return regex.find(program, text) catch { #panic("no match") }
}
fn misses(program: regex.Program, text: []const u8) bool {
  _ = regex.find(program, text) catch { return true }
  return false
}
struct Compiled { value: regex.Program, offset: usize, failure: Failure }
fn compile(arena: *mem.Arena, pattern: []const u8) Compiled {
  value := regex.compile(arena, pattern) catch err {
    failure := failure_of(err)
    return Compiled{ offset: failure.offset, failure: failure }
  }
  return Compiled{ value: value }
}
fn main() {
  arena := mem.arena_alloc(0)
  defer { mem.arena_release(arena) }
  pattern: [3]u8 = ['a', '+', 'b']
  first := compile(arena, pattern[..])
  second := compile(arena, "b+")
  pattern[0] = 'z'
  require(first.failure.kind == Kind.Ok && second.failure.kind == Kind.Ok && regex.matches(first.value, "aaab") && regex.matches(second.value, "bbb"), "independent owned patterns")
  invalid_program: regex.Program
  require(!regex.matches(invalid_program, "a"), "zero program matches nothing")
  mark := mem.arena_used(arena)
''' + '\n'.join(
    f'  bad{n} := compile(arena, {json.dumps(pattern)} )\n'
    f'  require(bad{n}.failure.kind == Kind.InvalidInput && bad{n}.offset == {offset}, "invalid offset {n}")\n'
    for n, (pattern, offset) in enumerate([('(', 0), ('ab)', 2), ('ab[', 2), ('ab\\', 2), ('a**', 2), ('a{2,1}', 1), ('', 0), ('a{18446744073709551616}', 1), ('(' * 129 + 'a' + ')' * 129, 128)])
) + '''
  require(mem.arena_used(arena) == mark, "invalid allocated")
  captured := compile(arena, "(a)b|(a)c")
  one := find(captured.value, "ac")
  require(one.captures[0].start == 0 && one.captures[0].end == 0 && one.captures[1].end == 1, "captures")
  require(misses(captured.value, "zz"), "miss")
  require(captured.value.captures[1].end == 0, "capture clear")
  backing: [32768]u8
  for i in 0..backing.len { backing[i] = 255 }
  fixed := mem.arena_from_buffer(backing[..])
  fixed_program := compile(fixed, "(a)*")
  require(fixed_program.failure.kind == Kind.Ok && find(fixed_program.value, "aaa").captures[0].start == 2, "dirty backing zero initialization")
  long_program := compile(arena, "^(a)*$")
  long_text := mem.push_array<u8>(arena, 100000)
  for i in 0..long_text.len { long_text[i] = 'a' }
  long_result := find(long_program.value, long_text)
  require(long_result.end == 100000 && long_result.captures[0].start == 99999, "long Thompson repetition")
  iter_program := compile(arena, "(a+)")
  iter := regex.iterator(iter_program.value, "aa baa")
  x := regex.next(&iter)
  require(x.start == 0 && x.end == 2 && !iter.ended, "iterator first")
  y := regex.next(&iter)
  require(y.start == 4 && y.captures[0].start == 4 && !iter.ended, "iterator capture offset")
  _ = regex.next(&iter)
  require(iter.ended, "iterator ended")
  anchored := compile(arena, "^a")
  anchored_iter := regex.iterator(anchored.value, "aa")
  first_anchored := regex.next(&anchored_iter)
  require(first_anchored.end == 1 && !anchored_iter.ended, "iterator anchor first")
  _ = regex.next(&anchored_iter)
  require(anchored_iter.ended, "iterator absolute anchors")
''' + '\n'.join(checks) + '\n}\n'
with tempfile.TemporaryDirectory(prefix='dyn-regex-arena-') as temporary:
    work = Path(temporary)
    main = work / 'main'
    main.mkdir()
    (main / 'main.dyn').write_text(source)
    small = work / 'capacity'
    small.mkdir()
    (small / 'main.dyn').write_text('''use mem "heap/mem"
use regex "heap/text/regex"
fn main() {
  backing: [8+mem.ArenaBufferOverhead]u8
  pad := (16-(#cast(usize,&backing[0])&15))&15
  arena := mem.arena_from_buffer(backing[pad..pad+mem.ArenaHeader+8])
  _ = regex.compile(arena, "abc") catch { #panic("compile failed") }
}
''')
    for mode in ('--debug', '--release'):
        for project, success in ((main, True), (small, False)):
            output = work / 'out'
            subprocess.run([str(DYN), 'build', str(project), '--no-cache', '--quiet', '--output', str(output), mode], cwd=ROOT, check=True, timeout=120)
            result = subprocess.run([str(output)], capture_output=True, timeout=30)
            assert (result.returncode == 0 if success else result.returncode == 101 and b'arena exhausted' in result.stderr), (mode, project.name, result.stdout, result.stderr)
print(f'PASS regex arena ownership, invalid offsets, capacity panic, zero init, reuse, captures, iterator; {len(cases)} Python-re cases (debug/release)')
