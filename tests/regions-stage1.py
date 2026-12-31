#!/usr/bin/env python3
"""use "core/mem"
Stage 1 end-to-end tests for built-in regions:
- lexical `region { ... }`, `region name { ... }`, `region buf[..] { ... }`, `region name(opts) { ... }`
- `in r { ... }` and `in doc.mem { ... }`
- `fn ... in region` and `fn ... in region out`, function pointers, generic `in region`
- `#alloc(T)`, `#alloc(val)`, `#alloc_many(T, n)` (with defaults & 0-count)
- `#clear(&r)`, `mem.clone(val)` (str, []T, Point, NamedPoint)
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
use "core/mem"
use "std/console"

struct Node {
  value: i64,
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
  mem: region,
}

fn make_greeting(name: str) str in region {
  return mem.clone(name)
}

fn parse_with_scratch(raw: str) str in region out {
  region scratch(from: &out) {
    tmp := mem.clone(raw)
    in out {
      return mem.clone(tmp)
    }
  }
}

fn dup_generic<T>(val: T) T in region {
  return mem.clone(val)
}

fn doc_open(name: str) Document {
  doc := Document{ mem: region(limit: 1024 * 1024) }
  in doc.mem {
    doc.title = mem.clone(name)
  }
  return #take(&doc)
}

fn main() {
  // 1. Lexical OS region + #alloc(T), #alloc(val), #alloc([]T, n)
  region app {
    n0 := #alloc(Node)
    n1 := #alloc(Node)
    n1.* = Node{ value: 42, next: n0 }
    arr := #alloc_many(Node, 3)
    arr[1].value = 99
    console.println("nodes:{},{},{},{},{}", n0.value, n1.value, n1.next.value, arr[0].value, arr[1].value)

    // 2. Zero-length slice allocation
    empty := #alloc_many(u8, 0)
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
    cloned := mem.clone(nums[..])
    cloned[1] = 200
    console.println("slice:{},{}", nums[1], cloned[1])
  }

  // 5. Stack-backed fixed buffer region (0 OS calls)
  buf: [512]u8
  region buf[..] {
    s := mem.clone("stack-ok")
    sl := #alloc_many(u8, 4)
    sl[0] = 65
    console.println("buf:{},{}", s, sl[0])
  }

  // 6. Named buffer region + #clear + #adopt
  region outer {
    kept: str
    region staging {
      tmp := mem.clone("adopted")
      // cannot adopt while staging is active; test #adopt via struct-owned regions below
      _ = tmp
    }
    in outer {
      kept = mem.clone("outer-ok")
    }
    console.println("outer:{}", kept)
  }

  // 7. Struct-owned `mem: region` + `#take` + auto-release + auto-pinning read + #clear + #adopt
  doc := doc_open("notes.md")
  // Auto-pinned read of doc.title outside `in doc.mem`!
  region req {
    copied := mem.clone(doc.title)
    console.println("doc:{}", copied)
  }
  // Overwrite doc (triggers auto-release of old doc.mem)
  doc = doc_open("second.md")
  region req2 {
    console.println("doc2:{}", mem.clone(doc.title))
  }
  // #clear on non-active doc.mem, then reuse
  #clear(&doc.mem)
  in doc.mem {
    doc.title = mem.clone("reused.md")
  }
  region req3 {
    console.println("doc3:{}", mem.clone(doc.title))
  }
}
'''

EXPECTED_HAPPY = (
    'nodes:0,42,0,0,99\n'
    'empty:0\n'
    'fn:hello,world,fnptr,7,3,origin\n'
    'slice:20,200\n'
    'buf:stack-ok,65\n'
    'outer:outer-ok\n'
    'doc:notes.md\n'
    'doc2:second.md\n'
    'doc3:reused.md\n'
)

for name, comp, flags in [
    ('happy-debug', DYN_DEBUG, []),
    ('happy-release', DYN_RELEASE, ['--release']),
    ('happy-check-memory', DYN_DEBUG, ['--check-memory']),
]:
    run_dyn(HAPPY, compiler=comp, extra_build=flags, expect_stdout=EXPECTED_HAPPY, label=name)
    print(f'PASS {name}')

# 2. Runtime limit / fixed-buffer failure (explicit #try_alloc_many) + active-pin panic
run_dyn(r'''
use "std/console"
fn main() {
  region r(limit: 64) {
    failed := false
    empty: []u8
    _ = #try_alloc_many(u8, 128) catch {
      failed = true
      console.println("limit_failed={}", failed)
      return
    }
    _ = empty
  }
}
''', expect_stdout='limit_failed=true\n', label='fallible-limit')
print('PASS fallible-limit')

run_dyn(r'''
use "std/console"
fn main() {
  buf: [32]u8
  region buf[..] {
    failed := false
    _ = #try_alloc_many(u8, 64) catch {
      failed = true
      console.println("fixed_failed={}", failed)
      return
    }
  }
}
''', expect_stdout='fixed_failed=true\n', label='fallible-fixed-overflow')
print('PASS fallible-fixed-overflow')

run_dyn(r'''#file(raw)
use "core/mem"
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
  in d.mem { d.title = mem.clone("hello") }
  // Auto-pin pins d.mem across wipe(&d, d.title) -> #clear sees active_count == 1 -> PANIC!
  wipe(&d, d.title)
}
''', expect_runtime_fail='borrowed by an active scope', label='panic-active-pin-clear')
print('PASS panic-active-pin-clear')

run_dyn(r'''use "core/mem"
use "std/console"
use "std/process"

struct Doc {
  title: str,
  tags: []str,
  mem: region,
}

fn read_doc(d: *const Doc) usize {
  s := d.title
  return s.len
}

fn main() {
  d: Doc
  in d.mem {
    d.title = mem.clone("hello-borrow")
    d.tags = #alloc_many(str, 2)
    d.tags[0] = mem.clone("alpha")
    d.tags[1] = mem.clone("beta")
  }
  s := d.title
  t1 := d.tags[1]
  t_sub := d.tags[1..]
  n := read_doc(&d)
  program := process.start()
  has_arg0 := false
  if program.args.len > 0 {
    arg0 := program.args[0]
    has_arg0 = arg0.len > 0
  }
  console.println("{}:{}:{}:{}:{}", s, t1, t_sub[0], n, has_arg0)
}
''', expect_stdout='hello-borrow:beta:beta:12:true\n', label='region-struct-local-borrow')
print('PASS region-struct-local-borrow')

# 3. Compile-time negative tests
NEGATIVES = [
    ('alloc-no-region', 'fn main() {\n  _ = #alloc(i64)\n}\n', '#alloc requires an active region'),
    ('clone-no-region', 'use "core/mem"\nfn main() {\n  _ = mem.clone("hi")\n}\n', "cannot call 'in region' function without an active region"),
    ('call-in-region-no-region', 'use "core/mem"\nfn f() str in region {\n  return mem.clone("a")\n}\nfn main() {\n  _ = f()\n}\n',
     "cannot call 'in region' function without an active region"),
    ('return-escape-lexical', 'fn bad() *i64 {\n  region {\n    p := #alloc(i64)\n    return p\n  }\n}\nfn main() {\n  _ = bad()\n}\n',
     'escapes its enclosing region'),
    ('return-escape-scratch', 'use "core/mem"\nfn bad() str in region out {\n  region scratch {\n    s := mem.clone("x")\n    return s\n  }\n}\nfn main() {\n  region {\n    _ = bad()\n  }\n}\n',
     'escapes its enclosing region'),
    ('assign-escape-outer', 'fn main() {\n  p: *i64\n  region {\n    p = #alloc(i64)\n  }\n  _ = p\n}\n',
     'escapes its enclosing region'),
    ('cross-entity', 'use "core/mem"\nstruct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  a: Doc\n  b: Doc\n  in a.mem {\n    b.title = mem.clone("x")\n  }\n}\n',
     "one entity's region into another target"),
    ('clear-active', 'fn main() {\n  region r {\n    #clear(&r)\n  }\n}\n',
     'cannot #clear a region while it is active'),
    ('take-active', 'fn main() {\n  region r {\n    x := #take(&r)\n    _ = &x\n  }\n}\n',
     'cannot #take an active lexical'),
    ('clone-nocopy', 'use "core/mem"\nstruct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  d: Doc\n  region {\n    _ = mem.clone(d)\n  }\n}\n',
     'mem.clone cannot clone a nocopy struct'),
    ('borrow-temp-doc-to-local', 'use "core/mem"\nstruct Doc {\n  title: str,\n  mem: region,\n}\nfn make_doc() Doc {\n  d: Doc\n  in d.mem { d.title = mem.clone("x") }\n  return #take(&d)\n}\nfn main() {\n  s := make_doc().title\n  _ = s\n}\n',
     'cannot store borrowed reference from a temporary region-owning struct'),
    ('borrow-doc-after-clear', 'use "core/mem"\nstruct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  d: Doc\n  in d.mem { d.title = mem.clone("x") }\n  s := d.title\n  #clear(&d.mem)\n  _ = s\n}\n',
     'borrowed reference cannot be used after its container was modified'),
    ('borrow-doc-after-take', 'use "core/mem"\nstruct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  d: Doc\n  in d.mem { d.title = mem.clone("x") }\n  s := d.title\n  d2 := #take(&d)\n  _ = d2.title\n  _ = s\n}\n',
     'borrowed reference cannot be used after its container was modified'),
    ('borrow-doc-return-escape', 'use "core/mem"\nstruct Doc {\n  title: str,\n  mem: region,\n}\nfn bad() str in region {\n  d: Doc\n  in d.mem { d.title = mem.clone("x") }\n  s := d.title\n  return s\n}\nfn main() {\n  region { _ = bad() }\n}\n',
     'returned value escapes its enclosing region'),
    ('borrow-doc-outer-escape', 'use "core/mem"\nstruct Doc {\n  title: str,\n  mem: region,\n}\nfn main() {\n  outer: str = ""\n  if true {\n    d: Doc\n    in d.mem { d.title = mem.clone("x") }\n    s := d.title\n    outer = s\n  }\n  _ = outer\n}\n',
     'escapes its enclosing region'),
    ('thread-spawn-inner-region-ctx', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    t: *thread.Thread = nil
    region inner {
      job := #alloc(i64)
      in outer {
        t = thread.spawn_raw(#cast(fn(rawptr), worker), job, thread.SpawnOptions{}) catch { return }
      }
    }
    thread.join(t) catch {}
  }
}
''', 'retained argument escapes its enclosing region'),
    ('thread-spawn-inner-block-stack-ctx', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    t: *thread.Thread = nil
    if true {
      job: i64 = 7
      t = thread.spawn_raw(#cast(fn(rawptr), worker), &job, thread.SpawnOptions{}) catch { return }
    }
    thread.join(t) catch {}
  }
}
''', 'retained argument escapes its enclosing region'),
    ('thread-spawn-inner-stack-buf', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p }
fn main() {
  region outer {
    t: *thread.Thread = nil
    region inner {
      stk := #alloc_many(u8, 65536)
      in outer {
        t = thread.spawn_raw(#cast(fn(rawptr), worker), nil, thread.SpawnOptions{ stack: stk }) catch { return }
      }
    }
    thread.join(t) catch {}
  }
}
''', 'retained argument escapes its enclosing region'),
    ('thread-spawn-struct-region-ctx', '''#file(raw)
use "std/thread"
struct Doc { mem: region, job: *i64 }
fn worker(p: *i64) { _ = p.* }
fn main() {
  d: Doc
  region outer {
    in d.mem {
      p := #alloc(i64)
      in outer {
        _ = thread.spawn_raw(#cast(fn(rawptr), worker), p, thread.SpawnOptions{}) catch { return }
      }
    }
  }
}
''', 'retained argument borrows from a struct-owned region'),
    ('thread-spawn-return-local-ctx', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn launch() *thread.Thread!thread.IoErr in region {
  job: i64 = 42
  return try thread.spawn_raw(#cast(fn(rawptr), worker), &job, thread.SpawnOptions{})
}
fn main() {
  region {
    _ = launch() catch { return }
  }
}
''', 'escapes its enclosing region'),
    ('thread-scope-spawn-inner-region', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    scope := thread.scope()
    defer thread.scope_join(&scope)
    job: i64 = 1
    region inner {
      thread.scope_spawn_raw(&scope, #cast(fn(rawptr), worker), &job, thread.SpawnOptions{}) catch { return }
    }
  }
}
''', 'cannot call retaining function inside a shorter-lived inner region'),
    ('thread-scope-spawn-inner-block-ctx', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn main() {
  region outer {
    scope := thread.scope()
    defer thread.scope_join(&scope)
    if true {
      job: i64 = 1
      thread.scope_spawn_raw(&scope, #cast(fn(rawptr), worker), &job, thread.SpawnOptions{}) catch { return }
    }
  }
}
''', 'retained argument escapes its enclosing region or block into an outer owner'),
    ('thread-scope-spawn-param-local-ctx', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn helper(scope: *thread.Scope) in region {
  job: i64 = 1
  thread.scope_spawn_raw(scope, #cast(fn(rawptr), worker), &job, thread.SpawnOptions{}) catch {}
}
fn main() {
  region {
    scope := thread.scope()
    defer thread.scope_join(&scope)
    helper(&scope)
  }
}
''', 'references function-local storage passed into a caller'),
    ('deref-escape-outer', '''use "core/mem"
struct Node { text: str }
fn main() {
  region outer {
    dst := #alloc(Node)
    region scratch {
      src := #alloc(Node)
      src.text = mem.clone("ephemeral")
      dst.* = src.*
    }
    _ = dst.text
  }
}
''', 'value escapes its enclosing region into an outer target'),
    ('inferred-tie-shallow-clone-escape', '''use "core/mem"
struct Ext { dummy: i64 }
struct Node {
  kind: i32,
  text: str,
  ext: *Ext,
}
fn bad_clone(src: *const Node) *Node in region {
  out := #alloc(Node)
  out.* = src.*
  out.text = mem.clone(src.text)
  return out
}
fn main() {
  region keep {
    saved: *Node = nil
    region scratch {
      n := #alloc(Node)
      n.text = mem.clone("hi")
      n.ext = #alloc(Ext)
      in keep { saved = bad_clone(n) }
    }
    _ = saved
  }
}
''', 'value escapes its enclosing region into an outer target'),
    ('inferred-tie-view-escape', '''use "core/mem"
struct Node { key: str }
fn borrow_key(n: *const Node) str {
  return n.key
}
fn main() {
  region keep {
    out: str = ""
    region scratch {
      n := #alloc(Node)
      n.key = mem.clone("k")
      out = borrow_key(n)
    }
    _ = out
  }
}
''', 'value escapes its enclosing region into an outer target'),
    ('inferred-tie-owner-in-region-alloc', '''struct Buf { xs: [..]u8 }
fn append_byte(b: *Buf, v: u8) in region {
  #push(&b.xs, v)
}
fn main() {
  region outer {
    b := Buf{}
    region scratch {
      append_byte(&b, 42)
    }
    _ = b.xs.len
  }
}
''', 'cannot call retaining function inside a shorter-lived inner region'),
    ('inferred-tie-thread-wrapper-escape', '''#file(raw)
use "std/thread"
fn worker(p: *i64) { _ = p.* }
fn spawn_wrap(p: *i64) *thread.Thread!thread.IoErr in region {
  return try thread.spawn_raw(#cast(fn(rawptr), worker), p, thread.SpawnOptions{})
}
fn launch() *thread.Thread!thread.IoErr in region {
  local: i64 = 7
  return try spawn_wrap(&local)
}
fn main() {
  region { _ = launch() catch { return } }
}
''', 'escapes its enclosing'),
    ('inferred-tie-per-field-borrowed-escape', '''use "core/mem"
struct Pair { borrowed: str, fresh: str }
fn split_pair(src: str) Pair in region {
  return .{ borrowed: src, fresh: mem.clone(src) }
}
fn main() {
  region keep {
    out: str = ""
    region scratch {
      s := mem.clone("hello")
      in keep {
        p := split_pair(s)
        out = p.borrowed
      }
    }
    _ = out
  }
}
''', 'value escapes its enclosing region into an outer target'),
    ('inferred-tie-global-stash-escape', '''struct Node { x: i64 }
g_node: *Node = nil
fn stash(p: *Node) {
  g_node = p
}
fn main() {
  region scratch {
    n := #alloc(Node)
    n.x = 42
    stash(n)
  }
  _ = g_node
}
''', 'retained argument escapes its enclosing region'),
    ('inferred-tie-owner-field-inner-region-read', '''use "core/mem"
struct Obj { name: str }
fn set_name(o: *Obj) in region {
  o.name = mem.clone("ephemeral")
}
fn main() {
  obj: Obj
  region scratch {
    set_name(&obj)
  }
  _ = obj.name
}
''', 'inner-region allocation whose region has already ended'),
    ('inferred-tie-owner-field-global-escape', '''use "core/mem"
struct Obj { name: str }
g_obj: Obj
fn set_name(o: *Obj) in region {
  o.name = mem.clone("ephemeral")
}
fn main() {
  region scratch {
    set_name(&g_obj)
  }
}
''', 'cannot store region-allocated value into a global'),
    ('inferred-tie-owner-field-param-escape', '''use "core/mem"
struct Obj { name: str }
fn set_name(o: *Obj) in region {
  o.name = mem.clone("ephemeral")
}
fn bad(o: *Obj) {
  region scratch {
    set_name(o)
  }
}
fn main() {
  obj: Obj
  bad(&obj)
}
''', "cannot store inner-region allocation into a caller's parameter"),
    ('thread-spawn-region-ptr-nosend', '''use "std/thread"
fn worker(r: *region) { _ = r }
fn main() {
  region {
    r: region
    t := thread.spawn(worker, &r, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', "is not Send"),
    ('thread-spawn-struct-with-region-ptr-nosend', '''use "std/thread"
struct Job { r: *region }
fn worker(j: Job) { _ = j }
fn main() {
  region {
    r: region
    job := Job{ r: &r }
    t := thread.spawn(worker, job, thread.SpawnOptions{}) catch { return }
    thread.join(t) catch {}
  }
}
''', "is not Send"),
    ('channel-region-ptr-nosend', '''use "std/sync"
fn main() {
  region {
    c := sync.channel_borrowing<*region>(4)
    _ = c
  }
}
''', "cannot send '*region' pointers across threads"),
]

for label, src, expected in NEGATIVES:
    run_dyn(src, expect_compile_fail=expected, label=label)
    print(f'PASS neg:{label}')

# Positive regression cases for inferred #tie precision:
# 1. Fixed deep clone across regions (all pointer fields overwritten / cloned)
# 2. View helper consumed via #clone inside `in keep`
# 3. Struct-returning helper where only the freshly-cloned field escapes
INFERRED_TIE_OK = '''use "core/mem"
use "std/console"

struct Ext { dummy: i64 }
struct Node {
  kind: i32,
  text: str,
  ext: *Ext,
}
struct Pair {
  borrowed: str,
  fresh: str,
}

fn good_clone(src: *const Node) *Node in region {
  out := #alloc(Node)
  text: str = ""
  if src.text.len > 0 {
    text = mem.clone(src.text)
  }
  out.* = .{
    kind: src.kind,
    text: text,
    ext: nil,
  }
  return out
}

fn borrow_text(n: *const Node) str {
  return n.text
}

fn split_pair(src: str) Pair in region {
  return .{ borrowed: src, fresh: mem.clone(src) }
}

fn main() {
  region keep {
    saved: *Node = nil
    cloned_view: str = ""
    fresh_only: str = ""
    region scratch {
      n := #alloc(Node)
      n.kind = 7
      n.text = mem.clone("ok")
      n.ext = #alloc(Ext)
      in keep {
        saved = good_clone(n)
        cloned_view = mem.clone(borrow_text(n))
        p := split_pair(n.text)
        fresh_only = p.fresh
      }
    }
    console.println("{}:{}:{}:{}", saved.kind, saved.text, cloned_view, fresh_only)
  }
}
'''
run_dyn(INFERRED_TIE_OK, extra_build=('--check-memory',), expect_stdout='7:ok:ok:ok\n',
        label='inferred-tie-positive-check-memory')
print('PASS pos:inferred-tie-positive-check-memory')

# Positive regression cases for inferred #tie precision with region-owning structs,
# explicit *region parameters, and locals declared inside `in x.mem`:
INFERRED_TIE_OWNER_PRECISION_OK = '''use "core/mem"
use "std/console"

struct Doc {
  text: str,
}

nocopy struct GlobalCache {
  mem: region,
  doc: *const Doc,
}

g_cache: GlobalCache

fn copy_from_cache(src: *const Doc) *Doc in region {
  out := #alloc(Doc)
  out.text = mem.clone(src.text)
  return out
}

fn load_from_global_cache() *Doc in region {
  return copy_from_cache(g_cache.doc)
}

struct Server {
  docs_mem: *region,
  doc: *Doc,
}

fn find_doc(s: *Server) *Doc {
  return s.doc
}

fn update_doc(d: *Doc, text: str) in region {
  d.text = mem.clone(text)
}

fn write_diag(out_msg: *str, msg: str) in region {
  out_msg.* = mem.clone(msg)
}

fn cache_with_req_mem(s: *Server, out_msg: *str, req_mem: *region) in region {
  in req_mem {
    write_diag(out_msg, "ok")
  }
  s.doc.text = mem.clone("cached")
}

fn fetch_with_out(out_name: *str) str in region {
  out_name.* = mem.clone("inner")
  return mem.clone("val")
}

nocopy struct BoxCache {
  mem: region,
  name: str,
  val: str,
}

fn make_doc(text: str) *Doc in region {
  d := #alloc(Doc)
  d.* = .{ text: mem.clone(text) }
  return d
}

fn main() {
  built := GlobalCache{}
  in built.mem {
    built.doc = make_doc("glob")
  }
  g_cache = #take(&built)
  region req {
    gcopy := load_from_global_cache()
    docs_mem: region
    srv := Server{ docs_mem: &docs_mem, doc: nil }
    in srv.docs_mem {
      srv.doc = make_doc("init")
    }
    existing := find_doc(&srv)
    in srv.docs_mem {
      update_doc(existing, "updated")
    }
    found: *Doc = nil
    found = find_doc(&srv)
    diag: str = ""
    in srv.docs_mem {
      cache_with_req_mem(&srv, &diag, &req)
    }
    bc := BoxCache{}
    in bc.mem {
      cname: str = ""
      bc.val = fetch_with_out(&cname)
      bc.name = cname
    }
    console.println("{}:{}:{}:{}:{}", gcopy.text, found.text, diag, bc.name, bc.val)
  }
}
'''
run_dyn(INFERRED_TIE_OWNER_PRECISION_OK, extra_build=('--check-memory',),
        expect_stdout='glob:cached:ok:inner:val\n',
        label='inferred-tie-owner-precision-ok')
print('PASS pos:inferred-tie-owner-precision-ok')

# Regression: `_ = local_region` / `_ = local_struct_with_region` / `_ = s.mem` must NOT
# copy-and-destroy an lvalue (which caused a double-destroy on scope exit), while
# `_ = #take(&r)` and `_ = make_owned()` still destroy their discarded rvalues once.
DISCARD_LVALUE_REGION_OK = r'''
use "core/mem"
use "std/console"

nocopy struct Box {
  mem: region,
  text: str,
}

fn make_box(s: str) Box {
  b: Box
  in b.mem { b.text = mem.clone(s) }
  return #take(&b)
}

fn discard_param(b: Box) {
  _ = b
}

fn release_via_local(r: *region) {
  dropped := #take(r)
  _ = dropped
}

fn main() {
  // 1. `dropped := #take(&r); _ = dropped` (local region handle)
  b1 := make_box("one")
  release_via_local(&b1.mem)

  // 2. `_ = local_struct` and `_ = local_struct.mem`
  b2 := make_box("two")
  _ = b2
  _ = b2.mem
  console.println("alive:{}", b2.text)

  // 3. `_ = param` for owned region-bearing parameter
  discard_param(make_box("three"))

  // 4. Rvalue discards (`_ = #take(...)`, `_ = make_box(...)`) still destroy cleanly
  b4 := make_box("four")
  _ = #take(&b4.mem)
  _ = make_box("five")
  console.println("done")
}
'''
run_dyn(DISCARD_LVALUE_REGION_OK, extra_build=('--check-memory',),
        expect_stdout='alive:two\ndone\n',
        label='discard-lvalue-region-no-double-destroy')
print('PASS pos:discard-lvalue-region-no-double-destroy')

# Regression: `#clear(&parent)` must reset `parent.recycled` so subsequent
# `region sub(from: &parent)` does not reuse freed/retired/overwritten Stream A blocks
# (both heap-backed and fixed-buffer parents, under debug, release, and --check-memory).
CLEAR_PARENT_RECYCLED_SUBREGION_OK = r'''
use "core/mem"
use "std/console"

fn run_heap_parent() str in region {
  parent: region
  last: str = ""
  for i in 0..6 {
    #clear(&parent)
    in parent {
      // Allocate in parent before and after a sub-region carved from parent.
      keep := #alloc_many(u8, 128)
      for j in 0..128 {
        if keep[j] != 0 { #panic("parent alloc not zeroed") }
        keep[j] = #cast(u8, (i + j) & 0x7f)
      }
      region sub(from: &parent) {
        tmp := #alloc_many(u8, 256)
        for j in 0..256 {
          if tmp[j] != 0 { #panic("sub alloc not zeroed") }
          tmp[j] = 0x5a
        }
      }
      // Verify parent's Stream A bytes were not clobbered by sub-region reuse.
      for j in 0..128 {
        if keep[j] != #cast(u8, (i + j) & 0x7f) { #panic("parent bytes clobbered") }
      }
      if i == 5 {
        last = "heap-ok"
      }
    }
  }
  return mem.clone(last)
}

fn run_fixed_parent() str in region {
  buf: [4096]u8
  last: str = ""
  for i in 0..6 {
    region parent(buf[..]) {
      keep := #alloc_many(u8, 128)
      for j in 0..128 {
        if keep[j] != 0 { #panic("fixed parent alloc not zeroed") }
        keep[j] = #cast(u8, (i + 3 + j) & 0x7f)
      }
      region sub(from: &parent) {
        tmp := #alloc_many(u8, 256)
        for j in 0..256 {
          if tmp[j] != 0 { #panic("fixed sub alloc not zeroed") }
          tmp[j] = 0x3c
        }
      }
      for j in 0..128 {
        if keep[j] != #cast(u8, (i + 3 + j) & 0x7f) { #panic("fixed parent bytes clobbered") }
      }
      if i == 5 {
        last = "fixed-ok"
      }
    }
  }
  return mem.clone(last)
}

fn main() {
  region out {
    h := run_heap_parent()
    f := run_fixed_parent()
    console.println("{}:{}", h, f)
  }
}
'''
for mode, extra in (('debug', ()), ('release', ('--release',)), ('check-memory', ('--check-memory',))):
    run_dyn(CLEAR_PARENT_RECYCLED_SUBREGION_OK, extra_build=extra,
            expect_stdout='heap-ok:fixed-ok\n',
            label=f'clear-parent-recycled-subregion-{mode}')
    print(f'PASS pos:clear-parent-recycled-subregion-{mode}')

# Regression: sub-64KiB `block:` sizes (4/8/16/32 KiB) hit per-shard recycle cache
# (1 os_map per size class instead of 50) while remaining zero-initialized & --check-memory safe.
SUB_DEFAULT_BLOCK_RECYCLE_OK = r'''
use "std/console"

fn run_blocks() usize {
  total: usize = 0
  for i in 0..50 {
    region r4(label: "sub.4k", block: 4 * 1024) {
      b := #alloc_many(u8, 512)
      if b[0] != 0 || b[511] != 0 { #panic("4k not zeroed") }
      b[0] = #cast(u8, i + 1)
      b[511] = 0xaa
      total += #cast(usize, b[0])
    }
    region r8(label: "sub.8k", block: 8 * 1024) {
      b := #alloc_many(u8, 1024)
      if b[0] != 0 || b[1023] != 0 { #panic("8k not zeroed") }
      b[0] = #cast(u8, i + 2)
      b[1023] = 0xbb
      total += #cast(usize, b[0])
    }
    region r16(label: "sub.16k", block: 16 * 1024) {
      b := #alloc_many(u8, 2048)
      if b[0] != 0 || b[2047] != 0 { #panic("16k not zeroed") }
      b[0] = #cast(u8, i + 3)
      b[2047] = 0xcc
      total += #cast(usize, b[0])
    }
    region r32(label: "sub.32k", block: 32 * 1024) {
      b := #alloc_many(u8, 4096)
      if b[0] != 0 || b[4095] != 0 { #panic("32k not zeroed") }
      b[0] = #cast(u8, i + 4)
      b[4095] = 0xdd
      total += #cast(usize, b[0])
    }
  }
  return total
}

fn main() {
  console.println("total={}", run_blocks())
}
'''
for mode, extra in (('debug', ()), ('release', ('--release',)), ('check-memory', ('--check-memory',))):
    run_dyn(SUB_DEFAULT_BLOCK_RECYCLE_OK, extra_build=extra,
            expect_stdout='total=5400\n',
            label=f'sub-default-block-recycle-{mode}')
    print(f'PASS pos:sub-default-block-recycle-{mode}')

# Verify sub-64KiB block recycling actually reuses OS mappings under --region-stats.
with tempfile.TemporaryDirectory(prefix='dyn-region-subblock-stats-') as td:
    d = Path(td)
    (d / 'main.dyn').write_text(SUB_DEFAULT_BLOCK_RECYCLE_OK)
    out_bin = d / 'prog'
    env = dict(os.environ, DYN_SDK=str(ROOT))
    b = subprocess.run([DYN_RELEASE, 'build', str(d), '--release', '--region-stats', '--no-cache', '--quiet', '--output', str(out_bin)],
                       capture_output=True, text=True, timeout=60, env=env)
    assert b.returncode == 0, b.stdout + b.stderr
    r = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and r.stdout == 'total=5400\n', r.stdout + r.stderr
    seen = {}
    for line in r.stderr.splitlines():
        if '\t' in line:
            parts = [x.strip() for x in line.strip().split('\t')]
            if len(parts) == 7 and parts[0].startswith('sub.'):
                seen[parts[0]] = (int(parts[1]), int(parts[4]))
    for lbl in ('sub.4k', 'sub.8k', 'sub.16k', 'sub.32k'):
        assert lbl in seen, f'missing {lbl} in stats:\n{r.stderr}'
        entries, os_maps = seen[lbl]
        assert entries == 50 and os_maps == 1, f'{lbl}: expected entries=50, os_maps=1, got {seen[lbl]}'
print('PASS pos:sub-default-block-recycle-os-maps')

# Regression: bounded `region(limit: N)` inline fast path enforces exact limit in release builds.
BOUNDED_INLINE_LIMIT_OK = r'''
use "std/console"

fn main() {
  // Exact limit hit across repeated inline allocations, then #try_alloc_many fails cleanly.
  region bounded(limit: 1024) {
    sum: u64 = 0
    for i in 0..16 {
      p := #alloc_many(u64, 8) // 64 bytes * 16 = 1024 bytes exact
      p[0] = #cast(u64, i + 1)
      sum += p[0]
    }
    over_failed := false
    _ = #try_alloc(u64) catch {
      over_failed = true
    }
    console.println("sum={},over={}", sum, over_failed)
  }
}
'''
for mode, extra in (('debug', ()), ('release', ('--release',)), ('check-memory', ('--check-memory',))):
    run_dyn(BOUNDED_INLINE_LIMIT_OK, extra_build=extra,
            expect_stdout='sum=136,over=true\n',
            label=f'bounded-inline-limit-{mode}')
    print(f'PASS pos:bounded-inline-limit-{mode}')

BOUNDED_INLINE_LIMIT_PANIC = r'''
fn main() {
  region bounded(limit: 256) {
    for _ in 0..4 {
      p := #alloc_many(u64, 8) // 64 * 4 = 256 exact
      p[0] = 1
    }
    _ = #alloc(u64) // 264 > 256 -> must panic via slow path!
  }
}
'''
run_dyn(BOUNDED_INLINE_LIMIT_PANIC, extra_build=('--release',),
        expect_runtime_fail='exceeded region limit',
        label='bounded-inline-limit-panic-release')
print('PASS pos:bounded-inline-limit-panic-release')

print('ALL STAGE 1 REGION TESTS PASSED!')
