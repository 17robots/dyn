# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.100

- **Day-1 CLI ergonomics (`src/cli.c`, `src/main.c`, `src/tooling.c`, `src/diagnostic.c`, `tests/day1-ux.py`, `tests/cli-ergonomics.py`):** - Default the target path to `.` across `check`, `vet`, `fix`, `build`, `run`, `fmt`, `query`, `test`, `bench`, and `fuzz` (including `dyn run -- <args>` forwarding flags cleanly to `.` while preserving `dyn run -- file.dyn <args>`).
- **Test runner & watch mode (`src/main.c`, `tests/day1-ux.py`, `tests/test-isolation.py`):** - Run `dyn test` targets in parallel (`--jobs <1..256>`, deterministic output order) with per-test timing, TTY-aware ANSI color (`CLICOLOR_FORCE` / `NO_COLOR`), passing-test output capture (`--nocapture` / `--verbose` to show), and async-signal-safe `fork`/`execv`.
- **Package management (`src/package.c`, `tests/package-tool.py`, `tests/day1-ux.py`, `tests/init-command.py`):** - Add `dyn add <git-url|archive> [name] [--as|--name <name>] [--rev <rev>] [--dir <dir>] [--sha256 <hex>] [--no-get]` with automatic `dyn get`, atomic rollback on failure, and `sha256:`/uppercase digest normalization.
- **Compiler correctness & docs site (`src/sema.c`, `src/sema_internal.h`, `docs/site/`, `README.md`):** - Store `uint32_t` statement indices in `sema->active_loops` and reload `st` / `arm` / `p` across `sema_check_expr` and `sema_block` calls in `sema_stmt_checked` and `sema_case_v2` to eliminate AST pointer-invalidation bugs on array reallocation.

## Language lexicon

- **Keywords (32):** `align`, `break`, `case`, `catch`, `const`, `continue`, `defer`, `else`, `enum`, `errdefer`, `export`, `extern`, `fail`, `false`, `fn`, `for`, `if`, `in`, `map`, `nil`, `nocopy`, `packed`, `pub`, `region`, `return`, `struct`, `thread_local`, `true`, `try`, `type`, `union`, `use`
- **Scalar & special types (20):** `any`, `bool`, `cstr`, `f32`, `f64`, `i128`, `i16`, `i32`, `i64`, `i8`, `isize`, `rawptr`, `region`, `str`, `u128`, `u16`, `u32`, `u64`, `u8`, `usize`
- **SIMD vector types (10):** `f32x4`, `f64x2`, `i16x8`, `i32x4`, `i64x2`, `i8x16`, `u16x8`, `u32x4`, `u64x2`, `u8x16`
- **Builtins (56):** `#alloc`, `#alloc_many`, `#asm`, `#assert`, `#bitcast`, `#case`, `#cast`, `#ceil`, `#clear`, `#clz`, `#ctz`, `#delete`, `#field`, `#floor`, `#fma`, `#for`, `#get`, `#has_meta`, `#if`, `#link`, `#load`, `#meta`, `#metaof`, `#no_race_check`, `#panic`, `#pop`, `#popcnt`, `#push`, `#race_sync`, `#raw`, `#remove`, `#reserve`, `#round`, `#set`, `#simd_eq`, `#simd_lookup`, `#simd_lt`, `#simd_max`, `#simd_min`, `#simd_movemask`, `#simd_shuffle`, `#slice`, `#sqrt`, `#take`, `#target`, `#tie`, `#trunc`, `#try_alloc`, `#try_alloc_many`, `#try_reserve`, `#type`, `#typeof`, `#variant`, `#volatile_load`, `#volatile_store`, `#wrapping`

See the [language reference](../guide/language.md) for exact rules.

## CLI commands

| Command | Purpose |
| --- | --- |
| `dyn new` | create a new starter Dyn project in <dir> (alias of init <dir>) |
| `dyn init` | create a starter Dyn project (--lib or --web) |
| `dyn run` | build and run an executable module (cached for fast re-runs) |
| `dyn FILE.dyn` | run a script directly (or via #!/usr/bin/env dyn) |
| `dyn build` | compile an executable, object, or shared library |
| `dyn check` | parse and type-check a module without building |
| `dyn fix` | apply mechanical fixes reported by check (--vet for vet warnings), then re-check |
| `dyn test` | discover and run test_* functions (./... or -r for sub-modules) |
| `dyn bench` | discover and run bench_* benchmarks in release mode |
| `dyn fuzz` | discover and run fuzz_* targets with mutation inputs |
| `dyn vet` | check module and report suspicious code (--raw, --caps, --strict) |
| `dyn fmt` | canonicalize source layout (--check, --diff, -r, --stdin / -) |
| `dyn docs` | print public declarations (Markdown or --json), or list/search SDK modules (alias: doc) |
| `dyn guide` | print the built-in guide (--brief for one page, or a topic) |
| `dyn query` | export semantic program index as JSON (--symbol, --callers, --file) |
| `dyn lsp` | run the stdio Language Server Protocol (LSP) server |
| `dyn get` | fetch dyn.dcf dependencies into deps/, pinned in dyn.lock (-u, --offline, --check) |
| `dyn add` | add a git or archive dependency to dyn.dcf and fetch (--as, --rev, --dir, --no-get) |
| `dyn remove` | remove a dependency from dyn.dcf and deps/ (alias: rm) |
| `dyn doctor` | check compiler, SDK/std, optional C compiler, dcf, and git health (--json) |
| `dyn completions` | print shell completions for bash, zsh, or fish |
| `dyn bind` | generate Dyn FFI declarations from a C11 header (-I, -D, --report, --verify-layout) |
| `dyn sandbox` | compile and run a source file in a Linux Bubblewrap + seccomp sandbox |
| `dyn cache` | inspect or clean the shared compilation cache |
| `dyn help` | show help (dyn help <command>) |
| `dyn version` | show compiler version (-V, --version) |

**Build and global flags (57):** `--all-targets`, `--board`, `--budget`, `--callers`, `--check`, `--check-memory`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-c`, `--emit-header`, `--emit-ir`, `--emit-object`, `--file`, `--filter`, `--fp-contract`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-check-overflow`, `--no-float`, `--no-link`, `--no-pie`, `--nocapture`, `--opt-level`, `--opt-remarks`, `--output`, `--pie`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--raw`, `--recursive`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--seed`, `--shared`, `--strict`, `--symbol`, `--target`, `--targets`, `--timings`, `--update`, `--verbose`, `--vet`, `--watch`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **183 modules** (4,302 public declarations in the [std index](../guide/std-index.md)), split into two layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free portable Dyn (works on bare metal and Wasm; allocating fns declare `in region`) | 132 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 51 |

- **`core/`:** `core/arch`, `core/archive`, `core/audio`, `core/bufio`, `core/bytes`, `core/c`, `core/compress`, `core/container`, `core/control`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/flags`, `core/fmt`, `core/font`, `core/grid`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/mem`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/path`, `core/rand`, `core/reflect`, `core/semver`, `core/sim`, `core/simd`, `core/slice`, `core/sort`, `core/strings`, `core/sync`, `core/text`, `core/ui`, `core/unicode`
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
