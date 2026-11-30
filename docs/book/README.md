# The Dyn Book

A book that teaches Dyn by building programs: the nine projects in
[examples/](../../examples/README.md), a web service, a kernel and the tools
around them. The chapters are in [chapters/](chapters/), written in the page
format of [examples/08-site](../../examples/08-site/README.md), which builds
the book as a static site.

| Chapter | Built on | You learn |
| --- | --- | --- |
| [01 Getting started](chapters/01-start.txt) | a first program | install, modules, `dyn run`, `build`, `check`, `fmt`, `docs` |
| [02 Values, structs and loops](chapters/02-values.txt) | [01-life](../../examples/01-life) | constants, structs, fixed arrays, loops, pointers to mutate |
| [03 Files, arguments and failure](chapters/03-files.txt) | [02-wordcount](../../examples/02-wordcount) | `T!E`, `try`, `catch`, `io.Reader`, `defer`, exit codes |
| [04 Modules, enums and your own errors](chapters/04-modules.txt) | [03-todo](../../examples/03-todo) | modules of several files, enums, `case` on text, error enums |
| [05 Arenas and lifetimes](chapters/05-arenas.txt) | [04-journal](../../examples/04-journal) | arenas per lifetime, mark and rewind, undo |
| [06 Tagged enums and parsing](chapters/06-parsing.txt) | [05-calc](../../examples/05-calc) | payload variants, trees in an arena, recursive descent |
| [07 Data, maps and sorting](chapters/07-data.txt) | [06-ledger](../../examples/06-ledger) | `distinct type`, CSV, `map.Map`, `sort.sort_by`, function values |
| [08 Generic types](chapters/08-generics.txt) | [07-editor](../../examples/07-editor) | `Stack<T>`, generic functions, local modules, edits as data |
| [09 Directories, paths and safe HTML](chapters/09-site.txt) | [08-site](../../examples/08-site) | `fs.list`, `path`, `html.Writer`, scratch per unit of work |
| [10 Threads and atomics](chapters/10-threads.txt) | [09-primes](../../examples/09-primes) | `thread.spawn`, `join`, `core/sync/atomic` and its orderings |
| [11 A web service](chapters/11-web.txt) | 10-web, new here | the route table, handlers, `evented.serve_router`, request arenas |
| [12 An operating system kernel](chapters/12-kernel.txt) | `projects/kernel-eval-v4` | boards, `#volatile_load`/`#volatile_store`, `#asm`, `export fn`, traps |
| [13 Tools and migrations](chapters/13-tools.txt) | the `dyn` command | `test`, `vet`, `fmt`, `fix`, targets, the language server |

## Building the site

```sh
python3 docs/book/build.py build/book
```

It compiles examples/08-site (with `DYN`, or `build/dyn-release`) and runs it
on the chapters; open `build/book/index.html`. The index sorts pages by
title, so every title starts with its chapter number.

## Every sample compiles

`tests/book.py` (part of `tests/run.py`) takes every fenced block that
starts with a `dyn` fence line out of the chapters, checks its layout with
`dyn fmt --check`, builds it in debug and release, and runs the host programs
that do not serve forever. A fence line can name `target=NAME`,
`board=NAME` or `test` (run with `dyn test`). It also builds the site.
Write each sample as a whole `main.dyn`.

## Publishing

[.github/workflows/book.yml](../../.github/workflows/book.yml) publishes the
book to GitHub Pages on every push to `main` that touches `docs/book/` or
`examples/08-site/`, and when run by hand. It builds the compiler from the
same commit, runs `tests/book.py`, builds the site and deploys it. Pages
must be set to deploy from GitHub Actions (Settings > Pages > Source);
until then the deploy job fails and nothing is published.
