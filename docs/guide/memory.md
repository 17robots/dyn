# Memory and ownership

Values live on the stack; dynamic memory (`#alloc`, `[..]T`, `map[K]V`, and `in region` helpers)
lives in a `region` and dies at `}`. There is no garbage collector, no lifetime annotations, no
borrow-checker ceremony, and no hidden allocation: a plain `fn` without `in region` or an
internal `region { ... }` block cannot heap-allocate.

Caller buffers can still be stack arrays, region-backed slices, or foreign storage. Native
resources (files, sockets, threads, provider objects) have their own close or join operation;
exiting or clearing a region never closes them.

For complete, tested programs see [memory patterns](memory-patterns.md). For caller-buffer
functions and their contracts see [buffer contracts](buffer-contracts.md).

## Four rules

Memory stays predictable and checked when code follows four rules:

1. **Scope dynamic memory to a `region`.** Enter `region { ... }` for bulk-reclaimed work, or
   give a long-lived struct a `mem: region` field that auto-releases when the struct ends.
2. **Never let inner memory escape.** Return or store values, or `#clone` into an outer region;
   never store an inner pointer, slice, or `str` in an outer variable, global, or container.
3. **Do not keep container borrows across mutation.** Reacquire `&xs[i]`, `xs[..]`, or `&m[k]`
   after `#push`, `#pop`, `#delete`, `#clear`, `#reserve`, `m[k] = v`, or `#upsert`.
4. **Close native resources before their backing ends.** Files, sockets, threads, and provider
   handles are released explicitly with `defer`.

```dyn
fn handle(request: *const http.Request, response: *http.Response) !io.IoErr {
  region req(limit: 1024 * 1024) {              // rule 1: reclaimed at `}`
    page := try render(request)                 // `render` is `in region`: allocates in `req`
    try http.respond(response, 200, page)       // used before `req` ends
  }
}
```

The compiler enforces the structural rules at compile time and runtime:

- **Scope-depth escape checking (compile time):** returning a local's address, storing it in a
  global, or letting a pointer, slice, `str`, `[..]T`, or `map[K]V` escape from an inner `region`
  or `in x.mem` block to an outer target is a compile error.
- **Auto-release of `region` fields:** any struct, array, `[..]T`, or `map[K]V` holding a `region`
  field releases it automatically on scope exit (including `return`, `break`, `continue`, and
  `try`/`fail`), assignment overwrite, `#delete`, and `#clear`.
- **Container invalidation & aliasing (compile time):** within a function, using a local borrow
  (`p := &xs[i]`, `s := xs[..]`, `v := &m[k]`) after mutating that container is a compile error,
  as is passing a mutable container alongside a borrow into it in the same call.
- **Pin checking (runtime):** reading a pointer, slice, or `str` from a struct owning `mem: region`
  or entering `in doc.mem { ... }` pins that region (`active_count`). Calling `#clear(&r)` or
  destroying a pinned region panics deterministically before freeing a byte.
- **`dyn vet` and `--check-memory`:** `dyn vet` flags region performance traps (unused `in region`,
  dead `mem: region` fields, loop-local allocations in an outer region, missing `#reserve`, double
  map lookups), double-closed handles, and escaping local addresses through raw pointers.
  `--check-memory` disables container free-list reuse, poisons and faults freed region pages and
  returned address-taken locals, and pairs with `--race` and overflow checks in `dyn test --strict`.

## Lexical regions and `in`

A lexical `region` block keeps its 128-byte header on the stack and bulk-reclaims all memory
allocated inside it on any exit (`}`, `return`, `break`, `continue`, `try`, `fail`).

```dyn
// Default OS-backed lexical region (thread-local block recycle cache makes enter/exit ~5 ns)
region {
  items: [..]i32
  #push(&items, 1)
}

// Named lexical region
region req {
  msg := strings.format("ok {}", 200)
}

// Fixed stack/caller buffer: zero OS calls, hard cap = buf.len (lexical blocks only)
buf: [4096]u8
region scratch(buf[..]) {
  line := strings.format("n={}", 42)
}

// Configured region: parent region, byte limit, initial block size, stats label
region req(from: &worker, limit: 4 * 1024 * 1024, block: 64 * 1024, label: path) {
  body := strings.format("path={}", path)
}
```

Region options:

| Option | Meaning |
| --- | --- |
| `buf[..]` (positional `[]u8`) | Fixed caller/stack buffer (0 OS calls, hard cap = `buf.len`; lexical `region` blocks only, forbidden in struct field initializers) |
| `from: *region` | Carve blocks from a parent region instead of the OS |
| `limit: usize` | Cap total backing bytes (0 = uncapped); exceeding panics |
| `block: usize` | Preferred block size in bytes (0 = target default) |
| `label: str` | Name shown in `--region-stats` (defaults to `"file.dyn:line"`, `"<name>"`, or `"Struct.field"`) |
| `small_pages: bool` | Opt backing mappings out of transparent huge pages (`MADV_NOHUGEPAGE` on Linux) for sparse buffers |

`in` switches the active region without creating or destroying it. It accepts a `region` or
`*region` (a named lexical region, an `in region out` parameter, or a struct's `mem: region`
field):

```dyn
region outer {
  region scratch {
    tmp := strings.format("item-{}", id)
    in outer {
      kept = #clone(tmp) // copied into outer; survives scratch exit
    }
  }
}
```

Inside `in doc.mem { ... }`, allocations belong to `doc.mem` and may only be stored into `doc`'s
fields or locals scoped inside the `in` block, preventing cross-entity pointer contamination.

## Struct-owned regions

Long-lived entities whose lifetimes do not nest with a call stack own a `region` field (a
pointer-sized `nocopy` handle, `nil` when empty):

```dyn
struct Document {
  title: str,
  lines: [..]str,
  mem: region = region(limit: 32 * 1024 * 1024),
}

fn load(path: str) Document!io.IoErr {
  doc := Document{ mem: region(label: path) }
  in doc.mem {
    raw := try fs.read_text(path)
    doc.title = #clone(path)
    lines := bytes.lines(raw)
    for bytes.next_line(&lines) {
      #push(&doc.lines, #cast(str, lines.item))
    }
  }
  return #take(&doc)
}
```

- Because `region` is `nocopy`, any struct containing a `region` field is `nocopy` too. Borrow it
  with `&doc`; move it with `#take(&doc)` (a zeroing move that clears `doc` and sets `doc.mem` to
  `nil`, so double-frees are impossible and the old binding releases nothing).
- Overwriting a struct owning a `mem: region` (such as `tab.doc = #take(&next)` during a page
  reload), removing it with `#delete(&xs, i)` / `#delete(&m, k)` / `pool.remove(&p, h)`, or
  calling `#clear` automatically releases that struct's region (and any nested `mem: region`
  fields) in bulk. For entities deleted out of order, prefer `pool.Pool<T>` or `map[u64]T` over
  raw `[..]T` indices so stale handles fail cleanly instead of addressing shifted elements. See
  [Putting it all together](memory-patterns.md#putting-it-all-together-multi-tier-lifetimes-and-background-loading)
  for a complete multi-tier example combining pools, nested `mem: region` structs, background
  `sync.Channel<T>` handoff, and per-frame stack scratch.
- Plain scalar fields (`doc.lines.len`) are readable anywhere. Reading a pointer, slice, or `str`
  from a `region`-owning struct auto-pins `doc.mem` for that statement, `for` loop, or `if` binding
  without switching the active allocator.
- Small `mem: region` fields start on a recycled 512 B thread-local sub-chunk and graduate to an OS
  mapping only above 4 KiB, avoiding OS VMA exhaustion when many objects own regions.
- Prefer keeping small items in a parent region unless individual deletion must reclaim substantial
  RAM; `dyn vet` warns when a tiny struct owns its own `region` inside a collection.

## Functions using the caller's region

Functions that allocate into the caller's active region declare `in region` (or `in region out` to
bind `out: *region` for switching back from an inner scratch region):

```dyn
pub fn greet(name: str) str in region {
  return strings.format("hello {}", name)
}

pub fn parse_file(path: str) Ast!ParseErr in region out {
  region scratch(from: &out) {
    raw := try fs.read_text(path)
    in out { return build_ast(raw) }
  }
}

type Formatter = fn(str) str in region
```

- `in region` and `in region out` have the exact same function type: `fn(...) T in region`.
- Calling an `in region` function without an active region in scope is a compile error.
- The active `*RegionHeader` passes as a hidden first parameter (zero thread-local storage, so it
  works identically on bare metal, embedded targets, and WebAssembly).
- `extern fn` and `export fn` cannot be `in region` (their C ABI stays unchanged).
- Inside an `in region` function, calling `#clear` on the caller's region is a compile error.

## Region builtins

| Builtin | What it does |
| --- | --- |
| `#alloc(T) -> *T` | Allocate one zeroed+defaulted `T` in the active region |
| `#alloc(val) -> *T` | Allocate one `T` initialized with `val` in the active region |
| `#alloc([]T, count) -> []T` | Allocate a zeroed slice of `count` `T`s in the active region (checked multiplication) |
| `#try_alloc(...) -> *T! / []T!` | Fallible form of `#alloc`: fails cleanly instead of panicking on `limit:`, fixed-buffer full, size overflow, or OOM |
| `#clone(val)` | Deep-copy `str`, `[]T`, `[..]T`, `map[K]V`, or plain non-`nocopy` value/struct (without raw pointers) into the active region |
| `#clear(&r)` | Reset a `region` while keeping its primary backing block (panics if pinned; compile error if active in current `in` scope); also empties `[..]T` and `map[K]V` |
| `#adopt(&outer, &inner)` | O(1) splice of `inner`'s blocks onto `outer`, leaving `inner` empty |

Every `#alloc` either succeeds or panics (like an out-of-bounds index) when a fixed buffer is
full, a `limit` is reached, a size overflows, or the OS refuses memory. Use `#try_alloc` when a
caller needs to recover from exhaustion or oversized inputs without panicking (for example under a
per-request `limit:` or inside a stack-backed fixed region).

## Growing data and patterns

- **Dynamic arrays (`[..]T`) and hash maps (`map[K]V`):** built-in, `nocopy` containers bound to
  the region where they first allocate. Small container tables reuse an 8-bucket power-of-two free
  list (`64 B .. 8 KiB`) on Stream B; on 64-bit OS targets, containers crossing 16 KiB graduate to
  their own 64 MiB virtual lane inside the region's single 64 GiB virtual mapping (zero copies and
  zero syscalls as they grow). See [collections](collections.md).
- **Stable element addresses:** use a chunk list (`heap/container/chunk`) when elements must never
  move.
- **Per-frame double buffering:** keep two `region` handles (`current`, `previous`), swap them
  each frame, and `#clear(&current)` so last frame's data stays readable for one more frame.
- **Individual deletion with reuse:** use an intrusive free list (`core/container/list` with
  `#alloc(Particle)` when the free list is empty) or generation-checked pools
  (`heap/container/pool`, `core/container/slot_map`). Pooled entities that own variable-sized data
  can carry a `mem: region` field, which auto-releases when `pool.remove` clears the slot.

```dyn
spark := list.free_pop(&state.first_free, &nil_particle)
if spark == &nil_particle {
  spark = #alloc(Particle)
} else {
  #init(spark)
}
spark.life = 30
list.free_push(&state.first_free, spark)
```

## Handles

Regions own memory. Everything else that must be cleaned up—files, sockets, child processes,
threads, watchers, loaded libraries, and provider objects—is a handle: a plain value naming an
outside resource. Copy a handle freely; close it once.

- `close(&handle)` for OS resources clears that variable before returning, even on failure, so a
  second close of the same variable does nothing. Never retry a failed close: the OS may already
  have reused the descriptor.
- Other copies keep the old descriptor. Decide which variable closes the handle, usually with
  `defer` right after a successful open, and pass `*T` to code that only uses it.
- Register native resource cleanup *inside* the `region` block (or after region creation) so LIFO
  `defer` closes the native handle before its backing region ends.
- `dyn vet` warns when a handle is copied with `=` and both copies are passed to the same release
  function.

## What each result borrows

| Result | Storage that must stay alive |
| --- | --- |
| String trim, strip and scanner views (`core/bytes`, `heap/strings`) | Input bytes |
| `#clone(s)`, `strings.join`, `strings.format`, `strings.concat`, `strings.replace` | Active region |
| `strings.split` | Active region for the slice table; input for each element |
| `json.parse` | Active region for nodes and decoded strings; input for number text |
| Text and HTML template `parse` | Active region (keeps a copy of template source) |
| `strings.Builder` `bytes` / `text` | Builder storage; reacquire after mutation |
| CSV, INI and XML scanner items | Input bytes, or reader storage until the next call for streams |
| TAR entries | Archive input, or reader storage until the next call for streams |
| `io.Reader` / `io.Writer` | Callback context and its storage |
| DEFLATE, gzip and zstd decoders | Decoder state, input buffer and history or workspace |

## Inspecting and checking regions

- **`--region-stats`:** build or run with `dyn run --region-stats` (or `dyn build --region-stats`)
  to print a tab-separated table at program exit showing every labeled region's `entries`,
  `peak_bytes`, `total_bytes`, `os_maps`, and `resizes`.
- **`--check-memory`:** disables container free-list reuse, poisons and faults freed region pages
  and returned address-taken locals so stale accesses stop immediately. `dyn test --strict` enables
  `--check-memory` alongside `--race` and overflow checks.
- **`dyn vet`:** reports dead `mem: region` fields, tiny `region`-owning structs stored in
  collections, unused `in region` signatures, loop-local allocations in outer regions, unbounded
  `#push` loops missing `#reserve`, and redundant `k in m` + `m[k]` double lookups. See
  [tools](tools.md).

## Cleanup failures

Region teardown is infallible at the API boundary: block exits and `#clear` return no error and
panic if an underlying OS release fails. Dyn has no panic recovery, so a panic during deferred
cleanup aborts remaining cleanup.

Thread join is different: returned native errors retain the thread handle for retry. Keep the
thread, context, and stack alive until a successful join.

## WebAssembly

On `wasm32-browser` and `wasm32-wasi`, OS-backed regions grow through WebAssembly `memory.grow`
and recycle released blocks inside the runtime (`wasm_support.c` / `wasi_support.c`). Linear memory
never shrinks, and any growth can detach JavaScript typed-array views, so rebuild JS views after
allocating. Fixed-buffer regions (`region scratch(buf[..])`) never call `memory.grow`.
