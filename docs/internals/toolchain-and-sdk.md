# Toolchain, SDK contracts and qualification

This page holds the compiler-internals and qualification notes that used to
open the top-level README. For learning Dyn, start with
[Dyn in brief](../guide/brief.md) instead.

## The repository

This repository contains the C bootstrap compiler, target runtime, SDK (`std/`
and optional native bindings in `vendor/`), compiler tools and regression tests.
The editor grammar lives in [17robots/tree-sitter-dyn](https://github.com/17robots/tree-sitter-dyn);
the compiler has its own parser.
Editor extensions and applications are separate projects. Syntax changes go
into the compiler's parser (`src/parser.c`) and, for editor highlighting, the
sibling `tree-sitter-dyn` grammar in the same change.

Builds cache the complete executable and invalidate it when source or build options
change. Use `--timings` to inspect compilation and `--no-cache` to force a rebuild.
Release optimization runs inside the compiler before independent native emission.
There is no LLVM or ThinLTO stage.

## Independent compiler

The compiler builds without LLVM headers, libraries, C++, or
`llvm-config`. On x86-64 Linux, using GCC and GNU binutils:

```sh
CC=gcc BUILD=build/no-llvm python3 tools/build.py dyn host
DYN_SDK="$PWD" build/no-llvm/dyn build path/to/program --output program
python3 tests/no-llvm.py
```

The compiler supports native debug/release executables, shared libraries,
objects, assembly and LLVM-text export, frontend commands, and the language
server. Independent release passes support optimization levels, host CPU
selection, remarks, and a strict text sample-profile subset. These are real
optimizations, but do not claim LLVM's complete optimization/performance parity.

The build includes cross-target runtimes for x86-64 Linux, AArch64 Linux, RISC-V64 Linux,
x86-64/AArch64 macOS, x86-64/AArch64 Windows, browser Wasm, and WASI Preview 1.
Not every target is natively qualified; see the
[support scope](release.md#support-scope). Native runtime
assembly is generated directly; portable support is compiled by Dyn itself.
No target Clang or assembler is required. GCC-only Linux packaging is available with:

```sh
BUILD=build/no-llvm python3 tools/package-sdk.py
```

The resulting host SDK does not bundle LLVM, LLD or C++ libraries. Packaging
checks debug/release compilation and standard-library execution after relocation.
The independent CI job builds from scratch with LLVM tool commands replaced by
failing sentinels, checks library dependencies and unresolved symbols, and tests
native execution, shared-library callbacks, all seven native targets, LSP,
and browser/WASI modules executed by Node without LLVM tools on PATH.
Separate jobs qualify native Windows emission with GCC and macOS emission with
system C tools; macOS packaging rejects non-system library dependencies.

Wasm browser modules and WASI Preview 1 commands also have independent code
generation, built-in object/archive linking, and directly generated runtime
objects. See [WebAssembly](../guide/webassembly.md) and the
[independent toolchain guide](../guide/independent-toolchain.md) for output
formats, supported optimization/profile behavior, and qualification limits.
The experimental `riscv64-none`, `riscv32-none` and `aarch64-none` targets build
bare-metal images for the QEMU `virt` board, and `thumbv7em-none` for the QEMU
`mps2-an500` board (Cortex-M7); see [bare metal](../guide/bare-metal.md).
`aarch64-android`, `x86_64-android`, `aarch64-ios` and `aarch64-ios-simulator`
build for phones; see [Android and iOS](../guide/mobile.md).
The LLVM backend implementation has been removed. Independent emission is now
the default and only backend, including textual exports.

## Standard library contracts

The executable [memory patterns](../guide/memory-patterns.md) cover fixed budgets,
constant array sizes, explicit growth, scratch, retained output, and failure behavior.

The current source tree provides these APIs and ownership contracts. Source changes
may be newer than the latest published preview.

| API | Contract |
| --- | --- |
| `std/fs` | Basic open/create/append/exclusive-create, read/write, seek/sync, close and stream adapters work on Linux, macOS and Windows. Directory traversal works on all three; metadata and atomic replacement remain Linux-specific; watching is available through the separate portable watch module. |
| `fs.File{}` | Unopened. A `File` is a plain handle: copies name the same descriptor, so decide which variable closes it (see [handles](../guide/memory.md#handles)). `fs.adopt_handle(handle)` wraps a native handle opened elsewhere. Closing a file that never opened, or one already closed, does nothing. |
| `console.stdin()` / `stdout()` / `stderr()` | Standard streams from `std/console` on the native hosts and WASI, as `io.Reader`/`io.Writer` values that borrow process handles and use caller-owned buffers. Use `core/bufio` for line input. Streams preserve bytes: Windows console encoding follows its code page. `std/terminal` keeps Linux terminal controls and key decoding. |
| `bufio.read_line` | `line := try bufio.read_line(&reader)` returns the next line without LF or CRLF, preserving a lone CR; it borrows the reader's storage until the next read. `reader.ended` turns true at the end of the input. A line longer than the storage fails with `Capacity`, and the next read continues after it. |
| `process.arguments(arena)` | Includes argv[0]; descriptors and bytes belong to the arena. Unix preserves native bytes; Windows converts UTF-16 to UTF-8. Linux reads `/proc/self/cmdline`; macOS and Windows use native process data. |
| `time.monotonic_now()` / `realtime_now()` | Native clocks; monotonic measures durations, realtime uses Unix epoch. A target without a clock reads zero, and `sleep` returns at once where it cannot sleep (WASI, the browser). Date and duration helpers are portable. |
| `T!io.IoErr` | Fallible calls return their value or an `io.IoErr`; `try` passes a failure up and `catch` handles it. The kinds are portable, and `System(code)` keeps the original code. Parsers fail with `parse.ParseErr` and the byte offset. |
| `std/sync` | Atomics, mutexes, conditions, semaphores and once initialization work on Linux x64/ARM64, macOS ARM64 and Windows x64. Darwin mutexes use ownership-aware unfair locks; other waiters use native address waits. |
| `std/thread` / `std/net` / `std/net/socket` | Thread lifecycle and TCP/UDP, IPv4/IPv6, DNS, socket options and poll work on the native targets. Epoll remains Linux-only. Winsock initializes once per process. Darwin binaries require macOS 15 or newer. DNS uses native cryptographic entropy and portable UDP truncation detection for TCP fallback. |
| `net.Connection{}` / `net.Listener{}` | Inactive, including results from failed constructors. Successful values own their descriptors; do not copy owners. Stream adapters borrow the connection's address. Close each successful owner; writes to disconnected sockets return errors without SIGPIPE. |
| `std/fs/watch` | Non-recursive watches use Linux inotify, Windows asynchronous directory changes or macOS FSEvents. Inactive/failed opens are safe to close. Overflow requires rebuilding and reconciling the directory snapshot; consult the platform capabilities below. |
| `heap/encoding/json` | Parsing and both string-writing APIs reject invalid UTF-8. Arena parse failures rewind allocations. Streaming writer errors can leave earlier output written; `json.finish` reports the first one. |

Close each file once, from the variable that owns it; other copies must not be
used after that close. Stream adapters borrow the File's address, so keep it alive
and unmoved while they are in use. Use `defer` to close owners. Caller buffers back reads, buffered I/O and environment
values. `fs.read_all` and `process.arguments` allocate in your arena, rewind on
failure, and return memory valid until that arena is reset, rewound or destroyed.
No hidden heap ownership is transferred to the caller.

Migration: replace raw `File{ descriptor: ... }` construction with
`fs.adopt_handle(handle)`. Use `read_until` for byte-exact delimiters into a
buffer you pass; it fails with `Capacity` when that buffer fills, and sets
`reader.ended` at the end of the input.

## Library qualification

`just test` includes fragmented CSV/XML inputs, malformed JSON and allocation
limits, socket/watch cleanup, generated binding ABI checks, and a small expression
compiler written in Dyn. The expression compiler tests scanning, precedence,
symbol lookup, bounded output and diagnostics; it is not a self-hosted Dyn compiler
or a bootstrap-equivalence test.

Native host CI executes stdlib contracts and the `vendor/tree_sitter` provider
lifecycle against each host's installed library. Linux also qualifies the selected providers
in `just test-vendors-native`. These gates qualify their named providers and host
versions, not every optional provider or every ABI/version combination.

`thread.spawn(arena, entry, context, thread.SpawnOptions{ stack_size: bytes })`
owns the native stack until successful join. Linux maps and releases it
explicitly; Windows/macOS use OS-managed stacks. With `SpawnOptions{ stack: bytes }`
it borrows a caller stack on Linux and uses its length as an OS stack-size
request on Windows/macOS. The thread and context
must remain valid and unmoved until join; live owners must not be copied.

Watcher owners and their caller output buffers must remain alive until successful
close. Windows/macOS allocate one bounded native state block and support 16
watches per owner. Windows waits for cancelled I/O completion before releasing
that block; macOS stops delivery and drains callbacks before release. Native
allocation/handle failures remain errors rather than successful silent skips.
Names are borrowed: copy them before the next `next()` call for portable code.

`HasCloseWrite`, `HasMoveCookies`, `HasDirectoryFlag`, `SupportedEvents` and
`FixedWatchCapacity` expose watcher capabilities. Linux provides close-write and
paired rename cookies. Windows provides rename actions without cookies or
close-write/directory flags. macOS events may coalesce; rename reports both move
bits and requests a rescan. Unsupported-only masks fail. Default `Changes` works
on every native platform; it does not promise unsupported details. Zero fixed
capacity on Linux means there is no userspace slot bound, while kernel quotas
still apply.

`tools/setup-vendor-tests.py` builds pinned optional test dependencies into the
build directory. `just test-vendors-all` requires all 23 raw-binding manifest
providers, native media/adapter workflows, and asset/UI sanitizer checks. Missing
providers fail the gate. The Linux gate also runs before release publication.
Reports record generated ABI fingerprints, provider metadata and source pins;
this is representative native qualification, not proof of every provider API or
Windows/macOS vendor support. Native host CI executes thread, synchronization,
network and watcher contracts on Windows/macOS; cross-linking is a separate check.

## Performance controls and measurement

The default release policy remains portable O2.

Ordinary native release executables compute function reachability before
optimization, retaining callbacks and global initialization while skipping unused
function bodies. Explicit object/assembly output, shared libraries, and builds
with external link inputs preserve public symbol roots. Debug and Wasm output
retain their existing policies. Object cache keys distinguish executables that
prune public functions from builds that retain them for external inputs.

O3 inlining estimates expression and aggregate work as well as statements,
caches callee costs, and limits total expansion. `--timings` separates scalar
optimization, inlining, SSA construction/optimization, register allocation,
machine emission, and object serialization. Backend phase totals aggregate work
across functions; they are contained within the overall native emission time.

Optional controls:

- `--cpu native` targets this host's CPU/features. Do not distribute that binary
  to machines lacking those features. Cross-target use is rejected; cache keys
  include the resolved CPU and features.
- `--release --opt-level 1`, `2`, or `3` selects independent optimization passes.
- `--release --debug-info` retains debug information alongside optimization.
- `--opt-remarks` reports actual transformations and disables caches for diagnostics.
- `--release --sample-profile profile.prof` accepts the documented text profile subset
  for bounded specialization. Profile content participates in cache identity.

See [independent optimization](../guide/independent-toolchain.md) for pass coverage,
profile syntax, and limitations. Measure runtime, size, and build time; higher
optimization levels are not universally faster.

Run the isolated cold/warm/edited/runtime matrix with:

```sh
python3 tools/performance-suite.py --dyn build/dyn-release --samples 7
python3 tools/benchmark.py --samples 7 --require-stable-output \
  --artifact build/program --output build/runtime.json -- build/program
```

The matrix writes raw JSON samples, executable sizes, stdout/checksums, compiler
version, timing and per-child resource usage into a new build directory. It edits
only its own fixture copy. Cold means an empty compiler cache with OS page caches
retained; edited samples use novel executed code, not alternating cached versions.
`max_rss_bytes` is the OS child maximum, **not** aggregate concurrent process-tree
memory. Compare on the same machine and toolchain, without competing builds.
The general benchmark runner also supports `--reset-dir` for cold builds; both
compiler cache and output artifact must be inside that dedicated directory.
See [performance qualification](../../PERFORMANCE.md) for measured results and limits.

## Allocation and copying contracts

Dyn arrays and structs have value semantics; slices borrow their backing storage.
Copying a slice or an arena/container handle does not clone its backing allocation.
Use pointers for intentional mutation; do not copy a live owning arena and release
both copies. Arena rewind/reset invalidates affected views. The compiler already
uses bounded memory copies for large values; pointer arguments are not assumed
non-aliasing merely because they are `const`.

- `core/bytes/search`: reusable KMP pattern with caller-owned prefix storage.
  Preparation is O(needle length), each search is O(text length), with no hidden
  allocation. Both needle and table must remain alive and unchanged. Prefer it
  for repeated searches or adversarial repeated-prefix input; simple one-off
  searches remain available in `core/bytes`.
- `heap/container/chain`: the slot count is fixed when the table is made and
  insertion never allocates, so size the slots for the expected entry count.
  `heap/container/map` grows instead; for keys from untrusted input, pass a seed
  from `std/crypto/random` to `map.make_with`.
- `strings.reserve` (`heap/strings`): extends the last arena allocation in place when
  possible; otherwise copies live bytes to new storage. Interleaved allocations
  can therefore increase retained storage. Reacquire views after mutation.
- `core/bufio`: large writes bypass staging copies while retaining a buffered tail.
  Short writes, ordering, partial errors and sticky errors retain their contracts.
- `std/testing.summarize`: caller-owned sample statistics without allocation;
  sorts samples in place. `heap/mem.arena_used` measures arena use, and
  `core/observe` supplies optional event records.

Performance changes must preserve empty inputs, overlap rules, arithmetic bounds,
allocation-failure behavior and ABI contracts. `tests/performance-contracts.py`
checks these alongside independent search oracles and compiler option/cache tests.

Allocation goes through arenas: `mem.push<T>(arena)`, `mem.push_array<T>(arena, n)`
and `mem.push_bytes(arena, n)`. See [memory patterns](../guide/memory-patterns.md).
