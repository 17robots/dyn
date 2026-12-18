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

print('ALL REGION VET TESTS PASSED!')
