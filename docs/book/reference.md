# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.86

- **Compiler, runtime & linker security and correctness (`src/`, `runtime/`, `tools/`):** - Harden `#load(...)` (`dyn_load.h`) with canonical `realpath`/`_fullpath` directory containment and Windows drive-prefix checks; certify `ExpNode` depth/kinds and disjoint module ranges on `.dynmod` cache restore (`module_cache.inc`); replace quadratic upfront sizing in `dyn fmt` (`tooling.c`) with overflow-checked growth; eliminate local-archive TOCTOU, predictable staging/lock paths, and unchecked `snprintf` truncation in `dyn get` (`package.c`), adding `--no-same-owner --no-same-permissions` to `tar` and `protocol.ext.allow=never` / `core.fsmonitor=false` to `git`.
- **Cryptography, TLS, networking & stdlib security (`core/`, `heap/`, `std/`):** - Fail closed on buffered plaintext bytes across TLS 1.3 key-change boundaries (`std/net/tls13`), reject post-handshake plaintext `ChangeCipherSpec`, validate RSA-PSS MGF1/salt length via `verify_pss_salt`, reject duplicate/v1-v2 X.509 extensions, non-critical `NameConstraints`, empty hostnames, punycode wildcards, and negative timestamps, and retain `CertificateVerify` proof-of-possession.
- **Performance optimizations (`src/`, `core/`, `heap/`, `std/`):** - Add open-addressed hash indexes for compiler type interning (`ast.c`, `sema.c`), IR generic/linked symbols (`ir.c`), and ELF/COFF/WASM linker COMDAT/archive/`.eh_frame` tables; eliminate `dyn_analysis_interface_get` 8 MiB key copy (`analysis_cache.c`), redundant module-cache hash read (`cache.c`), and `query`/`docs` O(N²) line scans; bound `DynRewriteTable` LRU eviction; scope `codegen_wasm.c` local/expr clears and omit empty stack prologues; hoist `strlen` and cache project roots/auto-import inventories in LSP.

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

**Build and global flags (49):** `--all-targets`, `--backend`, `--board`, `--budget`, `--callers`, `--check`, `--check-memory`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-ir`, `--emit-object`, `--file`, `--filter`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-check-overflow`, `--no-float`, `--no-link`, `--opt-level`, `--opt-remarks`, `--output`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--raw`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--shared`, `--strict`, `--symbol`, `--target`, `--targets`, `--timings`, `--update`, `--verbose`, `--watch`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **168 modules** (3,798 public declarations in the [std index](../guide/std-index.md)), split into three layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free, allocation-free (works on bare metal and Wasm) | 71 |
| `heap/` | Arena-backed, OS-free | 46 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 51 |

- **`core/`:** `core/arch`, `core/archive`, `core/bufio`, `core/bytes`, `core/container`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/fmt`, `core/grid`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/rand`, `core/reflect`, `core/semver`, `core/simd`, `core/slice`, `core/sort`, `core/sync`, `core/text`, `core/unicode`
- **`heap/`:** `heap/archive`, `heap/audio`, `heap/c`, `heap/compress`, `heap/container`, `heap/crypto`, `heap/encoding`, `heap/errors`, `heap/flags`, `heap/font`, `heap/image`, `heap/math`, `heap/net`, `heap/path`, `heap/strings`, `heap/text`, `heap/ui`, `heap/unicode`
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
