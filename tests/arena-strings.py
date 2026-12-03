#!/usr/bin/env python3
"""Arena formatting, string lists and reset, debug/release."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use mem "heap/mem"
use strings "heap/strings"
use "core/bytes"

fn main() {
  arena := mem.arena_alloc(4096)
  defer { mem.arena_release(arena) }

  greeting := strings.format(arena, "{} + {} = {}", 2, 3, 5)
  if !bytes.equal(greeting, "2 + 3 = 5") { #panic("format") }
  braces := strings.format(arena, "{{{}}}", "x")
  if !bytes.equal(braces, "{x}") { #panic("braces") }

  list: strings.List
  strings.list_push(arena, &list, "a")
  strings.list_push_format(arena, &list, "b{}", 2)
  strings.list_push(arena, &list, "")
  if !bytes.equal(strings.list_join(arena, &list, ", "), "a, b2, ") { #panic("join") }
  empty: strings.List
  if !bytes.equal(strings.list_join(arena, &empty, ","), "") { #panic("empty join") }

  parts := strings.split(arena, "x,,y,", ",")
  if parts.len != 4 || !bytes.equal(parts[2], "y") || parts[3].len != 0 { #panic("split") }
  if !bytes.equal(strings.join(arena, parts, "-"), "x--y-") { #panic("join parts") }
  copied := strings.clone(arena, "copy")
  if !bytes.equal(copied, "copy") { #panic("clone") }

  mem.arena_reset(arena)
  if mem.arena_used(arena) != 0 { #panic("reset") }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-arena-strings-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(SOURCE)
    # Misuse and exhaustion panic instead of returning a result.
    # dyn check rejects a literal template that does not match its arguments.
    mismatch = project / 'template'
    mismatch.mkdir()
    (mismatch / 'main.dyn').write_text('use mem "heap/mem"\nuse strings "heap/strings"\nuse "core/bytes"\n\nfn main() {\n'
                                       '  arena := mem.arena_alloc(0)\n  _ = strings.format(arena, "{} {}", 1)\n}\n')
    checked = subprocess.run([DYN, 'check', str(mismatch)], cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert checked.returncode != 0 and 'format template has 2 holes but the call passes 1 value' in checked.stderr, checked.stderr
    for name, body in (('separator', 'strings.split(arena, "a,b", "")'),
                       ('exhausted', 'strings.format(arena, "{}", "too long for eight")')):
        panic = project / name
        panic.mkdir()
        (panic / 'main.dyn').write_text('use mem "heap/mem"\nuse strings "heap/strings"\nuse "core/bytes"\n\nfn main() {\n'
                                        '  storage: [8 + mem.ArenaBufferOverhead]u8\n  arena := mem.arena_from_buffer(storage[..])\n'
                                        f'  _ = {body}\n}}\n')
        subprocess.run([DYN, 'build', str(panic), '--no-cache', '--quiet', '--output', str(panic / 'out')],
                       cwd=ROOT, check=True, timeout=120)
        result = subprocess.run([str(panic / 'out')], capture_output=True, timeout=10)
        assert result.returncode != 0, name
    for release in (False, True):
        output = project / ('release' if release else 'debug')
        subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet',
                        '--output', str(output), *(['--release'] if release else [])],
                       cwd=ROOT, check=True, timeout=120)
        subprocess.run([str(output)], check=True, timeout=10)
print('PASS arena formatting, string lists and reset (debug/release)')
