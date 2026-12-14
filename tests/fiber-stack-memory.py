#!/usr/bin/env python3
"""Linux fiber and thread stacks of 2 MiB or more opt out of transparent huge
pages: 16 suspended 4 MiB fibers stay well under 2 MiB resident, where huge
pages would make them 32 MiB. Meaningful only with THP set to always."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
setting = Path('/sys/kernel/mm/transparent_hugepage/enabled')
if sys.platform != 'linux' or not setting.exists() or '[always]' not in setting.read_text():
    print('SKIP fiber stack memory: needs Linux with transparent huge pages set to always')
    raise SystemExit(0)

SOURCE = r'''use "std/fiber"
use "std/fs"
use "std/console"
use "heap/mem"
use "core/parse"

struct Work { count: usize }

fn work(w: *Work) {
  w.count += 1
  fiber.yield_now()
  w.count += 1
}

fn resident_kib() u64 {
  arena := mem.arena_alloc(mem.MiB)
  defer mem.arena_release(arena)
  text := fs.read_all(arena, "/proc/self/statm", 4096) catch { return 0 }
  space: usize = 0
  for space < text.len && text[space] != ' ' {
    space += 1
  }
  rest := text[space + 1..]
  end: usize = 0
  for end < rest.len && rest[end] != ' ' {
    end += 1
  }
  return (parse.value_bytes<u64>(rest[..end]) catch 0) * 4
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  w := Work{}
  fibers: [16]*fiber.Fiber
  before := resident_kib()
  for i in 0..16 {
    fibers[i] = fiber.alloc(arena, 4 * mem.MiB - 64 * mem.KiB, work, &w) catch { #panic("alloc") }
    _ = fiber.resume(fibers[i])
  }
  grown := resident_kib() - before
  for i in 0..16 {
    _ = fiber.resume(fibers[i])
    fiber.release(fibers[i])
  }
  if w.count != 32 { #panic("count") }
  if grown < 1024 {
    console.println("sparse")
  } else {
    console.println("{} KiB resident for 16 fibers", grown)
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-fiber-stack-memory-') as temporary:
    work = Path(temporary)
    project = work / 'project'
    project.mkdir()
    (project / 'main.dyn').write_text(SOURCE)
    program = work / 'fibers'
    for mode in ('--debug', '--release'):
        subprocess.run([DYN, 'build', str(project), mode, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=180)
        output = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=30).stdout
        assert output == 'sparse\n', (mode, output)
print('PASS fiber stack memory: 16 large fiber stacks take 4 KiB pages')
