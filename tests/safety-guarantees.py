#!/usr/bin/env python3
"""Verify safe-by-default #file(raw) boundaries, call-site exclusivity, and safe thread sharing."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def check_src(src, expect_ok, expect_err=None):
    with tempfile.TemporaryDirectory(prefix='dyn-safety-') as tmp:
        d = Path(tmp)
        (d / 'main.dyn').write_text(src)
        p = subprocess.run([DYN, 'check', '--no-cache', str(d)],
                           capture_output=True, text=True, env=ENV, timeout=60)
        out = p.stdout + p.stderr
        if expect_ok:
            assert p.returncode == 0, f'expected ok, got rc={p.returncode}:\n{out}\n---\n{src}'
        else:
            assert p.returncode != 0, f'expected error, got ok:\n{src}'
            if expect_err:
                assert expect_err in out, f'expected {expect_err!r} in:\n{out}'


# 1. Safe heap allocation, regions, collections, ptr->usize, and opaque rawptr/cstr need NO #file(raw)
check_src('''
struct Player { hp: i32 }
nocopy struct World {
  mem: region,
  players: [..]Player,
  by_id: map[u32]i32,
}
fn take_cstr(s: cstr) { _ = s }
fn take_raw(p: rawptr) { _ = p }
fn main() ! {
  region r {
    p := #alloc(Player)
    buf := #alloc_many(u8, 32)
    addr := #cast(usize, p)
    _ = addr + #cast(usize, buf.len)
  }
  w: World
  in w.mem {
    #push(&w.players, Player{ hp: 50 })
    #set(&w.by_id, 1, 99)
  }
  take_cstr("ok")
  take_raw(nil)
}
''', expect_ok=True)

# 2. Raw constructs rejected without #file(raw), accepted with #file(raw)
RAW_CASES = [
    ('fn main() {\n  x: i32 = 1\n  p := #cast(*u32, &x)\n  _ = p\n}\n', 'pointer #cast requires `#file(raw)`'),
    ('fn main() {\n  buf: [4]u8\n  s := #slice(&buf[0], 4)\n  _ = s\n}\n', '#slice requires `#file(raw)`'),
    ('union U { a: u32, b: f32 }\nfn main() {\n  u := U{ a: 1 }\n  _ = u.b\n}\n', 'untagged union field access requires `#file(raw)`'),
    ('extern fn puts(s: cstr) i32\nfn main() { _ = puts("hi") }\n', 'extern fn requires `#file(raw)`'),
    ('#file(link("c"))\nfn main() {}\n', '#file(link(...)) requires #file(raw)'),
    ('fn main() {\n  #asm("nop")\n}\n', '#asm requires `#file(raw)`'),
]
for src, msg in RAW_CASES:
    check_src(src, expect_ok=False, expect_err=msg)
    check_src('#file(raw)\n' + src, expect_ok=True)

# 3. Call-site exclusivity: reject aliasing mutable container / region / payload enum
check_src('''
fn boom(xs: *[..]i32, elem: *i32) i32 in region {
  #push(xs, 99)
  return elem.*
}
fn main() {
  region {
    xs: [..]i32
    #push(&xs, 1)
    _ = boom(&xs, &xs[0])
  }
}
''', expect_ok=False, expect_err='cannot pass a mutable container and a borrow from it')

check_src('''
fn boom(xs: *[..]i32, elem: *i32) i32 in region {
  #push(xs, 99)
  return elem.*
}
fn main() {
  region {
    xs: [..]i32
    #push(&xs, 1)
    p := &xs[0]
    _ = boom(&xs, p)
  }
}
''', expect_ok=False, expect_err='cannot pass a mutable container and a borrow from it')

check_src('''
nocopy struct State {
  a: [..]i32,
  b: [..]i32,
}
fn both(s: *State, a: *[..]i32) {
  _ = s
  _ = a
}
fn main() {
  region {
    s: State
    both(&s, &s.a)
  }
}
''', expect_ok=False, expect_err='overlapping mutable borrow')

# Disjoint struct fields and plain fixed slices ARE allowed!
check_src('''
nocopy struct State {
  a: [..]i32,
  b: [..]i32,
}
fn disjoint(a: *[..]i32, b: *[..]i32) in region {
  #push(a, 1)
  #push(b, 2)
}
fn inplace_xor(dst: []u8, src: []const u8) {
  for i in 0..dst.len { dst[i] ^= src[i] }
}
fn main() {
  region {
    s: State
    disjoint(&s.a, &s.b)
    buf: [8]u8
    inplace_xor(buf[..], buf[..])
  }
}
''', expect_ok=True)

# Payload enum aliasing rejected
check_src('''
enum Val { Int(i64), Text(str) }
fn mutate(a: *Val, b: *const Val) {
  a.* = Val.Int(1)
  _ = b
}
fn main() {
  v := Val.Text("hi")
  mutate(&v, &v)
}
''', expect_ok=False, expect_err='overlapping mutable borrow')

# 4. Local struct stashed borrows (#1a): container invalidation & call-site aliasing
check_src('''
struct Holder { p: *i32 }
fn main() {
  region {
    xs: [..]i32
    #push(&xs, 1)
    h := Holder{ p: &xs[0] }
    #push(&xs, 2)
    _ = h.p.*
  }
}
''', expect_ok=False, expect_err='borrowed reference cannot be used after its container was modified')

check_src('''
struct Holder { p: *i32 }
fn main() {
  region {
    xs: [..]i32
    #push(&xs, 1)
    h: Holder
    h.p = &xs[0]
    #push(&xs, 2)
    _ = h.p.*
  }
}
''', expect_ok=False, expect_err='borrowed reference cannot be used after its container was modified')

check_src('''
struct Holder { p: *i32 }
fn main() {
  region {
    xs: [..]i32
    #push(&xs, 1)
    h := Holder{ p: &xs[0] }
    #push(&xs, 2)
    h = Holder{ p: &xs[1] }
    _ = h.p.*
  }
}
''', expect_ok=True)

check_src('''
struct Holder { p: *i32 }
fn boom(xs: *[..]i32, h: Holder) i32 in region {
  #push(xs, 99)
  return h.p.*
}
fn main() {
  region {
    xs: [..]i32
    #push(&xs, 1)
    h := Holder{ p: &xs[0] }
    _ = boom(&xs, h)
  }
}
''', expect_ok=False, expect_err='cannot pass a mutable container and a borrow from it')

check_src('''
struct Holder { p: *i32 }
fn boom(xs: *[..]i32, h: Holder) i32 in region {
  #push(xs, 99)
  return h.p.*
}
fn main() {
  region {
    xs: [..]i32
    #push(&xs, 1)
    _ = boom(&xs, Holder{ p: &xs[0] })
  }
}
''', expect_ok=False, expect_err='cannot pass a mutable container and a borrow from it')

# 5. Global + parameter aliasing (#2)
check_src('''
g_xs: [..]i32
fn mutate_global(elem: *const i32) i32 in region {
  #push(&g_xs, 42)
  return elem.*
}
fn main() {
  region {
    #push(&g_xs, 1)
    _ = mutate_global(&g_xs[0])
  }
}
''', expect_ok=False, expect_err='overlapping mutable borrow of global variable')

check_src('''
g_xs: [..]i32
fn read_only(elem: *const i32) i32 {
  return elem.* + #cast(i32, g_xs.len)
}
fn main() {
  region {
    #push(&g_xs, 1)
    _ = read_only(&g_xs[0])
  }
}
''', expect_ok=True)

# 6. Safe threading (Send/Sync + rawptr escape hatch) & multi-threaded global safety (#3 + #4)
check_src('''
use "std/thread"
fn worker(x: *i64) { _ = x }
fn main() {
  region {
    arg: i64 = 1
    t := thread.spawn(worker, &arg, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_ok=False, expect_err='is not Send')

# Manual spawn_raw requires #file(raw) to cast rawptr -> *i64 or fn(*i64) -> fn(rawptr)
check_src('''
use "std/thread"
fn worker(p: rawptr) {
  x := #cast(*i64, p)
  x.* += 1
}
fn main() {
  region {
    arg: i64 = 1
    t := thread.spawn_raw(worker, &arg, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_ok=False, expect_err='requires `#file(raw)`')

check_src('''#file(raw)
use "std/thread"
fn worker(p: rawptr) {
  x := #cast(*i64, p)
  x.* += 1
}
fn main() {
  region {
    arg: i64 = 1
    t := thread.spawn_raw(worker, &arg, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_ok=True)

# scope_spawn, parallel_for, and pool.submit all enforce Send/Sync in safe code
check_src('''
use "std/thread"
struct Unsync { n: i64 }
fn body(s: *const Unsync, a: usize, b: usize) {
  _ = s
  _ = a
  _ = b
}
fn main() {
  u := Unsync{ n: 1 }
  thread.parallel_for(10, &u, body) catch {}
}
''', expect_ok=False, expect_err='is not Sync')

check_src('''
use "std/thread/pool"
struct Unsync { n: i64 }
fn work(s: *const Unsync) { _ = s }
fn main() {
  region {
    p := pool.open(pool.Options{ workers: 1 }) catch { return }
    defer pool.stop(p) catch {}
    u := Unsync{ n: 1 }
    _ = pool.submit(p, work, &u)
  }
}
''', expect_ok=False, expect_err='is not Sync')

# Direct unsynchronized mutable global in multi-threaded program -> compile error
check_src('''
use "std/thread"
g_counter: i64 = 0
fn worker(x: i64) {
  _ = x
  g_counter += 1
}
fn main() {
  region {
    t := thread.spawn(worker, #cast(i64, 1), thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_ok=False, expect_err='unsynchronized access to mutable global')

# Indirect function pointer touching mutable global in multi-threaded program (#3) -> compile error
check_src('''
use "std/thread"
g_counter: i64 = 0
fn sneaky() {
  g_counter += 1
}
fn worker(cb: fn()) {
  cb()
}
fn main() {
  region {
    t := thread.spawn(worker, sneaky, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_ok=False, expect_err='unsynchronized access to mutable global')

# Bare Mutex + mutable global in multi-threaded safe code (#4) -> compile error (use sync.Locked<T>)
check_src('''
use "std/thread"
use "std/sync"
g_lock: sync.Mutex
g_shared: i64 = 0
fn worker(x: i64) {
  _ = x
  sync.lock(&g_lock)
  g_shared += 1
  sync.unlock(&g_lock)
}
fn main() {
  region {
    t := thread.spawn(worker, #cast(i64, 1), thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_ok=False, expect_err='unsynchronized access to mutable global')

# Synchronized global (sync.Locked / Atomic / thread_local) compiles cleanly in safe multi-threaded code
check_src('''
use "std/thread"
use "std/sync"
use "core/sync/atomic"
g_shared: sync.Locked<i64>
g_atom: atomic.AtomicU64
thread_local tl_val: i64 = 0
fn worker(x: i64) {
  _ = x
  p := sync.acquire(&g_shared)
  p.* += 1
  sync.release(&g_shared)
  _ = atomic.fetch_add_u64(&g_atom, 1, atomic.SeqCst)
  tl_val += 1
}
fn main() {
  region {
    t := thread.spawn(worker, #cast(i64, 1), thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_ok=True)

# Single-threaded program using a plain mutable global still compiles cleanly (even if importing std/thread)
check_src('''
use "std/thread"
g_counter: i64 = 0
fn main() {
  g_counter += #cast(i64, thread.cpu_count())
  _ = g_counter
}
''', expect_ok=True)

# 8. Additional Rule 26/14/8/2/15/28/30 enforcement checks

# #volatile_load / #volatile_store require #file(raw)
check_src('''
fn main() {
  x: u64 = 1
  _ = #volatile_load(u64, #cast(usize, &x))
}
''', expect_ok=False, expect_err='#volatile_load requires `#file(raw)`')

check_src('''
fn main() {
  x: u64 = 1
  #volatile_store(u64, #cast(usize, &x), 9)
}
''', expect_ok=False, expect_err='#volatile_store requires `#file(raw)`')

check_src('''
#file(raw)
fn main() {
  x: u64 = 1
  #volatile_store(u64, #cast(usize, &x), 9)
  _ = #volatile_load(u64, #cast(usize, &x))
}
''', expect_ok=True)

# #file(no_race_check) requires #file(raw)
check_src('''
#file(no_race_check)
fn main() {}
''', expect_ok=False, expect_err='#file(no_race_check) requires #file(raw)')

check_src('''
#file(raw)
#file(no_race_check)
fn main() {}
''', expect_ok=True)

# #cast(rawptr, *const T) requires #file(raw) (Rule 14)
check_src('''
fn main() {
  x: i32 = 1
  p: *const i32 = &x
  _ = #cast(rawptr, p)
}
''', expect_ok=False, expect_err='pointer #cast requires `#file(raw)`')

# #cast(str, bytes) works on []const u8 and []u8 as a shallow read-only view (Rule 8 & Rule 14)
check_src('''
fn main() {
  buf: []const u8 = "abc"
  _ = #cast(str, buf)
}
''', expect_ok=True)

# export fn requires #file(raw)
check_src('''
export fn foo "my_test_sym"() i32 { return 1 }
fn main() { _ = foo() }
''', expect_ok=False, expect_err='export fn requires `#file(raw)`')

check_src('''
#file(raw)
export fn foo "my_test_sym"() i32 { return 1 }
fn main() { _ = foo() }
''', expect_ok=True)

# Locals cannot shadow module-level types (Rule 1 & Rule 2)
check_src('''
struct MyType { x: i32 }
fn main() {
  MyType := 1
  _ = MyType
}
''', expect_ok=False, expect_err='shadow')

# Owned-region assignment evaluates target (LHS) before value (RHS) (Rule 15)
with tempfile.TemporaryDirectory(prefix='dyn-rule15-') as tmp:
    p = Path(tmp) / 'main.dyn'
    p.write_text('''
order: i32 = 0
struct Box { mem: region, xs: []u8 }
fn pick_lhs() usize {
  order = order * 10 + 1
  return 0
}
fn make_rhs() Box {
  order = order * 10 + 2
  b := Box{}
  in b.mem { b.xs = #alloc_many(u8, 16) }
  return #take(&b)
}
fn main() {
  arr: [2]Box
  in arr[0].mem { arr[0].xs = #alloc_many(u8, 8) }
  arr[pick_lhs()] = make_rhs()
  if order != 12 { #panic("LHS not evaluated before RHS") }
}
''')
    run_res = subprocess.run([DYN, 'run', str(p)], capture_output=True, text=True, env=ENV)
    assert run_res.returncode == 0, f'owned-region LHS-before-RHS failed:\n{run_res.stdout}{run_res.stderr}'

# Zeroing raw storage before casting to a struct with owned region does not destroy garbage bytes
with tempfile.TemporaryDirectory(prefix='dyn-init-region-') as tmp:
    p = Path(tmp) / 'main.dyn'
    p.write_text('''
#file(raw)
use "core/slice"
struct Holder { mem: region, xs: []u8 }
fn main() {
  raw: [8]u64
  for i in 0..raw.len { raw[i] = 0xAAAAAAAAAAAAAAAA }
  slice.zero(raw[..])
  ptr := #cast(*Holder, &raw[0])
  in ptr.mem { ptr.xs = #alloc_many(u8, 32) }
  ptr.* = Holder{}
}
''')
    run_res = subprocess.run([DYN, 'run', str(p)], capture_output=True, text=True, env=ENV)
    assert run_res.returncode == 0, f'zeroed raw region struct failed:\n{run_res.stdout}{run_res.stderr}'

# --fp-contract=fast requires --release (Rule 30)
with tempfile.TemporaryDirectory(prefix='dyn-fp-contract-') as tmp:
    p = Path(tmp) / 'main.dyn'
    p.write_text('fn main() {}\n')
    fp_res = subprocess.run([DYN, 'build', str(p), '--fp-contract=fast', '--output', str(Path(tmp) / 'out')], capture_output=True, text=True, env=ENV)
    assert fp_res.returncode != 0 and '--release' in (fp_res.stdout + fp_res.stderr), f'expected --fp-contract=fast to require --release:\n{fp_res.stdout}{fp_res.stderr}'

# Rule 28: custom user #file(raw) pthread_create wrapper triggers multi-threaded safe global enforcement
with tempfile.TemporaryDirectory(prefix='dyn-rule28-mt-') as tmp:
    d = Path(tmp)
    (d / 'raw_thr.dyn').write_text('''
#file(raw)
extern fn raw_create "pthread_create"(t: rawptr, attr: rawptr, entry: fn(rawptr) rawptr, arg: rawptr) i32
pub fn launch(entry: fn(rawptr) rawptr) {
  _ = raw_create(nil, nil, entry, nil)
}
''')
    (d / 'main.dyn').write_text('''
g_bad: i64 = 0
fn worker(p: rawptr) rawptr {
  _ = p
  g_bad += 1
  return nil
}
fn main() {
  launch(worker)
}
''')
    mt_res = subprocess.run([DYN, 'check', str(d), '--no-cache'], capture_output=True, text=True, env=ENV)
    assert mt_res.returncode != 0 and 'unsynchronized access to mutable global' in (mt_res.stdout + mt_res.stderr), f'expected custom pthread_create to trigger MT global check:\n{mt_res.stdout}{mt_res.stderr}'

# Safe io.reader<T> / io.writer<T>: custom streams require no #file(raw) and enforce matching T
with tempfile.TemporaryDirectory(prefix='dyn-safe-io-adapters-') as tmp:
    ok_p = Path(tmp) / 'ok.dyn'
    ok_p.write_text('''
use io "core/io"
struct ByteSource { data: []const u8, pos: usize }
struct ByteCount { total: usize }
fn src_read(s: *ByteSource, dst: []u8) usize!io.IoErr {
  if s.pos >= s.data.len { return 0 }
  n := s.data.len - s.pos
  if n > dst.len { n = dst.len }
  for i in 0..n { dst[i] = s.data[s.pos + i] }
  s.pos += n
  return n
}
fn cnt_write(c: *ByteCount, src: []const u8) usize!io.IoErr {
  c.total += src.len
  return src.len
}
fn main() {
  src := ByteSource{ data: "hello dyn" }
  cnt := ByteCount{}
  scratch: [4]u8
  copied := io.copy(io.writer(&cnt, cnt_write), io.reader(&src, src_read), scratch[..]) catch { #panic("copy") }
  if copied != 9 || cnt.total != 9 { #panic("bad count") }
}
''')
    ok_res = subprocess.run([DYN, 'run', str(ok_p)], capture_output=True, text=True, env=ENV)
    assert ok_res.returncode == 0, f'safe io.reader/io.writer failed:\n{ok_res.stdout}{ok_res.stderr}'

    bad_p = Path(tmp) / 'bad.dyn'
    bad_p.write_text('''
use io "core/io"
struct A { x: usize }
struct B { y: usize }
fn read_b(b: *B, dst: []u8) usize!io.IoErr { _ = b; _ = dst; return 0 }
fn main() {
  a := A{}
  _ = io.reader(&a, read_b)
}
''')
    bad_res = subprocess.run([DYN, 'check', str(bad_p)], capture_output=True, text=True, env=ENV)
    assert bad_res.returncode != 0, f'expected mismatched io.reader<T> to fail typecheck:\n{bad_res.stdout}{bad_res.stderr}'

print('PASS safety-guarantees: #file(raw) opt-in, exclusivity, stashed borrows, global aliasing, safe/raw threading, rule enforcement')
