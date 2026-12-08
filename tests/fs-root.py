#!/usr/bin/env python3
"""fs.Root opens files by names from outside the program without leaving its
directory. Plain relative names open; absolute names, empty, "." and ".."
parts, backslashes, colons, NUL bytes, Windows device names and over-long
names fail with InvalidInput on every system, and so does a symbolic link
anywhere under the root, as the file or as a directory on the way. The
program type-checks for the six desktop targets and runs on the host."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build' / ('dyn-release.exe' if os.name == 'nt' else 'dyn-release'))).resolve())
TARGETS = ('x86_64-linux', 'aarch64-linux', 'x86_64-macos', 'aarch64-macos', 'x86_64-windows', 'aarch64-windows')

PROGRAM = r'''use fs "std/fs"
use io "core/io"
use "std/console"
use mem "heap/mem"

fn try_name(arena: *mem.Arena, site: fs.Root, name: []const u8) {
  text := fs.read_in(arena, site, name, 4096) catch err {
    console.println("[{}] {}", name, io.text(err))
    return
  }
  console.println("[{}] {}", name, text)
}

fn main() {
  arena := mem.arena_alloc(mem.SmallArenaBlock)
  defer mem.arena_release(arena)
  site := fs.Root{ path: "site" }
  names: [_][]const u8 = [
    "index.html", "sub/a.txt", "sub//a.txt", "./index.html", "sub/../index.html", "../secret.txt",
    "/etc/hostname", "", "sub/", "sub\\a.txt", "c:index.html", "index.html\x00", "CON", "nul.txt",
    "Com1.log", "conin$", "console.txt", "link.txt", "linkdir/a.txt", "missing.txt",
  ]
  for name in names {
    try_name(arena, site, name)
  }
  long: [2000]u8
  for i in 0..long.len {
    long[i] = 'a'
  }
  try_name(arena, site, long[..1025])
  info := fs.metadata_in(site, "sub/a.txt") catch err {
    console.println("metadata {}", io.text(err))
    return
  }
  console.println("metadata {}", info.size)
  _ = fs.metadata_in(site, "link.txt") catch err {
    console.println("metadata link {}", io.text(err))
    return
  }
}
'''

INVALID = 'invalid input'
EXPECTED = {
    'index.html': 'home',
    'sub/a.txt': 'a',
    'sub//a.txt': INVALID,
    './index.html': INVALID,
    'sub/../index.html': INVALID,
    '../secret.txt': INVALID,
    '/etc/hostname': INVALID,
    '': INVALID,
    'sub/': INVALID,
    'sub\\a.txt': INVALID,
    'c:index.html': INVALID,
    'index.html\x00': INVALID,
    'CON': INVALID,
    'nul.txt': INVALID,
    'Com1.log': INVALID,
    'conin$': INVALID,
    'console.txt': 'not found',
    'link.txt': INVALID,
    'linkdir/a.txt': INVALID,
    'missing.txt': 'not found',
    'a' * 1025: INVALID,
}


def run(command, **options):
    return subprocess.run(command, capture_output=True, text=True, **options)


with tempfile.TemporaryDirectory(prefix='dyn-fs-root-') as temporary:
    work = Path(temporary)
    source = work / 'program'
    source.mkdir()
    (source / 'main.dyn').write_text(PROGRAM)
    for target in TARGETS:
        checked = run([DYN, 'check', str(source), '--quiet', '--target', target])
        assert checked.returncode == 0, (target, checked.stdout, checked.stderr)
    program = work / ('root.exe' if os.name == 'nt' else 'root')
    built = run([DYN, 'build', str(source), '--quiet', '--output', str(program)])
    assert built.returncode == 0, built.stderr
    tree = work / 'tree'
    (tree / 'site' / 'sub').mkdir(parents=True)
    (tree / 'site' / 'index.html').write_text('home')
    (tree / 'site' / 'sub' / 'a.txt').write_text('a')
    (tree / 'secret.txt').write_text('secret')
    links = True
    try:
        os.symlink('../secret.txt', tree / 'site' / 'link.txt')
        os.symlink('sub', tree / 'site' / 'linkdir', target_is_directory=True)
    except OSError:
        # Windows without Developer Mode cannot make links.
        links = False
    result = run([str(program)], cwd=tree, timeout=120)
    assert result.returncode == 0, (result.stdout, result.stderr)
    found = {}
    rest = []
    for line in result.stdout.splitlines():
        if line.startswith('['):
            name, _, value = line[1:].partition('] ')
            found[name] = value
        else:
            rest.append(line)
    for name, wanted in EXPECTED.items():
        if not links and name in ('link.txt', 'linkdir/a.txt'):
            continue
        assert found.get(name) == wanted, (repr(name), found.get(name), wanted, result.stdout)
    assert '] secret' not in result.stdout, result.stdout
    assert rest[0] == 'metadata 1', rest
    if links:
        assert rest[1] == 'metadata link ' + INVALID, rest
print('PASS fs.Root: names from outside stay inside the root on every system')
