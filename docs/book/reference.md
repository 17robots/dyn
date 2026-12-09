# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.71

- **Lifetime pass removed:** The compiler no longer tracks arena marks, rewinds or borrows across statements.
- **Reflection memory facts:** `TypeInfo` gains `has_pointers` and `nocopy`, both usable in `#assert`.
- **`--check-memory` replaces `--check-lifetimes`:** Debug builds with `--check-memory` never reuse rewound or released arena memory, protect and poison it, name the arena in the fault message, check thread affinity, and warn at exit about arenas that were never released.
- **Containers own their memory:** `array.Array<T>` and `map.Map<K, V>` are `nocopy` and keep an arena of their own.
- **Lookups return copies:** `map.get` returns `V!MapErr` (`NotFound`), `array.get` and `array.last` return `T!ArrayErr` (`OutOfRange`), and the address versions are `get_ref` and `last_ref`.
- **Pools match the other containers:** `pool.make<T>(capacity)` takes OS pages of the pool's own and `pool.release(&p)` gives them back; `pool.make_in<T>(arena, capacity)` takes the slots from an arena.
- **Rings and chunk lists are `nocopy`:** `ring.make<T>(storage)` replaces `ring.init(&r, storage)`, and `ring.count` is gone; use `ring.len`.
- **Naming lint:** in arrays, maps, pools and rings, `get`, `first`, `last`, `peek`, `pop` and `at` must return a copy; the address form ends in `_ref`.
- **`heap.Heap` follows the container names:** `heap.make()` (OS pages) and `heap.make_in(arena)` replace `heap.heap_pages()` and `heap.heap(arena)`; `heap.release(&h)` replaces `destroy`, and one block is given back with `heap.free` and `heap.free_array` (were `release` and `release_array`).
- **Stateful values are `nocopy`:** buffers and streams (`fmt.Buffer`, `bufio.Reader` and `Writer`, `strings.Builder`, `strings.List`, the csv, xml, tar, zip and deflate readers, `json.Writer`, `hpack.Table`), protocol state (`tls13.Session`, websocket connections, `http.Response`, `Server` and `Body`, the HTTP client pool, Redis and Postgres clients and pools), and locks (`sync.Mutex`, `Condition`, `Semaphore`, `Once`, `SpinLock`, `thread.Group`, `http.Limiter`).
- **`mem.discard_pages(bytes)`:** gives the whole pages inside `bytes` back to the OS.
- **Plain builds drop `--check-memory` bookkeeping:** the compiler folds `if` branches on the memory-check flag before pruning, so arena labels and thread checks cost nothing in builds without the flag.
- **Typed views instead of pointer casts:** `bytes.at<T>(data, offset)`, `bytes.view<T>(data)` and `bytes.of(items)` (`core/bytes`) read and write typed values in bytes with bounds and alignment checked, and reject types that hold pointers at compile time.
- **Threads share through std:** `sync.Locked<T>` keeps a value behind its mutex, reached only through `sync.acquire` and given back with `sync.release`.
- **`strings.Builder` holds its arena:** `push`, `push_byte` and `push_format` are the only appends, and `reserve(&b, capacity)` takes no arena.
- **One thread spawn:** `thread.spawn(arena, entry, &context, options)` and `thread.scope_spawn(&scope, entry, &context, options)` replace `spawn_with_size`, `run` and `scope_run`.

### Unreleased changes on main

- **Containers hold `nocopy` values:** `array.push`, `insert`, `remove`, `swap_remove` and `pop`, `map.insert` and `upsert_ref`, `ring.push` and `pop`, and `chunk.push` move their values instead of copying them, so a struct that holds an array, a builder or a lock can live in a container: `array.push(&stages, #take(&stage))`.
- **`dyn fix` knows the preview 71 names:** it rewrites `time.monotonic`, `sort.search_by`, `mem.Ref`, `push_ref` and `deref`, `thread.run`, `scope_run` and `spawn_with_size`, `pool.start`, `fiber.pool_start`, `evented.listen_with`, `postgres.pool_init`, `redis.pipeline_init`, the hash `init` calls, and the builder's `append`, `append_byte` and `reserve` (dropping the arena argument).
- **`dyn fix` leaves `deps/` alone:** in a project with `dyn.dcf`: those files belong to `dyn get` and are fixed upstream.
- **`dyn fix` respects module-wide names:** it no longer adds an import whose name a local or parameter in another file of the module already uses.
- **Enum variants named like types:** `Kind.Duration =>` in a `case` means the variant even when the module also declares a type `Duration`.
- **`dyn test --check-memory` is quiet for clean tests:** the test, bench and fuzz harness no longer leaves an arena of its own behind, so only arenas your code makes are reported.

## Language lexicon

- **Keywords (31):** `align`, `break`, `case`, `catch`, `const`, `continue`, `defer`, `distinct`, `else`, `enum`, `errdefer`, `export`, `extern`, `fail`, `false`, `fn`, `for`, `if`, `in`, `nil`, `nocopy`, `packed`, `pub`, `return`, `struct`, `thread_local`, `true`, `try`, `type`, `union`, `use`
- **Scalar & special types (19):** `any`, `bool`, `f16`, `f32`, `f64`, `i128`, `i16`, `i32`, `i64`, `i8`, `isize`, `rawptr`, `str`, `u128`, `u16`, `u32`, `u64`, `u8`, `usize`
- **SIMD vector types (14):** `f32x4`, `f32x8`, `f64x2`, `f64x4`, `i16x8`, `i32x4`, `i32x8`, `i64x2`, `i8x16`, `u16x8`, `u32x4`, `u32x8`, `u64x2`, `u8x16`
- **Builtins (28):** `#alignof`, `#asm`, `#assert`, `#bitcast`, `#cast`, `#ceil`, `#floor`, `#fma`, `#init`, `#link`, `#load`, `#max`, `#min`, `#offsetof`, `#panic`, `#reverse`, `#round`, `#sizeof`, `#slice`, `#sqrt`, `#take`, `#target`, `#trunc`, `#typeof`, `#variants`, `#volatile_load`, `#volatile_store`, `#wrapping`

See the [language reference](../guide/language.md) for exact rules.

## CLI commands

| Command | Purpose |
| --- | --- |
| `dyn check` | parse and validate module |
| `dyn fix` | apply the fixes check reports, then check |
| `dyn vet` | check module and report suspicious code |
| `dyn build` | build executable module |
| `dyn run` | build and run executable module, kept in the cache for the next run |
| `dyn FILE.dyn` | run a script: dyn FILE.dyn ARGS, or a #!/usr/bin/env dyn line |
| `dyn test` | discover and run test_* functions (including *_test.dyn) |
| `dyn bench` | discover and run bench_* benchmarks in release mode |
| `dyn fuzz` | discover and run fuzz_* targets with mutation inputs |
| `dyn fmt` | canonicalize source layout |
| `dyn docs` | print public declarations (Markdown or --json), or list/search SDK modules |
| `dyn guide` | print the guide: --brief for one page, or a topic |
| `dyn query` | export semantic program index as JSON |
| `dyn lsp` | run stdio language server |
| `dyn cache` | inspect or clean shared compilation cache |
| `dyn init` | create a starter Dyn project (or --lib) in a directory |
| `dyn get` | fetch dyn.dcf's dependencies into deps/, pinned in dyn.lock (-u updates, --offline, --check) |
| `dyn help` | show help (dyn help <command>) |
| `dyn version` | show version |

**Build and global flags (43):** `--all-targets`, `--backend`, `--board`, `--check`, `--check-memory`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-ir`, `--emit-object`, `--filter`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-check-overflow`, `--no-float`, `--no-link`, `--opt-level`, `--opt-remarks`, `--output`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--raw`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--shared`, `--strict`, `--target`, `--targets`, `--timings`, `--verbose`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **173 modules** (3,738 public declarations in the [std index](../guide/std-index.md)), split into three layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free, allocation-free (works on bare metal and Wasm) | 71 |
| `heap/` | Arena-backed, OS-free | 51 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 51 |

- **`core/`:** `core/arch`, `core/archive`, `core/bufio`, `core/bytes`, `core/container`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/fmt`, `core/grid`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/rand`, `core/reflect`, `core/semver`, `core/simd`, `core/slice`, `core/sort`, `core/sync`, `core/text`, `core/unicode`
- **`heap/`:** `heap/archive`, `heap/audio`, `heap/c`, `heap/compress`, `heap/container`, `heap/crypto`, `heap/encoding`, `heap/errors`, `heap/flags`, `heap/font`, `heap/image`, `heap/math`, `heap/mem`, `heap/net`, `heap/path`, `heap/strings`, `heap/text`, `heap/ui`, `heap/unicode`
- **`std/`:** `std/browser`, `std/console`, `std/crypto`, `std/db`, `std/dynlib`, `std/event`, `std/fiber`, `std/font`, `std/fs`, `std/net`, `std/os`, `std/process`, `std/profile`, `std/sync`, `std/terminal`, `std/testing`, `std/thread`, `std/time`

## Verified Book sample outputs

Every runnable host sample in the Book is compiled in debug and release mode and checked against these outputs:

| Sample | Verified output |
| --- | --- |
| [01-start.txt#1](chapters/01-start.txt) | `Hello, Dyn!` |
| [02-values.txt#1](chapters/02-values.txt) | `4 cells alive` |
| [03-files.txt#1](chapters/03-files.txt) | *(no output)* |
| [04-modules.txt#1](chapters/04-modules.txt) | `done 2` |
| [06-arenas.txt#1](chapters/06-arenas.txt) | `note 1, note 2, note 3` |
| [06-arenas.txt#2](chapters/06-arenas.txt) | `sub-arena: job #7 / live: client-1 / after remove: Missing` |
| [07-collections.txt#1](chapters/07-collections.txt) | `rent 90000 / books 2400 / food 2050` |
| [08-parsing.txt#1](chapters/08-parsing.txt) | `40 + 2 = 42` |
| [09-generics.txt#1](chapters/09-generics.txt) | `undo delete line 3 / then insert line 1` |
| [10-projects.txt#1](chapters/10-projects.txt) | `<h1>Fish &amp; &lt;Chips&gt;</h1> / out/fish.html` |
| [11-threads.txt#1](chapters/11-threads.txt) | `largest square 998001` |
| [11-threads.txt#2](chapters/11-threads.txt) | `1000 tickets` |
| [11-threads.txt#3](chapters/11-threads.txt) | `sum of squares = 30` |
| [12-fibers.txt#1](chapters/12-fibers.txt) | `sum=36 completed=8` |
| [14-layout.txt#1](chapters/14-layout.txt) | `header=3B version=2 flags=5 / 1.5 as hex bits = 0x3fc00000 / counter align=64B size=64B` |
| [15-simd.txt#1](chapters/15-simd.txt) | `lanes: 12 24 36 48` |
| [15-simd.txt#2](chapters/15-simd.txt) | `dot=49.5 peak=10` |
| [home/main.dyn](../site/home/main.dyn) | *(no output)* |
