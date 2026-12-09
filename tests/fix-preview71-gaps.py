#!/usr/bin/env python3
"""dyn fix moves the preview 70 code that porting real programs to preview 71
showed it missed, until the program builds with no hand edits:
- a builder append gives a builder made in the same function its arena;
- a builder made without one, or a struct literal that leaves out its builder
  field, gets the one arena in scope, under the file's name for heap/strings;
- a long multi-line append is rewritten too;
- array.make of an element that holds pointers becomes make_borrowing;
- the old thread spawns (stack or size second, context last) take
  SpawnOptions, and their isize entries return nothing;
- `return x` of a nocopy local moves it.
Calls already in the new shape are left alone. The fixed program runs: no
builder lacks its arena."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())
LONG = ', '.join(f'"{letter * 20}"' for letter in 'abcdefghijkl')
MAIN = '''use "heap/mem"
use text "heap/strings"
use "heap/container/array"
use "std/console"
use "std/thread"
use "std/thread/posix"

struct Node {
  name: []const u8,
  next: *Node,
}

struct Config {
  b: text.Builder,
  n: i32,
}

struct Item {
  id: i32,
}

fn work(context: *i32) isize {
  context.* += 1
  if context.* > 100 {
    return 1
  }
  return 0
}

fn tail(arena: *mem.Arena, out: *text.Builder) {
  text.append(arena, out, "!")
}

fn add(arena: *mem.Arena, config: *Config, bytes: []const u8) {
  text.append(arena, &config.b, bytes)
}

fn collect(arena: *mem.Arena) array.Array<Item> {
  out := array.make<Item>(arena)
  array.push(&out, Item{ id: 1 })
  return out
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  b := text.Builder{}
  text.append(arena, &b, "hi")
  text.append(
    arena,
    &b,
    text.format(arena, "{}{}{}{}{}{}{}{}{}{}{}{}", LONG),
  )
  tail(arena, &b)
  cfg := Config{}
  text.append(arena, &cfg.b, "x")
  other := Config{ n: 2 }
  text.append_byte(arena, &other.b, 'y')
  fixed: [1]u8 = [0]
  c := text.Builder{ storage: fixed[..] }
  if true {
    text.append(arena, &c, "zz")
  }
  helped := text.Builder{}
  tail(arena, &helped)
  through := Config{ n: 4 }
  add(arena, &through, "w")
  nodes := array.make<Node>(arena)
  counts := array.make<i32>(arena)
  items := collect(arena)
  stack := mem.push_array<u8>(arena, 65536)
  counter: i32 = 0
  t := thread.spawn(arena, stack[..], work, &counter) catch { return }
  thread.join(t) catch {}
  options := thread.SpawnOptions{}
  u := thread.spawn(arena, work, &counter, options) catch { return }
  thread.join(u) catch {}
  group := thread.scope(arena)
  thread.scope_spawn(&group, 64 * mem.KiB, work, &counter) catch { return }
  thread.scope_join(&group)
  p := posix.spawn<i32>(arena, 256 * mem.KiB, work, &counter) catch { return }
  posix.join(p) catch {}
  console.println("{} {} {} {} {} {} {} {} {} {}", text.len(&b), text.bytes(&cfg.b), text.bytes(&other.b),
                  text.bytes(&c), text.bytes(&helped), text.bytes(&through.b), array.len(&nodes),
                  array.len(&counts), array.len(&items), counter)
}
'''.replace('LONG', LONG)
EXPECTED = [
    'b := text.Builder{ arena: arena }',
    'text.push(&b, text.format(arena, ',
    'text.push(out, "!")',
    'cfg := Config{ b: text.Builder{ arena: arena } }',
    'other := Config{ b: text.Builder{ arena: arena }, n: 2 }',
    "text.push_byte(&other.b, 'y')",
    'c := text.Builder{ arena: arena, storage: fixed[..] }',
    'helped := text.Builder{ arena: arena }',
    'through := Config{ b: text.Builder{ arena: arena }, n: 4 }',
    'text.push(&config.b, bytes)',
    'fn work(context: *i32) {\n  context.* += 1\n  if context.* > 100 {\n    return\n  }\n}',
    'return #take(&out)',
    'nodes := array.make_borrowing<Node>(arena)',
    'counts := array.make_in<i32>(arena)',
    't := thread.spawn(arena, work, &counter, thread.SpawnOptions{ stack: stack[..] }) catch { return }',
    'u := thread.spawn(arena, work, &counter, options) catch { return }',
    'thread.scope_spawn(&group, work, &counter, thread.SpawnOptions{ stack_size: 64 * mem.KiB }) catch { return }',
    'p := posix.spawn<i32>(arena, work, &counter, thread.SpawnOptions{ stack_size: 256 * mem.KiB }) catch { return }',
]
with tempfile.TemporaryDirectory(prefix='dyn-fix-preview71-gaps-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(MAIN)
    env = dict(os.environ, DYN_SDK=str(ROOT))
    result = subprocess.run([DYN, 'fix', str(project)], capture_output=True, text=True, env=env, timeout=300)
    fixed = (project / 'main.dyn').read_text()
    for line in EXPECTED:
        assert line in fixed, (line, fixed, result.stdout, result.stderr)
    assert 'text.append' not in fixed and result.returncode == 0, (fixed, result.stdout, result.stderr)
    run = subprocess.run([DYN, 'run', str(project)], capture_output=True, text=True, env=env, timeout=300)
    assert run.returncode == 0 and run.stdout.strip() == '243 x y zz ! w 0 0 1 4', run
print('PASS fix preview 71 gaps: builder arenas, long appends, make_borrowing, old spawns and entries, nocopy returns')
