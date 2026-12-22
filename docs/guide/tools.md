# Tools

## The `dyn` command

| Command | Does |
| --- | --- |
| `dyn check DIR` | Parse and type-check a module; libraries need no `main`. `--targets a,b` or `--all-targets` checks once per target; `--strict` adds every `dyn vet --raw` finding |
| `dyn fix DIR` | Apply every certain fix `check` reports to the module's own files, repeat until none is left, then check; `--targets a,b` or `--all-targets` fixes every target's files |
| `dyn vet DIR` | Check, then report suspicious but valid code; exits 1 on findings. `--raw` (or `--strict`) also lists raw code |
| `dyn build DIR` | Build an executable (`--debug` default, or `--release`); `--strict` turns on `--check-memory` and `--race` and keeps overflow checks on even with `--no-check-overflow`, as it does for `run` and `test`. `--region-stats` prints per-region memory telemetry at program exit |
| `dyn run DIR` | Build and run; `dyn run DIR a b` passes `a b` to the program and returns its exit code. The program is cached: see [scripts](#scripts) |
| `dyn FILE.dyn ARGS` | Run a script: the same as `dyn run FILE.dyn ARGS`, for a `#!/usr/bin/env dyn` line |
| `dyn test DIR` | Run every `test_` function, `*_test.dyn` files included; see [tests, benchmarks and fuzzing](#tests-benchmarks-and-fuzzing) |
| `dyn bench DIR` | Time every `bench_` function in a release build |
| `dyn fuzz DIR` | Call every `fuzz_` function with generated inputs |
| `dyn fmt DIR` | Format every file in the module: one statement per line, `} else {` on one line, two-space indentation, a space after commas, one on each side of a binary operator, assignment and `:=`, one after a declared name's colon (`name: type`, `field: value`), a space before a block's or declaration's `{` (`fn main() {`, `struct P { x: i32 }`) and inside a struct literal's braces (`P{ x: 1 }`), no parentheses around a whole `if` or `for` condition (`if x > 2 {`) unless it holds a `catch` or a struct literal, and a guard (`if` whose block is one return, break or continue, no else) on one line when it fits in 100 columns; `--check` only reports, `--diff` prints a unified diff with three lines of context |
| `dyn docs DIR` | Print public declarations and their contracts; `--json` for tools |
| `dyn guide` | Print the guide built into this compiler: `--brief` for one page, or a topic such as `rules` |
| `dyn query DIR` | Export a semantic program index as JSON |
| `dyn lsp` | Run the language server on stdio |
| `dyn cache` | Inspect or clean the shared compilation cache |
| `dyn init [DIR]` | Create a starter Dyn project (`dyn.dcf`, `main.dyn`, `main_test.dyn`, `.gitignore`); `--lib` creates a library module |
| `dyn get` | Fetch the dependencies `dyn.dcf` names into `deps/`, pinned in `dyn.lock`; see [packages](packages.md) |

`dyn build DIR` names the executable after the directory and writes it in the current
directory: `dyn build .` inside `hello/` writes `./hello`. Run from the directory that holds
`hello/`, that name is the module directory itself, so `dyn build hello` writes `hello/hello`
(`hello\hello.exe` for Windows) instead; the `built` line names the file. `--output PATH`
chooses another name.

`check`, `build`, `run` and `fmt` also take a single file: `dyn run hello.dyn` builds a
module of that one file, which needs `fn main()` like a `main.dyn`. `dyn build hello.dyn`
writes `./hello`.

## Scripts

A single `.dyn` file runs like a script. Start it with `#!/usr/bin/env dyn`, make it
executable, and run it by name:

```text
$ cat count.dyn
#!/usr/bin/env dyn
use "std/console"
use process "std/process"

fn main() {
  program := process.start()
  console.println("{} arguments", program.args.len - 1)
}
$ chmod +x count.dyn
$ ./count.dyn a b
2 arguments
```

`dyn count.dyn a b` and `dyn run count.dyn a b` do the same. Every word after the script
goes to the program; for `dyn run`, options come before the script (`dyn run --release
count.dyn a`), or `--` ends them (`#!/usr/bin/env -S dyn run --release --`). The exit status
is the program's, and `dyn run` prints nothing of its own unless `--verbose`.

The first run builds the program and keeps it in the cache with a stamp: the size,
modification time and contents hash of every file the build read (the script, each imported
module's files, files read with `#load`, the compiler and its runtime objects) and the time of
each module directory, which changes when a file is added or removed. A later run stats those
files and, when none changed, executes the kept program without loading a source. A file whose
time is within two seconds of the stamp is compared by contents, since a coarse clock may not
show the edit. The key is the script's absolute path, the compiler, `DYN_SDK`, the target and
the build options, so `--release` and debug programs are kept side by side. `--no-cache`
builds into a temporary file and keeps nothing; `dyn cache clean` removes kept programs.

On x86_64 Linux, a script that imports `core/encoding/json`, `std/fs`, `std/net/http` and
`std/process` (157 files) starts in 0.4 ms once kept, against 57 ms for the first run with an
empty cache and 34 ms for a build that reuses cached objects, which is what every run did
before. A one-file hello world: 0.3 ms kept, 15 ms on the first run.

`dyn help` lists every option. Useful ones: `--target` to cross-compile,
`--diagnostics json` for machine-readable errors, `--timings`, `--region-stats`, `--no-cache`
and `--link PATH` to add a native object or library.

## The cache

Builds keep their work in one per-user cache directory: `DYN_CACHE_DIR` when set, else
`$XDG_CACHE_HOME/dyn`, else `~/.cache/dyn` (`%LOCALAPPDATA%\dyn` on Windows). It holds
native objects, the programs `dyn run` keeps, fetched packages, and one small stamp per
executable `dyn build` wrote, named by the executable's absolute path. When the stamp's
build key and the executable's contents still match, `dyn build` prints `cached PATH` and
writes nothing; nothing is left beside the output. `--no-cache` neither reads nor writes
the cache, `dyn cache stats` shows its size and `dyn cache clean` empties it.

## Tests, benchmarks and fuzzing

`dyn test`, `dyn bench` and `dyn fuzz` find functions by name in the module
and its `*_test.dyn` files and build one program that can call each of them.
They run that program once per function, in file order, with the environment
variable `DYN_HARNESS_INDEX` naming the function, so a panic ends only its own
function and the rest still run. `--filter TEXT` keeps the functions
whose names contain `TEXT`.

- `fn test_NAME()` passes when it returns and `fn test_NAME() !E` passes
  unless it fails. After a test's own output comes `PASS test_NAME` or
  `FAIL test_NAME`; a failure the test returned prints `error: VALUE` first.
  The run ends with the failing names and
  `test result: FAILED. N passed; M failed` (or `test result: ok. ...`), and
  the command fails when any test failed.
- `testing.expect_equal(actual, expected, message)` from `std/testing` panics
  with the message and both values, as `console.println` prints them. The
  stack trace of a debug build (the default) starts in `std/testing`; the
  next line is the call in the test:

  ```text
  2 + 2 is not 5
    expected: 5
    actual:   4
  stack trace:
    at std.testing.not_equal (.../std/testing/testing.dyn:37)
    at std.testing.expect_equal.i32 (.../std/testing/testing.dyn:24)
    at test_add_wrong (math/math_test.dyn:7)
  FAIL test_add_wrong
  ```
- `fn bench_NAME()` runs in a release build: ten calls to warm up, then
  eleven timed samples of `--iterations` calls (1000 by default). It prints
  the median and the slowest sample in nanoseconds per call alongside
  `allocs=<N>/op` and `bytes=<M>/op`. Pass `--budget FILE` to enforce per-benchmark
  allocation budgets (add `--update` to create or refresh the baseline file).
- `fn fuzz_NAME(input: []const u8)` gets `--iterations` inputs (1000 by
  default): empty, `[0]`, `[255]`, then up to 63 pseudo-random bytes from a
  fixed seed, so a run repeats exactly. A panic is the failure, and the
  command prints `FUZZ fuzz_NAME: FAILED` and fails.

A function with one of these prefixes but another shape (parameters a test
does not take, a result, type parameters) is not run, and the command warns
with its location. A module with no matching function prints
`no matching test functions found` and succeeds.

## Fixes

Some errors come with a fix. In text output it follows the snippet:

```text
main.dyn:5:12: error: 'strings.equal' moved to 'core/bytes' as 'bytes.equal'
 5 |   if strings.equal(a, b) {
   |      ^~~~~~~~~~~~~
 fix: replace 'strings.equal' with 'bytes.equal', and insert 'use "core/bytes"' at 2:1
```

A `fix:` keeps the program's meaning: a renamed std function, `for *const`
written as `for *`, or syntax from another language spelled the Dyn way
(`let x = 1` to `x := 1`, `while` to `for`, `x++` to `x += 1`, `x as u8`
to `#cast(u8, x)`, `elif` to `else if`, `func` or `def` to `fn`,
`const n = 1` to `const n := 1`, `and`, `or` and `not` to `&&`, `||` and
`!`, `for i := 0; i < n; i++ {` to `for i in 0..n {`, an array passed where a
slice goes to `values[..]`). `dyn fix` applies these. A
`suggestion:` is a guess, such as the closest name to a misspelled one, and
only a person or agent should apply it.

With `--diagnostics json`, each diagnostic that has one carries
`"fix": {"replacement", "path", "certain", "offset", "length", "range"}`:
replace `length` bytes at byte `offset` of `path` with `replacement`. `range`
gives the same span as lines and columns. A fix may carry `"also":
{"replacement", "offset", "length", "range"}`, a second edit in the same file
that belongs to it: apply both or neither. A removed std or vendor function
names its replacement in the message even when no fix is possible.

`dyn fix` is also the migration tool between releases: run it on a project
after upgrading, then work through what `check` still reports. When a std
module moves, `use` of the old path names the new one and `dyn fix` rewrites
it, keeping the old name with an alias when the new path ends differently.
`std/unicode/text` moved into `core/unicode`:

```text
main.dyn:1:5: error: module 'std/unicode/text' moved to 'core/unicode'; write use text "core/unicode" to keep the name 'text'
 1 | use "std/unicode/text"
   |     ^~~~~~~~~~~~~~~~~~
 fix: replace '"std/unicode/text"' with 'text "core/unicode"'
```

A member that moved to another module is rewritten with the `use` it needs
when it takes the same arguments (`fix: replace 'strings.equal' with
'bytes.equal', and insert 'use "core/bytes"' at 3:1`); otherwise the message
names the new module and member. A removed module names what replaces it,
and once nothing uses it `dyn fix` deletes its `use`. Renamed fields and
enum variants get the new name, a call whose shape changed is rewritten
(`math.wrapping_add(a, b)` becomes `#wrapping(a + b)`), and a `try`, `catch`
or `_ = ` on a call that no longer fails or returns is deleted. `dyn fix`
also writes `Enum.Variant` as `.Variant` where exactly that enum is
expected, and it fixes the module's `*_test.dyn` files too. See
[stability](stability.md#moving-std-modules).

`check` and `fix` see the files the target keeps: a file that starts with
`#target(kernel: windows)` is checked, and fixed, only for a Windows target.
`dyn fix app --targets x86_64-linux,aarch64-macos,x86_64-windows` checks each
named target in every pass, so all three kernels' files are migrated in one
run; `--all-targets` takes every target the compiler supports. Then
`check` reports each target after a `check TARGET` line and ends with how
many passed (`2 of 3 targets ok`); it fails when any target fails. A
program that is not meant for a target (bare metal, the browser) fails
there, which is why `--targets` names the ones that matter.

In an editor, `dyn lsp` publishes each fix in the diagnostic's `data.fix`
(`range`, `newText`, `certain`, and `also` with its own `range` and
`newText`) and offers it as a quick fix that makes every edit; a certain fix
is the preferred action.

The compiler generates machine code directly for every target, in debug and
release builds. There is no LLVM backend; `--backend llvm` reports an error.
See the [independent toolchain guide](independent-toolchain.md).

`dyn check` and `dyn vet` check the body of every function in your own code,
and of each std or vendor function your program can reach; the rest of a
library module is checked for its declarations only. Checking a library module
itself, as in `dyn check std/fs`, checks all of it.

The compiler reports errors only. `dyn vet` runs extra checks on valid code: it
flags importing one module under two names, locals that are never used, and a
`#cast` that an argument, return, field, typed local, assignment or index would
make anyway, such as `take(#cast(u64, count))` when `count` is a `u32`, or
one an operator would make, as in `#cast(u64, count) * size` for a `u64` size.
Casts that set a type stay: `wide := #cast(u64, n)`, an operand beside a
literal (`#cast(u64, n) * 2`), and casts on both operands. A cast is reported
only when every target agrees, so `#cast(i32, descriptor)` stays when
`socket.Descriptor` is `isize` on Windows.
It checks print templates the way Go vet checks printf: a call to a template
function (one that hands its template to `fmt.template_piece`, or passes its
template and values on to one, such as `console.println`, `strings.format` or a
wrapper of your own) with a literal template whose specs, braces or value count
are wrong; see [format templates](language.md#format-templates).
It also checks region usage and performance patterns:
- A struct with a `region` field that has no pointer, slice, `str`, or container fields (drop the dead `region` field).
- A tiny struct owning a `region` stored inside a `[..]T` or `map[K]V` (allocate in the parent region unless individual deletes must reclaim large RAM).
- A function marked `in region` that never allocates in the caller's region (remove `in region`).
- A loop-local allocation (`#alloc`, `#clone`, or `in region` call) living in an outer region without an inner `region scratch { ... }` (grows every iteration).
- An unconditional `#push` in a bounded loop on a fresh local `[..]T` without `#reserve(&xs, count)` before the loop.
- A redundant map lookup: `if k in m { ... m[k] ... }` hashes twice; use `m[k] catch ...` or `#upsert(&m, k, init)`.
- Whole-struct shallow copies (`dst.* = src.*`) of pointer/slice/`str`-bearing structs in `in region` functions (prefer explicit struct literals with `#clone(...)`).
- Unsynchronized reads or writes of mutable non-`thread_local` globals reachable from spawned threads (`thread.spawn`, `thread.scope_spawn`, `thread.parallel_for`, `posix.spawn`).
And it checks failure handling and handle ownership by shape:
- A struct local declared without a value and only ever passed by pointer is
  never read, so what the calls record in it is lost. An example is a state
  struct with a `failed` field that nothing checks. Write `_ = state` to drop
  it on purpose. A local passed to several calls, or to one call in a loop,
  is not reported: each call reads what the one before recorded.
- `catch err { }`: an empty block that binds the error drops it without
  saying so. Write `catch {}` to ignore the failure on purpose (vet's fix), or
  handle `err`.
- A result tested for being empty (`text.len == 0`) before the state its
  call filled in is read. An empty result can be a success, such as an empty
  file; test the state's own flag.
- A plain struct copied with `copy := original`, with both copies then passed by
  mutable pointer to the same cleanup function (such as `close_handle(&h)` and
  `close_handle(&copy)`). Built-in OS handles (`fs.File`, `net.Connection`, etc.)
  are `nocopy struct`s, so copying them is already a compile error in `dyn check`.
- A local's address, or a slice of a local array, stored through a
  parameter (`node.next = &item` where `node` is a parameter) or into memory
  allocated in an outer region (`#alloc(T)`). That memory outlives the
  function, so the address goes stale when it returns. Returning a local's
  address, escaping an inner `region`, or storing a local address in a global
  is a compile error.

Editors flag unused parameters except those named with a leading `_`, such as
`_signal` in a callback that ignores it.
Editors leave the cast check to `dyn vet`, since it checks every target.
`dyn vet --raw` also lists raw code in your program: every `#slice`, pointer
cast, untagged union field and size multiplication that can wrap, so a review
can see each new one. Language servers show the same findings as warnings.

`--strict` turns on every check a command has, so CI needs one flag:
`dyn check --strict` and `dyn vet --strict` fail on every vet finding, raw
code included, and `dyn build`, `dyn run` and `dyn test --strict` add
`--check-memory` and `--race` and keep the default overflow checks on even
with `--no-check-overflow`. Run `dyn check --strict`
and `dyn test --strict` in CI next to `dyn fmt --check`; kernels and other
code built on raw memory use plain `dyn vet` instead.
Editor packages for VS Code, Zed, Neovim, Helix and Sublime live in the
`dyn-editors` repository and all use `dyn lsp`.

None of the tools below add ownership annotations, garbage collection or an
effect system.

## Memory checks and `--region-stats`

Dyn makes the common memory mistakes compile-time errors and catches the rest cheaply:

- `dyn check` rejects returning a local's address, storing it in a global,
  returning an `any` or error value that holds one, escaping an inner `region`
  or `in x.mem` block, copying a `nocopy` `region`/`[..]T`/`map[K]V` or
  `nocopy struct` (including OS handles like `fs.File` and `net.Connection`), and
  mutating a container while a local borrow is still used.
- `dyn vet` flags memory & performance traps: dead `mem: region` fields, tiny
  `region`-owning structs in collections, unused `in region`, large static
  globals (`>= 1 MiB` bloating `.bss`), `O(N^2)` string growth in loops,
  loop-local allocations and scratch containers in outer regions, allocating
  statements in outer-region loops, missing `#reserve` on loops growing `[..]T`
  or `map[K]V`, blocking I/O or sleep and allocations inside a mutex lock,
  double map lookups, a local's address stored through a parameter, and closing
  two copies of one handle.
- `--check-memory` disables container free-list reuse, poisons and faults freed
  region pages and returned address-taken locals so stale accesses stop at first
  use. `dyn test --strict` turns it on alongside `--race` and overflow checks.
- `--region-stats` (with `dyn build` or `dyn run`) prints a tab-separated table
  at program exit with each region's `label`, `entries`, `peak_bytes`,
  `total_bytes`, `os_maps`, `resizes`, and `allocs` so you can size `limit:`
  and `block:` options and track allocation counts from real measurements.
- `std/testing` provides `alloc_begin()`, `alloc_used(mark)`,
  `alloc_count(mark)`, `expect_no_alloc`, `expect_alloc_at_most`, and
  `expect_alloc_count_at_most`, and `dyn bench` prints `allocs/op` and
  `bytes/op` alongside `ns/op`.

Follow the [memory rules](memory.md) for the rest.

## Semantic program database

```sh
dyn query app --target x86_64-linux > build/program.json
dyn-query build app --output build/program.sqlite
dyn-query symbol build/program.sqlite save_name
dyn-query callers build/program.sqlite save_name
dyn-query sql build/program.sqlite 'select name,type,path,line from symbols where kind=?' function
```

The SDK installs `dyn-query`; in a source checkout run `python3 tools/dyn-query.py`. Extraction resolves imports and types and
checks all loaded function bodies for the selected target. SQLite tables contain
symbols, parameters, fields, expression references, calls, types and source
dependencies. Function symbol types are return types; parameters are separate.
The database records compiler/source hashes and rejects queries after source,
module membership or compiler changes. Build with a quiescent workspace. It is a
local snapshot, not a transactional filesystem or a durable symbol-ID service.

Scope: expression references only; type-use syntax is not indexed. Dependencies
include transitive source dependencies. Foreign/indirect call effects remain
unknown. Source comments remain author contracts, not inferred ownership/effect
proofs. IDs are snapshot-local. Invalid programs produce no semantic index.
`dyn docs` remains useful for cheap syntax-only SDK declaration lookup.

## Bounded runtime observation

`core/observe` stores events in caller-owned memory. A `Log` contains an event slice,
count and saturating dropped count. `record`, `recorded` and `clear` allocate nothing.
Events carry kind, numeric resource/value and optional borrowed source/line labels.

File capabilities record denials and opened resources into a log attached
through `events`. Application code records its own events with `record`. The log
and labels must outlive recording. There is no implicit synchronization or
whole-program tracing. Use one log per worker or synchronize externally.
Build with `--region-stats` to measure per-region entries, peak/total bytes,
OS mappings, and container resizes at exit.

`slot_map.resolve` returns `*T!`, failing cleanly on a stale handle instead of
exposing stale storage.

## Capabilities and execution isolation

`std/fs/capability` is Linux-only. `Directory` is a `nocopy struct` borrowing a live directory descriptor;
its default descriptor is invalid. The owner closes it after consumers finish.
`read` permits one bounded read of a relative path beneath that directory, rejecting
absolute paths, parent escapes and symlinks with Linux `openat2`. Unsupported kernels
fail closed. It returns `usize!io.IoErr` and can record resource events.

This interface does not restrict arbitrary native code: raw syscalls remain possible.
For untrusted preview programs, use the separate runner:

```sh
dyn-sandbox app/main.dyn
# Explicitly expose an approved directory, read-only:
dyn-sandbox example.dyn --read ./fixtures
```

In a source checkout run `python3 tools/dyn-sandbox.py`. Linux, Bubblewrap, enabled user namespaces
and libseccomp are required. Missing isolation never falls back to native execution.
Compilation and execution use separate namespaces; networking and process creation
in user programs are denied. No home directory is mounted. Approved read/write paths
appear at `/cap/read/N` and `/cap/write/N`. Mount only data intended for the program.
The trusted `/usr` toolchain is visible read-only; do not place secrets there.

Default limits: 20-second compile, 3-second execution, 64-KiB captured output,
32-MiB individual files, 2-GiB compiler/256-MiB program address space per process.
Compiler process counts have bounded headroom relative to the host UID, not a cgroup
budget. These controls reduce exposure; kernel vulnerabilities and aggregate hostile
traffic remain outside this implementation's guarantee.

## Finding miscompiles

Debug and release builds of a program must print the same. Three tools check
that:

- `tests/release-parity.py` builds every runnable test and example both ways.
- `tools/fuzz-parity.py --count N` generates well-typed random programs and
  builds each in debug, release, `--opt-level 3` and on the tree code
  generator (`DYN_NO_SSA=1`). A program whose builds differ is saved under
  `build/fuzz-parity/`.
- `tools/bisect-passes.py PROJECT` names the optimization pass behind a
  release build that differs from debug. It rebuilds with `DYN_SKIP=<pass>`,
  which turns named optional passes off (`DYN_SKIP=hoist,inline`);
  `tests/optional-passes.py` checks that each of them really is optional.

## Benchmarks

`just bench-scale` measures cold `check`, debug and release builds on generated
programs and fails below the lines-per-second floors in
`tools/scale-benchmark.py`. `python3 tools/performance-suite.py` runs the wider
performance suite.

For a paired end-to-end comparison of a qualified compiler candidate with the
production artifact, build both first, then run on an idle machine:

```sh
python3 tools/compare-compilers.py --reference build/dyn-release \
  --candidate path/to/candidate/dyn --runs 5 \
  --output build/compiler-comparison
```

The output directory must be new. Both compilers receive the same generated
multi-module and flat sources, standard library, build flags, and job count.
Compiler order alternates; caches are disabled. The report retains each sample,
phase timings, binary/source/runtime hashes, build records, executable output
checks, artifact sizes, and peak RSS. RSS is a per-process maximum, not aggregate
simultaneous process-tree memory. No compiler default or performance threshold
changes. Override `--lines`, `--flat`, and `--jobs` to choose workload sizes and
parallelism. A short correctness smoke uses `--lines 1000 --flat 10 --runs 1`;
its timings are not evidence of a general speedup.

During the parser migration (preview 24) the handwritten parser made the
500k-line `check` about 1.9 times faster with about 40% less peak memory than the
Tree-sitter frontend, at eight jobs with matching outputs. Raw samples were local
build artifacts and are not retained.

Release-policy profiling uses an isolated standard-library workload and alternates
policy order. Run it separately from builds and other benchmarks:

```sh
python3 tools/performance-suite.py --samples 3 --profile-ir \
  --output build/release-profile
```

The report records cold-cache, warm-cache, novel-edit and executed-runtime samples,
artifact sizes, compiler/SDK hashes and command environments. Cold caches mean
empty compiler caches, not empty OS page caches. The optional IR profile emits a
separate monolithic optimized module; its size does not describe the modular
objects used in the timed builds. Per-module phase sums overlap under parallel
compilation and must not be treated as disjoint wall-clock costs.

A local three-sample run on 2026-10-13 produced these medians:

| Release policy | Cold build | Warm build | Edited build | Runtime | Executable bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Portable default | 0.135 s | 0.019 s | 0.071 s | 0.165 s | 29,576 |
| Native CPU | 0.147 s | 0.020 s | 0.072 s | 0.165 s | 35,000 |
| Optimization level 3 | 0.144 s | 0.019 s | 0.070 s | 0.166 s | 29,768 |
| No LTO | 0.154 s | 0.019 s | 0.046 s | 0.161 s | 150,264 |

All variants produced matching runtime output. Disabling LTO improved this edited
build but increased executable size about 5.1 times and slowed the cold build.
This single workload does not justify changing defaults. The separate optimized
IR outputs were 330,644 bytes for portable, 389,612 for native and 351,041 for O3,
each with 11 function definitions. The no-LTO monolithic IR matched portable;
that does not establish equivalence of their modular build paths. Raw evidence
is in `build/release-profile-final/{results,summary,ir-profiles}.json`.
