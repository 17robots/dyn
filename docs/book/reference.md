# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.68

- **Dual-licensed under `MIT OR Apache-2.0`:** Replaced the custom source-available preview license with standard open-source `MIT OR Apache-2.0` dual licensing (`LICENSE`, `LICENSE-MIT`, `LICENSE-APACHE`).
- **Checksum-verifying one-line installers (`tools/install.sh`, `tools/install.ps1`):** Added POSIX `sh` (Linux x64 / macOS Apple Silicon) and PowerShell (Windows x64) installers that download a release SDK and verify its SHA-256 digest against the published `SHA256SUMS` asset before installing.
- **Inferred fixed-size array length (`[_]T`):** Supported `[_]T` in variable declarations initialized by an array literal (e.g.
- **`dyn vet` lifetime & quick-fix improvements:** - Added static detection of deferred `mem.arena_release` / `mem.arena_rewind` escaping returned arena-backed values (without false positives on `errdefer`).
- **Clean release builds on macOS (`aarch64-macos` / `x86_64-macos`):** Private native objects are only kept beside the output (`<out>.dynnative.o`) when `--debug-info` is enabled; `--release` uses a `.o` temp object in the temporary directory and deletes it after linking.
- **Register-resident SIMD promotion on x86-64 (SSE2/AVX2/FMA) and AArch64 (NEON):** Added `src/backend/ssa_simd_promote.inc` and AArch64 `SC_V128` NEON lowering so SIMD accumulators and copy-connected vector slots stay in XMM/YMM/Q registers across loops instead of spilling to stack slots on every iteration, hoisting `vzeroupper` out of loops and eliding redundant scalar element stores after `SO_ZEROMEM` on all-zero vector literals.
- **Zero-copy unaligned SIMD slice helpers (`core/simd`):** All 16 `load_*` / `store_*` helpers (`u8x16` through `f64x4`) now use 1-byte-aligned `[16]u8`/`[32]u8` `#bitcast` copies — legal under Wasm32 alignment checks and lowered to single unaligned vector instructions natively.
- **Automatic `std/thread` pthread dispatch when libc is linked:** Added weak `pthread_*` GOT stubs in Linux startup objects and dynamic `GLOB_DAT` emission in `src/link_elf.c` so `std/thread` automatically uses `pthread_create`/`pthread_join` when libc is linked (e.g., with SQLite/SDL3) while staying raw `clone` in static libc-free binaries.
- **Expanded backend & linker test matrix (`tests/backend-linker-matrix.py`):** Added 8-way bit-exact debug/release differential parity across `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, and `wasm32-wasi`, plus Mach-O and PE/COFF binary/import verification.
- **New modules & APIs:** - `heap/errors`: contextual error wrapping (`errors.wrap`, `errors.format`, `errors.io_cause`, `errors.parse_cause`).
- **Stdlib audit, deduplication & hot-path fixes:** - Fixed Redis `pipeline_push` use-after-rewind and stack-buffered line headers; constant-time session tokens & Postgres `ServerSignature`; `std/time/zone` month bounds guard; `std/fs.same_file` zero-identity check.

### Unreleased changes on main

- **`dyn init` project scaffolding:** Added `dyn init [--lib] [dir]` to create a canonical, vetted, testable starter executable (`dyn.dcf`, `main.dyn`, `main_test.dyn`, `.gitignore`) or library (`lib.dyn`, `lib_test.dyn`) module without overwriting existing files.
- **Nested direct-call argument inlining:** The native IR inliner now plans and expands eligible call arguments (such as `map_get(&m, next_rand(&rng))`) even when the outer call itself stays a direct call, strictly preserving left-to-right evaluation and side-effect order.
- **AArch64 and RISC-V64 optimizer parity:** Enabled runtime quotient/remainder reuse (`ssa_division_pair`) and uniform constant-argument propagation across all 64-bit SSA targets (`x86_64`, `aarch64`, and `riscv64`).
- **Expanded `core/simd`:** Added saturating integer arithmetic (`add_sat_*`/`sub_sat_*` for `u8x16`/`i8x16`/`u16x8`/`i16x8`), widening and saturating narrowing conversions (`widen_*`, `narrow_sat_*`, `i32x* <-> f32x*`), `sum_i32x8`/`sum_u32x8`, and `hmin_f64x*`/`hmax_f64x*`.
- **Dynamic race-detector sync across thread backends:** Added `dyn_race_sync()` happens-before edges to `std/thread/posix`, `std/thread/macos`, and `std/thread/windows` spawn and join paths so `--race` no longer reports false positives on thread-spawn handoffs.
- **Crypto & TLS 1.3 fuzz coverage:** Added `tests/crypto-tls-fuzz.py` exercising DER, X.509, RSA, PEM, P-256, Ed25519, AEAD, and TLS 1.3 client/server handshakes under `dyn fuzz` (debug and `--release --check-lifetimes`).

## Language lexicon

- **Keywords (31):** `align`, `break`, `case`, `catch`, `const`, `continue`, `defer`, `distinct`, `else`, `enum`, `errdefer`, `export`, `extern`, `fail`, `false`, `fn`, `for`, `if`, `in`, `nil`, `nocopy`, `packed`, `pub`, `return`, `struct`, `thread_local`, `true`, `try`, `type`, `union`, `use`
- **Scalar & special types (19):** `any`, `bool`, `f16`, `f32`, `f64`, `i128`, `i16`, `i32`, `i64`, `i8`, `isize`, `rawptr`, `str`, `u128`, `u16`, `u32`, `u64`, `u8`, `usize`
- **SIMD vector types (14):** `f32x4`, `f32x8`, `f64x2`, `f64x4`, `i16x8`, `i32x4`, `i32x8`, `i64x2`, `i8x16`, `u16x8`, `u32x4`, `u32x8`, `u64x2`, `u8x16`
- **Builtins (27):** `#alignof`, `#asm`, `#assert`, `#bitcast`, `#cast`, `#ceil`, `#floor`, `#fma`, `#init`, `#link`, `#load`, `#max`, `#min`, `#offsetof`, `#panic`, `#reverse`, `#round`, `#sizeof`, `#slice`, `#sqrt`, `#take`, `#target`, `#trunc`, `#typeof`, `#volatile_load`, `#volatile_store`, `#wrapping`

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

**Build and global flags (41):** `--all-targets`, `--backend`, `--board`, `--check`, `--check-lifetimes`, `--check-overflow`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-ir`, `--emit-object`, `--filter`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-float`, `--no-link`, `--opt-level`, `--opt-remarks`, `--output`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--shared`, `--target`, `--targets`, `--timings`, `--verbose`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **170 modules** (3,679 public declarations in the [std index](../guide/std-index.md)), split into three layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free, allocation-free (works on bare metal and Wasm) | 70 |
| `heap/` | Arena-backed, OS-free | 49 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 51 |

- **`core/`:** `core/arch`, `core/archive`, `core/bufio`, `core/bytes`, `core/container`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/fmt`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/rand`, `core/reflect`, `core/semver`, `core/simd`, `core/slice`, `core/sort`, `core/sync`, `core/text`, `core/unicode`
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
| [06-arenas.txt#2](chapters/06-arenas.txt) | `sub-arena: job #7 / live: client-1 / after release: Missing` |
| [07-collections.txt#1](chapters/07-collections.txt) | `rent 90000 / books 2400 / food 2050` |
| [08-parsing.txt#1](chapters/08-parsing.txt) | `40 + 2 = 42` |
| [09-generics.txt#1](chapters/09-generics.txt) | `undo delete line 3 / then insert line 1` |
| [10-projects.txt#1](chapters/10-projects.txt) | `<h1>Fish &amp; &lt;Chips&gt;</h1> / out/fish.html` |
| [11-threads.txt#1](chapters/11-threads.txt) | `1000 tickets` |
| [11-threads.txt#2](chapters/11-threads.txt) | `sum of squares = 30` |
| [12-fibers.txt#1](chapters/12-fibers.txt) | `sum=36 completed=8` |
| [14-layout.txt#1](chapters/14-layout.txt) | `header=3B version=2 flags=5 / 1.5 as hex bits = 0x3fc00000 / counter align=64B size=64B` |
| [15-simd.txt#1](chapters/15-simd.txt) | `lanes: 12 24 36 48` |
| [15-simd.txt#2](chapters/15-simd.txt) | `dot=49.5 peak=10` |
| [home/main.dyn](../site/home/main.dyn) | *(no output)* |
