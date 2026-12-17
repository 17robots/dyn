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
    assert 'region\tentries\tpeak_bytes' in res.stderr, res.stderr
    assert 'req\t1\t' in res.stderr, res.stderr
print('PASS region-stats')

print('ALL REGION VET TESTS PASSED!')
