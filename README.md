# Dyn compiler

Dyn is ready for public preview testing. Start with
[preview 59](https://github.com/17robots/dyn/releases/tag/v0.1.0-preview.59), then
[report bugs](https://github.com/17robots/dyn/issues). APIs may change between previews.
See the [changelog](CHANGELOG.md) for upgrade notes and code migrations.
The [documentation](docs/README.md) covers the language, the standard library
and the compiler; start with [idiomatic Dyn](docs/guide/idiomatic-dyn.md).

This repository contains the C bootstrap compiler, target runtime, SDK (`std/`
and optional native bindings in `vendor/`), compiler tools and regression tests.
The editor grammar lives in [17robots/tree-sitter-dyn](https://github.com/17robots/tree-sitter-dyn);
the compiler has its own parser.
Editor extensions and applications are separate projects.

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
[support scope](docs/internals/release.md#support-scope). Native runtime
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
objects. See [WebAssembly](docs/guide/webassembly.md) and the
[independent toolchain guide](docs/guide/independent-toolchain.md) for output
formats, supported optimization/profile behavior, and qualification limits.
The experimental `riscv64-none`, `riscv32-none` and `aarch64-none` targets build
bare-metal images for the QEMU `virt` board, and `thumbv7em-none` for the QEMU
`mps2-an500` board (Cortex-M7); see [bare metal](docs/guide/bare-metal.md).
`aarch64-android`, `x86_64-android`, `aarch64-ios` and `aarch64-ios-simulator`
build for phones; see [Android and iOS](docs/guide/mobile.md).
The LLVM backend implementation has been removed. Independent emission is now
the default and only backend, including textual exports.

## Install a preview

| System | Download from the release |
| --- | --- |
| Linux x64, glibc 2.39+ (Ubuntu 24.04 or current Arch) | `dyn-0.1.0-preview.59-linux-x86_64-glibc2.39.tar.gz` |
| Windows x64 (10/11 or Server 2022) | `dyn-0.1.0-preview.59-windows-x86_64.zip` |
| macOS 15+, Apple Silicon | `dyn-0.1.0-preview.59-macos-aarch64.tar.gz` |

The SDKs include the compiler, standard library, runtime, host linker and library
dependencies. LLVM, MSYS2 and Homebrew are not required to use the
prebuilt SDKs. Choose either mise or a manual download below.

### With mise

1. [Install mise](https://mise.jdx.dev/getting-started.html) (tested with 2026.9.9).
2. Create a directory for your program. Copy [mise.example.toml](mise.example.toml)
   into it as `mise.toml`, or copy the mise configuration from the release notes.
   Merge both Dyn tables if you already have a config; keep the platform checksums.
3. Run these commands in that directory (PowerShell, Bash or Zsh):

```sh
mise trust
mise install github:17robots/dyn
mise exec -- dyn version
```

Expected version: `dyn 0.1.0-preview.59`. No compiler checkout is needed.
`mise exec -- dyn ...` works without shell activation. To use plain `dyn`, follow
[mise's shell setup](https://mise.jdx.dev/getting-started.html).

For use across projects, merge the same two tables into your global mise config
(normally `~/.config/mise/config.toml`), then install as above.
[Configuration locations and overrides](https://mise.jdx.dev/configuration.html).

**Updating:** replace both Dyn tables with the next release's configuration and
run `mise install github:17robots/dyn` again. The current setup pins filenames and
checksums as well as the version; changing only the version or running
`mise upgrade --bump` is insufficient.

### Manual download

Download your SDK from the release table above and extract the whole archive.
Keep `bin`, `lib` and `share` together; copying only the executable is insufficient.
The release notes contain SHA-256 checksums. `runtime-sources` and GitHub's
"Source code" downloads are not needed to run Dyn.

On Linux/macOS, from the directory containing the downloaded archive:

```sh
# Linux; substitute the macos-aarch64 archive name on macOS.
tar -xzf dyn-0.1.0-preview.59-linux-x86_64-glibc2.39.tar.gz
./dyn-sdk/bin/dyn version
export PATH="$PWD/dyn-sdk/bin:$PATH"
```

On Windows, in PowerShell:

```powershell
Expand-Archive .\dyn-0.1.0-preview.59-windows-x86_64.zip -DestinationPath .\dyn-preview28
.\dyn-preview28\dyn-sdk\bin\dyn.exe version
$env:Path = "$PWD\dyn-preview28\dyn-sdk\bin;$env:Path"
```

These PATH changes last for the current shell. For future shells, add the SDK's
absolute `bin` path to your shell profile or Windows user Path setting.
macOS binaries are ad-hoc signed, not notarized; macOS may require you to approve
the downloaded application before running it.

## Run your first program

Create `hello/main.dyn` in your project directory:

```dyn
use "std/console"

fn main() {
  console.println("Hello, Dyn!")
}
```

With mise:

```sh
mise exec -- dyn check hello
mise exec -- dyn run hello
```

With a manual installation on PATH, use `dyn check hello` and `dyn run hello`.
Expected output: `Hello, Dyn!`. No package manifest is needed for this example.
To build an executable, use `dyn build hello`: next to the `hello` directory it
writes `hello/hello` (`hello\hello.exe` on Windows) and prints `built hello/hello`.
`--release` optimizes and `--output hello-app` names the file. Prefix with
`mise exec --` when using mise.

Standard streams are `io.stdin()`, `io.stdout()` and `io.stderr()` on all three
native hosts and WASI. They borrow process handles and use caller-owned buffers.
Use `core/bufio` for line input. Streams preserve bytes: Windows console encoding
follows its code page. `bufio.read_line` strips LF or CRLF and preserves lone CR.
Preview 3 callers must rename `terminal.stdin/stdout/stderr` to their `io`
equivalents. `std/terminal` retains Linux terminal controls and key decoding.

## Standard library contracts

The executable [memory patterns](docs/guide/memory-patterns.md) cover fixed budgets,
constant array sizes, explicit growth, scratch, retained output, and failure behavior.
Syntax changes go into the compiler's parser (`src/parser.c`) and, for editor
highlighting, the sibling `tree-sitter-dyn` grammar in the same change.

The current source tree provides these APIs and ownership contracts. Source changes
may be newer than the latest published preview.

| API | Contract |
| --- | --- |
| `std/fs` | Basic open/create/append/exclusive-create, read/write, seek/sync, close and stream adapters work on Linux, macOS and Windows. Directory traversal works on all three; metadata and atomic replacement remain Linux-specific; watching is available through the separate portable watch module. |
| `fs.File{}` | Unopened. Use `fs.take(&file)` to transfer ownership, `fs.borrow(&file)` for a view, and `adopt_handle`/`borrow_handle` for native handles. Closing a file that never opened, or one already closed, does nothing. |
| `bufio.read_line` | `line := try bufio.read_line(&reader)` returns the next line without LF or CRLF, preserving a lone CR; it borrows the reader's storage until the next read. `reader.ended` turns true at the end of the input. A line longer than the storage fails with `Capacity`, and the next read continues after it. |
| `process.arguments(arena)` | Includes argv[0]; descriptors and bytes belong to the arena. Unix preserves native bytes; Windows converts UTF-16 to UTF-8. Linux reads `/proc/self/cmdline`; macOS and Windows use native process data. |
| `time.monotonic_now()` / `realtime_now()` | Native clocks; monotonic measures durations, realtime uses Unix epoch. A target without a clock reads zero, and `sleep` returns at once where it cannot sleep (WASI, the browser). Date and duration helpers are portable. |
| `T!io.IoErr` | Fallible calls return their value or an `io.IoErr`; `try` passes a failure up and `catch` handles it. The kinds are portable, and `System(code)` keeps the original code. Parsers fail with `parse.ParseErr` and the byte offset. |
| `std/sync` | Atomics, mutexes, conditions, semaphores and once initialization work on Linux x64/ARM64, macOS ARM64 and Windows x64. Darwin mutexes use ownership-aware unfair locks; other waiters use native address waits. |
| `std/thread` / `std/net` / `std/net/socket` | Thread lifecycle and TCP/UDP, IPv4/IPv6, DNS, socket options and poll work on the native targets. Epoll remains Linux-only. Winsock initializes once per process. Darwin binaries require macOS 15 or newer. DNS uses native cryptographic entropy and portable UDP truncation detection for TCP fallback. |
| `net.Connection{}` / `net.Listener{}` | Inactive, including results from failed constructors. Successful values own their descriptors; do not copy owners. Stream adapters borrow the connection's address. Close each successful owner; writes to disconnected sockets return errors without SIGPIPE. |
| `std/fs/watch` | Non-recursive watches use Linux inotify, Windows asynchronous directory changes or macOS FSEvents. Inactive/failed opens are safe to close. Overflow requires rebuilding and reconciling the directory snapshot; consult the platform capabilities below. |
| `heap/encoding/json` | Parsing and both string-writing APIs reject invalid UTF-8. Arena parse failures rewind allocations. Streaming writer errors can leave earlier output written; `json.finish` reports the first one. |

File owners must not be copied; this remains a programmer obligation. A borrowed
file must not outlive its owner, and stream adapters borrow the File's address.
Use `defer` to close owners. Caller buffers back reads, buffered I/O and environment
values. `fs.read_all` and `process.arguments` allocate in your arena, rewind on
failure, and return memory valid until that arena is reset, rewound or destroyed.
No hidden heap ownership is transferred to the caller.

Migration: replace raw `File{ descriptor: ... }` construction with an explicit
adopt or borrow operation. Use `read_until` for byte-exact delimiters into a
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

`thread.spawn_with_size(&thread, bytes, entry, context)` owns the native stack
until successful join. Linux maps and releases it explicitly; Windows/macOS use
OS-managed stacks. The existing `spawn` borrows a caller stack on Linux and uses
its length as an OS stack-size request on Windows/macOS. The thread and context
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

## Build from source

Install Git and clone the public compiler repository, then choose your host below:

```sh
git clone https://github.com/17robots/dyn.git
cd dyn
```

These commands build current `main`. To build the published preview instead,
run `git checkout v0.1.0-preview.59` before continuing. Source builds normally report
`0.1.0-dev`; set `DYN_VERSION=0.1.0-preview.59` if you need that embedded version.
Source builds require their build-time libraries and linker to remain installed.

### Linux x64 (Ubuntu 24.04)

Building requires a C11 compiler and Python. LLVM headers, libraries, and linkers are not required.

```sh
sudo apt-get update
sudo apt-get install -y build-essential python3
python3 tools/build.py host
python3 tests/compiler-host.py
./build/dyn-release version
```

### macOS Apple Silicon

Install Xcode Command Line Tools (`xcode-select --install`) and
[Homebrew](https://brew.sh/), then run in Bash or Zsh:

```sh
brew install python
export CC=clang
python3 tools/build.py host
python3 tests/compiler-host.py
./build/dyn-release version
```

### Windows x64

Install [MSYS2](https://www.msys2.org/) and open its **CLANG64** shell. Run
`pacman -Syu` first, reopening the shell and repeating if MSYS2 requests it.
Clone the repository above if you have not already, then run from its directory:

```sh
pacman -S --needed git mingw-w64-clang-x86_64-clang mingw-w64-clang-x86_64-python
export CC=clang
python tools/build.py host
python tests/compiler-host.py
./build/dyn-release.exe version
```

Use `./build/dyn-release run path/to/project` (`.exe` on Windows) to try your
source build. Keep the compiler in its build directory so it can locate the SDK.

## Development and preview limits

The Linux full suite additionally needs `just`, Zig 0.16.0 and Python 3.12+;
[the CI setup](.github/actions/setup-compiler/action.yml) records the dependencies.
`just test` covers compiler, LSP, lifetime, semantic and ABI regressions.
[Native host CI](.github/workflows/compiler-hosts.yml) tests Windows/macOS compiler
and standard streams; native output jobs execute Windows x64/ARM64, macOS x64/ARM64 and ARM64
Linux probes, with RISC-V64 runtime and linker checks under QEMU. `python3 tests/standard-streams.py --host-only` tests host streams.
`python3 tests/stdlib-host.py` exercises portable files, ownership, arguments,
clocks and line boundaries in debug and release builds, also against installed SDKs.

For a local source installation on Linux/macOS:

```sh
PREFIX="$HOME/.local/opt/dyn" python3 tools/install.py --host
export PATH="$HOME/.local/opt/dyn/bin:$PATH"
dyn version
```

In CLANG64, use `python tools/install.py --host` with `PREFIX` set to your chosen
installation directory. This copies the SDK but does not bundle third-party host libraries. The release packaging jobs do.
`just package` creates the relocatable Linux SDK using the release build environment.

This is a preview, not a stable language/API promise. Intel Mac downloads,
Windows ARM downloads, Alpine/musl and older glibc are not supported by these SDKs.
Optional native providers and cross-target toolchains have additional requirements.
Native terminal controls remain Linux-only. Arenas and borrowed values require
explicit lifetime care; lifetime diagnostics are not general memory safety.
Use `dyn help`, `dyn docs MODULE --json` and `dyn query PROJECT --json` to explore.

## Report a bug

[Open an issue](https://github.com/17robots/dyn/issues/new) with your `dyn version`,
OS/architecture, installation method, exact command, full error and a small Dyn
program that reproduces it. For a crash or wrong output, include expected versus
actual behavior. Try debug and `--release` builds when the difference matters.

Releases are gated on compiler, native output, SDK and mise checks. Published tags
and assets are not replaced. Licenses stay in the archives; checksums and mise
configuration are in release notes; validation reports stay in Actions. The extra
Linux runtime-source archive supplies corresponding sources for bundled GNU libraries.

## License

Copyright (c) 2026 Matthew Dray <mdray@duck.com>. See [LICENSE](LICENSE) and
[third-party notices](THIRD_PARTY_NOTICES.md). Commercial application development
is allowed. Dyn modifications and independent distributions are restricted by the
license. This is source-available software, not open source.

### Performance controls and measurement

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

See [independent optimization](docs/guide/independent-toolchain.md) for pass coverage,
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
See [performance qualification](PERFORMANCE.md) for measured results and limits.

### Allocation and copying contracts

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
- `heap/container/hash`: the slot count is fixed when the table is made and
  insertion never allocates, so size the slots for the expected entry count.
  Seed `hash_bytes` from `std/crypto/random` for keys from untrusted input.
- `std/bytes/builder.reserve`: extends the last arena allocation in place when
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
and `mem.push_bytes(arena, n)`. See [memory patterns](docs/guide/memory-patterns.md).
