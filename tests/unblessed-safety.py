#!/usr/bin/env python3
"""Tests for unblessed concurrency/lifetime primitives (#tie, #race_sync,
#no_race_check) and region ergonomics (#try_alloc, small_pages: true)."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN_DEBUG = str((BUILD / 'dyn').resolve())
DYN_RELEASE = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())


def run_project(files, *, compiler=DYN_DEBUG, extra_build=(), expect_compile_fail=None,
                expect_stdout=None, expect_run_fail=None, label='case'):
    with tempfile.TemporaryDirectory(prefix='dyn-unblessed-') as tmp:
        for rel, content in files.items():
            p = Path(tmp) / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        out = Path(tmp) / 'app'
        cmd = [compiler, 'build', tmp, '--no-cache', '--output', str(out), *extra_build]
        res = subprocess.run(cmd, capture_output=True, text=True)
        combined = res.stdout + res.stderr
        if expect_compile_fail is not None:
            assert res.returncode != 0, f'{label}: expected compile failure, got ok'
            assert expect_compile_fail in combined, f'{label}: expected {expect_compile_fail!r} in:\n{combined}'
            return
        assert res.returncode == 0, f'{label}: compile failed:\n{combined}'
        run = subprocess.run([str(out)], capture_output=True, text=True)
        run_comb = run.stdout + run.stderr
        if expect_run_fail is not None:
            assert run.returncode != 0, f'{label}: expected runtime failure, got exit 0:\n{run_comb}'
            assert expect_run_fail in run_comb, f'{label}: expected {expect_run_fail!r} in:\n{run_comb}'
            return
        assert run.returncode == 0, f'{label}: runtime failed ({run.returncode}):\n{run_comb}'
        if expect_stdout is not None:
            assert run.stdout == expect_stdout, f'{label}: stdout mismatch:\nGOT:\n{run.stdout!r}\nEXP:\n{expect_stdout!r}'


# 1. User-defined #tie outside std/thread (compile-time rejection for all 3 forms)
run_project({'main.dyn': '''
struct Task { ptr: rawptr }
fn start_task(ctx: *i64) *Task in region {
  #tie(return, ctx)
  t := #alloc(Task)
  t.ptr = ctx
  return t
}
fn launch() *Task in region {
  local: i64 = 7
  return start_task(&local)
}
fn main() {
  region { _ = launch() }
}
'''}, expect_compile_fail='escapes its enclosing region', label='tie-return-local-escape')

run_project({'main.dyn': '''
struct Group { last: rawptr }
fn submit(g: *Group, ctx: *i64) {
  #tie(g, ctx)
  g.last = ctx
}
fn main() {
  g: Group
  if true {
    x: i64 = 9
    submit(&g, &x)
  }
}
'''}, expect_compile_fail='retained argument escapes its enclosing region or block into an outer owner', label='tie-owner-escape')

run_project({'main.dyn': '''
fn register_dma(buf: []u8) {
  #tie(buf)
  _ = buf.len
}
fn main() {
  local: [16]u8
  register_dma(local[..])
}
'''}, expect_compile_fail='retained argument references local stack storage', label='tie-global-stack-escape')

run_project({'main.dyn': '''
fn register_dma(buf: []u8) {
  #tie(buf)
  _ = buf.len
}
fn main() {
  region {
    buf := #alloc([]u8, 16)
    register_dma(buf)
  }
}
'''}, expect_compile_fail='retained argument escapes its enclosing region', label='tie-global-region-escape')

# 2. User-defined SpinLock outside std/sync using #no_race_check + #race_sync() under --race
SPINLOCK_MOD = '''#no_race_check
use atomic "core/sync/atomic"

pub nocopy struct SpinLock {
  flag: atomic.AtomicU32,
}

pub fn lock(s: *SpinLock) {
  for !atomic.compare_exchange_u32(&s.flag, 0, 1, atomic.Acquire) {}
  #race_sync()
}

pub fn unlock(s: *SpinLock) {
  #race_sync()
  atomic.store_u32(&s.flag, 0, atomic.Release)
}
'''

SPINLOCK_MAIN = '''use "std/console"
use "std/thread"
use spin "./spin"

struct Shared {
  mu: spin.SpinLock,
  total: u64,
}

fn worker(s: *Shared) {
  for _ in 0..500 {
    spin.lock(&s.mu)
    s.total += 1
    spin.unlock(&s.mu)
  }
}

fn main() {
  shared: Shared
  region {
    scope := thread.scope()
    defer thread.scope_join(&scope)
    thread.scope_spawn(&scope, worker, &shared, thread.SpawnOptions{}) catch { #panic("spawn") }
    thread.scope_spawn(&scope, worker, &shared, thread.SpawnOptions{}) catch { #panic("spawn") }
  }
  console.println("total={}", shared.total)
}
'''

run_project({'spin/spin.dyn': SPINLOCK_MOD, 'main.dyn': SPINLOCK_MAIN},
            compiler=DYN_DEBUG, extra_build=('--race',), expect_stdout='total=1000\n',
            label='user-spinlock-race-pass')
run_project({'spin/spin.dyn': SPINLOCK_MOD, 'main.dyn': SPINLOCK_MAIN},
            compiler=DYN_RELEASE, extra_build=('--release',), expect_stdout='total=1000\n',
            label='user-spinlock-release')

# 3. #try_alloc + small_pages: true (happy + limit + fixed overflow + mul overflow)
TRY_ALLOC_MAIN = '''use "std/console"

struct Node {
  tag: i32 = 42,
  val: i64,
}

nocopy struct Slab {
  mem: region = region(limit: 4096, small_pages: true),
}

fn main() {
  // 1. Happy path + small_pages: true on lexical region
  region r(limit: 4096, small_pages: true) {
    n := #try_alloc(Node) catch { #panic("unexpected fail 1") }
    console.println("node_tag={}", n.tag)

    v := #try_alloc(Node{ tag: 7, val: 99 }) catch { #panic("unexpected fail 2") }
    console.println("val={}:{}", v.tag, v.val)

    xs := #try_alloc([]u8, 128) catch { #panic("unexpected fail 3") }
    console.println("slice_len={}", xs.len)

    // Exceed limit -> fails cleanly instead of panicking
    big_ok := true
    _ = #try_alloc([]u8, 16384) catch {
      big_ok = false
      empty: []u8
      break empty
    }
    console.println("limit_failed={}", !big_ok)

    // Multiplication overflow -> fails cleanly instead of panicking
    ovf_ok := true
    _ = #try_alloc([]u64, #max(usize)) catch {
      ovf_ok = false
      empty64: []u64
      break empty64
    }
    console.println("ovf_failed={}", !ovf_ok)
  }

  // 2. Fixed stack buffer overflow -> fails cleanly
  buf: [64]u8
  region scratch(buf[..]) {
    a := #try_alloc([]u8, 32) catch { #panic("unexpected fail fixed") }
    console.println("fixed_ok={}", a.len)
    fixed_failed := false
    _ = #try_alloc([]u8, 64) catch {
      fixed_failed = true
      empty2: []u8
      break empty2
    }
    console.println("fixed_failed={}", fixed_failed)
  }

  // 3. Struct-owned region with small_pages: true
  slab: Slab
  in slab.mem {
    p := #try_alloc([]u8, 512) catch { #panic("unexpected slab fail") }
    console.println("slab_len={}", p.len)
    slab_failed := false
    _ = #try_alloc([]u8, 8192) catch {
      slab_failed = true
      empty3: []u8
      break empty3
    }
    console.println("slab_failed={}", slab_failed)
  }

  // 4. Unbounded region with #max(usize) byte count fails cleanly without overflow panic
  region {
    unbounded_max_failed := false
    _ = #try_alloc([]u8, #max(usize)) catch {
      unbounded_max_failed = true
      empty4: []u8
      break empty4
    }
    console.println("unbounded_max_failed={}", unbounded_max_failed)
  }
}
'''

EXPECTED_TRY_ALLOC = (
    'node_tag=42\n'
    'val=7:99\n'
    'slice_len=128\n'
    'limit_failed=true\n'
    'ovf_failed=true\n'
    'fixed_ok=32\n'
    'fixed_failed=true\n'
    'slab_len=512\n'
    'slab_failed=true\n'
    'unbounded_max_failed=true\n'
)

for name, comp, flags in [
    ('try-alloc-debug', DYN_DEBUG, ()),
    ('try-alloc-release', DYN_RELEASE, ('--release',)),
    ('try-alloc-check-memory', DYN_DEBUG, ('--check-memory',)),
]:
    run_project({'main.dyn': TRY_ALLOC_MAIN}, compiler=comp, extra_build=flags,
                expect_stdout=EXPECTED_TRY_ALLOC, label=name)
    print(f'PASS {name}')

print('ALL UNBLESSED SAFETY & TRY_ALLOC TESTS PASSED!')
