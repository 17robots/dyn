# Security model and review checklist

Dyn keeps allocation, ownership, foreign calls, and unsafe pointer conversion visible. Bounds,
nil, alignment and division checks remain enabled in release builds unless the compiler proves
them redundant. Integer overflow panics in every build, std included, unless the arithmetic is
inside `#wrapping(...)` or the build passes `--no-check-overflow`; shift counts are masked.
Regions group memory so it is freed together and check scope escapes and local container borrows at
compile time, but they do not prevent raw-pointer aliasing across calls, data races, or incorrect
foreign layouts; the [four memory rules](memory.md#four-rules), `--check-memory`, and `--race` cover those.

Trust boundaries:

- Parsers accept hostile source, JSON, URLs, HTTP, WebSocket, archive, regex, CLI, and environment
  bytes. They must bound lengths, reject overflow/noncanonical encodings, and use caller storage.
- TLS has two paths (see [TLS](tls.md)): `vendor/openssl/tls` delegates cryptography and certificate
  validation to OpenSSL 3 (pluggable into `std/net/http`, `std/db/postgres`, `std/db/redis`, and
  used by `vendor/openssl/http` and pluggable into `std/net/http`, `std/db/postgres`, and `std/db/redis` via `std/net/tls.Dialer`), while `std/net/tls` + `core/crypto` provide zero-dependency,
  **unaudited** pure-Dyn TLS 1.3 and crypto. For security-critical or compliance-sensitive
  production workloads, prefer `vendor/openssl/tls`; callers must always check every result,
  configure hostnames, and destroy owned provider objects.
- FFI and `rawptr` are unsafe boundaries. Generate bindings from the exact target headers, validate
  sizes/alignment, and never infer union, bitfield, callback, or ownership semantics.
- Filesystem paths and process arguments are untrusted capabilities. Open files named from
  outside through `fs.Root` (`fs.read_in`, `fs.open_in`), which rejects traversal, device names
  and links under the root (enforced in the kernel via `openat2` on Linux); avoid shell
  interpolation, and use explicit argument arrays.
- Concurrent code must synchronize shared mutable memory. Regions are not thread-safe unless an
  application supplies synchronization or partitions ownership.
- Safe-by-default (`#file(raw)`): files default to memory-safe Dyn. Raw pointer `#cast`/`#bitcast`,
  `#slice`, untagged `union` field access, `extern fn`, `extern` variables, `#file(link(...))`, and `#asm`
  require `#file(raw)` at the top of the file. Safe threading (`thread.spawn`, `thread.spawn_shared`,
  `thread.scope_spawn`, `thread.parallel_for`, `thread.parallel_for_slice`, `pool.submit`)
  enforces `Send`/`Sync` (with `*_raw` escape hatches taking `fn(rawptr)` / `rawptr` for `#file(raw)`
  files). Non-`#file(raw)` code also enforces call-site exclusivity (including local struct borrows and
  global-vs-parameter aliasing) and requires mutable globals in multi-threaded programs to be
  `Sync` (`sync.Locked<T>`, `core/sync/atomic`) or `thread_local`.
- Supply-chain & runtime sandboxing: `dyn.dcf` supports optional per-dependency `allow = [...]`
  capability ceilings (`fs`, `net`, `process`, `env`, `ffi`, `raw`, `check`; `[]` = pure), checked
  by `dyn vet --caps` alongside prebuilt binary blob detection in `deps/` and Trojan Source
  invisible BiDi character rejection. `dyn sandbox` supports `--net`, `--env <NAME>`, `--run <bin>`,
  `--max-mem <MB>`, and `--max-time <sec>`, and Linux programs can permanently lock down their
  filesystem via `std/os/sandbox.lockdown(...)` (Landlock + `PR_SET_NO_NEW_PRIVS`).
- Pluggable type checkers (`*_checker.dyn`): checkers compile in strict purity mode (no `#file(raw)`,
  `extern fn`, `export fn`, `#asm`, or ambient OS/FFI imports—only `std/checker`, pure `core/`
  modules, and pure local helpers), cache binaries in a `0700` user-owned directory verified with
  `lstat`, require `allow = ["check"]` in `dyn.dcf` for third-party dependencies, and are never
  auto-executed for untrusted repos on editor open in `dyn lsp` unless
  `DYN_LSP_ALLOW_LOCAL_CHECKERS=1` is set (pre-linked stdlib checkers always run safely in-process).

Release checklist: run `just test` and `just release-check`, review
new `rawptr`, `sys.syscall*` and foreign declarations, fuzz changed parsers, and test every affected native
target. Security-sensitive APIs document borrowing, ownership, capacity, provider errors, and any
data-dependent behavior. Dyn is pre-1.0 and has not received an independent security audit.

The std code that handles secrets (comparisons, ChaCha20, Poly1305, the
AEADs, X25519, Ed25519, P-256 signing, HMAC and base64) is checked for
secret-dependent branches and memory addresses in the emitted code, and with
a dudect timing test: see [constant-time crypto](constant-time.md).

## Candidate audit evidence

The 0.1 readiness work reproduced and fixed two compiler trust-boundary failures:
8192 nested groups could overflow the C stack, and a foreign three-word struct
passed by value produced an incorrect runtime result. A shared iterative syntax
check now prevents recursive consumers from seeing trees over 1024 levels; CLI
text/JSON and LSP recovery tests exercise that boundary. C-compatible struct calls
now use shared target ABI lowering; Dyn-only foreign storage fails before code
generation. Aggregate probes cover direct/indirect calls and callbacks. Raw pointer
adapters remain subject to layout and lifetime validation. These are specific fixes,
not a whole-program safety proof. Cooperative work budgets and cancellation bound
frontend work; blocking filesystem calls remain outside that deadline mechanism.

The existing fault-injection tests exercise allocation/read failures, while sanitizer
fuzzing compares compiler and incremental/fresh editor behavior. The readiness soak
adds contention/condition/semaphore/once and repeated storage/archive/database/process
execution. Keep run counts, seeds and duration with results. Neither a short soak nor
known-answer crypto tests establish resistance to all adversarial inputs or replace
an independent review. Source compilation and LSP operation are not sandbox boundaries.

Release evidence and unresolved native/provider/editor checks live in
[the release checklist](../internals/release.md). Public API reference counts are
an audit navigation aid, not a security or behavioral coverage percentage.
