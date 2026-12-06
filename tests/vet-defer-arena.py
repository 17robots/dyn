#!/usr/bin/env python3
"""Tests dyn vet catching deferred arena release/rewind escapes while keeping errdefer clean."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = '''
use "core/io"
use "heap/mem"
use "heap/strings"

fn bad_release() []const u8 {
  a := mem.arena_alloc(0)
  defer mem.arena_release(a)
  return strings.clone(a, "dangling")
}

fn bad_rewind(a: *mem.Arena) []const u8 {
  m := mem.arena_mark(a)
  defer mem.arena_rewind(a, m)
  return strings.clone(a, "dangling2")
}

fn bad_out(out: *[]const u8) {
  a := mem.arena_alloc(0)
  defer mem.arena_release(a)
  out.* = strings.clone(a, "dangling3")
}

fn ok_errdefer(a: *mem.Arena) []const u8!io.IoErr {
  m := mem.arena_mark(a)
  errdefer mem.arena_rewind(a, m)
  return strings.clone(a, "safe")
}

fn main() {
  a := mem.arena_alloc(0)
  defer mem.arena_release(a)
  s := bad_release()
  s2 := bad_rewind(a)
  out: []const u8
  bad_out(&out)
  s3 := ok_errdefer(a) catch ""
  _ = s
  _ = s2
  _ = s3
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-vet-defer-') as d:
        proj = pathlib.Path(d) / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        r = subprocess.run([DYN, 'vet', str(proj), '--no-cache'], capture_output=True, text=True, env=ENV)
        out = r.stdout + r.stderr
        assert r.returncode == 1, out
        assert out.count('deferred call will rewind, reset, or release') == 3, out
        assert 'ok_errdefer took back' not in out, out
        assert '27:' not in out, out
    print('PASS dyn vet catches deferred arena release/rewind escapes with zero errdefer false positives')


if __name__ == '__main__':
    main()
