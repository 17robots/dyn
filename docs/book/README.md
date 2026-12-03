# The Dyn Book

A book that teaches Dyn by building programs: the nine projects in
[examples/](../../examples/README.md), a web service, a kernel and the tools
around them. The chapters are in [chapters/](chapters/), written in the page
format of [examples/08-site](../../examples/08-site/README.md). The
documentation site, the Book and the guides, is built by
[docs/site](../site/main.dyn), a generator written in Dyn that grew from it.

| Chapter | Built on | You learn |
| --- | --- | --- |
| [01 Getting started](chapters/01-start.txt) | a first program | install, modules, `dyn run`, `build`, `check`, `fmt`, `docs` |
| [02 Values, structs and loops](chapters/02-values.txt) | [01-life](../../examples/01-life) | constants, structs, fixed arrays, loops, pointers to mutate |
| [03 Files, arguments and failure](chapters/03-files.txt) | [02-wordcount](../../examples/02-wordcount) | `T!E`, `try`, `catch`, `io.Reader`, `defer`, exit codes |
| [04 Modules, enums and your own errors](chapters/04-modules.txt) | [03-todo](../../examples/03-todo) | modules of several files, enums, `case` on text, error enums |
| [05 Arenas, sub-arenas and pools](chapters/05-arenas.txt) | [04-journal](../../examples/04-journal) | arenas per lifetime, `sub_arena`, `pool.Pool`, `Heap`, undo |
| [06 Tagged enums and parsing](chapters/06-parsing.txt) | [05-calc](../../examples/05-calc) | payload variants, trees in an arena, recursive descent |
| [07 Data, maps and sorting](chapters/07-data.txt) | [06-ledger](../../examples/06-ledger) | `distinct type`, CSV, `map.Map`, `sort.sort_by`, function values |
| [08 Generic types](chapters/08-generics.txt) | [07-editor](../../examples/07-editor) | `Stack<T>`, generic functions, local modules, edits as data |
| [09 Directories, paths and safe HTML](chapters/09-site.txt) | [08-site](../../examples/08-site) | `fs.list`, `path`, `html.Writer`, scratch per unit of work |
| [10 Threads, thread pools and atomics](chapters/10-threads.txt) | [09-primes](../../examples/09-primes) | `thread.scope`, `std/thread/pool`, `core/sync/atomic` orderings |
| [11 A web service](chapters/11-web.txt) | 10-web, new here | stateless `evented.listen`, stateful `listen_with`, request arenas |
| [12 An operating system kernel](chapters/12-kernel.txt) | `projects/kernel-eval-v4` | boards, `#volatile_load`/`#volatile_store`, `#asm`, `export fn`, traps |
| [13 Tools and migrations](chapters/13-tools.txt) | the `dyn` command | `test`, `vet`, `fmt`, `fix`, targets, the language server |
| [14 Low-level data layout](chapters/14-layout.txt) | low-level data | `packed struct` bitfields, `union`, `align(N)` cache lines |
| [15 SIMD vector math](chapters/15-simd.txt) | vectorized math | `f32x4` operators, `#cast` splats, `core/simd` reductions and clamping |
| [16 Work-stealing fibers and thread-locals](chapters/16-fibers.txt) | lightweight concurrency | `fiber.WorkPool`, `pool_open`, `pool_yield`, `thread_local` |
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
