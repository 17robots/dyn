# The Dyn Book

A book that teaches Dyn by building programs: the nine projects in
[examples/](../../examples/README.md), a web service, a kernel and the tools
around them. The chapters are in [chapters/](chapters/), written in the page
format of [examples/08-site](../../examples/08-site/README.md). The
documentation site, the Book and the guides, is built by
[docs/site](../site/main.dyn), a generator written in Dyn that grew from it.

## Part I — Foundations

| Chapter | Built on | You learn |
| --- | --- | --- |
| [01 Getting started](chapters/01-start.txt) | a first program | `mise` install, modules, `dyn run`/`build`/`check`/`fmt`/`docs`, `core`/`heap`/`std`/`vendor` |
| [02 Values, types, structs and loops](chapters/02-values.txt) | [01-life](../../examples/01-life) | `:=` vs `: T`, zero init, structs, fixed arrays, slices, `*T` pointers, `for` loops |
| [03 Error handling, files and CLI arguments](chapters/03-files.txt) | [02-wordcount](../../examples/02-wordcount) | `T!E`, `try`, `catch`, `fail`, `defer`, `process.start()`, `[]const u8`, exit codes |
| [04 Modules, enums and pattern matching](chapters/04-modules.txt) | [03-todo](../../examples/03-todo) | multi-file modules, `pub`, `enum`, exhaustive `case`, domain error enums |
| [05 Testing, tooling and packages](chapters/05-testing.txt) | the `dyn` toolchain | `dyn test`/`bench`/`fuzz`, `dyn vet`, `dyn fmt`, `dyn.dcf` + `dyn get`, `--target`, `dyn fix` |

## Part II — Memory & Data

| Chapter | Built on | You learn |
| --- | --- | --- |
| [06 Arenas, sub-arenas and pools](chapters/06-arenas.txt) | [04-journal](../../examples/04-journal) | `region`, `in`, `from:`, `#alloc`, `#clone`, `pool.make<T>`, per-slot `mem: region` |
| [07 Strings, collections and sorting](chapters/07-collections.txt) | [06-ledger](../../examples/06-ledger) | `[]const u8` vs `strings.Builder`, `[..]T`, `map[K]V`, `distinct type`, `sort.sort_by` |
| [08 Tagged enums and recursive parsing](chapters/08-parsing.txt) | [05-calc](../../examples/05-calc) | payload enums, inline guards, region ASTs (`*Expr`), recursive descent |
| [09 Generic types and functions](chapters/09-generics.txt) | [07-editor](../../examples/07-editor) | `Stack<T>`, generic inference, monomorphization, local modules (`use "./stack"`) |
| [10 Filesystems, paths and safe HTML](chapters/10-projects.txt) | [08-site](../../examples/08-site) | `fs.list`, `heap/path`, `process.current_directory`, scratch-per-item, `html.Writer` |

## Part III — Concurrency & Services

| Chapter | Built on | You learn |
| --- | --- | --- |
| [11 Threads, channels, pools and atomics](chapters/11-threads.txt) | [09-primes](../../examples/09-primes) | explicit `*Context`, `sync.Channel<T>` + `mem: region`, `thread.scope`, `std/thread/pool`, `core/sync/atomic` |
| [12 Work-stealing fibers and thread-locals](chapters/12-fibers.txt) | `std/fiber` | OS threads vs fibers, `fiber.WorkPool`, `pool_yield`, `thread_local` |
| [13 Networking, TLS and web services](chapters/13-web.txt) | `std/net/http` | `evented.listen`, `http.get` routes, per-request regions, pure-Dyn `tls13`, `std/db` & `vendor/sqlite` |

## Part IV — Systems & Low-Level

| Chapter | Built on | You learn |
| --- | --- | --- |
| [14 Low-level data layout](chapters/14-layout.txt) | memory layout | `packed struct` bitfields, `union`, `align(N)` cache lines, `#sizeof`/`#alignof` |
| [15 SIMD vector math](chapters/15-simd.txt) | vectorized math | `f32x4` operators, `#cast` splats, `core/simd` reductions and clamping |
| [16 Bare metal and operating system kernels](chapters/16-kernel.txt) | `projects/kernel-eval-v4` | `--board`, `#volatile_load`/`#volatile_store`, `#asm`, `export fn`, traps |
| [Current release & surface](reference.md) | auto-generated | release notes, CLI commands, targets, boards, lexicon, std layers, verified sample outputs |

## Building the site

```sh
python3 docs/site/build.py build/site
```

It compiles docs/site (with `DYN`, or `build/dyn-release`) and runs it on the
repository; open `build/site/index.html`. [docs/site/nav.txt](../site/nav.txt)
lists the pages in reading order: the chapters, then the guides. Code is
highlighted when the site is built, with the keywords, primitive types and
builtins read from the compiler's parser and `src/builtins.inc`; search
reads `search.json`, built at the same time. Search needs the site served
over HTTP (`python3 -m http.server -d build/site`); everything else works
from the files.

## Every sample compiles and stays in sync

`tests/book.py` (part of `tests/run.py`) takes every fenced block that
starts with a `dyn` fence line out of the chapters, checks its layout with
`dyn fmt --check`, builds it in debug and release, runs the host programs
that do not serve forever, and checks their output against
[outputs.json](outputs.json). A fence line can name `target=NAME`,
`board=NAME` or `test` (run with `dyn test`). Write each sample as a whole
`main.dyn`. It also verifies [reference.md](reference.md) (`tools/sync-book.py --check`),
checks surface and prose drift against the compiler (`tools/book-drift.py --check`),
builds the site and checks that every chapter and guide is listed, every page
is balanced HTML with no raw backticks leaking from chapter prose, every link
and `#anchor` resolves, and the search index points at real sections.

To refresh the Book after changing the compiler, language or standard library:

```sh
just sync-book      # dyn fix + fmt on Book samples & examples, refresh outputs.json, reference.md, std-index.md & guide.inc
just book-drift     # list any compiler/std surface changes or stale prose against src/removed_*.inc
just book-check     # run tests/book.py end to end
```

When a release or feature changes the language/std surface, update the affected
chapters (or run `python3 tools/book-drift.py --prompt` / `tools/book-auto-author.py`),
then record the synced baseline with `python3 tools/book-drift.py --update`.

## Publishing

[.github/workflows/book.yml](../../.github/workflows/book.yml) publishes the
site to GitHub Pages on every push to `main` touching the Book, guides, site,
standard library or compiler tables, on every `v*` release tag, and when run by
hand. [.github/workflows/release.yml](../../.github/workflows/release.yml) gates
every release on `tests/book.py` so a release cannot publish with a stale or
broken Book. [.github/workflows/book-update.yml](../../.github/workflows/book-update.yml)
automates post-release / on-demand Book sync PRs (deterministic sync plus
optional AI-assisted prose updates when an API key secret is configured, gated
by `tests/book.py`). Pages must be set to deploy from GitHub Actions
(Settings > Pages > Source); until then the deploy job fails and nothing is
published.
