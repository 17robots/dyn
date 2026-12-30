# Dyn

Dyn is a small, explicit systems language. Dynamic storage lives in lexical
`region { ... }` blocks (and struct-owned `mem: region` fields), bulk-reclaimed
on exit, with `in region` marking functions that allocate; failures are ordinary
return values (`T!E` with `try` and `catch`), and there is no garbage collector,
no hidden allocation and no exceptions: what you read is what runs. One
self-contained compiler builds native executables for Linux, macOS and Windows,
WebAssembly, phones and bare-metal boards, and ships with a batteries-included
standard library, a formatter, a test runner and a language server.

Dyn is in public preview: APIs may change between previews. The current
release is [preview 101](https://github.com/17robots/dyn/releases/tag/v0.1.0-preview.101);
the [changelog](CHANGELOG.md) has upgrade notes, and
[bug reports](https://github.com/17robots/dyn/issues) are welcome.

## Install a preview

| System | Download from the release |
| --- | --- |
| Linux x64, glibc 2.39+ (Ubuntu 24.04 or current Arch) | `dyn-0.1.0-preview.101-linux-x86_64-glibc2.39.tar.gz` |
| Windows x64 (10/11 or Server 2022) | `dyn-0.1.0-preview.101-windows-x86_64.zip` |
| macOS 15+, Apple Silicon | `dyn-0.1.0-preview.101-macos-aarch64.tar.gz` |

The SDKs include the compiler, standard library, runtime, host linker and library
dependencies. LLVM, MSYS2 and Homebrew are not required to use the
prebuilt SDKs. Choose either mise or a manual download below.

### Quick install (recommended)

On Linux x64 or macOS Apple Silicon (verifies SHA-256 checksums automatically):

```sh
curl -fsSL https://raw.githubusercontent.com/17robots/dyn/main/tools/install.sh | sh
```

On Windows x64 PowerShell:

```powershell
& ([scriptblock]::Create((irm https://raw.githubusercontent.com/17robots/dyn/main/tools/install.ps1)))
```

Pass `--version 0.1.0-preview.101` (or `-Version 0.1.0-preview.101` on Windows) to pin a specific release, or `--dir /custom/path` to choose the install prefix.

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

Expected version: `dyn 0.1.0-preview.101` (`dyn -V`, `dyn --version`, and `dyn version` all print it). No compiler checkout is needed.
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
tar -xzf dyn-0.1.0-preview.101-linux-x86_64-glibc2.39.tar.gz
./dyn-sdk/bin/dyn -V
export PATH="$PWD/dyn-sdk/bin:$PATH"
```

On Windows, in PowerShell:

```powershell
Expand-Archive .\dyn-0.1.0-preview.101-windows-x86_64.zip -DestinationPath .
.\dyn-sdk\bin\dyn.exe version
$env:Path = "$PWD\dyn-sdk\bin;$env:Path"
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
`mise exec --` when using mise. Run `dyn vet hello` too: it warns about valid
code that is likely wrong, such as a print template whose `{}` count does not
match its values.

### Everyday CLI helpers

- **Project & dependencies:** `dyn new <dir>` / `dyn init [--lib | --web] [dir]` scaffolds a starter project with `dyn.dcf` (`//@schema $dyn/manifest`), `dyn add <git-url|archive> [name] [--as <name>] [--rev <rev>] [--dir <dir>] [--no-get]` adds and fetches dependencies (writing `dyn.dcf` and `dyn.lock`), `dyn remove` / `dyn rm <name>` removes them, and `dyn get` fetches or checks pinned dependencies.
- **Zero-argument defaults & recursion:** `dyn check`, `dyn run`, `dyn build`, `dyn test`, `dyn fmt`, `dyn vet`, `dyn fix`, and `dyn query` all default to `.`; `dyn test ./...` (or `-r`) runs nested test modules, `dyn doc` aliases `dyn docs`, and `dyn test foo_test.dyn` runs a single test file with its sibling module files loaded.
- **Health check & version:** `dyn doctor [--json]` checks the compiler binary, SDK/`std` paths, optional C compiler, `dcf`, and `git`; `dyn -V` / `dyn --version` / `dyn version` print the compiler version.
- **Shell completions:** `dyn completions <bash|zsh|fish>` emits completion scripts for your shell.

## Where to go next

- [Dyn in brief](docs/guide/brief.md): one page with the work loop, a whole
  program, the rules that trip newcomers, and a "not X, write Y" table for
  Go, Rust, Zig and C habits. Start here.
- [The tour](examples/tour/main.dyn): the whole language in one file that
  runs (`dyn run examples/tour` in a clone of this repository).
- [The examples course](examples/README.md): nine small, tested programs,
  from the Game of Life to a multi-threaded prime counter.
- [Idiomatic Dyn](docs/guide/idiomatic-dyn.md): how to write clear, correct
  Dyn, and [the rules](docs/guide/rules.md), every language rule on one page.
- [The language reference](docs/guide/language.md), the
  [standard library](docs/guide/std.md) and `dyn docs MODULE` (for example
  `dyn docs json`) for the exact API, straight from the source.
- [All documentation](docs/README.md), including [the Dyn Book](docs/book/README.md).

## Build from source

Install Git and clone the public compiler repository, then choose your host below:

```sh
git clone https://github.com/17robots/dyn.git
cd dyn
```

These commands build current `main`. To build the published preview instead,
run `git checkout v0.1.0-preview.101` before continuing. Source builds normally report
`0.1.0-dev`; set `DYN_VERSION=0.1.0-preview.101` if you need that embedded version.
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
`just test` covers compiler, LSP, memory-check, semantic and ABI regressions.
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
Native terminal controls remain Linux-only. Dyn is memory smart, not memory safe: follow the
four memory rules in the guide, and run tests with `--strict` to catch what slips through.
Use `dyn help`, `dyn docs MODULE --json` and `dyn query PROJECT --json` to explore.

## Compiler, SDK and qualification notes

The compiler is a self-contained C program with its own native, WebAssembly
and bare-metal backends; it needs no LLVM, Clang or target assembler.
[Toolchain, SDK contracts and qualification](docs/internals/toolchain-and-sdk.md)
covers the repository layout, independent builds and packaging, per-platform
standard-library contracts, library qualification and performance controls.
The [independent toolchain guide](docs/guide/independent-toolchain.md) covers
output formats and optimization.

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

Copyright (c) 2026 Matthew Dray <mdray@duck.com>.

Dyn is dual-licensed under the [MIT License](LICENSE-MIT) and the
[Apache License, Version 2.0](LICENSE-APACHE) (`MIT OR Apache-2.0`), at your
option. See [LICENSE](LICENSE) and [third-party notices](THIRD_PARTY_NOTICES.md).

