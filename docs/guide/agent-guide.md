# Writing Dyn applications with an agent

Read [idiomatic Dyn](idiomatic-dyn.md) first. Exact rules live in
[language](language.md), [memory](memory.md), and [buffer contracts](buffer-contracts.md).
Use real declarations and executable examples rather than borrowing syntax or APIs
from C, Go, Rust or Zig.

## Look up, write, check, run

```sh
dyn guide --brief
dyn docs core/strings --json > build/strings-declarations.json
dyn check app --diagnostics json
dyn fix app
dyn build app --output build/app
./build/app
```

`dyn guide --brief` is one page of what to write and what not to bring from
Go, Rust, Zig or C. In JSON diagnostics, a `fix` with `"certain": true` is
safe to apply as given (`dyn fix` applies all of them, including normalizing
known-type enum `.Variant` and struct `.{ field: value }` shorthands); one
with `false` is a suggestion to judge. A fix with an `also` member has a
second edit in the same file, such as the `use` line a member moved to another
module needs; apply both or neither.

`dyn docs` takes a module directory. The SDK has two roots—`core/` (OS-free,
works on embedded/bare-metal; allocating functions declare `in region`) and
`std/` (needs an OS or browser)—plus `vendor/` for native library wrappers;
there is no `heap/` root. `core/...`, `std/...` and `vendor/...` resolve inside
the SDK, so the same command works from any directory. It needs no language
server and no entry point.

When a `core/...`, `std/...` or `vendor/...` path is absent in the current directory,
`dyn docs` resolves it through the compiler's SDK lookup, including `DYN_SDK`.
Existing local directories and files keep their normal meaning. SDK declaration
queries do not load the current project's manifest or link native providers.

Query an exported symbol with Python (no extra dependencies):

```sh
python3 - <<'PY'
import json
from pathlib import Path
report = json.loads(Path('build/strings-declarations.json').read_text())
for source in report['files']:
    for declaration in source['declarations']:
        if declaration['name'] == 'split':
            print(json.dumps({'path': source['path'], **declaration}, indent=2))
PY
```

Export is a live, compiler-parsed declaration index, **not** a semantic program
database. Schema 1 contains source paths, one-based line/column, kind, name,
declaration text, adjacent source comments, and parsed target directives. Function
bodies and private declarations are omitted. Comments describe author contracts;
they are not compiler-verified promises. `analysis=syntax-only` and
`target_selection=all-source-files` mean target-specific declarations are included
without proving their availability or resolving imports, types, callers, effects,
or lifetimes. Use `check --target ...` on the consuming application for validation.

The additive `contracts` object extracts one-line `Ownership:`, `Invalidation:`,
`Allocation:`, `Failure:`, and `Thread safety:` summaries from adjacent comments.
Keys are `ownership`, `invalidation`, `allocation`, `failure`, and `thread_safety`.
Missing summaries mean unspecified, not safe. Existing `source_comments` remains
the complete prose contract. These fields are not compiler-verified effects.

The non-cryptographic `source_fingerprint` covers loaded source paths and contents;
it is a local freshness hint, not a stable ID, security digest, or dependency hash.
Regenerate after changes, and record `dyn version` alongside saved indexes. Do not
accept a nonzero command exit status as a usable index. Parse errors produce no
partial index on stdout. JSON source comments retain their `//` prefixes.

## Decide storage before writing code

For every returned pointer/slice or retained callback context, answer:

1. Which storage contains it: input, caller output, active `region`, struct-owned `mem: region`, stack, or provider?
2. What event expires it: return, container mutation, next read, `#clear`, or `}` of its `region`?
3. Do all consumers finish before that event, including asynchronous work?
4. What happens on caller-buffer capacity or provider failure?

Prefer bounded caller output slices when practical. For dynamic storage, enter a lexical
`region { ... }` block (or `region scratch(buf[..]) { ... }` for fixed zero-syscall storage). A
function that allocates into the caller's region declares `in region` (or `in region out`, opening
an inner `region scratch(from: &out)` and using `in out { return mem.clone(tmp) }` for retained
output). Plain functions without `in region` or a `region` block cannot heap-allocate.

Use `limit:` to cap backing bytes on a region, and `label:` to name it in `--region-stats`.
By default, `#alloc`, `#alloc_many`, `#push`, `#reserve`, `#set`, and `mem.clone` panic safely on
exhaustion; use `#try_alloc`, `#try_alloc_many`, `#try_reserve`, or `mem.try_clone` to handle OOM
or `limit:` exhaustion with `try`/`catch`. Long-lived structs that own variable-sized
memory carry a `mem: region` field, which is `nocopy`, moves with `#take`, and auto-releases on scope exit,
overwrite, `#remove`/`#delete`, and `#clear`.

An `in region` signature does not imply deep copying: `strings.split` allocates its slice table in
the active region but borrows input bytes for every element. `json.parse` allocates nodes and
decoded strings in the active region (`json.parse_borrowed` borrows unescaped text from input).
Inspect the exact source contract. OS handles (`fs.File`, `fs.Directory`, `fs/watch.Watcher`,
`net.Connection`, `net.Listener`, `process.Child`, `process.Pipe`, `event.Queue`, `event.Waker`)
are `nocopy struct` values: borrow them with `&h`, move them with `#take(&h)`, and register
explicit cleanup (`defer fs.close(&file)`) inside the `region` block so LIFO `defer` closes the
native handle before its backing region ends. Exiting or clearing a region does not close files or
join threads.

## Current language idioms to follow

- **One error model (`T!E`):** Return plain error enums or paren-free enum unions (`T!A | B`,
  `!A | B`; parentheses are optional). Small `T!E` values (<= 24 bytes on 64-bit targets) return
  in registers.
- **Expression `if` / `case` and `yield` (no `break value`):** `break` only exits loops. Runtime
  `if` (with `else`) and `case` work as expressions (`if tls { 443 } else { 80 }`, `.Ok => "ok"`),
  and multi-statement value blocks in `if`, `case`, and `catch err { ... }` produce a value with
  `yield value` (or exit via `return`, `fail`, `break`, `continue`, or `#panic`). Use braceless
  `call() catch fail .Err` / `catch return 0` / `catch break` for one-line error exits.
- **Shorthands:** Write `.Variant` for an enum variant, `.{ field: value }` for an inferred struct
  literal, `Config{ port }` for field punning (`port: port`), and pass `[N]T` / `[..]T` directly to
  read-only `[]const T` parameters. Return-type generics also infer from known target types
  (`port: u16 = try parse.value(raw)`).
- **Iterators:** Advance with `next(&it)` returning `bool` (infallible) or `bool!E` (fallible)
  and read `it.item`, e.g. `for try fs.next_entry(&dir) { entry := dir.item ... }` and
  `for bytes.next_line(&lines) { line := lines.item ... }` (or `bytes.next(&parts)` for
  `bytes.splitter`), stopping when `next` returns `false` (`io.Reader` / `fs.File` EOF is 0 bytes read).
- **Container pops and lookups:** `core/container/{list,chain,slot_map,chunk}` return `*T!` on
  pops and lookups rather than sentinel stubs.

## Choose the guarantee you need

| Mechanism | Enforced or observed | Not established |
| --- | --- | --- |
| Compile-time escape & invalidation checks | Returning local addresses, escaping inner `region` / `in x.mem` values, storing locals in globals, mutating `[..]T`/`map[K]V` while local borrows are live, `nocopy` moves | Raw-pointer aliasing across separate functions |
| Runtime `active_count` pin check | Deterministic panic if a borrowed `mem: region` is cleared or destroyed while pinned | Synchronization across threads |
| Bounds/nil/alignment checks | Those checked access conditions | Raw foreign pointer validity |
| Slot-map handle lookup | Index and live generation in the supplied slot array | Backing identity, forgery resistance or validity of retained raw views |
| `mem.clone(val)` (`core/mem`) | Fallible deep copy of `str`, `[]T`, or plain non-`nocopy` struct into active region (`mem.clone_array`/`mem.clone_map` for containers) | Copying `nocopy` handles, raw pointers, or pointer-bearing payload enums (compile error) |
| `--check-memory` | Disables container free-list reuse; faults on use of freed region pages and returned address-taken locals | Stale bytes in foreign/C allocations |
| `--region-stats` | Per-region `entries`, `peak_bytes`, `total_bytes`, `os_maps`, and `resizes` at exit | Synchronization or foreign heap usage |
| `std/profile` | Bounded timing events and overflow count | Unlimited retention or owned event-name strings |

Use handles when objects die independently. Keep generation backing alive, initialize
it to zero once, and preserve it on reinitialization. Never serialize handles or
reuse cleared backing while stale handles exist. Reacquire borrowed slot views at
the point of use; copy retained values into disjoint caller storage. Copy pointer
and slice payloads separately when their backing must stay after the original goes.

Represent meaningful alternatives with enums when that removes contradictory fields.
Missing resources and validation failures remain normal program states. Do not add
an abstraction merely to label a state; choose behavior callers can use consistently.

## Validate behavior, not just compilation

The tested programs in [memory patterns](memory-patterns.md) show region grouping,
scratch reuse, struct-owned regions, and typed allocation. For new application code, test the actual result, exhausted capacity, cleanup on
failure, and retained output after scratch reuse. Report separately what compiled,
what ran, and what remains unverified. An AI success-rate claim needs an available
task corpus, compiler version, and reproducible results; example compilation alone
is not a general reliability score. `tools/agent-eval` is that corpus: seven
specified tools, graders, and a harness that counts first-try checks and
repair rounds for any agent command.

Semantic project queries, bounded events and sandbox execution are documented in
[tools](tools.md). They complement declaration exports.

Follow the [four memory rules](memory.md#four-rules), run `dyn vet`, and run tests with `--strict`.
