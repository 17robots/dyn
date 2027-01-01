# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.103

- **AST-aware 3-way merge driver (`src/merge_driver.c`, `src/cli.c`, `src/main.c`, `tests/merge-driver.py`):** - Add `dyn merge-driver <base> <ours> <theirs> [-o <path>]` for Git (`.gitattributes`) and `jj`, performing CST-based 3-way merges that deduplicate/sort `use` imports and file directives, merge disjoint top-level declarations (`fn`, `struct`, `enum`, `alias`, `const`, `var`) with their attached doc comments, emit localized conflict markers only on declarations modified differently by both sides, and canonically format clean merges via `dyn fmt`.
- **Semantic query bodies, canonical hashes & safe renaming (`src/decl_hash.h`, `src/query.c`, `src/rename.c`, `tests/query-and-rename.py`):** - Add comment- and whitespace-invariant `sig_hash` and `body_hash` fields to `dyn query`, add `--body` to emit exact declaration source slices (with doc comments and end locations), and persist query index responses under `$DYN_CACHE_DIR/index/` (bypassable with `--no-cache`).
- **Portable cross-workspace cache & incremental test caching (`src/backend/ssa_cache.c`, `src/test_cache.c`, `src/main.c`, `tests/incremental-test-cache.py`):** - Normalize `FnCache` keys across workspace root paths so parallel Git worktrees and `jj` workspaces share compiled function artifacts automatically.
- **Zero-checkout overlays (`src/main.c`, `src/cli.c`, `tests/overlay-check.py`):** - Add `--overlay <dst>=<src>` (repeatable) and `--overlay-dir <dir>` to `dyn check`, `dyn test`, `dyn build`, and `dyn query` to validate and test candidate `.dyn` edits in memory without mutating the working tree or creating a separate checkout.

## Language lexicon

- **Keywords (37):** `align`, `break`, `case`, `catch`, `const`, `continue`, `defer`, `else`, `enum`, `errdefer`, `export`, `extern`, `fail`, `false`, `fn`, `for`, `if`, `in`, `link`, `map`, `nil`, `no_race_check`, `nocopy`, `packed`, `pub`, `raw`, `region`, `return`, `struct`, `target`, `thread_local`, `true`, `try`, `type`, `union`, `use`, `yield`
- **Scalar & special types (20):** `any`, `bool`, `cstr`, `f32`, `f64`, `i128`, `i16`, `i32`, `i64`, `i8`, `isize`, `rawptr`, `region`, `str`, `u128`, `u16`, `u32`, `u64`, `u8`, `usize`
- **SIMD vector types (10):** `f32x4`, `f64x2`, `i16x8`, `i32x4`, `i64x2`, `i8x16`, `u16x8`, `u32x4`, `u64x2`, `u8x16`
- **Builtins (46):** `#alloc`, `#alloc_many`, `#asm`, `#assert`, `#bitcast`, `#case`, `#cast`, `#ceil`, `#clear`, `#clz`, `#ctz`, `#delete`, `#field`, `#file`, `#floor`, `#fma`, `#for`, `#get`, `#has_meta`, `#if`, `#load`, `#meta`, `#metaof`, `#panic`, `#pop`, `#popcnt`, `#push`, `#remove`, `#reserve`, `#round`, `#set`, `#simd`, `#slice`, `#sqrt`, `#take`, `#target`, `#trunc`, `#try_alloc`, `#try_alloc_many`, `#try_reserve`, `#type`, `#typeof`, `#variant`, `#volatile_load`, `#volatile_store`, `#wrapping`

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
| `dyn query` | export semantic program index as JSON (--symbol, --callers, --file, --body) |
| `dyn rename` | semantically rename a top-level symbol across a project |
| `dyn lsp` | run the stdio Language Server Protocol (LSP) server |
| `dyn get` | fetch dyn.dcf dependencies into deps/, pinned in dyn.lock (-u, --offline, --check) |
| `dyn add` | add a git or archive dependency to dyn.dcf and fetch (--as, --rev, --dir, --no-get) |
| `dyn remove` | remove a dependency from dyn.dcf and deps/ (alias: rm) |
| `dyn doctor` | check compiler, SDK/std, optional C compiler, dcf, and git health (--json) |
| `dyn completions` | print shell completions for bash, zsh, or fish |
| `dyn bind` | generate Dyn FFI declarations from a C11 header (-I, -D, --report, --verify-layout) |
| `dyn sandbox` | compile and run a source file in a Linux Bubblewrap + seccomp sandbox |
| `dyn merge-driver` | AST-aware 3-way merge driver for Git and jj (<base> <ours> <theirs>) |
| `dyn cache` | inspect or clean the shared compilation cache |
| `dyn help` | show help (dyn help <command>) |
| `dyn version` | show compiler version (-V, --version) |

**Build and global flags (59):** `--all-targets`, `--board`, `--budget`, `--callers`, `--check`, `--check-memory`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-c`, `--emit-header`, `--emit-ir`, `--emit-object`, `--file`, `--filter`, `--fp-contract`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-check-overflow`, `--no-float`, `--no-link`, `--no-pie`, `--nocapture`, `--opt-level`, `--opt-remarks`, `--output`, `--overlay`, `--overlay-dir`, `--pie`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--raw`, `--recursive`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--seed`, `--shared`, `--strict`, `--symbol`, `--target`, `--targets`, `--timings`, `--update`, `--verbose`, `--vet`, `--watch`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **190 modules** (4,777 public declarations in the [std index](../guide/std-index.md)), split into two layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free portable Dyn (works on bare metal and Wasm; allocating fns declare `in region`) | 132 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 58 |

- **`core/`:** `core/arch`, `core/archive`, `core/audio`, `core/bufio`, `core/bytes`, `core/c`, `core/compress`, `core/container`, `core/control`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/flags`, `core/fmt`, `core/font`, `core/grid`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/mem`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/path`, `core/rand`, `core/reflect`, `core/semver`, `core/sim`, `core/simd`, `core/slice`, `core/sort`, `core/strings`, `core/sync`, `core/text`, `core/ui`, `core/unicode`
- **`std/`:** `std/browser`, `std/checker`, `std/console`, `std/crypto`, `std/db`, `std/dynlib`, `std/effects`, `std/event`, `std/fiber`, `std/font`, `std/fs`, `std/net`, `std/os`, `std/process`, `std/profile`, `std/region_check`, `std/sync`, `std/sync_check`, `std/taint`, `std/terminal`, `std/testing`, `std/thread`, `std/time`, `std/units`, `std/vet`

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
