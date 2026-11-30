# Compatibility and support policy

Dyn is pre-1.0. Source and standard-library compatibility may change, but changes must be recorded
in release notes and accompanied by migrations for shipped examples and tests. Core syntax should
be frozen during a release cycle; experimental APIs must not be presented as stable.

An experimental std or vendor API is marked in its source: its doc comment starts with
`Experimental:`, so `dyn docs` and the [std index](std-index.md) show the word first. Such an
API is outside the freeze and may change in any release, with a changelog entry. Today that is
HTTP/3 in `std/net/http/evented` (`http3`, `Quic`); the experimental compact JSON reader,
`heap/encoding/json/read`, was removed before the freeze.

## Language freeze

The language is frozen as of the 2026-11-13 standardization
([migration](../migrations/standard-20261113.md)). Until the self-hosted
compiler's stage 0, no syntax or language rule changes: the grammar, the
builtins, the conversion rules, generics and the error model stay as written in
the [language reference](language.md). Bug fixes that make the compiler match
that reference, better diagnostics, and standard-library growth continue.
Reopening the freeze takes an explicit decision recorded in the changelog.

Linux x86-64 is the primary target. The [support scope](../internals/release.md#support-scope)
table is the authoritative list of targets and their status. A target leaves
experimental status only after its native release gates record passing results;
configured CI jobs alone are not evidence.
Unsupported names and incomplete executable links are rejected rather than
silently producing partial programs. Stable C interoperation means the documented ABI
for that target, not a cross-platform ABI promise.

Within one release line:

- patch releases fix defects without intentional source breakage;
- minor releases may add APIs and may make announced pre-1.0 corrections;
- removed APIs receive a release-note entry and repository-wide migration;
- debug diagnostics may improve, while release correctness semantics remain unchanged.

Releases should pass the C-compiler test/sanitizer matrix, deterministic clean rebuild checks,
integration projects, and the performance suite. A benchmark regression is evidence to investigate,
not by itself a correctness failure; accepted changes document their cause.
# Validation status

CI gates C bootstrap compiler with ordinary and sanitizer tests, relocated SDK
installation, deterministic release checks, malformed-input smoke tests, application
integration, and informational matched-Clang benchmarks. Benchmark numbers are not
portable pass/fail thresholds across shared CI hardware.

Long-duration production evidence remains maturity work; local validation does not establish it.

The authoritative current scope is [release checklist](../internals/release.md).

## Compatibility boundaries

| Surface | Policy before 1.0 | Required change evidence |
| --- | --- | --- |
| Syntax and semantics | Freeze within a release cycle; reject unsupported syntax consistently in compiler, grammar and editor. | Positive/negative fixtures, debug/release agreement, release note and migrated examples. |
| Public std/vendor APIs | Source compatibility within patch releases; announced pre-1.0 corrections may occur in a minor release. | Updated source contracts, reference generation, migrated repository clients and behavioral regression. |
| `.dynmi` interfaces and caches | Private, disposable implementation artifacts, not distribution formats. | Schema/version validation, epoch bump for semantic incompatibility, stale-cache rejection/rebuild. |
| Dyn objects/shared libraries | Compiler-version and target specific; no development binary ABI promise. | Rebuild every linked Dyn consumer/provider together; ABI probes for lowering changes. |
| C ABI | Selected target ABI for the documented C-compatible subset. | C header layout checks and bidirectional call probes on each target; provider version recorded. |
| LSP/diagnostics | JSON-RPC IDs and protocol shapes preserved; wording may improve. | Cancellation, edit recovery, diagnostic range and completion regressions. |

Serialized interface format has its own version; the frontend/cache epoch is
centralized as `DYN_FRONTEND_VERSION` in `src/dyn.h`. A compiler upgrade
invalidates compiler-keyed object caches too. Never ship `.dynmi` or
cached objects as a stable SDK interchange format.

Every intentional break records old/new usage, affected versions, storage/lifetime
changes and migration tests in release notes. Experimental target support does
not become stable merely because a cross-linked artifact exists.

Upgrade notes for each release are in the [changelog](../../CHANGELOG.md), with
longer guides under [migrations](../migrations/).

## Moving std modules

A std or vendor module that moves, merges into another or is removed keeps a
row in the compiler's tables, so code written against the old layout gets an
error that names the replacement, and `dyn fix` migrates what is mechanical:

| Change | Table row | `check` says | `dyn fix` |
| --- | --- | --- | --- |
| Module moved, or merged into one whose members keep their names | `src/removed_modules.inc`: `{"std/old", "std/new", hint}` | `module 'std/old' moved to 'std/new'` | Rewrites the `use` path. When the last segment changes it writes the old name as an alias (`use text "heap/unicode"`), so the file's references are unchanged; an alias already written stays |
| Module removed or split | `{"std/old", NULL, "use std/a or std/b"}` | `module 'std/old' was removed: use std/a or std/b` | Nothing while the module is still named; its members get the rows below. Deletes the `use` once nothing names it |
| Member moved to another module, same arguments | `src/removed_api.inc` `moved_apis`: `{"std/old", "member", "std/new", "name", true, NULL}` | `'old.member' moved to std/new: write new.name` | Rewrites `old.member` to `new.name` and adds `use "std/new"` when the file lacks it; a hint only if that name already means something else in the file |
| Member moved, arguments differ | `{..., false, "how the call changes"}` | `'old.member' moved to std/new as new.name: how the call changes` | Nothing |
| Member renamed in its module, or removed | `removed_apis` (`rename` for a same-argument rename) | `'old.member' was removed: hint` | Applies the rename |
| Call changed shape (a builtin, another member or a field read replaces it) | `pattern_apis`: `{"core/math", "wrapping_add", 2, "#wrapping($(1) + $(2))", hint}`; `$1`..`$9` are the arguments, `$(1)` one in parentheses when it is an operation, `$T` the type argument, `$Q` the module's name as written, `$&1` an argument without its `&`; a sixth field names a module for `$M`, whose `use` the fix adds | `'math.wrapping_add' was removed: hint` | Rewrites the call when it has that many arguments |
| Struct field or enum variant renamed | `src/renamed_members.inc`: `{"heap/text/mdesk", "Kind", "Nil", "Missing", true}` (`false` for a field) | `variant 'Nil' of Kind was renamed 'Missing'` | Writes the new name, in reads, struct literals, `Enum.V` and `.V` |
| A call stops failing or returning a value | none: the type says so | `'catch' requires a fallible expression`; `_ = f()` of a void call still compiles | Deletes the `try`, the `catch` clause or the `_ = ` |

`dyn fix` also writes `Enum.Variant` as `.Variant` wherever exactly that enum
is expected (rule 5), so a program keeps one spelling. `check` never reports
it, since both spellings are valid, and `dyn fix` migrates `*_test.dyn` files
with the rest of the module. `dyn fix --targets LIST` or `--all-targets`
migrates the files other targets keep (`#target(kernel: windows)`) in the
same run.

The change that moves a module adds its rows, records the move in the
changelog with the old and new paths, and runs `dyn fix` over the repository's
own examples and tests. A row is consulted only when the old path no longer
resolves, so rows are added together with the move itself. The language server
reports the same errors and offers each fix as one quick fix.
