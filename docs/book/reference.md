# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.91

- **Language & parser cleanups (`src/parser.c`, `src/parser_source.inc`, `src/sema.c`, `src/sema_errors.inc`, `src/diagnostic.c`):** - Make `if` and `case` statement-only and remove `break value` (`break` only exits loops), keeping `call() catch fallback` for value substitution and `call() catch err { ... }` for error handling and control-flow exit.
- **Two-root SDK (`core/` + `std/`), safe containers, `nocopy` handles, and unified iterators (`core/`, `std/`):** - Merge `heap/` into `core/` and delete `heap/errors`, leaving `core/` for pure portable Dyn (with allocation tracked per function via `in region` and unused functions DCE'd) and `std/` for OS/browser APIs; all 116 `core/` modules type-check on bare-metal targets (`riscv64-none`, `riscv32-none`, `thumbv7em-none`).
- **Packed multi-register `T!E` return ABI (`src/backend/driver.c`, `src/backend/ssa.inc`, `src/backend/ssa_cache.inc`):** - Return small fallible payload enums (`T!E <= 24 B`) packed into 1–3 general-purpose registers (`RAX/RDX/RCX` on x86-64/Win64, `x0/x1/x2` on AArch64, `a0/a1/a2` on RV64) in both debug and release backends without changing memory layout or reflection.

## Language lexicon

- **Keywords (33):** `align`, `break`, `case`, `catch`, `const`, `continue`, `defer`, `distinct`, `else`, `enum`, `errdefer`, `export`, `extern`, `fail`, `false`, `fn`, `for`, `if`, `in`, `map`, `nil`, `nocopy`, `packed`, `pub`, `region`, `return`, `struct`, `thread_local`, `true`, `try`, `type`, `union`, `use`
- **Scalar & special types (21):** `any`, `bool`, `cstr`, `f16`, `f32`, `f64`, `i128`, `i16`, `i32`, `i64`, `i8`, `isize`, `rawptr`, `region`, `str`, `u128`, `u16`, `u32`, `u64`, `u8`, `usize`
- **SIMD vector types (22):** `f32x2`, `f32x3`, `f32x4`, `f32x8`, `f64x2`, `f64x3`, `f64x4`, `i16x8`, `i32x2`, `i32x3`, `i32x4`, `i32x8`, `i64x2`, `i8x16`, `u16x8`, `u32x2`, `u32x3`, `u32x4`, `u32x8`, `u64x2`, `u8x16`, `u8x4`
- **Builtins (41):** `#adopt`, `#alignof`, `#alloc`, `#asm`, `#assert`, `#bitcast`, `#cast`, `#ceil`, `#clear`, `#clone`, `#delete`, `#floor`, `#fma`, `#init`, `#link`, `#load`, `#max`, `#min`, `#no_race_check`, `#offsetof`, `#panic`, `#pop`, `#push`, `#race_sync`, `#reserve`, `#reverse`, `#round`, `#sizeof`, `#slice`, `#sqrt`, `#take`, `#target`, `#tie`, `#trunc`, `#try_alloc`, `#typeof`, `#upsert`, `#variants`, `#volatile_load`, `#volatile_store`, `#wrapping`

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
| `dyn help` | show help (dyn help <command>) |
| `dyn version` | show version |

**Build and global flags (51):** `--all-targets`, `--backend`, `--board`, `--budget`, `--callers`, `--check`, `--check-memory`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-ir`, `--emit-object`, `--file`, `--filter`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-check-overflow`, `--no-float`, `--no-link`, `--no-pie`, `--opt-level`, `--opt-remarks`, `--output`, `--pie`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--raw`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--shared`, `--strict`, `--symbol`, `--target`, `--targets`, `--timings`, `--update`, `--verbose`, `--watch`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **167 modules** (3,791 public declarations in the [std index](../guide/std-index.md)), split into three layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free, allocation-free (works on bare metal and Wasm) | 116 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 51 |

- **`core/`:** `core/arch`, `core/archive`, `core/audio`, `core/bufio`, `core/bytes`, `core/c`, `core/compress`, `core/container`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/flags`, `core/fmt`, `core/font`, `core/grid`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/path`, `core/rand`, `core/reflect`, `core/semver`, `core/simd`, `core/slice`, `core/sort`, `core/strings`, `core/sync`, `core/text`, `core/ui`, `core/unicode`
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
