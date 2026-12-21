#!/usr/bin/env python3
"""Tests `dyn vet` region & performance lints:
1. Dead `mem: region` field on a scalar-only struct.
2. Unused `in region` function signature.
3. Loop-local allocation inside an outer region (suggests `region scratch { ... }`).
4. Redundant map double lookup (`if k in m { _ = m[k] }`).
5. Zero false positives on idiomatic region code.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())


def run_vet(source: str, *, expect_warn: bool = True) -> str:
    with tempfile.TemporaryDirectory(prefix='dyn-region-vet-') as td:
        d = Path(td)
        (d / 'main.dyn').write_text(source)
        env = dict(os.environ, DYN_SDK=str(ROOT))
        res = subprocess.run([DYN, 'vet', str(d)], capture_output=True, text=True, timeout=30, env=env)
        want_rc = 1 if expect_warn else 0
        assert res.returncode == want_rc, f'dyn vet rc={res.returncode} (want {want_rc}):\n{res.stdout}\n{res.stderr}'
        return res.stdout + res.stderr


# 1. Dead `mem: region` on scalar-only struct
out = run_vet(r'''
struct Counter {
  n: i64,
  mem: region,
}
fn main() {
  c: Counter
  _ = c.n
}
''')
assert "drop the 'region' field" in out, out
print('PASS vet:dead-region-field')

# 2. Unused `in region` function signature
out = run_vet(r'''
fn add(a: i64, b: i64) i64 in region {
  return a + b
}
fn main() {
  region {
    _ = add(1, 2)
  }
}
''')
assert "remove 'in region'" in out, out
print('PASS vet:unused-in-region')

# 3. Loop-local allocation in outer region
out = run_vet(r'''
fn main() {
  region outer {
    total: usize = 0
    for i in 0..10 {
      _ = i
      tmp := #clone("scratch")
      total += tmp.len
    }
    _ = total
  }
}
''')
assert "wrap loop work in 'region scratch { ... }'" in out, out
print('PASS vet:loop-local-alloc')

# 4. Redundant map double lookup (`if k in m { ... m[k] ... }`)
out = run_vet(r'''
fn main() {
  region {
    m: map[str]i64
    m["a"] = 1
    if "a" in m {
      v := m["a"] catch 0
      _ = v
    }
  }
}
''')
assert 'redundant map lookup' in out, out
print('PASS vet:redundant-map-lookup')

# 5. Clean idiomatic code triggers ZERO region warnings
out = run_vet(r'''
struct Doc {
  title: str,
  mem: region,
}
fn make_tag(s: str) str in region {
  return #clone(s)
}
fn main() {
  region app {
    kept: [..]str
    #reserve(&kept, 4)
    for i in 0..4 {
      _ = i
      region scratch(from: &app) {
        tmp := #clone("scratch")
        _ = tmp.len
      }
      s := make_tag("kept")
      #push(&kept, s)
    }
    m: map[str]i64
    #upsert(&m, "a", 0).* += 1
    v := m["a"] catch 0
    _ = v
    d: Doc
    in d.mem { d.title = #clone("ok") }
    _ = d.title.len
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', f'expected zero vet warnings on clean code, got:\n{out}'
print('PASS vet:clean-zero-warnings')
# 6. Missing `#reserve` in bounded loop
out = run_vet(r'''
fn main() {
  region {
    xs: [..]usize
    for i in 0..10 {
      #push(&xs, i)
    }
    _ = xs.len
  }
}
''')
assert "without '#reserve'" in out, out
print('PASS vet:missing-reserve')

# 7. Tiny struct with `mem: region` stored in `[..]T`
out = run_vet(r'''
struct Person {
  id: u64,
  name: str,
  mem: region,
}
struct Team {
  people: [..]Person,
}
fn main() {
  region {
    t: Team
    _ = t.people.len
  }
}
''')
assert "tiny struct owning a 'region' stored in a collection" in out, out
print('PASS vet:tiny-region-in-collection')

# 7b. Allocating inside a mutex lock warns; allocating after unlock stays clean
out = run_vet(r'''
use "std/sync"
fn main() {
  m: sync.Mutex
  region {
    sync.lock(&m)
    p := #alloc(i64)
    p.* = 42
    sync.unlock(&m)
  }
}
''')
assert "allocating inside a mutex lock" in out, out
print('PASS vet:alloc-in-mutex')

out = run_vet(r'''
use "std/sync"
fn main() {
  m: sync.Mutex
  x: i64 = 0
  region {
    sync.lock(&m)
    x += 1
    sync.unlock(&m)
    p := #alloc(i64)
    p.* = x
  }
}
''', expect_warn=False)
assert "allocating inside a mutex lock" not in out, out
print('PASS vet:clean-outside-mutex')

# 8. `--region-stats` telemetry output + small-entity sub-pool + loop pin hoisting
with tempfile.TemporaryDirectory(prefix='dyn-region-stats-') as td:
    p = Path(td) / 'main.dyn'
    p.write_text(r'''
struct Item {
  name: str,
  mem: region,
}
fn main() {
  region req(label: "req") {
    xs: [..]usize
    #reserve(&xs, 32)
    for i in 0..32 { #push(&xs, i) }
    it: Item
    in it.mem { it.name = #clone("tiny") }
    total: usize = 0
    for i in 0..1000 {
      _ = i
      total += it.name.len
    }
    if total != 4000 { #panic("bad") }
  }
}
''')
    env = dict(os.environ, DYN_SDK=str(ROOT))
    res = subprocess.run([DYN, 'run', '--region-stats', str(p)], capture_output=True, text=True, timeout=30, env=env)
    assert res.returncode == 0, f'--region-stats failed:\n{res.stdout}\n{res.stderr}'
    assert 'region\tentries\tpeak_bytes\ttotal_bytes\tos_maps\tresizes\tallocs' in res.stderr, res.stderr
    req_lines = [ln for ln in res.stderr.splitlines() if ln.startswith('req\t')]
    assert len(req_lines) == 1, res.stderr
    cols = req_lines[0].split('\t')
    assert len(cols) == 7, cols
    assert int(cols[1]) == 1 and int(cols[6]) >= 1, cols
print('PASS region-stats')

# 9. `std/testing` allocation count & `dyn bench` allocs/op + bytes/op
with tempfile.TemporaryDirectory(prefix='dyn-alloc-count-') as td:
    d = Path(td)
    (d / 'main.dyn').write_text(r'''
use "std/testing"

fn test_alloc_count() {
  region {
    m0 := testing.alloc_begin()
    x: i64 = 1 + 2
    _ = x
    testing.expect_no_alloc(m0, "arithmetic should not allocate")
    testing.expect_equal(testing.alloc_count(m0), 0, "zero allocs")

    m1 := testing.alloc_begin()
    a := #clone("hello")
    b := #clone("world")
    _ = a.len + b.len
    testing.expect_equal(testing.alloc_count(m1), 2, "two clones = two allocs")
    testing.expect_alloc_count_at_most(m1, 2, "at most 2 allocs")
    testing.expect_alloc_at_most(m1, 10, "10 bytes for hello + world")
  }
}

fn bench_zero() {
  s: usize = 0
  for i in 0..10 { s += i }
  _ = s
}

fn bench_two_clones() {
  region {
    a := #clone("hello")
    b := #clone("world")
    _ = a.len + b.len
  }
}
''')
    env = dict(os.environ, DYN_SDK=str(ROOT))
    t = subprocess.run([DYN, 'test', str(d)], capture_output=True, text=True, timeout=30, env=env)
    assert t.returncode == 0, f'dyn test alloc_count failed:\n{t.stdout}\n{t.stderr}'
    b = subprocess.run([DYN, 'bench', '--iterations', '50', str(d)], capture_output=True, text=True, timeout=30, env=env)
    assert b.returncode == 0, f'dyn bench failed:\n{b.stdout}\n{b.stderr}'
    assert 'BENCH bench_zero:' in b.stdout and 'allocs=0/op bytes=0/op' in b.stdout, b.stdout
    assert 'BENCH bench_two_clones:' in b.stdout and 'allocs=2/op bytes=10/op' in b.stdout, b.stdout
print('PASS alloc-count-and-bench')

# 10. New `dyn vet` excessive-allocation lints
# 10a. Unconditional map insert in bounded loop without `#reserve`
out = run_vet(r'''
fn main() {
  region {
    m: map[usize]usize
    for i in 0..10 {
      m[i] = i
    }
    _ = m.len
  }
}
''')
assert "unconditional map insert in a bounded loop without '#reserve'" in out, out
print('PASS vet:missing-map-reserve')

# 10b. Map insert with `#reserve` is clean
out = run_vet(r'''
fn main() {
  region {
    m: map[usize]usize
    #reserve(&m, 10)
    for i in 0..10 {
      m[i] = i
    }
    _ = m.len
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:map-with-reserve-clean')

# 10c. Loop-local container in outer region
out = run_vet(r'''
fn main() {
  region outer {
    total: usize = 0
    for i in 0..10 {
      buf: [..]usize
      #push(&buf, i)
      total += buf.len
    }
    _ = total
  }
}
''')
assert "loop-local container allocates in an outer region every iteration" in out, out
print('PASS vet:loop-local-container')

# 10d. Loop-local allocation inside `catch` in outer region
out = run_vet(r'''
fn make_one() str! in region {
  return #clone("abc")
}
fn main() {
  region outer {
    total: usize = 0
    for i in 0..10 {
      _ = i
      s := make_one() catch ""
      total += s.len
    }
    _ = total
  }
}
''')
assert "wrap loop work in 'region scratch { ... }'" in out, out
print('PASS vet:loop-local-catch-alloc')

# 10e. Discarded allocating statement in outer-region loop
out = run_vet(r'''
fn work_alloc(x: usize) in region {
  s := #clone("tmp")
  _ = s.len + x
}
fn main() {
  region outer {
    for i in 0..10 {
      work_alloc(i)
    }
  }
}
''')
assert "loop statement allocates in an outer region every iteration" in out, out
print('PASS vet:loop-discarded-alloc-stmt')

# 10f. Mutating an outer builder via mutable pointer in a loop is NOT flagged
out = run_vet(r'''
fn append_part(out: *[..]u8, b: u8) in region {
  #push(out, b)
}
fn main() {
  region outer {
    out: [..]u8
    #reserve(&out, 10)
    i: usize = 0
    for i < 10 {
      append_part(&out, #cast(u8, i))
      i += 1
    }
    _ = out.len
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:loop-mut-ptr-builder-clean')

# 10g. Transitive escape via loop-local struct pushed to outer list is NOT flagged
out = run_vet(r'''
struct Item {
  parts: []usize,
}
fn main() {
  region outer {
    items: [..]Item
    #reserve(&items, 4)
    for i in 0..4 {
      parts: [..]usize
      #reserve(&parts, 2)
      #push(&parts, i)
      it: Item
      it.parts = parts[..]
      #push(&items, it)
    }
    _ = items.len
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:transitive-struct-escape-clean')

# 10h. O(N^2) string growth in a loop
out = run_vet(r'''
fn grow_str(a: str, b: str) str in region {
  buf: [..]u8
  #reserve(&buf, a.len + b.len)
  for c in #cast([]const u8, a) { #push(&buf, c) }
  for c in #cast([]const u8, b) { #push(&buf, c) }
  return #cast(str, buf[..])
}
fn main() {
  region {
    acc := ""
    for i in 0..10 {
      _ = i
      acc = grow_str(acc, "x")
    }
    _ = acc.len
  }
}
''')
assert "O(N^2) string growth in a loop" in out, out
print('PASS vet:quadratic-string-growth')

# 10i. Large static global (>= 1 MiB) bloating .bss
out = run_vet(r'''
struct BigSlot {
  buf: [4096]u8,
}
big_table: [512]BigSlot
fn main() {
  _ = big_table[0].buf[0]
}
''')
assert "large static global (2048 KiB) bloats '.bss'" in out, out
print('PASS vet:large-static-global')

# 10j. Blocking I/O or sleep while holding a mutex lock
out = run_vet(r'''
use "std/sync"
use "std/time"
fn main() {
  m: sync.Mutex
  sync.lock(&m)
  time.sleep(1)
  sync.unlock(&m)
}
''')
assert "blocking I/O or sleep while holding a mutex lock" in out, out
print('PASS vet:blocking-io-in-mutex')

# 10k. `testing.expect` failure-message formatting in a test loop is NOT flagged
out = run_vet(r'''
use "std/testing"
fn make_msg(i: usize) str in region {
  _ = i
  return #clone("mismatch")
}
fn main() {
  region {
    for i in 0..4 {
      testing.expect(i < 10, make_msg(i))
    }
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:testing-expect-loop-clean')

# 10l. Condition-loop `#push` without `#reserve`
out = run_vet(r'''
fn main() {
  region {
    xs: [..]usize
    i: usize = 0
    for i < 10 {
      #push(&xs, i)
      i += 1
    }
    _ = xs.len
  }
}
''')
assert "without '#reserve'" in out, out
print('PASS vet:cond-loop-missing-reserve')

# 10m. Shallow-copying a pointer-bearing struct from a param into a region allocation
out = run_vet(r'''
struct Node {
  kind: i32,
  text: str,
}
fn clone_node(src: *const Node) *Node in region {
  out := #alloc(Node)
  out.* = src.*
  out.text = #clone(src.text)
  return out
}
fn main() {
  region {
    n := Node{ kind: 1, text: "a" }
    _ = clone_node(&n)
  }
}
''')
assert "shallow-copying struct with pointer/slice/str fields" in out, out
print('PASS vet:shallow-struct-copy-in-region')

# 10n. Explicit struct literal construction in `in region` is clean
out = run_vet(r'''
struct Node {
  kind: i32,
  text: str,
}
fn clone_node(src: *const Node) *Node in region {
  out := #alloc(Node)
  out.* = .{ kind: src.kind, text: #clone(src.text) }
  return out
}
fn main() {
  region {
    n := Node{ kind: 1, text: "a" }
    _ = clone_node(&n)
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:explicit-struct-literal-clean')

# 11. `dyn vet` concurrency race lint: unsynchronized mutable global from spawned thread
out = run_vet(r'''
use "std/thread"
g_counter: i64 = 0
fn worker(x: *i64) {
  _ = x
  g_counter += 1
}
fn main() {
  region {
    arg: i64 = 1
    t := thread.spawn(worker, &arg, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''')
assert "unsynchronized access to mutable global 'g_counter' from a spawned thread" in out, out
print('PASS vet:unsync-global-from-thread')

# 11b. Mutex-locked, atomic, and thread_local globals in spawned threads are clean
out = run_vet(r'''
use "std/thread"
use "std/sync"
use "core/sync/atomic"
g_lock: sync.Mutex
g_shared: i64 = 0
g_atomic: atomic.AtomicU64
thread_local tl_counter: i64 = 0
fn worker(x: *i64) {
  _ = x
  sync.lock(&g_lock)
  g_shared += 1
  sync.unlock(&g_lock)
  _ = atomic.fetch_add_u64(&g_atomic, 1, atomic.SeqCst)
  tl_counter += 1
}
fn main() {
  region {
    arg: i64 = 1
    t := thread.spawn(worker, &arg, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:locked-atomic-tls-global-clean')

# 12. `dyn bench --budget <file>` allocation regression budget
with tempfile.TemporaryDirectory(prefix='dyn-bench-budget-') as td:
    d = Path(td)
    budget_file = d / 'alloc-budget.tsv'
    src_v1 = r'''
fn bench_zero() {
  s: usize = 0
  for i in 0..10 { s += i }
  _ = s
}
fn bench_two_clones() {
  region {
    a := #clone("hello")
    b := #clone("world")
    _ = a.len + b.len
  }
}
'''
    (d / 'main.dyn').write_text(src_v1)
    env = dict(os.environ, DYN_SDK=str(ROOT))
    # Missing budget file fails with exit 2
    r_miss = subprocess.run([DYN, 'bench', '--iterations', '20', '--budget', str(budget_file), str(d)],
                            capture_output=True, text=True, timeout=30, env=env)
    assert r_miss.returncode == 2 and 'cannot open budget file' in r_miss.stderr, (r_miss.returncode, r_miss.stderr)
    # Record baseline with --update
    r_upd = subprocess.run([DYN, 'bench', '--iterations', '20', '--budget', str(budget_file), '--update', str(d)],
                           capture_output=True, text=True, timeout=30, env=env)
    assert r_upd.returncode == 0, f'bench --budget --update failed:\n{r_upd.stdout}\n{r_upd.stderr}'
    assert 'budget updated:' in r_upd.stdout, r_upd.stdout
    btxt = budget_file.read_text()
    assert 'bench_zero\tallocs=0\tbytes=0' in btxt, btxt
    assert 'bench_two_clones\tallocs=2\tbytes=10' in btxt, btxt
    # Re-run against budget: passes
    r_ok = subprocess.run([DYN, 'bench', '--iterations', '20', '--budget', str(budget_file), str(d)],
                          capture_output=True, text=True, timeout=30, env=env)
    assert r_ok.returncode == 0 and 'budget result: ok. 2 checked; 0 regressions' in r_ok.stdout, (r_ok.returncode, r_ok.stdout, r_ok.stderr)
    # Introduce an allocation regression: fails with exit 1
    src_v2 = src_v1.replace('b := #clone("world")', 'b := #clone("world")\n    c := #clone("extra")\n    _ = c.len')
    (d / 'main.dyn').write_text(src_v2)
    r_reg = subprocess.run([DYN, 'bench', '--iterations', '20', '--budget', str(budget_file), str(d)],
                           capture_output=True, text=True, timeout=30, env=env)
    assert r_reg.returncode == 1, f'expected regression failure, got {r_reg.returncode}:\n{r_reg.stdout}\n{r_reg.stderr}'
    assert 'BUDGET REGRESSION bench_two_clones: allocs=3/op (budget 2/op), bytes=15/op (budget 10/op)' in r_reg.stdout, r_reg.stdout
print('PASS bench:alloc-regression-budget')

# 13. New region configuration & lifecycle guards (9 guards + clean cases)
# 13a. Guard 1: zero_on_exit: true on a large region (>= 1 MiB) — lexical & struct default
out = run_vet(r'''
struct BigVault {
  buf: []u8,
  mem: region = region(limit: 2 * 1024 * 1024, zero_on_exit: true),
}
fn main() {
  region big(limit: 4 * 1024 * 1024, zero_on_exit: true) {
    v: BigVault
    _ = v.buf.len
  }
}
''')
assert "'zero_on_exit: true' on a large region (>= 1 MiB)" in out, out
assert out.count("'zero_on_exit: true' on a large region (>= 1 MiB)") == 2, out
print('PASS vet:zero-on-exit-large-region')

# 13b. Guard 2: zero_on_exit: true combined with huge_pages: true
out = run_vet(r'''
fn main() {
  region hp(huge_pages: true, zero_on_exit: true) {
    s := #clone("x")
    _ = s.len
  }
}
''')
assert "'zero_on_exit: true' combined with 'huge_pages: true'" in out, out
print('PASS vet:zero-on-exit-huge-pages')

# 13c. Guard 3: large #reserve (> 16 KiB) inside a zero_on_exit: true region
out = run_vet(r'''
fn main() {
  region sec(limit: 512 * 1024, zero_on_exit: true) {
    xs: [..]u64
    #reserve(&xs, 4096)
    _ = xs.len
  }
}
''')
assert "large '#reserve' (> 16 KiB) inside a 'zero_on_exit: true' region" in out, out
print('PASS vet:large-reserve-in-zero-on-exit')

# 13d. Guard 4: redundant small_pages: true
out = run_vet(r'''
fn main() {
  region r(small_pages: true) {
    s := #clone("x")
    _ = s.len
  }
}
''')
assert "redundant 'small_pages: true'" in out, out
print('PASS vet:redundant-small-pages')

# 13e. Guard 5: no-op huge_pages: true (limit < 2 MiB and from: sub-region)
out = run_vet(r'''
fn main() {
  region outer {
    region r1(limit: 512 * 1024, huge_pages: true) {
      s := #clone("x")
      _ = s.len
    }
    region r2(from: &outer, huge_pages: true) {
      s := #clone("y")
      _ = s.len
    }
  }
}
''')
assert "'huge_pages: true' has no effect when 'limit:' is below 2 MiB" in out, out
assert "'huge_pages: true' has no effect on a fixed-buffer or 'from:' sub-region" in out, out
print('PASS vet:noop-huge-pages')

# 13f. Guard 6: contradictory block > limit
out = run_vet(r'''
fn main() {
  region r(block: 128 * 1024, limit: 64 * 1024) {
    s := #clone("x")
    _ = s.len
  }
}
''')
assert "'block:' exceeds 'limit:'" in out, out
print('PASS vet:block-exceeds-limit')

# 13g. Guard 7: oversized stack buffer (>= 64 KiB) backing a fixed region
out = run_vet(r'''
fn main() {
  buf: [65536]u8
  region scratch(buf[..]) {
    s := #clone("x")
    _ = s.len
  }
}
''')
assert "oversized stack buffer (64 KiB) backing a fixed region" in out, out
print('PASS vet:oversized-stack-fixed-region')

# 13h. Guard 8: defer registered before a region referencing a local initialized inside it
out = run_vet(r'''
struct Handle {
  fd: i32,
}
fn close_h(h: *Handle) {
  h.fd = -1
}
fn open_h() Handle {
  return Handle{ fd: 3 }
}
fn main() {
  h: Handle
  defer close_h(&h)
  region r {
    h = open_h()
    s := #clone("ok")
    _ = s.len
  }
}
''')
assert "'defer' registered before this 'region' references a local initialized inside the region" in out, out
print('PASS vet:defer-before-region-uaf')

# 13i. Guard 8 clean: resource opened before defer and merely used inside a scratch region
out = run_vet(r'''
struct Handle {
  fd: i32,
}
fn close_h(h: *Handle) {
  h.fd = -1
}
fn open_h() Handle {
  return Handle{ fd: 3 }
}
fn read_h(h: *Handle) i32 {
  return h.fd
}
fn main() {
  h := open_h()
  defer close_h(&h)
  region scratch {
    _ = read_h(&h)
    s := #clone("ok")
    _ = s.len
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:defer-before-scratch-clean')

# 13j. Guard 9: zero_on_exit: true on a process-lifetime region in main()
out = run_vet(r'''
fn serve() {}
fn main() {
  region app(zero_on_exit: true) {
    serve()
  }
}
''')
assert "'zero_on_exit: true' on a process-lifetime region in 'main'" in out, out
print('PASS vet:main-process-lifetime-zero-on-exit')

# 13k. Guard 9 + Guards 1-7 clean: tight secret stack region, T0 boot + T1 app split, valid huge_pages
out = run_vet(r'''
fn serve() {}
fn main() {
  buf: [4096]u8
  region sec(buf[..], label: "app.sec", zero_on_exit: true) {
    xs: [..]u64
    #reserve(&xs, 32)
    s := #clone("secret")
    _ = xs.len + s.len
  }
  region boot(label: "app.boot", limit: 256 * 1024, zero_on_exit: true) {
    tok := #clone("boot-token")
    _ = tok.len
  }
  region app(label: "app.root") {
    region table(label: "app.table", limit: 8 * 1024 * 1024, huge_pages: true) {
      data := #alloc([]u8, 1024)
      _ = data.len
    }
    serve()
  }
}
''', expect_warn=False)
assert out.strip() == 'ok', out
print('PASS vet:all-new-region-guards-clean')

print('ALL REGION VET TESTS PASSED!')
