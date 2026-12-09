# Memory and ownership

Dyn allocates through arenas only. There is no allocator interface, no
allocation builtin, no garbage collector and no hidden heap use in std. Caller
buffers can be stack arrays, slices carved from an arena, or foreign storage.
Native resources (files, sockets, threads, provider objects) have their own
close or join operation; resetting an arena never closes them.

This follows the grouping in Ryan Fleury's
[arena article](https://www.dgtlgrove.com/p/untangling-lifetimes-the-arena-allocator)
and the shallow error handling in his
[error article](https://www.dgtlgrove.com/p/the-easiest-way-to-handle-errors).
The names and details are Dyn's own choices.

For complete, tested programs see [memory patterns](memory-patterns.md). For
caller-buffer functions and their error reporting see
[buffer contracts](buffer-contracts.md).

## Four rules

Dyn is memory smart, not memory safe. There are no borrows, ownership
annotations or `unsafe` blocks to learn; memory stays correct when code follows
four rules:

1. **A scratch arena made in a function is released in that function,** with
   `defer` on the line after it is made.
2. **A stack value can be copied out or stored, but never its address.** Return
   or store the value; never `&local`.
3. **Do not use something after freeing what it points to.** A rewind, reset or
   release ends everything pushed into that memory.
4. **Do not use a struct after freeing its children.** A struct that points into
   an arena is done when the arena is.

```dyn
fn handle(request: *const http.Request, response: *http.Response) !io.IoErr {
  scratch := mem.arena_alloc(mem.SmallArenaBlock)
  defer mem.arena_release(scratch)              // rule 1: released where made
  page := try render(scratch, request)          // page points into scratch
  try http.respond(response, 200, page)         // used before the release: rule 3
}
```

Std is shaped so the easy code follows them. Containers own their memory and
copy text in, so `map.make` and `array.make` with `defer map.release(&m)` need
no other care. Lookups return copies (`map.get`, `array.get`); an address into
storage that moves carries `_ref` in its name (`map.get_ref`,
`map.upsert_ref`). Threads end in the scope that starts them
(`thread.parallel_for`), and shared values live behind their lock
(`sync.Locked`); see [threads](std.md#threads-channels-and-fibers).

When a rule is broken anyway, the tools say where:

- `dyn check` rejects returning a local's address, storing it in a global, and
  returning an `any` or error value that holds one.
- `dyn vet` flags a local's address stored through a parameter or into arena
  memory, a copied arena and two copies of one handle both closed.
- `--check-memory` makes rewound and released arena memory, and the
  address-taken locals of a call that returned, fault at their next use and
  never be reused, and reports arenas never released. The arena from
  `process.start()` lives until the program ends and is not reported; mark
  another whole-program arena with `mem.arena_lives_for_program(arena)`.
  `dyn test --strict` turns it on with the overflow and race checks.

### Names say the risk

The short name is the safe one. A riskier variant carries a marker, so a
reviewer sees it:

| Marker | Means | Examples |
| --- | --- | --- |
| `_ref` | Returns an address into storage the container owns; it goes stale when the container changes | `map.get_ref`, `map.upsert_ref`, `array.get_ref`, `array.last_ref` |
| `_borrowing` | Keeps pointers it does not own; what they point to must stay put | `map.make_borrowing`, `array.make_borrowing`, `sync.channel_borrowing` |
| `_unchecked` | Skips a check the plain form makes | none in std yet |

Std's lint keeps to this, and `dyn vet --raw` lists the raw code (`#slice`,
pointer casts, untagged union fields) a review should read.

## Who decides what

| Layer | Responsibility |
| --- | --- |
| Compiler | Type parameters for typed pushes, `#sizeof`/`#alignof`, the local-address and arena-copy checks |
| Std | Arenas, typed pushes, mark/rewind/reset/release; growing arrays in `heap/container/array`, intrusive free lists in `core/container/list` |
| Application | Grouping memory by how long it is needed, budgets, synchronization, cleanup order, recovery policy |

The compiler's checks are deliberately narrow. There is no borrow checker,
ownership annotation, reference counting or automatic cleanup, and a clean
`dyn check` does not prove memory safety.

## Arenas

An arena is a `*mem.Arena`: its header lives in its first backing block.
Create it explicitly and pass the pointer directly to arena functions. A nil
pointer is an inactive owner, not a lazily allocating arena.

The whole API:

| Function | What it does |
| --- | --- |
| `arena_alloc(block_size)` | An arena on OS pages that adds blocks as needed |
| `arena_from_buffer(storage)` | An arena in caller storage that never grows |
| `arena_from_zeroed(storage)` | The same, for storage known to be zero (a `push_array<u8>(...)` from OS pages): pushes skip zeroing it, so untouched pages cost no memory |
| `arena_from_source(source)` | An arena whose blocks come from a `Source` |
| `sub_arena(parent, limit)` | A recyclable sub-arena carved inside `parent`; `arena_release` returns its blocks to `parent` |
| `push<T>(arena)` | One fresh `T`: zeroed, then its field defaults |
| `push_value(arena, value)` | One `T` holding `value` |
| `push_array<T>(arena, count)` | `count` zeroed `T`s; on OS pages never handed out, the zeros are the OS's and the pages stay untouched |
| `push_bytes(arena, count)` | `count` uninitialized bytes, right at the cursor |
| `try_push<T>`, `try_push_value`, `try_push_array<T>`, `try_push_bytes` | The same, failing with `mem.AllocErr` instead of panicking |
| `arena_mark` / `arena_rewind` | Take back everything pushed after a mark |
| `arena_reset` | Take back everything |
| `arena_release` | Return the blocks; the arena is gone |
| `arena_used` | Bytes pushed, padding included, headers excluded |
| `arena_room` | The largest push that cannot run out |

- `mem.arena_alloc(block_size)` reserves the first block and adds blocks when
  needed. Earlier allocations do not move. `arena_alloc(0)` selects the target
  default: 64 GiB per block on 64-bit hosts, 4 MiB on wasm32, and 1 MiB on
  bare-metal targets. Host pages generally cost physical memory when touched;
  wasm32 obtains backed linear memory immediately.
- Each block reserves `mem.ArenaHeader` (160 bytes) for its header.
  `mem.arena_from_buffer(storage)` also consumes up to 15 initial bytes to
  align the header. To guarantee a given payload capacity with arbitrarily
  aligned caller storage, provide payload size plus
  `mem.ArenaBufferOverhead` (175 bytes). Smaller buffers that cannot hold the
  aligned header panic, including empty buffers.
- Buffer arenas borrow their storage and never add blocks or fall back to OS
  allocation. After release, call `arena_from_buffer` again before reusing
  the buffer as an arena.
- Marks bracket temporary allocations. Rewind releases blocks added after the
  mark and reclaims later allocations in the remaining block. Reset rewinds
  to the empty first block.
- Release returns all owned blocks or clears a borrowed header. It invalidates
  the arena pointer and all its allocations. Release an owner once; a second
  release through a stale owned pointer is invalid. Releasing nil is harmless.

### Block sources

A `mem.Source` says where an arena's blocks come from, how big each one is
(`block_size`, zero for the default) and how many backing bytes all of them
may use (`limit`, headers included, zero for no cap):

- `mem.pages(limit)` takes OS pages. `arena_alloc` is
  `arena_from_source(pages(0))` with a block size.
- `mem.within(parent, limit)` carves 64 KiB blocks from another arena and
  recycles them back to `parent` when the child arena rewinds or is released,
  so later sub-arenas reuse the same memory without growing `parent` or
  calling the OS. `mem.sub_arena(parent, limit)` is the shorthand for
  `mem.arena_from_source(mem.within(parent, limit))`. Rewinding or resetting
  `parent` past a child invalidates that child and everything pushed into it.
- Your own source sets `take` (return a 16-byte aligned block of at least the
  asked size, or an empty slice) and, optionally, `give` (take one back on
  rewind or release). A static region on a microcontroller or a pool of fixed
  blocks fits here.

```dyn
root := mem.arena_alloc(mem.GiB)
defer mem.arena_release(root)
permanent := mem.arena_from_source(mem.within(root, 512 * mem.MiB))
frame := mem.arena_from_source(mem.within(root, 256 * mem.MiB))
scratch := mem.arena_from_source(mem.within(root, 256 * mem.MiB))
```

Keep application state in `permanent`, reset `frame` once per loop or request,
and rewind `scratch` around temporary work.

### Running out

Every `push*` either succeeds or stops the program, like an index out of range.
A fixed buffer that is full, a limit that is reached, a source with no more
memory and a size that overflows all panic with a message that says which.
Size each arena for its work.

Where running out is an expected outcome, such as a fixed buffer sized for
typical input, use the `try_push*` forms. They fail with `mem.AllocErr`
(`OutOfMemory`, `Overflow` or `InvalidAlignment`) instead:

```dyn
fn remember(arena: *mem.Arena, count: usize) []u64!mem.AllocErr {
  return try mem.try_push_array<u64>(arena, count)
}
```

Bounds checks, invalid rewinds and broken layout preconditions panic too.

### Bounding work

To reject one oversized request and keep running, check its size before
starting, then give the work an arena whose limit fits it:

```dyn
fn handle(server: *mem.Arena, request: []const u8) bool {
  if request.len > MaxRequest {
    return false // reject before starting
  }
  mark := mem.arena_mark(server)
  defer mem.arena_rewind(server, mark)
  scratch := mem.arena_from_source(mem.within(server, RequestBudget))
  // ... parse and respond using scratch ...
  return true
}
```

Size `RequestBudget` from the largest input you accept. Std parsers and
encoders size their output from the input, so a checked input size bounds
their memory.

### Partial output on failure

Failure rollback belongs to each function's contract. Some std producers
rewind on failure; others retain partial output. If a caller needs transactional
behavior regardless of the callee, take `mem.arena_mark` before the call and
rewind on failure. Rewinding also releases later backing blocks.

### Growing contiguous data

`heap/container/array` grows a typed array on an arena, and
`strings.Builder` (`heap/strings`) grows bytes, to twice the size when full. Storage that is
the arena's newest push grows in place when its block has room; otherwise it
moves to new storage, and the old storage stays in the arena until a rewind or
reset. An array or builder alone on its arena therefore never leaves copies
behind. Pointers into the old storage do not follow a move. For elements that
must never move, use a chunk list (`heap/container/chunk`).

### Other patterns

- Data that must survive exactly one frame lives in one of two arenas that
  swap each frame: reset the older one and make it current.
- Individual objects are reused through an intrusive free list: the struct
  carries `free_next`, and `list.free_push` / `list.free_pop` move nodes on and
  off it. Freed nodes stay in the arena until it is reset.

  ```dyn
  spark := list.free_pop(&state.first_free, &nil_particle)
  if spark == &nil_particle {
    spark = mem.push<Particle>(arena)
  } else {
    #init(spark)
  }
  spark.life = 30
  list.free_push(&state.first_free, spark)
  ```
- `heap/container/pool` keeps values deleted one by one behind
  generation-checked handles: `get` on a removed handle fails with
  `Missing`. `core/container/slot_map` does the same for a slot array you
  lay out yourself. See [collections](collections.md).

## Handles

Arenas are the only owners of memory. Everything else that must be cleaned up,
such as files, sockets, child processes, threads, watchers, loaded libraries and
TLS objects, is a handle: a plain value naming an outside resource, as in C,
Go or Odin. Copy a handle freely; close it once.

- `close(&handle)` for OS resources clears that variable before returning,
  even on failure, so a second close of the same variable does nothing.
  Never retry a failed close: the OS may already have reused the descriptor.
- Other copies keep the old number. Closing one of them too, or using it
  after the close, reaches whatever the system opened next under that number.
  Decide which variable closes the handle, usually with `defer` right after
  a successful open, and pass `*T` to code that only uses it.
- `dyn vet` warns about the obvious case: a variable copied with `=` and
  both copies then passed to the same function, as in
  `copy := file`, `fs.close(&file)`, `fs.close(&copy)`.

## When memory goes away

A slice or pointer borrows storage; copying it never keeps the storage around.

- Rewind invalidates everything pushed after the mark, reset invalidates
  everything in the arena, and release invalidates everything backed by it.
- A stack-backed arena ends with its stack array, and a child arena ends when
  its parent's allocation does.
- Share an arena by passing its pointer. The pointer-based API does not enforce
  uncopiability: explicitly copying `arena.*` still copies the header and breaks
  ownership and allocation bookkeeping. Never copy or reconstruct live headers.
- Arenas are not thread-safe. Synchronize when sharing one.
- Pointers carry no bounds and no owner. Bounds checks protect slices, and nil
  and alignment checks protect dereferences; `--check-memory` finds a use after
  a rewind, reset or release.

### Scratch and retained output

A function that needs temporary memory plus output the caller keeps takes
two arenas: `output` for the result and `scratch` for the work. The scratch
arena must not share backing with the output. Rewind scratch to a mark taken
on entry, and never return scratch data. When the output size can be bounded,
take a caller slice instead.

A numeric mark is not a generation-checked token: do not reuse marks across
reset or release, or with another arena.

### What each result borrows

| Result | Storage that must stay alive |
| --- | --- |
| String trim, strip and scanner views | Input bytes |
| `strings.clone` / `join` / `format` | Output arena |
| `strings.split` | Arena for the slice table, and the input for each element |
| JSON `parse` | Arena for nodes and decoded strings; input for number text |
| Text and HTML template `parse` | Output arena, which keeps a copy of the template source |
| Builder `bytes` | Builder storage; changes with mutation |
| CSV, INI and XML scanner items | Input bytes, or reader storage until the next call for streams |
| TAR entries | Archive input, or reader storage until the next call for streams |
| `io.Reader` / `io.Writer` | Callback context and its storage |
| DEFLATE, gzip and zstd decoders | Decoder state, input buffer and history or workspace |

Release native resources before invalidating storage that holds their owners or
callback contexts, and join threads before reclaiming their stacks.

## Inspecting arenas

`mem.arena_used(arena)` counts the bytes pushed across every block, padding
included and headers excluded. To track a peak, read it where the work ends,
before the reset.

Setting `arena.poison_on_rewind = true` fills reclaimed bytes in the retained
block with `0xDD` on rewind and reset. Later blocks are released. Poisoning
exposes some stale reads at the cost of touching those bytes; it does not make
stale pointers safe.

To find stale pointers, run `dyn vet`, which reports a view used after a
rewind, reset or release it can see, and build with `--check-memory`,
which makes rewound pages and released blocks fault. See
[debugging](debugging.md#stale-memory).

## Cleanup failures

Arena cleanup is infallible at the API boundary: `arena_release` and
`arena_rewind` return no status and panic if an underlying
memory release fails. Dyn has no panic recovery, so callers cannot retry that
failure. Earlier successful block releases remain done. A panic during deferred
cleanup aborts the remaining cleanup.

Thread join is different: returned native errors retain the owner for retry.
Keep the thread, context, and stack alive until a successful join. On Linux,
releasing an owned stack uses `arena_release`, so a memory-release failure
panics instead of returning a join error.

## WebAssembly

On `wasm32-browser` and `wasm32-wasi`, owned arenas get pages through
`memory.grow`. Page splitting, reuse and coalescing live in `heap/mem`. Released
memory is reused within the instance but linear memory never shrinks. Any growth
can detach JavaScript typed-array views, so rebuild them after allocating.
