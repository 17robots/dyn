#!/usr/bin/env python3
"""Stage 3 end-to-end tests for built-in hash maps (`map[K]V` and `map[K, hash, eq]V`):
- `map[str]i64`, `map[i64]i64`, `map[Point]i64` (unique-bytes struct), `map[Color]str` (enum),
  `map[Tag, tag_hash, tag_eq]i64` (custom hash/eq), `map[u64]Document` (nocopy + region auto-release)
- `m[k] = v`, `m[k]` (`V!`), `&m[k]` (`*V!` / `*const V!`), `k in m`, `#upsert`, `#delete` (`bool`),
  `#reserve`, `#clear`, `#clone`, `m.len`, `m.cap`
- `for k in m`, `for k, v in m`, `for k, *v in m`
- `str` key cloning (survives inner scratch region exit under `--check-memory`)
- backward-shift deletion under churn, generic `map[K]V`
- runtime pinned-delete panic + compile-time negative tests
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN_DEBUG = str((BUILD / 'dyn').resolve())
DYN_RELEASE = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())


def run_dyn(source: str, *, compiler: str = DYN_DEBUG, extra_build: list[str] | None = None,
            expect_compile_fail: str | None = None, expect_runtime_fail: str | None = None,
            expect_stdout: str | None = None, label: str = 'case'):
    with tempfile.TemporaryDirectory(prefix='dyn-region-s3-') as td:
        d = Path(td)
        (d / 'main.dyn').write_text(source)
        out_bin = d / 'prog'
        cmd = [compiler, 'build', str(d), '--no-cache', '--quiet', '--output', str(out_bin)]
        if extra_build:
            cmd.extend(extra_build)
        env = dict(os.environ, DYN_SDK=str(ROOT))
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=60, env=env)
        if expect_compile_fail is not None:
            assert res.returncode != 0, f'{label}: expected compile failure ({expect_compile_fail}), but succeeded!'
            combined = res.stdout + res.stderr
            assert expect_compile_fail in combined, f'{label}: expected {expect_compile_fail!r} in:\n{combined}'
            return
        assert res.returncode == 0, f'{label}: compile failed:\n{res.stdout}\n{res.stderr}'
        run = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=30)
        if expect_runtime_fail is not None:
            assert run.returncode != 0, f'{label}: expected runtime panic ({expect_runtime_fail}), exited 0! stdout={run.stdout!r}'
            combined = run.stdout + run.stderr
            assert expect_runtime_fail in combined, f'{label}: expected {expect_runtime_fail!r} in:\n{combined}'
            return
        assert run.returncode == 0, f'{label}: runtime failed ({run.returncode}):\n{run.stdout}\n{run.stderr}'
        if expect_stdout is not None:
            assert run.stdout == expect_stdout, f'{label}: stdout mismatch:\ngot:  {run.stdout!r}\nwant: {expect_stdout!r}'


HAPPY = r'''
use "core/mem"
use "std/console"

enum LookupErr {
  Missing,
}

enum Color {
  Red,
  Green,
  Blue,
}

struct Point {
  x: i32,
  y: i32,
}

struct ModKey {
  id: u64,
}

fn mod_hash(k: ModKey) u64 {
  // Deliberately small hash space (mod 4) to stress linear probing + backward-shift delete!
  return k.id & 3
}

fn mod_eq(a: ModKey, b: ModKey) bool {
  return a.id == b.id
}

struct Document {
  title: str,
  lines: [..]str,
  mem: region,
}

fn doc_open(name: str, first: str) Document {
  d: Document
  in d.mem {
    d.title = mem.clone(name)
    #push(&d.lines, mem.clone(first))
  }
  return #take(&d)
}

fn require_key(m: *const map[str]i64, k: str) i64!LookupErr {
  p := #get(m, k) catch { fail .Missing }
  return p.*
}

fn get_or<K, V>(m: *const map[K]V, k: K, def: V) V {
  p := #get(m, k) catch { return def }
  return p.*
}

fn doc_read_title(docs: *const map[u64]Document, id: u64) str! in region {
  d := try #get(docs, id)
  return mem.clone(d.title)
}

fn main() {
  region app {
    // 1. Basic map[str]i64: empty, reserve, #set, overwrite, #get, catch, in, #delete, #clear, #clone
    hits: map[str]i64
    console.println("empty:{},{}", hits.len, hits.cap)
    #reserve(&hits, 16)
    console.println("reserved:{},{}", hits.len, hits.cap >= 16)

    #set(&hits, "/home", 10)
    #set(&hits, "/about", 20)
    #set(&hits, "", 99)
    #set(&hits, "/home", 15)

    // Key from a short-lived scratch region must be explicitly cloned into `hits`'s region!
    region scratch {
      tmp := mem.clone("/scratch-key")
      in app {
        #set(&hits, mem.clone(tmp), 77)
      }
    }

    h1 := get_or(&hits, "/home", -1)
    h2 := get_or(&hits, "/missing", -1)
    h3 := get_or(&hits, "", -1)
    h4 := get_or(&hits, "/scratch-key", -1)
    console.println("str:{},{},{},{},{},{}", hits.len, h1, h2, h3, h4, "/about" in hits)
    console.println("miss-in:{},req:{},{}", "/nope" in hits,
                    require_key(&hits, "/about") catch -5,
                    require_key(&hits, "/nope") catch -5)

    // Explicit get-or-set pattern (replaces removed #upsert)
    p_cnt := #get(&hits, "/count") catch nil
    if p_cnt != nil { p_cnt.* += 1 } else { #set(&hits, "/count", 1) }
    p_cnt2 := #get(&hits, "/count") catch nil
    if p_cnt2 != nil { p_cnt2.* += 4 } else { #set(&hits, "/count", 4) }
    p_home := #get(&hits, "/home") catch { #panic("missing /home") }
    p_home.* += 5
    console.println("upsert:{},{}", get_or(&hits, "/count", -1), get_or(&hits, "/home", -1))

    // #get(&m, k) mutable & const pointer lookup
    p_about := #get(&hits, "/about") catch { #panic("missing /about") }
    p_about.* += 2
    console.println("ref:{}", get_or(&hits, "/about", -1))

    // Iteration: for k in m, for k, v in m, for k, *v in m
    key_count: usize = 0
    for _ in hits { key_count += 1 }
    sum_before: i64 = 0
    for _, v in hits { sum_before += v }
    for _, *v in hits { v.* += 1 }
    sum_after: i64 = 0
    for _, v in hits { sum_after += v }
    console.println("iter:{},{},{}", key_count, sum_before, sum_after)

    // #clone(&hits), #delete(&hits, k), #clear(&hits)
    cloned := mem.clone_map(&hits)
    d1 := #delete(&hits, "/about") catch -1
    d2 := #delete(&hits, "/about") catch -1
    console.println("del:{},{},{},{}", d1, d2, hits.len, cloned.len)
    #clear(&hits)
    console.println("clear:{},{}", hits.len, "/home" in hits)

    // 2. Heavy map[i64]i64 growth + deletion churn + generic get_or
    nums: map[i64]i64
    for i in 0..500 {
      k := #cast(i64, i)
      #set(&nums, k, k * 3)
    }
    for i in 0..250 {
      _ = #delete(&nums, #cast(i64, i * 2)) catch {}
    }
    odd_ok: usize = 0
    even_gone: usize = 0
    for i in 0..500 {
      k := #cast(i64, i)
      if i % 2 == 1 {
        if get_or(&nums, k, #cast(i64, -1)) == k * 3 { odd_ok += 1 }
      } else {
        if !(k in nums) { even_gone += 1 }
      }
    }
    console.println("nums:{},{},{},{}", nums.len, odd_ok, even_gone, get_or(&nums, #cast(i64, 99), #cast(i64, -1)))

    // 3. Unique-bytes struct key `map[Point]i64` + enum key `map[Color]str`
    grid: map[Point]i64
    #set(&grid, Point{ x: 1, y: 2 }, 100)
    #set(&grid, Point{ x: -3, y: 4 }, 200)
    palette: map[Color]str
    #set(&palette, Color.Red, "red")
    #set(&palette, Color.Blue, "blue")
    console.println("struct-enum:{},{},{}",
                    get_or(&grid, Point{ x: 1, y: 2 }, #cast(i64, 0)),
                    get_or(&grid, Point{ x: 9, y: 9 }, #cast(i64, -1)),
                    get_or(&palette, Color.Blue, "none"))

    // 4. Custom hash/eq with heavy hash collisions (tests backward-shift wrap-around!)
    coll: map[ModKey, mod_hash, mod_eq]i64
    for i in 0..20 {
      #set(&coll, ModKey{ id: #cast(u64, i) }, #cast(i64, i * 10))
    }
    for i in 0..10 {
      _ = #delete(&coll, ModKey{ id: #cast(u64, i * 2) }) catch {}
    }
    coll_sum: i64 = 0
    for i in 0..20 {
      p := #get(&coll, ModKey{ id: #cast(u64, i) }) catch nil
      if p != nil { coll_sum += p.* }
    }
    console.println("custom:{},{}", coll.len, coll_sum)

    // 5. map[u64]Document (`nocopy` + `mem: region` auto-release on overwrite, #get mutation, #delete, #clear, exit)
    docs: map[u64]Document
    #set(&docs, 1, doc_open("a.md", "alpha"))
    #set(&docs, 2, doc_open("b.md", "beta"))
    #set(&docs, 3, doc_open("c.md", "gamma"))
    // Overwrite key 1 -> auto-releases old a.md region
    #set(&docs, 1, doc_open("a2.md", "alpha2"))
    // #get on existing key 2 -> mutable pointer for in-place update without copying nocopy Document!
    u2 := #get(&docs, 2) catch { #panic("missing doc 2") }
    in u2.mem {
      #push(&u2.lines, mem.clone("beta2"))
    }
    // Delete key 3 -> discarded Document auto-releases c.md region
    del3 := true
    _ = #delete(&docs, 3) catch { del3 = false }
    t1 := doc_read_title(&docs, 1) catch "err"
    t2 := doc_read_title(&docs, 2) catch "err"
    t3 := doc_read_title(&docs, 3) catch "gone"
    total_lines: usize = 0
    for _, *doc in docs {
      total_lines += doc.lines.len
    }
    console.println("docs:{},{},{},{},{},{}", del3, docs.len, t1, t2, t3, total_lines)
    #clear(&docs)
    #set(&docs, 9, doc_open("final.md", "omega"))
    console.println("docs2:{},{}", docs.len, doc_read_title(&docs, 9) catch "err")
  }
}
'''

# Math check:
# hits before iter: "/home"=20, "/about"=22, ""=99, "/scratch-key"=77, "/count"=5 => 5 keys, sum = 223, after +=1 => 228
# coll odd keys 1,3,5,7,9,11,13,15,17,19 => sum = 100 * 10 = 1000
EXPECTED_HAPPY = (
    'empty:0,0\n'
    'reserved:0,true\n'
    'str:4,15,-1,99,77,true\n'
    'miss-in:false,req:20,-5\n'
    'upsert:5,20\n'
    'ref:22\n'
    'iter:5,223,228\n'
    'del:23,-1,4,5\n'
    'clear:0,false\n'
    'nums:250,250,250,297\n'
    'struct-enum:100,-1,blue\n'
    'custom:10,1000\n'
    'docs:true,2,a2.md,b.md,gone,3\n'
    'docs2:1,final.md\n'
)

for name, comp, flags in [
    ('happy-debug', DYN_DEBUG, []),
    ('happy-release', DYN_RELEASE, ['--release']),
    ('happy-check-memory', DYN_DEBUG, ['--check-memory']),
]:
    run_dyn(HAPPY, compiler=comp, extra_build=flags, expect_stdout=EXPECTED_HAPPY, label=name)
    print(f'PASS {name}')

# 1b. Regression: auto-pin & region-struct overwrite must not share AST nodes under --race
RACE_REG = r'''
use "core/mem"
use "std/console"

struct Boxed {
  label: str,
  mem: region,
}

struct Holder {
  box: Boxed,
  slot: *Boxed,
}

fn read_and_reset(h: *Holder) str in region {
  out := mem.clone(h.box.label)
  h.box.label = ""
  h.slot.* = Boxed{}
  return out
}

fn main() {
  region {
    b := Boxed{}
    in b.mem { b.label = mem.clone("ok") }
    s := Boxed{}
    in s.mem { s.label = mem.clone("old") }
    h := Holder{ box: #take(&b), slot: &s }
    got := read_and_reset(&h)
    console.println("race:{}", got)
  }
}
'''
run_dyn(RACE_REG, compiler=DYN_DEBUG, extra_build=['--race'], expect_stdout='race:ok\n', label='race-autopin-overwrite')
print('PASS race-autopin-overwrite')

# 1c. Regression: --race must not hoist loop-condition reads or short-circuit RHS reads
RACE_LOOP_SC = r'''
use "std/console"
use "core/strings"

fn main() {
  region {
    // Map rehash with collisions (uses `for nts[dst] != 0 { dst = (dst + 1) & mask }` internally).
    m: map[str]usize
    for i in 0..256 {
      k := strings.format("key-{}", i)
      #set(&m, k, i)
    }
    sum: usize = 0
    for i in 0..256 {
      k := strings.format("key-{}", i)
      p := #get(&m, k) catch { #panic("missing key") }
      sum += p.*
    }
    // Loop condition reading a slice index updated each iteration.
    xs := #alloc_many(u8, 5)
    xs[0] = 1
    xs[1] = 1
    xs[2] = 1
    xs[3] = 0
    idx: usize = 0
    for xs[idx] != 0 {
      idx += 1
    }
    // Short-circuit && reading slice index guarded by bounds check.
    end_ok := !(idx < xs.len && xs[idx] == 1) && !(xs.len < xs.len && xs[xs.len] == 1)
    // Short-circuit && reading pointer deref guarded by nil check.
    p: *const u8 = nil
    nil_ok := !(p != nil && p.* == 1)
    if sum == 32640 && idx == 3 && end_ok && nil_ok {
      console.println("race-loop-sc:ok")
    }
  }
}
'''
run_dyn(RACE_LOOP_SC, compiler=DYN_DEBUG, extra_build=['--race'], expect_stdout='race-loop-sc:ok\n', label='race-loop-and-shortcircuit')
print('PASS race-loop-and-shortcircuit')

# 2. Runtime panic test: deleting a pinned Document inside a map
run_dyn(r'''#file(raw)
use "core/mem"
struct Doc {
  title: str,
  mem: region,
}
fn wipe(docs: *map[u64]Doc, s: str) {
  _ = #delete(docs, 1) catch {}
  _ = s
}
fn main() {
  region {
    docs: map[u64]Doc
    d: Doc
    in d.mem { d.title = mem.clone("pinned") }
    #set(&docs, 1, #take(&d))
    p := #get(&docs, 1) catch { #panic("missing") }
    in p.mem {
      s := p.title
      wipe(&docs, s)
    }
  }
}
''', expect_runtime_fail='borrowed by an active', label='panic-delete-pinned-map-doc')
print('PASS panic-delete-pinned-map-doc')

# Concurrent read-borrows of a shared struct owning `mem: region` across 8 worker
# threads must pin/unpin `active_count` atomically without racing or underflowing.
CONCURRENT_PIN = r'''#file(raw)
use "core/mem"
use "std/thread"
use "std/console"

struct SharedSlot {
  name: str,
  mem: region,
}

struct WorkerCtx {
  slot: *const SharedSlot,
  total: usize,
}

fn measure(s: str) usize in region {
  copy := mem.clone(s)
  return copy.len
}

fn worker(ctx: *WorkerCtx) {
  sum: usize = 0
  for _ in 0..20000 {
    region scratch {
      sum += measure(ctx.slot.name)
    }
  }
  ctx.total = sum
}

fn main() {
  slot: SharedSlot
  in slot.mem {
    slot.name = mem.clone("vault-primary")
  }
  ctxs: [8]WorkerCtx
  region {
    sc := thread.scope()
    for i in 0..8 {
      ctxs[i] = WorkerCtx{ slot: &slot, total: 0 }
      thread.scope_spawn_raw(&sc, #cast(fn(rawptr), worker), &ctxs[i], thread.SpawnOptions{}) catch { #panic("spawn") }
    }
    thread.scope_join(&sc)
  }
  grand: usize = 0
  for i in 0..8 {
    grand += ctxs[i].total
  }
  console.println("ok:{}", grand)
}
'''
for mode_label, flags in (
    ('concurrent-pin-debug', ['--debug']),
    ('concurrent-pin-release', ['--release']),
    ('concurrent-pin-race', ['--debug', '--race']),
):
    run_dyn(CONCURRENT_PIN, extra_build=flags, expect_stdout='ok:2080000\n', label=mode_label)
    print(f'PASS {mode_label}')

# Cross-thread block recycling via region_overflow_blocks must clear --race
# shadow entries on region exit so recycled blocks never false-positive.
CONCURRENT_OVERFLOW_RACE = r'''#file(raw)
use "std/thread"
use "std/console"

struct RecycleCtx {
  id: u64,
  sum: u64,
}

fn recycle_worker(ctx: *RecycleCtx) {
  acc: u64 = 0
  for round in 0..200 {
    region {
      // Allocate >64 KiB across multiple default blocks so blocks spill into
      // region_overflow_blocks and are popped by other threads.
      a := #alloc_many(u64, 4096)
      b := #alloc_many(u64, 4096)
      c := #alloc_many(u64, 4096)
      a[0] = ctx.id + #cast(u64, round)
      b[0] = a[0] + 1
      c[0] = b[0] + 1
      acc += a[0] + b[0] + c[0]
    }
  }
  ctx.sum = acc
}

fn main() {
  ctxs: [8]RecycleCtx
  region {
    sc := thread.scope()
    for i in 0..8 {
      ctxs[i] = RecycleCtx{ id: #cast(u64, i), sum: 0 }
      thread.scope_spawn_raw(&sc, #cast(fn(rawptr), recycle_worker), &ctxs[i], thread.SpawnOptions{}) catch { #panic("spawn") }
    }
    thread.scope_join(&sc)
  }
  total: u64 = 0
  for i in 0..8 { total += ctxs[i].sum }
  console.println("recycle:{}", total)
}
'''
run_dyn(CONCURRENT_OVERFLOW_RACE, extra_build=['--debug', '--race'], expect_stdout='recycle:499200\n', label='concurrent-overflow-race')
print('PASS concurrent-overflow-race')

# 3. Compile-time negative tests
NEGATIVES = [
    ('insert-no-region',
     'fn main() {\n  m: map[str]i64\n  #set(&m, "a", 1)\n}\n',
     'requires an active region'),
    ('upsert-removed',
     'fn main() {\n  region {\n    m: map[str]i64\n    _ = #upsert(&m, "a", 1)\n  }\n}\n',
     '#upsert was removed'),
    ('map-index-removed',
     'fn main() {\n  region {\n    m: map[str]i64\n    _ = m["a"]\n  }\n}\n',
     'maps are not indexable'),
    ('readonly-len',
     'fn main() {\n  region {\n    m: map[str]i64\n    m.len = 0\n  }\n}\n',
     'not assignable'),
    ('readonly-cap',
     'fn main() {\n  region {\n    m: map[str]i64\n    m.cap = 0\n  }\n}\n',
     'not assignable'),
    ('const-insert',
     'fn bad(m: *const map[str]i64) in region {\n  #set(m, "a", 1)\n}\nfn main() {}\n',
     'const'),
    ('nocopy-val-deref',
     'struct Doc {\n  mem: region,\n}\nfn main() {\n  region {\n    docs: map[u64]Doc\n    p := #get(&docs, 1) catch { return }\n    copy := p.*\n    _ = copy\n  }\n}\n',
     'nocopy'),
    ('nocopy-for-val',
     'struct Doc {\n  mem: region,\n}\nfn main() {\n  region {\n    docs: map[u64]Doc\n    for _, d in docs { _ = d }\n  }\n}\n',
     'nocopy'),
    ('ptr-key-for',
     'fn main() {\n  region {\n    m: map[str]i64\n    for *k in m { _ = k }\n  }\n}\n',
     'mutated by pointer'),
    ('reverse-removed',
     'fn main() {\n  region {\n    m: map[str]i64\n    for k in #reverse(m) { _ = k }\n  }\n}\n',
     '#reverse was removed'),
    ('unhashable-float-key',
     'fn main() {\n  region {\n    m: map[f64]i64\n    _ = m.len\n  }\n}\n',
     'not default-hashable'),
    ('invalidation-get-set',
     'fn main() {\n  region {\n    m: map[str]i64\n    #set(&m, "a", 1)\n    p := #get(&m, "a") catch { return }\n    #set(&m, "b", 2)\n    _ = p.*\n  }\n}\n',
     'container was modified'),
    ('invalidation-ref-delete',
     'fn main() {\n  region {\n    m: map[str]i64\n    #set(&m, "a", 1)\n    p := #get(&m, "a") catch { return }\n    _ = #delete(&m, "a") catch {}\n    _ = p.*\n  }\n}\n',
     'container was modified'),
    ('same-call-alias',
     'fn mutate(m: *map[str]i64, p: *i64) in region {\n  #set(m, "b", 2)\n  _ = p.*\n}\nfn main() {\n  region {\n    m: map[str]i64\n    #set(&m, "a", 1)\n    mutate(&m, #get(&m, "a") catch { return })\n  }\n}\n',
     'same call'),
    ('escape-val-inner',
     'use "core/mem"\nfn main() {\n  region outer {\n    m: map[i64]str\n    region inner {\n      s := mem.clone("hi")\n      #set(&m, 1, s)\n    }\n  }\n}\n',
     'shorter-lived'),
    ('escape-key-inner',
     'use "core/mem"\nfn main() {\n  region outer {\n    m: map[str]i64\n    region inner {\n      k := mem.clone("hi")\n      in outer {\n        #set(&m, k, 1)\n      }\n    }\n  }\n}\n',
     'escapes'),
    ('clone-nocopy-val',
     'use "core/mem"\nstruct Doc {\n  mem: region,\n}\nfn main() {\n  region {\n    docs: map[u64]Doc\n    _ = mem.clone_map(&docs)\n  }\n}\n',
     'nocopy'),
]

for label, src, err in NEGATIVES:
    run_dyn(src, expect_compile_fail=err, label=label)
    print(f'PASS neg:{label}')

print('ALL STAGE 3 MAP TESTS PASSED!')
