# Dyn documentation

## Which document should I read?

| If you want to… | Start here |
| --- | --- |
| Learn Dyn step-by-step from zero | [**The Dyn Book**](book/README.md) (4 progressive parts, 16 tested chapters) |
| Get the whole language on one page | [**Dyn in brief**](guide/brief.md) (syntax, errors, arenas, std cheatsheet, "Not X, write Y") |
| Look up a module or function | [**Standard library**](guide/std.md), [**Vendor packages**](guide/vendor.md), or `dyn docs <module>` |
| Check exact grammar or semantics | [**Language reference**](guide/language.md) and [**Rules**](guide/rules.md) |
| Master arenas, pools, and collections | [**Memory & ownership**](guide/memory.md) and [**Collections**](guide/collections.md) |
| Build web apps, Wasm, FFI, or kernels | [**Web apps**](guide/web-apps.md), [**WebAssembly**](guide/webassembly.md), [**FFI**](guide/ffi.md), [**Bare metal**](guide/bare-metal.md) |

All of this documentation (plus 207 generated API & Vendor reference pages) is published as one site at [17robots.github.io/dyn](https://17robots.github.io/dyn/), built by the pure-Dyn generator in [docs/site](site/main.dyn). You can also browse [the runnable examples](../examples/README.md) or [the single-file tour](../examples/tour/main.dyn).

## Start & idioms

- [Dyn in brief](guide/brief.md): everything a newcomer needs on one page
- [Idiomatic Dyn](guide/idiomatic-dyn.md): writing clear, idiomatic Dyn
- [Language reference](guide/language.md): exact syntax, types, and evaluation rules
- [Rules](guide/rules.md): every language rule in one list
- [Style](guide/style.md): layout and naming conventions
- [Writing Dyn with an agent](guide/agent-guide.md): working with AI coding agents on Dyn

## Memory & collections

- [Memory and ownership](guide/memory.md): arenas, sub-arenas, lifetimes, and failure policy
- [Memory patterns](guide/memory-patterns.md): six tested runnable arena patterns
- [Collections](guide/collections.md): `strings.Builder`, `array.make`, `map.make`, `pool.make`, chunk & intrusive lists
- [Buffer contracts](guide/buffer-contracts.md): caller-buffer functions and `IoErr.Capacity`
- [Operation costs](guide/costs.md): performance characteristics of core operations

## Standard library & data

- [Standard library](guide/std.md): `core/` vs `heap/` vs `std/` conventions and task table
- [Std index](guide/std-index.md): every public declaration in one searchable list
- [TLS](guide/tls.md): pure-Dyn `std/net/tls` (TLS 1.3) vs OpenSSL `vendor/openssl/tls`
- [SQLite](guide/sqlite.md): embedded SQL via `vendor/sqlite` (for Postgres & Redis, see `std/db/`)
- [Constant-time crypto](guide/constant-time.md): constant-time primitives and verification

## Platforms & native bindings

- [Web applications](guide/web-apps.md): evented HTTP/1.1 & HTTP/2, sessions, CSRF, SSE/WebSockets
- [WebAssembly](guide/webassembly.md): WASI and browser DOM bindings
- [Bare metal](guide/bare-metal.md): targets, board `.dcf` files, traps, and kernels
- [Android and iOS](guide/mobile.md): mobile cross-compilation and ABI notes
- [C interop (FFI)](guide/ffi.md): calling C libraries and ABI rules
- [Vendor packages](guide/vendor.md): optional native bindings (`sqlite`, `window`, `sdl3`, `vulkan`, `opengl`, `tree_sitter`, etc.)
- [Target ABI notes](guide/target-abi-notes.md): native target qualification notes

## Tooling & policy

- [Tools](guide/tools.md): `dyn test`/`bench`/`fuzz`/`fmt`/`vet`/`fix`/`lsp`/`docs`
- [Packages](guide/packages.md): `dyn.dcf`, `dyn get`, and `dyn.lock`
- [Debugging](guide/debugging.md): DWARF, LLDB/GDB, `--check-memory`, `--race`
- [Independent toolchain](guide/independent-toolchain.md): Dyn's built-in backend, assembler, and linker
- [Security](guide/security.md): security model and review checklist
- [Stability](guide/stability.md): preview compatibility and support policy
- [Changelog](../CHANGELOG.md) and [migration guides](migrations/)

## Compiler internals

- [Toolchain, SDK contracts and qualification](internals/toolchain-and-sdk.md)
- [Compiler architecture](internals/compiler.md)
- [Shared frontend](internals/frontend.md): analysis used by the compiler and the language server
- [Settled decisions](internals/decisions.md)
- [Generics design](internals/generics-design.md)
- [Standard-library ABI](internals/standard-library-abi.md)
- [Reflection ABI](internals/reflection.md)
- [Releasing](internals/release.md)
- [Self-host plan](internals/selfhost-bootstrap.md)
- [Readiness review](internals/readiness-20261024.md)
- [Structural IR snapshot](internals/ir-dump.md)
- [Std contract migration](migrations/std-contracts-20261024.md)
- [Language rules, 2026-11-08](migrations/language-rules-20261108.md)
- [Upgrading to 0.1.0-preview.31](migrations/0.1.0-preview.31.md)
- [Generics: one spelling (0.1.0-preview.32)](migrations/generics-one-spelling.md)
