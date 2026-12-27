#!/usr/bin/env python3
"""Verify coverage-guided dyn fuzz cracks multi-byte branches and testing.decode_bytes<T> works."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

with tempfile.TemporaryDirectory(prefix='dyn-fuzz-cov-') as tmp:
    w = Path(tmp)

    # 1. Coverage-guided dyn fuzz cracks 4 nested byte checks (1 in 4.3 billion random chance!)
    magic = w / 'magic'
    magic.mkdir()
    (magic / 'main.dyn').write_text('''
fn check_magic(data: []const u8) {
  if data.len >= 4 {
    if data[0] == 'D' {
      if data[1] == 'Y' {
        if data[2] == 'N' {
          if data[3] == '!' {
            #panic("cracked 4-byte magic")
          }
        }
      }
    }
  }
}

fn fuzz_magic(input: []const u8) {
  check_magic(input)
}
''')
    p = subprocess.run([DYN, 'fuzz', '--release', '--iterations', '40000', '--no-cache', str(magic)],
                       capture_output=True, text=True, env=ENV, timeout=60)
    out = p.stdout + p.stderr
    assert p.returncode != 0 and 'cracked 4-byte magic' in out, f'coverage fuzzer did not crack magic:\n{out}'

    # 2. Structured comptime decoder testing.decode_bytes<T>
    struct_proj = w / 'structured'
    struct_proj.mkdir()
    (struct_proj / 'main.dyn').write_text('''
use t "std/testing"

struct Header {
  flag: bool,
  kind: u8,
  port: u16,
  coords: [2]i32,
  ratio: f32,
}

fn fuzz_structured(input: []const u8) {
  h := t.decode_bytes<Header>(input)
  _ = h.flag
  _ = h.kind
  _ = h.port
  _ = h.coords[0]
  _ = h.ratio
}

fn test_decode_exact() {
  raw: [16]u8 = [
    1,             // flag = true
    7,             // kind = 7
    0x39, 0x05,    // port = 1337
    10, 0, 0, 0,   // coords[0] = 10
    20, 0, 0, 0,   // coords[1] = 20
    0, 0, 0x80, 0x3f, // ratio = 1.0f
  ]
  h := t.decode_bytes<Header>(raw[..])
  t.expect_equal(h.flag, true, "flag")
  t.expect_equal(h.kind, #cast(u8, 7), "kind")
  t.expect_equal(h.port, #cast(u16, 1337), "port")
  t.expect_equal(h.coords[0], 10, "coords[0]")
  t.expect_equal(h.coords[1], 20, "coords[1]")
  if h.ratio != 1.0 { #panic("ratio") }
}
''')
    p = subprocess.run([DYN, 'test', '--no-cache', str(struct_proj)],
                       capture_output=True, text=True, env=ENV, timeout=60)
    assert p.returncode == 0, p.stdout + p.stderr
    p = subprocess.run([DYN, 'fuzz', '--iterations', '200', '--no-cache', str(struct_proj)],
                       capture_output=True, text=True, env=ENV, timeout=60)
    assert p.returncode == 0 and 'FUZZ fuzz_structured: OK (200 iterations)' in p.stdout, p.stdout + p.stderr

    # 3. Multi-threaded module fuzzing (plain, --check-memory, and --race):
    # generated coverage globals must be thread_local so they pass safe global checks
    # and never race when a module imports std/thread or spawns workers.
    mt_proj = w / 'multithreaded'
    mt_proj.mkdir()
    (mt_proj / 'main.dyn').write_text('''
use "std/thread"

fn worker(v: u64) {
  _ = v + 1
}

fn helper_uses_thread() {
  region {
    t := thread.spawn(worker, #cast(u64, 42), .{}) catch { return }
    thread.join(t) catch {}
  }
}

fn fuzz_mt_parser(input: []const u8) {
  acc: u64 = 0
  for b in input { acc = #wrapping(acc + b) }
  _ = acc
}
''')
    for extra in ([], ['--check-memory'], ['--race']):
        p = subprocess.run([DYN, 'fuzz', '--iterations', '100', '--no-cache', *extra, str(mt_proj)],
                           capture_output=True, text=True, env=ENV, timeout=60)
        assert p.returncode == 0 and 'FUZZ fuzz_mt_parser: OK (100 iterations)' in p.stdout, \
            f'multithreaded fuzz failed ({extra}):\n{p.stdout}\n{p.stderr}'

print('PASS fuzz-coverage-structured: AFL-style edge coverage cracked 4-byte magic + decode_bytes<T> + multithreaded fuzz')
