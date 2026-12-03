# Dyn documentation

**New to Dyn? Start with [Dyn in brief](guide/brief.md).** It is one page: the
work loop, a whole program, the shape of the language, failures, memory, where
things are in the standard library, and a "not X, write Y" table for habits
from Go, Rust, Zig and C.

Learn by building: [the examples](../examples/README.md) are nine small, tested programs, from
the Game of Life to a multi-threaded prime counter, each adding a few ideas to the last.
[The tour](../examples/tour/main.dyn) is a single program that runs, for the whole
language in one sitting. Then read [idiomatic Dyn](guide/idiomatic-dyn.md) and keep the
[language reference](guide/language.md) and [standard library](guide/std.md)
pages at hand. `dyn docs <module>` (e.g. `dyn docs json`, `dyn docs std/fs`,
or `dyn docs vendor/sqlite`) prints any module's declarations and contracts
straight from the source.

[The Dyn Book](book/README.md) follows the same projects chapter by chapter, then builds a
web service and a kernel. All of it is published as one site,
[17robots.github.io/dyn](https://17robots.github.io/dyn/), built by the Dyn program in
[docs/site](site/main.dyn).

## Writing Dyn

- [Dyn in brief](guide/brief.md): the start page, everything a newcomer needs on one page
- [Idiomatic Dyn](guide/idiomatic-dyn.md): how to write clear, correct Dyn
- [Language reference](guide/language.md): the exact rules
- [Rules](guide/rules.md): every language rule in one list
- [Style](guide/style.md): layout and naming
- [Memory and ownership](guide/memory.md): arenas, lifetimes and failure policy
- [Memory patterns](guide/memory-patterns.md): tested example programs
- [Buffer contracts](guide/buffer-contracts.md): caller-buffer functions and their errors
- [Collections](guide/collections.md): builder, string map and slot map
- [Standard library](guide/std.md): conventions and every package
- [Operation costs](guide/costs.md)
- [Writing Dyn with an agent](guide/agent-guide.md)

## Platforms and interop

- [C interop (FFI)](guide/ffi.md)
- [Vendor packages](guide/vendor.md): optional native library bindings
- [SQLite](guide/sqlite.md) and [TLS](guide/tls.md)
- [WebAssembly](guide/webassembly.md)

## Tools and process

- [Tools](guide/tools.md): the `dyn` command, queries, sandbox and benchmarks
- [Packages](guide/packages.md): `dyn get`, `dyn.dcf` and `dyn.lock`
- [Debugging](guide/debugging.md)
- [Security](guide/security.md) and [constant-time crypto](guide/constant-time.md)
- [Stability](guide/stability.md): what may change between releases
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
