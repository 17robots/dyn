#!/usr/bin/env python3
"""Use after rewind: dyn vet reports the stale arena views it can see, and
--check-lifetimes makes stale use fault after a rewind, a reset and a
release (Linux natively, aarch64 under qemu, Windows under Wine when
present), while plain builds behave as before."""
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import tempfile
import private_display  # noqa: F401  keeps Wine off the desktop display

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

VET = '''use mem "heap/mem"
use "heap/strings"

struct Point {
  x: i32,
}

fn rewound(arena: *mem.Arena) i32 {
  mark := mem.arena_mark(arena)
  p := mem.push<Point>(arena)
  p.x = 1
  mem.arena_rewind(arena, mark)
  return p.x // vet: p arena_rewind
}

fn kept(arena: *mem.Arena) i32 {
  early := mem.push<Point>(arena)
  mark := mem.arena_mark(arena)
  late := mem.push<Point>(arena)
  late.x = 2
  mem.arena_rewind(arena, mark)
  return early.x
}

fn reset_view(arena: *mem.Arena) u8 {
  text := strings.clone(arena, "hello")
  view := text[1..]
  mem.arena_reset(arena)
  return view[0] // vet: view arena_reset
}

fn branch(arena: *mem.Arena, flag: bool) i32 {
  p := mem.push<Point>(arena)
  if flag {
    mem.arena_reset(arena)
    p = mem.push<Point>(arena)
  }
  return p.x
}

fn again(arena: *mem.Arena) i32 {
  p := mem.push<Point>(arena)
  mem.arena_reset(arena)
  p = mem.push<Point>(arena)
  return p.x
}

fn deferred() i32 {
  scratch := mem.arena_alloc(0)
  defer mem.arena_release(scratch)
  p := mem.push<Point>(scratch)
  return p.x
}

fn released() i32 {
  scratch := mem.arena_alloc(0)
  p := mem.push<Point>(scratch)
  mem.arena_release(scratch)
  return p.x // vet: p arena_release
}

fn inside(arena: *mem.Arena, flag: bool) i32 {
  p := mem.push<Point>(arena)
  if flag {
    mem.arena_reset(arena)
    return p.x // vet: p arena_reset
  }
  return p.x
}

fn unknown_mark(arena: *mem.Arena, start: usize) i32 {
  p := mem.push<Point>(arena)
  mem.arena_rewind(arena, start)
  return p.x
}

// An arena of your own: a take-back function bumps the arena's generation.
nocopy struct Stack {
  bytes: [256]u8,
  used: usize,
  generation: u64,
}

fn stack_take(stack: *Stack, count: usize) []u8 {
  piece := stack.bytes[stack.used..stack.used + count]
  stack.used += count
  return piece
}

fn stack_clear(stack: *Stack) {
  stack.used = 0
  stack.generation += 1
}

fn stack_empty(stack: *Stack) {
  stack_clear(stack)
}

fn own() u8 {
  stack: Stack
  piece := stack_take(&stack, 4)
  piece[0] = 1
  stack_empty(&stack)
  _ = stack.used
  return piece[0] // vet: piece stack_empty
}

fn moved_away() i32 {
  created := mem.arena_alloc(0)
  p := mem.push<Point>(created)
  moved := created
  created = nil
  mem.arena_release(created)
  x := p.x
  mem.arena_release(moved)
  return x
}

fn main() {
  arena := mem.arena_alloc(0)
  _ = moved_away()
  _ = rewound(arena) + kept(arena) + reset_view(arena) + branch(arena, true) + again(arena)
  _ = deferred() + released() + inside(arena, false) + unknown_mark(arena, 0) + own()
}
'''

STALE = '''use mem "heap/mem"
use "std/console"
use process "std/process"

fn rewind() u8 {
  arena := mem.arena_alloc(0)
  mark := mem.arena_mark(arena)
  bytes := mem.push_array<u8>(arena, 65536)
  bytes[8000] = 7
  kept := &bytes[8000]
  mem.arena_rewind(arena, mark)
  return kept.*
}

fn reset() u8 {
  arena := mem.arena_alloc(0)
  bytes := mem.push_array<u8>(arena, 65536)
  bytes[20000] = 8
  kept := &bytes[20000]
  mem.arena_reset(arena)
  return kept.*
}

fn release() u8 {
  arena := mem.arena_alloc(0)
  bytes := mem.push_array<u8>(arena, 64)
  bytes[0] = 9
  kept := &bytes[0]
  mem.arena_release(arena)
  other := mem.arena_alloc(0)
  again := mem.push_array<u8>(other, 64)
  again[0] = 42
  return kept.*
}

fn main() {
  program := process.start()
  which := program.args[1]
  value: u8 = 0
  if which[0] == 'w' {
    value = rewind()
  } else if which[0] == 's' {
    value = reset()
  } else {
    value = release()
  }
  console.println("read {}", value)
}
'''

# Correct programs keep working with every check on: memory comes back
# usable after a rewind, and more releases than the quarantine holds.
REUSE = '''use mem "heap/mem"
use "std/console"

fn main() {
  arena := mem.arena_alloc(0)
  total: u64 = 0
  for round in 0..50 {
    mark := mem.arena_mark(arena)
    bytes := mem.push_array<u8>(arena, 100000)
    for i in 0..bytes.len {
      if bytes[i] != 0 { #panic("push after rewind is not zero") }
      bytes[i] = #cast(u8, (i + round) & 255)
    }
    total += #cast(u64, bytes[99999])
    mem.arena_rewind(arena, mark)
  }
  mem.arena_reset(arena)
  for i in 0..300 {
    scratch := mem.arena_alloc(0)
    p := mem.push_array<u64>(scratch, 1000)
    p[999] = #cast(u64, i)
    total += p[999]
    mem.arena_release(scratch)
  }
  mem.arena_release(arena)
  console.println("total {}", total)
}
'''


def no_core():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def execute(command, project, env):
    """Runs in the project directory with core dumps off: qemu writes one per fault."""
    return subprocess.run(command, capture_output=True, text=True, timeout=180, env=env, cwd=project,
                          preexec_fn=no_core)


def build(project, source, output, *flags):
    (project / 'main.dyn').write_text(source)
    subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output), *flags],
                   check=True, timeout=120)


with tempfile.TemporaryDirectory(prefix='dyn-stale-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(VET)
    result = subprocess.run([DYN, 'vet', str(project), '--no-cache'], capture_output=True, text=True, timeout=60)
    assert result.returncode == 1, result.stderr
    found = {(int(m.group(1)), m.group(2), m.group(3)) for m in re.finditer(
        r"main\.dyn:(\d+):\d+: warning: '(\w+)' points into memory from '\w+' that (\w+) took back on line \d+",
        result.stderr)}
    lines = VET.splitlines()
    expected = {(n + 1, *re.search(r'// vet: (\w+) (\w+)', line).groups())
                for n, line in enumerate(lines) if '// vet:' in line}
    assert found == expected, (found, expected, result.stderr)
    others = [line for line in result.stderr.splitlines() if 'warning:' in line and 'took back' not in line]
    assert not others, others

    expected_reuse = str(sum((99999 + r) & 255 for r in range(50)) + sum(range(300)))
    runners = [('native', [], ['--target', 'x86_64-linux'] if os.uname().machine == 'x86_64' else [])]
    if shutil.which('qemu-aarch64') and os.uname().machine == 'x86_64':
        runners.append(('aarch64', ['qemu-aarch64'], ['--target', 'aarch64-linux']))
    if shutil.which('wine'):
        wine = [shutil.which('wine')]
        runners.append(('windows', wine, ['--target', 'x86_64-windows']))
    env = dict(os.environ, WINEDEBUG='-all', WINEDLLOVERRIDES='winemenubuilder.exe=d;winedbg.exe=d')
    for name, runner, target in runners:
        suffix = '.exe' if name == 'windows' else ''
        for mode in ([], ['--release']):
            plain = project / f'plain-{name}{suffix}'
            checked = project / f'checked-{name}{suffix}'
            build(project, STALE, plain, *target, *mode)
            build(project, STALE, checked, *target, *mode, '--check-lifetimes')
            for which, value in (('w', 7), ('s', 8), ('r', 42)):
                ran = execute([*runner, str(plain), which], project, env)
                assert ran.returncode == 0 and f'read {value}' in ran.stdout, (name, mode, which, ran.stdout, ran.stderr)
                ran = execute([*runner, str(checked), which], project, env)
                assert ran.returncode != 0 and f'read {value}' not in ran.stdout, (name, mode, which, ran.stdout, ran.stderr)
                if not mode:
                    assert 'memory fault' in ran.stderr, (name, which, ran.stderr)
            reuse = project / f'reuse-{name}{suffix}'
            build(project, REUSE, reuse, *target, *mode, '--check-lifetimes')
            ran = execute([*runner, str(reuse)], project, env)
            assert ran.returncode == 0 and f'total {expected_reuse}' in ran.stdout, (name, mode, ran.stdout, ran.stderr)
        print(f'PASS arena stale use faults under --check-lifetimes: {name} (debug/release)')
print('PASS arena stale use: dyn vet finds rewound, reset and released views by shape, own arenas included')
