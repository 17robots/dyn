# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.92

- **Safe-by-default security model & `#raw` opt-in (`src/sema.c`, `src/sema_ties.c`, `src/sema_regions.c`, `src/ast_compact_declarations.c`, `src/parser_source.c`, `core/`, `std/`):** - Gate low-level operations behind line-1 `#raw` with zero new keywords and zero runtime overhead: raw pointer `#cast`/`#bitcast`, `#slice`, `#cast(rawptr, *const T)`, untagged `union` reads, `extern fn`/vars, `export fn`, `#link`, `#asm`, `#volatile_load`/`#volatile_store`, `#no_race_check`, and `*_raw` thread-spawn APIs.
- **SDK deduplication (`std/net/tls`, `std/fs`, `std/thread`, `vendor/openssl/tls`):** - Promote pure-Dyn TLS 1.3 (`std/net/tls13`) to `std/net/tls` (zero C dependencies, TLS 1.3 only) and move the OpenSSL 3 adapter to `vendor/openssl/tls`.
- **Comptime codecs & multi-domain SDK expansion (`core/`, `std/`, `vendor/`):** - Add 7 zero-reflection `#for`/`#meta` comptime codecs under `core/encoding/`: `cbor`, `msgpack`, `toml`, `csv`, `protobuf`, `binary`, and `xml`, and wire `core/net/grpc` framing/status to `protobuf.marshal<T>`/`unmarshal<T>`.
- **Language & surface cleanup (`src/`, `runtime/`, `core/`, `tools/`):** - Remove `distinct type` (use a single-field `struct` / `nocopy struct`), `TypeInfo.underlying_id`, `f16` scalar type (use `u16` storage + explicit conversion), `packed struct` bitfields (`field: T : W`; use packed integer fields with explicit shifts/masks), `#reverse` (use condition loops), `#adopt` (use struct-owned `mem: region` with O(1) `#take` or `in out { #clone(...) }`), narrow/256-bit SIMD types (keeping the 10 standard 128-bit vector types), `small_pages` / `huge_pages` region options, and legacy no-op CLI flags (`--backend`, `--no-lto`, `--check-overflow`).
- **Unified SSA backend across debug, release, and all targets (`src/backend/`):** - Replace `driver.c`'s parallel tree IR walker with a unified zero-phi, block-local fast debug SSA path (`ssa_debug_allocate`), deleting `allocation.inc`, `vector.inc`, and ~3,000+ lines of duplicate emitter code across 64-bit and 32-bit targets.
- **Full-pipeline compiler speedups (`src/`):** - Table-driven `lex_cc` lexer fast paths (`parser.c`), parallelized AST `body_merge` (`ast_compact_declarations.inc`), O(1) open-addressed `ModuleInterface` declaration lookup (`module.c`), parallelized sema tie-inference iterations (`sema_ties.inc`), iterative `reachable_expression` (`ir_reachability.inc`), parallelized `scalar optimization` (`native_opt.c`), lifted thread-pool caps (`pool.c`), and a `sema_parallel.inc` rollback zero-length `memcpy` UB fix.
- **Release codegen & IPA runtime optimizations (`src/backend/ssa.inc`, `src/native_opt.c`, `src/backend/driver.c`):** - Whole-program IPA summaries for `readonly_fn`, `nonnull_params` (with natural struct/enum alignment and root reachability), and `nonnull_fields` (eliminating redundant pointer-field null/alignment checks and exposing dereferenceable pointer roots).
- **Modular C11 compiler architecture & zero-`.inc` build (`src/`, `tools/build.py`):** - Eliminate all `.inc` files across `src/` and `src/backend/` (splitting `ssa.inc` into phase/target `.c` translation units with `-MMD -MF` incremental depfiles and LTO release builds), shrink `SsaValue` from 64 to 32 bytes (`_Static_assert`) with intrusive `SsaValLink` lists and `SsaOpInfo` metadata, decouple register allocation via static `SsaTarget` descriptors, and add a structural `ssa_verify()` invariant checker (`DYN_VERIFY_SSA=1`).
- **Built-in `dyn bind` & `dyn sandbox` with zero-Python `bin/` install (`src/bind.c`, `src/bind_pp.c`, `src/sandbox.c`, `tools/install.py`):** - Replace `tools/dyn-bind.py`, `tools/dyn-sandbox.py`, and `tools/dyn-query.py` with built-in C11 subcommands (`dyn bind` with pure-C11 preprocessor, 128-bit const-expr evaluator, recursive-descent parser, and `--verify-layout`/`--run-layout`; `dyn sandbox` with Linux Bubblewrap + `libseccomp` fail-closed isolation and SHA-256 digests).
- **Stage 3–6 SSA optimizations, SROA, AVX2/VEX codegen, cross-target parity, JSONL speedups & hardening (`src/`, `src/backend/`, `runtime/`, `core/encoding/json/`, `core/parse/`):** - Add dominator-tree scoped GVN with commutative/comparison canonicalization, Wegman–Zadeck SCCP (`ssa_sccp.c`), multi-block Scalar Replacement of Aggregates (`ssa_sroa.c`) promoting non-escaping local structs into SSA registers across loops/branches, nested mutually-inductive downward phi bounds proving (`ssa_prove.c`), bitwise-OR/AND impossibility folds, 4× unroll-and-jam (`ssa_jam`), cold-call regalloc eviction fallback, FP two-address coalescing & caller-saved-first `SsaTarget` ordering, 3-address `lea`, direct-destination FMA (`vfmadd213`/`231`), 3-address VEX scalar/SIMD FP, AVX2 256-bit `axpy`/`svector`/FP-reduction `vloops`, shift-overflow unsigned pow2 `SO_MULO`/`SO_MULH` lowering, SSE2 64 B/iter + AVX2 128 B/iter + fast small-tail `SO_FILLMEM`, SIB shift-scale folding, loop-top latch rotation, shared-accumulator self-inlining, nested dead-hole register sharing, post-SIMD bounds-check coalescing, and jumbo (>= 8 MiB) THP retention in `runtime_pages` (`0.60×` geomean vs Clang `-O3` and `0.70×` vs GCC `-O3` across the 10-workload O3 benchmark suite, beating/matching GCC `-O3` on 10/10, and ~`1.02×` GCC `-O3` on `hashmap` and custom `quicksort`).

## Language lexicon

- **Keywords (32):** `align`, `break`, `case`, `catch`, `const`, `continue`, `defer`, `else`, `enum`, `errdefer`, `export`, `extern`, `fail`, `false`, `fn`, `for`, `if`, `in`, `map`, `nil`, `nocopy`, `packed`, `pub`, `region`, `return`, `struct`, `thread_local`, `true`, `try`, `type`, `union`, `use`
- **Scalar & special types (20):** `any`, `bool`, `cstr`, `f32`, `f64`, `i128`, `i16`, `i32`, `i64`, `i8`, `isize`, `rawptr`, `region`, `str`, `u128`, `u16`, `u32`, `u64`, `u8`, `usize`
- **SIMD vector types (10):** `f32x4`, `f64x2`, `i16x8`, `i32x4`, `i64x2`, `i8x16`, `u16x8`, `u32x4`, `u64x2`, `u8x16`
- **Builtins (55):** `#alignof`, `#alloc`, `#asm`, `#assert`, `#bitcast`, `#case`, `#cast`, `#ceil`, `#clear`, `#clone`, `#clz`, `#ctz`, `#delete`, `#floor`, `#fma`, `#for`, `#if`, `#init`, `#link`, `#load`, `#max`, `#meta`, `#metaof`, `#min`, `#no_race_check`, `#offsetof`, `#panic`, `#pop`, `#popcnt`, `#push`, `#race_sync`, `#raw`, `#reserve`, `#round`, `#simd_eq`, `#simd_le`, `#simd_lt`, `#simd_max`, `#simd_min`, `#simd_movemask`, `#simd_shuffle`, `#sizeof`, `#slice`, `#sqrt`, `#take`, `#target`, `#tie`, `#trunc`, `#try_alloc`, `#typeof`, `#upsert`, `#variants`, `#volatile_load`, `#volatile_store`, `#wrapping`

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
| `dyn init` | create a starter Dyn project (--lib or --web) in a directory |
| `dyn get` | fetch dyn.dcf's dependencies into deps/, pinned in dyn.lock (-u updates, --offline, --check) |
| `dyn bind` | generate Dyn FFI declarations from a C11 header (-I, -D, --report, --verify-layout) |
| `dyn sandbox` | compile and run a source file in a Linux Bubblewrap + seccomp sandbox |
| `dyn help` | show help (dyn help <command>) |
| `dyn version` | show version |

**Build and global flags (54):** `--all-targets`, `--board`, `--budget`, `--callers`, `--check`, `--check-memory`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-c`, `--emit-header`, `--emit-ir`, `--emit-object`, `--file`, `--filter`, `--fp-contract`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-check-overflow`, `--no-float`, `--no-link`, `--no-pie`, `--opt-level`, `--opt-remarks`, `--output`, `--pie`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--raw`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--seed`, `--shared`, `--strict`, `--symbol`, `--target`, `--targets`, `--timings`, `--update`, `--verbose`, `--watch`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **182 modules** (4,293 public declarations in the [std index](../guide/std-index.md)), split into two layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free portable Dyn (works on bare metal and Wasm; allocating fns declare `in region`) | 131 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 51 |

- **`core/`:** `core/arch`, `core/archive`, `core/audio`, `core/bufio`, `core/bytes`, `core/c`, `core/compress`, `core/container`, `core/control`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/flags`, `core/fmt`, `core/font`, `core/grid`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/path`, `core/rand`, `core/reflect`, `core/semver`, `core/sim`, `core/simd`, `core/slice`, `core/sort`, `core/strings`, `core/sync`, `core/text`, `core/ui`, `core/unicode`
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
| [06-arenas.txt#2](chapters/06-arenas.txt) | `sub-region: job #7 / live: client-1 / after remove: Missing` |
| [07-collections.txt#1](chapters/07-collections.txt) | `rent 90000 / books 2400 / food 2050` |
| [08-parsing.txt#1](chapters/08-parsing.txt) | `40 + 2 = 42` |
| [09-generics.txt#1](chapters/09-generics.txt) | `undo delete line 3 / then insert line 1` |
| [10-projects.txt#1](chapters/10-projects.txt) | `<h1>Fish &amp; &lt;Chips&gt;</h1> / out/fish.html` |
| [11-threads.txt#1](chapters/11-threads.txt) | `largest square 998001` |
| [11-threads.txt#2](chapters/11-threads.txt) | `1000 tickets` |
| [11-threads.txt#3](chapters/11-threads.txt) | `loaded home (2 lines) / loaded docs (3 lines) / 2 pages, 5 lines` |
| [11-threads.txt#4](chapters/11-threads.txt) | `sum of squares = 30` |
| [12-fibers.txt#1](chapters/12-fibers.txt) | `sum=36 completed=8` |
| [14-layout.txt#1](chapters/14-layout.txt) | `header=3B version=2 flags=5 / 1.5 as hex bits = 0x3fc00000 / counter align=64B size=64B` |
| [15-simd.txt#1](chapters/15-simd.txt) | `lanes: 12 24 36 48` |
| [15-simd.txt#2](chapters/15-simd.txt) | `dot=49.5 peak=10` |
| [home/main.dyn](../site/home/main.dyn) | *(no output)* |
