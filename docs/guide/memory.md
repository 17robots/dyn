# Memory, regions, and architecture

Values live on the stack; dynamic memory (`#alloc`, `[..]T`, `map[K]V`, and `in region` helpers)
lives in an explicit `region` and dies in bulk at `}`. There is no garbage collector, no hidden
root region, no lifetime annotations, no borrow-checker ceremony, and no hidden allocation: a plain
`fn` without `in region` or an internal `region { ... }` block cannot heap-allocate.

Caller buffers can still be stack arrays, region-backed slices, or foreign storage. Native
resources (files, sockets, threads, provider objects) have their own close or join operation;
exiting or clearing a region never closes them.

For complete, tested programs see [memory patterns](memory-patterns.md). For caller-buffer
functions and their contracts see [buffer contracts](buffer-contracts.md).

## Four rules

Memory stays predictable and checked when code follows four language-enforced rules:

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
  region req(label: "app.handle", limit: 1024 * 1024) { // rule 1: reclaimed at `}`
    page := try render(request)                         // `render` is `in region`: allocates in `req`
    try http.respond(response, 200, page)               // used before `req` ends
  }
}
```

The compiler and runtime enforce the structural rules automatically:

- **Scope-depth escape checking (compile time):** returning a local's address, storing it in a
  global, or letting a pointer, slice, `str`, `[..]T`, or `map[K]V` escape from an inner `region`
  or `in x.mem` block to an outer target is a compile error.
- **Borrowed-result tie checking (compile time):** functions annotated with `#tie(return, dep)`
  (such as `json.parse_borrowed` and `strings.split`) are statically rejected if their result
  escapes the region of `dep`.
- **Auto-release of `region` fields:** any struct, array, `[..]T`, or `map[K]V` holding a `region`
  field releases it automatically on scope exit (including `return`, `break`, `continue`, and
  `try`/`fail`), assignment overwrite, `#delete`, and `#clear`.
- **Container invalidation & aliasing (compile time):** within a function, using a local borrow
  (`p := &xs[i]`, `s := xs[..]`, `v := &m[k]`) after mutating that container is a compile error,
  as is passing a mutable container alongside a borrow into it in the same call.
- **Pin checking (runtime):** reading a pointer, slice, or `str` from a struct owning `mem: region`
  or entering `in doc.mem { ... }` pins that region (`active_count`). Calling `#clear(&r)` or
  destroying a pinned region panics deterministically with its `[<label>]` before freeing a byte.
- **`dyn vet` and `--check-memory`:** `dyn vet` flags region lifetime, configuration, and
  performance traps statically; `--check-memory` poisons and faults freed pages and returned
  address-taken locals (`dyn test --strict` pairs it with `--race` and overflow checks).

## Region architecture: 6 lifetime tiers

When `main()` starts, **there is no hidden root region**—every `region` you create is independent
and backed directly by OS pages (or a stack buffer) unless you explicitly pass `from: &parent`.
The six tiers below are an **architectural guide** for organizing real applications cleanly. Small
CLIs and scripts often need only a single `region`; daemons and interactive apps typically layer
several of these tiers:

| Tier | Scope | How it lives | Typical options |
| --- | --- | --- | --- |
| **T0 — Boot** | Startup CLI flags, config parsing, bootstrap tokens | Lexical `region boot` that **exits before `serve()`** | `label: "<app>.boot", limit: 256 KiB..4 MiB` (`zero_on_exit: true` on a tight secret sub-scope if loading bootstrap keys) |
| **T1 — Process / App** | Immutable config, CA roots, schemas, pools, channels | Lexical `region app` initialized before spawning workers | `label: "<app>.root"` (never `zero_on_exit: true`) |
| **T2 — Entity / Cache** | Long-lived objects deleted out of order (tabs, docs, tunnels, vaults) | Struct-owned `mem: region` in `pool.Pool<T>` or `map[K]T` | `label: "<app>.<entity>", limit: <cap>` (`zero_on_exit: true` only for secret-holding entities) |
| **T3 — Unit of Work** | One HTTP request, RPC call, worker job, build phase, or tick | Lexical `region` per request/job/phase | `label: "<app>.<route>", limit: <cap>, block: 64 * 1024` |
| **T4 — Inner / Loop Scratch** | One loop iteration, retry attempt, intermediate parse AST | Lexical `region scratch(from: &out)` inside loops or `in region out` | `from: &out` or default recycled block |
| **T5 — Hot / Secret Stack Scratch** | Small bounded formatting, crypto, auth/token/password checks | Stack-backed `region sec(buf[..], ...)` or `core/fmt.Buffer` | `buf: [2048..8192]u8`, `label: "..."`, `zero_on_exit: true` for secrets |

## The 12 architecture rules

### Dyn-specific region rules

1. **Match every allocation to its lifetime tier.** Never leak per-iteration or per-request scratch
   into a T1 process region; wrap loop temporaries in `region scratch { ... }` and keep startup
   work in a T0 `region boot` that exits before long-lived serving starts.
2. **Separate scratch from retained output.** Functions that allocate caller-retained output
   declare `in region out`, put temporaries in `region scratch(from: &out)`, and switch back with
   `in out { return #clone(...) }` (or `#adopt`). Plain scalar helpers omit `in region` and use
   internal scratch if needed.
3. **Bound untrusted inputs and fixed stack buffers.** Give every tier-boundary region a `label:`
   and `limit:`; use `#try_alloc` (not panicking `#alloc`) at untrusted input boundaries. Keep
   fixed stack buffers small (`< 64 KiB`) with a size proof, `#try_alloc`, or `core/fmt.Buffer`.
4. **Choose owned vs. borrowed parsers deliberately.** Use `json.parse` / `json.parse_bytes` and
   `strings.split_owned` whenever results cross region boundaries (100% self-contained). Use
   `json.parse_borrowed` or `strings.split` only when the input buffer stays alive and bounded
   (enforced at compile time by `#tie`).

### Universal systems rules

5. **Register `defer close(&h)` inside its backing `region`.** LIFO teardown must close OS, TLS,
   DB, and provider handles *before* their backing region frees memory. Never register `defer`
   outside a `region` for a handle initialized inside it.
6. **Scope `zero_on_exit: true` tightly to secrets.** Put `zero_on_exit: true` on small secret
   scopes (T5 stack scratch, small T0 bootstrap key loads, or secret-only T2 entities—typically
   `< 1 MiB`), never on general request arenas, `huge_pages: true` tables, large `#reserve`
   containers (`> 16 KiB`), or process-lifetime regions in `main()`.
7. **Prefer built-in containers and pools over hand-rolled slabs.** Use `[..]T`, `map[K]V`,
   `pool.Pool<T>`, and `strings.Builder` instead of fixed `[N]Slot` arrays, manual buffer doubling,
   or multi-slab structs. Call `#reserve` before bounded `#push` / map-insert loops, and use
   `m[k] catch ...` or `#upsert` instead of `if k in m { m[k] }`.
8. **Transfer cross-thread ownership via `sync.Channel<T>` + `#take`.** Move `mem: region` structs
   across threads with `#take` rather than copying fields manually or sharing unsynchronized
   globals. Always join spawned threads before any borrowed context or stack frame exits.
9. **Never allocate or do blocking I/O while holding a mutex.** Build values in a region outside
   the lock, swap or publish pointers quickly under the lock, and release before network, HTTP,
   file, database, subprocess, or sleep calls.
10. **Leave default 4 KiB pages alone; opt into `huge_pages: true` only for dense `>= 2 MiB` tables.**
    Linux defaults to `MADV_NOHUGEPAGE` on all mappings so sparse regions stay lean. Remove any
    legacy `small_pages: true`, and only set `huge_pages: true` on dense compute arenas `>= 2 MiB`.
11. **Avoid O(N²) loops and redundant I/O.** Use `map[K]V` for deduplication/membership,
    `strings.Builder` for string concatenation in loops, and avoid double-querying (`SELECT COUNT(*)`
    followed by `SELECT ...`) when `[..]T` can grow dynamically in one pass.
12. **Verify with the toolchain.** Profile peak bytes and `os_maps` with `--region-stats`, run
    `dyn vet` in CI, test with `dyn test --strict`, and lock hot-path allocation counts with
    `dyn bench --budget`.

## Lexical regions, options, and `in`

A lexical `region` block keeps its header on the stack and bulk-reclaims all memory allocated
inside it on any exit (`}`, `return`, `break`, `continue`, `try`, `fail`).

```dyn
// Default OS-backed lexical region (per-thread shard recycle cache makes enter/exit ~5 ns)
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
region sec(buf[..], label: "auth.token", zero_on_exit: true) {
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
| `buf[..]` (positional `[]u8`) | Fixed caller/stack buffer (0 OS calls, hard cap = `buf.len`; lexical `region` blocks only; may combine with `label:` and `zero_on_exit:`, forbidden in struct field initializers) |
| `from: *region` | Carve blocks from a parent region instead of the OS |
| `limit: usize` | Cap total backing bytes (`0` = uncapped); exceeding panics (`#try_alloc` fails cleanly) |
| `block: usize` | Preferred block size in bytes (`0` = target default: 64 KiB on 64-bit, 16 KiB on 32-bit); must not exceed `limit:` |
| `label: str` | Name shown in `--region-stats` and pin panics (defaults to `"file.dyn:line"`, `"<name>"`, or `"Struct.field"`) |
| `zero_on_exit: bool` | Volatile-scrub all touched bytes (`#volatile_store`) on block exit, `#clear`, and container buffer free; propagates across `#adopt` |
| `huge_pages: bool` | Opt `>= 2 MiB` OS mappings into transparent huge pages (`MADV_HUGEPAGE` on Linux); default is 4 KiB (`MADV_NOHUGEPAGE`). Legacy `small_pages: bool` is a redundant no-op |

### How `zero_on_exit: true` performs

- **Normal (`zero_on_exit: false`) regions do 0 bytes of zeroing on exit.** They only record each
  block's `touched` high-water mark, and zero `0..touched` once when that recycled block is later
  acquired by another region. Non-recycled large blocks are `munmap`'d immediately without zeroing.
- **`zero_on_exit: true` moves zeroing to exit (no double-zeroing on recycled blocks).** It
  volatile-scrubs `0..used` on exit and resets `touched = 0`, so the next region acquiring that
  recycled block skips zeroing. For typical secret scopes (`256 B .. 8 KiB`), exit scrubbing takes
  well under 1 µs.
- **Why it is opt-in, not default:** `zero_on_exit: true` disables 64 MiB zero-copy virtual
  address lanes for large containers (`> 16 KiB`), scrubs old container buffers immediately on
  resize/free, and synchronously writes every touched byte of multi-MiB blocks before `munmap`.
  Keep it on tight secret scopes; `dyn vet` warns if you put it on large or process-lifetime
  regions.

### Switching regions with `in`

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
- Overwriting a struct owning a `mem: region` (such as `tab.doc = #take(&next)` during a reload),
  removing it with `#delete(&xs, i)` / `#delete(&m, k)` / `pool.remove(&p, h)`, or calling
  `#clear` automatically releases that struct's region (and any nested `mem: region` fields) in
  bulk. For entities deleted out of order, prefer `pool.Pool<T>` or `map[u64]T` over raw `[..]T`
  indices so stale handles fail cleanly. See
  [Putting it all together](memory-patterns.md#putting-it-all-together-multi-tier-lifetimes-and-background-loading).
- Plain scalar fields (`doc.lines.len`) are readable anywhere. Reading a pointer, slice, or `str`
  from a `region`-owning struct auto-pins `doc.mem` for that statement, `for` loop, or `if` binding
  without switching the active allocator.
- Small `mem: region` fields start on a recycled 512 B thread-local sub-chunk and graduate to an OS
  mapping only above 4 KiB, avoiding OS VMA exhaustion when many objects own regions. Across
  producer/consumer threads, default blocks transfer automatically through a bounded 32-block
  central overflow list.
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
| `#clear(&r)` | Reset a `region` while keeping its primary backing block (panics with `[<label>]` if pinned; compile error if active in current `in` scope); also empties `[..]T` and `map[K]V` |
| `#adopt(&outer, &inner)` | O(1) splice of `inner`'s blocks onto `outer`, leaving `inner` empty (propagates `zero_on_exit: true` if set on `inner`) |

Every `#alloc` either succeeds or panics (like an out-of-bounds index) when a fixed buffer is
full, a `limit` is reached, a size overflows, or the OS refuses memory. Use `#try_alloc` when a
caller needs to recover from exhaustion or oversized inputs without panicking (for example under a
per-request `limit:` or inside a stack-backed fixed region).

## Growing data and patterns

- **Dynamic arrays (`[..]T`) and hash maps (`map[K]V`):** built-in, `nocopy` containers bound to
  the region where they first allocate. Small container tables reuse an 8-bucket power-of-two free
  list (`64 B .. 8 KiB`) on Stream B; on 64-bit OS targets (when `zero_on_exit` is false),
  containers crossing 16 KiB graduate to their own 64 MiB virtual lane inside the region's single
  64 GiB virtual mapping (zero copies and zero syscalls as they grow). See [collections](collections.md).
- **Stable element addresses:** use a chunk list (`core/container/chunk`) when elements must never
  move.
- **Per-frame double buffering:** keep two `region` handles (`current`, `previous`), swap them
  each frame, and `#clear(&current)` so last frame's data stays readable for one more frame.
- **Individual deletion with reuse:** use an intrusive free list (`core/container/list`, where
  `free_pop` returns `*T!` and falls back to `#alloc(Particle)` when empty) or generation-checked
  pools (`core/container/pool`, `core/container/slot_map`). Pooled entities that own
  variable-sized data can carry a `mem: region` field, which auto-releases when `pool.remove`
  clears the slot.

```dyn
spark := list.free_pop(&state.first_free) catch #alloc(Particle)
#init(spark)
spark.life = 30
list.free_push(&state.first_free, spark)
```

## Handles

Regions own memory. Everything else that must be cleaned up—files (`fs.File`), directories
(`fs.Directory`), watchers (`fs/watch.Watcher`), connections and listeners (`net.Connection`,
`net.Listener`), child processes and pipes (`process.Child`, `process.Pipe`), event queues and
wakers (`event.Queue`, `event.Waker`), threads, loaded libraries, and provider objects—is an OS
resource handle declared as a `nocopy struct`.

- Because OS handles are `nocopy`, copying one by value is a compile error, preventing accidental
  aliases and double-closes. Borrow a handle by passing `&handle` (`*T` or `*const T`), and
  transfer ownership explicitly with `#take(&handle)` (which zeroes the old variable).
- Register `defer` right after a successful open (for example `defer fs.close(&file)`).
  `close(&handle)` clears the variable before returning—even on failure or on a moved-from/zero
  handle—so cleanup is infallible and idempotent. Never retry a failed close: the OS may already
  have reused the descriptor.
- Register native resource cleanup *inside* the `region` block (or after region creation) so LIFO
  `defer` closes the native handle before its backing region ends. `dyn vet` warns when a `defer`
  registered *before* a `region` references a handle initialized inside that `region`.

## What each result borrows

| Result | Storage that must stay alive |
| --- | --- |
| String trim, strip and scanner views (`core/bytes`, `core/strings`) | Input bytes |
| `#clone(s)`, `strings.join`, `strings.format`, `strings.concat`, `strings.replace`, `strings.split_owned` | Active region (self-contained) |
| `strings.split` | Active region for the slice table; input for each element (enforced by compile-time tie check) |
| `json.parse` / `json.parse_bytes` | Active region (nodes, keys, strings, and number text; self-contained) |
| `json.parse_borrowed` / `json.parse_borrowed_bytes` | Active region for nodes/escaped strings; input for unescaped strings, keys, and numbers (enforced by compile-time tie check) |
| Text and HTML template `parse` | Active region (keeps a copy of template source) |
| `strings.Builder` `bytes` / `text` | Builder storage; reacquire after mutation |
| CSV, INI and XML scanner items | Input bytes, or reader storage until the next call for streams |
| TAR entries | Archive input, or reader storage until the next call for streams |
| `io.Reader` / `io.Writer` | Callback context and its storage |
| DEFLATE, gzip and zstd decoders | Decoder state, input buffer and history or workspace |

## Inspecting and checking regions

- **`--region-stats`:** build or run with `dyn run --region-stats` (or `dyn build --region-stats`)
  to print a tab-separated table at program exit showing every labeled region's `entries`,
  `peak_bytes`, `total_bytes`, `os_maps`, `resizes`, and `allocs`.
- **`--check-memory`:** disables container free-list reuse, poisons and faults freed region pages
  and returned address-taken locals so stale accesses stop immediately. `dyn test --strict` enables
  `--check-memory` alongside `--race` and overflow checks.
- **`dyn bench --budget <file>`:** records and enforces per-benchmark `allocs/op` and `bytes/op`
  budgets so allocation regressions fail CI.
- **`dyn vet`:** statically catches region architecture, performance, and lifetime mistakes:
  - Dead `mem: region` fields, tiny `mem: region` structs inside collections, unused `in region`
    signatures, and large (`>= 1 MiB`) static globals
  - Loop-local allocations/containers leaking into outer regions, `O(N²)` loop string growth,
    missing `#reserve` in bounded `#push`/map-insert loops, and `k in m` + `m[k]` double lookups
  - Allocating, opening a `region`, or doing blocking I/O / sleep while holding a mutex lock
  - Shallow-copying pointer-bearing structs from parameters into a region
  - `zero_on_exit: true` on large regions (`>= 1 MiB`), combined with `huge_pages: true`, with
    large `#reserve` (`> 16 KiB`) containers inside, or on process-lifetime regions in `main()`
  - Redundant `small_pages: true`, no-op `huge_pages: true` (`limit < 2 MiB` or fixed/`from:`
    sub-regions), contradictory `block > limit`, and oversized (`>= 64 KiB`) stack buffers backing
    fixed regions
  - `defer` registered *before* a `region` referencing a local initialized inside that `region`
  See [tools](tools.md).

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
