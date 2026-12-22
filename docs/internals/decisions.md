# Settled design decisions

- Compiler hosting and generated-code targets are separate support claims. See
  [releasing](release.md) for the supported scope.
- SDK archives contain the compiler, standard-library sources and runtime objects.
  Packages bundle no LLVM, LLD, or C++ libraries.
- The compiler's handwritten parser (`src/parser.c`) defines Dyn syntax.
  `tree-sitter-dyn` serves editor highlighting and must accept the same syntax;
  editor packages pin its revision in `dyn-editors`.
- Directory builds output directory basename into command working directory; `--output`
  overrides. Existing output is atomically replaced without embedded compiler marker.
- Debug default. SDK ships standard-library source plus prebuilt platform runtime objects.
- C bootstrap uses strict C11 and compiles one object per source file, in parallel.
- Independent emission is the only backend in debug and release. External LLVM
  tools serve only as optional format-validation oracles in tests.
- Executable builds use a content-keyed, artifact-verifying sidecar cache; `--no-cache` bypasses it.
  Source diagnostics use byte spans internally and 1-based Unicode
  columns when rendered.
- One declaration namespace per module. Fields and enum variants have scoped namespaces.
- Duplicate canonical imports under different aliases warn; identical alias collides.
- AST is data-oriented, ID-based, arena-backed, span-preserving, and trivia-free.
- Successful `check` prints `ok`; diagnostics use stderr. Tagged release builds
  embed their version; ordinary development builds default to `0.1.0-dev`.
- `dyn help` lists the implemented commands. Declaration lookup and semantic
  project queries have distinct contracts; see [tools](../guide/tools.md).
- Linux core owns `_start` and does not require libc in produced empty executable.
- Bare expressions are not statements. Function calls may stand alone as call statements.
- Functions support explicit void `return`.

## Change criteria

Keep allocation, storage ownership, errors and operation costs visible. Borrowed
pointers and slices do not extend backing-storage lifetime. Expected failure uses
ordinary values; panic is reserved for documented invariant failures or explicitly
infallible convenience forms.

Language and SDK additions should remove concrete caller complexity. Prefer a
small module interface that owns useful behavior over aliases or forwarding layers.
Before adding syntax, check whether existing constructs express the operation.
Require matching contracts and meaningful conformance, negative, integration or
performance checks for the behavior being changed.

Prefer explicit forms over implicit magic: no hidden allocation, no local type
aliases, and explicit `#cast` for narrowing conversions. Make the zero value of
every type useful, and handle expected errors explicitly via `T!E`, `try`, and
`catch`.

## Ledger, 2026-11

Decisions the project owner approved, with dates. A language feature that is not
listed here or in the guide was never approved and is a candidate for removal.

Goal (2026-11-15): Dyn is simple, clean, fast and fun to write. It has only the
features real code needs and a large standard library. Std, core and heap are
ordinary Dyn code: the compiler never treats code differently by its name or path.

- 2026-11-15: enums with payloads, `distinct type`, `packed struct`, `#reverse`,
  generic structs and generic enums stay. `#assert` stays for compile-time checks;
  run-time `assert` is a std function built on `#panic`.
- 2026-11-15: no `var`/`const` split, no immutability by default, parameters are
  mutable copies, `*const` and `[]const` are shallow.
- 2026-11-15: errors are state on the object (`x.failed`, `x.failure`), checked once
  where it matters. No error values checked after every call, no errno, no try/catch.
- 2026-11-15: arenas are the memory model, with a short interface and a replaceable
  block source. Std splits into core (no OS, no memory source), heap and std.
- 2026-11-15: the builtin list holds only what the compiler must provide.
- 2026-11-16: overflow checks are opt-in (`--check-overflow`) and also check SDK std,
  which must pass with them on.
- 2026-11-16: `&T{...}` is allowed; `x & M` and unsigned `x >> k` narrow without a cast.
- 2026-11-16: `#sqrt`, `#floor`, `#ceil`, `#trunc`, `#round`, `#fma`: builtins are fine
  when they map to a hardware instruction.
- 2026-11-16: `#init(p)` makes a fresh value of any type.
- 2026-11-16: format templates are library code; structs print at run time; `dyn vet`
  checks literal templates.
- 2026-11-16: handles are plain values, closed once; `dyn vet` catches a copy closed twice.
- 2026-11-16: removed: labeled loops, `for *const`, `#load`, `#instance`, `#offset`,
  `#offsetof` (field offsets come from `TypeMember.offset`), `#max`/`#min`,
  exhaustiveness proved by integer ranges, panic unwinding through caller frames
  (`panic.set_handler` stays).
- 2026-11-16: added: `#step(range, n)`; target-typed arithmetic (an expression
  computes in its widest type, including the type it is stored into); signed and
  unsigned comparison compares values correctly; `x % n` narrows; generic inference
  uses the ordinary conversion rules. Pointer `<` stays.
- 2026-11-16: not added: a variable in the `for` header, `#bitfield`. Deferred: `#soa`.
- 2026-11-29: the pre-freeze cleanup reopens the 2026-11-13 freeze once
  ([migration](../migrations/prefreeze-cleanup.md)); the freeze resumes after it.
  - `.Variant` stays (rule 5, approved 2026-11-26). `dyn fix` writes `Enum.V` as
    `.V` wherever exactly that enum is expected, so code has one spelling.
  - `#offsetof` stays: an `#asm` operand needs a field offset by name as a
    constant, which `TypeMember.value` (by index) cannot give. This reverses the
    2026-11-16 removal. Labeled `break`/`continue`, `#load` and `#max`/`#min`
    stay as well; the 2026-11-16 list of removals is void for them.
  - `#step` is removed (it was added 2026-11-16 and had no real use).
  - A range of two literals counts in `usize` (rule 8), so `for i in 0..3 { xs[i] }`
    indexes without a cast.
  - `union` is a reserved word only; the pointer-free union of 2026-11-03 was cut.
  - `catch` blocks do not yield a value. Optional lookups get `X_or(..., fallback)`
    library functions (`http.form_or`) instead of a value-yielding catch.
  - Removed: the `str` alias, `pub fn main`, several modules in one `use`.
  - Reserved: the ten 128-bit vector names `u8x16` … `f64x2`, so vector types can
    come later without breaking code. No vector types before the freeze.
  - `TypeInfo` gains `signed` and `underlying_id` and loses `member_count`,
    `parameter_count` and `result_id`; `TypeKind` gains `Rawptr` and `Any`.
  - DCF has no unit literals. Key names carry units (`stack_bytes`,
    `timeout_ms`); `bytes` and `duration` schema types may come later; typed
    literals in the syntax, never.
- 2026-12-01: language ergonomics and pure 3-layer standard library split:
  - Error handling uses `T!E` error unions with `fail`, `try`, `catch`, and
    `errdefer` (superseding the 2026-11-15 state-only error note).
  - Pure 3-layer stdlib: `core/` needs neither an arena nor an OS (`core/io`
    stream seam & `IoErr`, `core/fmt` buffer formatting, `core/bufio`,
    `core/log`, `core/html`, `core/encoding/csv`, `core/archive/tar`,
    `core/bytes.glob_match`), `heap/` takes an arena (`heap/strings.format_*`),
    and `std/` needs an OS (`std/console` owns `print`, `println`, `eprint`,
    `eprintln`, `stdin`, `stdout`, `stderr`).
  - Enum matching ergonomics: unit-variant equality (`x == .NotFound`,
    `x != .End`) on payload enums; payload-binding `==` in `if`/`else if`/`for`
    conditions including `&&` guard chains (`if tok == .Name(n) && ...`); and
    braceless single-statement `case` arms (`pattern => stmt`).
  - Format templates support `{X}` uppercase hex and width/zero-pad/precision
    specifiers (`{:8}`, `{:04}`, `{:08x}`, `{:08X}`, `{:.2}`).
- 2026-12-03: format templates are checked when they compile. A string literal
  right before a `...any` pack is a template by shape; `dyn check` rejects an
  unknown spec, a lone brace, a hole count that differs from the values, and a
  spec the value's type cannot take (precision on text is an error, not a
  truncation). `{:<N}` and `{:>N}` align any value; by default numbers go
  right and everything else left, as in Rust and Python. Enums with a payload
  print `Variant(payload)` and an error union the member it holds, through
  `TypeInfo`; `element_id` of an enum is its tag type.
- 2026-12-03 (later): the template check moves back to `dyn vet`, like Go vet's
  printf check: it applies to calls of template functions, those that hand a
  `[]const u8` parameter to `fmt.template_piece` or pass their template and
  values on to one, inferred across modules. `exec(db, "... (?, ?)", a, b)`
  and `log("login", id)` are never checked; `html.print`, whose holes are only
  `{}`, is not a template function. At run time a mismatch prints a marker
  that starts with `{!` and says why, like Go's `%!d(MISSING)`: `{!missing}`,
  `{!extra: 42}`, `{!bad spec ':<x10': 3.5}`, `{!spec ':.2' on text: hi}`,
  `{!no text: *Node}`. `strings.format` returns the marked text instead of
  panicking.
- 2026-12-22: two-root SDK, statement-only control flow, iterator/handle
  unification, and small `T!E` register returns:
  - Collapsed `heap/` into `core/`, leaving two SDK roots: `core/` (OS-free;
    functions that allocate declare `in region`, working on hosted and
    bare-metal targets alike) and `std/` (requires an OS or browser). Removed
    `heap/errors` in favor of plain `T!E` error enums and unions.
  - Removed expression `if`/`case` and `break value`: `if` and `case` are
    statements only. `catch fallback` supplies a default value and
    `catch err { ... }` handles failure in a block (requiring control-flow exit
    `return`, `fail`, `break`, `continue`, or `#panic` on value-returning
    calls).
  - Kept paren-free error unions (`T!A | B`, with `T!(A | B)` optional) and
    contextual `.Variant` / `.{ field: value }` shorthands.
  - Unified iterators onto Design 2: `next(&it)` returns `bool` (or `bool!E`
    when advancing can fail) and stores the current element in `it.item`.
  - Migrated `core/container/{list,chain,slot_map,chunk}` stub/sentinel lookups
    to `*T!`.
  - Made OS resource handles (`fs.File`, `fs.Directory`, `net.Connection`,
    `net.Listener`, `process.Child`, `process.Pipe`, etc.) `nocopy struct`
    values closed with explicit `defer` (moved explicitly via `#take(&h)`),
    turning accidental double-close copies into compile errors (superseding the
    2026-11-16 plain-value handle note).
  - Small `T!E` results (`<= 24 B`) return in 1–3 general-purpose registers on
    64-bit targets (`x86-64`, `AArch64`, `RV64`) instead of using an indirect
    hidden return slot.
