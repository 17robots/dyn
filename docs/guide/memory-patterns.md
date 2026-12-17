# Memory patterns

Choose stack storage, a fixed-buffer `region`, a lexical OS-backed `region`, or a struct-owned
`mem: region` according to how long the data lives and what budget it needs. Measure actual usage
with `--region-stats`. Lexical regions grow automatically unless backed by a fixed buffer or given
a `limit:`.

Every Dyn block in this document is a complete program. The documentation test builds and runs them
in debug and release modes. They use the matching source compiler and SDK, not necessarily the
latest published preview.

## Fixed budgets and slice allocation

`#alloc([]T, count)` checks the size multiplication and returns a zeroed `[]T` in the active
region. A fixed-buffer `region scratch(storage[..])` performs zero OS calls and panics if
exhausted.

```dyn
const WorkspaceBytes: usize = 4 * 1024
struct Item { value: u64 }

fn main() {
  storage: [WorkspaceBytes]u8
  region scratch(storage[..]) {
    items := #alloc([]Item, 10)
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
opens an inner `region scratch(from: &out)`, and switches back with `in out { ... }` to `#clone`
or build the returned result. Everything in `scratch` is bulk-reclaimed at `}`, while the returned
value lives in `out`.

```dyn
use "heap/strings"

fn make_label(name: str) str in region out {
  region scratch(from: &out) {
    tmp := strings.format("retained: {}", name)
    _ = #alloc([]u8, 64)
    in out {
      return #clone(tmp)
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
`#clone` (or constructing them inside `in out { ... }`).

## Bounded text construction

`fmt.Buffer` is the allocation-free writer into fixed caller storage. A write that does not fit
leaves the text as it was and stops the buffer, so callers write freely and check once:
`fmt.finish` fails when anything did not fit. `io.buffer_writer(&buffer)` passes it where an
`io.Writer` is expected. To grow in the active region instead, use `strings.Builder`
(`heap/strings`). Bytes are bytes; UTF-8 validity is a separate concern.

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
use "heap/strings"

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

## Bounded growth, adoption, and struct-owned regions

`limit:` caps total backing bytes across all blocks of a region. `#adopt(&outer, &inner)` splices
`inner`'s blocks onto `outer` in O(1) time without copying, leaving `inner` empty. Struct-owned
`mem: region` fields release automatically when the struct leaves scope, is overwritten, or is
deleted from a container.

```dyn
use "heap/strings"

struct Document {
  title: str,
  lines: [..]str,
  mem: region = region(limit: 64 * 1024),
}

fn make_doc(title: str) Document {
  doc := Document{ mem: region(label: "doc", limit: 64 * 1024) }
  in doc.mem {
    doc.title = #clone(title)
    #push(&doc.lines, strings.format("header: {}", title))
    #push(&doc.lines, "body")
  }
  return #take(&doc)
}

fn main() {
  doc := make_doc("notes")
  if doc.title != "notes" || doc.lines.len != 2 { #panic("doc") }

  // Build in a staging region and splice its blocks into `target` in O(1).
  target: Document
  staging: Document
  in staging.mem {
    staging.title = #clone("staged")
  }
  #adopt(&target.mem, &staging.mem)
}
```

Exiting a `region` or calling `#clear` never closes native resources stored in reclaimed memory.
Close OS handles with `defer` inside the region block.

## Choosing existing mechanisms

- Use `#clone(val)` to copy `str`, `[]T`, `[..]T`, `map[K]V`, or plain structs into the active
  region, and views only while their backing remains valid. `strings.split` allocates the slice
  table in the active region but borrows the input bytes for each element.
- Use built-in `[..]T` and `map[K]V` for everyday dynamic lists, maps, and sets (`map[K]bool`).
- Use a pool (`heap/container/pool`), or intrusive free lists and generation handles
  (`core/container/list`, `slot_map`), for independent deletion with stable slots. Pooled structs
  owning a `mem: region` field release their region automatically on `pool.remove`.
- Keep thread context, stack, and the Thread descriptor alive and unmoved through successful join.
  Cancellation is an application protocol, not proof of completion. A failed join does not authorize
  reclamation.
- Prefer existing enum outcomes where alternatives matter. Retain useful partial I/O counts and
  native errors. A universal result type is not required.

## Diagnostics and contracts

The compiler enforces scope-depth escape checking, container-invalidation checking within a
function, `nocopy` move rules on `region`, `[..]T`, and `map[K]V`, and runtime `active_count`
pinning against clearing or destroying a borrowed `mem: region`.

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

`#alloc(T)` returns a `*T` that is zeroed and then given the type's field defaults. `#alloc(val)`
returns a `*T` initialized with `val`. `#alloc([]T, count)` returns a zeroed `[]T` with checked
size multiplication. All three allocate in the active region and panic if the region is exhausted.

## Threads

Share nothing by default. Give each thread its own `region`, and pass work between threads under a
mutex from `std/sync` or move a `nocopy` struct owning a `mem: region` through a `sync.Channel`
with `#take`. Regions are not thread-safe, so a pointer into one thread's region stays read-only
for others until the owner finishes with it. A worker returns results by writing into memory the
caller handed it, and the caller reads them after the join.
