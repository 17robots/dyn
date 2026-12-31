#!/usr/bin/env python3
"""End-to-end test for hot-reloadable shared-library gameplay modules:
- std/dynlib automatic libc/libSystem linking + dynlib.Extension + dynlib.bind<F>
- std/dynlib/reload shadow-copy loading, change detection, live reload preserving
  host state, ABI layout hash verification (#typeof), and shadow cleanup."""

def _with_raw(s): return s if s.lstrip().startswith(("#file(raw)", "#!")) else "#file(raw)\n" + s
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

EXT = '.dll' if os.name == 'nt' else '.dylib' if sys.platform == 'darwin' else '.so'

GUEST_V1 = '''use "std/dynlib/reload"

pub struct GameState {
  x: i32,
  score: i32,
}

export fn game_abi "game_abi"() u64 {
  return reload.abi_hash<GameState>()
}

export fn game_step "game_step"(s: *GameState, delta: i32) i32 {
  s.x += delta
  s.score += 10
  return s.x + s.score
}
'''

GUEST_V2 = '''use "std/dynlib/reload"

pub struct GameState {
  x: i32,
  score: i32,
}

export fn game_abi "game_abi"() u64 {
  return reload.abi_hash<GameState>()
}

export fn game_step "game_step"(s: *GameState, delta: i32) i32 {
  s.x = s.x * 2 + delta
  s.score += 100
  return s.x + s.score
}
'''

GUEST_V3_BAD_ABI = '''use "std/dynlib/reload"

pub struct GameState {
  x: i32,
  extra: i64,
  score: i32,
}

export fn game_abi "game_abi"() u64 {
  return reload.abi_hash<GameState>()
}

export fn game_step "game_step"(s: *GameState, delta: i32) i32 {
  return delta
}
'''

HOST_SRC = '''use "std/console"
use "std/dynlib/reload"
use "std/process"

struct GameState {
  x: i32,
  score: i32,
}

type AbiFn = fn() u64
type StepFn = fn(*GameState, i32) i32

fn rebuild(dyn_bin: str, guest_dir: str, out_so: str) in region {
  args: [9]str = [dyn_bin, "build", guest_dir, "--shared", "--release", "--no-cache", "--quiet", "--output", out_so]
  res := process.run(args[..]) catch { #panic("rebuild spawn failed") }
  if res.exit.code != 0 { #panic("rebuild failed") }
}

struct NestedA { a: i32, b: i32 }
struct NestedB { a: u32, b: i32 }
struct WrapA { inner: NestedA }
struct WrapB { inner: NestedB }
struct SelfNode { value: i32, next: *SelfNode, kids: []SelfNode }

fn main() {
  region r {
    argv := process.arguments() catch { #panic("arguments failed") }
    if argv.len < 7 { #panic("usage: host dyn guest_v1 guest_v2 guest_v3 so_path shadow_dir") }
    dyn_bin := argv[1]
    v1_dir := argv[2]
    v2_dir := argv[3]
    v3_dir := argv[4]
    so_path := argv[5]
    shadow_dir := argv[6]
    rebuild(dyn_bin, v1_dir, so_path)

    mod := reload.open(so_path, shadow_dir) catch { #panic("reload.open failed") }
    defer reload.close(&mod)

    host_abi := reload.abi_hash<GameState>()
    abi_fn := reload.bind<AbiFn>(&mod, "game_abi") catch { #panic("bind abi v1") }
    step_fn := reload.bind<StepFn>(&mod, "game_step") catch { #panic("bind step v1") }
    if abi_fn() != host_abi { #panic("abi mismatch v1") }

    state := GameState{ x: 10, score: 0 }
    r1 := step_fn(&state, 5)
    console.println("v1: gen={} r={} x={} score={}", mod.generation, r1, state.x, state.score)

    // Unchanged check
    reloaded0 := reload.reload(&mod) catch { #panic("reload0") }
    if reloaded0 { #panic("unexpected reload0") }

    // Rebuild v2 in place while v1 is still loaded!
    rebuild(dyn_bin, v2_dir, so_path)
    if !reload.changed(&mod) {
      reload.force_reload(&mod) catch { #panic("force_reload v2") }
    } else {
      reloaded1 := reload.reload(&mod) catch { #panic("reload v2") }
      if !reloaded1 { #panic("expected reload v2") }
    }
    abi_fn = reload.bind<AbiFn>(&mod, "game_abi") catch { #panic("bind abi v2") }
    step_fn = reload.bind<StepFn>(&mod, "game_step") catch { #panic("bind step v2") }
    if abi_fn() != host_abi { #panic("abi mismatch v2") }

    // Host GameState survives reload intact (x=15, score=10 -> x=35, score=110)
    r2 := step_fn(&state, 5)
    console.println("v2: gen={} r={} x={} score={}", mod.generation, r2, state.x, state.score)

    // Rebuild v3 with incompatible GameState layout -> ABI check catches it
    rebuild(dyn_bin, v3_dir, so_path)
    reload.force_reload(&mod) catch { #panic("force_reload v3") }
    abi_fn = reload.bind<AbiFn>(&mod, "game_abi") catch { #panic("bind abi v3") }
    console.println("v3: gen={} abi_match={}", mod.generation, abi_fn() == host_abi)

    // Recursive ABI hash catches nested field signedness/type changes and terminates on cyclic types.
    if reload.abi_hash<WrapA>() == reload.abi_hash<WrapB>() {
      #panic("recursive abi_hash failed to detect nested signedness change")
    }
    if reload.abi_hash<SelfNode>() == 0 {
      #panic("cyclic SelfNode abi_hash should be non-zero")
    }
  }
}
'''

EXPECTED = (
    'v1: gen=1 r=25 x=15 score=10\n'
    'v2: gen=2 r=145 x=35 score=110\n'
    'v3: gen=3 abi_match=false\n'
)

with tempfile.TemporaryDirectory(prefix='dyn-hot-reload-') as temporary:
    work = Path(temporary)
    for name, src in (('v1', GUEST_V1), ('v2', GUEST_V2), ('v3', GUEST_V3_BAD_ABI), ('host', HOST_SRC)):
        d = work / name
        d.mkdir()
        (d / 'main.dyn').write_text(_with_raw(src))
    shadow = work / 'shadow'
    so_path = work / f'libgame{EXT}'
    host_exe = work / 'host-bin'
    res = subprocess.run(
        [DYN, 'build', str(work / 'host'), '--release', '--no-cache', '--quiet', '--output', str(host_exe)],
        capture_output=True, text=True, timeout=180,
    )
    assert res.returncode == 0, f'host build failed:\n{res.stderr}\n{res.stdout}'
    run = subprocess.run(
        [str(host_exe), DYN, str(work / 'v1'), str(work / 'v2'), str(work / 'v3'), str(so_path), str(shadow)],
        capture_output=True, text=True, timeout=180,
    )
    assert run.returncode == 0, f'host run failed:\n{run.stderr}\n{run.stdout}'
    assert run.stdout == EXPECTED, (run.stdout, EXPECTED)
    leftover = list(shadow.iterdir()) if shadow.exists() else []
    assert not leftover, f'expected shadow copies cleaned up, found: {leftover}'

print('PASS hot-reloadable shared-library workflow')
