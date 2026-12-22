#!/usr/bin/env python3
"""Builder growth across owned blocks, alias safety and bounded exhaustion."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))
SOURCE = r'''use "core/slice"
use builder "core/strings"
use bytes "core/bytes"
fn require(ok: bool) { if !ok { #panic("builder chain contract") } }
fn moving(bounded: bool) {
  region work(limit: 4096) {
    _ = bounded
    state := builder.make_builder(8)
    builder.push(&state, "abcdefgh")
    old := #clone(builder.bytes(&state))
    builder.reserve(&state, 64)
    require(bytes.equal(builder.bytes(&state), "abcdefgh"))
    require(bytes.equal(old, "abcdefgh"))
    for i in 0..56 { builder.push_byte(&state, #cast(u8, i)) }
    require(builder.len(&state) == 64)
    before := #clone(builder.bytes(&state))
    // Self-aliasing push across reallocation must preserve content.
    builder.push_bytes(&state, builder.bytes(&state))
    require(builder.len(&state) == 128)
    cur := builder.bytes(&state)
    require(bytes.equal(cur[..64], before) && bytes.equal(cur[64..128], before))
    require(bytes.equal(old, "abcdefgh"))
    builder.clear(&state)
    require(builder.len(&state) == 0 && builder.is_empty(&state))
    builder.push(&state, "reused")
    require(bytes.equal(builder.bytes(&state), "reused"))
  }
}
fn current_block() {
  region {
    guard := #alloc([]u8, 100)
    slice.fill(guard, 91)
    state := builder.make_builder(64)
    builder.push(&state, "seed")
    builder.reserve(&state, 80)
    require(bytes.equal(builder.bytes(&state), "seed"))
    // Another allocation interleaved between builder growths must remain intact.
    other := #alloc([]u8, 1)
    other[0] = 37
    builder.reserve(&state, 96)
    require(other[0] == 37)
    for value in guard { require(value == 91) }
    require(bytes.equal(builder.bytes(&state), "seed"))
    // Grow across many blocks (> 64 KiB) to exercise multi-block region growth.
    for i in 0..2000 {
      builder.push(&state, "0123456789abcdef0123456789abcdef01234567")
    }
    require(builder.len(&state) == 4 + 2000 * 40)
    require(other[0] == 37)
    for value in guard { require(value == 91) }
  }
}
fn main() {
  moving(false)
  moving(true)
  current_block()
}
'''
PANICS = {
    'bounded': ('''region work(limit: 128) {
    state := builder.make_builder(8)
    builder.reserve(&state, 256)
  }''', b'exceeded region limit'),
    'fixed': ('''backing: [64]u8
  region backing[..] {
    state := builder.make_builder(8)
    builder.reserve(&state, 128)
  }''', b'fixed buffer capacity exceeded'),
}


def build(project, output, mode, env):
    subprocess.run([DYN, 'build', str(project), '--' + mode, '--no-cache', '--quiet',
                    '--output', str(output)], env=env, check=True, timeout=120)


with tempfile.TemporaryDirectory(prefix='dyn-builder-chain-') as temporary:
    root = Path(temporary)
    project = root / 'program'
    project.mkdir()
    for mode in ('debug', 'release'):
        for tree in (False, True):
            env = dict(ENV)
            if tree:
                env['DYN_NO_SSA'] = '1'
            else:
                env.pop('DYN_NO_SSA', None)
            (project / 'main.dyn').write_text(SOURCE)
            output = root / 'builder'
            build(project, output, mode, env)
            subprocess.run([str(output)], env=env, check=True, timeout=15)
            for name, (body, expected_err) in PANICS.items():
                (project / 'main.dyn').write_text('use builder "core/strings"\nfn main() {\n  ' + body + '\n}\n')
                build(project, output, mode, env)
                result = subprocess.run([str(output)], env=env, capture_output=True, timeout=15)
                assert result.returncode != 0 and expected_err in result.stderr, (name, mode, tree, result)
            print(f'PASS builder chains {mode} {"tree" if tree else "SSA"}: moves, aliases, canaries, clear, exhaustion', flush=True)
