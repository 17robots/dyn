# Changelog

Upgrade notes for Dyn code and the agents that write it. Newest release first.
Preview 71 breaks existing code: integer overflow panics by default,
containers own their memory, and several std names changed.
[docs/migrations/0.1.0-preview.71.md](docs/migrations/0.1.0-preview.71.md)
shows each change with before and after code. Removed names print their
replacement, and `dyn fix` rewrites the mechanical ones.

## Upgrading

Pin the new version and its checksums from [`mise.example.toml`](mise.example.toml),
run `mise install`, and confirm with `dyn version`. Restart editor language
servers so they pick up the new `dyn`.

## 0.1.0-preview.106

Preview 106 completes the batteries-included 3-layer SDK rework (`vendor/ -> std/ -> core/` with zero `std -> vendor` imports and 5 canonical plug-and-play seams), adds cross-platform OpenSSL 3 support across Linux, macOS, and Windows, adds LLDB pretty-printers, brings macOS ARM64 & Windows x64 compiler host parity to CI, and introduces Stage 0 & Stage 1 self-hosting (`selfhost/syntax` & `selfhost/modules`).

- **Batteries-included 3-layer SDK & 5 canonical seams (`std/db/`, `std/net/tls/`, `vendor/`, `src/removed_modules.h`, `tools/std-lint.py`, `tests/db-seam.py`, `tests/vendor-seams.py`, `tests/openssl-pluggable-tls.py`):**
  - Enforce zero `std/ -> vendor/` imports across the entire SDK in `tools/std-lint.py` (removing the last legacy exemption by moving `std/net/http/evented/tls` to `vendor/openssl/http` with automatic `dyn fix` migration in `src/removed_modules.h`).
  - Unify pluggable TLS on a single canonical `std/net/tls.Dialer` & `std/net/tls.Transport` seam (`std/net/tls/transport.dyn`, `transport_raw.dyn`), removing duplicated `TlsTransport` definitions across `std/net/http`, `std/db/postgres`, and `std/db/redis`.
  - Add `std/db` (`db.Conn`, `db.Value`, `db.Row`, `db.Rows`, `db.ExecResult`, `db.in_tx`) with `$1` positional parameters and first-class adapters for `std/db/postgres` (`postgres.as_db`) and `vendor/sqlite` (`sqlite.as_db`).
  - Plug `vendor/` media and compression packages into `core/io` and `core/image`: streaming `zstd.Encoder` / `encoder_writer` (`io.Writer`), bidirectional `archive.open_reader_owned` & `archive.entry_reader` (`io.Reader`), `sdl3.surface_to_image` + `sdl3/image.{load_image,decode_image}` (`core/image.Image`), `stb/image_resize.resize_image` (`core/image.Image`), and region-allocating `lz4.{compress,decompress}`.
  - Add `vendor/manifest.json` indexing curated native C/C++ packages and update `docs/guide/` + `docs/book/`.
- **Cross-platform OpenSSL 3 & linker discovery (`vendor/openssl/`, `src/main.c`):**
  - Extend `vendor/openssl/tls` and `vendor/openssl/crypto` (including QUIC helpers `quic_{linux,darwin,windows}.dyn`) for Linux, macOS (Homebrew OpenSSL 3 discovery), and Windows.
- **LLDB pretty-printers & native CI host parity (`tools/debugger/dyn_lldb.py`, `tools/install.py`, `.github/workflows/compiler-hosts.yml`, `tests/native-debugger.py`):**
  - Ship `dyn_lldb.py` alongside `dyn_gdb.py` for rich LLDB formatting of Dyn `str`, slices, and regions, and add macOS ARM64 & Windows x64 compiler host tests to CI.
- **Self-hosting Stage 0 & Stage 1 (`selfhost/syntax/`, `selfhost/modules/`, `tests/selfhost-parser.py`, `tests/selfhost-modules.py`):**
  - Promote the node-for-node Dyn source parser to `selfhost/syntax` and add the Stage 1 module loader & target filter in `selfhost/modules`, gated by `just selfhost-ready`.

## 0.1.0-preview.105

Preview 105 fixes a broad set of `dyn lsp` bugs across navigation, semantic rename, completion, code actions, test files, and protocol compliance; adds narrow-width (`u8`/`i8`/`u16`/`i16`) SIMD, checked 32-bit multiply (`VP_MULO`), and full AArch64 NEON checked-vectorization parity; decouples `region_stats` in the runtime to shrink region-using binaries by another ~4–8 KiB; and adds `dyn test --json` plus `.gitattributes` scaffolding in `dyn init`/`dyn new`.

- **Language Server (`dyn lsp`) audit & fixes (`src/lsp_server.c`, `src/lsp_navigation.c`, `src/lsp_analysis.c`, `src/lsp_completion.c`, `src/lsp_actions.c`, `src/lsp_document.c`, `src/lsp_wire.h`, `src/analysis_cache.c`, `tests/lsp-regressions.py`):**
  - Fix `lsp_typed_symbol` raw-spelling fallback hijacking local variables, fields, enum variants, and calls (`DYN_EXPR_CALL`, `DYN_EXPR_STRUCT` field names, and declaration-site hits now resolve before any fallback).
  - Fix `textDocument/rename` & `references` for `struct`, `enum`, `type` aliases, enum variants (`DYN_EXPR_ENUM`), and struct literal fields (`Point{ x: 1 }`), reject keywords and missing `newName` with `-32602` instead of falling through to `references`, and reject numbers and `dyn.dcf` in `prepareRename`.
  - Include open `*_test.dyn` files and unsaved open buffers in LSP semantic analysis (`context.include_tests`), fix standalone `.dyn` cache hits in `dyn_analysis_cache_put`, eliminate false `unused-use` warnings on qualified struct literals (`mod.Point{...}`), and fix `EXP_PUBLIC` detection for unused diagnostics.
  - Fix `#` builtin completion to emit `textEdit` replacing `#` (eliminating `##` double-hash insertion), support multi-import lines, multiline/generic struct literals, innermost closure scopes, `catch` bindings, and reachable `errdefer`/`catch` snippets.
  - Fix `callHierarchy` malformed JSON on anonymous/prelude callees, `textDocument/formatting` negative-index underflow, `codeAction` URI/range extraction under alphabetically ordered JSON keys, `didChange` `"range": null`, `signatureHelp` on imported/generic calls and nested `fn` parameter types, multi-line hover fences, UTF-8-safe doc comment truncation, dirty-diagnostics recovery after `DYN_WORK_LIMIT`, and LSP `workspaceFolders`/`didSave`/`shutdown`/`exit` protocol handling.
- **Narrow-width SIMD, checked 32-bit multiply & AArch64 NEON parity (`src/backend/ssa_internal.h`, `src/backend/ssa_loop.c`, `src/backend/ssa_emit_x86.c`, `src/backend/ssa_a64.c`, `tests/checked-vec-and-strip.py`):**
  - Auto-vectorize widening `u8`/`i8`/`u16`/`i16` → `i64`/`u64` checked reductions (`VP_LOAD_S8`/`U8`/`S16`/`U16`) and native 8-bit/16-bit element-wise loops (wrapping + checked `+`/`-` with SIMD overflow bail-out) on x86-64 (SSE2/SSE4.1/AVX2) and AArch64 NEON.
  - Add checked 32-bit multiply auto-vectorization (`VP_MULO`) on x86-64 SSE4.1/AVX2 and AArch64 NEON with exact high-half overflow detection and scalar bail-out before stores.
  - Port widening checked reductions (`w32_sum_guard`) and element-wise checked `VP_ADDO`/`VP_SUBO`/`VP_MULO` (`ovf_bail`) to AArch64 NEON, verified under `qemu-aarch64`.
- **Leaner region-using binaries (`runtime/support/region.dyn`):**
  - Decouple `region_stats` behind a nil-by-default function-pointer hook installed only by `dyn_region_set_stats`, allowing `link_elf.c` to GC `region_stats` (4 KiB `.bss`), `region_stat_*`, and `dyn_region_bytes_eq` when `--region-stats` is unused (`sieve`/`sort`/`hashmap` 69.7 KiB → 39.7 KiB unstripped, 32.9 KiB with `--strip`).
- **Multi-agent & CLI ergonomics (`src/main.c`, `src/cli.c`, `src/package.c`, `tests/init-command.py`):**
  - Add `--json` to `dyn test` (including `--cached` and all-cached fast path) for structured machine-readable test reports.
  - Scaffold `.gitattributes` (`*.dyn merge=dyn`) in `dyn init` / `dyn new` alongside `.gitignore` (preserving existing files).

## 0.1.0-preview.104

Preview 104 brings major release binary-size reductions (up to 63% smaller with `--strip`, bringing small CLIs to 16.9 KiB alongside C), closes the remaining scalar loop gap on `sieve` (1.01× Clang `-O3`, 0.97× GCC `-O3`), unlocks auto-vectorization for idiomatic checked integer loops, extends scalar unrolling, and updates benchmark/merge-driver tooling.

- **Binary size reductions & `--strip` (`src/backend/driver.c`, `src/link_elf.c`, `src/link_macho.c`, `src/cli.c`, `src/ir.c`, `std/console/streams.dyn`, `core/io/io.dyn`, `core/fmt/fmt.dyn`):**
  - Add `--strip` to `dyn build` across ELF (omitting `.symtab`, `.strtab`, and non-`SHF_ALLOC` debug sections), Mach-O (omitting local symbols and STABS), and external linkers, hashed cleanly into build cache keys.
  - Split `runtime_support` ELF objects (`dynrt_support.o`) into per-global `.bss` and per-literal `.rodata` sections alongside per-function `.text` so unused runtime buffers (`region_shards`, `memory_text`) and diagnostic strings are garbage-collected (`.bss` on `fib` 25.4 KiB → 584 B).
  - Prune `any`-reflection reachability in `core.io.own_text` and `core.fmt.put_type_name` by moving reflection calls inside `_ =>`, and specialize release `console.{print,println,eprint,eprintln}` calls with plain literal `{}` templates and primitive arguments to a lean buffered fast path (`fib` 45.4 KiB → 18.8 KiB unstripped, 16.9 KiB with `--strip`).
- **Backend loop alignment, bool load-test fusion, checked integer auto-vectorization & scalar unrolling (`src/backend/ssa_driver.c`, `src/backend/ssa_late_opt.c`, `src/backend/ssa_emit_x86.c`, `src/backend/ssa_loop.c`, `tests/checked-vec-and-strip.py`):**
  - Fix `ssa_loop_alignment` for rotated latch-top loops so NOP padding lands before backward jump targets (never inside the loop), cutting `sieve` runtime by ~10% to 109.2 ms (1.01× Clang `-O3`, 0.97× GCC `-O3`).
  - Fuse single-use 8-bit `SO_LOAD` into branch-fused `SO_EXT(..., 1)` on x86-64 (`movzbl; test $1; jne` → `testb $1, mem; jne`).
  - Auto-vectorize widening `i32`/`u32` → `i64`/`u64` checked reductions (`VP_LOAD_S32`/`VP_LOAD_U32` with an O(1) pre-loop no-overflow guard across SSE2/SSE4.1/AVX2/AVX-512) and element-wise checked `i32`/`u32`/`i64`/`u64` `+`/`-` loops (`VP_ADDO`/`VP_SUBO` with SIMD overflow bail-out before stores so overflowing inputs panic at the exact index).
  - Extend `ssa_unroll_scalar` to inclusive `<=` bounds and top-level loop-invariant steps with loop-carried accumulators.
- **Benchmark & multi-agent repo hygiene (`tools/bench/o3-baseline.py`, `.gitattributes`):**
  - Update `tools/bench/o3-baseline.py` from pre-101 `#alloc([]T, n)` to `#alloc_many(T, n)`.
  - Add `.gitattributes` (`*.dyn merge=dyn`) and repository `jj` `merge-tools.dyn` configuration.

## 0.1.0-preview.103

Preview 103 adds multi-agent and high-concurrency workflow primitives directly to `dyn` while keeping plain `.dyn` files, `dyn lsp`, and Git/`jj` first-class: an AST-aware 3-way merge driver (`dyn merge-driver`), semantic symbol slicing and cross-file renaming (`dyn query --body`, `dyn rename`), portable cross-workspace compilation caching with transitive `closure_hash` test caching (`dyn test --cached`), and zero-checkout in-memory overlays (`--overlay`, `--overlay-dir`).

- **AST-aware 3-way merge driver (`src/merge_driver.c`, `src/cli.c`, `src/main.c`, `tests/merge-driver.py`):**
  - Add `dyn merge-driver <base> <ours> <theirs> [-o <path>]` for Git (`.gitattributes`) and `jj`, performing CST-based 3-way merges that deduplicate/sort `use` imports and file directives, merge disjoint top-level declarations (`fn`, `struct`, `enum`, `alias`, `const`, `var`) with their attached doc comments, emit localized conflict markers only on declarations modified differently by both sides, and canonically format clean merges via `dyn fmt`.
- **Semantic query bodies, canonical hashes & safe renaming (`src/decl_hash.h`, `src/query.c`, `src/rename.c`, `tests/query-and-rename.py`):**
  - Add comment- and whitespace-invariant `sig_hash` and `body_hash` fields to `dyn query`, add `--body` to emit exact declaration source slices (with doc comments and end locations), and persist query index responses under `$DYN_CACHE_DIR/index/` (bypassable with `--no-cache`).
  - Add `dyn rename <old-name> <new-name> [directory|file.dyn] [--file <substr>] [--dry-run] [--quiet]` to rename top-level symbols across project files (including `*_test.dyn`) while skipping comments, strings, and SDK files, validating collisions, and formatting touched files.
- **Portable cross-workspace cache & incremental test caching (`src/backend/ssa_cache.c`, `src/test_cache.c`, `src/main.c`, `tests/incremental-test-cache.py`):**
  - Normalize `FnCache` keys across workspace root paths so parallel Git worktrees and `jj` workspaces share compiled function artifacts automatically.
  - Add transitive `closure_hash` per-test caching via `dyn test --cached` (or `DYN_TEST_CACHE=1`), skipping unchanged `test_*` functions whose call-graph closure already passed.
- **Zero-checkout overlays (`src/main.c`, `src/cli.c`, `tests/overlay-check.py`):**
  - Add `--overlay <dst>=<src>` (repeatable) and `--overlay-dir <dir>` to `dyn check`, `dyn test`, `dyn build`, and `dyn query` to validate and test candidate `.dyn` edits in memory without mutating the working tree or creating a separate checkout.

## 0.1.0-preview.102

Preview 102 introduces Dyn's **Pluggable Type System (ABI v12)** with 7 pre-linked SDK checkers, unifies file directives under `#file(...)` and metadata queries under `#has_meta(...)` / `#metaof(...)`, adds expression `if`/`case` and `yield`, and ships broad runtime, compiler, LSP, and stdlib performance optimizations.

- **Pluggable Type System & 7 pre-linked SDK checkers (`src/checker_host.c`, `std/checker/`, `std/sync_check/`, `core/fmt/fmt_checker.dyn`, `std/vet/vet_checker.dyn`, `std/region_check/`, `std/taint/`, `std/effects/`, `std/units/`, `docs/guide/checkers.md`):**
  - Move ~6,150+ lines of specialized type/lint/escape/race passes out of C into sandboxed, read-only, pure-safe Dyn checkers pre-linked into the compiler (0% runtime overhead, erased before codegen; `DYN_NO_PRELINKED_CHECKERS=1` falls back to `.so`).
  - Auto-discover repo-local `*_checker.dyn` modules and validate checker purity and entrypoints (`check`, `vet`, `triggers`) at compile time; gate third-party `deps/` checkers behind `allow = ["check"]` and block local checkers in `dyn lsp` unless `DYN_LSP_ALLOW_LOCAL_CHECKERS=1`.
  - Add O(1) `seen_in_meta` fast-path gating and multi-core `checker.parallel_for` execution (0.0 ms overhead when unused; `region_check` and `fmt` parallelized across cores).
  - Tag `std/db/postgres` and `vendor/sqlite` SQL parameters with `#meta(taint.SqlSink)` for out-of-the-box compile-time SQLi checking, and add transitive `#meta(effects.NoIO)` / `MayIO` checking.
- **Unified directives, metadata & expressions (`src/parser_source.c`, `src/parser.c`, `src/sema.c`, `docs/guide/idiomatic-dyn.md`):**
  - Consolidate file directives into `#file(raw, no_race_check, link("..."), target(...))` and allow file-level `#meta(...)`.
  - Standardize `#meta(...)` for attaching metadata (including trailing `<T: struct #meta(Tag)>`), `#has_meta(...)` for queries and single-tag `&`-combined generic constraints, and `#metaof(...)` for compile-time metadata reads (removing runtime `TypeInfo.meta`).
  - Replace `#tie`/`#race_sync` builtins with `core/mem` metadata tags and `core/sync/atomic.race_sync()`, unify `#simd(.op, ...)` builtins, and add expression `if`/`case`, `yield`, and `catch` control-flow.
- **Runtime, LSP, compiler & stdlib performance (`runtime/`, `src/`, `std/`, `core/`):**
  - Inline bounded/lexical region allocations, avoid 128 KiB mmap cliffs, pool fiber stacks, optimize LSP `didOpen`/`didChange` latency with dep caching and gap-buffer edits, and accelerate `http`, `tls`, `postgres`, `redis`, `sync`, `json`, `csv`, `xml`, `protobuf`, `toml`, `deflate`, `image`, `font`, `ui`, `regex`, and `unicode`.

## 0.1.0-preview.101

Preview 101 delivers a language orthogonality overhaul (trimming redundant `#` builtins to 56), restores compile-time struct field defaults without `#init`, closes local `sema` safety holes (container iteration-mutation locking, enum `*p` borrow tracking across `if` matches and `#take`, and `any` stack-box escape checks), hardens untrusted-input decoders for bounded `region(limit: N)` exhaustion, and modularizes `sema.c`. This release breaks code using removed builtins; see [docs/migrations/0.1.0-preview.101.md](docs/migrations/0.1.0-preview.101.md) for the complete before/after table.

- **Orthogonal builtin & container surface (`src/parser.c`, `src/sema.c`, `src/builtins.h`, `core/mem/`, `core/reflect/`, `core/enums/`, `core/math/`, `tests/orthogonality-foundations.py`):**
  - Remove 10 redundant builtins (`#sizeof`, `#alignof`, `#offsetof`, `#variants`, `#min`, `#max`, `#init`, `#clone`, `#upsert`, `#simd_le`, plus the `#alloc(T, n)` and `#alloc(val)` overloads) with parser diagnostics pointing directly to their replacements (`#typeof(T).size`, `#typeof(T).alignment`, `reflect.field_offset`, `enums.all`, `math.min_value`/`max_value`, `mem.clone`/`try_clone`, `#set`, `#alloc_many`/`#try_alloc_many`).
  - Unify container builtins (`#get(&m, k) -> *V!`, `#set(&m, k, v) -> *V`, `#delete(&m, k) -> V!`, `#pop(&xs) -> T!`, `#remove(&xs, i) -> T`, `slice.swap_remove(&xs, i) -> T`, `#reserve`, `#try_reserve`).
  - Support discarded `catch` (`_ = expr catch { ... }`) treating the discarded result as `void` (auto-releasing `region`-owning `ok` values) and rejecting fallback values (`_ = expr catch val`).
- **Compile-time struct field defaults (`src/sema.c`, `tests/orthogonality-foundations.py`):**
  - Restore compile-time struct field defaults via pure compile-time desugaring in `sema` (zero IR/backend changes), applying to single struct values (`T{}`, `.{}`, uninitialized locals/mutable globals, `#alloc(T)`/`#try_alloc(T)`, `#take(&x)` reset, generic instantiations, and zero-arg `#variant(E, v)()`) while keeping bulk allocations (`[N]T`, `#alloc_many`, `#try_alloc_many`) pure zero.
- **Local O(1) safety hardening in `sema` (`src/sema_borrow.c`, `src/sema.c`, `src/sema_internal.h`):**
  - Add container iteration-mutation locking (`iter_locks[32]`) rejecting structural mutations (`#push`, `#pop`, `#remove`, `#clear`, `#reserve`, `#try_reserve`, `#set`, `#delete`, `#take`, overwrites, and mutable pointer arguments in direct/generic/indirect calls) to an actively iterated `[..]T` (including `xs[..]`) or `map[K]V` inside `for ... in`, while permitting element/value writes (`*x`, `xs[i]`, `*v`), disjoint sibling fields, and `*const` borrows.
  - Extend enum `*p` borrow tracking (`borrows[64]`) across `case` arms, `if x == .Variant(*p)`, and guard-style `if x != .Variant(*p)`, invalidate borrows on `#take(&x)`, and share `sema_check_call_borrows` across normal and generic calls.
  - Add `any` stack-box escape checking across struct/array/enum returns, global stores, `#push`/`#set` into parameter/global containers, and `#tie`/thread spawns.
- **Bounded-region decoders & bare-metal runtime (`runtime/support/{region.dyn,none.dyn}`, `core/encoding/`, `core/compress/`, `core/archive/zip/`, `core/image/`, `core/audio/wav/`, `core/font/`, `std/net/http/`):**
  - Add `dyn_region_set_page_provider` in `runtime/support/none.dyn` for custom bare-metal page providers.
  - Harden untrusted-input decoders/codecs across `core/` and `std/net/http` (`json`, `toml`, `xml`, `csv`, `cbor`, `msgpack`, `protobuf`, `binary/codec`, `base32`, `base64`, `hex`, `ini`, `mdesk`, `gzip`, `deflate`, `zip`, `png`, `jpeg`, `gif`, `bmp`, `tga`, `qoi`, `pnm`, `wav`, `font`, `http`) to fail cleanly with `ParseErr.TooLarge` / `IoErr.Capacity` on bounded `region(limit: N)` exhaustion.
- **Compiler modularization (`src/sema.c`, `src/sema_vet.c`, `src/sema_borrow.c`, `src/sema_comptime.c`, `tools/build.py`, `tools/backend/build.py`):**
  - Split `sema.c` (15,408 → 10,318 lines) by extracting `sema_vet.c`, `sema_borrow.c`, and `sema_comptime.c` with zero behavioral changes.

## 0.1.0-preview.100

Preview 100 delivers a comprehensive Day-1 CLI and workflow ergonomics upgrade, a parallel output-capturing `dyn test` runner with recursive module discovery, `dyn add`/`remove`/`doctor`/`completions`, sema AST pointer-invalidation fixes, and a refreshed documentation site with a command-palette search modal.

- **Day-1 CLI ergonomics (`src/cli.c`, `src/main.c`, `src/tooling.c`, `src/diagnostic.c`, `tests/day1-ux.py`, `tests/cli-ergonomics.py`):**
  - Default the target path to `.` across `check`, `vet`, `fix`, `build`, `run`, `fmt`, `query`, `test`, `bench`, and `fuzz` (including `dyn run -- <args>` forwarding flags cleanly to `.` while preserving `dyn run -- file.dyn <args>`).
  - Add `dyn new <dir>` (alias of `dyn init <dir>`), `dyn doc` (alias of `dyn docs`), `-V` / `--version`, `dyn --help <command>`, concise bare `dyn` usage, and fuzzy `--flag` / command typo suggestions without printing the full help wall.
  - Add `dyn doctor [--json]` (checking `dyn`, SDK `core/`/`std/`, optional C compiler, optional `dcf`, and `git`) and `dyn completions <bash|zsh|fish>`.
  - Add recursive `dyn fmt` (`dyn fmt`, `dyn fmt ./...`, `dyn fmt -r`) skipping `.*`, `deps`, `build`, `node_modules`, and `target`.
- **Test runner & watch mode (`src/main.c`, `tests/day1-ux.py`, `tests/test-isolation.py`):**
  - Run `dyn test` targets in parallel (`--jobs <1..256>`, deterministic output order) with per-test timing, TTY-aware ANSI color (`CLICOLOR_FORCE` / `NO_COLOR`), passing-test output capture (`--nocapture` / `--verbose` to show), and async-signal-safe `fork`/`execv`.
  - Add `dyn test ./...` and `dyn test -r` for multi-module test discovery with per-module headers, summary totals, and actionable hints when running `dyn test` in a parent directory with nested test modules.
  - Support `dyn test path/to/foo_test.dyn` loading sibling `.dyn` files in the module directory (and watching the module directory under `--watch`, as well as `--watch ./...`).
- **Package management (`src/package.c`, `tests/package-tool.py`, `tests/day1-ux.py`, `tests/init-command.py`):**
  - Add `dyn add <git-url|archive> [name] [--as|--name <name>] [--rev <rev>] [--dir <dir>] [--sha256 <hex>] [--no-get]` with automatic `dyn get`, atomic rollback on failure, and `sha256:`/uppercase digest normalization.
  - Add `dyn remove` / `dyn rm <name>` with transitive dependency cleanup in `dyn.lock` and `deps/`.
  - Preserve executable file permissions when `dyn get` copies vendored dependencies, emit `//@schema $dyn/manifest` in `dyn init`/`new`, and print concise next steps.
- **Compiler correctness & docs site (`src/sema.c`, `src/sema_internal.h`, `docs/site/`, `README.md`):**
  - Store `uint32_t` statement indices in `sema->active_loops` and reload `st` / `arm` / `p` across `sema_check_expr` and `sema_block` calls in `sema_stmt_checked` and `sema_case_v2` to eliminate AST pointer-invalidation bugs on array reallocation.
  - Refresh the documentation site (`docs/site/layout.dyn`, `site.css`, `site.js`) with a Precision Swiss layout and accessible full-viewport `Cmd/Ctrl+K` command-palette search modal.

## 0.1.0-preview.99

Preview 99 fixes `dyn lsp` workspace-root discovery for projects with a root `dyn.dcf` manifest above `src/`, enables `..` import completion for sibling workspace packages, and delivers major LSP and frontend/vet speedups on large multi-file projects.

- **LSP workspace-root discovery (`src/lsp_document.c`, `src/lsp_completion.c`, `src/lsp_internal.h`, `tests/lsp-contracts.py`):**
  - Check whether a `dyn.dcf` / `dyn.project` directory actually contains `.dyn` module files (`lsp_directory_has_module_dyn`) in `lsp_project_root` before treating it as the module root, so workspace manifests above `src/` fall back to the enclosing `main.dyn` or package directory and restore cross-file hover, go-to-definition, and completions.
  - Add `lsp_workspace_root` so `..` import completion works across sibling workspace packages, and add regression tests in `tests/lsp-contracts.py`.
- **LSP performance (`src/lsp_analysis.c`, `src/lsp_completion.c`, `src/lsp_document.c`, `src/lsp_navigation.c`, `src/lsp_internal.h`):**
  - Pre-filter inlay hints and binding-index spans to the requested document's source-map byte slice(s) and resolve lines via `line_starts` in O(1) instead of rescanning from byte 0 with `dyn_source_location`.
  - Add a cache-only `lsp_semantic_module_cached` fast path for dot/local completion and jump directly to the patched probe on mid-edit misses.
  - Replace the 512-entry linked-list `lsp_exports` LRU with a 1024-bucket hash table and O(1) LRU (4096 entries / 16 MiB), only analyze modules with open documents, reuse loaded `DynSources` on monolithic fallback, lazily skip sibling disk scans in `lsp_usage_build`, and pass `.skip_lowering = true` (plus `.lazy_library = true` on fallback).
- **Frontend & `dyn vet` loading (`src/module_rewrite.c`, `src/source.c`, `src/source_tree.c`):**
  - Speed up `text_uses_alias` with `memchr`, cache proven-used `(owner, alias)` pairs in `vet_unused_imports`, hoist alias lengths in `alias_shadowed`, short-circuit `source_target_directive` when `#target` is absent, and reuse `tree->has_reflection` in `dyn_source_prepare`.

## 0.1.0-preview.98

Preview 98 fixes a `dyn fix` regression where omitted nested struct fields with defaults caused `dyn fix` to elide the enclosing struct literal's type name on inferred `:=` initializers.

- **Compiler (`src/sema.c`, `tests/diagnostic-fixes.py`):**
  - Mark compiler-synthesized default structs in `sema_fresh_struct` as inferred (`.boolean = true`) so `struct_shorthand_fix` does not rewrite the outer `x := Outer{ ... }` literal to invalid `x := .{ ... }`.
  - Add a regression test in `tests/diagnostic-fixes.py` covering inferred `:=` vs explicitly typed struct initializers with omitted nested default fields.

## 0.1.0-preview.97

Preview 97 adds `dyn fix --vet` to auto-apply mechanical `dyn vet` warning fixes, dead-strips comptime-only `const info := #typeof(T)` locals, introduces `case` vs `#case` / `#typeof` diagnostics and quick-fixes, eliminates `#raw` from `core/enums` and `core/flags`, and lands SSA backend and core library speedups.

- **Comptime reflection & `dyn fix --vet` (`src/sema.c`, `src/ast_compact.c`, `src/main.c`, `src/cli.c`, `src/check.c`, `src/diagnostic.c`, `src/ir.c`):**
  - Dead-strip comptime-only `const info := #typeof(T)` locals so compile-time reflection pays zero runtime `TypeInfo` cost.
  - Add `dyn vet` and LSP diagnostics with quick-fixes guiding `case` vs `#case`, `#if`, and `const info := #typeof(...)` (plus targeted `dyn check` error hints when `const` is forgotten on `#typeof(...)` locals).
  - Add `dyn fix --vet` to auto-apply mechanical (`certain`) `dyn vet` warning fixes alongside `dyn check` fixes (supporting `--dry-run`, single files, and `--target`/`--targets`/`--all-targets`).
- **Safer & faster SDK (`core/enums`, `core/flags`, `core/bytes/search`, `core/crypto/core`, `std/testing/fuzz`):**
  - Drop `#raw` from `core/enums` (using `#variants(E)`) and remove `core/flags/reflect_raw.dyn` by porting `core/flags` to safe compile-time reflection (`#for`, `#field`, `#type`).
  - Speed up `core/bytes/search.find` via `bytes.find_byte` fast skipping, align 64-bit word volatile stores in `core/crypto/core.zeroize`, and refine `std/testing/fuzz`.
- **SSA backend & IR optimizations (`src/ir.c`, `src/native_opt.c`, `src/backend/`):**
  - Emit contiguous byte runs in string `case` leaves (`text_leaf`) so SSA collapses them into minimal 4/8-byte word compares.
  - Add loop-hot literal-parameter inlining, `dyn_region_alloc` nonnull/alignment IPA summaries, constant enum-tag return folding, subtraction-based unsigned bounds/nowrap proofs (`ssa_prove.c`), range resolution (`ssa_opt.c`), and register-copy / x86-64 codegen improvements.

## 0.1.0-preview.96

Preview 96 completes Dyn's flat compile-time and runtime reflection model with zero special-case syntax, adds `#type`, `#field`, and `#variant`, removes legacy `.(f)` / `.(v)` syntax with targeted diagnostics, enables zero-copy `any` boxing for addressable `nocopy` lvalues, and adds `[..]T` and `map[K]V` formatting in `core/fmt`.

- **Flat `TypeInfo` / `TypeKind` & `core/fmt` (`src/prelude.dyn`, `src/sema.c`, `core/fmt/`):**
  - Extend `TypeKind` with `DynArray`, `Map`, `Region`, `Union`, and `Simd`, and extend `TypeInfo` with `key_id: u64` and `is_const: bool`.
  - Box addressable `nocopy` lvalues into read-only `any` parameters in-place with zero copy while keeping non-addressable rvalues and copy-binding out of `any` rejected (Rule 27).
  - Add `[..]T` (`DynArray`) and `map[K]V` (`Map`) formatting in `core/fmt` so printing collections works out of the box.
- **Comptime reflection ergonomics (`src/parser.c`, `src/ast_compact.c`, `src/sema.c`, `core/`, `std/`, `vendor/sqlite/`):**
  - Propagate local `const info := #typeof(T)` bindings as compile-time values across `#if`, `#case`, `#for`, and `#type`, and prune dead branches in comptime `#case` over compile-time-known expressions (such as `#case info.kind`).
  - Add `#type(id)` (resolving a compile-time `u64` type ID back into a type), `#field(x, f)`, and `#variant(E, v)` / `#variant(v)`; remove legacy `x.(f)` / `E.(v)` / `.(v)` syntax with parser diagnostics pointing to the new builtins.
  - Migrate all SDK codecs across `core/`, `std/`, and `vendor/sqlite` (removing all `_sample` dummy-argument hacks and legacy `.(f)` / `.(v)` usage), and update `selfhost-parser`, guides, and the Book.
- **Tooling & stability (`src/sema.c`, `src/lsp_server.c`, `src/package.c`, `src/cli.c`, `src/sandbox.c`):**
  - Fix a `dyn check` SIGSEGV in `name_distance` / `suggest_name`, sync `lsp_is_keyword` with current keywords and SIMD types, update `dyn init` starter templates to `str`, and polish CLI help, diagnostic hints, and `dyn sandbox --check` / `--fmt`.

## 0.1.0-preview.92

Preview 92 introduces safe-by-default compilation (`#raw` opt-in), safe `std/thread` APIs, unified pure-Dyn `std/net/tls` and `std/fs.Root`, and language surface cleanups. See [docs/migrations/0.1.0-preview.92.md](docs/migrations/0.1.0-preview.92.md) for before-and-after upgrade guidance.

- **Safe-by-default security model & `#raw` opt-in (`src/sema.c`, `src/sema_ties.c`, `src/sema_regions.c`, `src/ast_compact_declarations.c`, `src/parser_source.c`, `core/`, `std/`):**
  - Gate low-level operations behind line-1 `#raw` with zero new keywords and zero runtime overhead: raw pointer `#cast`/`#bitcast`, `#slice`, `#cast(rawptr, *const T)`, untagged `union` reads, `extern fn`/vars, `export fn`, `#link`, `#asm`, `#volatile_load`/`#volatile_store`, `#no_race_check`, and `*_raw` thread-spawn APIs.
  - Enforce static memory & concurrency safety in safe code: call-site exclusivity (`f(&xs, &xs[0])` rejected; disjoint fields `&x.a, &x.b` allowed), global + parameter aliasing checks, local struct stashed-borrow tracking, uniform `Sync` / `thread_local` enforcement on multi-threaded mutable globals across user code, `core/`, and `std/`, no shadowing module-level types with locals, and LHS-before-RHS owned-region assignment (Rule 15) with clean `#init(p)` drop handling.
  - Trim `#raw` across the entire SDK from 57.4% to **80.7% safe** (**87.0%** of `core/`, including all 10 pure-Dyn crypto algorithms via `core/crypto/core.zeroize_value<T>`, JSON, HTML, `fmt`, `flags`, `bytes`, `slice`, `strings`, `mdesk`, `ui/box`, and `ui/font/cache`; **70.9%** of `std/`, with 97–100% safe TLS, HTTP/1.1/2/WebSocket/router, Postgres, Redis, DNS, `std/fs`, `std/net`, `std/testing`, and `std/fiber/pool`, plus safe `io.reader<T>`/`io.writer<T>` constructors).
- **SDK deduplication (`std/net/tls`, `std/fs`, `std/thread`, `vendor/openssl/tls`):**
  - Promote pure-Dyn TLS 1.3 (`std/net/tls13`) to `std/net/tls` (zero C dependencies, TLS 1.3 only) and move the OpenSSL 3 adapter to `vendor/openssl/tls`.
  - Fold `std/fs/capability` into `std/fs.Root` (Linux `openat2` with `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS` and `ENOSYS` fallback).
  - Unify `std/thread` around safe `Send`/`Sync` APIs (`spawn<C: Send>`, `spawn_shared<S: Sync>`, `scope_spawn*`, `parallel_for*`, `pool.submit*`, `posix.spawn*`) vs `#raw`-gated `*_raw` variants.
- **Compiler language upgrades (`src/parser*.c`, `src/ast_compact*.c`, `src/sema.c`, `src/sema_ctfe.c`, `src/sema_maps.c`, `src/ir.c`, `src/backend/dwarf.c`, `src/lsp_*.c`):**
  - Add non-capturing inline function literals (`fn(params) R { ... }`, optionally `in region`), lowering to plain function pointers with zero allocation, rejecting local captures, and supported across parser, parallel/serial AST lowering, sema, IR, `--emit-c`, LSP, and `tree-sitter-dyn` (with `has_fn_literal`/`has_compound_types`/`has_custom_maps` gating, `NAME`/first-char `parse()` dispatch, `struct_start` peek, and inline `charge()`/`CC_PUNCT` lexer fast paths cutting 36k-LOC `check` by `-13.2%` and 100k-LOC `--release` by `-5.9%` vs Stage 10).
  - Add bounded pure-function compile-time evaluation (`src/sema_ctfe.c`) for `const` values, lookup tables (CRC32, pure-Dyn `core/math` LUTs, lexer DFAs), cross-module `pub const`, and `#assert`.
  - Harden `map[K]V` keys with padding-safe structural field-by-field hashing and equality for plain structs and fixed arrays, plus custom `map[K, hash_fn, eq_fn]V` hooks supporting inline `fn` literals and cross-module type equivalence.
  - Emit per-iteration DWARF line rows and `DW_TAG_lexical_block` scopes for `#for` unrolls so debuggers step cleanly through compile-time expanded loops.
  - Propagate structured `io.ErrorContext` (`op`, `subject`, `code`, `detail`) across `core/io`, `std/fs`, `std/net/{http,tls}`, `std/db/{postgres,redis}`, and `vendor/sqlite` while keeping plain `io.IoErr` compact.
- **Comptime codecs & multi-domain SDK expansion (`core/`, `std/`, `vendor/`):**
  - Add 7 zero-reflection `#for`/`#meta` comptime codecs under `core/encoding/`: `cbor`, `msgpack`, `toml`, `csv`, `protobuf`, `binary`, and `xml`, and wire `core/net/grpc` framing/status to `protobuf.marshal<T>`/`unmarshal<T>`.
  - Add cloud & observability packages: `core/observe/{metrics,trace}`, `core/log/structured`, `std/event/fiber_net`, `std/sync/primitives`, and cancelable concurrency extensions in `std/sync/cancel` and `std/thread/pool`.
  - Add scientific, ML & GPU packages: `core/math/{linalg,stats,fixed,float_extra}`, `core/rand/pcg`, `vendor/ggml`, and `vendor/vulkan/compute`.
  - Add embedded & robotics packages (`--no-float` bare-metal clean across `riscv64-none`, `riscv32-none`, `thumbv7em-none`): `core/control`, `core/embedded/{can,mmio/bits}`, `core/arch/{riscv32,thumbv7em}`, `core/sync/{spsc,seqlock}`, `core/encoding/cobs`, and CTFE CRC tables in `core/hash/crc_extra`.
- **SSA SIMD promotion, sub-offset bounds proving & `core/math/linalg` kernels (`src/backend/ssa_*.c`, `core/math/linalg/linalg.dyn`):**
  - Preserve 128-bit SIMD register promotion across `SO_VLOAD_VEC`/`SO_VSTORE_VEC` (`REGION_SIMD` classification in `ssa_mem.c`), lower uniform non-zero 128-bit vector literals directly to register splats (`SO_VOP` with `aux2=-1`), add 3-operand FMA coalescing hints (`v->c`) in `ssa_regalloc.c`, extend `ssa_prove.c` for `<=u` (`CC_BE`/`CC_AE`) sub-offset overflow and slice-bounds proving (`i + 4`, `i + 8`, `i + 12` inside `for i + 16 <= n`), and fold constant offsets in `ssa_addressing` before `SO_LEA` chaining (eliminating address-gen `lea`s before `movups`).
  - Speed up general user SIMD loops by **14×–25×** and `o3-baseline` by **~4–5%** (`utf8` +25%; `0.555×` geomean vs Clang `-O3` and `0.661×` vs GCC `-O3`); upgrade `core/math/linalg` (`axpy_f32`, 4× unrolled `dot_f32`/`dot_f64`, and 4×8 / 4×4 register-blocked SIMD `gemm_f32`/`gemm_f64`) for **146×–376×** faster portable `--release` execution, beating Clang `-O3` generic on `axpy_f32` (1.10×), `gemm_f32` (1.47×), and `gemm_f64` (1.55×).
- **Language & surface cleanup (`src/`, `runtime/`, `core/`, `tools/`):**
  - Remove `distinct type` (use a single-field `struct` / `nocopy struct`), `TypeInfo.underlying_id`, `f16` scalar type (use `u16` storage + explicit conversion), `packed struct` bitfields (`field: T : W`; use packed integer fields with explicit shifts/masks), `#reverse` (use condition loops), `#adopt` (use struct-owned `mem: region` with O(1) `#take` or `in out { #clone(...) }`), narrow/256-bit SIMD types (keeping the 10 standard 128-bit vector types), `small_pages` / `huge_pages` region options, and legacy no-op CLI flags (`--backend`, `--no-lto`, `--check-overflow`).
- **Unified SSA backend across debug, release, and all targets (`src/backend/`):**
  - Replace `driver.c`'s parallel tree IR walker with a unified zero-phi, block-local fast debug SSA path (`ssa_debug_allocate`), deleting `allocation.inc`, `vector.inc`, and ~3,000+ lines of duplicate emitter code across 64-bit and 32-bit targets.
  - Shrink `SsaValue` from 104 to 64 bytes (one cache line), emit object files directly via `writev` (`backend_write_object_iov`), accelerate DWARF line encoding, and fix >4-leaf raw aggregate `abi_memory` routing.
- **Full-pipeline compiler speedups (`src/`):**
  - Table-driven `lex_cc` lexer fast paths (`parser.c`), parallelized AST `body_merge` (`ast_compact_declarations.inc`), O(1) open-addressed `ModuleInterface` declaration lookup (`module.c`), parallelized sema tie-inference iterations (`sema_ties.inc`), iterative `reachable_expression` (`ir_reachability.inc`), parallelized `scalar optimization` (`native_opt.c`), lifted thread-pool caps (`pool.c`), and a `sema_parallel.inc` rollback zero-length `memcpy` UB fix.
- **Release codegen & IPA runtime optimizations (`src/backend/ssa.inc`, `src/native_opt.c`, `src/backend/driver.c`):**
  - Whole-program IPA summaries for `readonly_fn`, `nonnull_params` (with natural struct/enum alignment and root reachability), and `nonnull_fields` (eliminating redundant pointer-field null/alignment checks and exposing dereferenceable pointer roots).
  - PGO-gated hot/cold function splitting (including `.rodata` switch jump-table patching for cold arms) and PGO hot-function layout ordering.
  - Loop and scalar SSA passes: `min_u(limit, len)` loop-header bounds-check hoisting (`ssa_hoist_bounds_min`), outer-to-inner multi-latch/nested loop memory-to-register promotion (`ssa_promote_loop_mem`), narrow unsigned store-to-load forwarding & disjoint-store join carry, write-only frame DSE, monotonic unsigned `SO_ADDO` phi bounds, dominator-scoped `CC_E` equality propagation, byte-compare/load combining, branchless flag-OR selects, `bool ^ 1` branch inversion, and reg-reg `test` / `SO_CMP → SO_SELECT` fusion.
  - x86-64 codegen & register allocation: frameless RSP-relative frames unlocking `%rbp` as a 6th callee-saved GP register on Linux SysV release builds (including stack canaries), sibling tail-call optimization (`jmp callee`), direct non-foreign `u32` `SO_RESULT` normalization, 32-bit checked arithmetic/compare/store forms, compact `0x6b` `imul imm8` encoding, exact live-hole (`ssa_dead_over`) clobber/split awareness, cold-aware 3-tier eviction density, inline `dyn_region_alloc` bump fast path, and aligned AVX2/SSE2 memory copies.

- **Modular C11 compiler architecture & zero-`.inc` build (`src/`, `tools/build.py`):**
  - Eliminate all `.inc` files across `src/` and `src/backend/` (splitting `ssa.inc` into phase/target `.c` translation units with `-MMD -MF` incremental depfiles and LTO release builds), shrink `SsaValue` from 64 to 32 bytes (`_Static_assert`) with intrusive `SsaValLink` lists and `SsaOpInfo` metadata, decouple register allocation via static `SsaTarget` descriptors, and add a structural `ssa_verify()` invariant checker (`DYN_VERIFY_SSA=1`).
- **Built-in `dyn bind` & `dyn sandbox` with zero-Python `bin/` install (`src/bind.c`, `src/bind_pp.c`, `src/sandbox.c`, `tools/install.py`):**
  - Replace `tools/dyn-bind.py`, `tools/dyn-sandbox.py`, and `tools/dyn-query.py` with built-in C11 subcommands (`dyn bind` with pure-C11 preprocessor, 128-bit const-expr evaluator, recursive-descent parser, and `--verify-layout`/`--run-layout`; `dyn sandbox` with Linux Bubblewrap + `libseccomp` fail-closed isolation and SHA-256 digests). `tools/install.py` now installs only the native `dyn` binary into `bin/`.
- **Stage 3–6 SSA optimizations, SROA, AVX2/VEX codegen, cross-target parity, JSONL speedups & hardening (`src/`, `src/backend/`, `runtime/`, `core/encoding/json/`, `core/parse/`):**
  - Add dominator-tree scoped GVN with commutative/comparison canonicalization, Wegman–Zadeck SCCP (`ssa_sccp.c`), multi-block Scalar Replacement of Aggregates (`ssa_sroa.c`) promoting non-escaping local structs into SSA registers across loops/branches, nested mutually-inductive downward phi bounds proving (`ssa_prove.c`), bitwise-OR/AND impossibility folds, 4× unroll-and-jam (`ssa_jam`), cold-call regalloc eviction fallback, FP two-address coalescing & caller-saved-first `SsaTarget` ordering, 3-address `lea`, direct-destination FMA (`vfmadd213`/`231`), 3-address VEX scalar/SIMD FP, AVX2 256-bit `axpy`/`svector`/FP-reduction `vloops`, shift-overflow unsigned pow2 `SO_MULO`/`SO_MULH` lowering, SSE2 64 B/iter + AVX2 128 B/iter + fast small-tail `SO_FILLMEM`, SIB shift-scale folding, loop-top latch rotation, shared-accumulator self-inlining, nested dead-hole register sharing, post-SIMD bounds-check coalescing, and jumbo (>= 8 MiB) THP retention in `runtime_pages` (`0.60×` geomean vs Clang `-O3` and `0.70×` vs GCC `-O3` across the 10-workload O3 benchmark suite, beating/matching GCC `-O3` on 10/10, and ~`1.02×` GCC `-O3` on `hashmap` and custom `quicksort`).
  - Further split large SSA monoliths cleanly into dedicated C11 translation units (`ssa_sroa.c`, `ssa_prove.c`, `ssa_late_opt.c`, `ssa_sccp.c`; zero `.inc` files).
  - Stage 7 optimizations & target parity (`src/native_opt.c`, `src/backend/`, `src/cli.c`): bit-exact `j,k → k,j` loop interchange into vectorized `SO_AXPY` (arrays & slices; `matmul` drops to `14.5 ms` portable / `8.1 ms` AVX-512, `0.25×` GCC `-O3` and `0.12×` Clang `-O3`), masked/if-converted vector loops & conditional reductions (`VP_CMP`/`VP_SELECT` + FP `SO_SELECT` across x86-64 SSE2/AVX2 and AArch64 NEON), 128-bit SLP vectorization (`2×f64`, `4×f32`, `4×i32`, `2×i64`), 512-bit AVX-512 EVEX codegen (`zmm`) under `--cpu native` (`SO_AXPY`, `SO_SVECTOR`, `SO_FILLMEM`, `SO_COPYN`), opt-in `--fp-contract=fast` FMA contraction across x86-64/AArch64/RV64 (keeping IEEE-754 bit-exact defaults), frame-offset `SO_LEA` rematerialization, `ssa_local_splits` inside loop-cached blocks & loop-cache eviction slot coloring, static indirect-call devirtualization + uniform fn-ptr/float/enum params + post-inline constant-branch pruning before IPA summaries, Win64 `r13–r15`/SEH/`vloops`, AArch64 `stp`/`ldp` prologue/epilogue pairing & logical bitmask immediates, RV64 `andi`/`ori`/`xori` & `slti`/`sltiu`, and a realistic 50k-LOC self-host compiler scale benchmark (`tools/bench/selfhost-scale.py`).
  - Stage 8 optimizations, target parity & compile-time polish (`src/backend/`): 512-bit AVX-512 EVEX codegen in general `ssa_vloops` (16×f32/i32, 8×f64/i64, masked `VP_CMP`/`VP_SELECT` via `vpternlog`, and bit-exact reductions), constant-step 4× runtime scalar loop unrolling (`ssa_unroll_scalar`), balanced O(log N) binary-search lowering for sparse multi-arm `case` statements (`ssa_case_binary`), intra- and cross-block Dead Store Elimination (`ssa_dse`), AArch64 `cbz`/`cbnz`/`tbz`/`tbnz` branch fusion + ELF sibling tail calls (`b sym`), RV64 `SO_SELECT` + `ssa_hoist_bounds_min` + shared compare cloning + ELF sibling tail calls (`tail`), and regalloc clobber-liveness memoization (`ssa_dead_at_clobber`) + `ssa_range`/`ssa_resolve_all`/`ssa_prove` compile-time trims.
  - WebAssembly SSA backend (`src/backend/ssa_wasm.c`, `src/backend/wasm_ssa.h`, `src/codegen_wasm.c`, `src/codegen_wasm_asm.c`): route `--release` `wasm32-browser` and `wasm32-wasi` builds through the full target-neutral SSA optimization pipeline (SCCP, GVN/CSE, SROA, DSE, loop hoisting/unswitching/strength reduction/unrolling, `v128` SIMD promotion & splat lowering, self-tail-call-to-loop lowering) with reducible-CFG Stackifier reconstruction, demand-driven/range-based `i32` narrowing, expression-tree stackification, linear-scan typed local reuse, back-edge phi coalescing, frameless emission, `br_table` / typed `*.select` assembly roundtrip support, and automatic per-function fallback (~2.8× geomean speedup over the direct tree emitter, matching Clang `-O3 --target=wasm32` within ~1.06×).
  - Stage 9 across-the-board general optimizations (`src/backend/ssa_loop.c`, `src/backend/ssa_wasm.c`, `src/backend/ssa_build.c`, `src/codegen_wasm.c`, `src/codegen_wasm_asm.c`): general runtime alias-check loop versioning (`ssa_version_alias_loops`) across native & Wasm (hoisting invariant pointer checks/loads and promoting invariant pointer accumulators to SSA phis, unlocking `ssa_vloops` and 4× unrolling on stateful loops), Wasm `v128` auto-vectorization (`ssa_vloops` 4×`f32`/`i32` & 2×`f64`/`i64` with runtime alias checks, masked `v128.bitselect`, stride-2 `i8x16.shuffle`, and 128-bit SLP), and Wasm internal multi-value returns eliminating `sret` stack frames for non-exported 2–4 leaf structs/slices/`str`/arrays.
  - Stage 10 across-the-board general optimizations (`src/backend/ssa_loop.c`, `src/backend/ssa_simd.c`, `src/backend/ssa_simd_emit.c`, `src/backend/ssa_a64.c`, `src/backend/ssa_emit_x86.c`, `src/backend/ssa_driver.c`, `src/backend/ssa_wasm.c`, `src/backend/ssa_opt.c`, `src/codegen_wasm_asm.c`): native register `SO_VOP` SIMD splats across x86-64/AArch64/Wasm, generalized 128-bit SLP (uniform scalar/constant splats, unary `neg`/`not`, commutative operand alignment, and `ssa_places_disjoint` load/store interleaving for in-place struct math), broader `ssa_vloops` (64-bit integer & 32/64-bit bitwise `xor`/`or`/`and` reductions, constant-count `shl`/`shr`/`sar` vector shifts, and Wasm `i32x4.mul`/`i64x2.mul` across x86-64/AArch64/Wasm), loop-contiguous hot-chain block placement with early-return deferral and natural loop-exit fallthrough (plus fixing spurious non-loop alignment NOPs in `ssa_loop_alignment`), Wasm `local.set; local.get → local.tee` peephole + fused `SO_CHECK`/`SO_SELECT`/`br_if` condition lowering + cross-load stackification, and general SSA `SO_SELECT`/`SO_CMP` algebraic folding.
  - Propagate non-null and alignment facts on `dyn_region_alloc` results (`element_address`/`element_align`), collapse bump-allocator wrap/fit checks to 2 comparisons (`next >= cur && next <= end`) with deferred `limit` loads, eliminate cross-block dead `SO_FILLMEM`/`SO_ZEROMEM` before overwriting `SO_COPYN`/`SO_COPYMEM`, and omit overlap checks on proven-disjoint `SO_COPYN` copies.
  - Port bulk `SO_FILLMEM` (NEON `stp q30, q30` with `--no-float` integer pair fallback on AArch64; aligned 64-bit `sd` on RV64), shift-overflow pow2 multiplies, AArch64 shifted-register addressing folds, and 16B/32B loop-header alignment to AArch64 and RISC-V 64.
  - Inline fixed-buffer region bump allocation (`region name(buf[..])`), zero-setup `.rodata` fast path in `dyn_json_text_prefix`, 64-byte stack fast path for short escaped JSON strings, SIMD-accelerated `string_body_from` / chunked `unescape`, inline leaf/integer dispatch in `parse_node_owned`, first-byte pre-filtered `object_get`, and wrapping base-10 + inlineable `parse_f64_into` fast paths in `core/parse` — cutting the 60k-record JSONL workload from ~41.1 ms to ~18.5 ms (~1.35× GCC/yyjson, ~2.4× faster than Rust `serde_json`).
  - Compiler hardening: eliminate 30+ latent realloc-invalidation heap-use-after-free assignments in `sema.c`/`sema_errors.c`, fix worker-thread `_Thread_local` SDK root leaks and nested-build SDK auto-discovery in `source.c`, and prevent `SO_COPY` self-cycles in `ssa_replace` during dead-loop phi collapsing (verified across full ASan/UBSan suite, 200 fuzz-parity programs, and 3,372-case AArch64/RV64 differential suites).

## 0.1.0-preview.91

- **Language & parser cleanups (`src/parser.c`, `src/parser_source.inc`, `src/sema.c`, `src/sema_errors.inc`, `src/diagnostic.c`):**
  - Make `if` and `case` statement-only and remove `break value` (`break` only exits loops), keeping `call() catch fallback` for value substitution and `call() catch err { ... }` for error handling and control-flow exit.
  - Allow paren-free error unions (`T!A | B` and `!A | B`) alongside optional parentheses, and extend `dyn fix` with `.{ ... }` struct-literal shorthand normalization (`struct_shorthand_fix`).
- **Two-root SDK (`core/` + `std/`), safe containers, `nocopy` handles, and unified iterators (`core/`, `std/`):**
  - Merge `heap/` into `core/` and delete `heap/errors`, leaving `core/` for pure portable Dyn (with allocation tracked per function via `in region` and unused functions DCE'd) and `std/` for OS/browser APIs; all 116 `core/` modules type-check on bare-metal targets (`riscv64-none`, `riscv32-none`, `thumbv7em-none`).
  - Migrate container `nil_node` stubs (`core/container/{list,chain,slot_map,chunk}`) to `*T!`, convert OS handles across Linux/macOS/Windows to `nocopy struct`, and unify iterators across `core/` and `std/` onto `bool` / `bool!E` + `it.item` (removing `.ended`).
- **Packed multi-register `T!E` return ABI (`src/backend/driver.c`, `src/backend/ssa.inc`, `src/backend/ssa_cache.inc`):**
  - Return small fallible payload enums (`T!E <= 24 B`) packed into 1–3 general-purpose registers (`RAX/RDX/RCX` on x86-64/Win64, `x0/x1/x2` on AArch64, `a0/a1/a2` on RV64) in both debug and release backends without changing memory layout or reflection.

## 0.1.0-preview.90

- **Region runtime & `--race` detector (`runtime/support/support.dyn`, `runtime/support/region.dyn`, `runtime/wasm_region/wasm_shims.dyn`):**
  - Clear `--race` shadow-table entries for freed/recycled region byte ranges (`race_clear_range`) in `region_release_blocks` and `dyn_region_clear`, eliminating false-positive data-race reports when a 64 KiB block recycled through `region_overflow_blocks` is reused by another thread — without bumping `race_epoch` or adding overhead when `--race` is off.
  - Add an 8-thread `concurrent-overflow-race` regression test in `tests/regions-stage3.py`.

## 0.1.0-preview.89

- **Region runtime & memory defaults (`runtime/support/`, `src/sema.c`, `src/parser.c`, `src/sema_regions.inc`):**
  - Add `zero_on_exit: true` for lexical, struct-owned, and fixed stack-buffer regions: volatile-scrubs touched bytes (`0..high_water_mark`) on scope exit, `#clear`, and container free, propagates across `#adopt`, and skips redundant zeroing on recycle (`blk.touched = 0`).
  - Default Linux region mappings to 4 KiB pages (`MADV_NOHUGEPAGE`), making `huge_pages: true` opt-in for dense `>= 2 MiB` compute arenas instead of requiring `small_pages: true`.
  - Add cross-thread block recycling via a bounded central `region_overflow_blocks` transfer list, and include `[<label>]` in runtime region pin panic diagnostics.
- **Owned vs. borrowed parsing (`heap/encoding/json`, `heap/strings`):**
  - Keep `json.parse` / `json.parse_bytes` and `strings.split_owned` 100% self-contained in the caller's region; statically reject escaping results from `json.parse_borrowed` and `strings.split` via `#tie(return, dep)`.
- **New `dyn vet` region guards & unified guide (`src/sema.c`, `docs/guide/memory.md`, `src/guide.inc`):**
  - Add 9 static `dyn vet` region guards catching `zero_on_exit: true` on large (`>= 1 MiB`), `huge_pages: true`, large-`#reserve` (`> 16 KiB`), or process-lifetime `main()` regions; redundant `small_pages: true`; no-op `huge_pages: true`; `block > limit`; oversized (`>= 64 KiB`) fixed stack-buffer regions; and LIFO `defer`-before-`region` use-after-free bugs.
  - Consolidate the canonical Region & Memory Guide (`dyn guide memory`) around the 4 compiler-enforced rules, 6 lifetime tiers (T0–T5), and 12 architecture rules.

## 0.1.0-preview.88

- **Compiler & LSP performance (`src/sema.c`, `src/lsp_*.c`, `src/analysis_cache.c`, `src/source.c`):**
  - Replace linear alias scans in `sema_find_struct`/`sema_find_enum` with `alias_names` hash lookups, and index `vet_copied_handles` with CSR buckets for O(E + L + P + S) checking.
  - Give prelude and dependency interface parts stable virtual `syntax_cache` keys, raise modular analysis cache budgets, unify interactive LSP requests (`hover`, `definition`, `inlayHint`, `semanticTokens`, `documentHighlight`, `completion`, `codeAction`) onto the modular cache, skip redundant semantic analysis in `signatureHelp`, hash-index `lsp_completion_locals`, cache `workspace/symbol`, and grow `LspOrigin`/linker relocation arrays dynamically.
- **Standard library, UI & vendor performance (`std/`, `heap/`, `vendor/`):**
  - Allocate `std/net/http/evented` per-connection buffers lazily and wake idle workers via `event.wake` on `stop()`, eliminating ~37.5 MiB/worker upfront allocation and permanent 10 Hz idle wakeups.
  - Add persistent Windows IOCP AFD polling (`std/event/windows.dyn`), O(1) fiber free-list and timer min-heap (`std/event/fiber.dyn`), and non-spinning Windows `process.capture` waits; cache `std/font/system` cmap coverage, `/etc/resolv.conf`, and immutable `std/net/tls13` default OS roots.
  - Bound `heap/ui/font/cache.dyn` glyph storage to a resettable 256 KiB slab with metric-only `cache_measure` (adding `font.advance`), fix O(L²) text wrapping and add vertical subtree culling in `heap/ui/box`, batch 2D OpenGL uploads with geometric VBO reuse, add tile culling and reusable cached buffers/fences in Vulkan, reuse `hb_buffer_t` with single-pass shaping in `vendor/text/layout`, and eliminate redundant Cocoa GL updates, X11 `XSync()` stalls, and Wayland `wl_output` proxy leaks.

## 0.1.0-preview.87

- **Linux & Android PIE executables (`src/link_elf.c`, `runtime/linux_*_start.S`, `src/cli.c`):**
  - Emit Position-Independent Executables (`ET_DYN` with `DF_1_PIE`, `R_*_RELATIVE` relocations, and `PT_GNU_RELRO` read-only `.got`/`.data.rel.ro`) by default for Linux and Android across x86-64, AArch64, and RISC-V 64, with `--pie` / `--no-pie` CLI flags.
  - Add static-PIE self-relocation and `mprotect` RELRO locking in freestanding `_start` (`linux_x86_64_start.S`, `linux_aarch64_start.S`, `linux_riscv64_start.S`), enabling full ASLR and Android 5+ PIE compatibility without requiring `libc` or a dynamic linker.
- **Unix stack-clash probing & stack canaries (`src/backend/`, `runtime/support/linux*.dyn`):**
  - Emit 4 KiB page-by-page stack-clash probes on Unix targets (Linux/macOS, x86-64/AArch64/RISC-V 64) for functions with stack frames `>= 4096` bytes so large frames cannot jump past OS stack guard pages (`0` extra instructions on `< 4 KiB` frames).
  - Emit per-process random 64-bit stack canaries (`__stack_chk_guard` / `__stack_chk_fail`) on functions with local stack arrays or address-taken locals, leaving pure scalar/compute hot paths untouched; initialize entropy from `AT_RANDOM` / `getrandom` on Linux and link `___stack_chk_guard` / `___stack_chk_fail` in `runtime/libSystem.tbd` on macOS.
- **DWARF register location lists & macOS STABS debug maps (`src/backend/dwarf.c`, `src/backend/driver.c`, `src/backend/ssa.inc`, `src/link_macho.c`):**
  - Emit DWARF 4 `.debug_loc` live-interval location lists (tracking register, stack spill, split register-pair `str`/slice, and compile-time constant locations across optimized machine code) and function return types (`DW_AT_type`) so `--release --debug-info` binaries are inspectable in `gdb`/`lldb`.
  - Emit Mach-O STABS `N_OSO`/`N_SO`/`N_BNSYM`/`N_FUN`/`N_ENSYM` debug-map symbol entries in the built-in Mach-O linker (`link_macho.c`) for `aarch64-macos` and `x86_64-macos` so `dsymutil` and `lldb` resolve source/DWARF info cleanly from object files and archives.
- **Assembler UB fixes (`src/asm_a64.inc`, `src/asm_t32.inc`):**
  - Fix unsigned-bitmask / shift-exponent undefined behavior in AArch64 `LDP` disassembly and Thumb-2 `T_LDST` 16-bit encoding (emitting tighter 16-bit loads on Cortex-M).

## 0.1.0-preview.86

- **Compiler, runtime & linker security and correctness (`src/`, `runtime/`, `tools/`):**
  - Harden `#load(...)` (`dyn_load.h`) with canonical `realpath`/`_fullpath` directory containment and Windows drive-prefix checks; certify `ExpNode` depth/kinds and disjoint module ranges on `.dynmod` cache restore (`module_cache.inc`); replace quadratic upfront sizing in `dyn fmt` (`tooling.c`) with overflow-checked growth; eliminate local-archive TOCTOU, predictable staging/lock paths, and unchecked `snprintf` truncation in `dyn get` (`package.c`), adding `--no-same-owner --no-same-permissions` to `tar` and `protocol.ext.allow=never` / `core.fsmonitor=false` to `git`.
  - Fix parallel sema rollback data race on shared `functions[]`/`params[]` and `sema_commit_serial` remapping of generic struct `field.default_value` IDs (`sema_parallel.inc`); fix `ssa_coalesce_checks` wrapping-offset unsoundness and effect barrier omissions, `SSA_MAX_OPERANDS` silent truncation, and `ssa_address_of` signed overflow (`backend/ssa.inc`); preserve trapping non-const global initializers (`ir_reachability.inc`); fix `linux_x86_64_start.S` directory-sort prefix ordering, zero frame pointers across Linux `_start`/thread spawns, scrub scratch `xmm` registers in x86-64 AES/GHASH/SHA-256 assembly, fix `region_copy` pre-start load and WASM `atomic_claim`/page alignment.
  - Harden built-in linkers: enable `PT_GNU_RELRO` (including `.got`) on all dynamic ELF outputs (`link_elf.c`), enable `.reloc` + `DYNAMIC_BASE | HIGH_ENTROPY_VA | NX_COMPAT` on Windows x64 EXEs (`link_coff.c`), fix ELF/COFF/Mach-O/WASM linker OOB reads/writes, `uint32_t` wraparounds, stack buffer overflow in `write_import_library`, cyclic COMDAT infinite loops, ELF32 archive dedup, and ARM64 NOP padding; honor `f->prologue` and allow `< 4`-byte functions in DWARF (`backend/dwarf.c`).
  - Harden `dyn lsp` and tooling: clamp `signatureHelp`/inlay/origin character offsets against line lengths (`lsp_navigation.c`), fix `lsp_struct_hover` NULL `strchr` crash, reject non-`file://` URIs and non-regular files/FIFOs (`lsp_document.c`, `lsp_wire.h`), fix Windows `file:///c%3A/...` percent-decoding, restore compiler/`dyn vet` warnings in modular LSP fast-path (`lsp_analysis.c`), reset stale wire IDs before deferred diagnostic flushes (`lsp_server.c`), HTML/JS-escape `browser_glue.c`, preserve file permissions and check `ferror` in `dyn fix`, stop `dyn run` stealing `-o`/`--output`/`--watch`, isolate `dyn run --watch` process groups, and harden `dyn-sandbox.py`, `install.sh`, `install.ps1`, and `dyn-bind.py`.
- **Cryptography, TLS, networking & stdlib security (`core/`, `heap/`, `std/`):**
  - Fail closed on buffered plaintext bytes across TLS 1.3 key-change boundaries (`std/net/tls13`), reject post-handshake plaintext `ChangeCipherSpec`, validate RSA-PSS MGF1/salt length via `verify_pss_salt`, reject duplicate/v1-v2 X.509 extensions, non-critical `NameConstraints`, empty hostnames, punycode wildcards, and negative timestamps, and retain `CertificateVerify` proof-of-possession.
  - Check `QueryResult.has_error` on `BEGIN`/`COMMIT` in `postgres.transaction()`, validate parameter lengths before queueing `'P'`, mark errored connections dirty for `pool_release`, avoid closing `in_use` slots in `pool_close`, enforce minimum SCRAM iterations (`>= 4096`), and zeroize auth secrets (`std/db/postgres`).
  - Add HTTP/2 `RST_STREAM`/`PING`/`SETTINGS`/`WINDOW_UPDATE`/zero-`CONTINUATION` flood caps and trailer validation (`std/net/http/evented/h2.dyn`); trim trailing OWS, validate `Alt-Svc`/`Date`, cap `1xx` loops, restrict reused-connection retries to idempotent methods, and drop `Content-Type` on POST-to-GET redirects (`std/net/http`); fix HPACK >256B lowercasing, URL UTF-8 decode / backslash authority / UNC normalization, WebSocket empty-accept validation, and DNS IPv6 `%zone` validation.
  - Bound ZIP/gzip/deflate/Redis/regex/tar decompression & expansion budgets, expand Windows `.bat`/`.cmd` BatBadBut metacharacter blocking (`std/process`), block Windows drive-letter traversal in `path.safe_join`, zeroize Argon2 workspace and `heap/crypto/aead` buffers, reject lone surrogates in `json.valid`, fix 32-bit `fs.map` error check, lock `thread/pool.stop()`, and add `#race_sync()` to `sync.Once`.
- **Performance optimizations (`src/`, `core/`, `heap/`, `std/`):**
  - Add open-addressed hash indexes for compiler type interning (`ast.c`, `sema.c`), IR generic/linked symbols (`ir.c`), and ELF/COFF/WASM linker COMDAT/archive/`.eh_frame` tables; eliminate `dyn_analysis_interface_get` 8 MiB key copy (`analysis_cache.c`), redundant module-cache hash read (`cache.c`), and `query`/`docs` O(N²) line scans; bound `DynRewriteTable` LRU eviction; scope `codegen_wasm.c` local/expr clears and omit empty stack prologues; hoist `strlen` and cache project roots/auto-import inventories in LSP.
  - Switch `gzip`/`deflate`/`zip` decompression to incremental state-resuming growth, convert `heap/text/regex` to single-pass O(N·M) PikeVM, replace O(A²·V) XML attribute validation with O(A) hashing, track O(1) `json.count()`, use per-hop scratch regions and LRU eviction in `http.ClientPool`.

## 0.1.0-preview.85

- **Compiler, runtime & linker security and correctness (`src/`, `runtime/`):**
  - Harden `dyn get` (`package.c`): reject tar symlink/hardlink escapes, pass `--force-local` to `tar` and `--proto =http,https --proto-redir =http,https --` to `curl`, switch directory copies to `lstat`, and strictly validate `dyn.lock` `sha256:` hashes.
  - Fix parallel sema `catch_local`/`item_start` remapping (`sema_parallel.inc`), `sema_globals.c` OOB reads, unsequenced/uninitialized `DynAstLocal` reads (`sema.c`), `dyn_sdk_resolve()` default SDK path containment (`source.c`), parser depth bypasses (`parser.c`), `.dynmod` cache bounds (`module_cache.inc`), LSP `lsp_directory()` heap OOB / cancel-JSON stack overflow / `didClose` dangling pointers, and `0700` cache/temp file creation (`cache.c`, `main.c`).
  - Enforce `--check-overflow` on non-local compound assignments (`s.f += y`, `arr[i] += y`, `p.* += y`, `global += y`) across all backends and on 128-bit `*` and `<<` (`ssa_wide.inc`, with zero-overhead widening fast path when both high halves are zero).
  - Fix region allocator free-bin alignment overflow for `align > 16`, integer overflows in `region.dyn`/`wasm_shims.dyn`, `dyn_region_adopt` self-cycle/fixed-region bugs, and stale bytes in `dyn_region_realloc_buf`.
  - Fix PE/COFF base-relocation overflow, enable `NX_COMPAT` DEP on Windows x64 binaries, fix Win64 callee-save clobbers and `__chkstk` guard-page probing, add `.note.GNU-stack` across ELF runtime `.S` files, mark `SO_THREAD_PTR` impure across fiber migration, and fix AArch64 `SO_ATOMIC_ADD32` / SIMD relocs / `f32`/`f64 -> f16` subnormal rounding.
- **Cryptography, TLS, networking & stdlib security (`core/`, `std/`, `heap/`, `vendor/`):**
  - Fix fail-open TLS 1.3 certificate verification (`std/net/tls13`), enforce X.509 `notBefore`/`notAfter`, critical extensions, `pathLenConstraint`, `KeyUsage`/`EKU`, and reject `*.com` TLD wildcards (`core/crypto/x509`).
  - Reject RSA `e = 1` and `< 1024`-bit moduli, fix PSS `sLen` and 4096-bit salt handling (`core/crypto/rsa`), and zeroize secret key material (`core.zeroize`) across `core/crypto/*`.
  - Fix HTTP/2 `worker.inbox.done` heap OOB write (`std/net/http/evented`), HTTP/WebSocket/URL CRLF request splitting, cross-origin redirect credential leaks, unbounded HTTP client response OOM, and Slowloris/parked FD leaks.
  - Fix PostgreSQL savepoint SQLi, wire NUL/length injection, SCRAM-SHA-256 server auth bypass, and add native `query_params_nullable` (`std/db/postgres`).
  - Harden `std/os/linux` (`O_CLOEXEC`, `mprotect` checks), `std/process` Windows quoting/FD 0-2 spawn clobber, `std/net/dns` public-resolver fallback, `std/fiber/pool` lost wakeup, OpenSSL AEAD tag-failure plaintext clearing & TLS 1.2 min, `zstd` decompression caps, `vendor/archive` handle leaks, `vendor/sqlite` negative length casts, and TAR 64-bit size handling.
- **Performance optimizations (`src/`, `runtime/`, `core/`, `std/`, `examples/`):**
  - **Compiler & runtime:** Add O(1) FNV-1a hash tables + O(1) LRU eviction for `DynSyntaxCache` and `DynRewriteTable`, zero-allocation `<T>` pre-scan in `parser.c` (~20% faster on comparison-heavy code), Win64 `XMM6..XMM15` callee-save allocation (3 -> 13 FP/SIMD registers) with `UWOP_SAVE_XMM128` SEH unwind codes, and 64B/32B-unrolled `memcpy`/`memmove`/`memset` across x86_64, AArch64, RISC-V, and Thumb-2.
  - **Core libraries:** Constant-time Ref10 fixed-base comb for Ed25519 (**3.4x** keygen, **3.1x** sign), Shamir's trick for Ed25519 (**1.9x** verify) & P-256 (**2.1x** verify), constant-time addition-chain inversion for P-384 (**1.35x** verify), faster RSA `compute_r2` + `#wrapping` CIOS (**1.48x** RSA-2048), hoisted HMAC state + word-level PBKDF2 (**1.21x**), Crochemore-Perrin Two-Way `bytes.find` (**86.5x** on adversarial inputs), 4-bit nibble-DFA HPACK/QPACK Huffman decode (**2.29x**, ~522 MB/s), and SIMD `bufio.read_until` (**7.2x**).
  - **Standard library:** Stat-validated `/etc/hosts` cache in `std/net/dns` (**3.2x**), `poll()` concurrent stdout/stderr draining in `std/process.capture`, single-FD Linux `eventfd2` waker in `std/event`, `FUTEX_*_PRIVATE` in `std/sync`, and SpinLock-free cert loading in `std/net/tls13`.
  - **Examples & tools:** Harden `02-wordcount`, `03-todo`, `05-calc`, `06-ledger`, `07-editor`, `08-site`, `09-primes`, `box-viewer`, `ui-showcase`, and `tools/httpbench`.

## 0.1.0-preview.84

- **Native GPU UI primitives & backend parity (`heap/ui`, `heap/ui/software`, `vendor/ui/opengl`, `vendor/ui/vulkan`):**
  - Add SDF rounded borders (`ui.bordered_rectangle`), feathered soft drop shadows (`ui.shadow_rectangle`), horizontal/vertical linear gradients (`ui.gradient_rectangle`), antialiased 2D vectors (`ui.line`, `ui.polyline`, `ui.circle`), and SDF-clipped RGBA images (`ui.image`, `ui.image_uv`) — all batched in a single OpenGL 3.3 SDF shader (`vertex_floats == 14`) with exact CPU software oracle parity.
  - Add multi-font batched rendering (`font_id` on `ui.Command` and `box.Box`, `2048×2048` glyph atlas keyed by `(font_id, codepoint)`, `gpu.render_batch_fonts`, `software.render_ex`), live GPU texture management (`gpu.upload_image`, `gpu.update_image`, `gpu.release_image`), and a lazy `1024×1024 GL_RGBA8` color glyph atlas for inline color emoji/icons.
  - Upgrade `vendor/ui/vulkan` compute shader (`ui.comp`) and add `vulkan.render_ex` for parity across SDF borders/shadows, linear gradients, antialiased lines, bilinear RGBA images, multi-font text, and RGBA color glyphs.
- **Lazy Unicode typography & shaped text (`heap/ui/font/cache.dyn`, `vendor/text/layout/ui.dyn`):**
  - Add on-demand Unicode glyph cache (`ui_font.cache_open`, `cache_add_fallback`, `cache_register_rgba`, `cache_measure`, `cache_renderer`) with fallback font chaining and inline RGBA glyph registration.
  - Add `vendor/text/layout/ui.dyn` to emit shaped `layout.Paragraph` runs directly to `ui.Context`.
- **Box layout ergonomics, theming & core widgets (`heap/ui/box`):**
  - Add `box.Theme` (`DefaultTheme`, `DarkTheme`, `LightTheme`, `box.set_theme`), automatic pointer cursor hints (`box.Cursor`), `box.push_id` / `box.pop_id` loop key scoping, `gap`, cross-axis `align: Align`, `WrapText`, `DrawShadow`, `DrawImage`, `DrawGradient`, `DrawLines`, `DrawScrollbar`, and `DrawScrollbarX`.
  - Add `box.text_area` (multi-line editing, Up/Down/Home/End, drag selection, clipboard, bounded `Ctrl+Z`/`Ctrl+Y` undo/redo, vertical scroll), `box.selectable_paragraph`, `box.toggle`, `box.radio`, `box.combo` / `combo_popup`, `box.section_begin` / `section_end`, `box.modal_begin` / `modal_end`, `box.sparkline`, `box.rich_text`, `box.card_begin` / `card_end`, `box.badge`, `box.progress`, `box.divider`, `box.paragraph`, `box.image`, and `box.label_font`.
  - Harden `box.collect` to unlink directly from the active bucket chain in `O(1)`.
- **Desktop windowing & OS integration (`vendor/window`, `vendor/window/dialog`):**
  - Add XDND `FileDrop` events (`window.EventKind.FileDrop`, `window.dropped_file`), `image/png` clipboard (`try_set_clipboard_image`, `set_clipboard_image`, `request_paste_image`, `clipboard_image`) with cross-platform stubs across macOS/Windows/Wayland, and `up`/`down_key`/`undo`/`redo` keys in `box.Input`.
  - Add `vendor/window/dialog` (`open_file`, `save_file`, `open_folder`) for zero-dependency native file/folder picker dialogs.
- **Showcase apps & tests (`examples/ui-showcase`, `examples/box-viewer`, `tests/ui-stdlib-upgrades.py`):**
  - Add pure-Dyn `examples/ui-showcase` demonstrating all upgraded UI primitives, widgets, themes, live GPU texture streaming, sparklines, and 2D scrollbars; polish `examples/box-viewer`; add GPU-vs-software pixel oracle regression tests in `tests/ui-stdlib-upgrades.py`.

## 0.1.0-preview.82

- **Incremental module & per-function native code caches (`src/module_cache.inc`, `src/backend/ssa_cache.inc`):**
  - Add per-project incremental frontend module cache (`ModCache`) using `pread`,
    cached `target_state`, and inode/`ctime`/racy-mtime/`dyn.dcf` invalidation
    hardening to skip unchanged parsing and module rewriting.
  - Add per-function native machine-code cache (`FnCache`) supporting parallel
    emission and DWARF, with moved-source cache keying and fixed sharded-pipeline
    throttling (`workers == 1` deadlock fix).
- **Compiler speed, cache-miss, and allocation reductions (`src/sema_ties.inc`, `src/ast.c`, `src/ir.c`, `src/module.c`, `src/source.c`, `src/link_elf.c`, `src/backend/ssa.inc`):**
  - Optimize `#tie` inference with compact 24-byte `TieLocal` + pooled field
    storage, CSR reverse call-graph dirty worklist, `TieTypeCache` memoization,
    and loop/Pass 2 gating.
  - Eliminate ~50–74% of compiler heap allocations via chunked bump arenas for
    AST strings (`DynAstStringChunk`), IR names/symbols/strings (`DynIrChunk`),
    module interface declaration pools, and ELF linker symbol slabs
    (`LinkSymbolChunk`), plus pre-sized parser node buffers, lazy global-init
    bitmaps, reused unsigned-range scratch buffers, and `mallopt(M_MMAP_THRESHOLD)`.
  - Add a direct single-file loader and zero-import fast path cutting standalone
    single-file `load` time from ~1.25 ms to ~25–46 µs.
  - Reduce backend L1/L3 cache misses with packed `SsaValue` cache line 0,
    pre-indexed `ssa_cache_loops`/`ssa_cache_free`, open-addressed
    `DynNameIndex` with inline 32-bit hash, incremental `layout_instances`, and
    inlined `ssa_operands` fast paths.
- **Output binary & region runtime performance (`runtime/support/region.dyn`, `runtime/native_memory_x86_64.S`, `src/backend/ssa.inc`, `src/backend/ssa_a64.inc`):**
  - Add `ssa_compact_frame` stack-slot reclamation and coloring for dead and
    non-overlapping temporaries/`sret` frames.
  - Emit disjoint `SO_COPYMEM` > 64 B fast paths on x86_64 and AArch64 when
    `ssa_disjoint_copies` proves non-overlap.
  - Extend `ssa_early_walk` shrink-wrapping to zero-identity checked arithmetic
    (`0 +o x`, `x -o 0`), emitting a 4-instruction zero-stack-touch early return
    before the prologue.
  - Upgrade `region.dyn` primitives (`dyn_region_memmove`, `dyn_region_hash_bytes`,
    `dyn_region_bytes_eq`, `region_copy`, `region_zero`) and x86_64 backward
    `memmove` to word/slice-accelerated paths; eliminate 256 B double-zeroing in
    `dyn_region_new`, zero only touched bytes on recycled 512 B small chunks, and
    avoid redundant `madvise(MADV_NOHUGEPAGE)` syscalls on `< 2 MiB` blocks.
- **Sanitizer & safety hardening (`src/sema.c`, `src/ir.c`, `src/backend/ssa.inc`):**
  - Fix `u128 >> 64` range-narrowing shift UB in `sema.c` and empty-string
    `memcmp(NULL, NULL, 0)` UB in literal deduplication; fix `move_sources`
    lifetime before `dyn_run_stamp_write` and `lazy_library` gating for
    `--emit-object --no-link`.

## 0.1.0-preview.81

- **Interprocedural `#tie` inference & dereference lifetime tracking (`src/sema.c`, `src/sema_ties.inc`):**
  - Propagate region depth and lifetime through `DYN_OP_DEREF` (`src.*`) in both
    `expr_region_info` and `thread_arg_lifetime`, closing local shallow-copy
    escapes (`outer.* = inner.*`) and cross-thread wrapper escapes.
  - Add a post-sema fixed-point `#tie` inference and escape verification pass
    that automatically infers `#tie(dep)` (helper-to-global writes),
    `#tie(return, dep)` (with per-field struct summaries and strong field
    overwrites), `#tie(owner, dep)`, and inner-region writes into outer owners
    or caller parameters—catching cross-region use-after-free bugs without
    requiring manual lifetime annotations.
  - Fix a latent parallel-sema `local->region_owner` relocation bug when worker
    threads commit locals back to the main AST (`src/sema_parallel.inc`).
- **Thread-affinity (`*region` `nosend`) compile-time checks (`src/prelude.dyn`, `std/thread`, `std/sync`):**
  - Add `TypeInfo.has_region_ptr` reflection field so `thread.spawn`,
    `thread.scope_spawn`, `thread.pool`, and `sync.channel` reject sharing
    thread-affine `*region` handles (or structs containing them) across threads
    at compile time.
- **New `dyn vet` safety lints (`src/sema.c`):**
  - Warn on whole-struct shallow copies (`dst.* = src.*`) of pointer/slice/`str`-bearing
    structs in `in region` functions to nudge explicit field-by-field `#clone(...)`.
  - Warn on unsynchronized reads/writes of mutable non-`thread_local` globals
    reachable from `thread.spawn`, `thread.scope_spawn`, `thread.parallel_for`,
    and `posix.spawn`.
- **Allocation regression budgets in `dyn bench` (`src/cli.c`, `src/main.c`):**
  - Add `dyn bench --budget <file>` (and `--update` to record/refresh baselines)
    to fail CI when per-benchmark `allocs/op` or `bytes/op` regress beyond budget.

## 0.1.0-preview.80

- **Exact runtime allocation counting (`runtime/support/region.dyn`, `--region-stats`):**
  - Track per-region allocation counts (`RegionHeader.allocs`, `RegionStat.allocs`)
    on every region allocation path with zero lock overhead on the hot path, and
    expose `dyn_region_allocs`, `dyn_region_total_allocs`, and
    `dyn_region_total_bytes`.
  - Add an `allocs` column to `--region-stats` output alongside `entries`,
    `peak_bytes`, `total_bytes`, `os_maps`, and `resizes`.
- **Allocation metrics in `std/testing` and `dyn bench`:**
  - Extend `testing.AllocMark` to record allocation counts alongside used bytes,
    add `testing.alloc_count(mark)` and
    `testing.expect_alloc_count_at_most(mark, max_allocs, message)`, and tighten
    `testing.expect_no_alloc` to verify both zero bytes and zero allocations.
  - `dyn bench` now reports `allocs=<N>/op` and `bytes=<M>/op` on every `BENCH`
    line via a separate untimed pass (zero overhead on timed `ns/op`).
- **Expanded `dyn vet` performance & memory diagnostics (`src/sema.c`):**
  - Flag large static globals (`>= 1 MiB`) that bloat `.bss` / process memory.
  - Flag `O(N^2)` string growth patterns inside loops (self-referential
    allocating string reassignment).
  - Flag blocking I/O or sleep calls (`std/net`, `std/http`, `std/fs`,
    `std/process`, `std/time.sleep*`) while holding a mutex lock.
  - Flag unreserved map growth (`m[k] = v`, `#upsert`) and `#push` inside both
    range and condition loops, loop-local scratch containers in outer regions,
    allocating loop statements, and allocating `try`/`catch`/nested expressions
    inside outer-region loops, with transitive escape tracking and test
    assertion filtering to keep false positives low.

## 0.1.0-preview.79

- **Fix `--race` loop-condition & short-circuit lowering (`sema_errors.inc`):**
  `el_expr_scan` now accounts for `--race` read hooks (mutable globals, pointer
  derefs, pointer field accesses, and slice indexing) so `for` loop conditions
  and `&&`/`||` short-circuit right-hand sides are never hoisted out of the loop
  or past the guard (fixing intermittent hangs during `map` rehash probing and
  guarded slice/pointer checks under `--race`).
- **Fix macOS Apple Silicon 16 KiB virtual-lane alignment (`runtime/support`):**
  Use platform page size (`16384` on Darwin, `4096` elsewhere) for `region_page`
  so virtual-lane commits, discards, and block rounding stay 16 KiB-aligned on
  Apple Silicon, with `MAP_FIXED` anonymous fallback in Darwin `runtime_commit_va`
  if `mprotect` rejects raising protection on a `PROT_NONE` reservation.

## 0.1.0-preview.78

- **Unblessing stdlib & region primitives:** Removed hardcoded `/std/*` compiler
  paths in favor of general-purpose primitives available to all Dyn code:
  - `#tie(owner, dep)` ties a borrowed dependency's lifetime to a handle across
    `rawptr`/FFI/syscall boundaries (replacing `/std/thread/` path blessing).
  - `#race_sync()` and `#no_race_check` let low-level synchronization, atomic,
    and OS code coordinate with `--race` directly (replacing `/std/sync/`,
    `/std/thread/`, `/std/os/` skiplists and removing unconditional
    `dyn_race_sync()` overhead in release builds).
  - `#try_alloc` provides fallible allocation (`*T!` / `[]T!`) returning an
    error on OOM, region `limit:`, or fixed-scratch exhaustion.
  - `region(small_pages: true)` requests `MADV_NOHUGEPAGE` on all slabs for
    memory-tight regions.
- **Explicit iterators:** Removed magic `for x in it` custom-iterator lowering;
  `for x in ...` is now strictly for built-in iterables (slices, arrays,
  `[..]T`, `map[K]V`, `str`, ranges), and iterators use explicit
  `for mod.next_foo(&it) { ... }` loops.
- **Native SSA, inliner, and AVX2 optimizer improvements:**
  - Upgraded `ssa_vloops` to 256-bit AVX2 (with `vzeroupper` and range-guarded
    64-bit integer arithmetic / `% const` vectorization via `vpmuludq`).
  - Pure-statement `dyn_region_pin`/`unpin` elision and SSA inlining with
    dedicated `TBAA_REGION_PIN` metadata.
  - Bulk lowering of `for x in src { #push(&dst, x) }` into a single checked
    capacity ensure + copy loop (`SO_COPYN`), and simplified
    `heap/strings.push_bytes`.
  - Fixed constant-shift folding (`SO_SHL`), added sound TBAA + post-threading
    LICM + preheader insertion, `cmpb $imm8, mem` load-compare fusion,
    conditional loop-update phi coalescing, signed non-negative range facts +
    signed accumulator tail-recursion, and higher `--opt-level 3` unconditional
    loop inlining ceilings.

## 0.1.0-preview.77

- **Native regions and built-in dynamic containers:** Replaced `heap/mem`
  (`Arena`/`Allocator`) and `heap/container/{array,map,set}` with first-class
  lexical `region` / `in region` / struct-owned `region` fields (`nocopy`),
  stack-backed regions (`region scratch(buf[..])`), `#clear` / `#take`, and
  native `[..]T` dynamic slices and `map[K]V` maps across the compiler, runtime,
  standard library, vendor bindings, Book, guides, and examples.
  - Compile-time escape and lifetime checking prevents region-allocated values
    from escaping outer scopes or crossing `thread.spawn`, and plain `fn`
    signatures (without `in region`) are guaranteed not to heap-allocate.
  - Per-thread sharded region runtime (`runtime/support/region.dyn`) with
    512 B small-object pools, 64 KiB block recycling, and jumbo block release.
- **Region runtime and X11 performance optimizations:**
  - `runtime/support/linux.dyn`: passes `MADV_NOHUGEPAGE` on `< 2 MiB` region
    slabs and VA commits to prevent Linux Transparent Huge Pages (`always`)
    from inflating small regions into 2 MiB pages while keeping `>= 2 MiB`
    slabs huge-page eligible.
  - `runtime/support/region.dyn`: tracks per-block `touched` high-water bytes
    so recycled blocks only zero bytes actually written (avoiding faulting
    untouched tail pages), and upgrades `region_zero` / `region_copy` to 8-byte
    `u64` bulk loops.
  - `vendor/window/x11`: lazy-loads `libGL.so.1` on demand (`window.open()` /
    `gl_proc()`) instead of eagerly linking `-lGL`, eliminating OpenGL/GPU
    driver startup overhead (`~8 ms`, `~42 MiB` RSS) in TUI/headless runs while
    preserving `LD_PRELOAD` interposition for GUI windows.
- **Race instrumentation fix:** Deep-cloned auto-pinned base expressions and
  cached `&lhs` once on region-struct overwrites in `sema_regions.inc` so
  `--race` / `--strict` lowering never mutates shared AST nodes.

## 0.1.0-preview.74

- **First-class `str` type and stdlib migration:** `str` is now a distinct
  built-in type (`TypeKind.String`) instead of an alias for `[]const u8`.
  - Value equality (`==`, `!=`), `case` dispatch, indexing, slicing, and
    `for-in` work directly on `str`, with explicit zero-copy `#cast([]const u8, s)`
    and `#cast(str, b)` conversions at binary boundaries.
  - Migrated text-bearing APIs across `core/`, `heap/`, and `std/` to `str`
    (`core/fmt`, `core/io`, `core/parse`, `core/log`, `core/panic`, `core/html`,
    `core/enums`, `core/semver`, `core/grid`, `core/text/*`, `heap/strings`,
    `heap/path`, `heap/net/url`, `heap/flags`, `heap/errors`,
    `heap/encoding/json`, `std/console`, `std/fs`, `std/process`,
    `std/process/pty`, `std/dynlib`, `std/testing`, `std/time/zone`,
    `std/font/system`, `std/net/*`, `std/db/postgres`, `std/db/redis`), while
    preserving byte APIs and `*_bytes` parser variants (`json.parse_bytes`,
    `json.parse_borrowed_bytes`, `json.unmarshal_bytes`, `parse.value_bytes`,
    `strings.push_bytes`).
  - Added full zero-alloc `str` helpers in `heap/strings` (`compare`,
    `equal_ascii_fold`, `starts_with`, `ends_with`, `contains`, `find*`,
    `trim*`, `strip_*`, `cut`, `glob_match`, `Splitter`/`Lines`/`Fields`) and
    `http.respond_str`.
- **Language ergonomics:**
  - Built-in `cstr` type for NUL-terminated C interop strings across `heap/c`
    and `vendor/*` bindings.
  - Inferred struct literals (`.{ field: value }`) in typed contexts (returns,
    assignments, call arguments, initializers).
  - Expression `if` / `case` and fallible `main() !E` / `main() i32!E`.
  - Ergonomic SDK defaults (`fs.read_text`, `fs.write_text`, `fs.write_atomic_text`,
    `json.marshal`/`unmarshal`, `http.listen`, `postgres.connect`/`query_rows`,
    `redis.connect`, `websocket.accept_connection`/`connect_connection`/`send_text`).
- **Runtime and stdlib performance:**
  - `heap/mem`: sharded lock-free-fast-path block cache and `mapping_discard_range`
    (`MADV_DONTNEED` on Linux / `MADV_FREE` on macOS) when rewinding large
    arenas, eliminating mmap/munmap churn and RSS bloat on steady-state servers.
  - `heap/encoding/json`: added `parse_borrowed` / `parse_borrowed_bytes` for
    zero-copy unescaped JSON parsing without copying every string/key into the
    arena; faster string/number scanning and `Writer` formatting.
  - `heap/strings`: 512-byte single-pass stack fast path in `Builder.push_format`.
  - `core/fmt`, `core/bytes`, `std/net/http`: faster integer/string formatting,
    zero-copy header scanning, and reduced per-request allocations.

## 0.1.0-preview.73

- **`dyn fix` finishes the preview 71 port:** it now ports dam's preview 70
  code with no hand edits, where preview 72 left 28 errors and 96 builders
  that panicked at their first push.
  - Builders hold their arena. When `dyn fix` turns
    `strings.append(arena, &b, x)` into `strings.push(&b, x)`, it gives the
    literal that made `b` (or `cfg` for `&cfg.b`) that arena. Any other
    `strings.Builder{}` with neither arena nor storage, and any literal of
    your own struct that leaves out a builder field, gets the one
    `*mem.Arena` in scope: `cfg := Config{ b: strings.Builder{ arena: arena } }`.
    With two arenas in scope it leaves the literal alone.
  - Appends whose arguments run past 256 bytes are rewritten too. Before,
    they were left as errors without a word.
  - `array.make<T>(arena)` becomes `array.make_borrowing<T>(arena)` when `T`
    holds pointers, where it used to become a `make_in` that failed to
    compile.
  - The old spawns are rewritten to the new shape:
    - `thread.spawn(arena, stack, entry, &context)` becomes
      `thread.spawn(arena, entry, &context, thread.SpawnOptions{ stack: stack })`.
    - `thread.scope_spawn(&scope, size, entry, &context)` gets
      `thread.SpawnOptions{ stack_size: size }`.
    - `posix.spawn(arena, size, entry, ctx)` gets the same options.
  - A thread entry that still returns `isize` loses its return type. Its
    `return 0`s are then dropped, or become `return` mid-body.
  - `return x` of a `nocopy` local becomes `return #take(&x)`.

- **`dyn check` checks test files:** it type-checks a module's
  `*_test.dyn` files, as `dyn vet`, `fix` and `test` already did, so a test
  that no longer compiles fails `check` too.
- **Same-named types say where they come from:** a mismatch between two
  types that print alike names each one's module: "expected *Thread from
  std/thread, found *Thread from std/thread/posix".

## 0.1.0-preview.72

- **Containers hold `nocopy` values:** `array.push`, `insert`, `remove`,
  `swap_remove` and `pop`, `map.insert` and `upsert_ref`, `ring.push` and
  `pop`, and `chunk.push` move their values instead of copying them, so a
  struct that holds an array, a builder or a lock can live in a container:
  `array.push(&stages, #take(&stage))`. Growing and shifting move elements as
  bytes, which also makes array growth faster.
- **`dyn fix` knows the preview 71 names:** it rewrites `time.monotonic`,
  `sort.search_by`, `mem.Ref`, `push_ref` and `deref`, `thread.run`,
  `scope_run` and `spawn_with_size`, `pool.start`, `fiber.pool_start`,
  `evented.listen_with`, `postgres.pool_init`, `redis.pipeline_init`, the
  hash `init` calls, and the builder's `append`, `append_byte` and
  `reserve` (dropping the arena argument). Removed plain-router names say
  what replaces them. A removed member that lives on as a private helper
  now gets its hint instead of "is not pub".
- **`dyn fix` leaves `deps/` alone** in a project with `dyn.dcf`: those files
  belong to `dyn get` and are fixed upstream.
- **`dyn fix` respects module-wide names:** it no longer adds an import whose
  name a local or parameter in another file of the module already uses. A
  file still importing the removed `heap/io` now gets `core/io` and
  `std/console` in its place.
- **Enum variants named like types:** `Kind.Duration =>` in a `case` means the
  variant even when the module also declares a type `Duration`.
- **`dyn test --check-memory` is quiet for clean tests:** the test, bench and
  fuzz harness no longer leaves an arena of its own behind, so only arenas
  your code makes are reported.
- **The program arena is not reported:** the arena from `process.start()` lives
  until the program ends, so `--check-memory` no longer lists it as never
  released. `mem.arena_lives_for_program(arena)` marks another one the same way.
- **`dyn fmt` indents nested argument lists:** a call split one argument per
  line inside another call's arguments keeps its own indent level.
- **Panic traces on riscv64-none:** a zero return address ends the trace walk
  instead of overflowing inside the panic reporter.

## 0.1.0-preview.71

### Memory model: memory smart, not memory safe

- **Lifetime pass removed:** The compiler no longer tracks arena marks, rewinds
  or borrows across statements. It still rejects the direct mistakes: returning
  the address of a local, storing a local's address in a global, and returning
  an `any` or error value that holds a local's address.
- **Reflection memory facts:** `TypeInfo` gains `has_pointers` and `nocopy`, both
  usable in `#assert`. `nocopy` now also applies to enums and distinct types
  (`nocopy distinct type Fd = i32`).
- **`--check-memory` replaces `--check-lifetimes`:** Debug builds with
  `--check-memory` never reuse rewound or released arena memory, protect and
  poison it, name the arena in the fault message, check thread affinity, and
  warn at exit about arenas that were never released. Use
  `mem.arena_label(&arena, "name")` to name an arena in these reports. The old
  flag prints the new name and exits.
- **Containers own their memory:** `array.Array<T>` and `map.Map<K, V>` are
  `nocopy` and keep an arena of their own. `make()` takes OS pages,
  `make_in(arena)` takes blocks from an arena, and `release` gives the memory
  back. Text elements, keys and values are copied in. Element, key and value
  types that hold other pointers are a compile error at `make`; use
  `make_borrowing`. `init` and `init_with` are gone; use
  `make_with` for a custom hash or seed, and `reserve` for a capacity.
- **Lookups return copies:** `map.get` returns `V!MapErr` (`NotFound`),
  `array.get` and `array.last` return `T!ArrayErr` (`OutOfRange`), and the
  address versions are `get_ref` and `last_ref`. A growing map doubles in
  place until an address is handed out; after that it moves to new tables and
  the old ones give their pages back, so an old address reads zeros or an old
  copy, never another key's value or reused memory, and faults under
  `--check-memory`. Arrays keep text copies in a second arena so storage grows
  in place.
- **Pools match the other containers:** `pool.make<T>(capacity)` takes OS
  pages of the pool's own and `pool.release(&p)` gives them back;
  `pool.make_in<T>(arena, capacity)` takes the slots from an arena. `pool.init`
  is gone. `get` returns a copy and `get_ref` the address. `alloc` is now
  `add`, and freeing one slot is `remove` (was `release(&p, handle)`).
  `count`, `contains` and `next_item` with `Cursor` are gone; use `len`,
  `is_live` and `walk`/`next`. A removed slot goes to the back of the free
  list, so a stale address reads zeros for as long as possible.
- **Rings and chunk lists are `nocopy`:** `ring.make<T>(storage)` replaces
  `ring.init(&r, storage)`, and `ring.count` is gone; use `ring.len`.
- **Naming lint:** in arrays, maps, pools and rings, `get`, `first`, `last`,
  `peek`, `pop` and `at` must return a copy; the address form ends in `_ref`.
- **`heap.Heap` follows the container names:** `heap.make()` (OS pages) and
  `heap.make_in(arena)` replace `heap.heap_pages()` and `heap.heap(arena)`;
  `heap.release(&h)` replaces `destroy`, and one block is given back with
  `heap.free` and `heap.free_array` (were `release` and `release_array`).
  `release` on a page-backed heap now also returns live blocks above
  64 KiB, which it used to leak.
- **Stateful values are `nocopy`:** buffers and streams (`fmt.Buffer`,
  `bufio.Reader` and `Writer`, `strings.Builder`, `strings.List`, the csv,
  xml, tar, zip and deflate readers, `json.Writer`, `hpack.Table`), protocol
  state (`tls13.Session`, websocket connections, `http.Response`, `Server`
  and `Body`, the HTTP client pool, Redis and Postgres clients and pools),
  and locks (`sync.Mutex`, `Condition`, `Semaphore`, `Once`, `SpinLock`,
  `thread.Group`, `http.Limiter`). Copying one is a compile error; pass the
  address, or move it with `#take`. A copied `tls13.Session` could reuse
  an AEAD nonce. OS handles such as `fs.File` stay plain values.
- **`mem.discard_pages(bytes)`** gives the whole pages inside `bytes` back to
  the OS. The addresses stay valid and read zeros, or fault under
  `--check-memory`.
- **Plain builds drop `--check-memory` bookkeeping:** the compiler folds
  `if` branches on the memory-check flag before pruning, so arena labels and
  thread checks cost nothing in builds without the flag.
- **Typed views instead of pointer casts:** `bytes.at<T>(data, offset)`,
  `bytes.view<T>(data)` and `bytes.of(items)` (`core/bytes`) read and write
  typed values in bytes with bounds and alignment checked, and reject types
  that hold pointers at compile time. `c.array(pointer, count)` and
  `c.array_mut` (`heap/c`) make a slice of C memory and reject a nil pointer
  with a nonzero count. Std uses them in place of `#slice`, which now stays
  in allocators, OS mappings and fiber stacks.
- **Threads share through std:** `sync.Locked<T>` keeps a value behind its
  mutex, reached only through `sync.acquire` and given back with
  `sync.release`. `thread.parallel_for(arena, count, &shared, body)` splits a
  range across cores, hands every part the shared context as `*const C`, and
  joins before it returns. `sync.channel<T>` takes plain data or a `nocopy`
  owner, which `send(c, #take(&owner))` moves; a `T` holding other pointers
  needs `sync.channel_borrowing`.

### One name per job

- **`strings.Builder` holds its arena:** `push`, `push_byte` and
  `push_format` are the only appends, and `reserve(&b, capacity)` takes no
  arena. `append`, `append_byte` and `append_format` are gone. Start from
  `strings.make_builder(arena, capacity)`, `strings.Builder{ arena: arena }`,
  or `strings.Builder{ storage: bytes, arena: arena }` to fill stack bytes
  first. `strings.writer(&b)` is the `io.Writer`; the `Writer` struct and
  `make_writer` are gone.
- **One thread spawn:** `thread.spawn(arena, entry, &context, options)` and
  `thread.scope_spawn(&scope, entry, &context, options)` replace
  `spawn_with_size`, `run` and `scope_run`. The entry is `fn(*C)` and returns
  nothing. `thread.SpawnOptions{ stack_size, stack }` picks the stack: zero
  means `thread.DefaultStackSize` (128 KiB), and a nonempty `stack` runs on
  caller memory. A failed spawn rewinds the arena. `std/thread/posix` spawn
  takes the same entry and options.
- **One pool constructor:** `pool.open(arena, pool.Options{...})` and
  `fiber.pool_open(arena, fiber.PoolOptions{...})` are the only ways to start
  a thread or fiber pool; `pool.start` and `fiber.pool_start` are private.
- **One HTTP router:** every handler takes the application state,
  `fn(*http.Response, *const http.Request, *App) !io.IoErr`; a server with no
  state declares `struct App {}`. `evented.listen(address, routes, &app,
  options)` replaces `listen_with`. The stateless `http.PlainRoute`,
  `handle_get` and the other `handle_*` helpers, `plain_router` and
  `dispatch_plain` are gone; `evented.listen_handler` stays for a single
  handler.
- **`time.monotonic_ns()`** replaces `time.monotonic()`, so the unit is in
  the name.
- **One splitter step:** `for bytes.next(&splitter) { field := splitter.item }`
  is the only way to walk a `bytes.Splitter`; `next_split` is gone.
- **`sort.partition_point`** replaces `sort.search_by`, and
  `partition_point_ctx` replaces `search_by_ctx`. It returns the first index
  where the predicate turns true, or `values.len`.
- **`mem.Handle<T>`** replaces `mem.Ref<T>`: `mem.push_handle<T>(arena)`
  makes one, `mem.resolve(handle)` returns `*T!` and fails once the arena
  rewound past it, and `mem.is_live(handle)` checks without failing.
- **Hash and MAC states are made, not initialized:** `sha256.make()`,
  `sha512.make()`, `sha512.make_384()`, `blake2b.make(length, key)`,
  `poly1305.make(key)` and `rsa.make_sha384()` replace the `init(*State)`
  forms; `sha384_init` is gone. A zero sha256 or sha512 `State` is still an
  empty stream.
- **Database constructors:** `postgres.pool_open` replaces `pool_init`, and
  `redis.pipeline_make_in` replaces `pipeline_init`. `pool_acquire` and
  `pool_release` stay as a pair, like `sync.acquire` and `sync.release`.

### Puzzle-sized helpers

- **`enums.from_int` fails for an unknown tag:** it returns `E!` and fails
  when no variant has the tag, where it used to give the first variant.
  Write `enums.from_int<Op>(byte) catch Op.Nop` where a default fits.
- **`enums.all<E>()` and `#variants(E)`** list every variant of an enum
  without payloads, in declaration order, as a `[]const E` in read-only data:
  `for dir in enums.all<Dir>()`. An enum with payloads is a compile error.
- **Plain structs are map keys:** `map.make<Point, V>()` works for structs and
  arrays of integers, enums and bools with no padding bytes; they hash and
  compare as their bytes. `TypeInfo.unique_bytes` says whether a type
  qualifies. A padded struct, or one holding a float or text, still needs
  `map.make_with` (or an explicit pad field).
- **Sets and priority queues:** `set.Set<K>` (`heap/container/set`) is a map
  without values; `set.insert` returns whether the key was new.
  `pqueue.Queue<T>` (`heap/container/pqueue`) is a binary heap ordered by a
  `less` function: `push`, `pop` and `peek` (both `T!QueueErr`, failing with
  `Empty`). Both own their memory with `make`, `make_in`, `make_borrowing` and
  `release`.
- **Puzzle-line parsing:** `bytes.fields(text)` walks runs of
  non-whitespace (`for field in bytes.fields(line) { ... }`).
  `parse.integers(text)` walks every integer in a line, signs included
  (`"Button A: X+94, Y-34"` gives 94 and -34; the range `2-4` gives 2 and 4);
  `parse.integers_to(storage, text)` fills caller storage and
  `strings.integers(arena, text)` returns a slice from an arena.
- **`core/grid`:** `grid.view(text)` reads lines of equal length (`\n` or
  `\r\n`, final break optional) as a grid with `i32` `width` and `height`.
  `grid.Point` is `math.Vec2i`; `Steps4` and `Steps8` are the neighbor steps
  clockwise from up; `in_bounds`, `get` (fails off the grid), `get_or` (a
  fallback off the grid), `find`, `cells` and `index` keep every cast inside
  the module.

### Loops, comparisons and printing

- **`for x in it` walks iterators:** any struct with an `item` field and
  one function in its module named `next...` that takes `*S` and returns
  `bool` works in a for-in: `for line in bytes.lines(text)`,
  `for n in parse.integers(line)`, `for entry in map.walk(&m)`,
  `for key in set.walk(&s)`. A variable is advanced in place, so
  `walk.failed` is readable after the loop; other expressions are copied.
  Iterators bind by value only (no `*x`, no index).
- **Walks name their current value `item`:** `map.Walk.entry` and
  `set.Walk.key` are now `item`, like the text iterators. Rename
  `walk.entry` and `walk.key` to `walk.item`, or switch to a for-in.
- **`==` and `!=` on plain structs:** structs whose fields are integers,
  bools, enums without payloads, pointers or such structs compare field by
  field: `if a == b`, `if p != (Point{ x: 0, y: 0 })`. Structs holding
  floats, text, slices, arrays or unions are still an error.
- **Context functions take `*const C`:** the `_ctx` sorts and searches in
  `core/sort` and `core/slice` pass the context as `*const C`, so a
  read-only context is written as one. A comparator or predicate declared
  with `*Ctx` must change to `*const Ctx`; `&value` still passes.
- **More values print:** `{c}` prints an integer as its character (UTF-8,
  `{:3c}` pads), arrays and slices print as `[1, 2, 3]`, and `u128`/`i128`
  print in decimal. Printing a pointer warns that it has no text form.
- **Diagnostics for small programs:** a struct literal in an `if` or `for`
  head says to wrap it in parentheses, with a fix; `total := 0` used where a
  `usize` is needed suggests `total: usize = 0`; struct field mismatches name
  both types; the cast suggestion covers the whole call or index; enum casts
  point at `enums.from_int`; and errors that follow from an earlier one are
  no longer repeated.

### Safe defaults

- **(breaking) Integer overflow panics by default, in debug and release
  alike:** `+`, `-`, `*`, `<<`, negation and their compound assignments panic
  with `overflow.ok` when the result does not fit, in every module, std and
  vendor included, so a sum past `i32` or `u64` fails instead of giving a
  wrong answer. Write `#wrapping(expr)` where arithmetic wraps on purpose
  (hashes, random number generators, rotations, SWAR byte tricks); it compiles
  to the same instructions as before. `--no-check-overflow` turns the checks
  off for a whole build; `--check-overflow` is still accepted and changes
  nothing. Std's own wrapping code is marked and runs clean with the checks:
  base64's SWAR range test, RSA's limb doubling, the 32-bit (wasm32, riscv32,
  thumbv7em) 64-bit product of `core/crypto/core`, and the xorshift of
  `dyn fuzz`'s input generator were not, and are now. The runtime support
  objects (soft float, panic and fault reporting) keep the checks too.
- **Files by outside names:** `fs.Root{ path: "public" }` with `fs.open_in`,
  `fs.read_in` and `fs.metadata_in` opens files by names from requests,
  archives or users without leaving the directory. Absolute names, empty,
  `.` and `..` parts, backslashes, colons, NUL bytes, Windows device names
  and symbolic links under the root fail with InvalidInput, the same on every
  system. `fs.check_name` checks a name alone.
- **Session cookies are Secure:** `sessions.start` and `sessions.forget` set
  `Secure` beside HttpOnly and SameSite=Lax. Browsers accept it over plain
  HTTP from localhost; clear `cookie.secure` to try a server over plain HTTP
  from another host.

### Fewer casts

- **Std drops casts that do nothing:** 118 casts the compiler already makes
  implicitly on every target are gone from core, heap and std, and
  `tests/std-casts.py` keeps them out. The casts left in std narrow, change
  sign, or set the width of arithmetic, so each one is worth reading.
- **`rand.below` takes and returns `usize`:** the result indexes a slice of
  `limit` items without a cast.
- **Vet keeps casts that set arithmetic width:** a widening cast beside an
  operand that would narrow to the cast's source type (`#cast(u128, t) +
  (s >> 64)`) is no longer called implicit, and the suggested fix in a
  module names constants as the source writes them.

### Names say the risk

- **The short name is the safe one:** a riskier variant carries a marker:
  `_ref` returns an address into storage the container owns, `_borrowing`
  keeps pointers it does not own, `_unchecked` skips a check. `tools/std-lint.py`
  requires a `_borrowing` or `_unchecked` function to sit beside its plain
  form, rejects `unsafe` in names, and requires every function of a growing
  container that returns an address to be a `_ref`.
- **`map.upsert` is `map.upsert_ref`:** it returns the value's address, which
  stops being the map's value at the next insert or remove. `dyn fix`
  renames calls.

### One flag for every check

- **`--strict`:** `dyn build`, `run` and `test --strict` turn on
  `--check-memory` and `--race` and keep overflow checks on even with
  `--no-check-overflow`; `dyn check` and
  `dyn vet --strict` fail on every vet finding, raw code included.
- **`dyn vet --raw` replaces `--unsafe`:** it lists `#slice`, pointer casts,
  untagged union fields and size multiplications that can wrap, each as
  `raw: ...`. The old flag prints the new name and exits. Raw code in the
  prelude the compiler adds is no longer reported against the program.
- **Vet flags a local's address that escapes:** storing `&local`, or a slice
  of a local array, through a parameter or into memory a call returned
  (such as `mem.push<T>(arena)`) is reported; the address goes stale when
  the function returns.

### Locals checked after their call returns

- **`--check-memory` covers locals:** each call of the program's own
  functions keeps the locals whose address it takes in a frame of fresh
  pages and gives them back when it returns, never handing the addresses out
  again. A pointer to such a local used after its call faults at that use
  instead of reading the next call's stack. Std and vendor functions keep
  their locals on the stack, and builds without the flag do not change.

## 0.1.0-preview.70

### Tooling, Optimizer & Standard Library

- **`dyn init` project scaffolding:** Added `dyn init [--lib] [dir]` to create a
  canonical, vetted, testable starter executable (`dyn.dcf`, `main.dyn`,
  `main_test.dyn`, `.gitignore`) or library (`lib.dyn`, `lib_test.dyn`) module
  without overwriting existing files.
- **Nested direct-call argument inlining:** The native IR inliner now plans and
  expands eligible call arguments (such as `map_get(&m, next_rand(&rng))`) even
  when the outer call itself stays a direct call, strictly preserving
  left-to-right evaluation and side-effect order.
- **AArch64 and RISC-V64 optimizer parity:** Enabled runtime quotient/remainder
  reuse (`ssa_division_pair`) and uniform constant-argument propagation across
  all 64-bit SSA targets (`x86_64`, `aarch64`, and `riscv64`).
- **Expanded `core/simd`:** Added saturating integer arithmetic
  (`add_sat_*`/`sub_sat_*` for `u8x16`/`i8x16`/`u16x8`/`i16x8`), widening and
  saturating narrowing conversions (`widen_*`, `narrow_sat_*`, `i32x* <-> f32x*`),
  `sum_i32x8`/`sum_u32x8`, and `hmin_f64x*`/`hmax_f64x*`.
- **Dynamic race-detector sync across thread backends:** Added `dyn_race_sync()`
  happens-before edges to `std/thread/posix`, `std/thread/macos`, and
  `std/thread/windows` spawn and join paths so `--race` no longer reports false
  positives on thread-spawn handoffs.
- **Crypto & TLS 1.3 fuzz coverage:** Added `tests/crypto-tls-fuzz.py` exercising
  DER, X.509, RSA, PEM, P-256, Ed25519, AEAD, and TLS 1.3 client/server
  handshakes under `dyn fuzz` (debug and `--release --check-lifetimes`).

## 0.1.0-preview.68

### License & Distribution

- **Dual-licensed under `MIT OR Apache-2.0`:**
  Replaced the custom source-available preview license with standard open-source
  `MIT OR Apache-2.0` dual licensing (`LICENSE`, `LICENSE-MIT`, `LICENSE-APACHE`).
  All SDK install and packaging scripts now ship both license texts alongside
  `THIRD_PARTY_NOTICES.md`.
- **Checksum-verifying one-line installers (`tools/install.sh`, `tools/install.ps1`):**
  Added POSIX `sh` (Linux x64 / macOS Apple Silicon) and PowerShell (Windows x64)
  installers that download a release SDK and verify its SHA-256 digest against
  the published `SHA256SUMS` asset before installing. `tools/prepare-release.py`
  now emits `public/SHA256SUMS` alongside release archives.

### Language, Vet & Tooling

- **Inferred fixed-size array length (`[_]T`):**
  Supported `[_]T` in variable declarations initialized by an array literal (e.g.
  `xs: [_]i32 = [1, 2, 3]`), with formatting and diagnostics support.
- **`dyn vet` lifetime & quick-fix improvements:**
  - Added static detection of deferred `mem.arena_release` / `mem.arena_rewind`
    escaping returned arena-backed values (without false positives on `errdefer`).
  - Fixed `dyn vet` implicit-cast quick-fix spans so receiver expressions are
    preserved (`#cast(u32, resp.status)` suggests `resp.status`, not `status`).
- **Clean release builds on macOS (`aarch64-macos` / `x86_64-macos`):**
  Private native objects are only kept beside the output (`<out>.dynnative.o`)
  when `--debug-info` is enabled; `--release` uses a `.o` temp object in the
  temporary directory and deletes it after linking.

### Backend, SIMD & Linker

- **Register-resident SIMD promotion on x86-64 (SSE2/AVX2/FMA) and AArch64 (NEON):**
  Added `src/backend/ssa_simd_promote.inc` and AArch64 `SC_V128` NEON lowering
  so SIMD accumulators and copy-connected vector slots stay in XMM/YMM/Q
  registers across loops instead of spilling to stack slots on every iteration,
  hoisting `vzeroupper` out of loops and eliding redundant scalar element stores
  after `SO_ZEROMEM` on all-zero vector literals.
- **Zero-copy unaligned SIMD slice helpers (`core/simd`):**
  All 16 `load_*` / `store_*` helpers (`u8x16` through `f64x4`) now use
  1-byte-aligned `[16]u8`/`[32]u8` `#bitcast` copies — legal under Wasm32
  alignment checks and lowered to single unaligned vector instructions natively.
- **Automatic `std/thread` pthread dispatch when libc is linked:**
  Added weak `pthread_*` GOT stubs in Linux startup objects and dynamic
  `GLOB_DAT` emission in `src/link_elf.c` so `std/thread` automatically uses
  `pthread_create`/`pthread_join` when libc is linked (e.g., with SQLite/SDL3)
  while staying raw `clone` in static libc-free binaries.
- **Expanded backend & linker test matrix (`tests/backend-linker-matrix.py`):**
  Added 8-way bit-exact debug/release differential parity across `x86_64-linux`,
  `aarch64-linux`, `riscv64-linux`, and `wasm32-wasi`, plus Mach-O and PE/COFF
  binary/import verification.

### Standard Library

- **New modules & APIs:**
  - `heap/errors`: contextual error wrapping (`errors.wrap`, `errors.format`,
    `errors.io_cause`, `errors.parse_cause`).
  - `heap/encoding/json`: reflection-based typed codec (`json.marshal`,
    `json.marshal_pretty`, `json.write_value`, `json.decode`, `json.unmarshal`).
  - `std/net/dns`: IPv6 (`AAAA`) resolution, `/etc/hosts` + literal parsing
    (`parse_ipv4_literal`, `parse_ipv6_literal`, `lookup_ipv6`), and fixed
    `/etc/hosts` & `/etc/resolv.conf` caller-arena leaks.
  - `std/net/http`: dual-stack IPv4/IPv6 `ClientPool`, bracketed IPv6 relative
    redirects, `pool_load_system_roots`, `client_get`/`client_post`/`client_request`,
    optional `TlsTransport`/`TlsDialFn` hook, and dedicated per-slot `tls_arena`
    so per-request `arena_rewind` never invalidates pooled HTTPS sessions.
  - `std/net/tls13`: native Windows `"ROOT"` CA store via `crypt32.dll`,
    `CURL_CA_BUNDLE` support, lazy trust-anchor parsing, IPv6 SAN `iPAddress`
    matching, and constant-time `Finished` checks.
  - `core/crypto/sha512`: consolidated `sha384_init`/`sha384_finish`/`sha384_sum`.
- **Stdlib audit, deduplication & hot-path fixes:**
  - Fixed Redis `pipeline_push` use-after-rewind and stack-buffered line headers;
    constant-time session tokens & Postgres `ServerSignature`; `std/time/zone`
    month bounds guard; `std/fs.same_file` zero-identity check.
  - Eliminated quadratic behavior in chunked HTTP `receive` (`ChunkProgress`),
    `heap/crypto/pem.decode`, `heap/encoding/xml` stream shifting and attribute
    validation, and `heap/mem/heap` page-backed slab reuse.
  - Removed duplicated Base64/PBKDF2/PEM/SHA-384/hex/BE/JSON-text/router/heap
    code across `core/`, `heap/`, and `std/`; preallocated regular files in
    `std/fs.read_contents` with 1 MiB read chunks; added 8-byte XOR fast paths
    in `std/net/websocket`, mixed Jacobian+affine addition in `core/crypto/p384`,
    and branch-wrap ring indexing in `core/net/http/hpack`, `std/sync/channel`,
    `std/thread/pool`, and `core/container/ring`.

## 0.1.0-preview.67

### Backend & Linker

- **Prevented non-exported executable symbols from interposing shared library calls:**
  In non-`--shared` builds (executables and `dyn test`), defined non-`foreign`,
  non-`export fn` global functions and globals now emit `STV_HIDDEN` visibility
  (`N_PEXT` on Mach-O) instead of `STV_DEFAULT`. Keeps root `pub fn` and `pub`
  globals usable by static `--link` objects and visible in `.symtab`, while
  excluding them from `.dynsym` so names like `pub fn close` or `pub errno`
  cannot hijack libc calls made by linked shared libraries (e.g., `libsqlite3`).
  `export fn` and `--shared` library exports retain `STV_DEFAULT`.

## 0.1.0-preview.66

### Backend & Optimizer

- **Fixed fused-select register coalescing miscompilation (`--release` / `-O2+`):**
  `ssa_phi_hole` and `ssa_used_from` now treat fused users (such as `SO_CMP`
  fused into multiple `SO_SELECT` instructions for a slice's `ptr` and `len`)
  as live through the end of their block, matching `ssa_live` and
  `ssa_dead_index`. Prevents the first `cmov` from overwriting the condition
  register before subsequent selects read it, and eliminates the redundant
  flag materialization on x86-64.

### Documentation & Site

- **Revamped Dyn Book & static site:** Reorganized the Dyn Book into four
  progressive parts, modernized the Guides, upgraded the Book home page,
  install UX, reading tools, and search, and fixed string target rendering in
  API module metadata tables.

## 0.1.0-preview.65

### Tooling & LSP

- **Faster workspace scanning and caching (`dyn lsp`):** Directory walkers skip
  `build/`, `target/`, `node_modules/`, and `dist/`; label deduplication is
  now O(1); syntax-only probing avoids full project reloads; and the analysis
  cache expanded to 128 MiB.
- **LSP features & doc hover:** `dyn lsp` now surfaces `//` and `///` doc
  comments on hover for both local declarations and imported SDK/project
  modules, adds `documentLink`, populates `signatureHelp` `parameters`, guards
  `prepareRename` against keywords, and fixes an `inlayHint` hang.
- **Live manifest support (`dyn.dcf` / `dyn.lock`):** `dyn lsp` validates,
  hovers, and completes `dyn.dcf` and `dyn.lock` using the synced DCF 0.4.1
  C99 core (`vendor/dcf/dcf.h`).
- **Stdin formatting (`dyn fmt -` / `--stdin`):** `dyn fmt` now reads source
  from standard input (supporting `--check` and `--diff`) for direct editor
  integration.

### Standard library & SDK

- **`std/dynlib` macOS ABI fix:** Corrected macOS `RTLD_GLOBAL` / `RTLD_LOCAL`
  flags with a dedicated `#target(kernel: darwin)` module.
- **Removed legacy `str` signatures:** Migrated all remaining `str` parameters
  and return types in `std/net/socket`, `std/net/http/router`, and
  `std/net/http/evented` to `[]const u8`.
- **Cross-platform `std/testing`:** `testing.temporary` now supports Linux,
  macOS, and Windows (honoring `TMPDIR`/`TEMP`/`TMP`) and adds
  `testing.remove_temporary_in(arena, &dir)`.
- **New stdlib helpers:**
  - `std/process`: `process_id()`, `exit(code)`, `current_directory(arena)`,
    and `set_current_directory(path)` across Linux, macOS, and Windows.
  - `std/console`: `read_line(arena)` and `read_all(arena, maximum)`.
  - `std/fs`: `copy_file_in(arena, src, dst)` and `remove_tree_in(arena, path)`.
  - `core/bytes`: `bytes.lines(value)` and `bytes.next_line(&it)`.
  - `heap/path`: `path.stem(path)`.
- **SDK docs:** Completed `//` doc comments across `core/bytes`, `heap/path`,
  and `heap/strings`, and clarified `std/net/tls` (OpenSSL adapter) vs pure-Dyn
  `std/net/tls13`.

## 0.1.0-preview.64

### Window layer

- **Frame signals and presentation timing (`vendor/window`):**
  `request_frame(&window)` asks the window system to signal when the next
  frame should be drawn. `frame_timing(&window)` reports which frames were
  requested, answered and shown on screen, with the refresh period and time.
  `vendor/window/pacing` adds `due` and `refresh_near`. A signal wakes
  `wait`, so a program draws once per refresh and sleeps while idle.
  Wayland uses frame callbacks and `wp_presentation`, and Windows uses DWM.
  X11/GLX and macOS return `Unsupported`, so programs keep their own pacing.
- **Wayland `wait`:** `wait` no longer sleeps through events that EGL has
  already queued.

### Language

- **Field access (breaking):** a field name follows its dot directly. `a. b`,
  and `a.` with the name on the next line, are errors, matching the editor
  grammar. No existing code wrote either form.

### Grammar

- **Grammar pin:** tree-sitter-dyn `b74da434` keeps statement keywords out of
  unfinished expressions, so editors no longer recolor the next line while
  code is half typed.

## 0.1.0-preview.63

Newcomer fixes from three evaluations: a Go/Python developer, a C/Zig/Odin
developer, and an audit of 75 common beginner mistakes.

### Language

- **Literals take distinct types:** `price: Cents = 1250` compiles where
  `distinct type Cents = i64`. This also works for constant expressions of
  literals and untyped `const` values, in every place a literal already adapts.
  A plain value of the base type still needs `#cast`.
- **`break value` in a catch block:** a catch block on a call that returns a
  value can end with `break value`, and the value becomes the result of the
  catch, so code can log the error and continue with a default. A bare `break`
  still leaves the innermost loop. `break name` is a label break when a loop has
  that label.
- **Portable index rule (breaking):** an index or slice bound must be an
  integer of at most 32 bits, or `usize`/`isize`, on every target. An `i64` or
  `u64` index needs `#cast(usize, i)`, and `dyn fix` adds the cast.
- **Documented:** grouped parameters and grouped struct fields
  (`x, y: f32`, `fn span(start, end: i64)`).

### Printing

- **Enums with a payload print:** for example `Invalid(4)`. An error union prints
  the member it holds, and `io.IoErr` keeps its plain-words text (`not found`).
- **Alignment:** `{:<N}` and `{:>N}` work on every printable value and combine
  with precision and hexadecimal. Numbers align right and everything else
  aligns left by default (**changed:** `{:8}` on text used to pad on the left).
  `{:x}` is removed; write `{x}`.
- **Marked mistakes at run time:** a template mistake prints a marker in place
  and never shifts later values: `{!missing}`, `{!extra: 3}`,
  `{!bad spec ':<x10': 3.5}`, `{!spec ':.2' on text: hello}`,
  `{!no text: *Node}`. `strings.format` no longer panics on a mismatch, and
  `html` marks extra values.
- **Template check in `dyn vet`:** vet checks the templates of template
  functions, like Go vet's printf check. A template function hands its text to `fmt.template_piece`, directly
  or through wrappers, across modules. Helpers such as SQL `exec` or loggers
  are never flagged.

### Diagnostics

- **Hints for other languages' spellings:** most come with a `dyn fix` rewrite:
  `as`, `elif`, a C-style `for`, closures, `fn` inside a struct, methods
  (`p.bump()` suggests `bump(&p)`; `name.len()` suggests `name.len`), `func`,
  `def`, `function`, a local `const x = ...`, `and`/`or`/`not`, `int`,
  `string`, `True`, `None` and `null`.
- A missing `}` is reported at the `{` it leaves open.
- A missing `fn main` names the module, without showing internal source.
- `<error>` placeholders no longer appear in follow-on errors.
- Number mismatches show the `#cast(T, value)` that fixes them, and pointer
  arithmetic points to `#slice`.
- A run-time `#assert` points to `testing.expect` and `panic.assert`.
- Runtime checks fail in plain words, such as
  `nil pointer dereference (pointer.nonnull.ok)`.
- `dyn chek` suggests `check`.
- The note for a failed generic instance names the right call.
- `dyn vet` no longer reports state carried from call to call as unread, and
  it reports `catch err { }` that drops the error.

### Tools

- **Build from the parent directory:** `dyn build hello` writes `hello/hello`.
- **Cache stamp:** the executable cache stamp moved from `OUTPUT.dyncache` to
  the per-user cache directory. A stamp left by an older compiler is deleted.
- **Isolated tests:** `dyn test`, `dyn fuzz` and `dyn bench` run each test in
  its own process. A failure no longer stops the run, and the run ends with a
  summary (`test result: FAILED. 3 passed; 2 failed`). Harness frames are hidden.
  `expect_equal` prints the expected and actual values, and its parameters are
  now `actual, expected`.
- **`dyn fmt` layout:** fmt writes `fn main() {` and `P{ x: 1 }`, and removes
  parentheses around a whole `if`/`for` condition. `--diff` prints unified hunks with three
  lines of context.

### Performance

- Release builds read a struct field once, before a loop that writes no memory.
- Index checks that can never fail are removed (`xs[h % xs.len]`).
- The 10M-key hash-map benchmark gap to gcc -O2 went from +17% to +9.5%.

### Documentation

- **README:** opens with what Dyn is, install, a first program and where to
  go next (`brief.md`). Toolchain internals moved to
  `docs/internals/toolchain-and-sdk.md`.
- **Doc fixes:** about 62 doc-vs-compiler mismatches are fixed. Examples:
  printing lives in `std/console`; `find`/`pop` return `T!`; the `main` signatures; and
  integer-to-float conversion.
- **New `tests/documentation-names.py`:** checks every `module.member` and
  module path the docs mention.
- **New sections:** reading JSON objects and arrays, and iterating an `Array`.

## 0.1.0-preview.62

### Language Server (`dyn lsp`)

- **Punctuation-only `triggerCharacters`:** Removed letters and `_` from
  `completionProvider.triggerCharacters` (keeping only `"."`, `"/"`, `"#"`,
  `"\""`) so editors like DNA can filter open completion popups smoothly in
  memory instead of firing a server round-trip on every keystroke.
- **`.Variant` completion in unclosed `case` blocks:** `lsp_completion_shorthand_enum`
  now completes enum variants in unclosed `case` blocks (`case m { .` before
  typing `}`) and arms with an empty `=>` (`case m { . =>`).

## 0.1.0-preview.61

### Language Server (`dyn lsp`), Standard Library & Book

- **No diagnostic or semantic-token flicker (`dyn lsp`):** Removed the blank
  intermediate `publishDiagnostics: []` flash before semantic analysis, echoed
  `textDocument.version` on diagnostic publishes, returned LSP `-32800`
  (`RequestCancelled`) on cancelled `semanticTokens/full` requests, and fixed
  semantic token classification for function calls, struct literals, fields,
  type aliases, and import namespaces.
- **LSP completion fixes (`dyn lsp`):** Stopped spamming completions when
  typing a closing `"` on `use "..."` or ordinary strings; added aliased import
  completion (`use alias "..."`); added `.len` completion on slices, `str`,
  fixed arrays, and SIMD vectors; expanded context-aware `.Variant` completion
  to incomplete `case` arms, `if`/`for` conditions, unclosed calls, and
  unclosed struct literals; and added uppercase `"A"`–`"Z"` trigger characters.
- **Progressive-disclosure HTTP, thread, and fiber defaults:**
  - `std/net/socket`: added `socket.parse_ipv4` (`"127.0.0.1:8080"`, `"localhost:8080"`, `":8080"`).
  - `std/net/http` & `std/net/http/evented`: added stateless routes
    (`http.PlainRoute`, `http.handle_get`/`handle_post`/..., `http.plain_router`,
    `http.dispatch_plain`) and high-level `evented.listen`, `evented.listen_handler`,
    and `evented.listen_with` with `evented.ListenOptions` (no `App` struct or
    manual worker/arena wiring required unless you want it).
  - `std/thread`, `std/thread/pool`, `std/fiber`: added `DefaultStackSize`,
    option structs (`SpawnOptions`, `pool.Options`, `fiber.PoolOptions`),
    `thread.run`, `thread.scope_run`, `pool.open`, and `fiber.pool_open`.
  - Re-exported `pub type IoErr = io.IoErr` in `std/fs`, `std/net/http`,
    `std/net/http/evented`, `std/thread`, and `std/thread/pool`.
- **The Dyn Book overhaul:** Expanded all chapters with walkthroughs and
  explanations (including `core`/`heap`/`std`, `mem.sub_arena`, `heap/container/pool`,
  `std/thread/pool`, stateless HTTP, and splitting low-level layout, SIMD, and
  work-stealing fibers into Chapters 14, 15, and 16).

## 0.1.0-preview.60

### Language, Compiler & Standard Library

- **Array literal to `[]const T` slice coercion:** Array literals (`[a, b]`) now
  coerce directly where a `[]const T` slice is expected (function arguments,
  option-struct fields, locals, `const` globals, and field defaults) without a
  trailing `[..]`, propagating the element type for `.Variant` enum shorthand
  and untyped literals. Mutable `[]T` slices continue to require explicit storage.
- **Struct literals in struct field defaults:** Fixed an AST item-table bug where
  struct fields whose default value was itself a struct literal (or tagged-union
  payload) leaked their inner field items into the enclosing struct literal.
- **Generic variadic functions:** Generic functions may now declare a trailing
  variadic parameter (`fn query<T>(..., args: ...any)` or `fn sum<T>(xs: ...T)`),
  with type inference across variadic arguments, dynamic argument storage beyond
  64 arguments, and `dyn vet` format-placeholder checking.
- **Enum shorthand vs. imported symbol collision:** Calling `.Variant(...)` on a
  payload enum no longer triggers a false `imported function must be
  module-qualified` error when an imported module exports a type or function with
  the same name.
- **Workspace root discovery via `dyn.dcf`:** `dyn check`, `dyn test`, `dyn vet`,
  `dyn build`, `dyn run`, and `dyn lsp` now walk parent directories for `dyn.dcf`
  or `dyn.project` to establish the workspace import boundary while keeping the
  target subdirectory as the entry module (resolving bare imports against the
  entry directory first).
- **`strings.Builder` arena ergonomics (`heap/strings`):** `strings.make_builder`
  now binds the arena on `Builder`, enabling `strings.push(&b, s)`,
  `strings.push_byte(&b, ch)`, and `strings.push_format(&b, template, args...)`
  without threading `arena` into every call; existing `strings.append*` functions
  remain unchanged.

## 0.1.0-preview.59

### Compiler, Tooling & Documentation

- **SDK import suggestions & auto-fix (`dyn check`, `dyn fix`, `dyn lsp`):**
  Unresolved `use` imports that guess the wrong layer (`use "std/json"`,
  `use "core/crypto/pem"`), omit a prefix (`use "array"`), or contain a typo
  (`use "heap/mme"`) now suggest matching SDK modules. Exact wrong-layer and
  short-name matches carry certain auto-fixes applied by `dyn fix` and LSP Quick
  Fix; fuzzy typos emit non-certain suggestions.
- **Missing-import fixes for qualified calls & types:** Writing an unimported
  SDK qualifier such as `console.println(...)`, `mem.arena_alloc(0)`, or
  `*mem.Arena` now reports `add use "..."` with a certain `dyn fix` / LSP Quick
  Fix that inserts the `use` line after `#!`, `#target`, and existing imports.
  Candidate modules are verified against public declarations to disambiguate
  overlapping names (such as `font.open` → `heap/font`) and avoid false
  positives on local names.
- **Short module names in `dyn docs` & LSP `use "..."` completion:** `dyn docs`
  now accepts short or wrong-layer SDK names (`dyn docs json`, `dyn docs mem`,
  `dyn docs array`), listing candidates when ambiguous (`dyn docs sys`). Typing
  inside `use "..."` in `dyn lsp` now suggests matching full SDK paths (e.g.
  `use "js` → `heap/encoding/json`).
- **Stdlib task guide & `str` clarity:** Added a "Find a module by task" table
  to `docs/guide/std.md` (and `src/guide.inc`), clarified `str` as a built-in
  alias for `[]const u8` in `examples/tour/main.dyn`, and documented the new
  import/docs tooling in Book Chapter 13.

## 0.1.0-preview.58

### Standard Library

- **Power-of-two size classes for oversized sub-arena blocks (`heap/mem`):**
  `arena_grow` and `try_arena_grow` now round oversized growth blocks (`> 64 KiB`)
  on unbounded custom sources (`mem.within` / `mem.sub_arena` with `limit == 0`)
  up to power-of-two multiples of `block_size` (with fallback to exact `need` for
  tight backing buffers). Repeated variable-size pushes above `64 KiB` now reuse
  the same recycled block instead of stranding exact-size blocks on
  `parent.recycled_blocks`, while bounded sub-arenas (`limit != 0`) keep exact
  `need` so tight budgets are preserved.

## 0.1.0-preview.57

### Standard Library

- **Recyclable sub-arenas (`heap/mem.sub_arena`, `mem.within`):** Added
  `mem.sub_arena(parent, limit)` and block recycling on `mem.within` via an
  intrusive `recycled_blocks` free list on `mem.Arena` (`ArenaHeader` increases
  from `144` to `160` bytes, `ArenaBufferOverhead` to `175`). Releasing or
  rewinding a child arena returns its blocks to `parent` so later sub-arenas
  reuse them with zero parent growth and zero OS syscalls; `arena_rewind`
  prunes recycled blocks past the mark, and `--check-lifetimes` poisons
  returned blocks with `0xDD`.
- **Lazy per-slot pool arenas (`heap/container/pool.arena`):** Added
  `pool.arena(&pool, handle)` to lazily attach a `mem.sub_arena` to any live
  pool slot, unifying `pool.Pool<T>` handles with the standard `*mem.Arena`
  allocator used across `heap/` and `std/`. `pool.release` and `pool.clear`
  automatically release and recycle each slot's sub-arena back to the pool's
  backing arena; flat pools that never call `pool.arena` pay zero sub-arena
  overhead.

### Tooling & Documentation

- **Automated Book sync and release gating:** Added `tools/book_surface.py`,
  `tools/sync-book.py`, `tools/book-drift.py`, `tools/book-auto-author.py`,
  and `just sync-book`/`book-drift`/`book-check`/`release-book` recipes.
  `tests/book.py` now verifies debug/release sample outputs (`docs/book/outputs.json`),
  auto-generated compiler/release reference (`docs/book/reference.md`),
  compiler/std surface & stale-prose drift (`docs/book/surface.json` against
  `src/removed_*.inc`), and inline `` `code` `` rendering in `docs/site/book.dyn`.
  `.github/workflows/release.yml` now gates every release on `book.yml`,
  `.github/workflows/book.yml` redeploys Pages on published releases, and
  `.github/workflows/book-update.yml` automates post-release sync PRs.
- **Book and guide fixes:** Fixed Preview 56 drift across Chapters 01, 02, 04,
  05, 06, 07, 10, 13 and 14, `docs/guide/{brief,collections,costs,memory,memory-patterns,std}.md`,
  `examples/01-life`, `examples/tour`, and regenerated `src/guide.inc` and
  `docs/guide/std-index.md`.

## 0.1.0-preview.56

### Language & Compiler

- **Low-level layout & systems primitives:** Added `union` types (including
  untagged C-compatible unions), `align(N)` struct and field alignment,
  `packed struct` with explicit bitfield widths (`field: u8:3`), native
  `i128` / `u128` and IEEE-754 `f16` scalar types, `thread_local` globals
  (ELF TLS, Mach-O TLV, Windows PE `.tls`, and bare-metal), and raised
  `MAX_AGGREGATE` to 64 MiB.
- **Portable SIMD & hardware acceleration:** Added 128-bit and 256-bit SIMD
  vector types (`f32x4`, `f64x2`, `i32x4`, `u8x16`, `f32x8`, `f64x4`, `i32x8`,
  `u8x32`, etc.) with `core/simd` (`#fma`, `#sqrt`, `abs`, `min`/`max`/`clamp`,
  `cmp_*`, `movemask_*`, `any`/`all`, `select_*`, `shuffle_*`/`swizzle_*`,
  `hmin`/`hmax`), native lowering across x86-64 SSE/AVX2, AArch64 NEON &
  AES/SHA2 crypto extensions, RISC-V RVV 1.0 (33 vector instructions), and
  Wasm32 SIMD128 (all verified byte-for-byte against `llvm-mc`).
- **Windows PDB debugging symbols:** Native PE/COFF linker (`src/link_coff.c`,
  `src/backend/coff.inc`) now emits full CodeView PDB sidecars (`/names`, TPI
  procedure types, DBI module streams, `S_COMPILE3`, `S_GPROC32`, C13
  source/line tables, section contributions, and PE section headers), verified
  with `llvm-pdbutil`.
- **Enum matching ergonomics:** Unit variants and wildcards on payload enums
  support `==`/`!=` (`tok == .Eof`, `tok == .Number(_)`); `if`/`else if`/`for`
  support inline payload binding (`if tok == .Name(name) && name.len > 0 { ... }`
  and mutable `*ptr` bindings); flat early-exit unwrapping
  (`if tok != .Name(name) { return }`) binds `name` in the rest of the block;
  single-statement `case` arms allow braceless syntax (`pattern => stmt`).
- **Transparent `str` alias:** `str` is a transparent alias for `[]const u8`.
- **Format specifiers:** Added `{X}` (uppercase hex) and width/zero-pad/precision
  specifiers (`{:[0][width][.prec][x|X]}`) in `core/fmt`.
- **Tooling & docs:** Added `tools/dyn-bind.py` C header binding generator,
  Book Chapter 14 (*Low-Level Systems, SIMD, and Concurrency*), regenerated
  `docs/guide/std-index.md` (`3,564` declarations) and `src/guide.inc`.
- **Soundness & SSA fixes:** Fixed SSA prologue ordering for over-aligned
  (`align > 16`) locals so incoming vector arguments are preserved at `-O2`;
  tightened field-mutation tracking on `const` pointers, non-exhaustive `case`
  diagnostics, `nocopy` alias checking, and 32-bit `u64` index width enforcement.
- **DCF 0.3 vendor update:** Updated `vendor/dcf/dcf.h` to DCF 0.3.0 and
  migrated `boards/board.schema.dcf`, `docs/guide/dyn.schema.dcf`, and
  `docs/guide/dyn.lock.schema.dcf` (required-by-default with `?`, `map { TYPE }`).

### Standard Library

- **Work-stealing fiber pool (`std/fiber/pool`):** Added cache-line padded
  (`align(64)`) Chase-Lev lock-free work-stealing fiber scheduler
  (`pool_start`, `pool_submit`, `pool_yield`, `pool_wait_idle`, `pool_steals`,
  `pool_completed`, `pool_shutdown`) across Linux, macOS, and Windows.
- **Pure-Dyn cryptography & TLS 1.3 (`core/crypto/rsa`, `core/crypto/p384`, `std/net/tls13`):**
  Pure-Dyn RSA, NIST P-384 (`ecdsa_secp384r1_sha384`), and RFC 8446 TLS 1.3
  client with `NewSessionTicket` and bidirectional `KeyUpdate`, verified live
  against OpenSSL 3.
- **Pure-Dyn database drivers (`std/db/postgres`, `std/db/redis`):**
  PostgreSQL wire protocol with `SSLRequest` → TLS 1.3, SCRAM-SHA-256, binary
  parameters, connection pooling, prepared statements, transactions/savepoints,
  and `COPY IN`/`COPY OUT`; Redis RESP client with TLS 1.3, pipelining,
  Pub/Sub, and Streams.
- **Pure 3-layer split (`core/` → `heap/` → `std/`):** Moved allocation-free
  and OS-free modules (`io`, `fmt`, `bufio`, `log`, `html`, `encoding/csv`,
  `archive/tar`, `bytes.glob_match`) to `core/`; introduced `std/console` for
  process `stdin`/`stdout`/`stderr` and `print`/`println`/`eprint`/`eprintln`;
  moved arena-backed formatting helpers to `heap/strings`.
- **Unified text builder:** Merged `heap/bytes/builder` into `heap/strings`
  (`strings.Builder`, `strings.Writer`, `strings.make_builder`, `strings.append`,
  `strings.bytes`, etc.) with `dyn fix` migration rows; widened `strings.join`
  to accept `[]const []const u8`.
- **Fallible search & pop (`!` instead of sentinels):** `core/bytes` (`find`,
  `find_last`, `find_byte`, `find_last_byte`), `core/bytes/search.find`,
  `core/slice` (`find`, `find_last`), and `core/sort.search` return `usize!`;
  `heap/container/array.pop` and `core/container/ring.pop` return `T!`.
- **Uniform container & iterator APIs:** Aligned `make`/`len`/`capacity`/
  `is_empty`/`clear`/`contains`/`peek`/`last`/`slice` across `array`, `map`,
  `ring`, and `pool`, and added `pool.walk`/`pool.next` and `bytes.next`
  iterators matching `map.walk`/`map.next`.

## 0.1.0-preview.55

No language changes. One library signature change has a `dyn fix` row:
`map.init`, `map.init_with` and `array.init` now take a starting capacity
after the arena (`dyn fix` adds `0` to existing calls), and maps grow and
rehash in place. Compilation is 21–50% faster across check, debug, warm
cache, one-line edit and release builds with byte-identical release binaries;
compiler release peak RSS drops by ~25%, Linux fiber stacks opt out of
transparent huge pages (-98% suspended RSS), HTTP/1.1 drops HTTP/2 and HTTP/3
code (-10.5% on Chirp), and relocation-free `const` globals move to `.rodata`.
Generated code adds sub-slice bounds elimination, post-combine addressing,
spill-density constant priority, 32-byte innermost loop alignment, literal
partial-inline discounts, jump-table phi threading and pre-shifted constant
division. Also new: a unified Dyn-built documentation site for the Book and
all guides, DCF schema bracket constraints (`[TYPE min ... max ...]`,
`map [TYPE min ... max ...]`), RISC-V empty-`main` linking, target-dependent
`#asm` syscall/SMCCC/semihosting modeling, board-aware cache keys, and
execution/Mach-O tests for Windows ARM64 fibers and the x86_64 iOS simulator.

### Performance

- Sub-slice bounds checks (`text[at..at + 8]` inside `for text.len - at >= 8`
  and `src[written..written + count]` where `count = min(src.len - written,
  room)`) now fold away when the base is inductively `<= len` and a
  dominating subtraction check or unsigned minimum proves the slice length
  fits in the remaining bytes, eliminating both the wrap and upper checks in
  SWAR scanners (`html.brace_free`, `json.plain_prefix`,
  `http.value_invalid_at`) and buffered writers (`http.evented.output_write`).
  Monotonic offset-guarded loops (`for i + 3 < data.len`, stepping by at most
  one) also eliminate bounds checks on `data[i..i + 3]` and fold the constant
  offsets into x86-64 memory operands.
- On x86-64, combined word loads and stores (`binary.load_u64_le(s[at..at + 8])`,
  `binary.store_u64_le`) now run a targeted post-combine address-folding pass
  so the slice base+offset addition folds directly into `[base + index*1]`
  instead of emitting a separate `lea` before `mov`.
- Retained wide loop constants are ranked by spill density during linear-scan
  register allocation instead of sharing a flat priority: heavily reused SWAR
  masks (such as `0x8080808080808080`, used four times per iteration in
  `json.plain_prefix`) stay in registers ahead of single-use masks while
  constants still spill before regular values.
- ELF `.text` (and split-text) sections in x86-64 release builds now emit
  64-byte `sh_addralign` when a function or AXPY loop uses 64-byte alignment
  so the linker preserves 64-byte function alignment and 32-byte innermost
  loop alignment (loop-free objects keep 16-byte alignment); innermost release
  loop headers align to 32 bytes (outer loops stay on 16, PGO cold loops get
  no padding), and the 38-byte inline AXPY vector loop aligns to 64 bytes so
  its loop branch never straddles a fetch line.
- Partial inlining discounts a callee's estimated growth by the share of
  parameters passed as literals (up to half), since constant arguments fold
  the fast path's length check and short copy: buffered writers with many
  literal separator writes (such as DCF's `stream_value`) expand more fast
  paths at O2 without increasing DNA's `.text` size.
- On x86-64 a byte copy of known length up to eight bytes, as
  `slice.copy` of a short literal has once a writer's put expands, is byte
  loads and stores in the copy loop's order instead of the length
  dispatch that needs RDI, RSI and RCX: a one-character JSON separator is
  two instructions.
- A branch whose comparison a dominating branch already decided folds,
  with the operands in either order: an expanded
  writer put's `if text.len > room` followed by the copy's own
  `destination.len < source.len` test and the copy loop's version test
  compares once instead of three times.
- A `case` on a call that returns an integer, bool or enum without
  payloads, as `case kind(value)` with `kind` testing for nil first,
  expands the call when its arms bind nothing, and the jump table on the
  result threads past the phi: the nil path goes straight to `.Missing`,
  so every other arm is reached only past the nil test and alignment check
  of the field read, and its own checks of `value` fold away. DCF's
  `stream_value` checks its value once instead of once per arm.
- Unsigned 64-bit division by a constant whose magic number needs 65
  bits takes the shorter form when one exists: `x / 100` shifts `x` right
  by two first and is `shr`, `mul`, `shr` (as gcc emits it) instead of a
  multiply followed by an add, halve and shift, and a dividend of known
  smaller width (`v & 0xFFFFFFFFFFFF`) gets a magic number for its width.
  `x % 100` shares the sequence. Divisors such as 7 keep the add-and-halve
  form.
- Debug builds emit machine code on the backend's workers, as release
  builds do, instead of on one thread: each worker emits its functions
  into a shard of its own, with their stack trace rows and DWARF lines,
  epilogues and variable scopes, and the driver places them in order.
  To make a function's code independent of where it lands, x86-64 debug code
  no longer pads loop headers to 16 bytes with NOPs (debug code is not tuned,
  and the padding counted from wherever the function happened to start): DNA's
  debug `.text` is 13 KB smaller and otherwise the same instructions. Release
  builds with `--debug-info` keep serial emission.
- Cache keys and source fingerprints (the compiler binary, every source
  text, link inputs, runtime objects, `#load` files, module ABI digests and
  the editor's text hashes) hash eight bytes at a time over four lanes
  instead of one byte at a time, and a source without `#load` is no longer
  read token by token for its `#load` calls, four times per build. Existing
  cache entries are not reused once, as their keys change.
- Finding the library functions a program can reach, so `dyn check` and
  builds skip checking the rest, scans every body once on up to eight
  threads and then walks the results, instead of scanning reachable bodies
  one after another on one thread.
- Global initializers of 4 KB or more, such as generated tables
  (`heap/unicode`'s are 430 KB), are lowered on worker threads before the
  other globals, and merged in order where the serial lowering reaches
  them, so the program is the same.
- Frontend name-index lookups (`DynNameIndex`) now hash eight bytes at a
  time, and lazy library reachability skips numeric tokens and filters
  candidate identifiers through a 32 KiB L1-resident Bloom filter before
  probing the function index.
- Module loading and rewriting avoid redundant syntax scans and copies:
  `dyn_source_prepare` skips the reflection scan when a source contains no
  `#`, `dyn_sources_merge` and in-place rewrite patching keep already
  validated trees, module rewriting reuses the `DynScopeIndex` built
  during deferred reference checking and patches node spans with monotonic
  preorder/postorder cursors, and non-sanitized `dyn check` exits skip
  tearing down the AST and merged source right before exit.
- The native SSA backend builds a lazy per-value CSR use index and
  generation-stamped block tables for `ssa_dead_over` instead of scanning
  every instruction per call, skips no-op `ssa_resolve_all` sweeps when no
  copy was added, narrows `ssa_forward` to saved single-writer regions,
  and hashes interned strings a word at a time.
- Sharded SSA emission dispatches heavy functions first via lock-free work
  stealing with reusable per-worker `SsaPrepared` buffers and targeted
  driver wakeups (allowing up to 16 sharded workers on large release
  builds), and sizes `BackendContext` local, RISC-V anchor, and Windows
  unwind arrays to the program and target so worker shards stay ~240 KiB
  instead of 18.6 MiB and avoid Linux 2 MiB transparent huge-page bloat.
- Frontend and backend parallel passes now share a persistent process-wide
  worker pool instead of creating and joining threads per phase, with
  serial reentrancy fallback, `fork()` safety, and clean shutdown under
  sanitizers.
- Build and object caching hashes artifacts in a single 64 KiB copy pass
  instead of rereading objects up to three times, reuses `build_key` and
  `codegen_key` across check and store in one command, and skips freeing
  parsed sources on non-sanitized warm cache hits. Together with the
  frontend, SSA, and pool work above, DNA's check drops from 67.6 to 53.7 ms
  (-20.6% wall, -24.8% CPU), cold debug from 172.0 to 113.6 ms (-34.0%),
  cold release from 171.3 to 135.6 ms (-20.8%), warm debug from 42.9 to
  21.4 ms (-50.1%), and one-line-edit debug rebuild from 233.4 to 117.5 ms
  (-49.7%) with byte-identical release binaries.

### Memory

Peak RSS is `ru_maxrss` from `wait4`, measured on x86-64 Linux with
transparent huge pages set to `always`.

- `map.init`, `map.init_with` and `array.init` take a starting capacity
  after the arena: `map.init(&m, arena, 0)` grows from empty as before, and
  `map.init(&m, arena, n)` takes tables for `n` entries at once. `dyn fix`
  adds the 0 to old calls. A map's tags and entries are now one push, and a
  full map whose tables are the arena's newest push doubles them where they
  are, rehashing in place, instead of leaving every smaller table behind:
  a 1M-entry `Map<u64, u64>` with an array of 1M `u64` uses 44.0 MB of
  arena instead of 79.7 MB and peaks at 42 MiB instead of 76 MiB, in the
  same time; with both capacities given it runs a third faster.
- Compiler peak memory in release builds drops by ~25%: emission shards no
  longer touch pages of their array block, syntax trees and per-file source
  references are dropped before the backend runs, and each worker's SSA
  chunk pool caps retained chunks at 256 KiB instead of 4 MiB. A release
  build of the DNA editor peaks at 89.8 MiB instead of 118.9 MiB with
  `--no-cache`, and 99.3 MiB instead of 127.8 MiB as a cold default build,
  in the same wall time.
- A Wasm arena's default block is now 4 MiB less its 16-byte region header,
  filling 64 WebAssembly pages exactly instead of 65 (eliminating nearly
  64 KiB of unused linear memory per default arena).
- An HTTP/1.1 `std/net/http/evented` server links no HTTP/2, HTTP/3, HPACK
  or QPACK code when `Config.http2` is left zero (`h2_start` publishes
  `h2_write_stream` through an atomic word), and each worker lends one
  shared `send_staging` buffer to plain TCP connections until a write hits
  `WouldWrite` so fast replies never fault per-slot `slot_output` pages.
  Chirp's release binary drops from 415,296 bytes to 371,856 (-10.5%);
  peak RSS drops from 8.5 to 8.0 MiB at 256 connections and from 11.1 to
  9.4 MiB at 512.
- Linux fiber and thread stacks of 2 MiB or more (`std/os/linux.stack_map`)
  advise `MADV_NOHUGEPAGE`, preventing 2 MiB transparent huge-page faults
  on first touch: 16 suspended 4 MiB fibers peak at 0.5 MiB instead of
  32.0 MiB (-98.4%).
- Constant slices of constant arrays (including the prelude's
  `dyn_builtin_types` reflection table) are laid out statically in
  `.data.rel.ro` instead of `.bss` with runtime startup code, removing
  `__dyn_backend_initialize` from `examples/tour` (4.5 KiB) and cutting it
  from 12.1 KiB to 2.0 KiB in Chirp; `constant_literals` also skips
  duplicate images of static global initializers. Relocation-free `const`
  globals now live in `.rodata` (16-byte aligned across ELF, Mach-O
  `__TEXT,__const`, and COFF `.rdata`) instead of `.data.rel.ro`, cutting
  DNA's `GNU_RELRO` segment from 140.6 KiB to 38.4 KiB and Chirp's RW
  segment from 23.4 KiB to 12.3 KiB on disk.

### Targets and runtime

- Windows on ARM64 fibers are now executed in tests:
  `tests/windows-arm64-fibers.py` runs the unchanged Windows ARM64 executables
  under a small PE loader on `qemu-aarch64` (fake TEB in `x18`, Windows's
  guard page growth and exception dispatch), verifying debug and release
  switches with TEB restoration and stack-overflow handling (`memory fault:
  stack overflow` + trace in debug, `STATUS_STACK_OVERFLOW` in release).
- `x86_64-ios-simulator` executables are verified field by field by
  `tests/ios-simulator-macho.py`: every load command (only kinds a simulator
  executable may carry, one `LC_BUILD_VERSION` with platform 7, minimum 13.0,
  SDK no older), segment placement and protections, and bound imports against
  `runtime/libSystem.tbd` and Zig's bundled MacOSX SDK libSystem export list
  (standing in for the simulator SDK's own list offline).
- `tests/uefi.py` auto-discovers `qemu-system-aarch64` and `AAVMF`/`QEMU_EFI.fd`
  in common install paths and `QEMU_AARCH64`/`AAVMF` environment variables,
  skipping cleanly when absent.

### Fixes

- The executable cache's key hashes the runtime objects the link takes:
  on bare metal the board's choice of the UEFI start runtime and its
  firmware calls, the hooks runtime for `runtime = none` or the SBI
  runtime, instead of the target's default start object (for
  `x86_64-none`, the Linux one). A changed UEFI or hooks runtime used to
  leave a stale image "cached". The link and the key now pick the objects
  in one place.
- A debug build of a program whose `main` is empty (`fn main() {}`)
  links on RISC-V: `riscv64-none`, `riscv32-none` and `riscv64-linux`
  failed with "relocation to '?' out of range". With no expression in the
  program the stack trace header was never laid out, so the address main
  hands to `dyn_trace_start` named no symbol; x86-64 and AArch64 linked it
  as a null pointer.
- `#asm` system-call implicit writes now follow the target's kernel: x86-64
  `syscall` writes `rax`, `rcx` and `r11` on Linux and Android (so Linux keeps
  a value in `rdx` across `syscall`), `rdx` too on macOS and bare metal, and
  `rdx`/`r8`-`r10` too on Windows; AArch64 `svc` writes `x0` (`x1` too on
  Apple targets and bare metal, `x1`-`x17` on Windows); RISC-V `ecall` writes
  `a0` (`a1` too under SBI).
- `hvc` and `smc` write `x0`-`x17`, not `x0`-`x3`: SMCCC 1.0 firmware may
  change `x4`-`x17` and SMCCC 1.2 calls return results there, so only 1.1
  firmware kept a value in them intact. `docs/guide/bare-metal.md` ("System
  calls, firmware calls and semihosting") explains the choice.
- Semihosting traps write their result register: Thumb `bkpt`, AArch64 `brk`
  and RISC-V `ebreak` write `r0`, `x0` or `a0` and memory. AArch64 `#asm` also
  gains `hlt` (`hlt #0xf000`, A64 semihosting), which writes `x0` as well.

### Tools

- DCF schemas now accept `min` and `max` limits on list items and map values
  inside brackets (`[TYPE min ... max ...]`, `map [TYPE min ... max ...]`),
  while outer `= DEFAULT`, `required`, `min` and `max` remain outside;
  `required` and `= DEFAULT` inside brackets are schema errors.
  `boards/board.schema.dcf` enforces non-empty names in `sections[].globals`
  and `sections[].functions` with `[string min 1]`, and
  `docs/guide/dyn.schema.dcf` and `docs/guide/dyn.lock.schema.dcf` use
  `map [{ ... }]`.

### Docs

- The documentation is one site: the Book and every guide, published at
  [17robots.github.io/dyn](https://17robots.github.io/dyn/) by the same Pages
  workflow, which now also runs when `docs/guide/`, `docs/site/` or
  `docs/README.md` change. It has a home page with a short program, left
  navigation in reading order, "On this page" contents, previous and next
  links, heading anchors, copy buttons on code, light and dark themes that
  follow the system with a toggle, a phone layout and print styles.
- The generator is a Dyn program, [docs/site](docs/site/main.dyn), grown from
  examples/08-site: a Markdown renderer for the guides, the Book's text
  format, and syntax highlighting at build time with the keywords, primitive
  types and builtins read from `src/parser.c`, `src/parser_source.inc` and
  `src/builtins.inc`. Search runs in the page over a `search.json` built with
  it, with an entry for every section and every std index declaration. No
  JavaScript framework, highlighter or web font. It builds the 45 pages in
  about 12 ms. `python3 docs/site/build.py` replaces `docs/book/build.py`.
- `tests/book.py` also checks the site: every chapter and guide is listed,
  pages are balanced HTML with unique ids, every internal link and `#anchor`
  resolves, links to other repository files name files that exist, the search
  index points at real sections, and the highlighter found the compiler's
  word lists. The home page's program is built and run like a Book sample.
- Corrected the support scope table in `docs/internals/release.md`.

## 0.1.0-preview.54

No language changes. Release builds compile in about 18% less CPU than
preview 52, and the compiler checks large generic-heavy modules in far less
memory. `#asm` operands are fixed: an instruction that reads and writes the
same place, constant widths, system call registers, and nine registers on
Windows x64. Reflection on types with 17 or more members no longer reads a
dead stack frame. New: relocatable riscv64 Linux Images, AArch64 UEFI, an
x86_64 iOS simulator target, fibers on Windows ARM64, and board files and
`dyn.dcf` in DCF 0.2 syntax. Two changes can need edits: starting processes
is a build error on iOS, and `std/fs/capability` is Linux-only (Android's
seccomp filter forbids `openat2`).

### Performance

- `sys.syscall0` now also runs in place in release builds on AArch64 and
  RISC-V64, since the instruction tables record what `svc` and `ecall` write.
- `#floor`, `#ceil`, `#trunc` and `#round` of an `f64` or `f32` on RISC-V64
  are a few instructions instead of the software routine: below 2^52 in
  magnitude, `fcvt.l.d` with the matching static rounding mode and back,
  keeping the sign (so `#ceil(-0.3)` is `-0.0`); above it, infinities and
  NaN, the value itself. Results are the routine's, bit for bit. RISC-V32
  keeps the routine.
- Inlining charges a caller's budget for what an expansion adds less half
  the call it replaces, and a small function with no loop and no call
  (`if at >= text.len { return 0 } return text[at]`) inlines without
  charge. DCF's number reader no longer calls five of its eleven bounds
  tested reads. The lang-compare parser runs 2-4% fewer cycles at O2 and
  O3, the DCF reader 1-3%; DNA's release `.text` grows 2%.
- A copy loop (`slice.copy`, `fmt.write`, `for i in 0..n { d[i] = s[i] }`)
  of 32 to 1023 bytes between ranges that do not overlap moves 16 bytes at
  a time on x86-64 instead of starting `rep movsb`, which costs 20 to 30
  cycles to start: writing 32- to 192-byte pieces with `fmt.write` takes a
  third of the time. Overlapping and larger copies, and `--no-float`
  builds, keep `rep movsb`.
- A load is reused after a store through the same base and index to bytes
  it cannot overlap: after `node.count += 1`, `node.value` is not read
  again. The addresses differ by constants, so this holds whatever the
  types are.
- Compiling a project in which any file uses reflection no longer hashes
  every source's text once per module to key the module caches; the text
  is hashed once. DNA's release build takes 20% less CPU time than with
  preview 52.
- `fmt.write_u64` and `fmt.write_i64` (and the JSON writer's numbers,
  which use them) count digits by comparison instead of dividing, produce
  two digits per division, and write straight into the buffer instead of
  copying from a temporary: mixed integers format in two thirds of the
  time. `fmt.i64_decimal_into` writes nothing when the sign and digits do
  not all fit.

### Memory

Peak RSS is `ru_maxrss` from `wait4`, measured on x86-64 Linux with
transparent huge pages set to `always`.

- The compiler no longer spends memory and time on errors that a parallel
  semantic worker throws away. A worker cannot instantiate generics, so a
  body that calls `mem.push<T>` or `push_array<T>` goes back to be checked
  serially, and the errors that follow from giving up were each located in
  the source (a scan from the start of the file) and probed their module
  directory, loading and parsing it again. A 2 MB module of 4000 functions
  with arena pushes checked in 2.3 s and 202 MiB, now 0.31 s and 83 MiB;
  `dyn check` of the DNA editor peaks at 74 MiB instead of 95, a debug
  build at 87 MiB instead of 96. `tests/compile-budget-generics.py` keeps
  the budget.
- Reflection on a large enum or struct costs no code per use: its member
  list is read-only data (see Fixes) instead of a stack frame filled with a
  store per member. `enums.count<E>` of the DNA editor's 115-variant
  `Command` was 8,110 bytes of code and is now 18; `enums.index_of<E>`
  shrank from 8,190 to 94.
- Equal constant literals share one copy of read-only data, relocations
  included: each `#typeof(T)` of the same type, and every repeat of the
  same struct or array literal. The DNA editor's data shrinks by 6 KB.

### Targets and runtime

- Windows on ARM64: `std/fiber` builds and switches. The switch saves
  `x19`-`x30`, `d8`-`d15` and, through the TEB in `x18`, the stack bounds
  and guaranteed stack bytes, like the x86-64 one, so a fiber's stack
  overflow reports the same way. Checked by building and inspecting the
  code; not run, as no ARM64 Windows or Wine is at hand.
- New target `x86_64-ios-simulator`, the iOS simulator on Intel Macs: the
  x86_64 macOS code and runtime in a Mach-O for the simulator platform.
  Checked in the files only.
- iOS: starting processes is a build error. The new target property
  `processes` is `yes` on Linux, Android, macOS and Windows and `no` on
  iOS, WASI, the browser and bare metal; `std/process`'s spawning half
  (`spawn`, `capture`, `wait`, `Child`, `Options`, ...), `std/process/pty`
  and `std/os/unix`'s `spawn` are `#target(processes: yes)`, so an iOS
  binary no longer imports `fork`. The environment, the arguments and
  pipes still work there.
- Using a `pub` declaration that only a module's files for other targets
  declare now reports `'process.spawn' is for x86_64-linux, ...; this build
  targets aarch64-ios`, once per module, instead of "has no pub member"
  (`io.println` in the browser, too). Errors inside a module with no file
  for the target all report that module, once.
- Android: every system call the runtime and std make is inside bionic's
  app seccomp filter, which kills an app at any other. On x86_64,
  `sys.Dup2` and `sys.EpollWait` are now `dup3` and `epoll_pwait` (as on
  aarch64 and riscv64 and as bionic calls them); the filter allowed neither
  `dup2` nor `epoll_wait`, which std's child processes and `std/event` used.
  `std/fs/capability` (`openat2`, outside the filter) is now for Linux
  only, not Android. `tools/android-seccomp.tsv` lists the filter's calls
  from AOSP; `tests/android-seccomp.py` checks std against it and runs an
  x86_64 Android program under such a filter.
- AArch64 UEFI: `image.format = "efi"` on an `aarch64-none` board makes a
  PE32+ EFI application for ARM64, and the new `uefi-aarch64` board runs
  `main` on a UEFI start runtime like x86-64's (the firmware console, the
  boot-services heap, `Exit` with the status, its own stack with stack
  checks), leaving the firmware's MMU, caches, FPU and vectors. The entry
  stub is one branch (the firmware calls with AAPCS64); base relocations
  cover the image's 64-bit addresses. New `core/arch/aarch64/uefi`
  (`firmware`, `system`, `print`, `largest_free`, `reset`); `heap.boot`
  takes the boot-services pages when there is no devicetree. The UEFI
  runtime's firmware calls (`runtime/uefi`, shared by both architectures)
  are now their own object, linked only into EFI images on that runtime:
  every other `x86_64-none` program carried them and their 16 KiB memory
  map buffer.
- `riscv64-none` Linux RISC-V Images are position-independent the same
  way: the linker appends the table of the image's 64-bit addresses, the
  start runtime applies it first, and a loader may put the Image at any
  2 MiB boundary (OpenSBI and QEMU put it after the firmware whatever its
  link address). **Changed:** such a board reserves its stack in the image
  and takes its heap from the devicetree or a size; a `stack.region` or
  `heap.region` is now an error, as on arm64.

### Fixes

- The `fields`, `variants` and `arguments` of `#typeof(T)` are static data
  on every backend. Past 512 bytes (17 members) they were built on the
  stack of the function that evaluated `#typeof`, so a `TypeInfo` returned
  from that function read a dead frame in debug and Wasm builds.
- `#asm` that reads and writes the same place in one instruction, such as
  `adds {}, {}, {}` with `x, x, b`, reads the old value again. A read after
  a write-only `{}` of the same variable counted as reading that write even
  inside the one instruction, so the old value was never moved in: a
  release AArch64 build added `b` to whatever the register held. Only a
  write in an earlier instruction, with no label between, makes the old
  value dead. A field or dereference listed twice now shares one register
  as a variable does, so an update split over two instructions
  accumulates instead of keeping only the last.
- A constant `#asm` operand in a register takes the instruction form of its
  type's width. x86-64 `mul {}` with a constant used to pick the first form
  in the table, `mul r8`, so `mov rax, {}` then `mul {}` with a `u64`
  constant multiplied only the low bytes; it is now the 64-bit `mul` (an
  untyped literal is an `i32`, so the 32-bit one). A constant whose width
  the instruction has no form for still takes any.
- The instruction tables record the registers system call instructions
  write without naming them: x86-64 `syscall` writes rax (and rdx, for
  macOS) besides rcx and r11, `int` rax, AArch64 `svc` x0 and x1, `hvc` and
  `smc` x0-x3, RISC-V `ecall` a0 and a1, Thumb `svc` r0. A value could
  live in x0 or a0 across an `#asm` block that named only the number
  register (`mov x8, #172` then `svc #0`) and come back as the kernel's
  result. With the result register known, `sys.syscall0` also runs in
  place on AArch64 and RISC-V64 in release builds.
- Release builds for Windows x64 give `#asm` operands nine registers instead
  of five: rax, rcx, rdx, r8 and r9, then the callee-saved rsi, rdi, rbx and
  r12, which the prologue saves when a block uses them. A block that names
  rax and rdx and had four operands, such as a 128-bit multiply-add, failed
  with "more register operands than free registers". core/crypto's
  `multiply_add` no longer adds in memory on Windows, and curve25519's field
  products use the same `mul` blocks as the other x86-64 targets instead of
  the four-product portable path.
- Thumb `orr rd, rn, #imm` takes only immediates Thumb-2 can encode. The
  16-bit `movw` allowance for `mov rd, #imm` applied to `orr` as well,
  which shares its operation number, so `orr` with 0x1234 (an `#asm`
  constant or a .S literal) was encoded as another instruction; such a
  constant now goes into a register, and a .S literal is an error.
- x86-64 `#asm` never puts a `{}` in the short `op rax, imm32` encodings
  (`add`, `sub`, `and`, `or`, `xor`, `cmp`, `test` and the rest): those are
  shorter forms of the r/m ones, not a need for rax. `add {}, 1000` moved
  its operand into rax, and with the same variable in another `{}` of the
  block the two `{}` were different registers.
- A global variable can be an `#asm` output, as a local or a field can:
  `#asm("mov {}, {}", total, x)` with a global `total` was rejected with
  "give a variable or a field, not total".
- A constant `#asm` operand is an immediate wherever the instruction has an
  immediate form, before it is tried in a register: `mov rax, {}` with a
  constant was a load into a register of the block's pool and a move.
- `#asm` brings in a variable's value wherever the block may leave it as it
  was. A write that a branch in the block can skip (`beqz {}, 1f`,
  `addi {}, {}, 1`, `1:` into another variable) stored whatever the
  register held into the variable; now the variable keeps its value on that
  path. A read after a label that a jump reaches before the write is an
  input too. And a variable that one `{}` names in a fixed register (x86
  `in al, dx`) is in that register in all of its `{}`, not also in another.
- Release builds give `#asm` operands the callee-saved registers the
  register allocator uses after the caller-saved ones (x86-64 rbx and
  r12-r15, AArch64 x19-x28 except on Windows, RISC-V64 s1-s11), and the
  prologue saves one only when a block takes it. A block with five or six
  operands next to `mov rax`/`mul`/`rdx` failed with "more register
  operands than free registers".

### Tools

- Board files, `dyn.dcf` and `dyn.lock` are read with DCF 0.2
  (`vendor/dcf/dcf.h`). Existing files read the same. Words need no quotes
  (`target = riscv64-none`, `image { region = ram }`, `rev = v1.2.0`; URLs
  and text with spaces still do), and dotted keys set table members
  (`image.region = ram`). `boards/board.schema.dcf`,
  `docs/guide/dyn.schema.dcf` and `docs/guide/dyn.lock.schema.dcf` (what
  `dyn get --schema` and `--lock-schema` print) are now DCF 0.2 type lines,
  `memory: [{ name: string required ... }] required min 1`; the shipped
  boards and the guides use bare words. A schema of your own in the 0.1 rule
  form converts with the DCF tool's `dcf migrate-schema`.

## 0.1.0-preview.53

No language changes. A faster backend (small `T!E` calls fold to branches,
partial inlining, in-place system calls, `f32` instructions), constant-time
crypto that runs thousands of times faster, read-once HTML templates, a UEFI
start runtime, relocatable arm64 Linux Images, Android NativeActivity apps
without the NDK, `#target(os: ...)`, `dyn fix --all-targets`, and the Dyn Book
on GitHub Pages. Three changes can need edits: the `uefi-x86_64` board now uses
the Dyn start runtime (programs with their own `efi_main` copy the board with
`runtime = "none"`), `core/crypto/curve25519`'s `Field.limbs` is `[5]u64`, and
`--no-float` on a Wasm target is an error instead of being ignored.

### Performance

The backend changes affect release code only. Cycles are `perf stat` user
cycles, the minimum of several interleaved runs.

- `try f()` and `f() catch ...` on a small `T!E` or `!E` function inline,
  including across modules, and fold to a branch: each `return` and `fail`
  in the inlined body runs the `case` arm it selects right there, binding
  the arm's value, so no error union is stored and read back. A
  `pool.get` in a loop costs 2.7 cycles a lookup instead of 6.0 (a raw
  index is 1.4). An arm that several `fail`s select and that is too large
  to copy runs once after the inlined body. A helper that only fails, such
  as one that records an error and returns it, stays a call.
- Inlining spends its budget where calls cost something. A callee no larger
  than its call (`fn byte_at(p, i) u8 { return p.text[i] }`) inlines
  without charging the caller's budget, so a lexer's dozens of one-line
  reads no longer use it up. A function that
  first tests for its slow path inlines only the test and the fast path:
  `if G { S } T` with a large, calling `S` (a writer's put that drains
  when full, a growable array's push) becomes `if G { f(...) } else { T }`,
  and `return G && R` with a calling `R` (a length test before a compare)
  becomes `G && f(...)`. The unmodified lang-compare parser runs 20%
  fewer cycles (16% fewer instructions), the DCF reader 2%.
- A call of a function whose body is only `#asm` ending in `ret` runs the
  block in place in release builds on x86-64, AArch64 and RISC-V64: the
  arguments go into the registers the parameters arrive in, the result
  comes from the result register, and only the registers the block writes
  are clobbered, not every caller-saved one. `sys.syscall1` to
  `sys.syscall5` now cost their register moves and the `syscall`, `svc` or
  `ecall` instruction. A block that reads the stack (`sys.syscall6`'s
  sixth argument), takes `{}` operands or ends control flow earlier stays
  a call.
- `#sqrt` of an `f32` is one instruction on x86-64 (`sqrtss`), AArch64
  (`fsqrt`) and RISC-V64 (`fsqrt.s`) instead of the software routine, and
  `#floor`, `#ceil` and `#trunc` of an `f32` are `roundss` where the CPU has
  SSE4.1 (`--cpu native`) and `frintm`, `frintp` and `frintz` on AArch64,
  with `#round` `frinta`; f64 already did this. Results are the routine's,
  bit for bit (a loop summing `#sqrt` of an `f32`: 617 cycles an
  iteration before, 4.6 now). The 32-bit targets keep the routine for
  `f32`.
- A zero or sign extension whose uses only read the bits it leaves alone is
  not emitted: `out[at] = #cast(u8, rest - quotient * 10) + '0'` stores a
  byte, so neither the cast's extension nor the u8 addition's is needed.
  On x86-64, `(x & mask) == 0` or `!= 0` with a 32-bit mask, which every
  pointer alignment check and most flag tests are, is one `test` instead
  of a copy, an `and` and a `test`. 2-7% fewer instructions on the
  lang-compare programs, 2-4% fewer cycles at `--opt-level 3`; DNA's
  release `.text` shrinks 0.7%.

Library changes, measured on a Ryzen 9 9950X, release builds. Everything
that handles secrets stays constant time: `tests/crypto-ct.py` traces every primitive on x86_64,
aarch64 and riscv64 in debug and release (see the constant-time guide).

- `core/crypto/aesgcm` is about 5,000 times faster. With AES-NI and
  PCLMULQDQ (x86_64) or AES and PMULL (aarch64 Linux, macOS, iOS, bare
  metal), routines in the runtime seal 16 KiB at 3 to 3.8 GB/s and 64 bytes in
  about 200 ns, against 0.75 MB/s before; the runtime asks the CPU once. Other
  CPUs and targets, Windows on Arm and `--no-float` builds use bitsliced
  AES and multiply-based GHASH (after BearSSL): 130 MB/s.
- X25519 takes 30 µs instead of 646, Ed25519 signing 83 µs instead of 2.1
  ms and verification 125 µs instead of 3.3 ms. `core/crypto/curve25519`
  now holds five 51-bit limbs (`Field.limbs` is `[5]u64`) and multiplies
  with 128-bit products, written with `#asm` on x86_64, aarch64 and
  riscv64; it gains pointer forms (`multiply_to`, `square_to`, `add_to`,
  `sub_to`, `multiply_small_to`, `negate_to`, `assign`) that avoid copying
  values. `core/crypto/core` gains `Wide`, `multiply_add`, `multiply_wide`,
  `add_wide` and `shift_right` for 128-bit arithmetic.
- `core/crypto/p256` signs a hash in 0.12 ms instead of 90 ms and verifies
  in 0.5 ms instead of 170 ms: Montgomery arithmetic over 32-bit limbs,
  complete projective formulas, a fixed comb for the generator and 4-bit
  windows for other points, every table read in full.
- `heap/encoding/base64` decodes eight characters at a time with mask
  arithmetic: 680 MB/s instead of 151, still without a branch or an address
  that depends on the data.
- `html.print` finds the braces of its template eight bytes at a time, and
  `html.template` reads a template once into an `html.Template` that
  `html.render` writes with the same rules; the program keeps the template,
  nothing is cached for it. HTML escaping takes eight bytes at a time
  throughout, about 1.5 times as fast on text with few entities. The
  `projects/htmx-tasks` list (100 rows) serves 81k requests/s instead of
  60k with `print`, 102k with templates.
- `json.text` checks UTF-8 and finds the bytes to escape in one pass and
  writes text that needs no escape in one step: a 50-object list writes in
  5.1 µs instead of 6.5.

### Targets and runtime

- Windows: a stack overflow inside a `std/fiber` fiber reports as on a
  thread. A fiber stack now has a guard page and reserve below it, laid
  out as below a thread's stack, and the switch carries the thread's
  guaranteed stack bytes (32 KiB while a fiber runs), so Windows raises
  `STATUS_STACK_OVERFLOW` with room left: a debug program prints
  `memory fault: stack overflow` and the trace and exits with 101, a
  release program ends with `STATUS_STACK_OVERFLOW`. Before, the process
  ended silently. The debug fault handler now also takes stack overflows
  on threads.
- `#target(os: ...)`: `macos`, `ios` (devices and the simulator),
  `android`, `linux`, and the kernel name elsewhere. iOS code can now be
  told apart from macOS code; files for `kernel: darwin` still serve both.
  `dyn vet` checks iOS separately from macOS.
- Android: executables and libraries carry `.note.android.ident` (API
  level 21) in a `PT_NOTE`, as NDK output does.
- Android: `std/os/android/activity` for NativeActivity apps
  (`ANativeActivity_onCreate`, the activity callbacks, windows, input
  queues, the looper and logcat). Its `#link("android")` and `#link("log")`
  resolve to import stubs that ship with Dyn, so no NDK is needed; an
  Android link never picks up a host library.
- The built-in ELF linker reads import stubs (`dyn-elf-stub 1` text files
  naming a soname and its functions) in place of shared libraries.
- Fixed an x86-64 miscompile under `--no-float` (every `x86_64-none`
  build): zeroing a local of 257 to 4096 bytes used `rep stosb` without
  telling the register allocator that it takes `rdi`, `rcx` and `rax`, so
  a value kept there (a parameter, say) was lost.
- New UEFI start runtime for `x86_64-none` EFI applications: an ordinary
  program with `main` builds with `--board uefi-x86_64`. The runtime keeps
  the image handle and system table (`uefi.firmware()` in
  `core/arch/x86_64/uefi`), runs on a 1 MiB stack of its own with stack
  checks, turns off the firmware watchdog, takes the arena heap from boot
  services (`heap { boot = true }`), prints to the firmware console and
  returns to the firmware with `Exit` (an error status carrying 101 after a
  panic, 104 after a stack overflow). **Changed:** the shipped
  `uefi-x86_64` board now uses this runtime; a program with its own
  `efi_main` and hooks uses a copy with `runtime = "none"` and
  `entry = "efi_main"`.
- `aarch64-none` Linux arm64 Images are position-independent: the linker
  appends a table of the image's 64-bit addresses and the start runtime
  applies it before anything else, so a loader may put the Image at any
  2 MiB-aligned base plus `text_offset` (the header's placement flag now
  says so). Such a board reserves its stack in the image and takes its heap
  from the devicetree or a size; a `stack.region` or `heap.region` is an
  error. Runtime `"none"` Images are unchanged (not relocatable).

### Fixes

- `--no-float` programs that print an enum build again on every native
  target. Printing an enum goes through reflection, and reflection used to
  keep every `case` arm on `any` alive, so heap/fmt's float formatting was
  pulled in and rejected. A reflected `any` now holds only a type some
  TypeInfo names: a boxed type, a `#typeof(T)` type, or a type inside one.
  `riscv32-none` no longer saves `fa0`-`fa7` in `--no-float` prologues,
  and `thumbv7em-none` keeps its integer register model out of the VFP
  registers under `--no-float`. Release builds for riscv32 and Thumb no
  longer read a float result after `main`'s call to the global initializer.
  `--no-float` on a Wasm target is now an error instead of being ignored.

### Tools

- `dyn fix --targets a,b,...` and `dyn fix --all-targets` fix the files
  every named target keeps in one run: plain `dyn fix` checks only the host
  target, so `#target(kernel: windows)` or macOS files needed a run per
  target. `dyn check` takes the same options and reports each target after
  a `check TARGET` line, ending with `N of M targets ok`.
- `dyn test`, `dyn bench` and `dyn fuzz` warn about a `test_`, `bench_` or
  `fuzz_` function they cannot call (parameters, a result, type
  parameters) instead of skipping it silently, which made a misdeclared
  test look like a passing one. The tools guide documents the three
  commands.
- The Dyn Book has a GitHub Pages workflow, `.github/workflows/book.yml`
  (it was parked as `docs/book/pages.yml`): pushes to `main` that touch the
  book or `examples/08-site`, and manual runs, build the compiler, check
  every sample with `tests/book.py`, build the site and deploy it. Pages
  has to be set to deploy from GitHub Actions before it publishes.

## 0.1.0-preview.52

No language changes; the syntax stays as frozen in preview 51. New targets
(aarch64-none, browser apps, Android and iOS), ggml and Vulkan compute, a
faster backend with profile-guided builds, pools, script mode, fibers on
macOS and Windows, constant-time crypto checks and `dyn get`. It fixes a
preview 51 bug on macOS, where a program importing `core/sync/atomic` and
linked with the system linker failed with duplicate symbols. One behavior
change: `dyn run` no longer prints `built ...` on standard output.

### Targets and libraries

- New target `aarch64-none`: AArch64 at EL1 with no operating system, on
  the built-in board `qemu-virt-aarch64` (QEMU `virt`, RAM at
  `0x40000000`, the image 2 MiB in). The start runtime leaves EL2 when
  entered there, installs its vector table, enables the FP unit, keeps the
  devicetree (`x0`, or the one QEMU puts at the start of RAM) in
  `dyn_boot_dtb`, turns on the MMU with an identity map (devices below
  1 GiB, RAM normal and cached) and calls `main`; output is the PL011,
  exit semihosting with PSCI `SYSTEM_OFF` as the fallback. Prologues check
  `dyn_stack_limit` through `x16`. Runtime `"none"`, `heap.boot`,
  `core/embedded/stack`, `interrupt`, `timer` (the generic timer) and
  `uart.pl011` work on it, and `image.format = "linux"` writes an arm64
  Linux Image. See the bare-metal guide's "aarch64-none".
- New `core/arch/aarch64`: EL1 system registers, barriers, TLB and cache
  maintenance, `svc`/`hvc`/`smc`, `switch_stack`, the trap entry
  (`install_traps`, `TrapFrame`, `dyn_hook_trap`, `trap_return` for EL0
  tasks) and `cpu_entry` for a second core, on `#asm`;
  `core/arch/aarch64/psci` (version, `cpu_on`, `cpu_off`,
  `affinity_info`, `system_off`, `system_reset`) and
  `core/arch/aarch64/gic` (GICv2 basics). The built-in assembler has the
  AArch64 `tlbi`, `ic`, `dc` and `at` operations, checked against llvm-mc.
### Browser apps

- `dyn build app --target wasm32-browser` without `--shared` builds a
  browser app: `app.wasm` (exporting `main`), `app.js`, JavaScript glue
  written from `std/browser/glue.js` with only the imports the module has,
  and `index.html` (the module's own, else a generated page). Before, a
  browser build required `--shared`.
- New `std/browser` (console, the listener table for callbacks, timers,
  animation frames, events), `std/browser/dom`, `std/browser/fetch` and
  `std/browser/canvas` (2D). See the WebAssembly guide's "Browser apps".
- A Wasm app imports only the extern fns its live code calls; an unused
  declaration is no longer an import the host must supply.

### Android and iOS

- New targets `aarch64-android` and `x86_64-android`: the Linux code and
  runtime (Dyn links no libc), `#target(libc: bionic)`, and shared
  libraries with a `DT_SONAME` for `System.loadLibrary`. New
  `std/os/android/jni` (version, strings, classes, local references) for
  JNI native methods written as `export fn`s.
- New targets `aarch64-ios` and `aarch64-ios-simulator`: the macOS code and
  runtime in a Mach-O with `LC_BUILD_VERSION` iOS or the iOS simulator,
  minimum iOS 13.0; dylibs are named `@rpath/FILE`. See the new mobile
  guide for what runs here and what is checked only in the files.

### Compute: ggml and Vulkan

- New `vendor/ggml`: CPU inference with ggml (pinned v1.1.1, an optional
  provider `just vendor-libs` builds): GGUF models and metadata, tensors,
  `mul_mat`, `add`, `relu`, `soft_max` and graph computation.
- New `vendor/vulkan/compute`: a device with a compute queue, mapped
  storage buffers, kernels from SPIR-V and dispatch with readback, in pure
  Dyn over the Vulkan loader. See the vendor guide's "Compute".


### Performance

Release code only; no language or library change. Cycles are `perf stat`
user cycles, the minimum of five runs, on the lang-compare programs
(`projects/lang-compare`).

- `try f()`, `f() catch` and a `case` on a call's result read the tag and
  payload from the temporary the call stored its result registers in. They
  used to copy it first with word-wide loads, which cannot forward from the
  call's narrow stores: about 18 cycles a site. A `try` on a call that is not
  inlined now costs 5 cycles against 23, and the DCF reader runs 16-18%
  fewer cycles.

- A call on the right of `&&` or `||` is inlined, including in `for`
  conditions such as `for i < n && alpha(text[i])`: it expands inside the
  branch that runs it, so it still runs only when the left side lets it.
  The branch on the short circuit's result is threaded back into the tests
  that set it. The DCF reader runs another 13-17% fewer cycles, the
  unmodified lang-compare parser 6%.
- Profile-guided builds: `--profile-generate FILE` builds an instrumented
  Linux release program that counts function calls, `if` arms, loop bodies
  and `case` arms and writes them to FILE when `main` returns (runs add
  up); `--profile-use FILE` then gives hot functions eight times the
  inlining budget and cold ones none, ranks call sites by their counts, and
  moves code that never ran out of the hot path. The lang-compare parser
  runs 19% fewer cycles than plain `--release`, DCF `check` 5%. See
  [the toolchain guide](docs/guide/independent-toolchain.md#profile-guided-builds).
  Linux programs carry 112 more bytes of read-only data from the runtime's
  profile writer.
- Small structs stay in registers: a struct built field by field and then
  read as words (returned in registers, as `T!E` results are, or passed by
  value) is assembled in registers instead of stored and reloaded wider,
  which the CPU cannot forward. On x86-64 Linux a by-value struct of up to
  64 bytes goes to the stack as words, so a literal argument is stored
  straight into the argument area, and
  `p.* = T{...}` of a larger struct is built in place without a temporary
  and a block copy (the arena header `mem.arena_from_buffer` writes). The
  DCF reader runs 8-9% fewer cycles, the unmodified lang-compare parser
  17%.
- More bounds checks are proven away: a counter counting down from an index
  already checked (`at := used + width; line[at] = ' '; for at > used {
  at -= 1; line[at] = ... }`), and indexing a slice taken as
  `whole[b..b + n]` below `n`, since `(b + n) - b` now folds to `n` for any
  `n`. `for at >= used`, where `at` can wrap, keeps its check. The
  lang-compare parser runs 2-3% fewer instructions.
- Division and remainder of a value below 2^32 (a `u32`, or a loop that
  keeps dividing one, as a digit loop does) by a constant use a 32-bit
  magic number: one `imul` and a shift instead of a 128-bit `mul` and its
  fixed registers.
- A range test on one local with constant ends, such as
  `c >= 'a' && c <= 'z'`, compiles to one unsigned compare (`c - 'a' <= 25`),
  and a bool computed as `a || b` or `a && b` whose right side cannot trap,
  call or read memory has no branch: `alpha(c)`, three ranges or-ed, is
  straight-line code. DCF runs 1% fewer instructions.
- `heap/container/array` grows in place when its storage is the arena's
  newest push and the block has room, as `heap/bytes/builder` already did,
  instead of moving to new storage and leaving the old in the arena: an
  array alone on its arena uses half the memory (a million `u64`s in 8 MiB
  instead of 16).
- A leaf function whose only calls are its failed checks (bounds, nil,
  alignment) no longer sets up a frame: the failure paths do it before they
  report. The lang-compare parser runs 3-4% fewer cycles.

### Day-to-day gaps

Additions only; nothing here changes existing code.

- New `heap/container/pool`: `pool.Pool<T>` keeps up to a fixed number of
  values behind generation-checked handles. `alloc` fails with `Full`,
  `get` fails with `Missing` once the handle's slot was released or
  reused, `release` of a stale handle does nothing, and `next_item` walks
  the live values. Each slot costs 8 bytes beside its value; the check is
  two compares. See the collections guide.

- `dyn vet` reports a pointer or slice from an arena used after the arena
  took that memory back: after `mem.arena_rewind` to a mark taken before
  it, `arena_reset` or `arena_release`, in the same block. A function takes
  memory back when it adds to its parameter's `generation` field, so your
  own arenas get the check too; nothing is known by name.
- `--check-lifetimes` now also keeps the newest 256 released arena blocks
  reserved with no access, so a pointer into a released arena faults
  instead of reading the next arena's memory at the same address, and on
  Windows it decommits rewound pages as Linux and macOS protect them.
  Without the flag nothing changes. Documented in the debugging guide.
- Script mode: `dyn run` keeps the program it built in the cache with a
  stamp of every file the build read, and the next run executes it
  without loading a source when none changed (0.4 ms instead of 34 ms for
  a script importing json, fs, http and process). `dyn FILE.dyn ARGS` runs
  a script, so `#!/usr/bin/env dyn` works as a first line; the words after
  a run's input go to the program without `--`, and `--` may come before
  the input. `dyn run` no longer prints `built ...` on standard output
  (`--verbose` prints it on standard error). See "Scripts" in the tools
  guide.
- `std/fiber` works on macOS (x86_64 and aarch64) and Windows (x86_64), with
  the same API as on Linux: guarded stacks of their own mapping, nesting,
  isolated fibers. The Windows switch also saves `xmm6`-`xmm15` and the
  thread's stack bounds in the TEB. `fiber.StackGuard` names the guard
  size on every platform. A panic message said `fiber.destroy`; it says
  `fiber.release`.
- Fix: `heap/encoding/base64` decoded through comparisons that branch on
  each character and encoded through an alphabet table indexed by the
  data, so a PEM private key leaked to branch and cache timing as it was
  loaded or written. Both directions now compute each digit with masks
  (encoding 550 MiB/s instead of 1,700 on x86_64, decoding 144 instead of
  260). Found by the new constant-time test, `tests/crypto-ct.py`: a QEMU
  plugin compares the instructions and memory addresses of each primitive
  across secrets on x86_64, aarch64 and riscv64, and a dudect timing test
  runs natively. Every crypto primitive in `core/crypto` passes both; the
  results are in the new constant-time guide.
- New `dyn get`: dependencies named in a DCF manifest, `dyn.dcf` (a git
  repository at a commit, tag or branch, or a tar archive with an optional
  SHA-256), are fetched, pinned in `dyn.lock` by commit and by a SHA-256 of
  their files, kept in the cache by that hash and copied to `deps/NAME`,
  which the project imports as an ordinary directory (`use json
  "deps/dynjson"`). `-u` moves pins, `--offline` builds from the lock and
  the cache only, and `--check` verifies `deps/` for CI. No version ranges,
  no install scripts, no network use beyond git and curl. See the packages
  guide; `docs/guide/dyn.schema.dcf` is the manifest's schema.

### Fixes

- macOS: a program that imports `core/sync/atomic` and links with the system
  linker (`DYN_LINKER=external`) no longer fails with duplicate
  `core.sync.atomic` symbols. In preview 51, the runtime support object's copy
  of that module was weak, but Apple's ld does not drop a weak copy that
  shares a section with strong symbols. The macOS support objects now keep the
  modules they import private. Linux and Windows are unchanged, and the copy
  there stays weak.

## 0.1.0-preview.51

One breaking release: the bare-metal and OS-development work, then the
pre-freeze cleanup. [docs/migrations/prefreeze-cleanup.md](docs/migrations/prefreeze-cleanup.md)
covers both: run `dyn fix` on each source directory, once per target and
until it applies 0 fixes. `#syscall` sites are migrated by hand; `dyn fix`
rewrites `std/sync` atomic operations to `core/sync/atomic` with
`atomic.SeqCst` (what they did) and `mem.clear(p)` to `#init(p)`.

### Bare metal and OS development

- Docs: the Dyn Book, `docs/book`: thirteen chapters built on the examples,
  a web service on the route table and a kernel from
  `projects/kernel-eval-v4`, written in the page format of `examples/08-site`
  (which now has fenced code blocks) and built by it
  (`python3 docs/book/build.py`). `tests/book.py` builds every sample in
  debug and release, bare-metal ones for their target or board. A GitHub
  Pages workflow, `docs/book/pages.yml`, is kept out of `.github/workflows`
  until Pages is turned on.
- Fix: release builds could keep a value in a register an `#asm` block
  writes. The SSA backend picks an operand's register a second time just
  before allocation (preferring the one a parameter arrives in), but the
  allocator still used the first choice's clobbers, so on x86_64 a SeqCst
  `atomic.store_u64` (an `xchg`) after a `sys.syscall6` overwrote the
  syscall's result in `rsi`. `tests/asm-assigned-clobbers.py` checks it.
- Fix: on the Thumb targets the stack check at a function's entry added a
  frame size too large for one immediate through `r10`, before the
  prologue saved it, so a C caller that kept a value in `r10` (which the
  ABI says a callee preserves) lost it across a call to a Dyn function with
  a frame over 4 KiB. The check now uses only `r12`.
- Editors: the language server's builtin completion and hover read one
  table, `src/builtins.inc`: completion no longer offers the removed
  `#instance` and `#offset` and now offers `#offsetof`, `#load` and
  `#assert`, and every builtin has a hover.
- Docs: rule 29 in the rules guide lists `#asm` with the other builtins
  (and no longer `#syscall`); the language guide's list is the same set.
- `core/arch/riscv64/sbi`'s error enum is `SbiErr`, after the `<Noun>Err`
  rule. Code written against earlier builds of this release that says
  `SbiError` gets an error saying so, and `dyn fix --target riscv64-none`
  renames it.
- The tree emitter (debug builds on the 32-bit targets, `DYN_NO_SSA=1`)
  stores an `#asm` output that is a local straight into it, and loads a
  register-wide local input straight into its register, instead of copying
  both through frame words and the stack: riscv64 `compare_exchange_u32`
  is 583 instructions there instead of 705, `fetch_add_u32` 278 instead of
  330.
- `#asm` takes a `const` built from `#sizeof`, `#offsetof`, arithmetic and
  `#cast` as an immediate, negative ones included (`const Down: isize =
  -#cast(isize, #sizeof(TrapFrame))`), also in a function whose body is
  only `#asm`. The riscv64 trap entry moves `sp` by such consts instead of
  a literal 288. Fix: a global `const` initialized with `#offsetof` crashed
  the compiler.
- Fix: a debug build whose entry is a board's `export fn` (x86_64-none
  under Limine or UEFI) printed a panic's message but no stack trace when
  the entry was compiled by the SSA emitter: only `main` started the trace
  table there. The entry now starts it as `main` does.
- `--board NAME` picks a shipped board by name (`--board
  qemu-virt-riscv64-sbi`, `--board uefi-x86_64`): every `boards/*.dcf` is
  embedded in the compiler. A value with a `/` or the `.dcf` suffix is still
  a file; an unknown name lists the boards.
- Board files: `image.format = "efi"` (x86_64-none) builds a PE32+ EFI
  application that UEFI firmware relocates and enters at the program's
  `export fn` entry through a calling-convention stub the linker adds;
  `boards/uefi-x86_64.dcf` is such a board. New `core/arch/x86_64/uefi`:
  the firmware console, the memory map's largest free range (for
  `mem.set_region`) and reset, over `#asm` Microsoft x64 call thunks.
- Board files: `image.format = "linux"` (riscv64-none) builds a raw Linux
  RISC-V Image for U-Boot's `booti` and OpenSBI: a 64-byte Image header
  whose first instruction jumps to the entry, then the image's bytes. The
  ELF is written beside it as `OUTPUT.elf`.
- Board files: `heap { boot = true }` takes arena memory found at boot
  instead of a link-time range, so the board needs no RAM size. On RISC-V
  it is the largest free RAM range of the firmware's devicetree (the image,
  stack, blob and reserved memory excluded); elsewhere the program gives it
  with the new `mem.set_region(start, end)` (bare metal only), which any
  program may call before its first arena. `core/embedded/fdt` adds
  `largest_free`. A board without a heap now has an empty one at the
  image's end instead of at address 0, which supervisor-mode RISC-V images
  above 0x80000000 could not reach (a link error before).
- New `core/embedded/fdt`: a flattened devicetree reader (`read`/`open`,
  `find` by path, `find_compatible`, `walk`, properties, `reg` with the
  parent's cells, `is_compatible`, `memory`, `/memreserve/` and
  `/reserved-memory` entries). It allocates nothing; RISC-V kernels pass it
  the runtime's `dyn_boot_dtb`.
- (breaking) `#syscall` is gone. System calls are library code:
  `sys.syscall0(number)` to `sys.syscall6(number, a, ..., f)` in
  `std/os/linux/sys` and `std/os/macos/sys` take integers or pointers, make
  the call with `#asm` (`syscall`, `svc`, `ecall`) and return the kernel's
  `isize`, a negative errno on failure. Rewrite `#syscall(sys.Write, fd, p,
  n)` as `sys.syscall3(sys.Write, fd, p, n)`, the digit being the number of
  arguments; the compiler's error says so. The Linux constants now carry each
  architecture's own number (`numbers_<arch>.dyn`, generated from the
  kernel's tables), so the compiler's x86-64-to-other number translation is
  gone too; `sys.Dup2` and `sys.EpollWait` are `dup3` and `epoll_pwait` off
  x86_64 and need their extra argument, 0, passed. Bare system call numbers
  are the architecture's own. A literal argument for a non-generic parameter
  of a generic function now takes that parameter's type, so
  `sys.syscall1(39, 0)` needs no cast.
- `--linker-script FILE` is read by Dyn's own linker instead of handing the
  link to `ld.lld`: `ENTRY`, `MEMORY`, `SECTIONS` with output addresses,
  `AT`, `ALIGN`, `> region`/`AT> region`, input patterns, `KEEP`,
  `/DISCARD/`, assignments, `PROVIDE` and `.`, with orphans placed as
  ld.lld places them. Constructs outside the subset are errors with the
  script's line. The board's symbols, stack and heap still apply where the
  script does not define them, so a script may leave out
  `__dyn_stack_top`. `DYN_LINKER=external` still uses `ld.lld -T`.
- `--link file.S` (or `.s`) assembles the file with the built-in assembler
  that `#asm` uses and links the object, on every target with an assembler
  (x86_64 in Intel syntax, AArch64, RISC-V, Thumb), so no external
  assembler is needed. Labels, GNU local labels, `.text`/`.data`/`.bss`/
  `.section`, `.globl`, `.align`/`.p2align`/`.balign`, `.byte` to `.quad`,
  `.ascii`/`.asciz`, `.zero`/`.space`/`.fill`, `.incbin` (relative to the
  file), `.equ`/`.set` (folded into instruction operands) and label
  differences are supported; there is no C preprocessor and no macros, and
  both are errors. Errors give the `.S` file's line. See "Assembly files"
  in the bare-metal guide.
- `export fn local "symbol"(params) Result { body }` defines a Dyn function
  under an exact, global linker symbol, the mirror of `extern fn`: assembly,
  C, a trap vector or a loader can call it by name. It is always emitted,
  even when nothing calls it or every call is inlined, and takes only C
  boundary types (no slices, `str`, `any`, arrays, `!E`, variadics or
  generics). Duplicate exports, an export that an `extern` also declares,
  `dyn_` symbols, `main`/`_start` and symbols containing `.` (Dyn's own
  function names) are errors. `export` is a declaration keyword like
  `extern`; prefix exported symbols in libraries (`dcf_parse`).
- Release builds inline calls in a `for condition { ... }` loop's condition
  like calls in any statement: a small function the condition calls, such as
  an MMIO read in a poll loop, is expanded on every iteration instead of
  staying a call. `continue` still evaluates the condition next. No source
  change.
- `#volatile_load(T, address)` and `#volatile_store(T, address, value)` perform
  exactly one access of an integer width (1, 2, 4 or 8 bytes) that no
  optimization removes, merges, duplicates or reorders against other volatile
  accesses and calls. The 64-bit targets emit one instruction in place. The
  type comes first in both, so a literal store value is typed by it:
  `#volatile_store(u32, address, 1)`.
- `core/embedded/mmio` is plain Dyn on the volatile builtins, which release
  builds inline at every call: `mmio.load_u32` costs 2 instructions on x86_64 and 5 on riscv64, down from 18 and 30. On RISC-V it
  now adds the Linux `readl`/`writel` fences (`fence i,ir` after a load,
  `fence w,o` before a store). The runtime's `dyn_mmio_*` functions are gone.
- Readable symbols: a module's functions and globals are named by the path
  the program imports the module by, `heap.io.println`, `core.math.min`,
  `drivers.uart.init` for the project module `./drivers/uart`, instead of
  `dyn_m<hash>_println`; the main module keeps plain names; a generic
  instance appends its type arguments (`core.math.min.u32`,
  `heap.list.push.([]const u8)`). Stack traces, failed-check messages,
  debuggers and `nm` show these names. They depend on import paths only,
  never on directories, so the same program builds to the same symbols, and
  the same release object bytes, from any checkout or install location.
  Assembly calls a Dyn function by its name (`call "drivers.uart.init"`),
  and a function that a `--link` object references is kept and made global
  even when it is not `pub` and Dyn code never calls it.
- `--emit-object --no-link --output kernel.o` writes `kernel.o`, not
  `kernel.o.o`; an output name without `.o`/`.obj` still gets `.o`. An
  output that names a directory (by default the source directory's name)
  is reported before compiling instead of failing at "rename output".
- On every target (ELF, Mach-O and COFF), a mutable global with a
  constant initializer, such as `small: u64 = 0x1234` or a struct literal,
  starts in the data section (`.data`, `__DATA,__data`) with its value,
  instead of being zero until `main` runs initializer code. A boot loader
  that scans the image (Limine requests) now sees the values, and there is
  less start-up code.
- Bare-metal stack checks (RISC-V and Thumb) compare `sp` with the word
  `dyn_stack_limit` instead of a constant built into the compiler
  (`0x87F01000` on RISC-V, `0x20301000`/`0x20001000` on Thumb), so a stack
  can be anywhere and a kernel can move the limit on a context switch. The
  program defines the word weakly with the board's old default; a start
  file may define it. New `core/embedded/stack` (`bottom`, `set_bottom`,
  `Headroom`) on riscv64-none, riscv32-none and thumbv7em-none; using it on
  another target is a compile error. The check is two instructions shorter
  on RISC-V and two longer (a load and an add) on Thumb.
- Print templates take `{x}`: the next argument, an integer, in lowercase
  hexadecimal at its width with no prefix (`io.println("0x{x}", address)`;
  `-1` as `i8` is `ff`). A non-integer prints `{?}` and the print fails
  with `InvalidInput`, as a missing argument does. `fmt.write_hex` writes
  one value. `dyn vet` counts `{x}` with `{}`.
- `--no-float` builds code that never touches an FP or SIMD register, for
  kernels that keep the FPU off. A float value anywhere the program reaches
  is an error naming it; copies and zero fills use integer registers; no
  loop is vectorized; and `#target(float: none)` selects scalar versions of
  the x86_64 SSE routines. Only what `main`, `export fn` and initializers
  reach is kept, even with `--emit-object`.
- Docs: `projects/kernel-eval-v4` (beside the compiler checkout) is the
  evaluation kernels built with Dyn alone: the riscv64 kernel's `.incbin`
  file goes through `--link file.S` instead of clang, and a `kernel.ld`
  variant lays it out from a linker script. Its boards name no RAM size:
  the riscv64 kernel reads RAM and the UART from the devicetree and also
  builds as a Linux Image; the x86_64 one reserves no heap. The bare-metal
  guide points at it.
- Docs: the bare-metal guide has a "Writing a kernel" section: `export fn`
  entry points, boot data in `.data`, and the x86_64 guarantee that
  generated code never uses a red zone (now tested).
- (breaking) Atomics have one module, `core/sync/atomic`: `AtomicU32`/`AtomicU64`
  (`atomic_u32`/`atomic_u64` make one) with load, store, exchange,
  compare-exchange and fetch-add, each taking a required ordering, one of
  the constants `atomic.Relaxed`, `atomic.Acquire`, `atomic.Release`,
  `atomic.AcqRel` and `atomic.SeqCst`, and a `SpinLock`.
  It works on every target, bare metal and wasm included. `std/sync`'s
  atomics are gone: `sync.load_u32(&cell)` becomes
  `atomic.load_u32(&cell, atomic.SeqCst)` (SeqCst is what they
  did), and the compiler says so; `dyn fix` rewrites the types,
  constructors and operations, adding `use "core/sync/atomic"`. Each operation is `#asm` in the module's file for each
  architecture: x86_64 `mov`/`xchg`/`lock xadd`/`lock cmpxchg`, AArch64
  `ldar`/`stlr` and `ldxr`/`stxr` loops, RISC-V `amo*`, `lr`/`sc` and
  fences, Thumb `ldrex`/`strex` with `dmb`. A `case` on the ordering folds
  once a release build inlines the call, so the instructions are the
  ordering's; a debug build tests it at run time. A SeqCst load on x86_64 is
  one `mov`; a Relaxed RISC-V add is one `amoadd`. 64-bit cells on RISC-V32
  and Thumb, which have no 64-bit atomic instructions, use the module's own
  functions that mask interrupts around a two-word access; wasm is plain
  loads and stores. The operations are ordinary functions: their address
  can be taken.
  New `core/embedded/pages`: a page pool over one region (`pool`, `take`,
  `give`, `available`, `zero_page`).
- `#typeof` on an `any` now also finds the element type of a boxed slice or
  pointer field. A reflective reader filling a `[]Route` field can reach
  `Route`'s `TypeInfo`; before, it got an empty `Invalid` one.
- Fix: on `riscv32-none` the 64-bit atomics (`core/sync/atomic` `_u64`
  operations, which RV32 cannot do in one instruction) were not atomic
  against interrupt handlers. They now clear `mstatus.MIE` for the access
  and restore it, as the Thumb ones mask `PRIMASK`. Still one core only. `tests/rv32-atomic-irq.py` checks it with a
  timer interrupt updating the same cell.
- Fix: `--no-float` debug builds for riscv64 still stored `fa0`-`fa7` in
  every tree-emitted prologue (module initialization, for one), which traps
  with the FPU off. `tests/no-float.py` missed it because `llvm-objdump`
  prints those instructions as `<unknown>` without the extension list; it
  now names the extensions and rejects unknown instructions.
- `dyn build --board FILE.dcf`: a board file (DCF, checked against the
  shipped `boards/board.schema.dcf`, errors at `file:line:column` with the
  key path) gives a bare-metal image's target, memory regions, image
  address, stack (`check = "global"` or `"off"`), arena heap and output
  sections for named globals (`globals = ["requests_start",
  "./mm.root_table"]`, kept even when unused). The built-in linker lays the
  image out from it and defines `__dyn_stack_top`, `__dyn_heap_start`,
  `__dyn_region_<name>_start` and the rest, so no linker script is needed;
  `--linker-script FILE` links with `ld.lld -T` instead. Without `--board`
  each target uses its built-in board, the same text as `boards/qemu-virt-
  riscv64.dcf`, `qemu-virt-riscv32.dcf` or `qemu-mps2-an500.dcf`: the same
  layout as before, now with a size check that the image fits below the
  stack. The start runtimes read the stack and arena bounds from those
  symbols. `#target(privilege: ...)` is new (`user`, `machine`,
  `supervisor`). The DCF C SDK is vendored in `vendor/dcf`.
- `runtime = "none"` (or `--runtime none`): no Dyn start code; the image
  starts at the board's `entry`, assembly or an `export fn` (which then
  initializes the globals itself, so `main` is optional), and the console,
  exit and panic go through `export fn`s named `dyn_hook_console_write`,
  `dyn_hook_exit` and `dyn_hook_panic`, each with a weak default.
  `privilege = "supervisor"` selects a riscv64 runtime on `sstatus`/`stvec`
  for kernels under OpenSBI (`boards/qemu-virt-riscv64-sbi.dcf`, entered at
  `0x80200000`). The RISC-V start runtimes keep the boot hart id and
  devicetree address in `dyn_boot_hart` and `dyn_boot_dtb`.
- New `core/arch/riscv64` and `core/arch/x86_64`: CPU instructions as
  functions of one `#asm` block each, which release builds inline to the
  instruction: riscv64 CSR read/write/set/clear/swap for the supervisor and
  machine CSRs, `rdtime`, `sfence.vma`, `fence`, `fence.i`, `wfi`,
  `ebreak`, `ecall`; x86_64 port I/O, control registers, MSRs,
  `lgdt`/`lidt`/`ltr`, `cli`/`sti`/`hlt`, `invlpg`, `rdtsc`, `cpuid`,
  `pause`, `swapgs`; and `switch_stack` on both.
- New target `x86_64-none`: ring 0 with no operating system, no FP or SIMD
  registers (`float = "none"`), always with a board (`runtime = "none"`).
  Its runtime has the hooks and panic machinery with no `syscall` and no
  SSE; prologues check the stack against `dyn_stack_limit` (four
  instructions), and `core/embedded/stack` covers it. `boards/limine-x86_64.dcf`
  is an example board for a Limine kernel; `tests/limine` boots one with no
  assembly and no linker script. Board sections take `position = "before"`
  to precede the image (Limine reads requests only there). An `export fn`
  entry starts on the loader's stack, so the stack limit word then starts at
  0 until the program sets it. `fmod`/`fmodf` moved to a float-only file of
  the runtime support.
- Trap entry in `core/arch`, as asm-only functions: riscv64 `arch.trap_entry()` saves
  every integer register in an `arch.TrapFrame` and calls `export fn ...
  "dyn_hook_trap"(frame)`, restoring the frame and returning with
  `sret`/`mret` (`sscratch` holds the kernel stack while U-mode runs;
  `arch.trap_return(frame)` enters a user task); `arch.hart_entry()` starts
  a second hart in `"dyn_hook_hart_start"(hart)`; x86_64
  `arch.isr_table[vector]` stubs save an `arch.InterruptFrame` and call
  `"dyn_hook_interrupt"(frame)`, returning with `iretq`. The stubs call the
  program's hook through an `extern fn`, which a runtime hook's `export fn`
  may share. New
  `core/arch/riscv64/sbi`: timer, legacy and debug console, HSM
  (`hart_start`, `hart_stop`, `hart_status`), system reset, probing, with
  `SbiErr` failures. `core/embedded/timer` gains `supervisor_now`,
  `supervisor_deadline` and `supervisor_disarm` (time CSR and SBI timer)
  for S-mode kernels.
- Using a module whose files are all for other targets reports, once, the
  module, the targets it serves and the build's target: `core/arch/x86_64
  is for x86_64-none; this build targets riscv64-none` (it was "module ...
  has no source file for target ..."). `dyn docs` prints a `Targets:` line
  (`"targets"` in `--json`) for such modules and the editor hover on one of
  their members shows them. Fix: when the import was checked in the
  parallel pass, this error was not printed at all and the build failed
  silently.
- The compiler has a built-in assembler: a text parser over an instruction
  table for x86_64 (Intel syntax), AArch64, RV64, RV32 and Thumb-2 on the
  backends' encoders. Each entry records its operand forms, what it reads
  and writes (operands and fixed registers, such as `cpuid` writing
  eax-edx), operand widths, its memory effect and whether it ends control
  flow; GNU local labels (`1:`, `1b`, `1f`) work. It covers the integer
  instructions the backends emit, the SSE2 scalar subset, atomics, fences,
  exclusive/acquire-release accesses and the privileged instructions
  kernels need (CSRs, `sret`/`mret`, `sfence.vma`, port I/O, control
  registers, MSRs, `lgdt`/`lidt`, `iretq`, `mrs`/`msr`, `cpsid`). An
  unknown instruction, or one of another architecture (`mov rax, rbx` for
  riscv64), is an error naming it. `tests/assembler.py` checks every table
  entry against llvm-mc byte for byte, and that each encoding disassembles
  and assembles back to itself. `--emit-asm` now prints these instructions
  (x86_64 in `.intel_syntax noprefix`) instead of `.byte` lines wherever
  the table decodes them exactly.
- The compiler no longer knows `core/sync/atomic`, `core/arch` or the mmio
  fences by name: they are `#asm` in the library, and the in-place lowering
  of `dyn_atomic_*`, `dyn_io_fence_*` and `dyn_insn_*` externs is gone, with
  the runtime's 64-bit atomic routines (RISC-V32, Thumb), the riscv64 trap
  entry, trap return and hart entry, and the x86_64 interrupt stubs. What
  made that cost nothing: a `case` on an integer runs only the matching arm
  in both code generators when its subject is a constant after inlining,
  including a field of a constant struct (`atomic.Acquire.kind`); the
  inliner sizes such a `case` by its largest arm; and `#asm` chooses its
  operand registers after the function is simplified, so a value stays in
  the register it is in. Release builds of the atomics probes
  (`tests/atomics.py`) are 6 to 13 instructions per operation on x86_64
  (20 to 27 before), 7 to 17 on AArch64 (27 to 35) and 12 to 31 on riscv64
  (38 to 48), counting prologue and epilogue.
- `#asm("text {}", operands...)` and `#asm({ "line" "line" }, operands...)`
  run instructions in place on x86_64 (Intel syntax), AArch64, RISC-V and
  Thumb, in debug and release, in both code generators. Each `{}` takes the
  next operand; the instruction table supplies which operands are read or
  written, required registers (`in al, dx`), clobbers (`cpuid`), widths and
  memory effects, and the compiler chooses the remaining registers. Outputs
  are variables or fields; constants become immediates; function names work
  with `call {}`. Every `#asm` is volatile and ordered against other `#asm`,
  volatile accesses and calls, and is a memory barrier only when some
  instruction touches memory or is a system instruction (CSRs, interrupt
  masking, control registers, port I/O, fences, traps). Functions with `#asm` inline normally:
  a wrapper around `csrr` is one instruction where it is called. A function
  whose body is only `#asm` has no prologue, frame or stack check (trap and
  boot stubs). Its text may read its parameters from their argument
  registers; it is never inlined when it does (names a register), ends
  control flow, has a result or moves the stack pointer. Errors name an unknown instruction, one of another architecture,
  width mismatches (`amoadd.w needs a 32-bit value; old is u64`), operand
  count mismatches, non-place outputs, stack pointer changes and jumps out
  of the block. Not available on WebAssembly.

### Pre-freeze cleanup

This reopens the 2026-11-13 language freeze once, by explicit decision, so the
language and std freeze with one spelling for each thing.

- `dyn fix` has three new kinds of row: renamed struct fields and enum
  variants, and calls whose shape changed, which it rewrites from a template
  (`math.wrapping_add(a, b)` becomes `#wrapping(a + b)`). It also deletes a
  `try` or `catch` on a call that can no longer fail, migrates `*_test.dyn`
  files and a moved type in a struct literal (`net.Address{}`), and puts a
  new `use` after a file's leading `#target` line.
- `dyn fix` writes `Enum.Variant` as `.Variant` wherever exactly that enum is
  expected (rule 5), and `_ = f()` of a call that returns nothing as `f()`,
  so code keeps one spelling. Both spellings still compile.
- (breaking) The `str` alias is removed: text is written `[]const u8`. `str`
  stays a reserved word, and each use is an error whose fix `dyn fix`
  applies. Hovers in the language server show `[]const u8` too.
- (breaking) `pub fn main` is an error: `main` is the entry, never an
  export. `dyn fix` deletes the `pub`.
- (breaking) A `use` imports one module. `use io "heap/io", "heap/mem"` is an
  error, and `dyn fix` puts each import on its own line.
- (breaking) `#sqrt`, `#floor`, `#ceil`, `#trunc` and `#round` take `f32` or
  `f64` and return the same type, like `#fma`, so `f32` code needs no casts.
  They used to take only `f64`: an `f32` argument widened and the result was
  `f64`. An integer argument is now an error at the call (it used to widen to
  `f64`); write `#cast(f64, n)`. `f32` uses the software routine on every
  target for now.
- (breaking) `TypeInfo`, the reflection ABI, is frozen in its final shape. It
  gains `signed` (so a reflective decoder no longer guesses from the name,
  which broke on `distinct type Meters = i32`) and `underlying_id` for a
  `distinct` type. `member_count` and `parameter_count` are gone (use
  `fields.len`, `variants.len` and `arguments.len`), and `result_id` is gone:
  a function's result is its `element_id`. `TypeKind` gains `Rawptr` and
  `Any`, which used to report `Invalid`, so an exhaustive `case` on a kind
  needs two more arms.
- (breaking) The ten vector names `u8x16`, `i8x16`, `u16x8`, `i16x8`,
  `u32x4`, `i32x4`, `u64x2`, `i64x2`, `f32x4` and `f64x2` are reserved for
  future 128-bit vector types and cannot be names, so adding the types later
  breaks nothing. No program in the repository used them. `core/simd` stays
  the portable vector library.
- `union` is documented once, as a reserved word that declares nothing. The
  pointer-free `union` approved on 2026-11-03 was cut before it shipped.
- (breaking) One `copy` and `move`: `core/slice`'s, which now panic when the
  destination is shorter than the source instead of copying a prefix (copy a
  prefix with `slice.copy(destination, source[..n])`). `mem.copy`,
  `mem.move` and `mem.swap` moved to `core/slice` with the same arguments, and
  `dyn fix` rewrites them; `mem.clear` is removed (use `#init(pointer)`, which
  `dyn fix` writes, or `slice.zero(items)`). `core/slice`'s parameters are named `destination` and
  `source`.
- (breaking) `core/math` has one spelling per float function: the generic
  `math.sin(x)` and the rest. The `f64` twins (`sqrt64`, `floor64`, …,
  `atan2_64`, `pow64`) are private; `dyn fix` rewrites `math.floor64(x)` to
  `math.floor(x)`. The float functions take `f32` or `f64` only: an integer
  argument, which used to widen, is an error at the call.
- (breaking) `math.wrapping_add`, `wrapping_sub` and `wrapping_mul` are
  removed: `#wrapping(a + b)` says the same. `math.max_value<T>()` and
  `min_value<T>()` are removed: `#max(T)` and `#min(T)` are constants that
  also work in array lengths. `dyn fix` rewrites each call, keeping an
  operand that is an operation in parentheses. `math.is_signed` stays.
- (breaking) Constants are PascalCase, as style.md says: `math.Pi`, `Tau`,
  `E`, `Ln2`, `Ln10`, `Sqrt2`, `Epsilon64`, `Epsilon32`, `edit.ContextLimit`
  and `ui.DefaultStyle`. `math.Pi` and the other irrational constants are
  untyped, like a float literal, so `x: f32 = math.Pi` needs no cast.
- (breaking) One nil-stub vocabulary. The stub is `Nil` in each module
  (`json.Nil`, `toml.Nil`, `xml.Nil`, `mdesk.Nil`, was `nil_value` or
  `nil_node`), the predicate is `is_missing` (`xml.is_nil` and `mdesk.is_nil`
  are renamed), and the zero kind is `Missing` everywhere (`mdesk.Kind.Nil` is
  `Missing`). `mdesk.empty()` is removed: write `&mdesk.Nil`. `dyn fix` does
  all of it.
- (breaking) `heap/encoding/json/read`, the experimental compact read-only
  JSON DOM, is removed so the freeze does not freeze an experiment; use
  `heap/encoding/json`. `json.array_get` is removed (`json.at`, which `dyn fix`
  writes), and `json.array_length` and `json.length` become `json.count`,
  which counts an array's elements or an object's members and is 0 for any
  other value: a string's byte length is `value.text.len`. `dyn fix` renames
  `array_length`; each `length` call needs a look.
- (breaking) `core/parse` has one failure model. `parse.value<T>(text)` and
  `parse.value_base<T>(text, base)` return `T!parse.ParseErr` for any integer
  type, `f32`, `f64` and `bool`: `Invalid(offset)` at the first bad byte,
  `TooLarge(offset)` when the digits are fine but the value does not fit.
  `parse.parse`, `parse_base` and `valid` (zero on bad input, then check) and
  `u64_decimal` / `i64_decimal` are removed. `dyn fix` rewrites
  `parse.u64_decimal(t)` to `parse.value<u64>(t)` and `parse.parse<T>(t)` to
  `(parse.value<T>(t) catch 0)`; a `valid` check is rewritten by hand.
- (breaking) Every codec has one shape: `compress(arena, source, level)`,
  `compress_to(destination, source, level, ...)`, `compress_bound(size)`,
  `decompress(arena, source)`, `decoder` and `decoder_reader`, and `resume`
  for incremental input. Corrupt input fails with `parse.ParseErr` and levels
  are `i32` in every codec. In `heap/compress/deflate`: `deflate` is
  `compress_to`, `deflate_bound` is `compress_bound`, `inflate` is
  `decompress`, and `compress(arena, ...)` is new; the step struct `Result` is
  `Progress { written, consumed, ended, full }` (`done` was `ended`), and
  `resume` returns `Progress!parse.ParseErr` instead of a raw `error: isize`
  on the state, which now has `failed` and `full`. gzip lives in
  `heap/compress/gzip` only: `deflate.gunzip` is `gzip.decompress`,
  `deflate.resume_gzip` and `GzipState` are `gzip.resume` and `gzip.State`,
  `gzip.write` is `gzip.compress_to`, and the `gzip.Result`, `Decoder`,
  `Inflated` and `Encoder` aliases are gone (name the `deflate` types). The
  RFC 1952 header parser, `deflate.GzipHeader` and `gzip_header_step`, is
  public because both modules use it. `dyn fix` applies the renames and moves.
- (breaking) `std/compress/zstd` moved into `vendor/zstd`, so std no longer
  depends on a vendor package for compression (`std/net/tls` stays the one
  std-to-vendor edge). The binding's caller-buffer `compress` and
  `decompress` are `compress_to` and `decompress_to` and return the bytes
  written; `decompress` and `decompress_to` fail with `parse.ParseErr`.
  `vendor/lz4`'s are `compress_to` and `decompress_to` the same way. `dyn fix`
  rewrites the `use` path; calls on the old caller-buffer forms are fixed by
  hand.
- (breaking) The web API is data first. A route table is a module-level
  array, `routes: [N]http.Route<App> = [http.get("/", index), ...]` (with
  `http.post`, `put`, `patch`, `delete` and `route` for any other method), and
  `http.router(routes[..], app)` checks it once: a bad pattern sets
  `router.failed`, `failure` and `failed_route` instead of failing one `add`
  at a time. `http.dispatch(&router, response, request)` runs it, and
  `evented.serve_router(arena, workers, address, config, &router)` serves it,
  refusing a bad table before it listens. `evented.serve`, `start` and
  `start_shared` take a typed `handler` and its `state: *T` instead of an
  `http.Handler` and a `rawptr`; `evented.state<T>(request)` gives the state to
  an untyped hook such as a `large_bodies` handler. `http.form_value` and
  `query_value` are `http.form` and `http.query` (`dyn fix` renames them), and
  `http.form_or` and `query_or` take a fallback for a missing value while a
  malformed one still fails. Removed: `http.Typed`, `Binding`, `bind`,
  `bind_routes`, `typed_routes`, `TypedRoute` (`Route`), `Routes` (`Router`),
  `add`, `serve_routes` (`dispatch`), `query_has` (`query_or`), and the
  public `form_field` and `match_path`.
- (breaking) One convention per name pattern; `dyn fix` renames every one.
  Lifecycle verbs: `fiber.create`/`create_isolated`/`destroy` are
  `alloc`/`alloc_isolated`/`release`, `heap.free`/`free_array` are
  `release`/`release_array`, the TLS `*_create` functions are `*_alloc` and
  `peer_certificate_owned` is `peer_certificate_alloc`, and `http.make_asset`
  is `push_asset`. Counts: `ring.length` is `ring.count`, `sync.channel_len`
  is `channel_count`, the `encoded_size` of cbor, msgpack and protobuf is
  `encoded_len`, `binary.uleb128_size` is `uleb128_len` and
  `hpack.huffman_length` is `huffman_len`. Iterator steps are `next_<thing>`:
  `bytes.next_split`, `path.next_component`, `fs.next_entry`,
  `json.next_token`. Errors: `sync.ChanErr` is `ChannelErr`, and
  `sync.recv`/`try_recv` are `receive`/`try_receive`. Verb first, type last:
  `fmt.u64_decimal`, `i64_decimal`, `f64_decimal`, `u64_base` and
  `f64_shortest` are `fmt.format_u64`, `format_i64`, `format_f64`,
  `format_u64_base` and `format_f64_shortest`.
- (breaking) Cleanup cannot fail, so it works in a `defer`: `sqlite.close`
  (now `sqlite3_close_v2`, which waits for the last statement) and
  `dynlib.close` return nothing. `dyn fix` deletes the `try` or `catch`.
- (breaking) `json.add` and `json.add_member` panic on a program bug (a
  child that already has a parent, a cycle, too much depth, a parent that is
  not a container) and return nothing; `dyn fix` drops a `_ = `, and an `if
  !json.add(...)` check is deleted by hand.
- (breaking) `core/reflect`'s `Kind` and `category` are removed: read
  `#typeof(value).kind`, the builtin `TypeKind`.
- (breaking) Hashes live in `core/hash`, named by algorithm, seed first:
  `hash.hash64` is `fnv1a64`, `wyhash(source, seed)` is `wyhash(seed,
  source)` (swap the arguments by hand), and SipHash-1-3, `hash_bytes(seed,
  key)` in `heap/container/hash`, is `core/hash`'s `siphash13(seed, source)`.
  The intrusive chained table `heap/container/hash` is `heap/container/chain`,
  so `use "core/hash"` and the table no longer both bind `hash`.
  `map.text_equal` is `bytes.equal`. `dyn fix` rewrites the paths and names
  where the names are free.
- (breaking) `bufio.read_until(&reader, destination, delimiter)` follows the
  iterator rule like `read_line`: it returns the record as `[]u8!io.IoErr`,
  sets `reader.ended` at the end of the input, and fails with `Capacity` when
  destination fills (the next call continues the record). `ReadStatus` and
  `ReadResult` are removed.
- (breaking) Public durations are `i64` nanoseconds, written
  `50 * time.Millisecond`: `socket.poll`, `socket.wait`,
  `socket.receive_timeout`, `socket.send_timeout`, `event.wait`,
  `http.limiter`'s period (and `http.allow_at`'s time), `session.start`'s
  length, `dns.resolve_ipv4` and `resolve_ipv6`, `pty.readable`, and
  `process.CaptureOptions.timeout` (was `timeout_milliseconds`) all took
  milliseconds or seconds. The evented `Config` fields are
  `idle_timeout`, `write_timeout` and `evict_idle_after` (were
  `idle_timeout_milliseconds`, `write_timeout_milliseconds` and
  `evict_idle_milliseconds`). `time.monotonic()` reads the monotonic clock
  in nanoseconds (was `monotonic_milliseconds`), and
  `time.deadline_remaining_milliseconds` is removed: write
  `socket.poll_milliseconds(time.deadline_remaining(&deadline))`. The OS
  layer converts, rounding up; `socket.poll_milliseconds` is the one
  conversion, for code that calls a poll-style API itself. The compiler
  cannot tell a millisecond count from a nanosecond one: review each call.
- (breaking) A non-blocking `try_*` call reports "not now" as a value, never
  as a failure. `sync.ChannelErr` keeps only `Closed`; `sync.try_send(c,
  value)` returns `bool!ChannelErr` (false when full), and
  `sync.try_receive(c, &value)` returns `bool!ChannelErr` (false when empty)
  and writes the value into its second argument. By hand.
- (breaking) Every builder's `finish` returns bare `T!`, like `fmt.finish`
  and `html.finish`: `json.finish` is `[]const u8!` (it was
  `[]const u8!io.IoErr` with `Capacity` and `InvalidInput`), so a handler
  returning `!io.IoErr` writes `json.finish(&out) catch { fail .Capacity }`.
  `poly1305.finish` returns `[16]u8` and panics on a state that is not keyed,
  which is a bug. By hand.
- (breaking) `ended` is the one end-of-input flag. `http.ChunkStep.done` is
  `ended`; `csv.Scanner.finished` and `StreamScanner.finished`, which said
  the last field was returned, are `final_returned`; `http.Parts.done` is
  `closing_seen`. `dyn fix` renames them. `WebSocketFrame.complete` (one
  frame is whole) and the `der.finished()` and scanner `finished()`
  predicates (no input left) stay.
- (breaking) A sticky failure is always `failed: bool` plus `failure: E`.
  The `error` field of `cbor.Reader`, `msgpack.Reader`, `protobuf.Reader` and
  `watch.Watcher` is `failure` (`dyn fix`). `ini.Scanner`, `der.Cursor` and
  `unicode.Graphemes` keep their failure as `failure: parse.ParseErr`, whose
  payload holds the offset: `error_offset`, `error_line` and `too_large` are
  removed. After an INI failure `scanner.line` is the malformed line
  (`dyn fix` writes `error_line` as `line`); read the offset with
  `parse.offset(state.failure)`.
- (breaking) Status enums no longer carry failures. `http.frame_request`,
  `frame_request_decoding` and `frame_request_head` return
  `FrameResult!parse.ParseErr`: `FrameStatus` is `{Incomplete, Ready}`, a
  malformed request fails with `Invalid` at its offset (`FrameResult.offset`
  is gone), and one that can never fit with `TooLarge`. An evented
  `Transport`'s `handshake`, `read` and `write` return
  `TransportIo!io.IoErr` (`TransportStatus` loses `Failed`), and the
  experimental `Quic` hooks return `QuicIo!io.IoErr` (`QuicStatus` loses
  `Failed`). By hand: a `catch` where code tested `.Invalid`, `.Capacity` or
  `.Failed`.
- (breaking) Core decoders fail instead of returning `valid: bool`:
  `binary.uleb128_decode` returns `Decode!` (`Decode` is `{value,
  consumed}`; bare `!` because `core/parse` builds on it),
  `hpack.read_integer` and `read_string` return `Integer!parse.ParseErr` and
  `Text!parse.ParseErr`, `hpack.huffman_decode` returns the bytes written as
  `usize!parse.ParseErr` (`Decoded` is gone), `qpack.decode_prefix` returns
  the bytes it took as `usize!parse.ParseErr` (`Prefix` is gone),
  `font.table` returns `Table!parse.ParseErr` (a missing table is empty with
  offset 0; `ok` is gone), and `regex.Program` loses `valid` and `error`,
  since `compile` already fails. `utf8.decode` and `utf16.decode` keep
  `valid`: invalid text decodes to U+FFFD. Each call needs a `catch` or
  `try` by hand.
- std imports its own modules under their own names, so `dyn docs` and the
  std index print `io.IoErr`, `mem.Arena` and `bytes`, never `stream.IoErr`,
  `memory.Arena` or `byte_ops`. Nothing changes for callers.
- (breaking) The ASCII case helpers say what they take: `bytes.ascii_lower(byte)
  u8` and `ascii_upper(byte) u8` (were `ascii_to_lower` and
  `ascii_to_upper`, which `dyn fix` renames), and
  `bytes.ascii_lower_in_place(text)` lowers a slice (was `ascii_lower(text)`,
  renamed by hand because the old name now takes a byte).
- (breaking) `x509.Reason` is `x509.CertErr`, an error with no `None`
  variant. `x509.validate` returns `Validation!CertErr`: a trusted chain
  gives `Validation{ anchor }`, and a rejected one fails with the reason, so
  `valid`, `reason` and `index` are gone. `dyn fix` renames the enum; a check
  of `result.valid` or `result.reason` becomes a `catch` by hand.
- (breaking) A constructor that fills caller storage is `init(&value, ...)`
  everywhere, and `init` never returns the value: `ring.init(&ring,
  backing)` (was `ring := ring.init(backing)`), `blake2b.init(&state,
  length, key)` and `poly1305.init(&state, key) !`. `heap/container/map` has
  two inits instead of four: `init(&m, arena)` and `init_with(&m, arena,
  seed, hash_key, equal_key)`. `map.default_hash` and `default_equal` are
  public for a seeded map with the usual hashing, and `map.DefaultSeed` is
  the seed `init` uses. `dyn fix` rewrites `init_seeded` and
  `init_seeded_with`; the old four-argument `init_with` gains
  `map.DefaultSeed` by hand, and so do the ring, blake2b and poly1305 calls.
- (breaking) `core/crypto/sha2` is split into `core/crypto/sha256` and
  `core/crypto/sha512`, each with `State`, `init(&state)`, `update`, `finish`
  and `sum`, like `blake2b`: `sha2.Sha256` is `sha256.State`, `sum256` is
  `sha256.sum`, `compress256` is `sha256.compress`, and `Sha512`,
  `init512`, `update512`, `finish512` and `sum512` are `sha512.State`,
  `init`, `update`, `finish` and `sum`. `dyn fix` rewrites each use and
  import, except in a file that already declares `sha256` (such as `hmac`,
  whose `hmac.sha256` keeps its name).
- (breaking) Smaller overlaps: `heap/html/template` is removed, since it only
  re-exported `heap/text/template`'s `Template`, `Field` and `parse`; its
  `render` is `template.render_html`, and `dyn fix` rewrites the uses.
  `evented.respond_compressed` is `respond_gzip`, so it no longer shares a
  name with `http.respond_compressed`, which takes the encoder and level
  (`dyn fix`). std.md says why `std/profile` and `core/observe`, and
  `std/thread` and `std/thread/posix`, both exist.
- (breaking) Socket descriptors live in `std/net/socket`, and `std/net` keeps
  the stream `Listener` and `Connection`, so `net.connect_unix` (a descriptor
  call) and `net.unix_connect` (a typed one) no longer sit side by side.
  `socket.open` (was `net.socket`), `bind*`, `connect*`, `listen`, `accept*`,
  `send*`, `receive*`, the `try_*` forms, `shutdown`, `poll`, `wait`, the
  options, multicast, `pending_error` (was `socket_error`), the constants and
  the address types and constructors (`socket.ipv4`, `ipv6`, `unix`,
  `Address`, `Ip`, `address_ip`, `ip_text`) moved; the addresses went down
  with the descriptors because `std/net` builds on `std/net/socket` and
  imports cannot cycle. The typed calls are verb first: `net.listen_tcp_ipv4`,
  `listen_tcp_ipv4_shared`, `connect_tcp_ipv4`, the `ipv6` pair,
  `listen_unix` and `connect_unix` (were `tcp_listen_ipv4`, …, `unix_listen`
  and `unix_connect`). `net.ipv4_address` is removed (`socket.ipv4`). `dyn
  fix` applies every move and rename, adding `use "std/net/socket"`; a raw
  `net.connect_unix(descriptor, address)` becomes `socket.connect_unix` by
  hand, and so does a file whose local variable is named `socket`.
- (breaking) One fixed-storage byte writer, `fmt.Buffer`: sticky, it rolls
  back a write that does not fit and fails once at `fmt.finish`.
  `io.buffer_writer(&buffer)` passes one where an `io.Writer` is expected (a
  write that does not fit fails with `Capacity`); `io.BufferWriter` and its
  `buffer_writer_bytes`, `buffer_writer_reset` and `buffer_writer_adapter` are
  removed (`fmt.bytes`, `fmt.clear`, `io.buffer_writer`, which `dyn fix`
  writes), and `io.buffer_writer(storage)` becomes `fmt.buffer(storage)` by
  hand. `heap/bytes/builder` only grows in an arena: `append_grow` is
  `append(arena, &b, bytes)`, the fixed `append(&b, bytes) !` is removed, and
  `from_buffer(storage)` is `builder.Builder{ storage: storage }` (`dyn fix`
  for both renames).
- (breaking) `#step` is removed: nothing outside its own tests used it. Write
  a condition loop, `i := first` then `for i < last { ...; i += step }`.
- The parser recognizes the expression builtins from the same table,
  `src/builtins.inc`, that the language server reads (`#step` and
  `#syscall` are gone from it), and the language server's snippets indent
  with two spaces instead of a tab.
- Fix: `#init(p)` in a program of 2048 or more functions, where bodies are
  checked in parallel, failed with "failed to lower typed Dyn IR" for a
  struct without field defaults, and made the native backend reject the
  function for any other type.
- Tests: `tests/arena-sparse` prints "sparse" instead of a resident size
  that moved with the binary's layout.

## 0.1.0-preview.50

- (breaking) `io.IoErr` has a new variant, `Library(code)`, for a native
  library's own failure code. Vendor wrappers (SQLite, curl, Lua, PCRE2,
  OpenSSL, SDL, FreeType, HarfBuzz, ENet, miniaudio and the rest) used to
  fail with `System(code)`, which printed their code as an operating-system
  error: a Lua runtime error printed "no such file or directory". They now
  fail with `Library(code)`, which prints as "library error"; the wrapper's
  `error_text(code)` explains the code. A `case` on `io.IoErr` that lists
  every variant needs a `.Library(code)` arm (or `_`). `System` stays for
  operating-system codes.
- `vendor/lua`: `error_text(code)` names Lua's status, and
  `error_message(state)` borrows the message Lua left on the stack after a
  failed `execute`.
- `vendor/sdl3`: `record_error` copies SDL's message when a call fails, so
  `last_error` still returns it after later SDL calls, `quit` included.
- A call with the wrong number of arguments reports only the count. It no
  longer pairs arguments with the wrong parameters, so the misleading
  mismatches and fixes are gone (`http.text(status, response, 200, "x")`
  used to suggest `response.status`).
- A bare block on the line after a line ending in a name (`count := first`,
  then `{`) is a block, not a struct literal: a struct literal's `{` is on
  the line its type ends on.
- Docs: `mem.push<T>(arena)` and `mem.push_array<T>(arena, n)` everywhere,
  and the preview 32 generics guide restored and marked historical.

## 0.1.0-preview.49

Breaking: core and heap modules leave `std/`
([docs/migrations/0.1.0-preview.49.md](docs/migrations/0.1.0-preview.49.md)).
Run `dyn fix` on each source directory.

- (breaking) The first part of a library import path is now its layer:
  `use "core/bytes"`, `use "heap/fmt"`, `use "heap/io"`, `use "std/fs"`. The
  48 core modules moved to `core/...` and the 57 heap modules to `heap/...`;
  the 37 std modules keep their paths. Each module keeps its members and the
  name it binds. An old path is an error that names the new one, and
  `dyn fix` rewrites it.
- (breaking) A group follows its members' layers, so it can span roots:
  `core/bytes` and `heap/bytes/builder`, `core/image` and `heap/image/png`,
  `core/net/http/hpack` under the std-layer `std/net/http`, and
  `std/crypto/random` beside `core/crypto/sha2`.
- (breaking) Installed SDKs keep the libraries in `share/dyn/core`,
  `share/dyn/heap`, `share/dyn/std` and `share/dyn/vendor`; std modules no
  longer sit directly in `share/dyn`.
- `std/layers.txt` is gone: `tests/std-layers.py` reads the layer from the
  path. The language server completes and auto-imports from all four roots.

## 0.1.0-preview.48

Breaking: the std layout cleanup ([docs/migrations/0.1.0-preview.48.md](docs/migrations/0.1.0-preview.48.md)).
Run `dyn fix` on each source directory; the `(breaking)` sections below list
every old and new name. The first list is additive or internal.

- Fix: `std/image/png` `encode` wrote every image uncompressed. It now picks a
  filter per row, as libpng does, and compresses with `std/compress/deflate` at
  the default level: a 1280x800 UI screenshot goes from 4.1 MB to 13 KB, a
  1591x1080 photo from 5.2 MB to 1.9 MB. The deflate workspace (about 330 KiB)
  comes from the arena and is given back; an arena without room for it still
  gets the old stored PNG. New `png.encode_level` takes the level: 0 stores, 1
  is faster than the old stored writer, 9 is smallest.
- `std/compress/deflate` decodes through a 9-bit lookup table instead of
  scanning every code for every bit: 8x faster streaming gzip, 12x faster
  `gunzip`, and 15x faster PNG decoding of a real photo. CRC-32 for gzip and PNG
  uses `std/hash`'s table instead of a bit loop.
- `std/hash`: `adler32` and `adler32_update`.
- `std/image`: `Info`, `Image` and `pixel_bytes`, shared by the codecs.
  `png.Image`, `bmp.Image`, `gif.Image`, `jpeg.Image`, `pnm.Image` and
  `tga.Image` (and their `Info`) are now the same type, `image.Image`; the
  aliases themselves go in Media (breaking) below.
- `std/font`: `table` and `Table`, the SFNT table directory lookup that
  `std/font/system` now uses too.
- `std/ui`: `outline`, the one-pixel frame `std/ui/box` borders use. A box of
  zero width or height no longer draws border lines.
- Fix: `std/simd` integer `add` and `mul` wrap per lane under `--check-overflow`,
  as documented; they panicked on overflow before. The lane operations are
  now written once as generics, and every typed function keeps its name and
  its SSE2/NEON lowering at O3.
- `std/crypto/exchange`: `x25519` and `x25519_public` accept a destination
  that overlaps their inputs, including in place, as `std/crypto/x25519`
  always did; they rejected any overlap before.
- `std/crypto/kdf`: `hkdf_expand` hashes the key into its HMAC pads once
  (outputs of 64 bytes or more are 20 to 33% faster); its `scratch`
  parameter is gone (see Crypto below).
- `std/container/map`: `upsert` is about 20% faster on integer keys.
- OS randomness lives in `std/crypto/random` (`random.fill`).
  `std/embedded/mmio` (formerly `std/mmio`)
  functions are `pub extern` declarations of the same names and signatures.
- New: `std/os/unix`, the one POSIX fork and exec behind `std/os/linux`
  `spawn`, `std/process` and `std/process/pty` on Linux and macOS, with `wait`,
  the wait-status readers, `send_signal`, `close_descriptor` and
  `duplicate_above`; `std/os/linux`'s own copies are gone (see Os below).
  Prefer `std/process`.
- New: `utf16.from_utf8(destination, source)` (NUL-terminated, for Windows
  wide strings) and `utf16.to_utf8(destination, source)`; both return 0 on
  failure. `std/fs`, `std/fs/watch`, `std/process`, `std/process/pty` and
  `std/time/zone` use them on Windows.
- New: `process.check_spawn(arena, path, arguments, environment, directory)`,
  the input check `process.spawn` and `pty.spawn` share, and on Windows
  `process.windows_environment_block(arena, environment)`, the sorted block
  `spawn` passes to `CreateProcessW`.
- New: `environment_get` in `std/os/macos` and `std/os/windows`, matching
  `std/os/linux`'s; `os/macos` `errno` and `process_id`; `os/windows`
  `StartupInformation`, `ProcessInformation`, `job_kill_on_close` and the
  process, pipe and Job Object imports `std/process`, `std/process/pty` and
  `std/terminal` share; `os/linux` `block_quit_signals`, `restore_signals`,
  `stack_map` and `stack_unmap`; `os/wasi` `read_raw` and `write_raw`
  (which replace `std/os/wasi/raw`).
- `std/thread/posix` builds on macOS, where its threads are `std/thread`'s
  pthreads, so `posix.spawner()` users (`evented.serve` with C libraries) build
  there. `std/testing`'s temporary paths work on macOS too.
- `process.spawn` now rejects inputs in the arena's free space with
  InvalidInput, as `capture` and `pty.spawn` already did: spawn's own
  allocations would overwrite them.
- Fix: on Windows, `process.spawn` with an environment entry, path or
  directory that is not UTF-8 fails with InvalidInput instead of Capacity;
  `pty.spawn` likewise for the path and directory.
- Fix: `std/fs/watch` on Windows reported its failures through Linux error
  codes; it now fails with the portable kinds directly (same kinds as before).
- `std/fs/watch`'s event bits and `Event` are declared once for every
  platform; `std/fs`, `std/io`, `std/terminal`, `std/dynlib` and
  `std/time/zone` share their Linux and macOS code; the Windows runtime
  replaces 57 per-module import stubs with 21 shared `dyn_win_*` ones.
- `log.write` with a level below the logger's minimum returns about 6% sooner
  (ordinal comparison); mutexes and `process.spawn` measure the same as before.
- Fix: an HTTP/2 response whose head did not fit the 8 KiB staging buffer
  (a very large header, written field by field) was cut at the wrong offset
  and failed. It is now framed correctly.
- Fix: `std/net` sockets on macOS are close-on-exec, as on Linux, so they no
  longer leak into programs started with `std/process`.
- Faster: `http.load_directory` and `http.sort_assets` sort with `std/sort`
  (20000 files: 916 ms to 43 ms to load); `html/template` renders through
  `std/html`'s escaper (half the time, a tenth of the writes); response heads
  are written with `fmt.Buffer` (`http.respond` about 5% faster).
- New helpers: `hpack.read_integer`, `read_string`, `write_integer` and
  `write_string` take the prefix width, for QPACK too;
  `websocket.write_frame_head` writes a frame's head alone;
  `url.percent_decode_to` decodes into caller storage, with `plus_as_space`
  for forms; `html.write_escaped_to` escapes into an `io.Writer`.
- `net.EventReadable`, `EventWritable`, `EventError` and `EventHangup` are
  defined as the matching `Poll*` bits; their values are unchanged.
- `std/bytes` is the home of the allocation-free text helpers: `trim`, `trim_left`, `trim_right`,
  `strip_prefix`, `strip_suffix`, `ascii_is_digit`, `ascii_is_alpha`, `ascii_is_whitespace`,
  `ascii_to_lower` and `ascii_to_upper` move here from `std/strings` (see Text, breaking), with new
  `ascii_lower` (in place) and `equal_ascii_fold`. `equal` and `compare` skip equal bytes eight at a
  time, `find_last` runs a backward KMP for needles up to 256 bytes (linear, where it was a
  comparison at every offset), `find_last_byte` reads words, and `count_occurrences` is built on
  `find`.
- `std/parse` (core) now holds `parse<T>`, `valid<T>`, `parse_base<T>` and `digit_value`;
  `strings.parse`, `valid` and `parse_base` move there. `parse<f64>` takes Clinger's exact fast
  path for up to 15 significant digits and powers of ten up to 1e22 (about 130 times faster for
  typical decimals); longer inputs keep the exact big-integer path. `u64_decimal` and `i64_decimal`
  share the same digit scanner and keep their error offsets.
- `std/encoding/json`: `encode`, `encode_pretty`, `write_string` and `write` all write through
  `Writer`, so there is one serializer and one escaper. `encode` counts its output and pushes exactly
  that much instead of retrying with doubled blocks (about 25% faster; `write` 2.5 times faster).
  Output is unchanged except that `Writer` now writes `\b` and `\f` like the Value encoders did,
  instead of `\u0008` and `\u000c`. `Writer` gains `indent` (set it after `writer()` for pretty
  output) and `MaxDepth` is 256, matching the Value tree. `json.write` of a missing value now fails
  with `InvalidInput` instead of writing `[]`. New `kind`, `length` and `at` sit beside `is_*`,
  `array_length` and `array_get`.
- `std/encoding/json/scan` holds the lexer both JSON parsers share: `skip_space`, `literal`, `number`,
  `string_body`, `escapes_valid` and `unescape`. `json.valid` and the tokenizer are about 10% faster.
  `json/read` reports a malformed number after a `-` one byte later, as `json.parse` does.
- Hex, Base32 and Base64 export `encoded_len`, `decoded_len`, `encode_to` and `decode_to` for
  caller storage; `hex.encode_upper` is new. CBOR, MessagePack and protobuf export `encoded_size` and
  `encode_to`.
- `std/encoding/csv`: `stream_scanner` reads its input 512 bytes at a time instead of one (1.8
  times faster), and the new `buffered_scanner(input, storage)` with `next_buffered` reads a record
  at a time into caller storage and returns fields that borrow it (7.7 times faster than the old
  stream scanner).
- `std/text/scanner` gains `next_until`; `next_line`, `next_field` and `advance` find line breaks
  with `bytes.find_byte` and keep the column from the line start (2 to 3 times faster).
- `std/unicode/utf8` gains `valid_prefix` and `boundary`, which replaces `text/edit.boundary`.
- `std/io` prints text itself and everything else through `fmt.write_value`; `fmt.template_piece`
  is the one `{}` template parser behind `fmt.print` and `io.print`.
- `std/slice` gains `move` and `zero`; `mem.move` forwards to it (`mem.copy` and `mem.move` still
  panic on a short destination where the `slice` versions truncate).
- `std/semver` is now core: it no longer imports `std/io`.
- `use` of a std module that moved or was removed names its replacement
  instead of "not found in the selected Dyn SDK": `module 'std/errors' was
  removed: its contents live in std/io (io.IoErr) and std/parse
  (parse.ParseErr)`. Once a removed module is no longer named, `dyn fix`
  deletes its `use`. For a module that moved, `dyn fix` rewrites the path and
  keeps the old name as an alias when the new path ends differently
  (`use "std/unicode/text"` becomes `use text "std/unicode"`). `dyn docs`
  on an old path says the same. The tables
  are `src/removed_modules.inc` and `moved_apis` in `src/removed_api.inc`;
  see [stability](docs/guide/stability.md#moving-std-modules) for how the
  coming std moves are announced.
- A std member that moved to another module names its new home:
  `'strings.equal' moved to std/bytes: write bytes.equal`. `dyn fix`
  rewrites the call and adds `use "std/bytes"` when it takes the same
  arguments; `mem.append` and `mem.append_many` (now `array.push` and
  `array.push_all` in `std/container/array`) and `bytes.Builder` only hint.
- A fix can carry a second edit in the same file: `--diagnostics json` adds
  `"also": {replacement, offset, length, range}` to `fix`, text output
  appends `, and insert '...' at L:C`, and `dyn lsp` adds `also` to
  `data.fix` and applies both edits in one quick fix.

### Core (breaking)

`dyn fix` migrates the same-argument moves and renames below; the rest name
their replacement in the error. See
[std-48-core](docs/migrations/std-48-core.md).

- Removed `std/collections`; use `std/container/array`, `std/container/map`
  and `std/container/ring`. `col.Array`, `push`, `push_ref`, `push_all`,
  `get`, `pop`, `clear` → `array.*`; `col.Map`, `Entry`, `Walk`,
  `map_insert`, `map_get`, `map_upsert`, `map_remove`, `map_walk`,
  `map_next` → `map.Map`, `Entry`, `Walk`, `insert`, `get`, `upsert`,
  `remove`, `walk`, `next` (`it.entry` is now a pointer); `col.Ring`,
  `ring_pop` → `ring.Ring`, `ring.pop` (all `dyn fix`). By hand:
  `col.array<T>(arena)` → `items: array.Array<T>` and
  `array.init(&items, arena)`; `col.map`, `map_seeded`, `map_with`,
  `map_seeded_with` → `map.init`, `init_seeded`, `init_with`,
  `init_seeded_with` on a declared `map.Map<K, V>`; `col.ring<T>(arena, n)` →
  `ring.init(mem.push_array<T>(arena, n))`; `col.ring_push` (returned
  `false` when full) → `ring.push`, which fails; `col.map_contains(&m, k)` →
  `map.get(&m, k) != nil`.
- `std/container/ring`: `Ring` is generic, `Ring<T>` over caller storage of
  any element type; the byte ring is `Ring<u8>` and runs at the same speed.
  `init`, `length`, `push` and `pop` keep their names and arguments; a type
  written as `ring.Ring` becomes `ring.Ring<u8>` by hand.
- Removed `std/progress`, `std/debug` (`hexdump`, `poison`, `all_equal`),
  `std/container/bit_set` and the root `std/os` (its Linux-only `Name`,
  `PathSeparator`, `has_processes`, `has_memory_mapping`); nothing used
  them. `std/os/linux`, `macos`, `unix`, `windows` and `wasi` stay.
- Moved `std/cache` → `std/sync/cache` and `std/mmio` →
  `std/embedded/mmio` (`dyn fix` rewrites the `use`; the `dyn_mmio_*` runtime
  symbols are unchanged).
- `sort.stable_by(arena, values, less)` → `sort.stable_by(values, scratch,
  less)`: the caller passes scratch of at least `values.len` elements, and a
  shorter one panics. `std/sort` no longer imports `std/mem` and is now in
  the core layer. Same speed (100k records: 231 ms before, 234 ms after, for
  40 sorts).
- `std/testing`: `expect_equal_bytes`, `expect_equal_i64`, `expect_equal_u64`,
  `expect_equal_usize`, `expect_equal_isize`, `expect_equal_bool` →
  `expect_equal<T>` (`dyn fix`); text compares by content. With one mutable
  and one constant slice write `expect_equal<[]const u8>`. `testing.Random`,
  `random`, `random_next`, `random_below` are private; use `std/rand`
  (`rand.State`, `seeded`, `next_u64`, `below`), a different generator.
- `std/mem`: `mem.equal`, `mem.fill`, `mem.zero` → `slice.equal`,
  `slice.fill`, `slice.zero` in `std/slice`, and `mem.compare` →
  `bytes.compare` in `std/bytes` (all `dyn fix`). `mem.copy`, `mem.move`
  (which panic on a short destination), `mem.clear` and `mem.swap` stay.
- `slice.eql` → `slice.equal` (`dyn fix`), matching `bytes.equal`.
- Removed `reflect.same`, `is_number`, `is_aggregate`, `element_is` and
  `result_is`; compare `TypeInfo` ids or test `reflect.category(info)`.

### Crypto (breaking)

Each algorithm now lives in one module; the thin facades are gone. `dyn fix`
rewrites the moves that keep their arguments; the rest name the replacement.
See [the crypto migration](docs/migrations/std-48-crypto.md).

- `std/crypto/aes` removed: `aes.gcm_seal(arena, ...)` and `aes.gcm_open` →
  `aead.seal(arena, aead.Cipher.Aes256Gcm, ...)` and `aead.open` in
  `std/crypto/aead` (hint), or `std/crypto/aesgcm` for caller storage.
- `std/crypto/signature` removed: `ed25519_public`, `ed25519_sign` →
  `ed25519.public_key`, `ed25519.sign`; `p256_public`, `p256_sign` →
  `p256.public_key`, `p256.sign` (hints: they return no slice, the result is
  the start of destination); `ed25519_verify`, `p256_verify` →
  `ed25519.verify`, `p256.verify` (`dyn fix`).
- `std/crypto/exchange` removed: `x25519_public` → `x25519.public_key`,
  `exchange.x25519` → `x25519.shared` (hints, as above).
- `std/crypto/certificate` merged into `std/crypto/x509`: `Certificate`,
  `parse` and `fingerprint_sha256` keep their names (`dyn fix` rewrites the
  `use`).
- `std/crypto/sha512` merged into `std/crypto/sha2`: `State` → `Sha512`,
  `update` → `update512`, `finish` → `finish512`, `digest` → `sum512`
  (`dyn fix`); `init()` → `init512(&state)`, or declare `state: sha2.Sha512`
  (zero is an empty stream) (hint).
- SHA-256 and HMAC-SHA256 moved out of `std/crypto/core` into the modules that
  already named them: `core.Sha256`, `sha256_init`, `sha256_update`,
  `sha256_finish`, `sha256` → `sha2.Sha256`, `init`, `update`, `finish`,
  `sum256`; `core.HmacSha256`, `hmac_sha256` → `hmac.Sha256Key`, `hmac.sha256`
  (`dyn fix`); `core.hmac_sha256_init(&state, key)` → `hmac.sha256_key(key)`,
  `core.hmac_sha256_sum(&state, destination, message)` →
  `hmac.sha256_with(destination, &key, message)` (hints). New
  `sha2.compress256(state, blocks)`, the raw SHA-256 compression HMAC's
  prepared keys resume from.
- `core.secure_random` → `random.fill` in `std/crypto/random` (`dyn fix`).
- `sha2.equal_constant_time` → `core.equal_constant_time` (`dyn fix`).
  `std/crypto/core` keeps only the helpers the crypto modules share:
  `equal_constant_time` and `aead_valid`.
- `kdf.hkdf_expand(destination, key, info)` and `kdf.hkdf(destination, salt,
  key, info)` lose their unused `scratch` argument; an old call fails with
  `kdf.hkdf takes 4 arguments (...), got 5`. Delete the last argument.

### Text (breaking)

Run `dyn fix` after upgrading: it rewrites every moved name below and adds
the `use` it needs. [Migration note](docs/migrations/std-48-text.md).

- `std/unicode/text` → `std/unicode` (`dyn fix` writes `use text "std/unicode"`
  so the file's references keep working). `std/unicode/utf8` and
  `std/unicode/utf16` are unchanged.
- `std/strings` keeps only what builds text in an arena (`clone`, `join`,
  `split`, `replace`, `format`, `format_arguments`, `glob_match`, `List`).
  Moved, same arguments:
  - `strings.trim`, `trim_left`, `trim_right`, `strip_prefix`, `strip_suffix`,
    `ascii_is_digit`, `ascii_is_alpha`, `ascii_is_whitespace`,
    `ascii_to_lower`, `ascii_to_upper` → the same names in `std/bytes`.
  - `strings.parse`, `parse_base`, `valid` → `parse.parse`, `parse.parse_base`,
    `parse.valid` in `std/parse`.
  - `strings.Scanner` → `scanner.Scanner` in `std/text/scanner` (its `text`
    field is `source`), `strings.scanner` → `scanner.scanner`,
    `scanner_rest` → `scanner.rest`, `scan_until` → `scanner.next_until`,
    `scan_field` → `scanner.next_field`, `scan_line` → `scanner.next_line`.
- `text/edit.boundary` → `utf8.boundary` in `std/unicode/utf8`.
- `std/bytes` drops `Cursor`, `cursor`, `cursor_remaining`, `cursor_rest`,
  `cursor_read` and `cursor_skip`, which nothing used: slice with an offset,
  or read through `io.cursor`.
- `hex.encode(arena, source, uppercase)` → `hex.encode(arena, source)` for
  lowercase and `hex.encode_upper(arena, source)` for uppercase (hand edit:
  drop `, false`; `, true` becomes `encode_upper`).
- CBOR, MessagePack and protobuf `Reader`: `error_kind` and `error_offset`
  become `error: parse.ParseErr`, the failure a failed reader repeats
  (`parse.offset(reader.error)` is the old `error_offset`).
- `utf8.decode` of invalid UTF-8 gives `codepoint` U+FFFD (was 0), as
  `utf16.decode` and `utf8.next` already did; `valid` is still false and
  `width` still 1. At the end of the text it still gives 0 and width 0.
- The caller-storage codec forms added in this release are named `_to`, like
  `url.percent_decode_to`: hex, Base32 and Base64 `encode_to` and
  `decode_to`, CBOR, MessagePack and protobuf `encode_to`.
- `json.Writer` keeps its nesting in bits: 152 bytes instead of 624, at the
  same speed.

### Os (breaking)

See [docs/migrations/std-48-os.md](docs/migrations/std-48-os.md). `dyn fix`
applies the same-argument moves; the rest name their replacement.

- `std/net`'s Linux epoll layer is gone; `std/event` is the readiness queue on
  every platform. `net.EventReadable`, `EventWritable`, `EventError` and
  `EventHangup` → `event.Readable`, `Writable`, `Error`, `Hangup` (`dyn fix`);
  `net.event_queue` → `event.open(arena, capacity)`; `net.event_add`,
  `event_modify`, `event_remove`, `event_wait` → `event.add`, `modify`,
  `remove`, `wait` on an `event.Queue`; `net.event`, `event_events`,
  `event_data`, `event_control`, `net.Event`, `EventEdgeTriggered`,
  `EventAdd`, `EventModify` and `EventRemove` removed (read `.events` and
  `.token` of the `event.Event` that `event.wait` returns).
- `std/os/wasi/raw` removed: `raw.read` → `wasi.read_raw`, `raw.write` →
  `wasi.write_raw` in `std/os/wasi` (`dyn fix`).
- `std/os/linux` `wait`, `exited`, `exit_status`, `signaled`,
  `termination_signal`, `send_signal`, `Waited` and `SpawnOptions` (as
  `StartOptions`) → `std/os/unix` (`dyn fix`); `spawn_environment` and
  `spawn` → `unix.spawn(arena, path, arguments, environment, options)`;
  `close_descriptor` → `unix.close_descriptor`, which now returns nothing.
  Prefer `std/process`.
- `process.pipe()` removed: use `process.open_pipe(process.PipeOptions{
  nonblocking_input: true })` for the nonblocking read end it gave on Linux
  and macOS, or `PipeOptions{}` for blocking ends as on Windows.
- `std/os/macos` and `std/os/windows` `has_native_threads` removed;
  `std/os/windows` no longer exports `job_create_raw`, `job_limit_raw`,
  `environment_raw` and `set_last_error_raw`.
- New: `time.monotonic_milliseconds()`,
  `time.deadline_remaining_milliseconds(deadline)` (rounded up, for resuming
  an i32 poll timeout), `fmt.write_u64_hex(buffer, value)` and
  `std/os/windows` `process_id()`.
- `std/event`'s bits are defined as `net.Poll*`, and `event.wait` and
  `net.poll` resume an interrupted wait through the same deadline helper. The
  epoll descriptor is close-on-exec. `std/thread/posix`'s `Thread` has one
  shape on Linux and macOS (`pthread_create` on both).
- HTTP chunk size lines are written with `fmt.write_u64_hex`.
- Fix: on Windows, `fs.directory_next` cut a name at an unpaired surrogate,
  so two files could list under one name. Names are now WTF-8: an unpaired
  surrogate keeps its three-byte form.
- The macOS runtime's unused `dyn_sync_error` and `dyn_time_error`, and the
  WASI runtime's `dyn_time_wasi_clock`, are gone.

### Media (breaking)

`dyn fix` migrates the moved modules and the codec types; the removed
functions need a hand edit. See
[docs/migrations/std-48-media.md](docs/migrations/std-48-media.md).

- `std/image/color` → `std/image` (`Rgba`, `rgba`, `premultiply`,
  `luminance` keep their names; `dyn fix` writes `use color "std/image"`).
- `std/font/ui` → `std/ui/font` and `std/ui/text` → `std/ui/font`: one module
  for TrueType glyphs in `std/ui` (`Adapter`, `renderer`, `atlas_renderer`,
  `LayoutAdapter`, `layout_font` and `label` keep their names).
- `png.Image`, `png.Info`, and the same pair in `bmp`, `gif`, `jpeg`, `pnm`
  and `tga` → `image.Image` and `image.Info` from `std/image`; `qoi.Image` →
  `image.Image` too. `qoi.decode` now reports `info.channels` 4, the channels
  of its RGBA8 pixels, and has no `srgb`: `qoi.inspect(source)` still returns
  `qoi.Info` with the file's channels and `srgb`.
- Removed `deflate.deflate_fixed_chunk` and `deflate.deflate_dynamic_chunk`:
  use `deflate.deflate(destination, source, level, encoder)`, which chooses
  stored, fixed or dynamic Huffman for each block. `deflate_stored_chunk`
  stays.
- Removed `hash.checksum32` (a byte sum nothing used): use `hash.crc32` or
  `hash.adler32`.
- Removed `zstd.error_name` from `std/compress/zstd`, which fails with
  `io.IoErr` and never hands out a raw code; `vendor/zstd` keeps
  `error_name`.
- `image.row(view, y)` takes `y` as `usize`, like the view's height, and
  `image.view` with a zero stride returns an empty view instead of dividing
  by zero.
- Faster: `hash.wyhash` reads words with `std/encoding/binary`, 3.2x faster
  on 1 MiB and 1.8 to 2.9x on 8 to 100-byte keys; hashes are unchanged.
- `std/archive/tar` parses PAX decimals with `parse.u64_decimal` and
  `std/font/system` compares names with `bytes.equal_ascii_fold`; behavior is
  unchanged.

## 0.1.0-preview.47

- Fix: a child started by `std/process` no longer inherits the signals a
  `std/process/signal` watch blocks in its parent; it starts with an empty signal
  mask on Linux and macOS. (On macOS a watch ignores its signals, and an ignored
  signal still carries over exec, as POSIX requires.)
- `std/fs` on aarch64-linux and riscv64-linux uses `renameat2`, `fchmod`,
  `faccessat` and `copy_file_range` like x86-64: `set_permissions`,
  `preserve_permissions`, `rename_exclusive` on directories and kernel-side
  `copy_range` now work there, and `is_executable` asks `access(X_OK)`.

## 0.1.0-preview.46

Breaking: `std/fs` code that read `fs.Directory`'s fields. Everything else is additive.

New platform-neutral text modules, all building for bare metal:

- `std/text/fuzzy` (core): `score`, `positions` (byte offsets of each matched code point, for
  highlighting), `word_start`, `word_prefix_match` and `substring_match` for pickers and command
  palettes. Subsequence matching by code point with word-start, run and case bonuses; nothing allocates.
- `std/text/diff` (heap): `diff.lines(arena, scratch, old, new, max_edits)` returns exact line hunks
  (`Insert`, `Delete`, `Change`) from Myers' algorithm, or one `Change` marked not `exact` past the
  edit bound. `scratch_bytes` sizes a fixed scratch buffer; `line_count` counts lines.
- `std/text/position` (core): `position_from_offset`, `offset_from_position` and a `Cursor` for
  ascending batches, with columns in bytes, UTF-16 units or code points and LSP's `\n`, `\r\n` and
  `\r` line breaks.
- `std/encoding/jsonrpc` (core): Content-Length framing. `header(length)` and an incremental
  `Decoder` with `max_header` and `max_body` that reports `needed` bytes and fails with
  `parse.ParseErr`.
- `std/net/url`: `file_uri_from_path` and `path_from_file_uri` for Posix and Windows paths
  (`PathStyle`), including drive letters, `%3A`, UNC and `\\?\` prefixes.
- `std/unicode/utf8`: `truncate(text, limit)`, the longest prefix that does not split a code point.

- `terminal.enter(&session, 0, 1, terminal.Modes{ ... })` takes over a terminal for a
  full-screen program: raw input, then any of `alternate_screen`, `hide_cursor`,
  `bracketed_paste`, `mouse`, `mouse_motion` and `kitty_keyboard`; on Windows also
  virtual-terminal input and output and the UTF-8 code page. `terminal.leave` restores
  everything, and `terminal.suspend` leaves, stops the job (on Windows runs `%ComSpec%`)
  and enters again. With `crash_restore: true` a panic, a fatal signal or an unhandled
  Windows exception restores the terminal first; `terminal.crash_restore()` is
  async-signal-safe for a program's own handlers. `terminal.virtual_terminal(descriptor)`
  turns on Windows virtual-terminal processing or input alone.
- `signal.Kind` gains `WindowChange` (SIGWINCH; console resizes on Windows), `Suspend`
  (SIGTSTP) and `Continue` (SIGCONT), with matching `signal.Set` fields
  `window_change`, `suspend` and `continue` that default to false. Existing kinds keep
  their values. `signal.stop_job()` stops the process group as Ctrl-Z does.

- `pty.spawn(arena, path, arguments, options)` starts a child on a pseudo-terminal of
  `options.size`, with an explicit environment and directory. `read` and `write` never
  wait (`WouldBlock` when nothing is ready), `readable` waits with a timeout, `resize`
  changes the window (SIGWINCH on Linux and macOS), `wait` and `terminate` match
  `std/process`, and `close` kills and reaps a child still running. On Linux and macOS
  `terminal.terminal` is a descriptor for `std/event`. Windows uses ConPTY (Windows 10
  1809 or later) with a job object.

- `Options.group` starts a child at the root of its own process tree: a new process
  group on Linux and macOS, a kill-on-close Job Object on Windows (the child starts
  suspended and joins the job before it runs). `process.terminate_tree(child)` kills the
  whole tree; `process.close(child)` kills the tree (or a still-running child), reaps
  it through interruptions and frees the job. Close every group child, even after
  `wait`. `capture` with `Options.group` kills the tree when it stops.
- `process.open_pipe(process.PipeOptions{ nonblocking_input: true })` chooses which
  pipe ends never block; `read_pipe` and `write_pipe` fail with `WouldBlock` instead of
  waiting, and a write without a reader fails with `System` instead of raising SIGPIPE.
  On Linux and macOS the ends go straight into `std/event`.
- `process.find_executable(arena, "rg")` and `find_executable_in(arena, name, search)`
  look a program up on PATH like `which` (PATHEXT and `;` on Windows).
- `process.shell_quote`, `shell_command`, `windows_quote` and `windows_command_line`
  quote arguments for `sh -c` and for the Microsoft C runtime;
  `windows_arguments` splits a Windows command line on any target.

- `#syscall` on aarch64-linux and riscv64-linux maps every x86-64 Linux call that
  the target has, by name, from the kernel 7.3 tables (`tools/linux-syscalls.tsv`).
  `renameat2`, `copy_file_range`, `fchmod`, `pidfd_open` and the rest now compile
  there. A call the target lacks names its replacement:
  `syscall 2 (open) does not exist on aarch64-linux; use openat with AT_FDCWD`.
- Fix: x86-64 `chmod` (90) and `setrlimit` (160) mapped to `fchmod` and `prlimit64`
  on aarch64. `chmod` is now an error (use `fchmodat`); `setrlimit` maps to
  `setrlimit`. `renameat` (264) is an error on riscv64, which lacks it (use
  `renameat2`); `std/fs` renames with `renameat2`.
- `std/os/linux/sys` names more calls: `Renameat2`, `CopyFileRange`, `Fchmod`,
  `Fchmodat`, `Fchmodat2`, `PidfdOpen`, `PidfdSendSignal`, `Clone3`, `CloseRange`,
  `MemfdCreate`, `Pread64`, `Pwrite64`, `Readv`, `Writev`, `Faccessat2`, `Dup3`,
  `EpollPwait2`, `IoUringSetup` and others.

- `std/fs` is the same on Linux, macOS and Windows. `app_directory`, the
  atomic-file functions, `lock`, `truncate`, `read_link`, `copy_file`,
  `sync_directory`, `symbolic_link` and `remove_tree` were Linux-only and now
  work everywhere; each documents what differs (Windows locks are
  mandatory, `sync_directory` only checks the directory there, and a
  symbolic link needs Developer Mode or the privilege). `fs.Directory` has
  one shape everywhere, `{ path, ended, storage, state }`; the platform's
  fields moved into `state`. `remove_tree` needs `fs.RemovalScratch` bytes
  per frame on every platform (Linux still accepts 280).
- New: `create_private` and `create_private_executable` (owner-only at
  creation: 0o600 or 0o700, or a protected owner DACL on Windows),
  `rename_exclusive` (fails with `AlreadyExists` instead of replacing),
  `open_no_follow`, `link_metadata` and `is_symbolic_link`,
  `set_permissions`, `preserve_permissions`, `is_executable`, `copy_range`
  (kernel copy or ReFS block cloning) and `clone_file` (copy-on-write clone
  on Btrfs, XFS, APFS and ReFS, a copy elsewhere).
- `fs.Metadata` gains `modified_seconds`, `modified_nanoseconds`,
  `changed_seconds` and `changed_nanoseconds` after its existing fields;
  `fs.same_file` and `fs.unchanged` compare two reads to tell whether a file
  was replaced or rewritten. On Windows `metadata(path)` now fills `inode`
  and `device` too, and on Linux it no longer opens the file, so a FIFO or a
  file without read permission reports instead of blocking or failing.
- Linux AArch64 also no longer follows a symbolic link to a directory inside
  a tree given to `remove_tree`: it used x86-64 open flags there.

## 0.1.0-preview.45

Breaking: `std/encoding/json` and `std/encoding/json/read`.

- A JSON value's kind is an enum, `json.Kind` (`Missing`, `Null`, `Bool`, `Number`,
  `String`, `Array`, `Object`), instead of `u8` constants. Replace `json.KindString` with
  `json.Kind.String` (and so on); `value.kind` and `read.kind(value)` return a `Kind`.

## 0.1.0-preview.44

Breaking: `std/fs`. No language changes.

- `DirectoryEntry.kind` is an `EntryKind` (`Unknown`, `File`, `Directory`, `Symlink`,
  `Other`) instead of the platform's `d_type` number. Replace `entry.kind == 4` with
  `entry.kind == .Directory`, `== 8` with `.File` and `== 10` with `.Symlink`. Windows
  reports the same names.
- `dyn fmt` spaces binary operators, assignments and `:=` (`a != b`, `total += 1`, `x := y`)
  and puts a space after a declared name's colon (`name: type`, `field: value`). Unary
  operators, pointer types, generics, strings and comments keep their text. Like the rest of
  `dyn fmt`, it only inserts whitespace. Run `dyn fmt` to update code that wrote these compact;
  `dyn fmt --check` reports it until then.

## 0.1.0-preview.43

No breaking changes.

- `#target(family: unix)` keeps a file for both Linux and macOS, so POSIX code the two share
  needs one file instead of a `kernel: linux` and a `kernel: darwin` copy. `family` is `unix` on
  Linux and macOS and the kernel name on every other target (`windows`, `wasi`, `none`,
  `browser`). Older compilers reject the key, so code that uses it needs this release.

## 0.1.0-preview.42

Editor fixes only; no language or std changes. Restart editor language servers after
upgrading.

- `dyn lsp` no longer reports used parameters and variables as unused in functions
  that use `try`, `catch`, `fail`, `errdefer` or return `T!E`.
- Completion knows the preview 41 language: `try`, `catch`, `fail`, `errdefer`,
  `nocopy` and `str`; `#take`, `#slice`, `#init`, `#instance` and `#offset`; `errdefer`
  and `catch` snippets.
- A typed `.` completes `.Variant` wherever one enum type is expected: after `fail`, in
  `case` arms, after `==`, in assignments, arguments and returns. Completing a variant
  where an enum is expected inserts `.Variant`, not `Enum.Variant`.
- Hover shows `.Variant` targets, prints `str` for `[]const u8`, and no longer shows
  module-prefixed names.
- "Fill missing struct fields" writes `Type{}` or `alias.Type{}` for struct fields
  instead of the rejected `.{...}`.
- `errdefer` blocks fold.

## 0.1.0-preview.41

Breaking: the next-design redesign ([docs/migrations/0.1.0-preview.41.md](docs/migrations/0.1.0-preview.41.md)
and [docs/internals/next-design.md](docs/internals/next-design.md)).
Each removed form is an error whose message gives the new spelling; the
[language reference](docs/guide/language.md) and [rules](docs/guide/rules.md) describe
the result.

Language:

- Generics take `<T>`: `fn max<T>(a: T, b: T) T`, `struct Box<T>`, `enum Slot<T>`, and
  `mem.push<Node>(arena)` where a call cannot infer the type. `$T`, `T: type`, `Box(T)`
  and `#instance(f, T)` are gone; a generic function value is `f<T>`. `case T` chooses
  code by type inside a generic body.
- Errors are return values: `T!E`, `!E`, `T!` and `!`, with `fail`, `try`, `catch` and
  `errdefer`. `E` is an enum or a union of enums, `A | B`.
- Enum payloads are `Variant(T)` and bindings `Variant(name) =>` or `Variant(*name) =>`,
  where `*name` is a real pointer. Variant 0 may carry a payload. `.Variant` works where
  one enum type is expected. Type patterns on `any` are `i32(n) =>`.
- `nocopy struct` types cannot be copied; `#take(&value)` moves one out and leaves the
  name fresh. `mem.Arena` and other owners are `nocopy`.
- Newlines end statements, except inside parentheses or brackets and after `,`, `{` or a
  binary operator. Import aliases come first: `use files "std/fs"`. Raw backtick strings,
  labeled `break`/`continue`, `str` for `[]const u8`, and `xs.len` (`#len` is gone). Float
  literals need a digit after the dot (`2.0`). A struct literal in an `if`/`for`/`case`
  header needs parentheses.
- Tooling: `dyn run file.dyn` and shebangs, `dyn test`, `dyn bench` and `dyn fuzz`,
  `--race` and `--check-lifetimes`.

Library:

- `std/fail` is removed. std and every vendor package return `T!io.IoErr`, with one shared
  set of kinds (`NotFound`, `PermissionDenied`, `AlreadyExists`, `InvalidInput`,
  `WouldBlock`, `Interrupted`, `Unsupported`, `Capacity`, `System(code)`), or
  `T!parse.ParseErr` (`Invalid`, `TooLarge`, `Unsupported`, each with a byte offset) for
  parsers and decoders. Crypto and other core primitives fail with a bare `!`. Failure text is
  not carried; `io.text(err)` and printing an error with `{}` give its meaning.
- Drop the `&status` argument from every call and handle the result: `try`, `catch value`
  or `catch err { ... }`. A lookup fails with `NotFound` instead of returning a zero, so an
  optional value reads `header(request, "x-tag") catch ""`.
- Builders into fixed storage (`fmt.Buffer`, the HTML and JSON writers) keep their first
  overflow; `fmt.overflowed` checks it and `finish` fails once.
- New error enums: `flags.ArgsErr`, `text_edits.EditErr`; `x509.inspect` returns
  `View!Reason`. `sqlite.constraint(err)` reads a constraint failure, which is
  `System(code)` with SQLite's code.
- New: `std/collections`, `std/slice`, `std/simd`, `std/mem/heap`, `std/fiber` (Linux),
  `sync.Channel<T>`, `thread.Scope` and typed `pool.submit<C>`.
- `evented.Config.on_large_body` becomes `Config.large_body`, set with
  `evented.large_bodies(handler)`, as `http2()` and `http3()` are: a server
  that never calls it links none of the streaming-body code (about 6 KB),
  and bodies too large for its buffers get 413. Write
  `config.large_body = evented.large_bodies(upload)` where you had
  `config.on_large_body = upload`. `receive_body` is unchanged.

Fixes and performance:

- Native release optimizer improvements: in-place loop element reads, hoisting
  past small constants, short-loop straightening, pointer-parameter aliasing
  when given `&local`, and tighter SSA lowering, plus faster `std/sort` and
  `std/unicode/utf8` hot paths.
- The removed-API hints and their `dyn fix` renames work from an installed
  SDK. They matched the module's path as `std/mem`, which only a checkout
  has; installed SDKs keep std modules in `share/dyn/mem`, so preview 40's
  release gave the plain "has no pub member" error instead of
  "'mem.push_bytes_uninit' was removed: use mem.push_bytes(arena, count)".
- Release builds could compute wrong results when two adjacent `f32` fields
  were stored together and the same values had been read earlier in the
  function by a condition spanning several blocks (`a && x > p.x && ...`).
  The two-lane pairing pass sent those earlier reads to lanes that did not
  exist yet. Preview 40 runs this pass at plain `--release` (before, only at
  `--opt-level 3`), which exposed it.

## 0.1.0-preview.40

Breaking: see [docs/migrations/0.1.0-preview.40.md](docs/migrations/0.1.0-preview.40.md),
and run `dyn fix` first.

Language (2026-11-16 cleanup; see `docs/guide/rules.md`):

- A `for` with no condition and no `break` leaves only by `return` or a
  panic, so a non-void function may end with one; the `return` or `#panic`
  people wrote after it is no longer needed (and still allowed).

- Loops have no labels: `name: for`, `break: name` and `continue: name` are
  errors. Set a flag and break again, or move the inner loop into a function.
- `for *const value` is gone: `for *value` over a const slice already binds a
  `*const` pointer.
- `#offset` is gone: index a pointer range with `#slice(pointer, count)[i]`.
- An integer or text `case` always needs a `_` arm; covering every value with
  ranges no longer counts as exhaustive.
- A panic, or a failed run-time check, no longer runs defers. It runs the
  `panic.set_handler` handler, prints the message and trace, and exits with
  status 101. Move cleanup that must happen at a crash, such as restoring a
  terminal, into the handler.
- Arithmetic is target-typed: `total: u64 = a_u32 * b_u32` multiplies in
  `u64`. Write the narrow type where wrapping is meant
  (`hashed: u32 = value * 2654435761`).
- Signed and unsigned integers compare by value: `-1 < len` is true for a
  `usize` len, and `i64` against `u64` needs no cast.
- An unsigned `x % M` with a constant `M` narrows without `#cast`.
- `--check-overflow` checks every module, std and vendor included. Write
  `#wrapping(expr)` where arithmetic means to wrap (hashes, rotations, SWAR);
  std's own wrapping code is marked this way and runs clean with checks on.
- `for i in #step(first..last, n)` visits every n-th value;
  `#reverse(#step(...))` goes from the last.
- A generic `$T` bound to `u32` by one argument and `u64` by another is `u64`.
- A generic function used where a function type is expected takes its types
  from it: `hash: fn(u64, u32) u64 = key_hash`, or `key_hash` passed to such a
  parameter. `#instance(f, T)` remains only for functions whose `T: type`
  parameters the signature does not show.

Standard library:

- Iterators return their value, with no `{value, found}` struct. The call
  that finds nothing left sets `ended` on the state passed in, and returns
  zero; a failure sets it too. This covers `strings.scan_*`,
  `text/scanner.next_*`, `bytes.split_next`, `utf8.next`,
  `path.component_next`, `next_grapheme`, `fs.directory_next`,
  `watch.next`, `http.next_part`, the `ini`, `csv`, `xml`, `json/read`,
  `cbor`, `msgpack`, `protobuf` and `der` readers, and `tar` and `zip`.
  `Next.offset` becomes `state.start` (where the value began) or
  `state.offset` (archives). `array.pop` and `ring.pop` return the value,
  zero when empty. See the migration guide.
- Pass `nil` for the status of any std or vendor call when you do not care
  why it fails: `fs.remove(nil, path)`, `json.get(bool, nil, root,
  "debug")`. The call does its work, records nothing, and returns zero or
  empty on failure. Each public function checks for `nil` once on entry and
  runs with a status of its own, so loops still end on a failure and
  `fmt.buffer(nil, ...)` stops at the first write that does not fit (the new
  `Buffer.broken`). `sqlite.done`, `finalize` and the statement calls accept
  the nil statement a failed `cached` returns.
- The remaining lookups return the value and record a miss on the status:
  `regex.find(&status, program, text)` returns a `Match` (`NotFound` when
  nothing matches; captures are `Span`s, `Span{}` for a group that took no
  part) and `regex.next` sets `iterator.ended`; `sessions.cached` and
  `sessions.remember` take the status; `http.byte_range(&status, request,
  length)` records `NotFound` when there is no usable range and
  `InvalidInput` when it starts past the end (416); `linux.environment_get`
  returns the value. `sort.search` returns the index, `len(values)` on a
  miss, as `bytes.find` does. `flags.Value` drops `found`: `occurrences > 0`
  says the option was given. In vendor, `pcre2.capture`, `cgltf.attribute`,
  `indices`, `material` and `node_mesh`, `box2d.contact` and the text
  layout's `cluster_at` and `at_point` take the status, and
  `archive.Reader` is a struct whose `ended` marks the last entry.
- `fs.make_directory(&status, path)` takes no mode and makes the directory
  0o755. `fs.make_directory_mode(&status, path, mode)` takes the bits, such
  as 0o700 for a private directory.
- `bufio.read_line(&status, &reader)` returns the line itself, borrowed from
  the reader's storage until the next read; `reader.ended` marks the end. A
  line longer than the storage fails with `Capacity`, and the next read
  with a fresh status continues after it. `read_until` keeps the
  buffer-you-pass form.

- Failure is state you pass in: new `std/fail` (`fail.Status`, `fail.Failure`,
  `fail.Kind`, `fail.make`, `fail.set`, `fail.invalid`, `fail.describe`,
  `fail.panic_on_failure`). A function that can fail takes a `*fail.Status`;
  the first failure stays there with its kind, native code, operation, path
  and reason, and every later call given that status does nothing and returns
  zero or empty. Check `status.failed` once, before acting on the results.
  `Status.on_failure` is called once when the first failure is recorded.
  A `fail.Failure` keeps its own copy of its text (up to 112 bytes; a long
  path keeps its end), so it stays readable after the text it came from is
  gone; read it with `fail.operation_text`, `fail.path_text` and
  `fail.message_text`. `io.Kind` is now the same type as `fail.Kind`.
- `std/fs` moves to it. Every fallible function takes the status first (after
  the arena when it allocates): `fs.open(&status, path)`,
  `fs.read(&status, &file, buffer)`, `fs.write(&status, &file, bytes)` (no
  return), `fs.read_all(arena, &status, path, maximum)`,
  `fs.write_all(&status, path, bytes)`, `fs.metadata(&status, path)`,
  `fs.remove`, `fs.rename`, `fs.make_directory`, directory listing,
  `fs.copy_file`, the atomic-file functions, `fs.remove_tree`, `fs.lock`,
  `fs.truncate`, `fs.read_link` and `fs.app_directory`. `fs.File` loses
  `failed` and `failure` and gains `path`; `fs.Metadata`,
  `fs.DirectoryEntry` and the directory functions no longer carry failures;
  `fs.Result`, `fs.Mapping`, `fs.DirectoryResult`, `fs.PathResult` and
  `fs.AtomicResult` are gone. `fs.map` returns the bytes and `fs.unmap`,
  `fs.close` and `fs.atomic_abort` take no status, so cleanup works after a
  failure. Failures carry the system's own reason: "open app.json: no such
  file or directory", "read /tmp: is a directory".
- `std/io` streams move to it. `io.Reader` and `io.Writer` functions take the
  status: `read: fn(rawptr, *fail.Status, []u8) usize` returns the count, 0
  at the end of the stream. `io.read(&status, reader, buffer)` returns the
  count; `io.write(&status, writer, bytes)` writes everything (`write_all` is
  gone); `io.read_exact` fills its buffer or returns 0 at a clean end, and a
  stream that ends partway fails; `io.copy`, `io.copy_n`, `io.print_to`,
  `io.println_to`, `io.print_arguments` and `io.println_arguments` take the
  status. `bufio` follows (`bufio.read_line(&status, &reader, line)`,
  `bufio.writer_flush(&status, &writer)`; `ReadResult` loses `failure`), as
  do `json.write(&status, writer, value)` and `log.write(&status, &logger,
  ...)`. `io.Transfer` remains only for modules not moved yet, with
  `io.read_transfer`, `io.write_transfer`, `io.read_exact_transfer` and
  `io.from_transfer` to bridge them.
- Networking moves to it. `std/net`: every fallible call takes the status
  and returns its value: `net.socket(&status, ...)` (a descriptor),
  `net.tcp_listen_ipv4(&status, &address, backlog)` (a `Listener`),
  `net.tcp_connect_ipv4` (a `Connection`), `net.listener_accept`,
  `net.connection_read`/`connection_write` (counts; 0 is the end),
  `net.send`/`receive`/`send_to`/`receive_from`, `net.poll`/`net.wait` (the
  number ready, or the events), and the option setters (no return).
  `net.Result`, `ConnectionResult` and `ListenerResult` are gone. Nonblocking
  sockets use `net.try_send`, `net.try_receive` and `net.try_accept_address`,
  which report a socket that is not ready as `blocked`, not as a failure;
  `net.would_block(&status.failure)` tells such failures apart elsewhere.
  `std/event` (`event.open(arena, &status, n)`, `event.add/modify/remove(&status,
  &queue, ...)`, `event.wait(arena, &status, &queue, timeout)`,
  `event.waker_open(&status)`), `std/net/tls` (`Want` reports what a
  nonblocking connection waits for), `std/net/dns`, `std/net/url` and
  `std/net/websocket` follow.
- `std/net/http`: a `Handler` is `fn(*fail.Status, *Response, *const
  Request)` and returns nothing; `http.respond(&status, response, body,
  options)`, `respond_buffered`, `respond_stream` (returns the `Body`),
  `body_finish`, `http.add(&status, &router, ...)`, `serve_routes` and the
  replies (`http.text(&status, response, code, body)`) take the status. A
  failed write finishes the response or body: later writes fail with
  `InvalidState` instead of sending a broken message. `http.receive(&status,
  &server)` returns `Received{ request, response, ended }`; a clean end
  between requests is `ended`, not a failure. Parsers (`parse_request`,
  `parse_response`, `header`, `parse_url`, `parse_date`, `decode_chunked`,
  `chunk_step`, `form_decode`, `set_cookie`, `sse_event`, `multipart`) take
  the status and fail with `InvalidInput` at the offset where the input went
  wrong. `http.Result`, `ErrorKind`, `ReceiveResult`, `BodyResult`,
  `TextResult` and `DateValue` are gone. `std/net/http/evented` follows:
  `evented.start(arena, &status, ...)` returns the workers started,
  `evented.join(&status, workers)`, `run`, `later`, `receive_body`,
  `open_stream` and `upgrade` take the status, and finish functions take it
  first. The evented server is about 4% faster on small responses.
- `std/time`: reading a clock does not fail on the supported systems, so
  `time.monotonic_now()` and `realtime_now()` return an `Instant` (zero
  where there is no clock), `time.sleep` returns nothing, `time.elapsed`
  returns nanoseconds (saturating past ±292 years), and deadlines return
  their values. `time.checked_add/checked_sub` take a status.
  `ClockResult`, `SleepResult`, `DurationResult`, `DeadlineResult` and
  `ExpiredResult` are gone. `std/time/zone` takes the status
  (`zone.load(arena, &status, name)`).
- `std/process`, `std/process/signal`, `std/thread`, `std/thread/pool`,
  `std/sync` and `std/os/linux` take the status: `process.spawn(arena,
  &status, ...)` (a `*Child`), `process.wait(&status, child, false)` (an
  `Exit`), `process.environment(arena, &status, name)` (a `Variable`;
  `process.environment_or` needs none), `process.capture`,
  `process.arguments(arena, &status)`, `thread.spawn(arena, &status, ...)`,
  `thread.join(&status, thread)`, `pool.start(arena, &status, ...)`,
  `signal.watch(&status, set)`, `signal.wait(&status, &watch)` (a `Kind`),
  `sync.condition_wait_timeout(&status, ...)` (a `sync.Wait`).
  `thread.yield_now()` returns nothing. `bytes/builder` drops its sticky
  `failure`: `builder.append(&status, &b, bytes)`, and
  `builder.append_grow(arena, &b, bytes)`/`reserve(arena, &b, n)` take the
  arena first and panic like any arena push. `profile.finish` and the
  testing benchmark no longer report clock failures.
- New in `std/fs`: `fs.list(arena, &status, path)` (a directory's entries,
  copied), `fs.is_directory`, `fs.is_file`, and
  `fs.make_directory_exclusive`. `fs.make_directory` now succeeds when the
  directory exists.
- `testing.remove_temporary` takes a status.
- Decoders, parsers and codecs move to it, and `parse.Result` is gone. Each
  takes the status (after the arena when it allocates) and returns its value:
  `json`, `json/read`, `csv`, `xml`, `toml`, `ini`, `mdesk`, `msgpack`, `cbor`,
  `protobuf`, `base32`, `base64`, `hex`, `math/big.parse`, `regex.compile`, `text/template` and
  `html/template` (`render_with` callbacks take the status), `unicode`
  (`case_fold`, `normalize`, `word_breaks`, `line_breaks`,
  `next_grapheme(&status, &g)` returning a `Grapheme{ value, found }`),
  `text/layout`, `font` (`open`, `raster`, `atlas`), `audio/wav`, the image
  codecs (`bmp`, `tga`, `pnm`, `gif`, `jpeg`, `png`, `qoi`; `png.inspect`
  and `qoi.inspect` return an `Info`), `compress/zstd`, `archive/zip`,
  `archive/tar`, `crypto/der` (`der.next(&status, &cursor)`), `pem`,
  `certificate`, `x509.inspect`, `aead.seal/open`, `aes`, `signature`,
  `exchange`, `hpack`, `qpack`, `fs/watch` and `ui/software.render`.
  Malformed input fails with `InvalidInput` and the byte offset
  (`failure.offset` when `has_offset`); `fail.at(&status, kind, op, msg,
  offset)` records one. Iterators return `Next{ value, offset, found }`.
  Readers that failed (zip and tar streams, watchers, der cursors) replay
  the same failure. `x509.validate` returns a `Validation` with `valid` and
  `reason`, not a failure. Authentication failures are `InvalidInput`
  "authentication failed". The `std/encoding` module (its shared `Result`)
  is gone.
- Vendor packages move to it. `vendor/sqlite`: `open`, `prepare`, `step`,
  `reset`, the binds, `column`, `execute`, `begin`/`commit`/`rollback`,
  `run`, `first`, `query`, `next`, `cached`, `open_schema` and `transaction`
  take the status; `finalize` and `cache_close` take none.
  `sqlite.constraint(&status.failure)` replaces `constraint(statement)`,
  `StepResult` is gone (`step` returns the `State`), and a failure keeps
  SQLite's code in `failure.native`. The window, OpenGL, Vulkan, SDL3,
  FreeType, HarfBuzz, FriBidi, `vendor/text/layout`, miniaudio, zstd, lz4,
  pcre2, lua, libarchive, curl, tree-sitter, cgltf, stb, enet and box2d
  bindings follow; library loaders (`opengl.load`, `freetype.load`, ...)
  return their `Api` and fail with `NotFound` naming the missing symbol.
- The old failure types are gone: `io.Failure`, `io.Result`, `io.Bytes`,
  `io.Count`, `io.Transfer`, `io.Status`, `io.complete`, `io.failed`,
  `io.failure_if`, `io.describe`, `io.kind_text`, the `io.*_failure`
  constructors, the `io.Kind` alias and the bridges `io.read_transfer`,
  `io.write_transfer`, `io.read_exact_transfer` and `io.from_transfer`. Use
  `fail.Kind`, `fail.describe`, `io.read`, `io.write` and `io.read_exact`;
  `io.print` writes without a status. `io.linux(code)` and the other code
  tables return a `fail.Kind`. `std/text/edit` takes the status
  (`edit.validate(&status, &context)`, `edit.snapshot(&status, &tracker,
  ...)` returns the `Context`, `edit.apply(scratch, &status, &buffer,
  &replacement)`), as do `events.collect_edit(&status, &collector, &event)`
  and the OpenSSL AEAD and key helpers (which return the bytes written).
- One shape everywhere: a call that can fail takes `&status`, a result that
  can come up empty has `found`, and you check `status.failed` before using
  what you got (see "Errors and cleanup" in `docs/guide/idiomatic-dyn.md`).
  The last exceptions move to it:
  - Vendor calls that reported failure as `bool`, a code or a bare `nil`
    take the status: SDL3 (`init_video`, `gl_*`, `clear`, `present`,
    `texture_draw`, audio streams, GPU, ttf, mixer), microui, box2d, cgltf,
    enet, lua (`create_owned`, `pop`), curl `init`, stb `resize`, miniaudio
    sound controls and `play_file`, tree-sitter (`parser_create_owned`,
    `parser_language`, `tree_copy_owned`, `tree_edit`). Destroy functions take
    none. `sdl3.window_pixel_size` returns a `PixelSize`;
    `cgltf.world_transform` and `base_color` return arrays; cgltf's optional
    indices return `Index{ value, found }` instead of -1.
  - Crypto primitives take the status: `chacha20`, `poly1305` (tags are
    `[16]u8`), the AES-GCM and ChaCha20-Poly1305 primitives, HKDF, PBKDF2,
    Argon2id (`argon2id_verify` and `argon2id_decode` too), the Ed25519,
    P-256 and X25519 key and signing functions and `random.fill`. Hash
    `update` functions return nothing.
  - `fmt.buffer(&status, storage)`, `html.writer(&status, storage)` and
    `json.writer(&status, storage)` record into the status instead of their
    own `failed` flag; `html.failed` and `json.failed` are gone.
    `http.page_writer(&rendering, response, storage)` takes a status of its
    own so `http.page` can still answer 500.
  - Bad input that came back as `valid = false` fails on the status:
    `time.parse_iso8601`, `path.safe_join`, `path.relative`, `big.to_u64`,
    `big.divide`, `big.power_mod`, `search.prepare`, `testing.summarize`.
    `path.join` and `path.clean` return the bytes. `utf8.next` has `found` and
    gives U+FFFD for an invalid byte; `utf8`/`utf16` `codepoint_count` return
    a count. `flags.Value.present`, `http.ByteRange.present` and pcre2's
    `Span.set` are `found`. png and qoi `Info` lose `valid`.
  - Matrix and quaternion functions return plain values (`Mat3`, `Mat4`,
    `Quat`, `Vec3`); degenerate input gives the zero value, and the
    `*Result` types are gone.
  - Lookups return a usable value and put the reason on the status: zero or
    empty when the thing is not there, with `NotFound`. `json.get(T, &status,
    value, key)` and `json.as(T, &status, value)` take the status; a missing
    or null member records `NotFound` ("read JSON member: \"port\" is
    missing"), a member of the wrong kind or a number that does not fit an
    integer `T` or is not whole `InvalidInput`. They gave zero for all of
    these. `ini.find(&status, ...)` records `NotFound`, and malformed text
    fails instead of reading as absent. `http.header`, `request_header`,
    `param`, `cookie`, `cookie_in` and `form_field` take the status and
    return the value; `query_value` and `form_value` return the decoded
    bytes; `process.environment` returns the value. Their `found` results
    (`HttpHeader` from the lookups, `FieldValue`, `process.Variable`) are
    gone from these calls. Read an optional value with its own status.
  - `dns.query_ipv4` and `query_ipv6` take the status: an invalid name fails
    with `InvalidInput` instead of giving an empty query.
  - `parse.malformed` and `parse.failed_at` become `fail.at(&status, kind,
    operation, message, offset)`.
  - `vendor/openssl/tls` takes the status and returns a `Want` when the
    socket is not ready; its `ErrorKind` and result types are gone.
    `tls.server_alpn` and `evented/tls.offer_http2` take the status.
    `quic_read` and `quic_write` take the status too and return a
    `QuicAttempt` (`count`, `blocked`, `ended`); a stream the peer resets
    fails with `Interrupted`. `QuicStatus` and `QuicIo` leave the vendor
    module, and `evented.QuicStatus` loses `Reset`.
  - `observe.record` and `progress` `advance`/`end` return nothing (drops
    are counted). `bytes.Builder` is removed; use `std/bytes/builder`.
  - Fixed: cgltf reported a missing file as out of memory.
- HTTP:
  - A handler that fails before responding gets `500 internal server error`
    from the server (evented over HTTP/1.1, HTTP/2 and HTTP/3, and
    `serve_stream`), and the failure is logged to `Config.access_log`. So a
    handler passes its status to every call and never answers its own
    failures.
  - Responding twice fails with `InvalidState` "already responded".
  - `Config.on_too_large` and `Config.on_busy` replace the server's own 413
    and 503 replies with your handlers.
  - `http.query_has(request, name)`.
  - `ResponseOptions.cookies` takes `http.Cookie` values and writes the
    `Set-Cookie` headers itself. `http.redirect(status, response, location,
    cookies)` takes cookies instead of formatted text, and `sessions.start`
    and `sessions.forget` return an `http.Cookie`.
  - `http.page_writer(&status, response, storage)` takes the handler's status
    again: a page that does not fit fails it, and the server answers 500.
- Std has three layers, listed in `std/layers.txt` and shown in the std
  index: core (no operating system, no memory source), heap (arenas and what
  builds on them) and std (needs an operating system). Core and heap build
  for every target; the suite and CI check all 110 of those modules on
  riscv64-none, riscv32-none and thumbv7em-none, and that no module imports
  a higher layer.
- Counts, lengths and indexes are `usize` across the vendor wrappers too:
  `sqlite` column and parameter indexes and `column_count`
  (`Statement.columns`), `pcre2.capture`, `tree_sitter` `child`,
  `child_count`, `node_start` and `node_end`, `lua.pop` and `stack_size`,
  `stb` image and atlas sizes, and `font.raster`'s `pixels_per_em`. The
  rule is in `docs/guide/style.md`.
- Arenas (`std/mem`) keep a small core. Running out always panics, a fixed
  buffer included, with a message that says whether the buffer was full, a
  limit was reached or the source had no more memory:
  - Create with `arena_alloc(block_size)`, `arena_from_buffer(storage)` or
    `arena_from_source(source)`. A `mem.Source` says where blocks come from
    and caps them: `mem.pages(limit)` for OS pages, `mem.within(parent,
    limit)` for blocks pushed onto another arena, or your own `take` and
    `give` (16-byte aligned blocks).
  - Push with `push(T, arena)`, `push_array(T, arena, count)` (both zeroed)
    and `push_bytes(arena, count)` (uninitialized, unaligned; it was
    `push_bytes_uninit`).
  - Take back with `arena_mark`/`arena_rewind`, `arena_reset` and
    `arena_release`; measure with `arena_used`. `arena_room` is the largest
    push that cannot run out; std producers that guess an output size cap
    the guess with it, so output that fits a small buffer arena still lands
    there.
  - Removed, with what to use instead:
    - `try_push`, `try_push_array`, `arena_try_push*`, `arena_try_alloc*`,
      `ErrorKind` and `Allocation`: the plain push; size the arena for the
      work.
    - `arena_push`, `arena_push_uninit`, `arena_push_array`: `push(T)`,
      `push_array(T, n)` or `push_bytes(n)`.
    - `arena_alloc_bounded(block, limit)`: `arena_from_source(source)` with
      `source := mem.pages(limit)` and `source.block_size = block`.
    - `arena_sub(parent, size)`: `arena_from_source(mem.within(parent,
      size))`.
    - `arena_snapshot`, `arena_capacity`, `arena_start`, `peak_used`,
      `allocation_failures`: `arena_used`; an arena's first position is
      `mem.ArenaHeader`. `arena_remaining` becomes `arena_room`, which also
      counts what a limit still allows.
    - `append`, `append_many`, `append_grow`, `append_many_grow`,
      `try_append`, `arena_try_extend`: `std/container/array` or
      `std/bytes/builder`, which double when full (a builder that is the
      arena's newest push grows in place).
    - `scratch_begin`/`scratch_end` and `Frames`: a mark and a rewind on a
      second arena; two arenas swapped each frame.
    - `trial_size`/`trial_next`, `size_for`: gone; `push_array` checks its
      size.
    - `arena.events`: `std/observe` logs stay for file capabilities and your
      own events.
  - `fs.read_all` no longer fails with `Capacity`: an arena that cannot hold
    the file panics.
  - Pushes skip zeroing OS pages that were never handed out, which are
    already zero, so a large `push_array` on `arena_alloc` memory costs no
    memory until it is written. `arena_from_zeroed(storage)` is
    `arena_from_buffer` for storage known to be zero (such as a
    `push_array(u8, ...)` from OS pages), with the same saving.

Compiler:

- A struct passed where exactly one of its fields fits names the field:
  `expected []const u8, found DirectoryEntry: did you mean entry.name?`,
  with a fix that adds `.name`.
- Fixed: on x86-64 release builds, a call in a function the program never
  reaches could stop a constant argument from being folded into a function
  it does reach, so importing an unused module could change the code of
  used ones.
- Every program links less runtime support: 10.1 KB instead of 19.7 KB on
  x86-64 Linux. The unwinding left over from when a panic ran defers is
  gone (the per-thread 4 KiB message buffer, the link and continue
  functions, and the jump routines in every start file); a panic still
  records its trace and runs the `panic.set_handler` handler. The software
  floating point helpers are built only for soft-float targets.
- `#target` takes `float: soft` or `float: hard`. Targets whose ABI passes
  floats in integer registers (`ilp32`, `aapcs-soft`) are `soft`.

Compiler speed of generated code:

- Plain `--release` vectorizes loops, as LLVM and GCC do at -O2; it took
  `--opt-level 3` before. The loop vectorizer also handles 64-bit integer
  lanes (XOR, AND, OR, add and subtract, two per vector), on x86-64 and
  AArch64. `tools/codegen-bench.py` at plain `--release`: sum 3.6x, matmul
  3.2x, pairs 1.75x, structs 1.4x and argon2 1.18x faster, the rest
  unchanged; Argon2id's block XOR loops now run as vector code.
- A small loop-free helper made of byte stores, such as
  `binary.store_u64_le`, now expands inside loops at `--release`. The
  inliner counted its eight stores' literals and casts and judged it too
  large, so every call stayed a call, although the backend makes it one
  instruction. Only the size limit changes; the growth budget still counts
  everything, so other inlining choices stay as they were.
- `http` header lookups (`request_header`, `cookie`, conditional and range
  requests in `serve_asset`) scan the request head once with `find_byte`
  instead of parsing and validating it again on every lookup, and header
  values are checked eight bytes at a time: static responses 530k to 562k
  requests per second on two cores. `argon2id` runs its block XOR as one
  operation per loop, about 4% faster.
- `html` escaping writes each byte's entity as one 8-byte word from a table,
  without branches: 1.05 to 0.70 ns per byte on entity-dense text, and Chirp's
  pages 98k to 121k requests per second on two cores. `html.print` writes
  integers and booleans directly instead of formatting them through a
  scratch buffer.
- Struct and array parameters are copied less. An inlined body reads a
  caller's local in place when it never writes the parameter or takes its
  address; a callee keeps a stack-passed struct where it arrived and reads a
  by-pointer one (AArch64, Windows) through the pointer, outside debug
  builds; a caller passes a local whose address is never taken without a
  snapshot. A 64-byte struct passed by value to an inlined function costs no
  copy (0.046 to 0.030 s on `tools/bench/bodies`), and an out-of-line call
  one copy instead of three.
- Smaller code where failures are recorded. A function that takes, returns
  or keeps a struct over 192 bytes by value (such as `fail.make` and
  `fail.set`) is no longer inlined, x86-64 copies a large stack argument with
  `rep movsb` instead of one move per eight bytes, and a call's result is
  passed on without a second copy. A site that records a failure is 181
  bytes of code instead of 386, and the example programs are 5-23% smaller
  than before this change (all now smaller than on preview 39). Kernel
  speed is unchanged.
- Locals of 257 bytes to 4 KiB, such as a `fail.Status`, are zeroed with a
  loop of 16-byte stores instead of `rep stosb`, whose fixed start-up cost
  made declaring a status take about 9 ns; it now takes about 1 ns, and code
  is slightly smaller.
- `fail.Status` is 64 bytes (was 280) and `fail.Failure` 40 (was 256). A
  failure's text (operation, message, path) goes into a ring the process
  shares, split by thread stack so threads rarely meet, and a failure keeps
  up to 1 KiB of it (256 bytes on 32-bit targets), a long path keeping its
  end. Recording a failure takes about 17 ns instead of 30, and as long as
  before with eight threads at once. The text stays readable until about
  4 KiB of newer failure text lands on the same part of the ring; after
  that `describe` gives the kind and the system's code ("not found (code
  -2)") and the `*_text` functions return "". The `text` field is gone;
  read the text with `operation_text`, `message_text` and `path_text`.
- The evented server does less per request: one parse of the request head
  (it was parsed twice), the response head written once into a per-worker
  buffer (it was measured, then written, into an 8 KiB stack buffer zeroed
  on every response), `Content-Length` formatted without an arena, and the
  event buffer made once per queue instead of zeroed on every wait. On the
  test server that is +3% to +4% over preview 39; the flagship server serves
  1.2 million requests a second at 16 and 64 connections (preview 39's
  blocking server: 0.77 million).
- `tools/bench/run.py` also builds each kernel with Zig (ReleaseFast and
  ReleaseSafe); see PERFORMANCE.md.

Tools:

- `tools/bind-vendors.py` builds the raw OpenSSL binding against OpenSSL 4
  as well as 3: removed ENGINE calls bind to OpenSSL's own stubs, and a
  macro helper gives way when the header declares the real function
  (`BIO_eof`).
- Errors can carry a fix. Text output prints it under the snippet
  (`fix: replace 'push_bytes_uninit' with 'push_bytes'`), and
  `--diagnostics json` adds `"fix": {replacement, path, certain, offset,
  length, range}`. A certain fix keeps the program's meaning; a
  `suggestion:` (the closest name to a misspelled one) does not promise to.
- `dyn lsp` offers the same fixes as quick fixes (`data.fix` on each
  diagnostic); certain ones are preferred.
- `dyn fix DIR` applies every certain fix to the module's own files, repeats
  until none is left, and then checks. It is the migration tool between
  releases: removed std and vendor functions name their replacement, and
  same-argument renames are fixed.
- Errors for habits from other languages say what to write instead and fix
  what is mechanical: `let x = 1`/`var`/`let mut` to `x := 1`, `while` to
  `for`, `x++` to `x += 1`, `for *const` to `for *`, an array passed where a
  slice goes to `values[..]`, string `+`, `? :`. A wrong argument count shows
  the signature: `strings.clone takes 2 arguments (arena: *Arena, source:
  []const u8), got 1`. Names other languages use for std functions
  (`fs.list_dir`, `fs.create_dir_all`, `fs.exists`, `strings.equal`, ...)
  say what Dyn calls them, and a member with no close spelling lists related
  ones (`related: fs.list`).
- Two neighboring arguments that each fit the other's parameter are reported
  as swapped, with the swap as a suggestion: `function arguments 1 and 2 look
  swapped (expected *Arena, *Status; found *Status, *Arena)`.
- `dyn guide` prints the guide built into the compiler: `--brief` for one
  page of what to write (and what not to bring from Go, Rust, Zig or C), or a
  topic: `rules`, `idioms`, `language`, `memory`, `collections`, `std`,
  `style`, `agent`.
- `tools/agent-eval` measures how well an agent writes Dyn: seven specified
  tools with graders, and a harness that counts first-try checks and repair
  rounds for any agent command.
- `dyn check` and `dyn vet` check std and vendor function bodies only when
  the program can reach them; `dyn check` on a library module still checks
  all of it. Checking the compile-budget fixture makes 16% fewer
  allocations and peaks at 31 MiB instead of 42.
- `dyn vet` warns about a status given a new value (`status = fail.Status{}`)
  before what the calls recorded in it is read.
- `dyn vet` warns about a struct local declared without a value that is only
  ever passed by pointer and never read, such as a `fail.Status` nothing
  checks (`_ = status` drops it on purpose), and about a result tested for
  being empty before the status its call filled in is read. Both go by shape;
  no type is known by name.
- `panic.assert(condition, message)` checks a condition in every build.
- Image `width` and `height` (`image.View`, every encoder) and font sizes
  (`font.Bitmap`, `font.Atlas`, `font.AtlasGlyph`, `font.atlas`) are `usize`.
- Stack traces and runtime check failures name functions without the module
  prefix.

Servers:

- One server and one router. `std/net/http/concurrent` (the blocking worker
  pool) is gone: use `std/net/http/evented`, which on four workers ran
  738k keep-alive requests a second from 32 clients where `concurrent` ran
  478k. The
  exact-path `http.Router` (`router`, `route`, `dispatch`, `Route`) is gone:
  use `http.Routes(T)` (`typed_routes`, `add`, `bind_routes`), which also
  has `:name` segments and 405 with `Allow`.
- `http.serve_stream` takes the context argument that `serve_stream_context`
  took; `serve_stream_context`, `serve_connection`,
  `serve_connection_context` and `connection_server` are gone. Wrap a
  connection with `net.connection_reader` and `net.connection_writer`, and
  build a `Server` with `http.server`.
- Gone with them: `http.accept`, `http.close` and the `http.Listener`,
  `http.Connection`, `http.StreamReader`, `http.StreamWriter`,
  `http.StreamResult` and `http.AcceptResult` aliases. Use the `std/net` and
  `std/io` names.
- HTTP/2 and HTTP/3 are linked only when set: `config.http2 =
  evented.http2()` and `config.http3 = evented.http3()` replace the `bool`
  fields, and a server that sets neither carries no HTTP/2, HTTP/3, HPACK or
  QPACK code (about 100 KB). WebSocket frame code is linked only when the
  program calls `evented.upgrade`.
- `evented.serve` works on macOS and Windows: without load-balancing
  `SO_REUSEPORT` it shares one listener across workers. It failed with
  Unsupported there before.
- Linux sockets are close-on-exec, like files, so a spawned program no longer
  inherits listeners and connections. `net.accept_address` takes a
  `nonblocking` flag and sets it in the same call (`accept4` on Linux).
- Routes without `:name` segments no longer copy the request: dispatch over
  11 routes takes 7 to 38 ns, down from 15 to 41.
- HTTP/3 is marked experimental in the guide.

- `html.print` escapes every value that is not text or `Trusted` after
  formatting it. A struct whose field held `<script>` was written raw.

- `sqlite.open_schema` waits for other connections' writes with
  `sqlite.busy_wait`, which retries from 20 microseconds up to 1 millisecond
  apart, instead of SQLite's busy timeout, which sleeps whole milliseconds.
  Hold one app mutex around writes for full speed (docs/guide/web-apps.md).
- `Config.slow_handler_microseconds` warns about handlers that run that
  long (blocking work on the event loop), in the access log or on stderr.
- `std/cache`: per-worker copies of shared data, from the pattern the
  session cache used. `std/net/http/session` now builds on it.
- The evented server sets up a connection slot when it is first taken, and
  its job arena on its first job, so idle slots cost no memory: the flagship
  server with the default `Config` (four workers of 1024 slots) is 0.5 MiB
  resident after serving, down from 9.7 MiB.
- `evented.job` panics, naming the type and both sizes, when the job type is
  larger than `Config.job_size`. It used to return nil on every request.
- The evented server links its job code (`run`, `later`) and its push code
  (`open_stream`, `upgrade`) only when the program calls them. The flagship
  server is 161 KB of code instead of 175 KB.

Finding things:

- A misspelled module member suggests the closest public name
  (`'strings' has no pub member 'formatt'; did you mean 'strings.format'?`),
  and a private one says it is not pub.
- `import io` and `[3]i32{1, 2, 3}` get errors that show the Dyn spelling.
- [docs/guide/std-index.md](docs/guide/std-index.md) lists every public std
  declaration, generated by `tools/std-index.py`; a test keeps it current.
- `tests/release-parity.py` builds every runnable test and example in debug
  and release and compares what they print.
- `tools/fuzz-parity.py` builds random well-typed programs in debug,
  release, O3 and on the tree code generator and compares them (300 agree);
  `tools/bisect-passes.py` names the optimization pass behind a release
  build that differs, through `DYN_SKIP=<pass>`.

Fewer hidden compiler rules:

- Integer arithmetic wraps in debug builds too. `--check-overflow` opts in
  to overflow panics, now in debug and release builds alike.
  `--no-check-overflow` is still accepted and is now the default.
- The SDK's std and vendor code is recognized by its location in the SDK,
  not by a path that contains `/std/` or `/vendor/`. A project under such a
  directory is no longer exempt from `--check-overflow`, vet and the copy
  warnings.
- `&T{...}` takes the address of a struct literal; the storage lives until
  the end of its block. `&f()` stays an error with a clearer message.
- Storing a local's address through a parameter or into a global is an
  error, like returning it.
- `x & M` with a constant `M`, and an unsigned `x >> k` with a constant `k`,
  convert to a smaller integer type without `#cast` when the result fits:
  `low: u8 = word & 0xff`, `top: u8 = x >> 56`.
  `dyn vet` reports casts the rule makes unnecessary; 104 are gone from std,
  vendor and the examples.
- `#sqrt`, `#floor`, `#ceil`, `#trunc`, `#round` and `#fma` are builtins:
  one instruction where the target has it, compiler-provided software
  elsewhere. `std/math`'s `sqrt64`, `floor64` and the others call them. The
  compiler no longer recognizes those std functions by name.
- Names starting with `dyn_builtin_` or `DynBuiltin` are reserved for the
  compiler.
- Format templates are ordinary library code. The compiler no longer treats
  a parameter named `template` specially: it neither checks `{}` counts nor
  rewrites struct arguments. Structs and plain enums print at run time
  through their `TypeInfo` (`Unit{name: ada, at: Vec2{x: 1.5, y: 2}, op:
  Sub}`), from any expression; plain enums with set values print the
  variant's name. `dyn vet` reports a literal template whose `{}` count
  differs from its values; at run time a mismatch prints `{?}` or `{+value}`.
- The compiler knows no std function or type by name. Gone with that: the
  vet warnings for copying `Arena`, `File`, `Thread` and other std handles,
  and the errors for using arena memory after `arena_reset`. Returning or
  storing the address of a local is still an error. `poison_on_rewind`
  remains the run-time aid for stale arena memory.
- `process.spawn` returns `*Child`, kept in the arena it is given;
  `process.take` is gone.
- Handles are plain values: copy them freely, close them once. `fs.take`,
  `fs.borrow`, `fs.borrow_handle`, `net.listener_take`,
  `net.connection_take` and `File.owned` are gone; assign the handle
  (`file := opened.value`) instead. `dyn vet` warns about the obvious
  mistake, by shape: a variable copied with `=` and both copies passed to
  the same function, as in `fs.close(&file)` then `fs.close(&copy)`.
- `#typeof(value)` on an `any` gives the boxed value's `TypeInfo` at run
  time. `TypeInfo` ids are the same numbers an `any` carries: unique in a
  program (two modules' `Point` types no longer share one) but not stable
  across builds. `reflect.address` and `reflect.point` read and make `any`
  values; `fmt.write_value` writes one.
- `#init(p)` now makes `*p` a fresh value: zero, then field defaults, for
  every type. `mem.push` and `mem.try_push` take uninitialized memory and
  call it, so a pushed struct is filled with stores in place. Before,
  `#init` only wrote defaults and the compiler zeroed pushes by recognizing
  std/mem's `zero_bytes_fast` by name; that rule is gone.
- The compiler no longer replaces `bytes.find_byte`, `bytes.find` or the
  JSON string scanner with inline SSE by recognizing their names.
  `bytes.find_byte` calls an SSE2 routine in the x86-64 runtime
  (`dyn_find_byte`) through an ordinary `extern`, and reads eight bytes at
  a time on other targets. `bytes.find` builds on it. The JSON scanners
  share `std/encoding/json/scan`, which calls a second SSE2 routine
  (`dyn_json_text_prefix`) on x86-64; the JSON benchmark kernel runs within
  1 percent of the old inline SSE.
- `TypeInfo`, `TypeMember` and `TypeKind` are builtin type names, reserved in
  every module; declaring one reports that. Before, a declaration collided
  with `#typeof`'s types only in some programs.

Web applications: see [docs/guide/web-apps.md](docs/guide/web-apps.md).

- Shorter web apps, with no language change:
  - `json.object_of`/`json.array_of` write structs as JSON objects, by
    field name. `#typeof` field descriptors now carry each field's byte
    offset in `TypeMember.value`.
  - `html.print` fills `{}` with escaped text, numbers, or `Trusted` markup.
    `http.page_writer` and `http.page` send a page from the send buffer,
    with CSP and nosniff.
  - `std/net/http/session` gives tokens, CSRF secrets, the `sid` cookie and
    a per-worker cache in front of the app's own store.
  - `Config.access_log` logs each request. `log.write` writes a line in one
    write.
  - `sqlite.open_schema`, `sqlite.transaction`, `http.assets_of` and
    `process.environment_or` cover the rest. `http.Response.status` records
    the status sent.
  - Chirp went from 538 to 416 lines, as fast as before.
- `evented.later` finishes a request after the worker's current pass over
  ready connections, so handlers can group work, such as one transaction for
  many inserts. Chirp's post creation went from 85k to 198k per second.
- The evented server scans only the connection slots it has used, not all
  `connections_per_worker`: a published message used to walk every slot on
  every worker. HTTP header parsing finds line ends with `bytes.find_byte`
  and checks token bytes against two bit masks. Static responses are about
  10% faster, and a post with a live feed 22% faster in Chirp.
- The SSA backend combines byte loads and stores on x86-64 and AArch64:
  `x[0] | x[1] << 8 | ...` from consecutive addresses is one load, and
  storing a value's successive bytes (or constant bytes) one store.
  `binary.load_u64_le` and `store_u64_le` compile to one instruction each;
  BLAKE2b is 7% faster.
- `html.text`, JSON string writing and `utf8.valid` look at eight bytes at
  a time while nothing needs escaping or decoding: text without specials
  escapes twice as fast. Text with an entity every few bytes runs as before.
- `vendor/sqlite`: statements keep their column count, and `integer`,
  `bytes` and `text` read a column with one or two SQLite calls instead of
  four. `integer` converts the way SQLite does (text is parsed), and `bytes`
  returns a number's text.
- SHA-256 uses the CPU's SHA instructions on x86-64 when CPUID reports
  them (the runtime checks once and falls back to the Dyn code otherwise):
  about 7 times faster. HMAC-SHA256 hashes a message of up to 55 bytes in
  one block per pad. PBKDF2-SHA256 with 20,000 iterations takes 1.8 ms,
  against 7 ms before and OpenSSL's 2.2 ms on the same machine. The
  language is unchanged: the instructions live in the runtime assembly
  (`runtime/native_sha256_x86_64.S`), as `memcpy` does.
- Shorter servers. `vendor/sqlite` gains a per-connection statement cache
  (`cache`, `cached`, `cache_close`) and one-call forms: `run`, `first`,
  `query`/`next`, `integer`, `bytes`, `text` and `constraint`. `std/net/http`
  gains `http.text`, `http.json` and `http.redirect`; `std/encoding/json`
  gains `json.field`. The evented server gives each worker a request arena
  (`evented.arena`, `Config.request_arena_size`) and names the worker
  (`evented.worker_index`), so each worker can own a database connection
  without a lock, and `evented.serve` serves until SIGINT or SIGTERM. Chirp
  went from 750 to 422 lines (Go 435, Rust 393), with the same throughput
  on reads and 13% more on writes.
- Threads from `std/thread` and `std/thread/posix` start with SIGINT, SIGTERM
  and SIGHUP blocked. A pool started before `signal.watch` used to take the
  signal and end the process instead of letting it shut down.
- `dyn fmt` puts a guard on one line when it fits in 100 columns:
  `if done { return value }` for an `if` with no else whose block is one
  return, break or continue. `dyn fmt --check` reports code with these
  guards spread over three lines. std, runtime and vendor are reformatted,
  about 5,800 lines shorter.
- Fixed a release miscompile: the O2 inliner treated a leaf that reads a
  field through a pointer as pure, and could run it before an earlier
  argument's call. `f(run(p), code_of(p))` read `p.code` from before
  `run`. Debug builds and O1 were right.
- SSA folds: `(b + c) - b` is `c`, so `xs[b..b + 4]` has a constant length
  and its constant indexes need no checks; `(p << k) * q` becomes
  `(p * q) << k`, and on x86-64 `t + (p << k)` becomes one LEA, so
  `a + b + 2 * x * y` costs one multiply. Constants move to the right of
  commutative operations. Argon2id takes 11.4 ms (it took 13.4 ms; Go
  takes 11.1 and the reference C 10). Functions with loops start on 64-byte
  boundaries, so an unrelated edit no longer moves a hot loop's speed by
  a third. `tools/codegen-bench.py` measures kernel time, spills and stack
  traffic against a saved baseline.
- HTTP/2 in `std/net/http/evented` with `Config.http2`: TLS clients through
  ALPN (`https.offer_http2`) and prior-knowledge cleartext clients, on the
  same port as HTTP/1.1. Streams run the ordinary handler; run, open_stream
  and receive_body work per stream. Flow control both ways, fixed memory
  (`http2_connections`, `http2_slots`). `std/net/http/hpack` implements
  HPACK; `tls.server_alpn` selects ALPN on servers.
- The evented server's memory no longer swells under transparent huge
  pages: each worker's storage is one block marked with the new
  `mem.advise_sparse`, so a few busy connections touch 4 KiB pages, not
  2 MiB ones. Chirp went from 13 to 8 MiB idle and 22 to 11 MiB under load,
  level with Rust and C.
- x86-64 and AArch64 emit one rotate for 64-bit `x >> c | x << (64 - c)`,
  and x86-64 a 32-bit move for `x & 0xffffffff`. Argon2id is 2.4 times
  faster (32 to 13 ms for OWASP's 19 MiB setting; the SIMD reference C
  takes 10): its permutation keeps G's words in locals, uses fixed offsets
  and reuses two blocks of workspace (`argon2id_workspace_words` grew by
  two blocks).
- HTTP/3 in `std/net/http/evented` with `Config.http3` and a QUIC stack in
  `Config.quic` (`https.quic` over OpenSSL's QUIC server): UDP on the TCP
  port, Alt-Svc on TCP responses, and streams on the HTTP/2 machinery, so
  run, open_stream and receive_body work per stream. `std/net/http/qpack`
  implements QPACK without a dynamic table.
- WebSockets over HTTP/2 (RFC 8441): `evented.upgrade` on an extended
  CONNECT stream answers 200 and carries frames in DATA; send, publish,
  close_peer and on_message work as on HTTP/1.1.
- Request bodies of any size: `Config.on_large_body` gets requests whose
  body fits no buffer, and `evented.receive_body` hands it over piece by
  piece, chunked framing removed (`http.ChunkReader`), then calls finish
  with how it ended. Without it they still get 413.
- `evented.respond_compressed` gzips dynamic responses with a per-worker
  encoder (`Config.compress_level`) when the client accepts gzip, the type
  compresses and the body is at least 1 KiB; `http.respond_compressed`
  takes the encoder itself.
- A bare block, `{ ... }` as a statement, opens a scope: its locals end and
  its defers run at the closing brace. Hold a lock for part of a function
  without a helper function or `if true`.
- SHA-256 is about 15 times faster (25 to 380 MiB/s on x86-64), and PBKDF2
  about 26 times (20,000 iterations: 185 to 7 ms). `std/crypto/core` built
  32-bit arithmetic from 64-bit remainders and multiply loops; ChaCha20 and
  the WebSocket SHA-1 did too. `hmac.sha256_key` and `hmac.sha256_with`
  hash an HMAC key once for many messages.
- x86-64 and AArch64 release builds emit 32-bit operations for `u32`
  arithmetic whose result is truncated anyway, and a rotate for
  `x >> c | x << (32 - c)`, also on `u32` loop variables.
- The inliner expands every call to a small pure function in a statement,
  not only the first: `rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)` becomes
  straight-line code. A user-written SHA-256 runs 2.4 times faster.
- Assembly listings name `rol` and `ror`.
- Literal arithmetic such as `1 << 15` or `3 * 4` adapts to a generic call's
  parameter type like a plain literal, instead of defaulting to `i32`.
- `std/crypto/blake2b`, and Argon2id in `std/crypto/password`
  (`argon2id`, `argon2id_encode`, `argon2id_verify`), checked against
  RFC 9106 and the reference implementation.
- `std/compress/deflate` gains a real encoder (`deflate`): hash chains, lazy
  matching, zlib's level parameters and dynamic Huffman blocks, with output
  within 0.1% of zlib. `gzip.compress` and `gzip.write` use it.
- `json.writer` writes JSON into caller storage with automatic separators.
- `std/net/http`:
  - Breaking: 413 is reported as "Content Too Large" (RFC 9110); the
    constant keeps its name `StatusPayloadTooLarge`.
  - Breaking: every response carries `Date` unless
    `ResponseOptions.omit_date` is set.
  - Breaking: 1xx, 204 and 304 heads carry no `Content-Type` or
    `Content-Length`, and `respond` rejects a body for them. An empty
    response without a content type no longer sends one.
  - `GET` routes answer `HEAD`.
  - `status_reason` covers every registered code; more `Status*` constants.
  - New helpers: `cookie`, `cookie_in`, `set_cookie` (`Cookie`, `SameSite`),
    `format_date`, `parse_date`, `sse_event`.
  - Static assets: `make_asset`, `load_directory`, `find_asset`,
    `serve_asset` (with single byte ranges, 206 and 416), `byte_range`,
    `content_type`, `accepts_encoding`, `etag_matches`.
  - `multipart` and `next_part` for `multipart/form-data`.
  - `Limiter`, `allow` and `ip_key` for rate limits.
  - A small chunk of a streamed body is now sent as one write.
- `std/net/http/evented`:
  - `run` hands a request to a thread pool and answers it from a finish
    function; `job` gives per-connection job storage.
  - `open_stream` (Server-Sent Events, long polling) and `upgrade`
    (WebSocket) return a `Peer`; `send`, `publish` (topics) and `close_peer`
    reach peers from any thread; `Config.on_message` receives WebSocket
    messages.
  - When every slot is busy, an idle keep-alive connection is evicted, then
    `Config.overflow` decides: `Wait` (default) holds the client in a
    reserve slot, `Reject` answers 503. Before, new clients waited in the
    kernel backlog behind idle connections until those timed out.
  - `client_ip` gives the client's address.
  - Request bodies larger than `receive_size` borrow a block from an
    upload pool (`Config.upload_size`, `upload_count`); `Expect:
    100-continue` is answered.
  - Chunked request bodies are accepted and decoded in place, by both
    servers (`http.frame_request_decoding`); before, they got 400.
  - Breaking: `storage_size` grows for reserve slots, job storage and the
    inbox.
- `std/event` gains `Waker` for waking a queue from another thread.
- `std/thread/pool` gains `start_spawned` for pools on a custom spawner.
- `std/net` gains `address_ip` and `ip_text`.
- `vendor/sqlite` gains `bind_values` and `done`.

## 0.1.0-preview.39

Breaking: see [docs/migrations/0.1.0-preview.39.md](docs/migrations/0.1.0-preview.39.md).

- `examples/` is now a course: nine tested projects in order, from the Game
  of Life to a multi-threaded prime counter, each with a README of what it
  teaches and exercises. `examples/learn` moved to `examples/tour`.
  `tests/examples.py` replaces `tests/learn-example.py`: it formats, vets
  and replays every example's `session.txt` in debug and release.
- Breaking: `union` types are removed. `union` stays a reserved word, and a
  `union` declaration fails with "union types were removed; use #bitcast or a
  payload enum". Nothing in `std` or `vendor` used them.

  | Old | New |
  | --- | --- |
  | `union W { bits: u64, number: f64 }` then `w.bits` | `#bitcast(u64, number)` |
  | A union that stores one of several shapes | A payload enum |
  | A field that mirrors a C union | The largest member's size and alignment, such as `[4]u32` |

## 0.1.0-preview.38

- Release builds no longer hang on functions with many loads and no write
  between them, such as a text `case` with 25 or more arms or one long `||`
  over struct fields. The load-reuse table is now sized for every load in the
  function, so its probe always ends. Generated code is otherwise unchanged.
- A text `case` with more than four patterns dispatches like an integer case:
  on the length, then on the bytes that tell the patterns apart, and compares
  the rest of the one candidate left. A lookup no longer grows with the number
  of arms: 200 keywords run about 9x faster, 40 about 2.4x, 8 about 1.2x.
  Debug builds of a text case are about 3x smaller: an index the case has
  already proven in bounds keeps no bounds check. Which arm runs is unchanged.
- The tree emitter (`DYN_NO_SSA=1`) builds a text case in debug builds; a
  literal `if true` no longer looks like it can fall off the end of a function.
- The guide says text patterns are string literals; named constants are for
  integer and enum patterns.

## 0.1.0-preview.37

- A struct or enum from any expression now prints its contents in a literal
  format template: `io.println("{}", spot())` evaluates `spot()` once, before
  the call, with the call's other arguments, in order. Such a call must be its
  own statement; inside a condition, after `&&` or in a `defer` it is an error
  that says to bind the value to a name. Enums print from any expression.
- Native debug builds keep overflow checks and correct DWARF scopes: sibling
  `if`/`else` locals no longer both show in `info locals`.

## 0.1.0-preview.36

Breaking cleanup before the language freeze; see
[docs/migrations/standard-20261113.md](docs/migrations/standard-20261113.md)
and run `tools/migrate-standard.py`.

- One spelling each: `Type{...}` literals only (`.{...}` is gone), a declaration
  without an initializer is the one way to get zero (`= []` on a declaration is
  an error), integers become enums only through `enums.from_int`, and
  `#bitcast` takes numbers only.
- Comparisons no longer chain, and locals never shadow another name in scope.
- `for x, i in xs` binds each element's `usize` index, and `case` takes string
  literal patterns on text.
- Debug builds check overflow by default; `--no-check-overflow` opts out.
- Literal format templates are checked against their arguments at compile time,
  and run-time templates that do not match print with `{?}` and `{+value}`
  markers instead of printing nothing.
- Structs and plain enums passed by name to a literal template print their
  contents (`Unit{name: ada, at: Vec2{x: 1.5, y: 2}}`), rewritten at compile
  time with no run-time metadata.
- One error shape: statuses never carry an `Error` variant (`io.Transfer` is
  `{transferred, failure, status}`), `std/os` and vendor results replace
  `ok: bool` with `failure: io.Failure`, `bytes/builder` and `fmt` writes are
  sticky and return nothing, sqlite calls return `io.Failure`, and
  `io.failed`/`parse.failed` are the checks.
- Std renames: `mem.arena_alloc*`, `json.push_*`, `box.push_state`; byte search
  lives only in `std/bytes`; `sort.sort_by` and `sort.stable_by`; `fmt.print`.
- Generics: `T{}` names the instance's struct, inference reads through
  function types, and `nil` takes its type from the other arguments, so
  `thread.spawn` and other callbacks take `fn(*$C)` with a typed context.
- `#target(streams: yes)` selects every target with standard streams.
- A local can no longer take the name of a module its file imports.
- The language is frozen until stage 0 ([stability](docs/guide/stability.md)).

## 0.1.0-preview.35

- Native x86-64 SSA release builds propagate cheap uniform scalar arguments
  into readonly parameters of private direct-call helpers, including loops.
  Calls and signatures remain; public functions, escaped callbacks, mutable
  or addressed parameters, conflicting calls, and expensive constants stay
  general. This reuses existing optimizer scans without cloning functions.
- Native x86-64 release code can reuse one runtime quotient for matching
  division/remainder operations. Original checks and panic order remain;
  conservative control-flow and per-function budgets bound optimization work.
- Identical integer operands in comparisons now fold without affecting NaNs
  in floating-point comparisons.
- `dyn docs` resolves missing local `std/...` and `vendor/...` paths through
  the SDK, including `DYN_SDK`, so SDK declaration queries work outside the
  compiler directory. Local paths keep precedence; formatter and build path
  resolution are unchanged.
- Decimal formatting keeps division by ten constant and reuses one quotient
  per digit, allowing existing native strength reduction to avoid hardware
  division. Generic base formatting and decimal output remain unchanged.
- `fmt.write` copies through an exact-length local slice, allowing the release
  compiler to move descriptor loads and redundant destination bounds checks out
  of the byte loop. Capacity failures remain sticky and preserve prior output.
- HTML escaping skips entity lookup for ordinary bytes while preserving
  bounded writes, sticky failures, and the existing five escaped characters.
- Evented HTTP optionally shares fixed overflow send blocks between connections.
  `http.body_buffer` and `respond_buffered` let handlers build bounded response
  bodies directly in transport-owned storage, avoiding a body copy. Pooling is
  disabled by default; existing handlers and configuration keep their behavior.
- `vendor/sqlite` adds `open_with_options` for explicit SQLite open flags.

## 0.1.0-preview.34

- Guarded callback inlining ignores unreachable callback candidates. This
  prevents intermittent native emission failures when unused callbacks have
  local variables, as exposed by DNA's LSP workset tests.
- Preview.33 was cancelled before publication; this release includes its changes.

- `#max(T)` and `#min(T)` are the largest and smallest values of an integer
  type, as constants of that type: write `#max(usize)` for `~#cast(usize, 0)`.
- `dyn vet` reports a `#cast` that its position would make anyway: an
  argument, return value, struct field, typed local, assignment or index whose
  type the value widens to without loss, such as `take(#cast(u64, count))`
  for a `u32` count. Casts that choose a type, like `wide := #cast(u64, n)`,
  are not reported, and neither is a cast that some target needs, such as a
  cast of a `c.char` or `net.Descriptor`. std dropped 751 such casts.
- Binary operators widen the narrower operand when its type converts to the
  other's without loss, as typed slots already do: `count_u32 * size_u64` is
  a `u64`, `index_u32 < limit_i64` compares as `i64`, and `total += count_u32`
  works on a `u64` total. Each operand keeps its own arithmetic until then.
  `u64` against `i64` still needs a cast.
- Release loops whose back edge passes an empty forwarding block, such as a
  loop with a bounds check, now test at the bottom: one branch per iteration
  instead of a compare at the top and a jump back.
- Large programs check about 9% faster and build about 7% faster: the walk
  that finds generic instances in function bodies runs on up to four threads.
- Large programs check about 12% faster and build 7 to 10% faster again. The
  compiler reads each file's `#target` line once, looks modules up by hash,
  hands the optimizer the lowered program instead of a copy, and keeps
  blocks up to 4 MiB in the heap in batch commands instead of mapping each one.
  `dyn lsp` keeps the allocator's defaults.
- Programs with 2048 functions or more check function bodies on worker
  threads, one per 1024 functions up to eight: a 300,000-line project spends
  13 ms in the checker instead of 22, and checks in 95 ms instead of 104.
  Diagnostics, the checked program and the code built from it are the same
  as from one thread; a function that instantiates a generic or reports an
  error is checked again on the main thread, in order. `dyn vet` checks on
  one thread, and `DYN_SEMA_PARALLEL=0` keeps every check there, for
  comparison.
- Release code is tighter: a function that returns a call to itself (or a
  void function ending in one) loops instead of calling, so deep tail
  recursion no longer grows the stack; loops whose condition loads and
  bounds-checks are rotated; `at = (at + 1) & mask` stays in one register;
  64-bit constants used in loops stay in registers; a value kept on the stack
  because it lives across calls is loaded once into a free register for a
  run of straight-line uses instead of at every use. The hash map benchmark
  runs 8% faster, sieve 6%, the JSONL report 3%. A branch around one or two
  cheap instructions that only picks a value becomes a conditional move
  (CMOV on x86-64, CSEL on AArch64), so clamps and min/max no longer
  mispredict. A value can take a register through a stretch where the
  register's owner is dead, so `j -= 1` at the bottom of quicksort's loop
  no longer copies j; the sort benchmark runs 2% faster. An early return
  reached without side effects, such as a recursion's base case or a tree
  walk's `if node.left == nil { return 1 }`, runs before the function saves
  any registers; the tree benchmark runs 3% faster. `for i in a..=b` with
  a constant `b` below the type's maximum compares once per iteration.
  A recursion such as `return fib(n - 1) + fib(n - 2)`, already turned into
  a loop with one call, now copies that loop into its own call six levels
  deep, so most calls never happen; the Fibonacci benchmark runs twice as
  fast.
- Release builds emit machine code on the backend's worker threads instead
  of one thread, and large programs (2048 live functions or more) use up to
  12 workers: a 300,000-line project builds in 199 ms instead of 209. The
  objects are byte for byte what serial emission writes;
  `DYN_SERIAL_EMISSION=1` keeps emission on one thread for comparison. x86-64
  release builds start functions that contain loops on a 16-byte boundary.
- Programs with 512 or more functions run their lifetime checks on worker
  threads after every body is checked, and report the same diagnostics in
  the same order: checking a 300,000-line project's semantics takes 22 ms
  instead of 29. `DYN_SERIAL_LIFETIMES=1` keeps them in place for
  comparison.
- Release builds drop bounds checks that an earlier check already covers:
  after `xs[j]` passed, `xs[..j + 1]` and `xs[j + 1..]` need no check, and
  neither does an index such as `(#len(xs) - 1) / 2` once `#len(xs) >= 1`
  is known. Quicksort keeps only the checks of its inner scans.
- Native builds no longer stop at 32,768 functions and globals or 4 million
  IR nodes: a 1,000,000-line project builds and runs. Release builds of
  large programs are faster again: 300,000 lines in 185 ms.
- Functions that take or return fixed arrays or payload enums by value, such
  as `fn area(shape: Shape) f64`, and functions that call C variadic
  functions now compile to optimized SSA code on every 64-bit target. No
  function in the repository's projects uses the fallback emitter any more.
  `DYN_TREE_FUNCTIONS=a,b` keeps named functions on it, for tests.
- A function that takes a local's address inside a `case` arm now compiles
  to optimized SSA code instead of the simple fallback emitter. std's number
  parsing (`strings.parse_into`, behind `json.read`) was one such function;
  the JSONL report benchmark runs about 7% faster.
- `--release` inlines a little more: each function may grow by 176 cost units
  instead of 128, enough to inline `mem.push` together with the arena's fast
  path. The tree benchmark runs 16% faster; compile time on real projects is
  unchanged.
- `--opt-level 2` and `3` no longer pad x86 function entries to 64 bytes, so
  plain `--release`, which optimizes at the same level, now produces the same
  code as `--opt-level 2`. The padding moved benchmark kernels by -10% to +9%
  depending on where code landed, with no consistent gain.
- `std/os/macos.thread_yield` yields through libSystem's `sched_yield`. It
  called BSD syscall 331, which is `__disable_threadsignal`, not a yield.
- `#syscall` takes a named constant on every Linux target. `std/os/linux/sys`
  and `std/os/macos/sys` name the calls std makes: `#syscall(sys.Openat, ...)`.
- `io.failed(failure)` tests a failure, and `io.linux_failure(code)`,
  `darwin_failure`, `windows_failure` and `wasi_failure` build one from a
  native code with its portable kind.
- `dyn fmt` puts `} else {` on one line. An `if` whose two branches are one
  statement each may be written on one line, `if wide { return 8 } else {
  return 4 }`, and std uses that form where it fits in 100 columns.

- `--release` (O2) now inlines small direct calls the way `--opt-level 3`
  does, within a quarter of its growth budget, instead of only one-statement
  leaves inside loops. An allocation-heavy tree kernel went from 0.79s to
  0.41s, and the JSON log report from 48 ms to 34 ms; compile time of a
  100k-line project did not change. `--opt-level 3` keeps the larger budget
  and adds constant-call specialization and vectorization.
- Calls to `math.sqrt64`, `math.fma64` and the other math functions the
  backend lowers to one instruction are no longer inlined as their software
  bodies.
- `mem.arena_push`, `push`, `push_array` and `arena_push_uninit` take an
  inlined fast path when the current block has room: the tree kernel went
  from 0.41s to 0.29s, ahead of the Go and C versions.
- Release builds drop the bounds check on a probe index that stays in range
  around a loop, such as `at = (at + 1) & (Capacity - 1)`, and reuse a load
  the loop exit already made instead of loading it again.
- A loop counter that calls after the loop push out of registers stays in
  a register inside the loop, and is stored once at each exit instead of
  being loaded at every use. The JSON log report at `--opt-level 3` went
  from 27.8 ms to 26.5 ms.
- Builds without overflow checks turn `return f(n - 1) + f(n - 2)` style
  recursion into one call per level plus a loop, as overflow-checked builds
  already did: release `fib(40)` went from 0.27s to 0.18s.
- `mem.copy`, and any loop of the form `for i in 0..n { d[i] = s[i] }` over
  scalar elements, run as one copy in x86-64 release builds when `n` fits
  both slices (otherwise the loop runs and fails where it did before):
  copying a 1 MiB buffer 2000 times plus 20 million 12-byte copies went
  from 0.45s to 0.07s. Fixed-size zeroing of up to 256 bytes uses 16-byte
  stores instead of `rep stosb`.
- `mem.push` and the other arena pushes take a smaller inlined fast path,
  and a struct's zeroing becomes one fixed-size fill instead of a call:
  the tree kernel went from 0.30s to 0.19s and the JSON log report from
  30.7 ms to 28.3 ms (25.4 ms at `--opt-level 3`). An arena's `peak_used`
  is brought up to date when it is read or rewound, not on every push.
- Threads from `thread.spawn_with_size` on Linux get a 64 KiB guard below
  their stack, so a stack overflow faults (and debug builds report it with
  a trace) instead of writing into neighbouring memory.
- Debug stack traces no longer cost anything per call. Functions no longer
  call `dyn_trace_push` and `dyn_trace_pop` or store their line at each
  statement; instead a panic or memory fault walks frame pointers and looks
  each return address up in a table of function ranges and line rows that
  debug builds carry. Debug `fib(40)` went from 1.39s to 0.33s (C at `-O0`:
  0.28s), and debug binaries are smaller. A trace now lists the innermost
  frames: past 64 it keeps the 48 innermost and 16 outermost and counts the
  rest. Custom runtimes provide `dyn_trace_start(header)`, which `main` calls
  once, instead of `dyn_trace_push` and `dyn_trace_pop`.
- The compiler makes far fewer heap allocations: SSA functions use arenas
  recycled between functions (release builds of a 1500-function project
  went from 179k to 30k allocations, debug builds from 145k to 52k).

- Release builds fold constant globals, including `<<` and `>>` in their
  initializers, so `const Capacity: usize = 1 << 23` no longer loads from
  memory at each use, and a small helper that reads a constant can inline.
  A hash map kernel ran 22% faster. Taking a constant's address still gives
  its `*const` storage.
- Debug builds no longer make two thread-id system calls per function call
  for the stack trace: each thread's trace slot is found from its stack
  address. A call-heavy kernel dropped from 200s to 23s in a debug build.
- Debug index failures also report the index and the length on RV32 and
  Cortex-M targets.
- Debug builds use the SSA code generator on x86-64, AArch64 and RISC-V64
  (Linux, macOS, Windows), as release builds do, with no optimizing passes and
  every local in its frame slot for the debugger. Debug code runs faster
  (nbody 7.7s to 3.2s, matmul 5.6s to 3.6s). Release `--debug-info` builds now
  get optimized SSA code with line rows too. 32-bit targets keep the tree
  emitter in debug builds; `DYN_NO_SSA=1` selects it everywhere.
- A failed index check in a debug build reports the index and the length:
  `runtime check failed (index.ok) in get at main.dyn:6: index 9, length 4`.
- `#cast(u32, 0x80000000)` compiles: an integer literal in `#cast` takes the
  target type when it fits, instead of the default `i32`.
- New `--check-overflow` for debug builds: `+`, `-`, `*`, `<<` and negation in
  the program's own modules panic on overflow instead of wrapping. std and
  vendor code keeps wrapping. New `math.wrapping_add`, `wrapping_sub` and
  `wrapping_mul` mark arithmetic that is meant to wrap.
- `for i in 0..10` with two literal bounds always counts in `usize`. It no
  longer takes the type of the first typed use of `i` in the body, so a use such
  as `total += i` with `total: i32` is now an error at that line. Write
  `for i: i32 in 0..10`.
- Text diagnostics show the source line under each error, with the span
  underlined, and no longer end in `[range L:C-L:C]`. Tools that read ranges
  should use `--diagnostics json`, which is unchanged.
- Error messages name what they are about: `unknown name 'total'`,
  `integer literal is not representable in expected type u8: 300 does not fit`,
  `case is not exhaustive: missing Shape.Rect`, and for a generic call that
  cannot infer a type, the parameter's shape and the argument's type. The old
  wording stays at the start of each message.
- A local whose initializer has an error is still declared, so its later uses
  are no longer reported as unknown names.
- `.Variant` without its enum type reports `an enum variant needs its type:
  write Enum.Variant, not .Variant` instead of a statement-layout error.
- Debug stack traces show the line each frame is running, so a caller's frame
  names the line of its call rather than the function's first line.
- Release builds no longer replace small inputs of Fibonacci-shaped recursive
  functions with a precomputed table. The recursive base-case return remains.
- `tests/run.py` runs tests in parallel (`DYN_TEST_JOBS`, `DYN_TEST_ONLY`);
  `tests/expect/*.dyn` hold diagnostic tests written as `// error:` comments.

- New `std/net/http/evented`: an event-loop HTTP/1.1 server on `std/event`
  (epoll/kqueue). Each worker multiplexes many nonblocking keep-alive
  connections, so slow or idle clients no longer hold a thread. Handlers keep the
  `http.Handler` signature. All buffers are fixed at `evented.start`; see
  `evented.default_config` and `evented.storage_size`. Idle connections close
  after `idle_timeout_milliseconds`; rejected requests get their 400/413 before a
  graceful close.
- `http.respond` now sends the response head and a body of up to 8 KiB in one
  write. Before, the head left in about ten small writes, and keep-alive clients
  waited about 40 ms per response on Nagle plus delayed ACK.
- New `http.frame_request` frames one buffered request without I/O, for servers
  that own their sockets.
- New `net.no_delay` sets `TCP_NODELAY`. The evented server enables it on every
  accepted connection.
- `evented.start_shared` gives every worker its own `SO_REUSEPORT` listener, so
  the kernel spreads connections instead of waking every worker (Linux; other
  platforms report Unsupported). New `net.tcp_listen_ipv4_shared`,
  `net.reuse_port` and `evented.local_port`.
- `std/event` add, modify and remove are now constant time (free list plus a
  descriptor table), and `wait` asks the kernel for at most 512 events per call
  instead of zeroing an array the size of the queue.
- `http.Request` has `path` and `query`, split from `target`. `http.dispatch`
  now matches routes against `path`, so `/search?q=x` reaches a `/search` route.
- New `http.query_value`, `http.form_value`, `http.form_decode` and
  `http.form_field` decode urlencoded fields into caller storage.
  `http.request_header` reads one request header.
- `http.ResponseOptions.headers` adds response headers. A header name that is
  not a token, or a value (or reason or content type) holding CR, LF or NUL,
  fails with `ErrorKind.Invalid` before any byte is written, so request data
  cannot inject headers.
- New `std/html` with `html.write_escaped` for HTML text in `fmt.Buffer`s.
- New `thread.cpu_count()`: CPUs the process may run on (Linux affinity mask,
  macOS `hw.activecpu`, Windows `GetSystemInfo`). Size worker pools with it.
- Typed HTTP state with generics: `http.Typed(T)` and `http.bind` pair a `*T`
  with handlers of type `fn(*Response, *const Request, *T) Result`, so handlers
  no longer cast `Request.context`. A handler for another state type is a
  compile error.
- New generic router `http.Routes(T)` (`typed_routes`, `add`, `bind_routes`,
  `serve_routes`): `:name` path parameters read with `http.param`, 405 with an
  `Allow` header, and a typed fallback. New status constants 201, 303, 401, 403,
  405, 409, 422, 429 and 503.
- `std/html` gains `html.Writer`: `html.text` escapes, and `html.markup` takes
  only `html.Trusted`, made with `html.trusted(...)`. Passing plain bytes as
  markup is a compile error.
- New `parse.u64_decimal` and `parse.i64_decimal`: strict decimal integers
  with overflow and offset reporting.
- Compiler: a malformed generic signature no longer stops later functions from
  being declared, which had produced false "may exit without return" errors.
- New `tools/httpbench`: a Dyn HTTP/1.1 keep-alive load generator
  (`httpbench PORT PATH CONNECTIONS SECONDS`) with p50/p99/max latency.
- Tests: `http-fuzz` fuzzes request framing, form decoding, path matching,
  response header validation and HTML escaping; `http-bench` fails when either
  HTTP server drops below 20000 requests/s or 20 ms p99, which catches stalls
  such as the old 40 ms Nagle delay.
- HTTPS for the evented server: `evented.Config.transport` takes a
  `Transport` (open, handshake, read, write, close) and
  `std/net/http/evented/tls` supplies an OpenSSL one (Linux). Only programs
  importing that module link libssl.
- New `std/thread/posix`: pthread-backed `spawn`, `join` and `spawner()`.
  std/thread's Linux threads carry no libc thread state, so C libraries with
  per-thread state (malloc caches, OpenSSL) corrupt memory when several run at
  once. `evented.Config.spawner` selects the thread creator, and `start`
  refuses a transport marked `needs_native_threads` without one.

## 0.1.0-preview.32

- Generics have one spelling, and existing code needs a rewrite. `tools/migrate-generics.py`
  does it for `.dyn` files:
  - A type the caller passes is `T: type`, or `K, V: type` for several. `$T: type` is an
    error.
  - Struct and enum type parameters are bare names: `struct Map(K, V)`, `enum Slot(T)`.
    Their parentheses hold only types, so `$T: type` and `T: type` are errors there.
  - A type an argument supplies is written `$T` at every parameter that supplies it:
    `fn eql(a: $T, b: $T) bool`. A plain `T` there is an error. The result type and the
    body still write plain `T`.
  - `T: type` for a type that a parameter's type contains is an error; infer it instead.
    `fn first(T: type, items: []T) T` becomes `fn first(items: []$T) T`, and calls drop
    the type.
  - `#instance(f, T, ...)` names an instance as a function value, one type per type
    parameter in declaration order: `#instance(key_hash, u32)`. The old `f(T)` value form
    is gone, so a call `f(...)` always runs the function.

  See [docs/migrations/generics-one-spelling.md](docs/migrations/generics-one-spelling.md).

- A float literal with no float context is now `f64`. `x := 1.5` and a generic `$T`
  inferred from `1.5` were `f32`, which disagreed with `any`. Write `x: f32 = 1.5` where
  you want `f32`; mixing the two in arithmetic is a compile error that points at the line.

- Optimized x86-64 builds no longer miscompile long `else if` chains. Jump forwarding
  stopped after 16 hops, which left some jumps pointing into unrelated functions.
- Several modules may bind the same C symbol when the signatures agree, so a program that
  uses both `std/thread` and `std/process` checks for macOS again. A binding with a
  different signature is still an error.
- A float literal passed through `...any` boxes as `f64`, matching a single `any` parameter
  and the language guide. It was `f32`.
- Debug builds no longer emit dead jumps after a `case` arm or `if` branch that returns or
  panics. When every arm ended that way, the jump pointed into the next function.

## 0.1.0-preview.31

Upgrade guide: [0.1.0-preview.31](docs/migrations/0.1.0-preview.31.md).

- Generic call errors point at your code: a type conflict names the argument that fixed the
  type, and a failure inside a std instance, such as an unsupported map key, is reported at
  your call with the std line as a note.
- The language server treats a lone file that declares `main`, in a directory without
  `main.dyn` or `dyn.project`, as its own program, as `dyn run hello.dyn` does.
- Editor analysis keeps a cancellation that arrives during a struct-literal lookahead instead
  of reporting a syntax error.
- `--opt-level 3` on x86-64 and AArch64 runs counted loops several iterations at a time: four
  `f32` or `i32` lanes, or two `f64` lanes. It covers loads and stores of one-, two- and
  three-field elements, arithmetic (wrapping add, subtract, multiply and bitwise ops for `i32`;
  multiply needs SSE4.1 on x86-64), `f32(i)` of the counter, and running sums. Float sums add
  the lanes in iteration order, so results match the scalar loop bit for bit. The vector part runs only when
  the arrays it writes don't overlap the others and every checked index is in range, both checked
  at run time; otherwise, and for the last few iterations, the scalar loop runs. The `pairs`
  kernel now matches `cc -O2`, and `structs` is 1.14x it, from 1.19x and 1.26x. AArch64 also
  scalarizes small aggregate copies to unaligned destinations, as x86-64 already did.
- Executables keep only what `main` reaches, in debug builds as well as release: unused
  functions, constants and globals from imported modules are no longer emitted, so an unused
  `use` adds nothing to the binary. A global is kept when its initializer could do anything
  besides produce a value (a call, a division, an index or a dereference). `dyn vet` still reports the unused import.
- `fn main() i32` returns the exit code. `process.start()` returns a `process.Program` holding
  `arena`, an arena for the whole program, and `args`. `main` takes no parameters. `dyn run X --
  a b` passes arguments and returns the program's exit code.
- `usize` widens to `u64` and `u32` to `usize` without `#cast`: implicit conversions are those
  lossless on every target, counting `usize`/`isize` as 32 to 64 bits. `u32` to `isize` now needs
  `#cast`, since it loses on 32-bit targets.
- `dyn run hello.dyn`, `dyn check`, `dyn build` and `dyn fmt` take a single `.dyn` file: a module
  of that one file, which stands for `main.dyn`. Other files beside it are not loaded.
- A missing comma between items on separate lines says so:
  "expected ',' or '}', found 'tag': is a comma missing at the end of the line above?".
- Breaking: `map.init(&m, arena)` takes no functions. Integer, enum, bool, pointer and text keys
  hash and compare by value, text by content; another key type is a compile error there.
  `map.init_with(&m, arena, hash, equal)` takes the functions, and `map.init_seeded(&m, arena,
  seed)` and `map.init_seeded_with` take a seed. Migrate `map.init(&m, a, h, e)` to `init_with`.
- `#assert` works in function bodies, checked once per generic instance, and `#typeof(T).kind`
  and the other scalar fields are compile-time constants. `f(T)` with only the leading type
  arguments is that instance as a function value. An `if` on a constant takes its branch at
  compile time.
- Migration notes for the changes below: `docs/migrations/language-rules-20261108.md`.
- Breaking: type patterns drop `is`. Write `i64 n => { ... }`, `Point p => { ... }` and
  `[]const u8 s => { ... }` in a type case; a name that resolves to a type is a type pattern.
  Old code fails with "type patterns do not use `is`"; delete the keyword.
- Breaking: mixing a bitwise operator (`&`, `|`, `^`) with a comparison needs parentheses:
  `(flags & mask) == 0`. The meaning never changes silently, whichever language you came from.
- Comparisons chain in one direction: `0 <= i < n` means `0 <= i && i < n`. The middle operand
  must be a name, field or literal. Mixed directions and `==`/`!=` chains are errors, so
  `a == b == c` now needs parentheses: `(a == b) == c`.
- Generic struct literals: `Box(i32){value: 1}`.
- An inferred constant built from literals adapts to each use like a literal:
  `const LIMIT := 64` fits a `u8`, a `u64` or an `f64`, and a value that does not fit is an
  error at that use.
- `dyn fmt` keeps a one-statement block written on one line: `0 => { return "none" }`.
- Breaking: `io.print` and `io.println` print to standard output and return nothing:
  `io.println("total {}", n)`. `io.eprint`/`io.eprintln` print to standard error. The checked,
  writer-taking forms are `io.print_to(writer, ...)` and `io.println_to(writer, ...)`, which
  return the `Transfer`. Migrate `_ = io.println(io.stdout(), ...)` to `io.println(...)` and other
  writers to `println_to`.
- Struct fields may declare defaults again: `struct Player { health: i32 = 100 }`. Literals fill
  omitted fields, `p: Player` starts from the defaults, and `mem.push` writes them; types without
  defaults pay nothing. `#init(pointer)` writes a type's defaults for custom allocators.
  `mem.try_push` writes them too. `mem.push_array` and fixed arrays stay zeroed;
  `mem.push_array_init` gives every element the defaults, with the loop visible at the call.
- Plain enums may set tags: `enum(i32) Errno { Ok = 0, NoEnt = 2, Io = 5 }`. Tags increase and
  start at 0; an unset tag follows the previous one. Reflection's `TypeMember` gains `value`,
  the variant's tag, and `enums.from_int`/`enums.name` respect set tags.
- A nested block may shadow an outer local or parameter: `if ready { x := parse(x) }`. A second
  local with the same name in one block, or shadowing a loop variable inside its loop, is still
  an error. `is` is no longer reserved.
- A literal range takes its type from the loop variable's first typed use: in
  `for i in 0..5 { total += i }` with `total: i32`, `i` is `i32`. Otherwise it is still `usize`.
- Literals boxed into `any` take default types, as in Go and Odin: `i32`, `f64`, `[]const u8`.
- `std/panic`: `panic.set_handler(report)` runs once after cleanups and before an unhandled panic
  reports and exits, for logs and crash reports. Panics remain unrecoverable.
  On Wasm a panic still traps at once, so the handler does not run there.
- A body-less declaration's return type must start on the same line as its `)`, so
  `extern fn f(x: i32)` followed by a global on the next line no longer misparses, in the compiler and in editors.
- Breaking: `io.Result` is now `io.Transfer`. `io.Result(T)` and `parse.Result(T)` are the
  generic `{value, failure}` results, and named result types are aliases of them.
- `std/container/map`: `map.Map(K, V)`, a growing hash map for any key type. Set it up with
  `map.init(&m, arena, hash, equal)`, then `insert`, `get`, `upsert` and `remove`.
  `upsert(&m, key, initial)` returns the value, adding `initial` when absent, so
  `map.upsert(&counts, word, 0).* += 1` counts in one lookup. Walk a map with
  `it := map.walk(&m)` and `for map.next(&it) { ... it.entry ... }`. `insert` returns
  nothing; use `upsert` or `get` for the value's address.
- `std/container/array`: `array.Array(T)`, the everyday growing list. `array.init(&a, arena)`,
  then `push`, `push_ref`, `push_all`, `get`, `pop` (a `{value, ok}` result) and `clear`;
  `a.items` is a plain slice.
  Arrays share arenas and double when full.
- The vectorized `c[p + j] += v * b[q + j]` loop runs on one index with one branch per vector, as
  GCC and LLVM lay it out: matmul now runs level with `cc -O2`. Small struct copies split into
  word moves on AArch64 too, so field stores there reach forwarding and pairing.
- Opt-level 3 on x86-64 and AArch64 computes pairs of adjacent `f32` fields together: `ps[i] = V{x: ..., y: ...}`
  built from the same operations on each field becomes one 8-byte load, lanewise SSE arithmetic and
  one 8-byte store, and `a.x * b.x + a.y * b.y` over such pairs a lanewise multiply and an in-order
  add. Results match the scalar code bit for bit.
- Release builds keep a loop total and its update in one register when the total is read after
  the loop, so `e += x` in a loop no longer copies the total twice per iteration.
- Release builds inline a call to the right of an operand the call may change, as in
  `total + step()`: the operand is read into a temporary first, so the order is unchanged.
- Release builds call a stored function directly, and inline it, when it is the only function of
  its type the program ever takes. A comparison keeps any other value correct.
- Release builds keep more values in registers around rarely taken calls, reuse loads across
  branches, and skip pointer checks on element addresses that flow through a variable. Branches
  on a boolean that comes through several paths jump straight to their targets, and jumps
  through empty blocks go straight to where they land. A loop counter times a constant, such as
  an index scaled by a struct size, steps by an add instead of a multiply, and a counter kept only
  for its bound test is replaced by the scaled one. A loop that branches on
  a value fixed before it runs as two copies, and register allocation treats paths that can only
  end in a failure as cold. Calls inside loops inline at up to twice the usual size, including
  calls whose result is dereferenced, such as `map.get(&m, key).*`. At `-O3` the inliner ranks
  call sites by how often they run for their size, so a call in a loop gets the budget before a
  rarely run one that comes first, and a large callee behind a branch, such as a resize, stays a
  call. Register allocation counts loop depth from real loops, so an inlined call's frame no longer
  looks like a loop, and a spilled value a loop reads gets a register through that loop, taken
  if need be from a value the loop does not use, which goes back at the loop's exits.
- `chunk.List(T)` replaces the two structs a chunk list needed.
- Generic structs: `struct Box($T: type) { value: T }`, used as `Box(i32)`.
- Debug builds report memory faults with a stack trace on macOS and Windows too. On Windows a
  stack overflow still ends the process (0xC00000FD) without the report.
- The documentation test now type-checks complete examples.
- Generic enums: `enum Slot($T: type) { Empty, Full: T }`, used as `Slot(i32).Full(7)`.
- Release builds at opt-level 3 vectorize `for x in xs { t += x }` and `t += x * x` and `for i in 0..n { t += xs[i] }` over 32- and 64-bit integer slices on x86-64 and AArch64 (squares are 32-bit only).
- Opt-level 3 also vectorizes `for j in 0..n { c[p + j] += v * b[q + j] }` over `f32` and `f64` slices, when the range is in bounds. Results match the scalar loop exactly.
- An enum payload may be another enum.
- Enum payloads are back: `enum Node { Null, Number: f64 }`, built with
  `Node.Number(2.5)` and read only through `case`. The first variant has no payload,
  and explicit enum values stay removed.
- Linux debug builds report memory faults with a stack trace and exit 101.
- Debug builds report the source line of a failed runtime check.
- Breaking: float to integer `#cast` saturates on every target, and NaN gives 0.
  It was target-defined, and trapped on Wasm. `math.float_to_int_sat` is removed;
  use `#cast`.
- Breaking: std results use one shape. `std/errors` moves into `std/io`, effects
  report `io.Failure`, and parsers report the new `parse.Failure`. See
  `docs/migrations/result-shape.md`.
- Breaking: struct field defaults are removed. `struct S { n: i32 = 4 }` is now
  a compile error. Every struct starts from zeros on every path, so make zero a
  useful value, set the field in the literal, or use a named constant.
- Breaking: `distinct`, `packed` and `is` are always reserved. `stb_rect_pack`
  renames `Rectangle.packed` to `was_packed` and `Result.packed` to `count`.
- Breaking: a character literal with no expected type is now `u32`, never `u8`.
  It adapts to any integer type the value fits.
- Range loops accept a typed binding: `for i: i32 in -3..3`. Breaking: a range
  with two literal bounds and a negative one needs it. It no longer picks `isize`.
- Breaking: enum values and payloads are removed. Variants are always 0, 1, 2 in
  order. Use constants or a translation table for external numbers, and a struct
  with a `kind` field for sum types.
- Breaking: integer `+`, `-`, `*`, `<<` and negation wrap instead of panicking, and
  `#wrap` is removed. Shift counts are masked. `#cast` to an enum no longer checks
  the value; an exhaustive `case` still panics on a bad tag. Division checks stay.
  Use `math.add_overflows` and friends where overflow matters.
- Breaking: `pointer[..count]` is replaced by `#slice(pointer, count)`.
- New: `#offset(pointer, count)` and pointer ordering, for walking memory.
- New: pointer-free `union` types. `union` is now a reserved word.
- Breaking: `mem.append` never moves a list and panics at the end of its block.
  `mem.append_grow` keeps the old moving behavior; `mem.try_append` returns a stub.
- New: `std/enums`, `math.div_or_zero`, `math.rem_or_zero`.
- `dyn vet` reports unused locals and imports. `dyn vet --unsafe` lists unsafe operations,
  including size multiplication that can wrap.
- See `docs/migrations/prefreeze-language.md`.
- `ui.Style` no longer has built-in colors. Write
  `ui.Context{ style: ui.default_style }`; a zero style draws nothing.
- Zero is now the safe state for handles. `fs.File`, `net.Connection`,
  `net.Listener`, `signal.Watch` and `watch.Watcher` hold `0` when closed, so
  test `active` or `is_open`, not `descriptor == -1`.
- `capability.Directory` needs `active: true`. A zero value fails with EBADF
  instead of using file descriptor 0.
- `process.CaptureOptions`: a zero timeout now means infinite, not immediate.
  Set the new `no_wait` for an immediate timeout.
- `text.layout.Options`: `wrap` and `normalize` become `no_wrap` and
  `no_normalize`. Zero `tab_columns` means 4, as it does in the vendor layout,
  where zero `base` also means Auto.
- `harfbuzz.Options.item_length` applies only with `has_item_length: true`.
- `vulkan.open`: a zero limit selects the built-in limit.
- `timer.SysTick{}` no longer has a base. Use `&timer.systick`.
- `x509.View.path_length` is meaningful only when the new `has_path_length` is
  true. It was `-1` when absent.

## 0.1.0-preview.30

This release is source compatible with preview.29. No code migrations.

- "Unknown type in parameter" and "unknown type in global declaration"
  diagnostics now span the type itself (`*App`), not the `: ` before it.
  Editors underline the right text.
- The SDK ships GDB pretty-printers at `share/gdb/dyn.py`. They print strings
  and slices bounded by `len` (`"hey"`, `len 2 = {1, 2}`) instead of reading
  `data` as a NUL-terminated C string. Load them with
  `source <sdk>/share/gdb/dyn.py`; see `docs/guide/debugging.md`.

## 0.1.0-preview.29

This release is source compatible with preview.28. No code migrations.

- `fs.read_all` sizes its first allocation from the open file's reported
  length. Regular files are read into one exact allocation instead of growing
  geometrically, so earlier copies no longer stay pinned in the arena until
  the caller rewinds. Files that change length while being read, FIFOs and
  pseudo files that report zero still use the growing path.
- Linux arena blocks advise the kernel not to back their first 2 MiB with
  transparent huge pages. On systems with THP set to `always`, each small
  arena previously faulted a full 2 MiB page on first use; 32 small arenas
  now cost about 128 KiB resident instead of 64 MiB. Larger arenas still use
  huge pages past their first 2 MiB.
- `#syscall(28, ...)` (`madvise`) is mapped for AArch64 and RISC-V Linux
  targets.

## 0.1.0-preview.28

This release preserves preview.27's pointer-handle, chained arena API. Upgrade
the compiler, SDK, native adapters and editor integrations together.

- Imports remain module-wide. Identical imports across files are deduplicated;
  different aliases for one dependency no longer produce cross-file vet findings.
  Conflicting aliases and same-file duplicate diagnostics remain. Import path
  resolution is reused across repeated declarations.
- Reduced compiler allocations and repeated import work; parallelized frontend
  and backend passes. The language server reuses unchanged rewritten sources
  across edits. Compile-cost budgets now guard allocations and peak memory.
- Added fallible `mem.arena_try_create`, `arena_try_create_bounded` and
  `arena_try_push_uninit` using pointer handles. Fallible pushes and extension
  report Windows commitment failure without publishing a partial allocation.
- Added portable filesystem metadata, directory operations and file mappings;
  portable readiness queues, process signals and watchers; SIMD helpers and
  expanded media, serialization, cryptography and certificate APIs.
- Added `std/ui/box`: persistent keyed boxes, layout, animation, scrolling,
  virtual lists, keyboard focus, text selection and composed desktop widgets.
- Added TrueType font discovery, composite outlines, rasterization and optional
  HarfBuzz/FriBidi layout with grapheme wrapping, source-cluster queries and
  visual selection rectangles. Added batched OpenGL rendering.
- Expanded desktop window backends with ordered input, clipboard transfers,
  worker wake-ups, translated keys, IME composition, surrounding-text correction
  and portable native frontend controls. Wayland, X11, Win32 and Cocoa remain
  subject to the native qualification scope documented in the release evidence.
- Preserved preview.27's JSON/parser optimizations and shared-unwind fixes while
  integrating the development SDK. Added regression and native qualification
  coverage for the expanded APIs.

## 0.1.0-preview.27

Upgrade guide: [0.1.0-preview.27](docs/migrations/0.1.0-preview.27.md).

The preview.26 publication was cancelled before assets were published; upgrade
directly from preview.25 to preview.27. The earlier tag is retained for traceability.

- Fix Linux x86-64 shared-runtime linking when a module has no unwind table. Weak
  table boundaries resolve safely to zero; populated tables retain their range
  through image-base relocations in the built-in ELF linker.

- **Breaking arena API:** constructors return `*mem.Arena`, with the header in
  backing storage. Pass the pointer directly rather than `&arena`. Explicit
  `arena_create(0)` selects the target default; zero arena values no longer
  initialize themselves. Owned arenas chain blocks, while caller-buffer arenas
  stay fixed. Release invalidates an owned handle. The separate `GrowingArena`
  and `arena_take` APIs are removed. See [arena migration](docs/migrations/arena-handles-20261025.md).

- **Breaking syntax:** each statement starts on its own line; `a := 1 b := 2` and
  `defer { x() y() }` are syntax errors. Split them onto separate lines.
- **Breaking syntax:** `case` arms are no longer separated by commas. Delete the
  `,` after each arm's closing `}`.
- **Breaking syntax:** a function's name is its value. Write `write: buffer_write`
  instead of `write: &buffer_write`; `&function` is now an error.
- Literals that do not fit their context are compile errors, including `-1` for
  an unsigned type and inside generic instances. Integer literals work in float
  contexts when exact, so generic code can write `value < 0` and `x * 2` instead
  of `#cast(T, 0)` and `#cast(T, 2)`.
- Restored `dyn build --emit-ir` as versioned structural Dyn IR, with deterministic byte encoding and atomic `--output` files. This does not emit LLVM IR.
- Standard-library contract corrections: buffered I/O, INI and WebSocket state retain their first failure; zero SHA-256 contexts initialize lazily; failed Metadesk parses return the stub; sort searches return the input length on a miss.
- Breaking API migrations: flags parsing, regex compilation and thread creation take arenas first. Thread creation returns a stable arena-backed pointer. See [migration notes](docs/migrations/std-contracts-20261024.md). Flags, regex, URL, semver, PNG and QOI expose portable error categories and native error codes; codec payloads are under `value`. Remaining std migrations are tracked separately; these changes do not establish universal compliance.
- **Breaking:** DNS answer collections, complete HTTP exchanges/chunk decoding,
  process capture and AEAD outputs now use caller arenas. Capture limits are
  explicit policy. HTTP/WebSocket controls, TLS, terminal operations and
  capability reads return portable results; protocol diagnostics remain separate
  from native codes. Watchers retain terminal failures. Zero PRNG and HTTP worker
  states are safe, and worker startup takes an arena for stable thread nodes.
- **Breaking:** clock reads, sleep, deadlines, profiling completion and benchmark
  queries return structured failures; duplicate `try_*` clock names are removed.
  OS clock failures propagate through network waits and process capture. CSV,
  XML and TAR retain portable stream diagnostics. Text/HTML template exhaustion
  follows the arena panic contract.
- Trusted standard math calls use target-gated native instructions in tree,
  SSA and Wasm emission. Unsupported operations keep portable implementations.
  Native x86 optional instructions require CPU and OS capability checks.

- Expanded `std/math` with integer bit/overflow/saturating helpers, portable
  floating-point functions, concrete vectors, column-major matrices,
  quaternions and half-open ranges. Vector normalization widens intermediates;
  matrix inverses and fallible constructors return `{value, ok}`. Floating
  accuracy is checked by sampled host-libm comparisons and selected RV32/Thumb
  cases; these tests do not establish a global transcendental error bound.

- **Breaking:** `process.Options{}` is valid and inherits every stream.
  Streams are `process.Redirect` values made with `process.redirect(handle)`;
  `process.options()` is removed.
- `bytes/builder.Builder` keeps its first error in `error` and `fmt.Buffer`
  sets `failed`; later calls do nothing, so callers may check once at the end.
  `clear` resets both.
- A zeroed `watch.Watcher` is inactive and `close` leaves descriptor 0 alone.
- New `tools/std-lint.py`, run by the test suite, flags `_into` forms, size
  companions, out parameters and `-1` positions in std.
- **Breaking:** one result shape at the edges. Single-payload results name
  the payload `value`: `fs.FileResult`, `OffsetResult`, `ReadAllResult`,
  `PathResult`, `DirectoryResult`, `AtomicResult`; `net.ConnectionResult`,
  `ListenerResult`, `http.AcceptResult`; `process.SpawnResult`,
  `ArgumentsResult`; `testing.TemporaryResult`; `watch.OpenResult`; `zip`
  `EntryResult`, `ExtractResult`, `OpenResult`; DNS address results; `xml` and `ini`
  scanner results; `semver`, `template`, `der` and `certificate` results.
  Network, watch and temporary-directory results gain `kind`. Parser results
  use portable `kind`, native `error`, and byte `offset`. Module-specific parser
  diagnostics use `detail`; `ini` also retains its line number. JSON and Metadesk
  retain `root` and return their read-only stub on failure.
- **Breaking:** one way to produce variable-size data: the function takes
  `arena: *mem.Arena` first and returns the result in it. Removed the
  caller-buffer forms and size companions: `strings.clone_into`, `join_size`,
  `join_into`, `split_count`, `split_into`; codec `encoded_size` and
  `decoded_size`; `zstd.compress_into` and `decompress_into`; `tls`
  `*_create_into`; `c.string_from_arena` (now `string_from_bytes(arena,
  source)`). Converted to arena-first: `strings.replace`, `fmt` number
  formatting, hex/base32/base64 `encode` and `decode`, JSON `encode`,
  `encode_pretty` and `write_string`, `path` and `url` builders,
  `time.format_iso8601`, `debug.hexdump`, `flags.usage` and `completion`,
  Unicode `case_fold` and `normalize`, HTTP and WebSocket writers, DNS queries,
  `tls.certificate_subject` and `error_string`, `deflate.inflate` (new
  `gunzip`), `gzip.decompress`, `zip.extract`, `png` and `qoi` codecs,
  `pem.decode`, `process.environment`, `fs.read_link`, `fs.app_directory` and
  `testing.temporary_*`. Wrap fixed storage with `mem.arena_from_buffer`.
  Fixed-size results and streaming reads keep caller buffers. New
  `mem.trial_size` and `trial_next` for producers of unknown size.
- The 32-bit SSA backends now accept `main`'s call to the global initializer
  instead of falling back to the tree emitter.
- **Breaking:** positions are `usize` and a miss returns the length, which is
  always a safe slice bound: `bytes.find`, `find_byte`, `find_last`,
  `find_last_byte`, the `strings` wrappers and `search.find`. The compiler now
  rejects `x < 0` and `x >= 0` on unsigned values, which catches leftover `-1`
  checks.
- **Breaking:** typed reads. `strings.parse(T, text)`, `strings.parse_base(T,
  text, base)` and `strings.valid(T, text)` replace `parse_u64`, `parse_i64`,
  `parse_f64` and `parse_u64_base`; bad input gives zero. `json.get(T, value,
  key)` and `json.as(T, value)` read members as integers, floats, bools,
  strings or nested values.
- **Breaking:** JSON lookups return the read-only `json.nil_value` stub
  instead of nil, and a failed parse returns it as `root`. Kind zero is now
  `KindMissing`; the other kind constants moved up by one. `mdesk.nil_node` is a
  read-only constant.
- **Breaking:** results are returned, not written through out parameters:
  `bytes.split_next`, `strings.scan_until/scan_field/scan_line`,
  `text/scanner.next_line/next_field`, `utf8.next`, `utf8/utf16.codepoint_count`,
  the `decoded_size` functions, `time.parse_iso8601`, `terminal.read_state` and
  `terminal.raw`, and `ring.pop` return `{value, ok}`. `rand.below` returns the
  value and panics on an invalid limit. `path.Component.found` is now `ok`.
- **Breaking:** containers are intrusive. New `std/container/list` (stacks,
  queues, doubly linked lists, trees and free lists through `next`, `prev`,
  `first`, `last`, `parent` and `free_next`), `std/container/hash` (chained
  slot tables through `key`, `hash` and `hash_next`, with seeded SipHash-1-3)
  and `std/container/chunk` (chunk lists on a shared arena). `slot_map` now
  works on the caller's slot array through a `generation` field. Removed:
  `std/container/string_map`, `mem.Pool`, `mem.FreeList` and their functions.
  See `docs/migrations/containers.md`.
- **Breaking:** `mem.append(arena, &items, value)` replaces
  `mem.append(&items, &count, &arena, value)`. The slice must be the newest
  allocation in its arena. Appends extend it in place when possible, but move
  it when it outgrows a block; reacquire element pointers and views afterward.
  Appending after another allocation panics. New `mem.append_many`.
- Unknown field errors name the type and field: `Node has no field 'prev'`.
- **Breaking:** function types drop the `*`: write `fn(i32, i32) i32`, not
  `*fn(i32, i32) i32`. Parameters may be named for documentation:
  `fn(target: *Entity, damage: i32) bool`. `*fn(...)` now means a pointer to
  a function value. See `docs/migrations/function-types.md`.
- Taking the address of a constant gives a `*const T` into read-only data, so
  constants work as shared read-only stubs: `const nil_node: Node = Node{}`
  and `&nil_node`. Writing through it is a compile error.
- New experimental target `thumbv7em-none`: bare-metal images for Cortex-M7
  (Thumb-2, double-precision FPU, AAPCS with floating-point registers),
  tested on the QEMU `mps2-an500` board. It uses the same 32-bit model as
  `riscv32-none`. The runtime assembler and the ELF linker now handle Thumb
  code and Arm relocations. The value corpus of 3,249 cases matches x86-64
  Linux in debug and release builds (`just test-native-thumb`).
- New experimental target `riscv32-none`: 32-bit bare-metal images for the
  QEMU `virt` board (RV32GC, ILP32D). The native backend now handles 32-bit
  pointers and `usize`: 64-bit values use register pairs, and 64-bit division,
  checked multiplication and integer/float conversions call start-runtime
  helpers. The ELF linker reads ELF32 objects and writes ELF32 executables.
  The value corpus of 3,249 cases matches x86-64 Linux in debug and release
  builds (`tools/backend/bare-differential.py`).
- Importing a member of a module that has no source file for the target now
  reports the missing module once, instead of "imported member is missing".
- `std/strings`, `std/path`, `std/encoding`, `std/crypto/der`,
  `std/crypto/password`, `std/text/regex`, `std/net/http` and
  `std/net/websocket` no longer assume a 64-bit `usize`.
- `distinct`, `packed` and `is` are contextual keywords. They stay keywords at
  the start of `distinct type`, `packed struct` and a `case` type pattern, and
  are ordinary names everywhere else. `type` stays reserved.
- Type mismatch errors name the full types, for example
  `expected *u8, found *i32` instead of `expected pointer, found pointer`.
- `mem.append` grows the arena's newest allocation in place instead of copying,
  through the new `mem.arena_try_extend`. A slice built in a loop with nothing
  else allocated in between now costs its final size, not twice that.
- Legacy typed pools are superseded by the caller-owned intrusive containers
  described above; `mem.Pool` and `mem.FreeList` are removed.
- `tests/bare-metal.py` kills the QEMU process group on timeout. A trap raised
  while reporting a trap on `riscv64-none` exits with status 103 instead of
  trapping again.

- Every enum now needs a variant with value 0, so zeroed storage is always a
  valid variant. Enums such as `enum(u8) Op { Add = 1, Halt = 0xFF }` must add
  one, for example `None = 0`, and handle it in exhaustive `case` statements.
  An exhaustive `case` that sees an invalid tag now panics with `enum.tag.ok`
  instead of executing an illegal instruction.
- Documented binary operator precedence. Bitwise operators bind tighter than
  comparisons, unlike C.
- Handle cleanup now follows one convention: `close(&handle)` or
  `release(&handle)` takes a pointer and clears the handle. Renamed:
  `tls.config_destroy(c)` to `tls.config_release(&c)`,
  `tls.connection_destroy(c)` to `tls.connection_release(&c)`,
  `tls.certificate_free_owned(c)` to `tls.certificate_release(&c)`, and
  `dynlib.close(h)` now takes `&h`. `net.listener_close` and
  `net.connection_close` clear the descriptor even when close fails, so a
  reused descriptor is never closed twice. New `net.listener_take` and
  `net.connection_take`. `dyn vet` now also warns on copies of std handle
  structs.
- `net.Connection` and `net.Listener` gain an `active` field, so zeroed storage
  is a closed handle; closing one no longer closes descriptor 0 (stdin).
  Construct from a raw descriptor with `net.connection_from_descriptor` or
  `net.listener_from_descriptor` instead of a struct literal, and test
  `handle.active` instead of `handle.descriptor >= 0`.
- New `mem.try_push(T, &arena)` and `mem.try_push_array(T, &arena, count)`
  return nil or an empty slice instead of panicking when the arena is
  exhausted. The memory guide documents per-request budgets and that std never
  rewinds partial output on failure.
- New `mem.append(&items, &count, &arena, value)` grows any typed slice, and
  `slot_map` gains `init_for`, `insert_value` and `get_value` for typed records
  without casts. Generic structs remain deferred.
- `net.Result`, `dns.Result` and `watch.Result` gain a portable
  `kind: errors.Kind`, matching `fs`. New `net.error_kind(code)` maps a native
  socket error code. DNS NXDOMAIN reports `NotFound`.
- `dyn fmt` now owns indentation: two spaces per enclosing bracket, one extra
  level for a line continuing an expression, and closing brackets at their
  opener's level. Block comment interiors are untouched. Run `dyn fmt` once;
  `dyn fmt --check` reports code that only differs in indentation. All std,
  runtime and vendor modules are now formatted and checked in CI.
- Fixed two undefined-behaviour bugs found by the new `just sanitize-test`
  gate: formatting a file with no layout edits, and language-server import
  completion in a module with no other sources.
- Clearer diagnostics: `#reverse` outside a `for` iterable, and a type
  parameter written `$T` more than once in one signature.
- The language guide now defines assignment and literal evaluation order, what
  `string` guarantees about UTF-8 (nothing, without validation), and shallow
  `*const` with an example.

- Empty caller-buffer arenas and zero-capacity subarenas now remain fixed at
  zero capacity instead of silently allocating OS backing. Reset, rewind, and
  transfer preserve this mode. Release clears the descriptor to the lazy default;
  use `arena_from_buffer` again before reusing it under a fixed budget. `Arena`
  gains a `fixed_buffer` field; rebuild consumers rather than relying on its
  previous binary layout. Memory documentation now distinguishes fatal cleanup
  from retryable thread errors and accounts for zeroing and page commitment costs.

- **Breaking syntax change:** conversions now use `#cast(Type, value)` and
  `#bitcast(Type, value)`. The old prefix forms are rejected with a migration
  diagnostic. Conversion behavior is unchanged; the operand is evaluated once.
  Cast results support ordinary postfix operations. SDK sources, generators,
  examples, and language-server snippets use the new forms. See the
  [cast syntax migration](docs/migrations/cast-syntax.md).
- `http.serve_stream` and `http.serve_connection` now answer a malformed
  request with `400 Bad Request` and an oversized one with
  `413 Payload Too Large` before closing the connection. Before, the client
  saw the connection close with no reply.
- Fixed `http.receive` waiting for more input forever after a complete
  request head that does not parse. It now returns `ErrorKind.Invalid`.
- Added `tests/flagship-http`, a notes server on four worker threads using
  `Request.context` for its state, checked
  with concurrent keep-alive clients, pipelined requests and bad input.
- Added `tests/flagship-game`, a headless Breakout that renders every frame
  through a per-frame arena. The test checks that debug and release builds
  produce identical frames, that frames retain no memory, and that the game
  core builds for `wasm32-browser`, `aarch64-linux`, `x86_64-windows` and
  `aarch64-macos`.
- Added the experimental `riscv64-none` target: static bare-metal images for
  the QEMU `virt` board, with no operating system. Output goes to the board's
  UART, arenas take memory from a fixed region after the image, and a panic or
  a return from `main` ends QEMU with the program's exit status. `std/mem`,
  `std/io` and the modules built only on them work; modules that need an
  operating system do not. See [bare metal](docs/guide/bare-metal.md).
- The built-in ELF linker accepts a load address. Bare-metal images place code
  first at that address and do not load the ELF headers.
- `dyn docs` creates its temporary output in `TMPDIR` and reports when it
  cannot, instead of exiting silently.
- `just sanitize-test` instruments only the compiler, so C helpers the tests
  build no longer load the ASan runtime into Dyn programs.
- **Breaking:** fallible memory functions now all use the `try_` prefix, and
  the plain names panic, matching `arena_push` and `arena_try_push`:
  `growing_push` (was `growing_push_or_panic`) and `growing_try_push` (was
  `growing_push`), `growing_try_push_uninit` (was `growing_push_uninit`),
  `pool_acquire` / `pool_try_acquire`, and `free_list_alloc` /
  `free_list_try_alloc`. The `_or_panic` names are gone.
- Signed integers can index arrays and slices and bound slices, as in C, with
  the same bounds check: a negative index panics with `index.ok`. Types wider
  than `usize` (such as `i64` on 32-bit targets) still need `#cast`.
- Using a module with no source file for the target (for example `std/process`
  on `wasm32-wasi`) reports one error naming the module instead of an error
  for every missing name inside it.
- Added `std/mmio` for memory-mapped device registers: `load_u8` through
  `load_u64` and `store_u8` through `store_u64` take an address and perform
  exactly one access each, never removed, merged or cached by the compiler.
  Each access is one call into the runtime support object.
- HTTP handlers can reach application state without module globals:
  `http.Request` has a `context: rawptr` field, set by the new
  `http.serve_stream_context`, `http.serve_connection_context` and
  `concurrent.start_context`. The existing functions pass nil.
- Added a Dyn port of the fail-fast source parser in `tests/selfhost-parser`,
  the first self-hosting step. `tests/selfhost-parser.py` checks that it
  produces the same tree, node for node, as the C parser on every `.dyn` file
  in the repository and on generated broken and deeply nested inputs.

## 0.1.0-preview.25

- The compiler no longer uses Tree-sitter. Its handwritten parser handles every
  command and the language server, and source builds no longer need the
  Tree-sitter library or a grammar checkout. Editor highlighting still uses the
  separate `tree-sitter-dyn` grammar.
- LLVM is no longer a compiler dependency. Debug, release, browser Wasm and
  WASI builds use independent code generation and built-in linkers. The retained
  LLVM backend and C++ ThinLTO bridge are removed; `--backend llvm` now reports
  an error. Source builds require a C11 compiler and Python. Optional LLVM tools
  remain useful for validating exported assembly in tests.
- Release builds for x86-64 and AArch64 on Linux and macOS, RISC-V64 Linux and
  Windows x86-64 and ARM64 generate code through an SSA optimizer and register allocator.
  Typical loops run two to three times faster (more on RISC-V64) and binaries
  are about 30% smaller. Runtime checks, their order and their messages are
  unchanged. `DYN_NO_SSA=1` selects the previous code generator, and
  `--opt-remarks` reports functions that still use it.
- Small structs passed, returned and built as literals in release builds stay
  in registers instead of going through stack memory. Code that works on small
  structs runs faster, and binaries are about 3% smaller.
- Release builds unroll and jam loop nests that sum floating-point products,
  such as matrix multiply: two outer iterations share each inner loop. Results
  are bit-identical, and the matrix multiply benchmark runs twice as fast.
- Recursive functions that return `f(...) + x` on unsigned 64-bit integers, such
  as Fibonacci, loop on their last call instead of recursing. Overflow still
  panics with the same message.
- RISC-V64 release calls preserve structs split between the final argument
  register and the stack, including arguments following the struct.
- Default release builds inline small leaf functions inside loops. Argument
  evaluation, assignment targets, overflow checks and deferred cleanup retain
  their original behavior; constant data is shared instead of duplicated.
- On x86-64 Linux and macOS, unsigned recursive base cases can return before
  setting up a frame. Pure two-branch additive recurrences also specialize their
  first eight inputs when those results are proved non-overflowing.
- `--emit-ir` is removed; use `--emit-asm` to inspect generated code. The
  LLVM-syntax writer behind it was the last LLVM-shaped code in the compiler.
- Native targets include Linux x86-64, AArch64 and RISC-V64, macOS x86-64 and
  AArch64, and Windows x86-64 and ARM64. Runtime objects are generated directly,
  without a target assembler. macOS output carries an ad-hoc signature; Windows
  DLLs include base relocations and short-format import libraries.
- Release O3 adds direct-call inlining, integer local register allocation on
  x86-64/AArch64 Linux and macOS, and fixed-bound integer array SIMD loops using
  SSE2/NEON. Unsupported cases retain scalar code and stack storage. These
  improvements do not promise LLVM-equivalent performance on every workload.
  See the independent toolchain guide for exact limits and benchmark commands.
- Builds reuse complete executable cache entries. The removed ThinLTO pipeline
  no longer supplies per-module native cache reuse. `--no-cache` still forces
  rebuilding; `--no-lto` is accepted for command-line compatibility.
- ELF linking supports anonymous symbol visibility scripts, RUNPATH, x86-64
  lazy binding, and executable thread-local storage for supported x86-64 C
  object relocations. Large heap layouts no longer inherit the stack-frame
  size limit. These fixes support DNA's native dependencies.
- Syntax errors name the offending token and what was expected (for example
  `expected ')', found 'bar'` instead of `invalid syntax near 'ERROR'`). The
  parser resumes at the next statement or declaration and reports up to 20
  errors per file, in `dyn check`/`build`/`run` and in editors.
- Stricter syntax: errors in files whose `#target` excludes the current
  platform are now reported (they were ignored); NUL bytes anywhere and invalid
  UTF-8 in string or character literals are errors; string literals may not
  span lines. String literals containing `//` or `/*` (such as `"//x"`), which
  the grammar could reject, are accepted. The 1024-level nesting limit is
  measured on the new parser's tree and can be one level stricter.
- Language server: syntax diagnostics list every recovered error. Selection
  ranges skip redundant nested ranges, and completion inside partially written
  statements resolves more local and field types. Recovery from broken code is
  per statement, so a broken statement contributes nothing until it parses.

## 0.1.0-preview.24

Compatible with preview 23, except that calling `main` is now an error.
Checked arithmetic and runtime safety guarantees are unchanged.

- Debug builds on x86-64 Linux generate machine code directly instead of through
  LLVM: 3 to 10 times faster on generated 100k-line, 500k-line and 4,000-file
  projects. Executables keep the same runtime checks, panic traces and DWARF
  debugger information (lines, frames, parameters and typed locals). Programs the
  native code generator cannot handle fall back to LLVM automatically.
  `--backend llvm` restores the old behavior; `--backend native` makes a
  fallback an error. Debug builds for AArch64 Linux, AArch64 macOS and x86-64
  Windows use the same native code generator, and compilers on macOS and ARM
  Linux hosts include it. Release builds and Wasm still use LLVM. On macOS the
  object `<output>.dynnative.o` stays beside the executable so debuggers can
  read its DWARF. Windows debug builds carry DWARF for GDB and LLDB, as LLVM's
  Windows debug builds do, and unwind tables for every native function.
- Native debug information shows each local only within its scope, and payload
  enums as `tag` plus a `payload` union.
- The compiler parses sources with a handwritten parser, making `dyn check`
  about 1.9 times faster with 40% less peak memory on large projects. Files with
  syntax errors are still reported through the Tree-sitter grammar, so
  diagnostics are unchanged. Editors keep Tree-sitter.
- Float remainder (`%` on `f32`/`f64`) no longer needs libm: the runtime
  provides exact `fmod` and `fmodf`.
- Calling `main` is now a compile error (`entry function 'main' cannot be
  called`). It reran global initialization: debug builds overflowed the stack
  and release builds looped.

## 0.1.0-preview.23

Compatible with preview 22. Checked arithmetic and runtime safety guarantees are
unchanged.

- `dyn check` validates module references in parallel and avoids repeated
  lifetime-analysis work. When multiple modules contain invalid references,
  diagnostics now report all affected modules.
- Builds compute shared code-generation metadata once instead of repeating
  whole-program scans for each module. Constant-success safety guards no longer
  emit unnecessary branches.
- The pinned Tree-sitter grammar removes redundant expression, literal and
  statement wrapper nodes, reducing syntax-tree memory and conversion work.
  Tools that consume these nodes must update their queries; Dyn source syntax
  is unchanged.
- `--timings` includes peak memory after each phase.
- `tools/compare` provides repeatable compile-time, runtime and memory comparisons
  with Go, C and Odin, plus an HTML report generator.

## 0.1.0-preview.22

Breaking.

- `dyn vet DIR` checks a module and reports suspicious but valid code: copying
  an arena, and importing one module under two names. It exits 1 when it finds
  something. `check`, `build` and `run` now report errors only, and
  `--warnings-as-errors` and `--no-warnings` are removed; run `dyn vet` in CI
  instead. Language servers still show vet findings as warnings.
- The CSV, INI and XML scanners keep their first error in the scanner. After
  an error `next` returns `ok: false`, so loop until `ok` is false and then
  check `state.error` once. The per-item `error` fields are gone from
  `csv.Field`, `ini.Result`, `xml.Result` and `xml.Attribute`.
  - `csv.Scanner` and `csv.StreamScanner` gain `error`; `Scanner` also records
    `error_offset`. A stream read failure is `ErrorKind.Io`, with the system
    code in `system_error` (previously `error`).
  - `ini.next` skips a malformed line and keeps going. The scanner records the
    first error and its `error_line`, and counts all of them in `errors`.
    `ini.parse` still fails when any line is malformed.
  - `xml.StreamScanner` gains `error`; read failures are `ErrorKind.Io`
    instead of `Syntax`.

- Zero is initialization across std:
  - A zero `mem.Arena{}` reserves address space on its first push (64 GiB,
    4 MiB on wasm32), so it works without `arena_create`. Release it with
    `arena_release`.
  - A zero `GrowingArena` has no capacity limit. `growing_create_bounded(n, 0)`
    now means unbounded rather than "only zero-size pushes".
  - `text.Scanner` line and column are zero-based; add one for display.
  - `ini.Scanner.line` counts lines read (entry and error lines stay 1-based).
  - `csv.StreamScanner.pending` became `record_ended`.
  - `process.Options` still uses -1 for "inherit": 0 is a real descriptor.
    Build it with `process.options()`.

## 0.1.0-preview.21

Breaking.

- Arena pushes cannot fail. `mem.arena_push`, `arena_push_uninit` and
  `arena_push_array` return `*u8` and panic when a fixed arena is exhausted,
  like `mem.push`. `arena_push_or_panic` and `arena_push_uninit_or_panic` are
  removed; drop the suffix. `mem.arena_try_push` is the one push that reports
  exhaustion, for code with a strict budget.
- `strings.clone`, `join`, `split`, `format`, `format_arguments` and
  `list_join` return the bytes directly; `list_push` and `list_push_format`
  return nothing. A bad format template and an empty split separator panic.
  The caller-buffer forms (`clone_into`, `join_into`, `split_into`) keep their
  results.
- Arena-backed `builder.reserve`, string maps and `ini.parse` panic instead of
  reporting `Capacity` when their arena is exhausted, and `json`, `ini` and
  `string_map` drop their now-unused `ErrorKind.Capacity`.
- `#wrap(expression)`: integer `+`, `-`, `*`, unary `-` and `<<` written
  inside wrap around instead of panicking on overflow. Division and shift
  counts are still checked. Use it for hashes and random number generators.
- Enums take explicit values: `enum(u8) Op { Add = 1, Sub, Halt = 0xFF }`.
  Values are integer literals and must fit the tag type; a variant without a
  value is the previous one plus one. Enums with payloads keep implicit values.
- `#cast` converts a plain enum to an integer, and an integer to an enum. The
  integer-to-enum cast panics when the value is not one of the variants.
- `hash.hash64` is now 64-bit FNV-1a, so its values change.

## 0.1.0-preview.20

Compatible with preview 19.

- Fixes an intermittent crash in release builds: the optimizer pass that
  splits structs into separate values read freed memory, which LLVM builds
  with assertions reported as a `cast<PHINode>` failure.

## 0.1.0-preview.19

Breaking. See [`docs/migrations/0.1.0-preview.19.md`](docs/migrations/0.1.0-preview.19.md).

- Generic functions with `$T` type parameters. `std/mem`, `std/math` and
  `std/sort` use them: `mem.push(T, &arena)`, `mem.push_array`,
  `mem.clear`, `math.min`/`max`/`clamp`/`abs`/`narrow`, `sort.sort`.
- Allocation is arena-only. The allocator interface and the `#alloc*`
  builtins are removed.
- `mem.arena_create` reserves address space and panics instead of returning
  a result. Release, frames, sub-arenas, pools and free lists follow; Windows
  commits on demand.
- `#assert(condition, "message")` checks constants at compile time, and
  `#offsetof(Type, field)` gives a field's byte offset.
- `#load("file")` embeds a file's bytes as a string.
- `use "a" x, "b" y` imports several modules in one `use`.
- New std: `strings.format`, `strings.List`, `mem.Frames` and the
  Metadesk parser `std/encoding/mdesk`. `std/slice` is removed.

## 0.1.0-preview.18

- A mutable `*T` now converts to `rawptr` implicitly, like C's `void *`:
  `free(task)` replaces `free(#cast(rawptr) task)`. Existing casts still
  compile; delete them at your convenience. `rawptr` to `*T` and `*const T` to
  `rawptr` still require `#cast`.
- Faster `dyn check` and builds: modules are parsed in parallel and only once,
  builds analyze the program once instead of once per module, and large
  modules are compiled in parallel chunks. Debug builds emit less code for
  runtime checks.

## 0.1.0-preview.17

- Fix using `std/io` standard streams and `std/os/wasi` together: shared raw
  declarations prevent duplicate foreign symbols without changing public APIs.
- Fix debug builds where a hoisted stack slot retained another function's debug
  location and LLVM rejected the module.
- See the [migration guide](docs/migrations/0.1.0-preview.17.md) for standard
  stream replacements in older examples and explicit arena ownership transfer.

## 0.1.0-preview.16

This release changes allocation names and adds typed allocation. Follow the
[migration guide](docs/migrations/0.1.0-preview.16.md) before updating callers.

- Breaking local API cleanup: ordinary allocation builtins and arena operations
  return failure; `_or_panic` explicitly selects panic on failure. Existing callers,
  editor help, and examples are migrated. See the [memory guide](docs/guide/memory.md).
- Add fallible pool/free-list construction, allocator-output strings and INI
  parsing. Growing allocator callbacks no longer zero payloads redundantly.
- Keep lifetime diagnostics narrow. No borrow checker, ownership annotations,
  automatic reclamation, or implicit allocator is introduced.

- Add experimental primitive `Allocator`, fixed-callback construction, typed
  allocation builtins and `#AllocResult` with named `AllocError` categories.
  Fixed/growing arena adapters, reflection, editor support, failure tests, and
  design documentation accompany the feature.

`std/mem` adds binary byte units `KiB`, `MiB`, and `GiB`, plus
`size_for(count, element_size)`. Check the returned `ok` before using `bytes`:
overflow returns failure instead of trapping, and zero count or element size
succeeds with zero bytes. The result describes payload only, excluding alignment
padding and container metadata. Allocation naming changes are listed below.

Fixed-array types now accept integer constants and simple nonnegative constant
arithmetic, such as `[4 * mem.KiB]u8`, including imported constants. Runtime-sized
stack arrays remain unsupported. Constants needed by exported layouts and public constants are preserved
transitively in module interfaces, including dependencies from other files.
Unrelated private constants remain excluded.

`arena_push_array` checks count multiplication and performs zeroed aligned
allocation while retaining explicit element size, alignment, and pointer casts.
`arena_take` transfers a fixed-arena descriptor and clears the old slot. Direct
copies of known arena descriptors warn; use `--warnings-as-errors` for a hard gate
or `--no-warnings` to suppress these warnings. Existing reset diagnostics now also
recognize literal `arena_rewind(..., 0)`. These are narrow checks, not borrow checking.

Growth remains explicit. `growing_create_bounded` limits total requested backing
bytes, `growing_snapshot` reports retained storage, and `growing_trim` releases
empty blocks without invalidating live allocations. Reset still retains blocks.
Trim and release preserve remaining ownership after partial failure.

`dyn docs --json` adds `contracts` summaries sourced from labelled adjacent comments.
The schema remains version 1 with additive fields; full comments remain available.
The new [memory guide](docs/guide/memory-patterns.md) is exercised in debug and release
by `tests/documentation-examples.py`.

## 0.1.0-preview.15

`std/testing` imports work on macOS and Windows again: Linux-only temporary
directory and path helpers are isolated behind their target guard.

Release debug information now permits inlining. New opt-in `--cpu native`,
`--opt-level 3`, `--opt-remarks` and x86_64 Linux ThinLTO `--sample-profile`
controls support measured tuning; portable O2 remains the default. CPU features
and profile contents participate in cache identity.

The standard library adds prepared allocation-free linear-time byte search,
string-map reservation/clear and caller-owned sample statistics. Byte search
filters mismatching tails, large buffered writes avoid staging copies, and byte
builders extend the last arena buffer in place when possible. Existing storage,
overlap and failure contracts remain covered by regression tests.

`tools/performance-suite.py` records isolated cold, unchanged, novel-edit and
runtime samples with executable size and per-child memory measurements. See the
README for tuning, profiling and ownership contracts.

## 0.1.0-preview.13

### Reuse release-link optimization

On x86_64 Linux with LLD, release builds now emit real ThinLTO summaries and
module hashes. Previously, plain bitcode silently selected full LTO and repeated
whole-program optimization whenever linking ran. Native backend results now use
a periodically pruned cache; `--no-cache` bypasses it and `--jobs` limits backend
workers as well as frontend workers.

In a local LLVM 23 comparison on DNA, a cached relink fell from 4.50 seconds to
0.52 seconds. Cold builds and root-module edits still took about 6.4 seconds;
this change does not claim the same speedup for those workloads. Cache reuse and
dependency invalidation were also checked with LLVM/LLD 19.

Building the compiler from source now needs a C++ compiler and LLVM development
headers for the small ThinLTO writer. Packaged SDK users need no additional tools.

## 0.1.0-preview.12

### Compiler correctness and scaling

Bounds and overflow proofs now discard facts invalidated by branches, calls,
indirect writes, or loop-carried assignments, and respect the target pointer
width. Compound assignment evaluates its destination once. Floating-point
inequality handles NaN correctly. Forward global initializers and dependent
struct/enum layouts resolve in dependency order, and type-capacity overflow
reports an error instead of corrupting interned types.

Function/global lookup, module declaration lookup, source locations, and guard
propagation avoid repeated whole-program scans. Range-analysis scratch is scoped
to each function. String constants use bulk LLVM construction. Cache accounting
includes retained frontend storage and estimated syntax-tree storage; executable
cache keys include the selected runtime objects. LSP semantic tokens avoid
repeated expression scans and repeated UTF-16 prefix conversion.

### Reliable native deferred cleanup

Windows and macOS unwind state is isolated by thread. Panic unwinding restores
Windows XMM6–XMM15 and floating-point controls, and AArch64 d8–d15, so deferred
cleanup retains its floating-point values. Context sizes follow the target ABI;
Linux x64 keeps its existing 128-byte context.

### Standard library performance and fixes

Compiled regex matching uses an iterative machine with workspace independent of
input length. Streaming deflate uses circular history. String-map deletion closes
probe gaps, slot-map insertion skips the occupied prefix, and arena-backed pools
use optional occupancy bits for constant-time release. HTTP readers scan fragmented
headers and chunk framing incrementally. JSON output escapes control bytes, JSON
string decoding releases unused arena space, and decimal formatting avoids
rounding large integral doubles incorrectly.

**Regex migration.** `regex.Match` now includes `error: MatchError`, with `None`
and `Capacity` variants. Check `error` before treating `ok == false` as no match.
`find_compiled` uses 4096 `usize` workspace slots; larger programs should allocate
`match_workspace_size(program, capture_count)` slots and call
`find_compiled_workspace(program, text, captures, workspace)`. This API performs
no hidden allocation and clears captures on failure.

**Allocator and container layout.** `mem.FreeList` gains `occupied: []u8`, and
`slot_map.SlotMap` gains `next_free: usize`. Use their initializer functions rather
than depending on struct layout. Pool occupancy storage is optional: caller-buffer
and exact-capacity arena initialization retain their existing usable capacity and
linear validation fallback. Rebuild consumers that depend on these layouts.

The regression suite now covers allocation failures, compiler miscompilations,
cache retention, fragmented HTTP, regex capacity, pool ownership, deflate history,
and native unwind register preservation. Local Linux checks and cross-target ABI
harnesses pass; the release workflow separately requires native platform checks
and validated SDK packages before publication.

### Faster, private `memcpy`, `memmove` and `memset`

The runtime's `memcpy`, `memmove` and `memset` copied one byte at a time and
were exported from every executable. A program that also linked a C library and
shared libraries (SDL, FreeType, GPU drivers) replaced the C library's versions
for all of them. They now move eight bytes at a time, use `rep movsb`/`rep
stosb` for blocks of 512 bytes or more on x86-64, and have hidden visibility,
so each shared library keeps its C library's versions. No code changes are
needed. Projects that hid these symbols with a linker version script can keep
it; it is no longer required.

### Process exit runs C exit handlers

A program that links the C library now ends through its `exit`, so `atexit`
handlers run and buffered `printf`/`puts` output is flushed. Before, the
runtime exited with a raw syscall and output written to a pipe or file was
lost. Programs without the C library exit with `exit_group`, which also ends
other threads. `os.exit_process` in `std/os/linux` uses `exit_group` too; it
used to end only the calling thread.

### Dyn functions may share a name with an extern's C symbol

A Dyn function named like the C symbol of an extern in another file of the
same module, such as `pub fn free` next to `extern fn libc_free "free"`, failed
to link with an undefined `free.1`. The Dyn function now gets a private symbol
and both resolve.

### Global shadowing is checked in imported modules

A parameter named like a global was rejected in the root module but accepted
in imported modules. Both now report one error, "parameter has the name of a
global; shadowing is forbidden", without a follow-on "unknown name" for each
use. Rename the parameter if an imported module stops building.

### Numeric literals adopt the other operand's type on either side

A literal on the left of an operator defaulted to `i32`, so `8 + step` with
`step: u32` failed with mismatched types while `step + 8` built. The literal
now takes the other operand's type on either side, for arithmetic, bitwise and
comparison operators. Casts written to work around this can be removed.

### Hex literals containing `e` or `E` are integers

`0x1E1E2E`, `0xE` and any other hex literal with an `e` or `E` digit were read as
floating-point numbers, so `x: u32 = 0x1E` failed with "expected u32, found
f32". They are now integers like every other hex literal.

## 0.1.0-preview.11

### `#reverse` for-in loops

`#reverse` walks a range, array, or slice from its last value to its first:

```dyn
for i in #reverse(0..count) {   // count - 1, ..., 1, 0
  _ = values[i]
}
for i in #reverse(1..=count) {  // count, ..., 2, 1
  _ = i
}
for value in #reverse(values) { // last element first
  _ = value
}
for *item in #reverse(values) { // mutate from the end
  item.* += 1
}
```

- `#reverse` visits exactly the values of the forward loop, in the opposite
  order. `#reverse(0..0)` and `#reverse(5..2)` run no iterations.
- Unsigned bounds never wrap: `#reverse(0..=n)` stops after `0`.
- `#reverse` is valid only as a `for` iterable. `reverse` remains an ordinary
  name.
- A descending range such as `5..2` still runs no iterations. Use `#reverse`
  to count down.

**Migration.** Replace manual down-counters:

```dyn
i := count
for i > 0 {
  i -= 1
  work(i)
}
```

with `for i in #reverse(0..count) { work(i) }`. Convert only when `i -= 1` is
the first statement of the body, the body never assigns `i` or takes `&i`, and
`i` is not used after the loop. `continue` is safe here, because the manual loop
already decremented before it.

### Editor completion

Completion details for declarations with quoted text, such as
`extern fn poll "SDL_PollEvent"(...)`, no longer show doubled escapes.
`#reverse` appears in completion and has hover documentation.

## 0.1.0-preview.10

### Range for-in loops

`for` accepts an integer range after `in`:

```dyn
for i in 0..count {    // 0, 1, ..., count - 1
  _ = values[i]
}
for i in 1..=count {   // 1, 2, ..., count
  _ = i
}
```

- Both bounds share one integer type. A literal bound adapts to the other bound,
  so `0..count` has `count`'s type and `0..#len(values)` is `usize`.
- When both bounds are literals, the binding is `usize`, or `isize` if a bound
  is negative. `for i in 0..3 { values[i] }` indexes directly.
- Bounds evaluate once, first bound first. `5..2` runs no iterations.
- The binding is a copy. Assigning it inside the body does not change the
  iteration. `for *i in 0..n` is an error.
- `..=` may end at the type's maximum. `for b in 250..=top` with `top: u8 = 255`
  runs 6 times without overflow.
- Mixed bound types such as `u8..u32` are an error: "range bounds require the
  same integer type".

**Migration.** Replace manual counter loops:

```dyn
i: usize = 0
for i < count {
  work(i)
  i += 1
}
```

with:

```dyn
for i in 0..count {
  work(i)
}
```

Convert only when all of these hold, or behavior can change:

1. `i += 1` is the last statement of the body.
2. The body never assigns `i` or takes `&i`.
3. The body has no `continue`. In a manual loop `continue` skips the
   increment; in a range loop it advances to the next value.
4. `i` is not used after the loop. A range binding exists only inside the loop.
5. The body cannot change the end bound. The manual loop rereads `count` on
   every iteration; the range reads it once. Keep manual loops whose end is a
   field reached through a pointer, a global, or a local whose address is taken.

Loops that step by more than one, count down, or change the counter inside the
body stay as condition loops.

### Names are reusable after their scope ends

A local declared in a block or loop no longer reserves its name for the rest of
the function. Consecutive loops can each use `i` or `value`, and a name can be
declared again after an earlier block ends:

```dyn
for value in first {
  _ = value
}
for value in second {
  _ = value
}
```

Shadowing is still forbidden: a local cannot reuse the name of a visible local
or parameter, including an enclosing loop's binding.

**Migration.** Names such as `i2`, `index_b`, or `value_2` that only avoided the
old rule can go back to the natural name. Previously, redeclaring a name after
its block also reported a spurious `unknown name` at the redeclaration; that is
gone.

### Standard library

122 std counter loops now use range loops. No public API changed.

## 0.1.0-preview.9

### `dyn fmt` works on real modules and enforces layout

`dyn fmt DIR` used to run full semantic checks without loading imports, so any
module with `use` failed with "unknown name" errors. It now only requires every
file to parse, validates all files before writing any, and reports the first
syntax error per file.

`dyn fmt` and editor formatting now apply:

- One statement per line. `if ready { return }` becomes three lines, and
  `x := 1 y := 2` is split.
- One space after every comma: `add(4, 2)`, `[1, 2, 3]`. No space is added
  before a closing bracket or at a line end.
- LF line endings, no trailing spaces or tabs, and a final newline.

The formatter only inserts or removes whitespace between tokens, so it cannot
change behavior. Running it twice changes nothing.

**Migration.** `dyn fmt --check` now fails on code that passed on preview 8.
Run `dyn fmt DIR` for each module directory and commit the result
separately from other changes. Add `dyn fmt --check DIR` to CI. Write new code
in this layout: two-space indent, one statement per line, a space after commas,
`snake_case` functions and locals, and `PascalCase` types, enum variants, and
constants.

### Editor formatting

LSP formatting returns only the changed lines, returns no edits for an already
formatted or malformed document, and answers requests for unknown documents
with `null` instead of leaving the client waiting.

### Editor completion

Top-level completion no longer analyzes the whole project. A completion request
queued behind edits is answered before project-wide diagnostics run.

### Building the compiler

These affect only people building `dyn` from source:

- `tools/build.py` compiles one object per source file in parallel. Set the
  worker count with `JOBS=n` or `--jobs n`.
- Linker flags in `CPPFLAGS` (`-L`, `-l`, `-Wl,`) are passed to the link step
  only.
- The WASI runtime objects use the `wasm32-wasip1` target.

### Standard library

std was reformatted with the new layout rules. No public API changed.
