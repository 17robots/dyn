#!/usr/bin/env python3
"""Stage 2 end-to-end tests for built-in dynamic arrays `[..]T`:
- `[..]T` declarations, `#push`, `#pop` (`T!`), `#delete`, `#reserve`, `#clear`, `#clone(&xs)`
- `xs.len`, `xs.cap`, `xs[i]`, `xs[i] = v`, `&xs[i]`, `xs[..]`, `xs[lo..hi]`, `*const [..]T`
- `for x in xs`, `for *x in xs`, `for x, i in xs`, `for x in #reverse(xs)`
- `[..]Document` (`mem: region`) auto-release on `#delete`, `#clear`, scope exit, and safe `#pop` move
- recursive structs (`struct Tree { children: [..]Tree }`), generic `[..]T`, interleaved growth
- runtime OOB & active-pin panics
- compile-time negative tests: local container invalidation, same-call aliasing, escape, const/nocopy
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
    with tempfile.TemporaryDirectory(prefix='dyn-region-s2-') as td:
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
use "std/console"

struct Document {
  title: str,
  lines: [..]str,
  mem: region,
}

struct Tree {
  val: i64,
  children: [..]Tree,
}

struct Bag<T> {
  items: [..]T,
}

fn push_twice<T>(xs: *[..]T, v: T) in region {
  #push(xs, v)
  #push(xs, v)
}

fn sum_const(xs: *const [..]i64) i64 {
  total: i64 = 0
  for x in xs {
    total += x
  }
  return total
}

fn pop_or_fail(xs: *[..]i64) i64! {
  return try #pop(xs)
}

fn doc_open(name: str, first: str) Document {
  d: Document
  in d.mem {
    d.title = #clone(name)
    #push(&d.lines, #clone(first))
  }
  return #take(&d)
}

fn tree_sum(t: *const Tree) i64 {
  s: i64 = t.val
  for *c in t.children {
    s += tree_sum(c)
  }
  return s
}

fn main() {
  region app {
    // 1. Basic [..]i64 push, index, assign, slice, pop, delete, reserve, clear, clone
    xs: [..]i64
    console.println("empty:{},{}", xs.len, xs.cap)
    #reserve(&xs, 16)
    console.println("reserved:{},{}", xs.len, xs.cap >= 16)

    for i in 0..5 {
      #push(&xs, #cast(i64, i) * 10)
    }
    xs[2] = 25
    sl := xs[1..4]
    console.println("basic:{},{},{},{},{}", xs.len, xs[2], sl.len, sl[0], sl[2])

    // Pointer-mutable iteration & reverse iteration
    for *x in xs {
      x.* += 1
    }
    rev_sum: i64 = 0
    for x, idx in #reverse(xs) {
      rev_sum += x * (#cast(i64, idx) + 1)
    }
    console.println("iter:{},{}", sum_const(&xs), rev_sum)

    // #pop (fallible T!)
    p1 := #pop(&xs) catch -1
    p2 := pop_or_fail(&xs) catch -1
    console.println("pop:{},{},{}", p1, p2, xs.len)

    // #delete middle & first
    #delete(&xs, 1)
    #delete(&xs, 0)
    console.println("del:{},{}", xs.len, xs[0])

    // #clone(&xs)
    ys := #clone(&xs)
    #push(&ys, 999)
    console.println("clone:{},{},{}", xs.len, ys.len, ys[1])

    // #clear & pop on empty
    #clear(&xs)
    empty_pop := #pop(&xs) catch -77
    console.println("clear:{},{}", xs.len, empty_pop)

    // 2. Generic [..]T function + generic struct
    bag: Bag<i64>
    push_twice(&bag.items, 12)
    console.println("gen:{},{}", bag.items.len, bag.items[0] + bag.items[1])

    // 3. Interleaved growth of two arrays + strings (> 8 KiB to test large Stream B buffers)
    a: [..]i64
    b: [..]i64
    strs: [..]str
    for i in 0..1200 {
      #push(&a, #cast(i64, i))
      #push(&b, #cast(i64, i) * 2)
      if i < 20 {
        #push(&strs, #clone("item"))
      }
    }
    console.println("grow:{},{},{},{}", a.len, a[1199], b[1199], strs.len)

    // 4. Recursive struct with [..]Tree
    root := Tree{ val: 10 }
    #push(&root.children, Tree{ val: 20 })
    #push(&root.children, Tree{ val: 30 })
    #push(&root.children[0].children, Tree{ val: 5 })
    console.println("tree:{}", tree_sum(&root))

    // 5. [..]Document (struct-owned `mem: region`) with #delete, #pop, #clear, and scope exit
    docs: [..]Document
    #push(&docs, doc_open("a.md", "alpha"))
    #push(&docs, doc_open("b.md", "beta"))
    #push(&docs, doc_open("c.md", "gamma"))
    in docs[1].mem {
      #push(&docs[1].lines, #clone("beta2"))
    }
    // Delete slot 0 ("a.md"): auto-releases a.md's region, shifts b.md to 0, c.md to 1
    #delete(&docs, 0)
    // Pop slot 1 ("c.md"): moves c.md out without double-free
    popped := #pop(&docs) catch doc_open("fallback", "none")
    in docs[0].mem {
      in popped.mem {
        console.println("docs:{},{},{},{}", docs.len, docs[0].title, docs[0].lines.len, popped.title)
      }
    }
    // Clear remaining docs (auto-releases b.md), then push one more for scope-exit auto-release
    #clear(&docs)
    #push(&docs, doc_open("d.md", "delta"))
    in docs[0].mem {
      console.println("docs2:{},{}", docs.len, docs[0].title)
    }
  }
}
'''

EXPECTED_HAPPY = (
    'empty:0,0\n'
    'reserved:0,true\n'
    'basic:5,25,3,10,30\n'
    'iter:110,430\n'
    'pop:41,31,3\n'
    'del:1,26\n'
    'clone:1,2,999\n'
    'clear:0,-77\n'
    'gen:2,24\n'
    'grow:1200,1199,2398,20\n'
    'tree:65\n'
    'docs:1,b.md,2,c.md\n'
    'docs2:1,d.md\n'
)

for name, comp, flags in [
    ('happy-debug', DYN_DEBUG, []),
    ('happy-release', DYN_RELEASE, ['--release']),
    ('happy-check-memory', DYN_DEBUG, ['--check-memory']),
]:
    run_dyn(HAPPY, compiler=comp, extra_build=flags, expect_stdout=EXPECTED_HAPPY, label=name)
    print(f'PASS {name}')

# 2. Runtime panic tests
run_dyn(r'''
fn main() {
  region {
    xs: [..]i64
    #push(&xs, 1)
    _ = xs[5]
  }
}
''', expect_runtime_fail='out of bounds', label='panic-oob-index')
print('PASS panic-oob-index')

run_dyn(r'''
fn main() {
  region {
    xs: [..]i64
    #push(&xs, 1)
    #delete(&xs, 5)
  }
}
''', expect_runtime_fail='out of bounds', label='panic-oob-delete')
print('PASS panic-oob-delete')

run_dyn(r'''
struct Doc {
  title: str,
  mem: region,
}
fn wipe(docs: *[..]Doc, s: str) {
  #delete(docs, 0)
  _ = s
}
fn main() {
  region {
    docs: [..]Doc
    d: Doc
    in d.mem { d.title = #clone("pinned") }
    #push(&docs, #take(&d))
    in docs[0].mem {
      s := docs[0].title
      wipe(&docs, s)
    }
  }
}
''', expect_runtime_fail='borrowed by an active', label='panic-delete-pinned-doc')
print('PASS panic-delete-pinned-doc')

# 2b. Copy-free 64 MiB virtual address lanes & #adopt with lanes
run_dyn(r'''
struct Staging {
  items: [..]u64,
  mem: region,
}
fn main() {
  region outer {
    a: [..]u64
    b: [..]u64
    // Push >16 KiB (2048+ u64s) so both containers graduate into separate 64 MiB VA lanes.
    for i: u64 in 0..4096 {
      #push(&a, i * 3 + 1)
      #push(&b, i * 7 + 2)
    }
    a_base := #cast(usize, &a[0])
    b_base := #cast(usize, &b[0])
    // Interleaved growth from 32 KiB -> 512 KiB must grow 100% in place (0 copies).
    for i: u64 in 4096..65536 {
      #push(&a, i * 3 + 1)
      #push(&b, i * 7 + 2)
    }
    if #cast(usize, &a[0]) != a_base { #panic("lane a moved during growth") }
    if #cast(usize, &b[0]) != b_base { #panic("lane b moved during growth") }
    if a[0] != 1 || a[65535] != 65535 * 3 + 1 { #panic("lane a data") }
    if b[0] != 2 || b[65535] != 65535 * 7 + 2 { #panic("lane b data") }

    // #adopt transfers VA lanes from a staging region onto outer cleanly.
    staging: Staging
    in staging.mem {
      for i: u64 in 0..8192 { #push(&staging.items, i + 100) }
    }
    #adopt(&outer, &staging.mem)
    adopted := #take(&staging.items)
    if adopted.len != 8192 || adopted[8191] != 8291 { #panic("adopted lane") }
  }
}
''', label='va-lanes-and-adopt')
print('PASS va-lanes-and-adopt')

# 2c. Multi-threaded per-thread shard churn (lexical regions + struct-owned mem: region)
run_dyn(r'''
use "std/thread"
struct Item {
  label: str,
  mem: region,
}
struct WorkerArg {
  id: u64,
  total: u64,
}
fn worker(arg: *WorkerArg) {
  sum: u64 = 0
  for iter: u64 in 0..200 {
    region {
      xs: [..]u64
      for j: u64 in 0..32 { #push(&xs, iter + j + arg.id) }
      item: Item
      in item.mem { item.label = #clone("ok") }
      sum += xs[31] + #cast(u64, item.label.len)
    }
  }
  arg.total = sum
}
fn main() {
  region {
    args: [4]WorkerArg
    handles: [4]*thread.Thread
    for i in 0..4 {
      args[i] = WorkerArg{ id: #cast(u64, i + 1) }
      handles[i] = thread.spawn(worker, &args[i], thread.SpawnOptions{}) catch { #panic("spawn") }
    }
    for i in 0..4 {
      thread.join(handles[i]) catch { #panic("join") }
      if args[i].total == 0 { #panic("worker total") }
    }
  }
}
''', label='sharded-mt-churn')
print('PASS sharded-mt-churn')

# 3. Compile-time negative tests
NEGATIVES = [
    ('push-no-region',
     'fn main() {\n  xs: [..]i64\n  #push(&xs, 1)\n}\n',
     'requires an active region'),
    ('readonly-len',
     'fn main() {\n  region {\n    xs: [..]i64\n    xs.len = 0\n  }\n}\n',
     'not assignable'),
    ('readonly-cap',
     'fn main() {\n  region {\n    xs: [..]i64\n    xs.cap = 0\n  }\n}\n',
     'not assignable'),
    ('const-index-assign',
     'fn bad(xs: *const [..]i64) {\n  xs[0] = 1\n}\nfn main() {}\n',
     'const'),
    ('const-push',
     'fn bad(xs: *const [..]i64) in region {\n  #push(xs, 1)\n}\nfn main() {}\n',
     'mutable'),
    ('nocopy-assign',
     'fn main() {\n  region {\n    a: [..]i64\n    b := a\n    _ = b.len\n  }\n}\n',
     'nocopy'),
    ('invalidation-push',
     'fn main() {\n  region {\n    xs: [..]i64\n    #push(&xs, 1)\n    p := &xs[0]\n    #push(&xs, 2)\n    _ = p.*\n  }\n}\n',
     'container was modified'),
    ('invalidation-delete',
     'fn main() {\n  region {\n    xs: [..]i64\n    #push(&xs, 1)\n    p := &xs[0]\n    #delete(&xs, 0)\n    _ = p.*\n  }\n}\n',
     'container was modified'),
    ('invalidation-clear-slice',
     'fn main() {\n  region {\n    xs: [..]i64\n    #push(&xs, 1)\n    s := xs[..]\n    #clear(&xs)\n    _ = s.len\n  }\n}\n',
     'container was modified'),
    ('invalidation-reserve-slice',
     'fn main() {\n  region {\n    xs: [..]i64\n    #push(&xs, 1)\n    s := xs[..]\n    #reserve(&xs, 64)\n    _ = s[0]\n  }\n}\n',
     'container was modified'),
    ('same-call-alias',
     'fn mutate(xs: *[..]i64, p: *i64) in region {\n  #push(xs, 9)\n  _ = p.*\n}\nfn main() {\n  region {\n    xs: [..]i64\n    #push(&xs, 1)\n    mutate(&xs, &xs[0])\n  }\n}\n',
     'same call'),
    ('escape-push-inner',
     'fn main() {\n  region outer {\n    xs: [..]str\n    region inner {\n      s := #clone("hi")\n      #push(&xs, s)\n    }\n  }\n}\n',
     'shorter-lived'),
    ('clone-nocopy-elem',
     'struct Doc {\n  mem: region,\n}\nfn main() {\n  region {\n    docs: [..]Doc\n    _ = #clone(&docs)\n  }\n}\n',
     'nocopy'),
]

for label, src, err in NEGATIVES:
    run_dyn(src, expect_compile_fail=err, label=label)
    print(f'PASS neg:{label}')

print('ALL STAGE 2 TESTS PASSED!')
