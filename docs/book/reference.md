# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.56

- **Low-level layout & systems primitives:** Added `union` types (including untagged C-compatible unions), `align(N)` struct and field alignment, `packed struct` with explicit bitfield widths (`field: u8:3`), native `i128` / `u128` and IEEE-754 `f16` scalar types, `thread_local` globals (ELF TLS, Mach-O TLV, Windows PE `.tls`, and bare-metal), and raised `MAX_AGGREGATE` to 64 MiB.
- **Portable SIMD & hardware acceleration:** Added 128-bit and 256-bit SIMD vector types (`f32x4`, `f64x2`, `i32x4`, `u8x16`, `f32x8`, `f64x4`, `i32x8`, `u8x32`, etc.) with `core/simd` (`#fma`, `#sqrt`, `abs`, `min`/`max`/`clamp`, `cmp_*`, `movemask_*`, `any`/`all`, `select_*`, `shuffle_*`/`swizzle_*`, `hmin`/`hmax`), native lowering across x86-64 SSE/AVX2, AArch64 NEON & AES/SHA2 crypto extensions, RISC-V RVV 1.0 (33 vector instructions), and Wasm32 SIMD128 (all verified byte-for-byte against `llvm-mc`).
- **Windows PDB debugging symbols:** Native PE/COFF linker (`src/link_coff.c`, `src/backend/coff.inc`) now emits full CodeView PDB sidecars (`/names`, TPI procedure types, DBI module streams, `S_COMPILE3`, `S_GPROC32`, C13 source/line tables, section contributions, and PE section headers), verified with `llvm-pdbutil`.
- **Enum matching ergonomics:** Unit variants and wildcards on payload enums support `==`/`!=` (`tok == .Eof`, `tok == .Number(_)`); `if`/`else if`/`for` support inline payload binding (`if tok == .Name(name) && name.len > 0 { ... }` and mutable `*ptr` bindings); flat early-exit unwrapping (`if tok != .Name(name) { return }`) binds `name` in the rest of the block; single-statement `case` arms allow braceless syntax (`pattern => stmt`).
- **Transparent `str` alias:** `str` is a transparent alias for `[]const u8`.
- **Format specifiers:** Added `{X}` (uppercase hex) and width/zero-pad/precision specifiers (`{:[0][width][.prec][x|X]}`) in `core/fmt`.
- **Tooling & docs:** Added `tools/dyn-bind.py` C header binding generator, Book Chapter 14 (*Low-Level Systems, SIMD, and Concurrency*), regenerated `docs/guide/std-index.md` (`3,564` declarations) and `src/guide.inc`.
- **Soundness & SSA fixes:** Fixed SSA prologue ordering for over-aligned (`align > 16`) locals so incoming vector arguments are preserved at `-O2`; tightened field-mutation tracking on `const` pointers, non-exhaustive `case` diagnostics, `nocopy` alias checking, and 32-bit `u64` index width enforcement.
- **DCF 0.3 vendor update:** Updated `vendor/dcf/dcf.h` to DCF 0.3.0 and migrated `boards/board.schema.dcf`, `docs/guide/dyn.schema.dcf`, and `docs/guide/dyn.lock.schema.dcf` (required-by-default with `?`, `map { TYPE }`).
- **Work-stealing fiber pool (`std/fiber/pool`):** Added cache-line padded (`align(64)`) Chase-Lev lock-free work-stealing fiber scheduler (`pool_start`, `pool_submit`, `pool_yield`, `pool_wait_idle`, `pool_steals`, `pool_completed`, `pool_shutdown`) across Linux, macOS, and Windows.
- **Pure-Dyn cryptography & TLS 1.3 (`core/crypto/rsa`, `core/crypto/p384`, `std/net/tls13`):** Pure-Dyn RSA, NIST P-384 (`ecdsa_secp384r1_sha384`), and RFC 8446 TLS 1.3 client with `NewSessionTicket` and bidirectional `KeyUpdate`, verified live against OpenSSL 3.
- **Pure-Dyn database drivers (`std/db/postgres`, `std/db/redis`):** PostgreSQL wire protocol with `SSLRequest` → TLS 1.3, SCRAM-SHA-256, binary parameters, connection pooling, prepared statements, transactions/savepoints, and `COPY IN`/`COPY OUT`; Redis RESP client with TLS 1.3, pipelining, Pub/Sub, and Streams.
- **Pure 3-layer split (`core/` → `heap/` → `std/`):** Moved allocation-free and OS-free modules (`io`, `fmt`, `bufio`, `log`, `html`, `encoding/csv`, `archive/tar`, `bytes.glob_match`) to `core/`; introduced `std/console` for process `stdin`/`stdout`/`stderr` and `print`/`println`/`eprint`/`eprintln`; moved arena-backed formatting helpers to `heap/strings`.
- **Unified text builder:** Merged `heap/bytes/builder` into `heap/strings` (`strings.Builder`, `strings.Writer`, `strings.make_builder`, `strings.append`, `strings.bytes`, etc.) with `dyn fix` migration rows; widened `strings.join` to accept `[]const []const u8`.
- **Fallible search & pop (`!` instead of sentinels):** `core/bytes` (`find`, `find_last`, `find_byte`, `find_last_byte`), `core/bytes/search.find`, `core/slice` (`find`, `find_last`), and `core/sort.search` return `usize!`; `heap/container/array.pop` and `core/container/ring.pop` return `T!`.
- **Uniform container & iterator APIs:** Aligned `make`/`len`/`capacity`/ `is_empty`/`clear`/`contains`/`peek`/`last`/`slice` across `array`, `map`, `ring`, and `pool`, and added `pool.walk`/`pool.next` and `bytes.next` iterators matching `map.walk`/`map.next`.

## Language lexicon

- **Keywords (32):** `align`, `break`, `case`, `catch`, `const`, `continue`, `defer`, `distinct`, `else`, `enum`, `errdefer`, `export`, `extern`, `fail`, `false`, `fn`, `for`, `if`, `in`, `is`, `nil`, `nocopy`, `packed`, `pub`, `return`, `struct`, `thread_local`, `true`, `try`, `type`, `union`, `use`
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
| `dyn get` | fetch dyn.dcf's dependencies into deps/, pinned in dyn.lock (-u updates, --offline, --check) |
| `dyn help` | show help (dyn help <command>) |
| `dyn version` | show version |

**Build and global flags (41):** `--all-targets`, `--backend`, `--board`, `--check`, `--check-lifetimes`, `--check-overflow`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-ir`, `--emit-object`, `--filter`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-float`, `--no-link`, `--opt-level`, `--opt-remarks`, `--output`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--shared`, `--target`, `--targets`, `--timings`, `--verbose`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **169 modules** (3,566 public declarations in the [std index](../guide/std-index.md)), split into three layers:

| Layer | Contract | Modules |
| --- | --- | ---: |
| `core/` | OS-free, allocation-free (works on bare metal and Wasm) | 70 |
| `heap/` | Arena-backed, OS-free | 48 |
| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | 51 |

- **`core/`:** `core/arch`, `core/archive`, `core/bufio`, `core/bytes`, `core/container`, `core/crypto`, `core/embedded`, `core/encoding`, `core/enums`, `core/fmt`, `core/hash`, `core/html`, `core/image`, `core/io`, `core/log`, `core/math`, `core/net`, `core/observe`, `core/panic`, `core/parse`, `core/rand`, `core/reflect`, `core/semver`, `core/simd`, `core/slice`, `core/sort`, `core/sync`, `core/text`, `core/unicode`
- **`heap/`:** `heap/archive`, `heap/audio`, `heap/c`, `heap/compress`, `heap/container`, `heap/crypto`, `heap/encoding`, `heap/flags`, `heap/font`, `heap/image`, `heap/math`, `heap/mem`, `heap/net`, `heap/path`, `heap/strings`, `heap/text`, `heap/ui`, `heap/unicode`
- **`std/`:** `std/browser`, `std/console`, `std/crypto`, `std/db`, `std/dynlib`, `std/event`, `std/fiber`, `std/font`, `std/fs`, `std/net`, `std/os`, `std/process`, `std/profile`, `std/sync`, `std/terminal`, `std/testing`, `std/thread`, `std/time`

## Verified Book sample outputs

Every runnable host sample in the Book is compiled in debug and release mode and checked against these outputs:

| Sample | Verified output |
| --- | --- |
| [01-start.txt#1](chapters/01-start.txt) | `Hello, Dyn!` |
| [02-values.txt#1](chapters/02-values.txt) | `4 cells alive` |
| [03-files.txt#1](chapters/03-files.txt) | *(no output)* |
| [04-modules.txt#1](chapters/04-modules.txt) | `done 2` |
| [05-arenas.txt#1](chapters/05-arenas.txt) | `note 1, note 2, note 3` |
| [06-parsing.txt#1](chapters/06-parsing.txt) | `40 + 2 = 42` |
| [07-data.txt#1](chapters/07-data.txt) | `rent 90000 / books 2400 / food 2050` |
| [08-generics.txt#1](chapters/08-generics.txt) | `undo delete line 3 / then insert line 1` |
| [09-site.txt#1](chapters/09-site.txt) | `<h1>Fish &amp; &lt;Chips&gt;</h1> / out/fish.html` |
| [10-threads.txt#1](chapters/10-threads.txt) | `1000 tickets, 4 workers done` |
| [14-systems.txt#1](chapters/14-systems.txt) | `hdr=2 bits=0x3fc00000 max=8 pool=40` |
| [home/main.dyn](../site/home/main.dyn) | *(no output)* |
