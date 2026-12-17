# Built-In Regions, `[..]T`, and `map[K]V` Design Spec

Status: Active implementation blueprint (Stages 1–4).

## 1. Goal & Mental Model

> **Values live on the stack; dynamic memory (`#alloc`, `[..]T`, `map[K]V`, `in region` helpers) lives in a `region` and dies at `}`.**

Dyn replaces manual `heap/mem` (`Arena`, `Source`, `Temp`, `Handle`, `arena_mark`/`rewind`) and generic library containers (`heap/container/{array,map,set}`, `box`, `rc`, `arc`, `heap.Heap`) with a compiler-native lexical region model and built-in dynamic containers:

- Zero garbage collector, zero `'a` lifetime annotations, zero borrow-checker ceremony.
- Compile-time scope-depth escape checking, auto-release of owned `region` fields, and single-function container-invalidation checking.
- Provably 0-alloc hot paths: any plain `fn` without `in region` or an internal `region { ... }` cannot heap-allocate.
- Zero compiler dependence on any library module (`heap/mem` is never referenced by the compiler); runtime support lives in `compiler/runtime/support/region.dyn` (plus `compiler/runtime/wasm_region/wasm_shims.dyn`), compiled once into `dynrt_*_support.o` and `dynrt_wasm_region.o`.

---

## 2. Syntax & Grammar

### 2.1 New Keywords & Types
- **Keywords added:** `region`, `map` (`in` already exists).
- **Built-in types added (all lowercase, all `nocopy`):**
  - `region` — owned handle to a dynamically managed region (pointer-sized, `nil` when empty; auto-released on scope exit, overwrite, `#delete`, and `#clear`).
  - `[..]T` — built-in growable dynamic array bound to its allocating region.
  - `map[K]V` and `map[K, hash_fn, eq_fn]V` — built-in hash map bound to its allocating region.

### 2.2 Region Blocks & Expressions
```dyn
// Lexical regions (header lives on stack; bulk-reclaimed on any block exit)
region {}
region req {}
region scratch(buf[..]) {}
region req(from: &worker, limit: 4 * 1024 * 1024, label: path) {}
region req(block: 64 * 1024) {}

// Switch active region without creating or freeing it (accepts `region` or `*region`)
in req {}
in doc.mem {}
doc := Document{ mem: region(label: path, from: &pool) }
```

```dyn
// Struct-owned region field (default or configured)
struct Document {
  title: str,
  lines: [..]str,
  mem: region = region(limit: 32 * 1024 * 1024),
}
```

Region options:
- Positional `buf[..]` (`[]u8`): fixed caller/stack buffer (0 OS calls, hard cap = `buf.len`). Lexical `region` blocks only; forbidden in struct field initializers.
- Named options: `block: usize`, `limit: usize`, `label: str`, `from: *region`.
- Default `label`: `"file.dyn:line"` for unnamed blocks, `"<name>"` for named blocks, `"Struct.field"` for struct fields.

### 2.3 Functions Using the Caller's Active Region
```dyn
// Unnamed: caller's active region is active inside body
pub fn format(template: str, args: ...any) str in region { return template }

// Named: binds local `out: *region` to caller's active region
pub fn parse_file(path: str) Ast!ParseErr in region out {
  region scratch(from: &out) {
    raw := try fs.read_text(path)
    in out { return build_ast(raw) }
  }
}

// Function pointer type
type Formatter = fn(str) str in region
```
- `in region` and `in region out` have the exact same type (`fn(...) T in region`).
- ABI: passes the active `*RegionHeader` in an implicit hidden first parameter (zero TLS, works on bare-metal/embedded/Wasm).
- `extern fn` and `export fn` cannot be `in region` (C ABI unchanged).
- Calling an `in region` function without an active region in scope is a compile error.

### 2.4 Builtins (9 New Entries in `builtins.inc`)
1. `#alloc(T) -> *T` / `#alloc(val) -> *T` / `#alloc([]T, count) -> []T` — allocate zeroed+defaulted item, initialized item, or slice in the active region.
2. `#push(&xs, val)` — append `val` to `[..]T` (allocating/growing in the active region if `xs` is unbound, or in `xs`'s bound region).
3. `#pop(&xs) -> T!` — remove and return last element, or bare fail if empty.
4. `#delete(&xs, index)` (panics OOB, auto-releases removed element if it contains `region`) / `#delete(&m, key) -> bool` (auto-releases removed value if it contains `region`).
5. `#reserve(&c, count)` — ensure capacity on `[..]T` or `map[K]V`.
6. `#clear(&c)` — empty `[..]T` or `map[K]V` (auto-releasing elements containing `region`), or reset a `region` (keeping backing block, panicking if `active_count > 0`, compile error if active in current `in` scope).
7. `#clone(val)` — copy `str`, `[]T`, `[..]T`, `map[K]V`, or plain non-`nocopy` value/struct (without raw pointers) into the active region. Compile error on `nocopy` structs (`fs.File`, `sync.Mutex`, `Document`, etc.) or raw pointers.
8. `#adopt(&outer, &inner)` — O(1) splice of `inner`'s blocks onto `outer`, leaving `inner` empty.
9. `#upsert(&m, key, initial) -> *V` — single-lookup insert-if-absent returning `*V`.

---

## 3. Static Safety & Runtime Invariants

### 3.1 Scope-Depth Escape Checking (Compile Time, O(1))
- Every block/region has a monotonic nesting depth `D` (`0` = global/static, `1..N` = function stack frame and nested lexical `region` blocks; `in x.mem` introduces a scoped entity identity tied to `x`).
- Every expression producing a pointer, slice, `str`, `[..]T`, or `map[K]V` carries its region depth/owner.
- On every assignment, struct field store, container insert (`#push`, `m[k] = v`), and `return`:
  - `depth(value) <= depth(target)` must hold, otherwise compile error.
  - Inside `in x.mem`, allocations belong to `x.mem` and may only be stored into `x`'s fields or locals scoped inside the `in` block (prevents cross-entity `doc_a.mem -> doc_b.title` contamination).
  - Inside a `region` function (`in region`), `#clear` on the caller's region is a compile error.

### 3.2 Auto-Release of Struct-Owned `region` Fields
- Any struct, fixed array, `[..]T`, or `map[K]V` recursively containing a `region` field is marked `has_region_drop` in sema.
- Because `#take(&x)` zeroes `x` (setting `x.mem == nil`), no separate drop flags are needed.
- Compiler emits `dyn_region_destroy_if_live(&x.mem)` at:
  1. Scope exit (normal `}`, `return`, `break`, `continue`, `fail`/`try` error exit — integrated with `defer` lowering).
  2. Assignment overwrite (`x = y`).
  3. Container element removal (`#delete`, `#clear`, and container scope exit).

### 3.3 Container Invalidation & Aliasing (Compile Time)
- Within a function body, sema tracks locals borrowing from a container (`p := &xs[i]`, `s := xs[..]`, `v := &m[k]`).
- Mutating the container (`#push`, `#pop`, `#delete`, `#clear`, `#reserve`, `m[k] = v`, `#upsert`, or passing `&xs`/`&m` mutably to a call) invalidates those local borrows; using them afterward is a compile error.
- Same-call aliasing (`foo(&app, app.docs[0].title)` or `add(&xs, &xs[0])`) is a compile error.

### 3.4 Struct-Owned `region` Borrowing (`active_count` Pin + Auto-Pin)
- Plain scalar fields (`doc.lines.len`, `doc.id`) are readable anywhere.
- Reading a pointer/slice/`str` from a struct owning `mem: region` is pinned via `RegionHeader.active_count` (non-atomic `u32`, +1 on entry, -1 on exit):
  - **Auto-pinned reads** (active allocator stays unchanged):
    1. Single-statement reads (`#clone(note.body)`, `strings.format(..., note.body)`): pinned across the statement; cannot escape without `#clone`.
    2. `for` loops over containers in a `region`-owning struct (`for id, *note in store.notes`) and `if x := &store.notes[id]` bindings: pinned for the loop/`if` body.
    3. Loop-invariant pins hoisted out of loops in IR when safe.
  - **Explicit `in doc.mem { ... }`:** switches active allocator to `doc.mem` AND increments `active_count`.
  - Calling `#clear(&r)` or `dyn_region_destroy(&r)` while `active_count > 0` **panics deterministically before freeing a single byte** (eliminating cross-function UAF in both debug and release builds).

---

## 4. Runtime Memory Architecture (`compiler/runtime/support/region.dyn`)

### 4.1 `RegionHeader` Layout (128 bytes, stack-allocated for lexical regions)
- **Stream A (data/blobs):** `a_ptr`, `a_end`, `a_base` — strings, `#alloc` items/slices, `#clone`d text.
- **Stream B (container tables):** `b_ptr`, `b_end`, `b_base` + 8-bucket power-of-two free list (`64B..8KiB`, used only for unpinned containers; disabled under `--check-memory`).
- **Virtual lanes (64-bit OS):** `lane_next`, `lane_end` inside the region's single 64 GiB virtual `mmap` (1 VMA total). Containers crossing 16 KiB graduate to their own 64 MiB virtual lane (0 syscalls, 0 copies, 0 wasted RAM). Overflowing a lane moves once and calls `runtime_discard_pages` (`MADV_DONTNEED`) on the old lane.
- **Small `mem: region` sub-pool:** tiny struct-owned `region` fields start on a recycled 512 B sub-chunk from a thread-local pool and graduate to an OS mapping only above 4 KiB (prevents `vm.max_map_count` exhaustion).
- **Thread-local block recycle cache:** standalone lexical `region { ... }` blocks recycle their primary OS block across consecutive scopes (~5 ns instead of `mmap`/`munmap`).
- **Metadata:** `active_count: u32`, `flags: u32` (fixed buffer, check-memory, stats), `used: usize`, `limit: usize`, `block_size: usize`, `label_ptr: *const u8`, `label_len: usize`, `parent: *RegionHeader`, `blocks: *RegionBlock`.

### 4.2 Container ABI Layouts (Lowered Before Backend — 0 Backend Changes)
- `region`: `rawptr` (`*RegionHeader`, 1 word, `nil` when empty).
- `[..]T`: `{ data: *T, len: usize, cap: usize, reg: rawptr }` (4 words = 32 B on 64-bit; high bit of `cap` = `pinned`).
- `map[K]V`: `{ tags: *u8, entries: *Entry<K,V>, len: usize, cap: usize, seed: u64, reg: rawptr }` (6 words = 48 B on 64-bit; open-addressed with 7-bit hash tags + 0x80 occupied bit; inlined keyed WyHash/mix + equality; `m[k]` returns bare `V!`).

---

## 5. Implementation Stages

- **Stage 1 (Regions Core):**
  - Parser/AST/compact-AST: `region` keyword, `DYN_TYPE_REGION`, `SRC_REGION`, `SRC_IN`, `region(...)` option literal, `fn ... in region [name]`, `#alloc`, `#clear`, `#adopt`.
  - Sema: active region tracking, `in region` call checks, scope-depth escape checks, `has_region_drop` + auto-release lowering, `active_count` pin + auto-pin checks, `#alloc`/`#clear`/`#adopt` checking.
  - Runtime & IR: `runtime/support/region.dyn` + OS `runtime_free_pages`/`runtime_discard_pages` + Wasm/reference support; lowering `region`/`in`/`in region`/auto-release/`#alloc`/`#clear`/`#adopt` into IR.
  - Tests: lexical regions, stack-buffer regions, `from:`/`limit:`/`block:`/`label:`, `in region [name]`, struct-owned `mem: region` + `#take` + auto-release, escape errors, `active_count` panic, `--check-memory`.
- **Stage 2 (Built-in `[..]T`):**
  - Parser/AST/Sema/IR for `[..]T`, `#push`, `#pop` (`T!`), `#delete`, `#reserve`, `#clear`, `#clone`, `xs[i]`, `xs[..]`, `for x in xs`, `for *x in xs`, `xs.len`, `xs.cap`, local container-invalidation check, Stream B + virtual lanes + free list.
- **Stage 3 (Built-in `map[K]V`):**
  - Parser/AST/Sema/IR for `map[K]V` and `map[K, hash, eq]V`, `m[k]` (`V!`), `&m[k]` (`*V!`), `m[k] = v`, `k in m`, `#upsert`, `#delete` (`bool`), `#reserve`, `#clear`, `#clone`, `for k, v in m`, `for k, *v in m`, inlined keyed hashing/equality, `str` key ownership.
- **Stage 4 (Stdlib Migration, `dyn vet`, Tooling & Docs):**
  - Migrate `heap/strings`, `heap/c`, `heap/container/{pool,pqueue,chain,chunk}`, `std/net/http`, `heap/*`, `main.c` test harness, `package.c` scaffold.
  - Add `dyn vet` region/performance lints & `--region-stats`.
  - Update LSP, `builtins.inc`, `guide.inc`, `docs/guide/*`, remove obsolete `heap/mem/mem.dyn`, `heap/container/{array,map,set}`, `heap/mem/{box,rc,arc,heap}`.
