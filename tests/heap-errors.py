#!/usr/bin/env python3
"""Tests heap/errors contextual error formatting, nested wrapping, and cause preservation."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = '''
use "core/bytes"
use "core/io"
use "core/panic"
use "core/parse"
use "heap/errors"
use "heap/mem"
use "std/console"
use "std/fs"

fn read_cfg(arena: *mem.Arena, path: []const u8) []const u8!errors.Err {
  return fs.read_all(arena, path, mem.MiB) catch err {
    fail errors.wrap(arena, err, "reading {}", path)
  }
}

fn load_app(arena: *mem.Arena) []const u8!errors.Err {
  return read_cfg(arena, "/nonexistent/dyn-heap-errors.dcf") catch err {
    fail errors.wrap(arena, err, "loading app")
  }
}

fn parse_port(arena: *mem.Arena, raw: []const u8) u16!errors.Err {
  return parse.value<u16>(raw) catch err {
    fail errors.wrap(arena, err, "invalid port '{}'", raw)
  }
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)

  e0 := errors.text("empty stack")
  panic.assert(bytes.equal(errors.message(e0), "empty stack"), "text")

  e1 := errors.format(arena, "node {} over limit {}", "n1", 4)
  panic.assert(bytes.equal(errors.message(e1), "node n1 over limit 4"), "format")

  got_io := false
  _ = load_app(arena) catch err {
    msg := errors.message(err)
    panic.assert(bytes.contains(msg, "loading app: reading /nonexistent/dyn-heap-errors.dcf:"), "io msg")
    cause := errors.io_cause(err) catch { #panic("missing io cause") }
    panic.assert(cause == .NotFound, "io cause")
    got_io = true
    break ""
  }
  panic.assert(got_io, "expected io err")

  got_parse := false
  _ = parse_port(arena, "abc") catch err {
    msg := errors.message(err)
    panic.assert(bytes.contains(msg, "invalid port 'abc':"), "parse msg")
    _ = errors.parse_cause(err) catch { #panic("missing parse cause") }
    got_parse = true
    break 0
  }
  panic.assert(got_parse, "expected parse err")

  console.println("heap errors ok")
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-heap-errors-') as d:
        proj = pathlib.Path(d) / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        for mode in ('--debug', '--release'):
            out = pathlib.Path(d) / f'prog{mode}'
            subprocess.run([DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                           env=ENV, check=True)
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'heap errors ok' in res.stdout, res.stdout
    print('PASS heap/errors contextual wrapping and cause preservation (debug/release)')


if __name__ == '__main__':
    main()
