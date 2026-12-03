# Current release and compiler surface

Generated automatically by `tools/sync-book.py` from this commit's compiler,
standard library and `CHANGELOG.md`. Every list and sample output below is
verified by `tests/book.py`.

## Release 0.1.0-preview.63

- **Literals take distinct types:** `price: Cents = 1250` compiles where `distinct type Cents = i64`.
- **`break value` in a catch block:** a catch block on a call that returns a value can end with `break value`, and the value becomes the result of the catch, so code can log the error and continue with a default.
- **Portable index rule (breaking):** an index or slice bound must be an integer of at most 32 bits, or `usize`/`isize`, on every target.
- **Documented:** grouped parameters and grouped struct fields (`x, y: f32`, `fn span(start, end: i64)`).
- **Enums with a payload print:** for example `Invalid(4)`.
- **Alignment:** `{:<N}` and `{:>N}` work on every printable value and combine with precision and hexadecimal.
- **Marked mistakes at run time:** a template mistake prints a marker in place and never shifts later values: `{!missing}`, `{!extra: 3}`, `{!bad spec ':<x10': 3.5}`, `{!spec ':.2' on text: hello}`, `{!no text: *Node}`.
- **Template check in `dyn vet`:** vet checks the templates of template functions, like Go vet's printf check.
- **Hints for other languages' spellings:** most come with a `dyn fix` rewrite: `as`, `elif`, a C-style `for`, closures, `fn` inside a struct, methods (`p.bump()` suggests `bump(&p)`; `name.len()` suggests `name.len`), `func`, `def`, `function`, a local `const x = ...`, `and`/`or`/`not`, `int`, `string`, `True`, `None` and `null`.
- **Build from the parent directory:** `dyn build hello` writes `hello/hello`.
- **Cache stamp:** the executable cache stamp moved from `OUTPUT.dyncache` to the per-user cache directory.
- **Isolated tests:** `dyn test`, `dyn fuzz` and `dyn bench` run each test in its own process.
- **`dyn fmt` layout:** fmt writes `fn main() {` and `P{ x: 1 }`, and removes parentheses around a whole `if`/`for` condition.
- **README:** opens with what Dyn is, install, a first program and where to go next (`brief.md`).
- **Doc fixes:** about 62 doc-vs-compiler mismatches are fixed.
- **New `tests/documentation-names.py`:** checks every `module.member` and module path the docs mention.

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
| `dyn get` | fetch dyn.dcf's dependencies into deps/, pinned in dyn.lock (-u updates, --offline, --check) |
| `dyn help` | show help (dyn help <command>) |
| `dyn version` | show version |

**Build and global flags (41):** `--all-targets`, `--backend`, `--board`, `--check`, `--check-lifetimes`, `--check-overflow`, `--cpu`, `--debug`, `--debug-info`, `--diagnostics`, `--diff`, `--dry-run`, `--emit-asm`, `--emit-ir`, `--emit-object`, `--filter`, `--iterations`, `--jobs`, `--json`, `--link`, `--linker-script`, `--max-work`, `--no-cache`, `--no-float`, `--no-link`, `--opt-level`, `--opt-remarks`, `--output`, `--profile-generate`, `--profile-use`, `--quiet`, `--race`, `--release`, `--runtime`, `--sample-profile`, `--search`, `--shared`, `--target`, `--targets`, `--timings`, `--verbose`

## Targets and boards

- **Targets (22):** `wasm32-wasi`, `wasm32-browser`, `x86_64-linux`, `aarch64-linux`, `riscv64-linux`, `x86_64-none`, `aarch64-none`, `riscv64-none`, `riscv32-none`, `riscv32-none-soft`, `thumbv7em-none`, `thumbv7em-none-soft`, `thumbv7em-none-nucleo-h753zi`, `aarch64-android`, `x86_64-android`, `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `x86_64-macos`, `aarch64-macos`, `aarch64-windows`, `x86_64-windows`
- **Shipped bare-metal boards (8):** `limine-x86_64`, `qemu-mps2-an500`, `qemu-virt-aarch64`, `qemu-virt-riscv32`, `qemu-virt-riscv64`, `qemu-virt-riscv64-sbi`, `uefi-aarch64`, `uefi-x86_64`

See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).

## Standard library layers

The SDK ships **169 modules** (3,602 public declarations in the [std index](../guide/std-index.md)), split into three layers:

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
| [05-arenas.txt#2](chapters/05-arenas.txt) | `sub-arena: job #7 / live: client-1 / after release: Missing` |
| [06-parsing.txt#1](chapters/06-parsing.txt) | `40 + 2 = 42` |
| [07-data.txt#1](chapters/07-data.txt) | `rent 90000 / books 2400 / food 2050` |
| [08-generics.txt#1](chapters/08-generics.txt) | `undo delete line 3 / then insert line 1` |
| [09-site.txt#1](chapters/09-site.txt) | `<h1>Fish &amp; &lt;Chips&gt;</h1> / out/fish.html` |
| [10-threads.txt#1](chapters/10-threads.txt) | `1000 tickets` |
| [10-threads.txt#2](chapters/10-threads.txt) | `sum of squares = 30` |
| [14-layout.txt#1](chapters/14-layout.txt) | `header=3B version=2 flags=5 / 1.5 as hex bits = 0x3fc00000 / counter align=64B size=64B` |
| [15-simd.txt#1](chapters/15-simd.txt) | `lanes: 12 24 36 48` |
| [15-simd.txt#2](chapters/15-simd.txt) | `dot=49.5 peak=10` |
| [16-fibers.txt#1](chapters/16-fibers.txt) | `sum=36 completed=8` |
| [home/main.dyn](../site/home/main.dyn) | *(no output)* |
