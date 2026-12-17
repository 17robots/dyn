#!/usr/bin/env python3
"""Stage 1 end-to-end tests for built-in regions:
- lexical `region { ... }`, `region name { ... }`, `region buf[..] { ... }`, `region name(opts) { ... }`
- `in r { ... }` and `in doc.mem { ... }`
- `fn ... in region` and `fn ... in region out`, function pointers, generic `in region`
- `#alloc(T)`, `#alloc(val)`, `#alloc([]T, n)` (with defaults & 0-count)
- `#clear(&r)`, `#adopt(&outer, &inner)`, `#clone(val)` (str, []T, Point, NamedPoint)
- struct-owned `mem: region` + `#take` + auto-release + auto-pin + `active_count` panic
- compile-time escape, active-#clear, nocopy-#clone, and missing-region errors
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
    with tempfile.TemporaryDirectory(prefix='dyn-region-s1-') as td:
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


# 1. Core happy-path program exercising lexical regions, stack buffers, from:, in region [out],
#    #alloc (T, val, []T, defaults), #clone (str, []T, Point, NamedPoint), #clear, #adopt,
#    struct-owned `mem: region`, `#take`, auto-release, and auto-pinning reads.
HAPPY = r'''
use "std/console"

struct Node {
  value: i64 = 7,
  next: *Node,
}

struct Point {
  x: i64,
  y: i64,
}

struct NamedPoint {
  x: i64,
  y: i64,
  label: str,
}

struct Document {
  title: str,
  mem: region = region(limit: 1024 * 1024),
}

fn make_greeting(name: str) str in region {
  return #clone(name)
}

fn parse_with_scratch(raw: str) str in region out {
  region scratch(from: &out) {
    tmp := #clone(raw)
    in out {
      return #clone(tmp)
    }
  }
}

fn dup_generic<T>(val: T) T in region {
  return #clone(val)
}

fn doc_open(name: str) Document {
  doc: Document
  in doc.mem {
    doc.title = #clone(name)
  }
  return #take(&doc)
}

fn main() {
  // 1. Lexical OS region + #alloc(T), #alloc(val), #alloc([]T, n)
  region app {
    n0 := #alloc(Node)
    n1 := #alloc(Node{ value: 42, next: n0 })
    arr := #alloc([]Node, 3)
    arr[1].value = 99
    console.println("nodes:{},{},{},{},{}", n0.value, n1.value, n1.next.value, arr[0].value, arr[1].value)

    // 2. Zero-length slice allocation
    empty := #alloc([]u8, 0)
    console.println("empty:{}", empty.len)

    // 3. in region [out] functions, function pointer, and generic in region
    g := make_greeting("hello")
    p := parse_with_scratch("world")
    fp: fn(str) str in region = make_greeting
    fres := fp("fnptr")
    pt := dup_generic(Point{ x: 3, y: 4 })
    npt := dup_generic(NamedPoint{ x: 1, y: 2, label: "origin" })
    console.println("fn:{},{},{},{},{},{}", g, p, fres, pt.x + pt.y, npt.x + npt.y, npt.label)

    // 4. #clone on slices
    nums: [3]i64 = [10, 20, 30]
    cloned := #clone(nums[..])
    cloned[1] = 200
    console.println("slice:{},{}", nums[1], cloned[1])
  }

  // 5. Stack-backed fixed buffer region (0 OS calls)
  buf: [512]u8
  region buf[..] {
    s := #clone("stack-ok")
    sl := #alloc([]u8, 4)
    sl[0] = 65
    console.println("buf:{},{}", s, sl[0])
  }

  // 6. Named buffer region + #clear + #adopt
  region outer {
    kept: str
    region staging {
      tmp := #clone("adopted")
      // cannot adopt while staging is active; test #adopt via struct-owned regions below
      _ = tmp
    }
    in outer {
      kept = #clone("outer-ok")
    }
    console.println("outer:{}", kept)
  }

  // 7. Struct-owned `mem: region` + `#take` + auto-release + auto-pinning read + #clear + #adopt
  doc := doc_open("notes.md")
  // Auto-pinned read of doc.title outside `in doc.mem`!
  region req {
    copied := #clone(doc.title)
    console.println("doc:{}", copied)
  }
  // Overwrite doc (triggers auto-release of old doc.mem)
  doc = doc_open("second.md")
  region req2 {
    console.println("doc2:{}", #clone(doc.title))
  }
  // #clear on non-active doc.mem, then reuse
  #clear(&doc.mem)
  in doc.mem {
    doc.title = #clone("reused.md")
  }
  region req3 {
    console.println("doc3:{}", #clone(doc.title))
  }
  // #adopt between two owned regions
  a: Document
  b: Document
  in b.mem {
    b.title = #clone("from-b")
  }
  #adopt(&a.mem, &b.mem)
  console.println("adopted-ok")
}
'''

EXPECTED_HAPPY = (
    'nodes:7,42,7,7,99\n'
    'empty:0\n'
    'fn:hello,world,fnptr,7,3,origin\n'
    'slice:20,200\n'
    'buf:stack-ok,65\n'
    'outer:outer-ok\n'
    'doc:notes.md\n'
    'doc2:second.md\n'
    'doc3:reused.md\n'
    'adopted-ok\n'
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
  region r(limit: 64) {
    _ = #alloc([]u8, 128)
  }
}
''', expect_runtime_fail='exceeded region limit', label='panic-limit')
print('PASS panic-limit')

run_dyn(r'''
fn main() {
  buf: [32]u8
  region buf[..] {
    _ = #alloc([]u8, 64)
  }
}
''', expect_runtime_fail='fixed buffer capacity exceeded', label='panic-fixed-overflow')
print('PASS panic-fixed-overflow')

run_dyn(r'''
struct Doc {
  title: str,
  mem: region,
}
fn wipe(d: *Doc, s: str) {
  #clear(&d.mem)
  _ = s
}
fn main() {
  d: Doc
  in d.mem { d.title = #clone("hello") }
  // Auto-pin pins d.mem across wipe(&d, d.title) -> #clear sees active_count == 1 -> PANIC!
  wipe(&d, d.title)
}
''', expect_runtime_fail='borrowed by an active scope', label='panic-active-pin-clear')
print('PASS panic-active-pin-clear')

# 3. Compile-time negative tests
NEGATIVES = [
    ('alloc-no-region', 'fn main() {\n  _ = #alloc(i64)\n}\n', '#alloc requires an active region'),
    ('clone-no-region', 'fn main() {\n  _ = #clone("hi")\n}\n', '#clone requires an active region'),
    ('call-in-region-no-region', 'fn f() str in region {\n  return #clone("a")\n}\nfn main() {\n  _ = f()\n}\n',
     "cannot call 'in region' function without an active region"),
    ('return-escape-lexical', 'fn bad() *i64 {\n  region {\n    p := #alloc(i64)\n    return p\n  }\n}\nfn main() {\n  _ = bad()\n}\n',
     'escapes its enclosing region'),
    ('return-escape-scratch', 'fn bad() str in region out {\n  region scratch {\n    s := #clone("x")\n    return s\n  }\n}\nfn main() {\n  region {\n    _ = bad()\n  }\n}\n',
     'escapes its enclosing region'),
    ('assign-escape-outer', 'fn main() {\n  p: *i64\n  region {\n    p = #alloc(i64)\n  }\n  _ = p\n}\n',
     'escapes its enclosing region'),
    ('cross-entity', 'struct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  a: Doc\n  b: Doc\n  in a.mem {\n    b.title = #clone("x")\n  }\n}\n',
     "one entity's region into another target"),
    ('clear-active', 'fn main() {\n  region r {\n    #clear(&r)\n  }\n}\n',
     'cannot #clear a region while it is active'),
    ('take-active', 'fn main() {\n  region r {\n    x := #take(&r)\n    _ = &x\n  }\n}\n',
     'cannot #take an active lexical'),
    ('clone-nocopy', 'struct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  d: Doc\n  region {\n    _ = #clone(d)\n  }\n}\n',
     'cannot #clone type'),
    ('borrow-doc-to-local', 'struct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  d: Doc\n  in d.mem {\n    d.title = #clone("x")\n  }\n  s := d.title\n  _ = s\n}\n',
     'cannot store borrowed reference from a region-owning struct'),
    ('thread-spawn-inner-region-ctx', '''use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    t: *thread.Thread = nil
    region inner {
      job := #alloc(i64)
      in outer {
        t = thread.spawn(worker, job, thread.SpawnOptions{}) catch { return }
      }
    }
    thread.join(t) catch {}
  }
}
''', 'spawned thread context escapes its enclosing region'),
    ('thread-spawn-inner-block-stack-ctx', '''use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    t: *thread.Thread = nil
    if true {
      job: i64 = 7
      t = thread.spawn(worker, &job, thread.SpawnOptions{}) catch { return }
    }
    thread.join(t) catch {}
  }
}
''', 'spawned thread context escapes its enclosing region'),
    ('thread-spawn-inner-stack-buf', '''use "std/thread"
fn worker(p: *i64) { _ = p }
fn main() {
  region outer {
    t: *thread.Thread = nil
    region inner {
      stk := #alloc([]u8, 65536)
      in outer {
        t = thread.spawn(worker, nil, thread.SpawnOptions{ stack: stk }) catch { return }
      }
    }
    thread.join(t) catch {}
  }
}
''', 'spawned thread stack escapes its enclosing region'),
    ('thread-spawn-struct-region-ctx', '''use "std/thread"
struct Doc { mem: region, job: *i64 }
fn worker(p: *i64) { _ = p.* }
fn main() {
  d: Doc
  region outer {
    in d.mem {
      p := #alloc(i64)
      in outer {
        _ = thread.spawn(worker, p, thread.SpawnOptions{}) catch { return }
      }
    }
  }
}
''', 'spawned thread context borrows from a struct-owned region'),
    ('thread-spawn-return-local-ctx', '''use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn launch() *thread.Thread!thread.IoErr in region {
  job: i64 = 42
  return try thread.spawn(worker, &job, thread.SpawnOptions{})
}
fn main() {
  region {
    _ = launch() catch { return }
  }
}
''', 'escapes its enclosing region'),
    ('thread-scope-spawn-inner-region', '''use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    scope := thread.scope()
    defer thread.scope_join(&scope)
    job: i64 = 1
    region inner {
      thread.scope_spawn(&scope, worker, &job, thread.SpawnOptions{}) catch { return }
    }
  }
}
''', 'cannot call thread.scope_spawn inside a shorter-lived inner region'),
    ('thread-scope-spawn-inner-block-ctx', '''use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    scope := thread.scope()
    defer thread.scope_join(&scope)
    if true {
      job: i64 = 1
      thread.scope_spawn(&scope, worker, &job, thread.SpawnOptions{}) catch { return }
    }
  }
}
''', 'spawned thread context escapes its enclosing region or block into an outer thread.Scope'),
    ('thread-scope-spawn-param-local-ctx', '''use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn helper(scope: *thread.Scope) in region {
  job: i64 = 1
  thread.scope_spawn(scope, worker, &job, thread.SpawnOptions{}) catch {}
}
fn main() {
  region {
    scope := thread.scope()
    defer thread.scope_join(&scope)
    helper(&scope)
  }
}
''', 'references function-local storage passed into a caller'),
]

for label, src, expected in NEGATIVES:
    run_dyn(src, expect_compile_fail=expected, label=label)
    print(f'PASS neg:{label}')

print('ALL STAGE 1 REGION TESTS PASSED!')
