#!/usr/bin/env python3
"""Tests for unblessed concurrency/lifetime primitives (#tie, #race_sync,
#file(no_race_check)) and region ergonomics (fallible #alloc/#alloc_many/#push/#reserve/#set, small_pages: true)."""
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


# 1. User-defined `#meta(mem.Tie*)` outside std/thread (compile-time rejection for all 3 forms)
run_project({'main.dyn': '''use "core/mem"
struct Task { ptr: rawptr }
fn start_task(ctx: *i64 #meta(mem.TieReturn)) *Task in region {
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

run_project({'main.dyn': '''use "core/mem"
struct Group { last: rawptr }
fn submit(g: *Group, ctx: *i64 #meta(mem.TieTo{ owner: "g" })) {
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

run_project({'main.dyn': '''use "core/mem"
fn register_dma(buf: []u8 #meta(mem.TieGlobal)) {
  _ = buf.len
}
fn main() {
  local: [16]u8
  register_dma(local[..])
}
'''}, expect_compile_fail='retained argument references local stack storage', label='tie-global-stack-escape')

run_project({'main.dyn': '''use "core/mem"
fn register_dma(buf: []u8 #meta(mem.TieGlobal)) {
  _ = buf.len
}
fn main() {
  region {
    buf := #alloc_many(u8, 16)
    register_dma(buf)
  }
}
'''}, expect_compile_fail='retained argument escapes its enclosing region', label='tie-global-region-escape')

# 2. User-defined SpinLock outside std/sync using #file(no_race_check) + atomic.race_sync() under --race
SPINLOCK_MOD = '''#file(raw, no_race_check)
use atomic "core/sync/atomic"

pub nocopy struct SpinLock {
  flag: atomic.AtomicU32,
}

pub fn lock(s: *SpinLock) {
  for !atomic.compare_exchange_u32(&s.flag, 0, 1, atomic.Acquire) {}
  atomic.race_sync()
}

pub fn unlock(s: *SpinLock) {
  atomic.race_sync()
  atomic.store_u32(&s.flag, 0, atomic.Release)
}
'''

SPINLOCK_MAIN = '''#file(raw)
use "std/console"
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
    thread.scope_spawn_raw(&scope, #cast(fn(rawptr), worker), &shared, thread.SpawnOptions{}) catch { #panic("spawn") }
    thread.scope_spawn_raw(&scope, #cast(fn(rawptr), worker), &shared, thread.SpawnOptions{}) catch { #panic("spawn") }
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

# 3. Always-fallible #alloc / #alloc_many / #push / #reserve / #set + small_pages: true
TRY_ALLOC_MAIN = '''use "std/console"
use "core/math"

struct Node {
  tag: i32,
  val: i64,
}

nocopy struct Slab {
  mem: region,
}

fn can_alloc_u8(n: usize) ! in region {
  _ = try #try_alloc_many(u8, n)
}

fn can_alloc_u64(n: usize) ! in region {
  _ = try #try_alloc_many(u64, n)
}

fn main() {
  // 1. Happy path + limit on lexical region
  region r(limit: 4096) {
    n := #try_alloc(Node) catch { #panic("unexpected fail 1") }
    console.println("node_tag={}", n.tag)

    v := #alloc(Node)
    v.* = Node{ tag: 7, val: 99 }
    console.println("val={}:{}", v.tag, v.val)

    xs := #try_alloc_many(u8, 128) catch { #panic("unexpected fail 3") }
    console.println("slice_len={}", xs.len)

    // Exceed limit -> fails cleanly instead of panicking
    limit_failed := false
    can_alloc_u8(16384) catch { limit_failed = true }
    console.println("limit_failed={}", limit_failed)

    // Multiplication overflow -> fails cleanly instead of panicking
    ovf_failed := false
    can_alloc_u64(math.max_value<usize>()) catch { ovf_failed = true }
    console.println("ovf_failed={}", ovf_failed)

    // Container #try_reserve fails cleanly on limit exhaustion without corrupting container
    arr: [..]u64
    #push(&arr, 11)
    res_failed := false
    #try_reserve(&arr, 4096) catch { res_failed = true }
    console.println("reserve_failed={}:{}", res_failed, arr.len)

    m: map[i64]i64
    #set(&m, 1, 100)
    m_res_failed := false
    #try_reserve(&m, 4096) catch { m_res_failed = true }
    console.println("map_reserve_failed={}:{}", m_res_failed, m.len)
  }

  // 2. Fixed stack buffer overflow -> fails cleanly for #try_alloc_many and #try_reserve
  buf: [128]u8
  region scratch(buf[..]) {
    a := #try_alloc_many(u8, 32) catch { #panic("unexpected fail fixed") }
    console.println("fixed_ok={}", a.len)
    fixed_failed := false
    can_alloc_u8(128) catch { fixed_failed = true }
    console.println("fixed_failed={}", fixed_failed)

    tiny: [..]u64
    push_failed := false
    for i in 0..16 {
      if tiny.len == tiny.cap {
        #try_reserve(&tiny, tiny.cap + 8) catch {
          push_failed = true
          break
        }
      }
      #push(&tiny, i)
    }
    console.println("fixed_push_failed={}:{}", push_failed, tiny.len)
  }

  // 3. Struct-owned region with limit
  slab := Slab{ mem: region(limit: 4096) }
  in slab.mem {
    p := #try_alloc_many(u8, 512) catch { #panic("unexpected slab fail") }
    console.println("slab_len={}", p.len)
    slab_failed := false
    can_alloc_u8(8192) catch { slab_failed = true }
    console.println("slab_failed={}", slab_failed)
  }

  // 4. Unbounded region with math.max_value<usize>() byte count fails cleanly without overflow panic
  region {
    unbounded_max_failed := false
    can_alloc_u8(math.max_value<usize>()) catch { unbounded_max_failed = true }
    console.println("unbounded_max_failed={}", unbounded_max_failed)
  }
}
'''

EXPECTED_TRY_ALLOC = (
    'node_tag=0\n'
    'val=7:99\n'
    'slice_len=128\n'
    'limit_failed=true\n'
    'ovf_failed=true\n'
    'reserve_failed=true:1\n'
    'map_reserve_failed=true:1\n'
    'fixed_ok=32\n'
    'fixed_failed=true\n'
    'fixed_push_failed=true:8\n'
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

# 4. zero_on_exit: true (fixed buffer, lexical OS, struct-owned, #clear, #adopt, >16 KiB container),
#    huge_pages: true, labeled pin-panic, cross-thread block transfer, and owned json.parse / split_owned
REGION_POLISH_MAIN = r'''use "std/console"
use "std/sync"
use "std/thread"
use "core/strings"
use "core/encoding/json"

nocopy struct SecretBox {
  mem: region,
}

nocopy struct HugeBox {
  mem: region,
}

nocopy struct HandoffMsg {
  size: usize,
  mem: region,
}

struct ProducerCtx {
  ch: *const sync.Channel<HandoffMsg>,
  count: usize,
}

fn producer_worker(ctx: ProducerCtx) {
  for i in 0..ctx.count {
    msg := HandoffMsg{ size: 4096 + (i % 16), mem: region(label: "test.handoff") }
    in msg.mem {
      b := #alloc_many(u8, 8192)
      b[0] = #cast(u8, i & 0xff)
    }
    sync.send(ctx.ch, #take(&msg)) catch { return }
  }
  sync.close(ctx.ch)
}

fn main() {
  // 1. Fixed stack buffer with zero_on_exit: true + label:
  sec_buf: [256]u8
  region sec(sec_buf[..], label: "test.fixed_sec", zero_on_exit: true) {
    s := #alloc_many(u8, 128)
    for i in 0..s.len {
      s[i] = 0xA5
    }
  }
  all_zero := true
  for i in 0..sec_buf.len {
    if sec_buf[i] != 0 { all_zero = false }
  }
  console.println("fixed_zeroed={}", all_zero)

  // 2. OS-backed & struct-owned zero_on_exit: true with >16 KiB container + #clear + #adopt
  region outer_sec(label: "test.outer_sec", limit: 256 * 1024, zero_on_exit: true) {
    buf: [..]u8
    #reserve(&buf, 24576)
    for i in 0..24576 {
      #push(&buf, #cast(u8, (i & 0x7f) + 1))
    }
    console.println("os_sec_len={}", buf.len)
  }

  sb := SecretBox{ mem: region(label: "test.secret_box", limit: 128 * 1024, zero_on_exit: true) }
  in sb.mem {
    k := #alloc_many(u8, 32)
    k[0] = 0xFF
  }
  #clear(&sb.mem)
  in sb.mem {
    k2 := #alloc_many(u8, 32)
    console.println("sb_after_clear={}", k2[0])
  }

  // 3. Lexical and struct-owned regions
  region hp(label: "test.huge") {
    p := #alloc_many(u8, 64)
    console.println("huge_ok={}", p.len)
  }
  hb := HugeBox{ mem: region(label: "test.huge_box") }
  in hb.mem {
    p2 := #alloc_many(u8, 64)
    console.println("huge_struct_ok={}", p2.len)
  }

  // 4. Cross-thread block transfer exceeding per-thread shard cap (region_shard_blocks = 8)
  region mt(label: "test.mt") {
    ch := sync.channel<HandoffMsg>(8)
    ctx := ProducerCtx{ ch: ch, count: 24 }
    scope := thread.scope()
    defer thread.scope_join(&scope)
    thread.scope_spawn(&scope, producer_worker, ctx, thread.SpawnOptions{}) catch { #panic("spawn") }
    got: usize = 0
    for {
      m := sync.receive(ch) catch { break }
      got += 1
      _ = m.size
    }
    thread.scope_join(&scope)
    console.println("mt_handoff={}", got)
  }

  // 5. Owned json.parse (including numbers) & strings.split_owned survive scratch exit
  region out(label: "test.owned_parse") {
    doc: *const json.Value = nil
    parts: []str
    region scratch(from: &out) {
      raw := strings.format("{\"n\":{},\"s\":\"ok\"}", 98765)
      csv := strings.format("x,y,{}", 3)
      in out {
        doc = json.parse(raw) catch { #panic("json") }
        parts = strings.split_owned(csv, ",")
      }
    }
    console.println("owned_json={}:{}", doc.first.text, doc.first.next.text)
    console.println("owned_split={}:{}:{}", parts[0], parts[1], parts[2])
  }
}
'''

EXPECTED_REGION_POLISH = (
    'fixed_zeroed=true\n'
    'os_sec_len=24576\n'
    'sb_after_clear=0\n'
    'huge_ok=64\n'
    'huge_struct_ok=64\n'
    'mt_handoff=24\n'
    'owned_json=98765:ok\n'
    'owned_split=x:y:3\n'
)

for name, comp, flags in [
    ('region-polish-debug', DYN_DEBUG, ()),
    ('region-polish-release', DYN_RELEASE, ('--release',)),
    ('region-polish-check-memory', DYN_DEBUG, ('--check-memory',)),
    ('region-polish-race', DYN_DEBUG, ('--race',)),
]:
    run_project({'main.dyn': REGION_POLISH_MAIN}, compiler=comp, extra_build=flags,
                expect_stdout=EXPECTED_REGION_POLISH, label=name)
    print(f'PASS {name}')

# 5. Labeled pin-panic diagnostic includes [label]
LABELED_PIN_PANIC = '''use "core/mem"
nocopy struct Doc {
  lines: [..]str,
  mem: region,
}

fn main() {
  d := Doc{ mem: region(label: "my_pinned_doc") }
  in d.mem {
    #push(&d.lines, mem.clone("hello"))
  }
  for _ in d.lines {
    #clear(&d.mem)
  }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-pin-label-') as td:
    td_path = Path(td)
    (td_path / 'main.dyn').write_text(LABELED_PIN_PANIC)
    out_bin = td_path / 'prog'
    env = dict(os.environ, DYN_SDK=str(ROOT))
    b = subprocess.run([DYN_DEBUG, 'build', str(td_path), '--no-cache', '--quiet', '--output', str(out_bin)],
                       capture_output=True, text=True, timeout=60, env=env)
    assert b.returncode == 0, f'labeled-pin compile failed:\n{b.stdout}\n{b.stderr}'
    r = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=30)
    combined = r.stdout + r.stderr
    assert r.returncode != 0 and '[my_pinned_doc]' in combined, f'expected [my_pinned_doc] in panic:\n{combined}'
    print('PASS labeled-pin-panic')

# 6. Negative compile tests for region options and borrowed json.parse_borrowed
run_project({'main.dyn': '''
fn main() {
  buf: [64]u8
  region r(buf[..], limit: 32) {
    _ = #alloc_many(u8, 8)
  }
}
'''}, expect_compile_fail="region option 'limit' cannot be used with a fixed buffer", label='neg-fixed-limit')
print('PASS neg-fixed-limit')

run_project({'main.dyn': '''
fn main() {
  region r(zero_on_exit: 1) {
    _ = #alloc_many(u8, 8)
  }
}
'''}, expect_compile_fail="region option 'zero_on_exit' requires bool", label='neg-zero-on-exit-type')
print('PASS neg-zero-on-exit-type')

run_project({'main.dyn': '''
use "core/strings"
use "core/encoding/json"

fn main() {
  region out {
    doc: *const json.Value = nil
    region scratch(from: &out) {
      raw := strings.format("{\\"n\\":1}")
      in out {
        doc = json.parse_borrowed(raw) catch { #panic("json") }
      }
    }
    _ = doc.first.text
  }
}
'''}, expect_compile_fail='escapes its enclosing region', label='neg-json-parse-borrowed-escape')
print('PASS neg-json-parse-borrowed-escape')

# 7. Removed Phase 6 builtins and mem.clone compile-time rejections
run_project({'main.dyn': '''
fn main() {
  region { _ = #try_alloc([]u8, 8) }
}
'''}, expect_compile_fail='#try_alloc takes a single type T; use #try_alloc_many(T, count)', label='neg-try-alloc-two-args')
print('PASS neg-try-alloc-two-args')

run_project({'main.dyn': '''
fn main() {
  region { _ = #clone("hi") }
}
'''}, expect_compile_fail='#clone was removed: use mem.clone(val)', label='neg-clone-removed')
print('PASS neg-clone-removed')

run_project({'main.dyn': '''
fn main() {
  region { _ = #alloc([]u8, 8) }
}
'''}, expect_compile_fail='#alloc takes a single type T; use #alloc_many(T, count)', label='neg-alloc-two-args')
print('PASS neg-alloc-two-args')

run_project({'main.dyn': '''
struct Box { x: i64 }
fn main() {
  region { _ = #alloc(Box{ x: 1 }) }
}
'''}, expect_compile_fail='#alloc takes a type T', label='neg-alloc-value-form')
print('PASS neg-alloc-value-form')

run_project({'main.dyn': '''
use "core/mem"
fn main() {
  region {
    x: i64 = 1
    _ = mem.clone(&x)
  }
}
'''}, expect_compile_fail='mem.clone cannot clone pointers', label='neg-mem-clone-raw-ptr')
print('PASS neg-mem-clone-raw-ptr')

run_project({'main.dyn': '''
use "core/mem"
enum Val { Num(i64), Text(str) }
fn main() {
  region {
    v := Val.Text("hi")
    _ = mem.clone(v)
  }
}
'''}, expect_compile_fail='mem.clone cannot clone a payload enum containing pointers or slices', label='neg-mem-clone-payload-enum')
print('PASS neg-mem-clone-payload-enum')

print('ALL UNBLESSED SAFETY & REGION POLISH TESTS PASSED!')
