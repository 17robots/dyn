# Memory patterns

Choose stack storage, a fixed-buffer `region`, a lexical OS-backed `region`, or a struct-owned
`mem: region` according to how long the data lives and what budget it needs. Measure actual usage
with `--region-stats`. Lexical regions grow automatically unless backed by a fixed buffer or given
a `limit:`.

Every Dyn block in this document is a complete program. The documentation test builds and runs them
in debug and release modes. They use the matching source compiler and SDK, not necessarily the
latest published preview.

## Fixed budgets and slice allocation

`#alloc_many(T, count)` checks the size multiplication and returns a zeroed `[]T` in the active
region. A fixed-buffer `region scratch(storage[..])` performs zero OS calls and panics if
exhausted.

```dyn
const WorkspaceBytes: usize = 4 * 1024
struct Item { value: u64 }

fn main() {
  storage: [WorkspaceBytes]u8
  region scratch(storage[..]) {
    items := #alloc_many(Item, 10)
    items[9].value = 42
    if items[0].value != 0 || items[9].value != 42 { #panic("array contents") }
  }
}
```

Array sizes accept integer literals, integer constants, parentheses, and checked nonnegative
arithmetic (`+`, `-`, `*`, `/`, `%`, shifts, and bitwise operators). Module constants may refer
forward to other module constants. Local constants must precede the declaration using them. Runtime
values, function calls, floating-point constants, negative intermediate results, and cycles are
rejected. This is a deliberately limited type-layout expression evaluator, not compile-time
execution. Its recursion limit is 64 and evaluation budget is 4096 expression visits.

## Scratch and retained output

A function that needs temporary memory alongside output kept by the caller declares `in region out`,
opens an inner `region scratch(from: &out)`, and switches back with `in out { ... }` to `mem.clone`
or build the returned result. Everything in `scratch` is bulk-reclaimed at `}`, while the returned
value lives in `out`.

```dyn
use "core/mem"
use "core/strings"

fn make_label(name: str) str in region out {
  region scratch(from: &out) {
    tmp := strings.format("retained: {}", name)
    _ = #alloc_many(u8, 64)
    in out {
      return mem.clone(tmp)
    }
  }
}

fn main() {
  region output {
    label := make_label("ok")
    if label != "retained: ok" { #panic("retained output") }
  }
}
```

The compiler enforces that values allocated in `scratch` cannot escape to `output` without
`mem.clone` (or constructing them inside `in out { ... }`).

## Bounded text construction

`fmt.Buffer` is the allocation-free writer into fixed caller storage. A write that does not fit
leaves the text as it was and stops the buffer, so callers write freely and check once:
`fmt.finish` fails when anything did not fit. `io.buffer_writer(&buffer)` passes it where an
`io.Writer` is expected. To grow in the active region instead, use `strings.Builder`
(`core/strings`). Bytes are bytes; UTF-8 validity is a separate concern.

```dyn
use "core/fmt"
use "core/bytes"

fn main() {
  storage: [8]u8
  text := fmt.buffer(storage[..])
  fmt.write(&text, "hello")
  fmt.write(&text, " world")
  if !fmt.overflowed(&text) { #panic("capacity") }
  if !bytes.equal(fmt.bytes(&text), "hello") { #panic("failure changed text") }
  fmt.clear(&text)
  fmt.write(&text, "again")
  _ = fmt.finish(&text) catch { #panic("reuse") }
}
```

## Formatting into regions and frames

`strings.format(template, ...)` writes formatted text into the active region using the
`console.print` template language. Collect pieces in a built-in `[..]str` and call
`strings.join(parts[..], sep)` for one final allocation. For per-frame work where last frame's output must
stay readable for one more frame, keep two `region` handles and swap and `#clear` them each frame:

```dyn
use "core/strings"

struct FrameState {
  current: region,
  previous: region,
}

fn main() {
  state: FrameState
  for frame in 0..3 {
    older := #take(&state.previous)
    state.previous = #take(&state.current)
    state.current = #take(&older)
    #clear(&state.current)
    in state.current {
      parts: [..]str
      #push(&parts, strings.format("frame {}", frame))
      #push(&parts, "ok")
      line := strings.join(parts[..], ": ")
      if line.len == 0 { #panic("join") }
    }
  }
}
```

## Bounded growth and struct-owned regions

`limit:` caps total backing bytes across all blocks of a region. Struct-owned
`mem: region` fields move in O(1) via `#take` and release automatically when the struct leaves scope, is overwritten, or is
deleted from a container.

```dyn
use "core/mem"
use "core/strings"

struct Document {
  title: str,
  lines: [..]str,
  mem: region,
}

fn make_doc(title: str) Document {
  doc := Document{ mem: region(label: "doc", limit: 64 * 1024) }
  in doc.mem {
    doc.title = mem.clone(title)
    #push(&doc.lines, strings.format("header: {}", title))
    #push(&doc.lines, "body")
  }
  return #take(&doc)
}

fn main() {
  doc := make_doc("notes")
  if doc.title != "notes" || doc.lines.len != 2 { #panic("doc") }

  // Build in a staging struct and transfer ownership in O(1) with #take.
  staging: Document
  in staging.mem {
    staging.title = mem.clone("staged")
  }
  target := #take(&staging)
  if target.title != "staged" { #panic("staged") }
}
```

Exiting a `region` or calling `#clear` never closes native resources stored in reclaimed memory.
OS handles (`fs.File`, `fs.Directory`, `net.Connection`, `net.Listener`, `process.Child`,
`process.Pipe`, `event.Queue`, `event.Waker`, etc.) are `nocopy struct` values: pass `&h`, move
them with `#take(&h)`, and close them with `defer` inside the region block.

## Putting it all together: multi-tier lifetimes and background loading

Long-lived interactive apps (browsers, editors, servers) combine all four lifetime tiers in one
program:

1. **App region (`region app`):** owns the entity registry (`pool.Pool<Tab>` with generation-checked
   handles) and channels.
2. **Per-entity `mem: region` (`Tab`):** holds tab-scoped metadata (history) across navigations;
   auto-releases on `pool.remove`.
3. **Nested per-document `mem: region` (`Document`):** holds one loaded page with its own `limit:`;
   overwriting `tab.doc = #take(&next)` frees the entire old page in O(1), and moving `LoadedPage`
   over a `sync.Channel<LoadedPage>` transfers ownership across threads without copying or locks.
4. **Per-frame stack scratch (`region frame(buf[..])`):** zero OS calls for transient render text.

```dyn
use "core/container/pool"
use "core/mem"
use "core/strings"
use "std/sync"
use "std/thread"

struct Document {
  url: str,
  lines: [..]str,
  mem: region,
}

struct Tab {
  history: [..]str,
  doc: Document,
  mem: region,
}

struct LoadedPage {
  tab: pool.Handle,
  doc: Document,
}

struct FetchJob {
  live_tab: pool.Handle,
  closed_tab: pool.Handle,
  done: *const sync.Channel<LoadedPage>,
}

fn load_page(url: str, count: usize) Document {
  doc := Document{ mem: region(label: url, limit: 64 * 1024) }
  in doc.mem {
    doc.url = mem.clone(url)
    #reserve(&doc.lines, count)
    for i in 0..count {
      // Throwaway parse/format scratch is reclaimed each iteration.
      region scratch {
        draft := strings.format("{}#{}", url, i + 1)
        in doc.mem {
          #push(&doc.lines, mem.clone(draft))
        }
      }
    }
  }
  return #take(&doc)
}

fn fetch_worker(job: FetchJob) {
  defer sync.close(job.done)

  // First load targets a still-open tab; second targets a tab closed while loading.
  live_doc := load_page("https://example.com/next", 3)
  live_msg := LoadedPage{ tab: job.live_tab, doc: #take(&live_doc) }
  sync.send(job.done, #take(&live_msg)) catch { return }

  stale_doc := load_page("https://example.com/closed", 2)
  stale_msg := LoadedPage{ tab: job.closed_tab, doc: #take(&stale_doc) }
  sync.send(job.done, #take(&stale_msg)) catch { return }
}

fn main() {
  region app {
    tabs := pool.make<Tab>(8)
    done := sync.channel<LoadedPage>(4)

    // Open two tabs with initial documents.
    t1 := Tab{ mem: region(label: "tab1", limit: 16 * 1024), doc: load_page("https://example.com/start", 1) }
    in t1.mem { #push(&t1.history, mem.clone("https://example.com/start")) }
    h1 := pool.add(&tabs, #take(&t1)) catch { #panic("add t1") }

    t2 := Tab{ mem: region(label: "tab2", limit: 16 * 1024), doc: load_page("https://example.com/temp", 1) }
    in t2.mem { #push(&t2.history, mem.clone("https://example.com/temp")) }
    h2 := pool.add(&tabs, #take(&t2)) catch { #panic("add t2") }

    // Close tab 2 right away: auto-releases both t2.doc.mem and t2.mem.
    // Removing a stale handle a second time is a safe no-op (not a double free).
    pool.remove(&tabs, h2)
    pool.remove(&tabs, h2)

    job := FetchJob{ live_tab: h1, closed_tab: h2, done: done }
    scope := thread.scope()
    defer thread.scope_join(&scope)
    thread.scope_spawn(&scope, fetch_worker, job, thread.SpawnOptions{}) catch {
      #panic("spawn")
    }

    applied: usize = 0
    dropped_stale: usize = 0
    for {
      msg := sync.receive(done) catch { break }
      tab := pool.get_ref(&tabs, msg.tab) catch {
        // Tab closed while loading: `msg.doc.mem` auto-releases cleanly at `continue`.
        dropped_stale += 1
        continue
      }
      // Atomic navigation: overwriting `tab.doc` releases the entire old page in O(1).
      tab.doc = #take(&msg.doc)
      in tab.mem {
        #push(&tab.history, mem.clone(tab.doc.url))
      }
      applied += 1
    }
    thread.scope_join(&scope)

    if applied != 1 || dropped_stale != 1 { #panic("channel handoff") }

    // Per-frame render in a stack-backed scratch region (zero OS calls).
    tab := pool.get_ref(&tabs, h1) catch { #panic("live tab") }
    if tab.history.len != 2 || tab.doc.lines.len != 3 { #panic("tab state") }
    frame_buf: [512]u8
    region frame(frame_buf[..]) {
      summary := strings.format("{} ({} lines)", tab.doc.url, tab.doc.lines.len)
      if summary != "https://example.com/next (3 lines)" { #panic("frame render") }
    }
  }
}
```

## Choosing existing mechanisms

- Use `mem.clone(val)` to copy `str`, `[]T`, `[..]T`, `map[K]V`, or plain structs into the active
  region, and views only while their backing remains valid. `strings.split` allocates the slice
  table in the active region but borrows the input bytes for each element.
- Use built-in `[..]T` and `map[K]V` for everyday dynamic lists, maps, and sets (`map[K]bool`).
- Use a pool (`core/container/pool`), or intrusive free lists and generation handles
  (`core/container/list`, `core/container/slot_map`, whose pops and lookups return `*T!`), for
  independent deletion with stable slots. Pooled structs owning a `mem: region` field release
  their region automatically on `pool.remove`.
- Keep thread context, stack, and the Thread descriptor alive and unmoved through successful join.
  Cancellation is an application protocol, not proof of completion. A failed join does not authorize
  reclamation.
- Use plain `T!E` error enums and paren-free unions (`T!A | B`) everywhere; small `T!E` results
  (<= 24 bytes on 64-bit targets) return in registers. Retain useful partial I/O counts and native
  errors rather than wrapping them in an extra error layer.

## Diagnostics and contracts

The compiler enforces scope-depth escape checking, container-invalidation checking within a
function, `nocopy` move rules on `region`, `[..]T`, `map[K]V`, and `nocopy struct` OS handles, and
runtime `active_count` pinning against clearing or destroying a borrowed `mem: region`.

Run `dyn vet` to catch region performance traps (dead `mem: region` fields, unused `in region`
annotations, loop-local allocations in outer regions, `#push` loops missing `#reserve`, and double
map lookups). Run with `--region-stats` to inspect per-region entry counts, peak bytes, total
bytes, OS mappings, and resizes, and `--check-memory` (or `dyn test --strict`) to fault stale
accesses immediately.

`dyn docs MODULE --json` includes optional `contracts` summaries from adjacent comments labelled
`Ownership:`, `Invalidation:`, `Allocation:`, `Failure:`, and `Thread safety:`. Each summary
occupies one line. Full comments remain in `source_comments`. These are author contracts, not
compiler proofs; missing fields mean unspecified, not safe or allocation-free.

## Typed region allocation

`#alloc(T)` returns a `*T` that is zeroed and then given the type's compile-time field defaults.
`#alloc_many(T, count)` returns a zeroed `[]T` with checked size multiplication (bulk elements stay
zero with no hidden init loop). Both allocate in the active region and panic on OOM or region limit;
use `#try_alloc(T) -> *T!` and `#try_alloc_many(T, count) -> []T!` when handling exhaustion.

## Threads

Share nothing by default. Give each thread its own `region`, and pass work between threads under a
mutex from `std/sync` or move a `nocopy` struct owning a `mem: region` through a `sync.Channel`
with `#take`. Regions are not thread-safe, so a pointer into one thread's region stays read-only
for others until the owner finishes with it. A worker returns results by writing into memory the
caller handed it, and the caller reads them after the join.
