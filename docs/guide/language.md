# Dyn language reference

This page defines the language as the compiler implements it. For how to write
Dyn well, read [idiomatic Dyn](idiomatic-dyn.md) first.

## Modules and entry points

A directory is one module; its immediate `.dyn` files share one namespace. Files are
sorted canonically for deterministic processing. `dyn build DIR` requires `DIR/main.dyn`
containing `fn main()`, which is never `pub`. `fn main() i32` returns the process exit code; plain
`fn main()` exits 0; and `fn main()` may also return `!E`, `!`, or `i32!E` (printing the error and
exiting non-zero on failure). `main` takes no parameters, so nothing runs before its first line; for the
arguments, call `process.start()` yourself (the returned `Program` owns its `mem: region` and
auto-releases when `main` returns).
`dyn check` also accepts library modules.

```dyn
use "std/console"
use "std/process"

fn main() i32 {
  program := process.start()
  if program.args.len > 1 {
    console.println("hello {}", program.args[1])
  } else {
    console.println("hello world")
  }
  return 0
}
```

Compiler resource contract currently limits one source file to 64 MiB, one module to 4096 source
files, one merged module to 256 MiB, and syntax nesting to 1024 levels. Exceeding a limit is a diagnostic, not an allocation
failure or compiler crash.

`use "std/terminal"` binds `terminal`; `use raw_io "core/io"` binds `raw_io`. Each `use` imports
one module, on its own line. An alias always comes before its path; `as` is invalid. Relative
imports use `./` or `../` but cannot escape project root. Other paths resolve from project
root; `core/`, `std/` and `vendor/` resolve only inside the SDK (`core/` is OS-free and works on
embedded/bare-metal, with allocating functions declaring `in region`; `std/` needs an OS or
browser; `vendor/` wraps optional native libraries; there is no `heap/` root). Third-party libraries
are copied into the project (see [style](style.md#third-party-code)) and must use
relative paths for their own modules. `DYN_SDK` may name an SDK root containing
the `core/`, `std/` and `vendor/` roots, which is useful for SDK development and alternate installations.
Import paths are canonicalized. Declarations across
same module see each other regardless of file/source order. `pub` controls imported access.
Imported functions and types must currently be module-qualified; imports never inject names into
the local namespace. Qualified enum construction and patterns use `module.Enum.Variant`, or the
`.Variant` shorthand where one enum type is expected; struct literals similarly accept
`.{ field: value }` when the struct type is known (`dyn fix` normalizes both; see
[values and types](#values-and-types)).

Top-level variable syntax also declares globals. Globals are zero-initialized before optional
runtime initialization and may be mutated; imported globals require `pub` and qualified access.
Constants require compile-time expressions and cannot be assigned after declaration. An inferred
constant built only from literals and other such constants, `const LIMIT := 64` or
`const MASK := 1 << 12`, adapts to each use like a literal: it fits a `u8`, a `u64` or an `f64`
where one is expected, a value that does not fit is an error at that use, and with no expected
type it is `i32`. A constant with an explicit type, `const LIMIT: u8 = 64`, has that type.
`const` initializers and `#assert` also evaluate bounded calls to pure Dyn functions at compile time
(covering scalars, fixed arrays, structs, enums, loops, and branches, with no pointers, regions,
mutable globals, or I/O) for lookup tables and derived constants.
Fixed-array lengths accept integer literals, integer constants, parentheses, and
nonnegative integer arithmetic. Runtime values and calls are not allowed in array
lengths. See [memory patterns](memory-patterns.md) for supported
operators, evaluation limits, and runnable examples.
Runtime initializers execute once before `main`, after every initializer they reference. Ordering
between otherwise independent globals is deterministic canonical module/source order but programs
must not use that order as synchronization or as an implicit dependency. Cycles are rejected.

Function types are written `fn(ParamTypes) Result` (or `fn(ParamTypes) Result in region` for
functions that allocate in the caller's active `region`); omitted result means `void`. A function
value is a code pointer, so there is no `*`; `*fn(...)` is a pointer to a function value.
Parameters may be named for documentation, as in `fn(target: *Entity, damage: i32) bool`; the
names do not affect the type. A function's name is its value: write `step: fn(u64) u64 = keeper`;
`&keeper` is an error. Non-capturing inline function literals (`fn(a: i32, b: i32) bool { return a < b }`,
optionally with `in region`) produce plain function values with zero allocation and cannot capture
enclosing locals. Function pointers may be copied, stored in aggregates, and called with
ordinary call syntax. Signature mismatches are errors, and calling `nil` traps at runtime.

Foreign declarations use `extern fn local_name "link_symbol"(parameters) Result` and have no
body. Calls are statically type-checked like Dyn calls, while the explicit string names the linker
symbol and remains stable through module qualification. Link objects or archives are supplied with
repeatable `--link PATH`; ordinary programs acquire no foreign runtime dependency. Packages in the
`vendor/` collection declare their own native-library dependencies, so importing one may add its
documented runtime dependency automatically.
Foreign data uses `extern local_name "link_symbol": Type`. It names existing mutable native
storage, performs no initialization, and transfers no ownership.

`export fn local_name "link_symbol"(parameters) Result { body }` is the mirror of `extern fn`: a
Dyn function that assembly, C or a loader calls by that exact symbol. Dyn code calls it by its
local name. The symbol is global and always emitted, even when nothing in Dyn calls it or every
call is inlined. Parameters and result must be C boundary types (no slices, `str`, `any`,
arrays, failure results, variadics or type parameters). Two exports of one symbol, an export
whose symbol an `extern` also declares, symbols starting with `dyn_`, `main`/`_start`, and
symbols containing `.` (the form of Dyn's own function symbols) are compile errors. `export`
is a declaration keyword, like `extern`.

Foreign declarations may end their parameter list with `...` for C ABI variadics. Calls require
all fixed parameters, apply C default promotions (`f32` and integer types narrower than 32 bits),
and otherwise accept only integers, `f64`, or pointers as variadic arguments. Taking a foreign
variadic function's address preserves that ABI and the same checks at indirect calls. Native
variadic function pointers remain unsupported because their borrowed-pack ABI differs. A Dyn
function declares a named final pack as `name: ...T`; in its
body that name is a borrowed `[]T`. Calls may supply zero or more trailing values. Typed packs apply
ordinary lossless conversion to `T`; `...any` preserves each concrete argument type for type cases.
Compiler-created pack/value storage lives in the caller stack frame, so the slice cannot outlive the
call and adds no heap allocation. The named pack is the only native variadic source interface.

`any` has the two-word representation `{type identity, data pointer}`. Boxing places a copy of the
source value in current stack storage and the `any` points to that copy. Copying an `any` is shallow: it
copies both words, not the referenced value. Globals and direct function results of type `any` are
rejected, and the compiler also rejects returning a locally-boxed `any` (directly or inside a struct/array/enum),
storing one in a global, pushing/setting one into an outer container, or retaining one via `#meta(mem.Tie*)` / thread spawn.
Type cases are the only checked unboxing operation.

## Generic functions

A function, struct or enum takes type parameters in angle brackets after its name:

```dyn
fn max<T>(a: T, b: T) T {
  if a > b { return a }
  return b
}

fn first<T>(items: []T) T {
  return items[0]
}
```

A call infers the type arguments from its arguments when every type parameter appears in a
parameter's type: `max(x, y)`, `sort.sort(values)`. When the arguments give a type parameter
different types, it becomes the one the others convert to without loss: `max(x, y)` with `x: i32`
and `y: i64` is the `i64` instance, and an `i32` beside an `f64` gives `f64`. Types with no lossless
meeting are an error naming both, as `max(a, b)` with `a: i64` and `b: u64` reports
``T is i64 from `a`, but this argument makes it u64``; cast one argument. A type parameter an earlier
parameter fixes exactly, as `items: *pool.Pool<T>` does, or one written explicitly, does not widen. A
number literal or `nil` takes the type the other arguments give, so
`thread.spawn_shared(worker, nil, thread.SpawnOptions{ stack: stack })` infers `S` from `worker`. When a type parameter appears
only in the result or the body, the call writes the arguments: `pool.make<Enemy>(64)`,
`size<u8>()`. Explicit arguments are always allowed, as in `max<i64>(1, 2)`.

Each distinct set of type arguments makes one instance, and the compiler checks each instance's
body as ordinary code: a body that is invalid for a type is an error at the call that created the
instance. There are no traits, interfaces, operator overloading, or macros,
and types are inferred only from arguments, never from the expected result, with one exception
below. The [generics design](../internals/generics-design.md) records the rules and what is
deliberately left out.

A generic function used as a value names its instance: `hash := key_hash<u32>`. Where a function
type is expected, the instance comes from that type instead: with
`fn key_hash<K>(seed: u64, key: K) u64`, `hash: fn(u64, u32) u64 = key_hash` is the `u32`
instance, and so is passing `key_hash` to a parameter of that type. A call `f(...)` always runs
the function.

`#case T` chooses code by type, at compile time, inside a generic body. Its arms are types and `_`;
only the matching arm is compiled for an instance, so the other arms may use operations that type
does not have:

```dyn
fn width<T>() usize {
  #case T {
    u8 => { return 1 }
    u16 => { return 2 }
    _ => { return #typeof(T).size }
  }
}
```

Type parameters may declare optional **signature constraints** checked at the call site before
instantiation: `struct`, `enum`, `#has_meta(M)` (requires `#meta(M)` attached on `T`), or concrete
type unions (`f32 | f64`), composable with `&` and `|`. Type parameters may also carry attached
`#meta(...)` tags for pluggable checkers such as `<T #meta(sync_check.Send)>` or
`<T #meta(sync_check.Sync)>`:

```dyn
use "std/sync_check"

pub fn lerp<T: f32 | f64>(a: T, b: T, t: T) T {
  return a + (b - a) * t
}
pub struct Box<T #meta(sync_check.Send)> {
  value: T,
}
```

Use signature constraints and `#meta(...)` tags for public API contracts—especially
`#meta(sync_check.Send)`, `#meta(sync_check.Sync)`, `#has_meta(M)`, and bounds on generic
`struct`/`enum` types (which have no function body). Use `#assert(#typeof(T)...)` in a function
body for implementation-level layout or numeric invariants (`#typeof(T).size`, `unique_bytes`,
`has_pointers`, `signed`, etc.):

Pluggable checkers (`*_checker.dyn`) inspect the typed AST read-only after core type checking
through `std/checker` (erased before codegen: zero runtime or binary overhead). The standard library
pre-links `std/region_check` (region escape, active-region `#clear`/`#take`, and interprocedural tie
verification), `std/sync_check` (`Send`/`Sync` + multi-threaded global safety), `std/vet`
(`dyn vet` and correctness checks), `core/fmt` (format-template validation), `std/taint`
(CFG flow-sensitive taint), `std/effects` (`NoPanic`/`NoAlloc`), and `std/units` (SI dimensions).

Writing a custom checker:
- Place `*_checker.dyn` next to the module defining your `#meta(...)` tags, or list a project-wide
  checker directory under `checkers = ["./rules"]` in `dyn.dcf` (with optional per-module
  `modules { "path" { allow = ["ns:cap"] } }` policies read via `checker.module_has_allow`).
- Checkers must be pure safe Dyn (no `#file(raw)`, `extern`, `export`, or ambient OS imports) and
  export `pub fn check(ctx: *const checker.Context)` (for `dyn check`/`build`/`run`), optional
  `pub fn vet(ctx: *const checker.Context)` (for `dyn vet`), and optional `pub fn triggers() u32`.
- Use `checker.ast_view(ctx)` for zero-copy flat slices (`fns`, `locals`, `stmts`, `exprs`,
  `children`), `checker.parallel_for` for deterministic multi-core scanning, `checker.build_cfg_with`
  + `checker.cfg_run_forward` (with indexed `join_slot`) for dataflow, and `checker.error_at` /
  `diag_note` / `diag_fix` for multi-span diagnostics.
- Declaration metadata goes in the declaration header (`fn f() #meta(...) {}`, `struct S #meta(...) {}`,
  `x: T #meta(...)`); file-level `#meta(...)` applies to every declaration in a file and must appear
  at the top of the file before any declarations.
- Third-party dependency checkers require explicit `allow = ["check"]` in `dyn.dcf`.

`#assert` also works in a function body, where it is checked when the body is: in a generic
function, once per instance. With `#typeof`, whose scalar fields (`kind`, `size`, `id`,
`element_id` and the rest) are compile-time constants, it states what a generic function accepts:

```dyn
fn bits<K>(key: K) u64 {
  #assert(#typeof(K).kind == TypeKind.Integer, "bits: K must be an integer")
  return #cast(u64, key)
}
```

When an `#assert` in a body fails, that function's other errors are not reported: they would only
restate that its type arguments are wrong. An `if` whose condition is a compile-time constant
compiles to the branch it takes; both branches must still type-check for the instance, so this
removes dead code but never chooses code by type. `#case T` and `#if` are the ways to choose by type.

A struct or enum may take type parameters, and each set of arguments makes one concrete type:

```dyn
struct Box<T> { value: T, failed: bool }
enum Slot<T> { Empty, Full(T) }
type IntBox = Box<i32>

fn wrap<T>(value: T) Box<T> {
  result: Box<T>
  result.value = value
  return result
}

a := Box<f64>{ value: 1.5 }
b := IntBox{ value: 1 }
s := Slot<i32>.Full(7)
```

Type arguments are always written where a generic struct or enum is named, as in `Box<i32>{...}`,
`Slot<i32>.Full(7)` and `case` arms such as `Slot<i32>.Full(v)`; inside a generic function they are
the function's parameters, `Box<T>`. A module-level alias gives an instance a short name.
`#alloc(Box<i32>)` passes the instance as a type argument.

The older spellings are errors with a fix in the message: `$T` in a parameter type, `T: type`
parameters, `Box(T)` declarations and `#instance(f, T)`.

## Values and types

`str` is the distinct immutable text type (pointer and byte count, no trailing zero; supports
`==`/`!=` by byte content and `case`), `[]const u8` is a read-only byte slice, and `cstr` is a
NUL-terminated C string pointer. String literals default to `str` and adapt to `cstr` (NUL-free)
or `[]const u8` where expected. `str` coerces implicitly one-way to `[]const u8` (and `#load("...")`
adapts to `str` when valid UTF-8), while `[]const u8` converts to `str` explicitly via
`#cast(str, bytes)`. Source files and literal text are UTF-8, but `\x` escapes can write any byte,
and bytes read from files, sockets, or the OS arrive unchecked. Text APIs that require UTF-8
say so and validate; check external input with `utf8.valid` from `core/unicode/utf8` before
treating it as text. `const` prevents writes through this view only: another `[]u8` alias of the
same memory can still change the bytes. Character literals are untyped integer constants holding a Unicode scalar value:
they take any expected integer type the value fits, and default to `u32`.

A backtick string, `` `C:\temp\n` ``, is raw: no escape is processed and it may span lines, so
`` `a\nb` `` is four bytes and a multi-line template keeps its newlines.

`packed`, `union`, `nocopy`, `align`, `thread_local`, `type`, `region`, `map`, and `yield` are reserved keywords and cannot be names.

Untagged `union Name { a: T, b: U }` lays all fields at byte offset 0 with size and alignment equal to the maximum across members; reading or writing union fields is flagged by `dyn vet --raw` (for tagged sum types, prefer a payload `enum`; for single-scalar bit reinterpretation, `#bitcast`; the error-enum union `A | B` is written with `|`, see [errors](#errors)).

`align(N)` (where `N` is a compile-time power of two) may precede a `struct`, `union`, `fn`, `export fn`, `const`, `thread_local`, or mutable global declaration to raise its minimum alignment.

Primitive scalar types include signed integers (`i8`, `i16`, `i32`, `i64`, `i128`, `isize`), unsigned integers (`u8`, `u16`, `u32`, `u64`, `u128`, `usize`), IEEE-754 floats (`f32`, `f64`), `bool`, `str`, `cstr`, `rawptr`, and `any`.

Fixed-width 128-bit SIMD vector types are first-class primitives: `u8x16`, `i8x16`, `u16x8`, `i16x8`, `u32x4`, `i32x4`, `u64x2`, `i64x2`, `f32x4`, `f64x2`. They support elementwise arithmetic, bitwise ops, lane indexing, and hardware lowering (SSE2 on x86-64, NEON on AArch64, SIMD128 on WASM, with scalar fallback elsewhere); `core/simd` provides additional 128-bit vector helpers.

Module-level mutable globals may be declared `thread_local name: T = init` for per-thread storage across Linux, macOS, and Windows.

`type` creates transparent aliases; module-level aliases may be forward-referenced, block-scoped
local `type` aliases work inside functions and compile-time blocks (following the no-shadowing rule),
and alias cycles fail. For a nominal wrapper
type that must not mix with a raw number, use a single-field `struct` (such as `struct Cents { raw: i64 }`). Structs and enums are nominal.

Neighbouring fields of one type may share it: `struct Vec3 { x, y, z: f32 }` declares three `f32`
fields, in that order, and a default written after the shared type, `lo, hi: i32 = 5`, applies to
all of them.

A struct field may declare a compile-time default: `struct Player { health: i32 = 100, armor: i32 }`.
Defaults apply to single struct values: struct literals (`Player{}`, `Player{ armor: 5 }`, `.{}`),
declarations without an initializer (`p: Player`), mutable globals, `#alloc(Player)` / `#try_alloc(Player)`,
and `#take(&p)`. A field without a default is zero, and an omitted struct-typed field takes that
struct's own fresh value. A declaration without an initializer is the one way to get a fresh value:
`buffer: [64]u8 = []` is an error because the `= []` adds nothing. Zeroed bulk memory (`#alloc_many`,
`#try_alloc_many`, fixed arrays `[N]T`, `[]` initializers) stays zero with no hidden loop: write a
loop when bulk elements need non-zero defaults.

Implicit numeric conversion is allowed only when destination represents every source-type
value exactly. That includes integers into floats whose significand holds every value: integers
of up to 32 bits (`u8` through `u32`, `i8` through `i32`) convert to `f64` and up to 16 bits to
`f32`; `i64`, `u64`, `isize` and `usize` need `#cast` to become a
float. Constants adapt when their specific value fits, and a literal that does not fit
its context is a compile error, checked again for each type a generic function is called with.
An integer literal in a float context is that float when it is exact (up to 2^24 for `f32`,
2^53 for `f64`), so `x * 2` works for any numeric `T`. Integer overflow
panics in every build; `#wrapping(...)` and `--no-check-overflow` make it wrap (see [numeric rules](#numeric-rules)). Floats use IEEE-754. Expression evaluation is left-to-right.
A float literal with no float context is `f64`, so `x := 1.5` is `f64`.
A float literal needs a digit after the dot: write `2.0`, not `2.`, which is an error. `2..3` is an
integer range.
Explicit locals without initializers start at zero, or at their struct's field defaults.
Inferred locals require an initializer. Names never shadow: a local cannot reuse the name of
another local, parameter or loop variable that is still in scope, in the same block or a nested
one, and never the name of a global, function or module. A name becomes reusable after its block
or loop ends, so sibling blocks and consecutive loops may each declare `value`. Assignments copy values; compound assignments use
the same checked operators as ordinary expressions. An assignment evaluates its target (indexes,
pointer operands) before its value: in `a[i()] = f()`, `i()` runs first. A compound assignment
evaluates its target once, so `a[i()] += f()` calls `i()` once. Struct literal fields evaluate in
written order, not declaration order.

`if` and condition-form `for` require `bool`. Runtime `if` (with `else`) and `case` may also be used as expressions (single-expression branches or blocks ending with `yield value`; `#if` and `#case` remain statements only). Bare `for {}` is an infinite loop. `break` and
`continue` act only on an enclosing loop (or a labeled loop); there is no `break value`. Block locals are inaccessible after block exit. `for value in collection` accepts fixed arrays, slices, `[..]T` dynamic arrays, and `str`, evaluates the collection once, and copies each element into
the loop-local binding. `for *value` binds a pointer to each source element. The pointer is `*const` when the collection is
a const slice or `*const [..]T`, so writing through it is an error there; arrays must be assignable.
`for value, i in values` (and `for *value, i`) also binds the element's index as a `usize`.
Over a `map[K]V`, `for k in m`, `for k, v in m`,
and `for k, *v in m` visit every entry in unspecified order. A range loop's variable is already its
index, so a range takes no second name.
`for i in first..last` counts integers from `first` up to but excluding `last`; `..=` includes
`last`. Both bounds share one integer type, and a literal bound adapts to the other bound, so
`0..count` has `count`'s type. When both bounds are literals, `i` is a `usize`, whatever the
body does with it, so `for i in 0..3 { values[i] }` indexes directly. A typed binding sets the type
of both bounds: `for i: i32 in -3..3` or `for i: i32 in 0..5 { total += i }` with `total: i32`.
A negative literal range needs a typed binding. Bounds evaluate once, first
bound first. An empty range such as `5..2` runs no iterations. `i` is a copy: assigning it does not change iteration, and pointer
bindings are rejected. Inclusive ranges may end at the type's maximum without overflow.
A loop that walks backwards or steps by more than one is a condition loop: `i := items.len`, then
`for i > 0 { i -= 1; ... }`, or `i := first`, then `for i < last { ...; i += step }`.
`break` and `continue` act on the innermost loop. A label before a loop lets them name an outer
one: `outer: for row in rows { for cell in row { if cell == 0 { continue outer } } }`. Transfers run
defers for every exited scope.

Struct field order determines layout. Packed structs preserve order, remove inter-field padding,
and have alignment 1. Construction gives every field its default (zero when it declares none), then
applies explicit literal members. A literal names its type (`Point{ x: 1 }`), or uses the shorthand
`.{ x: 1 }` (named fields only) where the target struct type is already known (`dyn fix` normalizes
both `.Variant` and `.{ field: value }`). Struct assignment copies by value. Unknown/duplicate fields, duplicate declarations
and by-value recursion fail. Empty structs have size and alignment 1 so arrays
have stable element stride and distinct elements have distinct addresses.

`==` and `!=` compare two values of a struct field by field (and fixed arrays `[N]T` element by
element) when every element/field is an integer, a bool, `str`, an enum without payloads, a pointer,
or such a struct or fixed array: `next == start` is `next.x == start.x && next.y == start.y`.
Floats (NaN), slices (contents or identity), `cstr`, payload enums, and unions do not compare;
the error names the field. Both operands evaluate once, left to right.

An `if`, `for` or `case` header cannot hold a bare struct literal, since its `{` would read as the
body: write `if p == (Point{ x: 1 }) { ... }`.

`nocopy struct Session { ... }` makes a type whose value owns state that must exist exactly once,
such as a region handle, a channel's queue or a fiber's stack. Copying a value of it is a compile
error: binding it to a new name, passing it by value, assigning it, or reading it through a pointer
with `p.*`. The rule carries over to every struct, array or enum that contains one. Pass `&session`
to borrow it. `#take(&session)` moves the value out and leaves `session` fresh, as a declaration
without an initializer would, so the old name no longer owns it. A function may still return a
`nocopy` value it made. Built-in `[..]T` and `map[K]V` (as well as `ring` and `chunk`) hold `nocopy`
values moved in with `#take` (`#push(&items, #take(&session))`). Built-in `region`, `[..]T`, and
`map[K]V` are `nocopy`, as are `pool.Pool<T>` (`core/container/pool`), `sync.Channel<T>`,
`thread.Scope`, `fiber.Fiber`, and OS resource handles (`fs.File`, `fs.Directory`,
`fs/watch.Watcher`, `net.Connection`, `net.Listener`, `process.Child`, `process.Pipe`,
`event.Queue`, `event.Waker`, etc.): borrow them with `&h`, move ownership explicitly with
`#take(&h)`, and close them with `defer` (see [handles](memory.md#handles)).

Functions may accept and return primitive or struct values. Neighbouring parameters of one type
may share it: `fn elapsed(start, end: Instant) i64` declares `start: Instant, end: Instant`.
Arguments evaluate left-to-right and must match declared parameter count/types, subject to normal
lossless conversions. Non-void
functions must return on every reachable exit. A `for` with no condition and no `break` is not
an exit, so a function may end with one; code after it is allowed but never runs. Calling a non-void function as a statement is an
error; use `_ = call()` to discard its result. Forward calls and direct recursion are supported.

Enums are nominal. Tags default to `u32` or use an explicit integer backing type, as in
`enum(u8) Op`. Variants take tags 0, 1, 2 and so on in declaration order. A plain enum may set
tags to match external numbers: `enum(i32) Errno { Ok = 0, NoEnt = 2, Intr = 4, Io, NoMem = 12 }`,
where an unset tag is the previous one plus one (`Io` is 5). Set tags are constant integers, must
increase, and the first must be 0, so zeroed storage (`x: Color`, omitted struct fields,
`#alloc`) always holds the first variant; make that variant mean empty, `Null` or `Ok`. Enums
with payloads keep automatic tags. `enums.from_int<Errno>(n)` turns an external number into the
variant with that tag and fails when none has it (`enums.from_int<Errno>(n) catch Errno.Ok` picks a
default); dense enums check a range and enums with set tags search their variants. Variants are written `Enum.Variant`. Where exactly one enum type is expected, in an assignment,
a return, a struct literal field, an argument, a comparison with an enum value, `fail` or a
a `case` arm, `.Variant` is enough (`dyn fix` normalizes verbose `Enum.Variant` to `.Variant` where
expected): `c: Color = .Green`, `fail .NotFound`. On a union `A | B` the enum is always written. Enums support
equality and copy by value. `#cast(u8, op)` gives the tag. An integer
becomes an enum only through `enums.from_int<Op>(byte)`, which fails for a tag that names none; `#cast(Op, byte)` is an error. An exhaustive `case` that meets a tag matching no
variant panics with `enum.tag.ok`. Enums without payloads have the size and alignment of the
backing integer.

A variant may hold one typed value: `enum Node { Null, Number(f64), Link(*Node) }`. Build one with
`Node.Number(2.5)` (or `.Number(2.5)` when `Node` is expected). The first variant may carry a payload too; zeroed storage holds the first
variant with a zero payload. Unit variants compare directly with `==` / `!=` (`if node == .Null`),
and `if` / `for` conditions can match and bind a payload (`if node == .Number(v) && v > 0.0`).
In a `case` arm, `Node.Number(value)` (or `.Number(value)`) copies the payload, and
`Node.Number(*value)` binds a real `*f64` to it, written through
with `value.* = ...`, and needs a mutable subject. Modifying the enum while `*value` is still
used is a compile error (matching container borrow invalidation). Enums with payloads have
no `#cast`; they are laid out as the tag followed by the largest payload.

An enum can take type parameters: `enum Slot<T> { Empty, Full(T) }`. Write the arguments
everywhere the enum is named: `Slot<i32>.Full(7)` builds one, and a `case` arm reads
`Slot<i32>.Full(value)`. Inside a generic function, use `Slot<T>`. `type IntSlot = Slot<i32>` gives
a shorter name, and `IntSlot.Full(7)` works. A generic function infers `T` from a parameter such
as `slot: Slot<T>`.

Bit masks use unsigned integer types (or a single-field wrapper `struct`), not special flag-enum syntax. Ordinary integer
`|`, `&`, `^`, and `~` operate directly on the bit values.
Enums remain single-choice values.

Pointers are thin and zero-initialize to `nil`. `&value` requires assignable storage; `pointer.*`
dereferences it. Struct fields automatically dereference struct pointers. Dereference checks nil
and pointee alignment, then panics on failure. Pointers support equality with compatible pointers or `nil`, and ordering with `<`, `<=`, `>` and
`>=`. There is no pointer arithmetic: `#slice(pointer, count)` makes a slice you vouch for, and
indexing it is bounds checked against that count. Mutable pointers implicitly widen to
`*const T`, never back to mutable. Shallow const forbids replacing fields through the const pointer,
while a mutable pointer stored in such a field still permits mutation of its own pointee:

```dyn
fn touch(o: *const Outer) {
  o.inner.n += 1 // allowed: inner is *Inner
  o.count = 1    // error: assignment through *const pointer
}
```

`rawptr`
is untyped storage and cannot be dereferenced; explicitly cast it to a typed pointer before access.
A mutable `*T` converts to `rawptr` implicitly, as C's `void *` does: `free(task)` needs no cast.
The reverse, `rawptr` to `*T`, always requires `#cast`. `*const T` does not convert implicitly.

`&` takes the address of a local, a global, a field, an element, or a struct literal. `&Point{x: 1}`
points at the literal's own storage, which lives until the end of its block, like a local declared
there. In a loop each iteration fills the same storage again. `return &Point{x: 1}` is an error,
as `return &local` is. A call result has no storage of its own,
so `&f()` is an error; bind it first (`p := f()`, then `&p`). The compiler also rejects storing a
local's address in a global, escaping an inner `region` or `in x.mem` block, and mutating a `[..]T`
or `map[K]V` while a local borrow is still used; `dyn vet` flags storing a local address through a
raw parameter pointer.

Pointers are thin. Dereference checks nil and alignment, but not whether the memory was freed
or allocation bounds. Thin pointers cannot be indexed or sliced with `[..]`. `#slice(pointer, count)` makes a slice
from a pointer and a length the compiler cannot verify, so a wrong count reads out of bounds. Slices are `{data, len}` descriptors and are
never comparable. Fixed arrays copy by value; omitted literal elements zero-fill, including typed
`[]`. Array/slice indexing is bounds-checked. Indexes and slice bounds accept an integer type that converts to `usize` on every target: one of at most 32 bits, signed or not, or `usize` or `isize`. A negative signed value fails the bounds check like any other out-of-range index. A 64-bit index may not fit `usize` on a 32-bit target, so `i64` and `u64` need `#cast(usize, i)` on every target; the compiler offers that fix. Exclusive ranges support `[..]`, `[..end]`,
`[start..]`, and `[start..end]`, checking `start <= end <= len`. `xs.len` is the length of an array
or slice, a `usize`. Slices are not comparable with `==`; `slice.equal<T>(a, b)` from `core/slice` and
`bytes.equal` compare contents.
`rawptr` has no direct indexing or slicing. Cast it explicitly to `*T`, then use
`#slice`: `#slice(#cast(*T, memory), count)`.
Most code needs neither: `core/bytes` reads typed values out of bytes with the checks a cast
skips. `bytes.at<T>(data, offset)` returns a `*const T` after checking that it fits and is
aligned, `bytes.view<T>(data)` gives the bytes as a `[]T`, and `bytes.of(items)` gives a slice's
bytes. `T` must hold no pointers, so bytes from a file or the network never become a pointer.
For memory a C function hands over, `c.array(pointer, count)` from `core/c` makes the slice
and rejects a nil pointer with a nonzero count; `#slice` is left for allocators and OS mappings.
`rawptr` has native pointer size/alignment, zero-initializes to `nil`, and supports equality and
an implicit conversion from mutable typed pointers, and explicit casts to/from compatible typed
pointers or native-width integers. It has no pointee,
ownership, arithmetic, indexing, or dereference operation.

## Regions and built-in containers

Dynamic memory lives in lexical `region` blocks or struct-owned `region` fields:

- `region { ... }`, `region name { ... }`, `region scratch(buf[..]) { ... }`, and
  `region name(from: &parent, limit: N, block: N, label: "...") { ... }` establish an active region
  reclaimed in bulk on any block exit. `in r { ... }` switches the active region without creating or
  destroying it.
- Functions declaring `in region` (or `in region out`, binding `out: *region`) receive the caller's
  active region implicitly; calling one without an active region is a compile error. `extern fn` and
  `export fn` cannot be `in region`.
- `region` is a `nocopy` owned handle (`nil` when empty). Any struct, fixed array, `[..]T`, or
  `map[K]V` containing a `region` field automatically releases it on scope exit, assignment
  overwrite, `#clear`, or when a returned value from `#remove` / `#delete` / `_ =` is discarded. Reading a pointer, slice, or `str` from a `region`-owning
  struct auto-pins it; clearing or destroying a pinned region panics deterministically.
- `[..]T` is the built-in `nocopy` growable dynamic array (`#push`, `#pop` -> `T!`, `#remove` -> `T`,
  `#reserve`, `#try_reserve` -> `!`, `#clear`, `xs[i]`, `xs[..]`, `xs.len`, `xs.cap`).
- `map[K]V` and `map[K, hash_fn, eq_fn]V` are built-in `nocopy` open-addressed hash maps
  (`#set(&m, k, v)` -> `*V`, `#get(&m, k)` -> `*V!` / `*const V!`, `k in m`,
  `#delete(&m, k)` -> `V!`, `#reserve`, `#try_reserve` -> `!`, `#clear`, `m.len`, `m.cap`).

See [memory](memory.md) and [collections](collections.md) for the complete rules and examples.

## Control flow and cleanup

`if` (with `else`) and `case` may be used as statements or as expressions (using a bare single expression in `{ expr }` / `=> expr`, or `yield expr` in multi-statement blocks; `#if` and `#case` remain statements only). Each statement starts on its own line; two statements on one line are a syntax error. A newline
ends a statement except inside `(...)` and `[...]` and right after a `,`, a `{` or a binary
operator, so a long expression continues after `+` or `&&`, or inside parentheses. A block
with a single statement may stay on one line, as in `if done { return }`, and so may an `if` whose
two branches are one statement each: `if wide { return 8 } else { return 4 }`. `case` arms are not
separated by commas; each arm's body is a block (`pattern => { ... }`) or a single statement
(`pattern => stmt`):

```dyn
case kind {
  0 => return "none"
  1 => return "one"
  _ => return "many"
}
```

Every `case` is exhaustive or contains `_`; integer interval analysis may prove exhaustive
coverage. A case on text—a `str`, `[]const u8`, or `[]u8` subject—takes string literal patterns and
always needs `_`; arms take no binding. It evaluates the subject once and makes no calls. Up to
four patterns are compared in order, length first, then bytes. With more, it dispatches like an
integer case: on the length, then on the bytes that tell the remaining patterns apart, and
compares the rest of the one candidate left, so a lookup costs about the same for 5 arms or 500.
Patterns never overlap, so the order cannot change which arm runs:

```dyn
fn command(word: str) i32 {
  case word {
    "go", "run" => return 1
    "stop" => return 2
    _ => return 0
  }
}
```
 Integer and enum patterns use literals or constants; text patterns are string literals. Arm
order is irrelevant; duplicates,
overlaps, unreachable `_`, and redundant `_` fail. `Variant(payload)` copies its payload.
`Variant(*payload)` binds a pointer to the payload storage, used as `payload.*` or for field
mutation; it requires a mutable assignable case subject. The pointer is valid only inside its arm.
Enum cases may be exhaustive by listing every variant. Integer cases may be exhaustive by covering
the whole representable interval. Because the set of Dyn types is open, an `any` type case always
requires `_`. Type patterns are written as the type with an optional binding in parentheses:
`i64(n) => { ... }`, `[]const u8(text) => { ... }`, `Point(p) => { ... }`; a pattern that names a
type is a type pattern. They neither implicitly cast nor match aliases by spelling: they compare the
boxed concrete type identity and bind a copied value of that exact type. A literal boxed into
`any` takes a default type, as in Go and Odin: an integer is `i32`, a float `f64`, a string
`str`, a character `u32`.

A bare block, `{ ... }` on its own as a statement, opens a scope: its locals end at the closing
brace and its defers run there. Use it to hold a lock or other resource for part of a function:

```dyn
fn sign_up(app: *App, name: []const u8) i64 {
  id: i64 = 0
  {
    sync.lock(&app.lock)
    defer sync.unlock(&app.lock)
    id = insert_user(app, name)
  }
  return start_session(app, id) // takes app.lock again
}
```

A bare block costs nothing; it compiles as `if true { ... }`, and a block that returns ends the
function.

`defer` runs at enclosing-block exit in LIFO order. Direct-call arguments evaluate at defer
site. Deferred blocks observe captured storage at execution. Deferred statements exclude
`return`, `break`, `continue`, declarations, and nested `defer`. `errdefer` is a `defer` that runs
only when the function leaves by failing (see [errors](#errors)).

A panic does not run defers. It runs the handler that `core/panic` installs with
`panic.set_handler(report)`, prints the message and a stack trace, and exits with status 101. The
handler runs once, for work the operating system will not do at exit, such as restoring a
terminal's mode, logging or flushing a crash report; it cannot resume the program. The operating
system frees memory and closes files when the process ends. There is no recovery mechanism: a
panic is a bug, and expected failures are values.

## Errors

Dyn has one error model: plain `T!E` return values. A function that can fail says so in its result
type. `T!E` returns a `T` or fails with an `E`; `!E` returns nothing or fails with an `E`. `T!` and
`!` fail with no value, for code that has only one way to fail, such as a cipher given a bad key or
a container lookup/pop that misses:

```dyn
fn port(text: str) u16!parse.ParseErr {
  value := try parse.value<u64>(text)
  if value > 65535 { fail .TooLarge(0) }
  return #cast(u16, value)
}
```

`E` is an enum, usually with payloads (`io.IoErr`, `parse.ParseErr`, or one of the program's own),
or a union of enums, written paren-free as `T!A | B` or `!A | B` (parentheses `T!(A | B)` are
optional) and nameable with a module-level alias: `type AppErr = io.IoErr | StoreErr`.
A union is flat and unordered: `A | B` is `B | A`, `(A | B) | C` is `A | B | C`, and `A | A` is `A`.
Failure is a return value with no unwinding and no allocation: a fallible result is the value or
the error and one flag. Small `T!E` values (<= 24 bytes on 64-bit targets) return directly in
general-purpose registers.

- `fail value` returns the error. `fail .Variant` uses the shorthand when the error type is one
  enum; a union needs the enum written, `fail StoreErr.BadLine(n)`. In a `T!` or `!` function,
  `fail` takes no value.
- `try call()` passes a failure on to the caller, running `defer` and `errdefer` on the way. It is
  allowed only in a fallible function, and the callee's error must fit the caller's: an `E` widens
  to any union that contains it, with no conversion code. `try` also works directly in a `for`
  condition for fallible iterators: `for try fs.next_entry(&dir) { entry := dir.item ... }`.
- `call() catch fallback` gives a value of the result type instead of failing; the fallback is
  evaluated only on failure. `call() catch {}` ignores the failure of a call that returns nothing,
  and `_ = call() catch {}` (or `_ = call() catch err { ... }`) discards a value-returning call
  without requiring the block to exit (value fallbacks are disallowed with `_ =`).
- `call() catch err { ... }` handles the failure with `err` bound to the error (or `call() catch { ... }`
  when the error is ignored). When its value is used, a block on a value-returning call must not
  fall off its end: it must leave with `return`, `fail`, `break` (exiting an enclosing loop),
  `continue`, or `#panic`. There is no `break value`; use `catch fallback` to substitute a default
  value:

  ```dyn
  n := parse.value<i32>(text) catch 0
  ```

  Or exit early from a block after reporting the failure:

  ```dyn
  n := parse.value<i32>(text) catch err {
    console.eprintln("bad number {}: {}", text, err)
    return 0
  }
  ```

- `case err` matches the error: variants such as `.NotFound`, payloads such as `.Invalid(at)`,
  and on a union whole constituents, `io.IoErr(read) =>`, or single variants, `StoreErr.BadLine(n) =>`.
- `errdefer statement` runs when the function fails after it, and not when it returns normally.
  Use it to release what a constructor acquired before a later step failed.

A fallible result must be handled: a call whose failure is neither passed on with `try` nor
handled with `catch` is an error, and so is discarding it with `_ =`. In an `if` or `for` header,
put a `catch` fallback in parentheses: `if (sqlite.first(lookup, id) catch false) { ... }`.

## Numeric rules

Integer widths are fixed except `isize`/`usize`, which match the target pointer width. Signed values
use two's-complement representation. `+`, `-`, `*`, `<<` and unary negation panic when they
overflow at runtime (below); overflow in a constant expression is a compile error. Shift counts are masked to the left operand's width, so
`x << 33` on a `u32` shifts by 1. Right shift is arithmetic for signed and logical for unsigned
values. Bitwise operators require integers. Division and remainder by zero panic, and the signed
minimum divided by `-1` panics. `core/math` has `add_overflows`, `sub_overflows`, `mul_overflows` and
saturating arithmetic for code that wants them.

Integer overflow panics in debug and release builds alike: `+`, `-`, `*`, `<<`, unary negation
and their compound assignments panic with `overflow.ok` when the result does not fit, in every
module, std and vendor included, so the two builds still behave the same. Write
`#wrapping(expr)` where code means to wrap, such as a hash or a rotation: its integer arithmetic
wraps, and it compiles to the same instructions as unchecked code. Calls inside it keep their
own rules. `--no-check-overflow` turns the checks off for a whole build, and then all of this
arithmetic wraps. The checks find
overflow bugs; they do not change the meaning of a correct program.

Untyped integer constants are evaluated exactly for the implemented constant-expression operators,
then adapted only when their value is representable in the expected type. Runtime implicit numeric
conversion is allowed only when every source-type value is exactly representable on every
target, counting `usize` and `isize` as anywhere from 32 to 64 bits: `usize` widens to `u64` and
`u32` to `usize` implicitly, while `u64` to `usize` needs `#cast`. The same rule joins
the operands of a binary operator: when one operand's type widens to the other's without loss,
the operator works in the wider type, so `count_u32 * size_u64` is a `u64` and `index_u32 < limit_i64`
compares as `i64`. Arithmetic is target-typed: where the value goes into a wider number type (a
typed variable, an assignment, a field, an argument or a result), the operators compute in that
type, so `total: u64 = a_u32 * b_u32` multiplies in `u64` and cannot wrap at 32 bits. The
target type reaches an operator only from integer to wider integer and from float to wider float:
`x: f64 = a_i32 * b_i32` multiplies in `i32` and then converts the product. `#cast` and `:=` give
no target, so
`n := a_u32 * b_u32` is a `u32`. Write the narrow type explicitly where wrapping is meant, as in
`hashed: u32 = value * 2654435761`. `x += y` widens `y` to `x`'s type the same way. Shifts keep
their rule: the result has the left operand's type, or the target's when that is wider.
A comparison of a signed and an unsigned integer compares their values: `-1 < len` is true for a
`usize` `len`, and `i64` against `u64` needs no cast. One operand is read twice, so at least one
side must contain no calls; otherwise store a value in a name first. Arithmetic between `u64` and
`i64` still has no lossless meeting type and needs a cast. Three operators show their result's
range in the code, so they narrow without a cast where a smaller integer type is expected and the
range fits it: `x & M` with a constant `M` (`b: u8 = word & 0xff`), an unsigned `x >> k` with a
constant `k` (`top: u8 = x_u64 >> 56`) and an unsigned `x % M` with a constant `M`. Nothing
else narrows implicitly; a range known only from a condition, as in `if x < 256 { ... }`, still
needs `#cast`. `#cast` permits
intentional narrowing and uses destination-width two's-complement/modulo representation for integers.
Float-to-integer conversion truncates toward zero and saturates: an out-of-range value gives the
type's minimum or maximum, and NaN gives 0, on every target. `#bitcast` preserves bits and requires
numbers of equal size; pointers convert only with `#cast`. Boolean/numeric conversion is never implicit.

Empty or partially specified fixed-array constants zero-fill omitted elements. Compiler work and IR
for an empty aggregate must remain bounded by written initializer count rather than storage size.

## Operator precedence

Postfix forms bind tightest: calls, indexing, slicing, and field access. Prefix `-`, `!`, `~`, and
`&` come next and apply to the whole postfix chain, so `-a[i]` is `-(a[i])`. `#cast(T, value)` and
other builtins are self-delimiting and act like primary expressions. A field name follows its
dot directly: `a.b`, not `a. b` or `a.` with the name on the next line.

Binary operators, tightest first. Every binary operator is left-associative.

| Level | Operators |
| --- | --- |
| 1 | `*` `/` `%` |
| 2 | `+` `-` |
| 3 | `<<` `>>` |
| 4 | `&` |
| 5 | `^` |
| 6 | <code>&#124;</code> |
| 7 | `<` `<=` `>` `>=` |
| 8 | `==` `!=` |
| 9 | `&&` |
| 10 | <code>&#124;&#124;</code> |

Mixing a bitwise operator (`&`, `^`, `|`) with a comparison needs parentheses:
`flags & mask == 0` is an error and `(flags & mask) == 0` is required, so the expression means
the same thing to readers from every language.

Comparisons do not chain: `0 <= i < n` is an error, written `0 <= i && i < n`. Write
`(a == b) == c` when comparing a comparison's result is meant.

## Format templates

Formatting is ordinary library code: `console.println`, `io.print_to`, `strings.format` and
`fmt.print` take a template and `...any` values. Each hole takes the next value; `{{` and `}}`
write a brace.

| Spec | Meaning |
| --- | --- |
| `{}` | the value's text form |
| `{x}` `{X}` | an integer in lower- or uppercase hexadecimal, no prefix (`0x{x}`) |
| `{:N}` | at least `N` columns: numbers on the right, anything else on the left |
| `{:<N}` `{:>N}` | at least `N` columns, on the left or on the right |
| `{:0N}` | a number padded with zeroes to `N` columns, after any minus sign |
| `{:.P}` | an `f32` or `f64` rounded to `P` decimals, 0 to 15 |
| `{:N.P}` `{:<N.P}` `{:>N.P}` | width and precision together |
| `{:08x}` `{:<8X}` | hexadecimal with a width |
| `{c}` `{:3c}` `{:<3c}` | an integer as the character it codes, in UTF-8 (`'#'` for 35); U+FFFD for a value that is no character |

The grammar is `{}`, `{x}`, `{X}` or `{:` [`<` or `>`] [`0`] [width] [`.` precision] [`x` or `X`]
`}`. Width is 1 to 65535; an alignment or `0` needs one, and `0` takes no alignment. Precision
is for floats and does not combine with hexadecimal, and a hexadecimal spec after `:` needs a
width (`{x}` is the plain form). Width counts bytes and applies to every value with a text form.
The default alignment follows Rust and Python: numbers right, text and everything else left.

The compiler treats templates like any other argument. `dyn vet`, like Go vet's printf check,
checks every call to a *template function* that passes a string literal as the template: a
spec not in the table, a lone brace, a hole count that differs from the number of values, and
a spec the value cannot take (`{:.2}` on text, `{x}` on a float, `{:08}` on a bool). A template
function hands a `[]const u8` parameter to `fmt.template_piece`, the template walker every SDK
print function uses, or passes its own template and `...any` (or `[]const any`) values on to a
template function, in any module. So `console.println`, `strings.format` and a program's own
`fn report(template: []const u8, values: ...any)` that forwards to `io.println_arguments` are
checked, while `exec(db, "INSERT INTO t VALUES (?, ?)", a, b)` or `log("login", id)` are not.
`html.print` is not a template function: its holes are only `{}`.

At run time a template that does not match its values still prints, and, like Go's
`%!d(MISSING)` and Odin's `%!(MISSING ARGUMENT)`, marks each place it went wrong with a marker
that starts with `{!` and says why. Every SDK print path writes the same markers (`console`,
`io`, `fmt`, `strings.format`, builders; `html` writes the first two), and no marker shifts a
later value:

| Marker | Where |
| --- | --- |
| `{!missing}` | a hole with no value left |
| `{!extra: 42}` | each value with no hole, at the end |
| `{!bad spec ':<x10': 3.5}` | a spec not in the table, with the value it took |
| `{!spec ':.2' on text: hello}` | a spec the value's type cannot take |
| `{!no text: *Node}` | a value with no text form, by its type; not a mismatch |

A lone brace prints as itself. `io` functions fail with `InvalidInput` after writing a line
with markers; `console` ignores that, and `strings.format` returns the text.

An array or a slice prints its elements, each as `{}` prints it: `[3, -4, 5]`, and `[[35, 46], [46, 35]]`
for a `[2][2]u8` (use `{c}` on an element to see a grid's characters). `u128` and `i128` print in decimal.
A pointer has no text form; `dyn vet` says so where a template prints one.

A struct or enum value prints its contents, read at run time through its `TypeInfo`:
`console.println("{}", unit)` prints `Unit{name: ada, at: Vec2{x: 1.5, y: 2}, op: Sub}`. A plain enum
prints its variant's name, an enum with a payload `Variant(payload)`, such as `Invalid(4)`, and
an error union `A | B` the member it holds. Any expression works, such as `spot()` or
`points[i]`, and each is evaluated once like any other argument. `core/io` prints an `io.IoErr`,
also inside a union, as its meaning (`not found`); `core/fmt` and `strings.format` print its
variant (`NotFound`, `System(-2)`).

## Builtins

The `#` prefix identifies a compiler intrinsic or module directive. It does not
mean that the operation runs at compile time. I/O, formatting, and ordinary
algorithms belong in libraries.

- Conversion: `#cast(Type, value)` and `#bitcast(Type, value)`.
- Arithmetic that wraps on purpose: `#wrapping(expr)`.
- Layout and reflection: `#typeof`, `#type`, `#field`, `#variant`, `#meta`, `#has_meta`, and `#metaof`.
- Compile-time expansion: `#if`, `#for`, and `#case` (branch on compile-time `bool` conditions including `#has_meta(x, Tag)` and `#target(...)`, prune compile-time `#case` over generic type parameters or constant enums/integers such as `#case info.kind`, unroll constant ranges / `info.fields` / `info.variants` / constant arrays with `#field(x, f)` and `#variant(E, v)`, and specialize runtime enum `case` payload arms per variant into an O(1) jump table).
- Representation and pointers: `#slice`.
- Ownership: `#take(&value)` moves a `nocopy` value out and resets `value` to a fresh value (zero, then any struct field defaults).
- Regions and built-in collections: `#alloc(T) -> *T` (zeroed, then any struct field defaults) and `#alloc_many(T, n) -> []T` (zeroed bulk memory) allocate into the active `region` (panicking safely on OOM or region limit); `#try_alloc(T) -> *T!` and `#try_alloc_many(T, n) -> []T!` return `!` instead for bounded regions or untrusted sizes; `#clear` resets a `region`, `[..]T`, or `map[K]V`; `#push`, `#pop`, `#remove`, `#get`, `#set`, `#delete`, `#reserve`, and `#try_reserve` operate on built-in `[..]T` dynamic arrays and `map[K]V` hash maps (`#push`, `#set`, and `#reserve` panic on OOM or region limit; use `#try_reserve` up front to handle exhaustion). Deep cloning lives in `core/mem` (`mem.clone`, `mem.clone_array`, `mem.clone_map`, plus `try_*` variants).
- Concurrency & lifetime contracts: `#meta(mem.TieTo{ owner: "..." })` / `#meta(mem.TieReturn)` / `#meta(mem.TieGlobal)` from `core/mem` declare pointer retention across FFI/thread/DMA boundaries so any library gets compile-time escape checking; `atomic.race_sync()` from `core/sync/atomic` marks a synchronization edge for `--race` (zero cost otherwise).
- Validation and termination: compile-time `#assert` and runtime `#panic`.
- Build input: `#load`.
- Portable hardware intrinsics (floating-point, bit-scan, and 128-bit SIMD): `#sqrt`, `#floor`, `#ceil`, `#trunc`, `#round`, `#fma`, `#clz`, `#ctz`, `#popcnt`, and `#simd(.min | .max | .shuffle | .lookup | .movemask | .eq | .lt, ...)`.
- Device registers: `#volatile_load(T, address)` and `#volatile_store(T, address, value)`.
- Instructions: `#asm`, below.
- File directive: `#file(...)` combines `target(...)`, `raw` (pointer `#cast`, `#slice`, untagged `union` fields, `extern`, `link`, `#asm`), `link("...")`, and `no_race_check` (exempts a low-level sync/syscall file from `--race` instrumentation). File-level `#meta(...)` (at the top of a file, before any declarations) applies checker tags across every declaration in that file.

`#typeof(T).size` and `#typeof(T).alignment` give a type's compile-time size and alignment; `reflect.field_offset<T>("field")` (`core/reflect`) gives a field's byte offset, `math.min_value<T>()` / `math.max_value<T>()` (`core/math`) give integer limits, and `enums.all<E>()` (`core/enums`) gives every variant of a tag-only enum in read-only data.

`#sqrt(x)`, `#floor(x)`, `#ceil(x)`, `#trunc(x)` and `#round(x)` take `f32`, `f64`, `f32x4`, or `f64x2` and return
the same type; `#round` rounds halves away from zero. `#fma(x, y, z)` computes `x * y + z` with
one rounding, in `f32`, `f64`, `f32x4`, or `f64x2`. An integer argument is an error. Each is one instruction where
the target has it (`sqrt` everywhere with an FPU, for `f32` on the 64-bit targets; the
rounding operations on AArch64, and on x86-64 with SSE4.1; `fma` on AArch64, RISC-V and x86-64
with FMA3) and a correctly rounded software routine elsewhere, with the same results. The software comes with the
compiler, so these need no import; `core/math` wraps them for generic code.
`#clz(x)`, `#ctz(x)`, and `#popcnt(x)` count leading zeros, trailing zeros, and set 1-bits within
the bit width of any integer up to 64 bits, returning `u32` (zero returns the type's bit width for
`#clz`/`#ctz` and 0 for `#popcnt`). Each lowers to native bit-scan/bit-count instructions on
x86-64, AArch64, and WebAssembly, with a branchless O(1) software fallback elsewhere.

`#volatile_load(T, address)` reads a `T` at `address: usize` and
`#volatile_store(T, address, value)` writes `value` as a `T` (a literal value is typed by `T`, as
in `#volatile_store(u8, address, 0x20)`). `T` is an integer type of 1, 2, 4 or 8 bytes. Each performs exactly one access of that width.
No optimization removes, merges, duplicates or caches it, or moves it across another volatile
access, a call or any other memory effect, in debug or release. The address is checked like a
pointer: nil or misaligned panics, which costs nothing for a constant address. On the 64-bit
targets the access is one instruction in place; RISC-V32 and Thumb call a small routine, and there
an 8-byte access is two 4-byte accesses, low address first. Release builds inline small functions
built on them, such as `core/embedded/mmio`'s, at every call, a loop condition included.

### Assembly

`#asm("text", operands...)` runs instructions of the build target in place;
`#asm({ "line" "line" }, operands...)` writes a block one line per string.
Each `{}` takes the next operand, as in print templates; the number of `{}`
must equal the number of operands, and a variable or field used twice is
listed twice (it gets the same register both times). x86_64 uses Intel syntax.

```dyn
value: u64 = 0
#asm("csrr {}, sstatus", value)
#asm({
  "1: lr.w {}, ({})"
  "bne {}, {}, 2f"
  "sc.w {}, {}, ({})"
  "bnez {}, 1b"
  "2:"
}, old, cell, old, expected, status, desired, cell, status)
```

Operands are variables, struct fields, constants (an immediate where the
instruction takes one, such as `reflect.field_offset<Frame>("epc")`, or a `const` built
from `#typeof(T).size`, `reflect.field_offset`, arithmetic and `#cast`, as in `const Down: isize =
-#cast(isize, #typeof(Frame).size)`) and function names
(for `call {}`). A constant where the instruction takes a register goes into
one and picks the instruction's form by its type, as a variable does: x86
`mul {}` with a `u64` constant is the 64-bit `mul`, with a literal (an `i32`)
the 32-bit one. An operand the instructions only read can be any expression,
one they write must be a variable or a field. The compiler's instruction
table says which operands are read and written, the registers an instruction
requires (x86 `in al, dx` takes its value and port there; `cpuid` writes
eax-edx; `syscall`, `svc` and `ecall` write the result registers of the
target's kernel, `hvc` and `smc` x0-x17, and the semihosting traps `bkpt`,
`hlt`, `brk` and `ebreak` r0, x0 or a0; see [bare-metal.md](bare-metal.md#system-calls-firmware-calls-and-semihosting)), what it
clobbers, the width (`amoadd.w` needs a 32-bit value) and whether it touches
memory: the compiler picks the other registers, moves values into the
required ones, keeps nothing it needs in a register the block writes, keeps a
variable's value where a branch in the block skips its write, and treats
memory as read and written unless no instruction touches it. System instructions count as touching memory (CSRs, `cli`/`sti`,
`cpsid`, control registers, port I/O, fences, `ecall`), so a critical section
between two of them keeps its loads and stores inside. Every `#asm` stays where it is written: it is never removed, duplicated,
or moved across another `#asm`, a volatile access or a call. Functions that
contain `#asm` inline as usual, so a one-instruction wrapper costs one
instruction at each call in release builds.

Errors: an unknown instruction, one of another architecture, an operand of
the wrong width, a `{}` without an operand or an operand without a `{}`, an
output that is not a place, changing the stack pointer, and a jump to a label
outside the block (local labels are GNU's `1:`, `1b`, `1f`). There is no
`#asm` for WebAssembly.

A function whose body is only `#asm` gets no prologue, frame or stack check,
so trap vectors and entry stubs can be written in Dyn. Its operands are its
parameters (in their argument registers), constants and function names, and
it may change the stack pointer; the text may also read the parameters
from their argument registers by name (`mv sp, a0`). When its last
instruction ends control flow (`ret`, `sret`, `mret`, `iretq`, `eret`, a
jump) nothing is added after it; otherwise the compiler appends the return.
A result of such a function is what the text leaves in the ABI result
register. It is never inlined when it ends control flow, has a result,
moves the stack pointer or names a register in its text; one that uses
only `{}` operands, such as `fn wfi() { #asm("wfi") }`, inlines like any
function. Release builds on x86-64, AArch64 and RISC-V64 still run a call
of one in place when its block ends in `ret`, takes no `{}` operands and
leaves the stack pointer alone (std/os/linux/sys's system call stubs): the
arguments go into their argument registers, and only the registers the
block writes are clobbered. Debug stack traces skip these frames.

`#file(target(key: value))` at the top of a file keeps that file only for matching targets. The keys
are `arch`, `kernel` (`linux`, `darwin`, `windows`, `wasi`, `none`, `browser`), `os` (the kernel
name, except that Darwin is `macos` or `ios`, for iOS devices and the simulator, and Linux with
bionic is `android`; code macOS and iOS share stays `kernel: darwin`), `family` (`unix`
on Linux and macOS, so one file can hold POSIX code both share; the kernel name everywhere else),
`abi`, `libc`, `endian`, `pointer_bits`, `float` (`hard`; `soft` on the soft-float targets; `none` in
a `--no-float` build, for code that must not touch FP or SIMD registers), `privilege` (`user` on
hosted targets; on bare metal `machine`, or `supervisor` with a supervisor board and on
`x86_64-none`), `streams` (`yes` on every target with standard input, output and error, which
is every target but the browser) and `processes` (`yes` where a program can start other processes:
Linux, Android, macOS and Windows; `no` on iOS, WASI, the browser and bare metal). Using a `pub`
declaration that only a module's files for other targets have is an error naming those targets,
such as `'process.spawn' is for x86_64-linux, ...; this build targets aarch64-ios`.

Conversions require exactly two arguments, with the type first. The value may be
any expression and is evaluated exactly once. The closing parenthesis delimits
that expression: `#cast(i64, a + b)` converts the sum, while
`#cast(i64, a) + b` converts only `a`. Cast results accept ordinary postfix
operations, such as `#cast(*T, memory).field`. The old `#cast(T) value` and
`#bitcast(T) value` forms are rejected; see the
[migration guide](../migrations/cast-syntax.md).


`#typeof(T).size` and `#typeof(T).alignment` return `usize` constants without evaluating
value operands. `#cast(T, value)` performs explicit numeric conversion
or compatible pointer conversion; explicit integer-pointer casts serve OS ABI boundaries. Narrowing follows destination representation. `#bitcast(T, value)`
requires numbers of equal size; it never takes pointers.
`math.max_value<T>()` and `math.min_value<T>()` (`core/math`) return the largest and smallest values of integer type `T`, as CTFE constants of type `T`; `math.max_value<usize>()` is the target's. System calls are library code, not a builtin:
`sys.syscall0(number)` to `sys.syscall6(number, a, b, c, d, e, f)` from `std/os/linux/sys` and
`std/os/macos/sys` take integers or pointers, make the call with `#asm` and return the kernel's
`isize` (a negative errno on failure, on macOS too). The modules name each call with the number
of the build's architecture (`sys.Openat` is 257 on x86_64 and 56 on aarch64), and a call an
architecture lacks has no constant there, so using it is a compile error on that architecture.
`reflect.field_offset<Type>("field")` (`core/reflect`) gives a field's byte offset as a `usize` CTFE constant.
`#take(&value)` returns `value` and resets `value` in place to a fresh value (zero, then any struct field defaults); it is how a `nocopy` value changes owner.
`#sizeof`, `#alignof`, `#offsetof`, `#min`, `#max`, `#variants`, `#init`, `#clone`, `#upsert`, `#simd_le`, `#len`, and `#instance` were removed; use `#typeof(T).size`, `#typeof(T).alignment`, `reflect.field_offset`, `math.min_value`/`max_value`, `enums.all`, `p.* = .{}` (or a fresh local), `core/mem` (`mem.clone`), `#get`/`#set`, `#simd(.lt, ...) | #simd(.eq, ...)`, `x.len`, and `f<T>`.
`#assert(condition, "message")` fails compilation when a constant condition is false, at top level
or in a function body.
`#load("file")` embeds a file's bytes as a `[]const u8`; the path is relative to the module directory and may not contain `..`.

`#panic(message)` accepts any `[]const u8` expression; messages need not be literals.

`#typeof(type_or_value)` returns compiler-provided `TypeInfo` without evaluating value operands.
For a value of type `any` it is the boxed value's `TypeInfo`, found at run time: the compiler
keeps a table of the types the program boxes into `any` and the types inside them.
It requires no standard-library import. Metadata includes an ID (the same for a type and for an
`any` holding it; unique in a program, not stable across builds), `TypeKind`, `name` (`str`), size,
alignment, `signed` (an integer type that is signed), `element_id` (a
pointer's pointee, an array's/slice's/dynarray's element, a map's value, a SIMD vector's lane,
a function's result, or an enum's tag type), `key_id` (a map's key), `length` (an array's length or
SIMD lane count), and `is_const` (read-only views `*const T`, `[]const T`, `str`); an absent id is 0.
`TypeKind` includes `Invalid`, `Void`, `Bool`, `Integer`, `Float`, `Pointer`, `Array`, `Slice`,
`Struct`, `Enum`, `Function`, `Rawptr`, `Any`, `String`, `DynArray`, `Map`, `Region`, `Union`, and
`Simd`. Only types passed to `#typeof` emit name metadata. Bare function names are accepted.
`has_pointers` (a value holds a pointer, slice, `any` or function at any depth), `nocopy`, and
`unique_bytes` (two values are equal exactly when their bytes are: integers, bools, pointers,
enums without payloads, and arrays and structs of them with no padding) fold to constants for
`#assert`, `#if`, `#case`, and `const info := #typeof(T)`.
Struct fields, enum variants, and function arguments expose immutable name/type-ID descriptors
(`TypeMember`); its `value` is a field's byte offset or a variant's tag;
recursive relationships use IDs rather than nested metadata.
`TypeInfo`, `TypeMember`, and `TypeKind` are builtin type names: no module may declare
a type with one of them.

`#type(type_id)` resolves a compile-time `u64` type ID (such as `info.element_id`, `info.key_id`,
`f.type_id`, or `v.type_id`) back into a Dyn type:

```dyn
const info := #typeof(T)
#case info.kind {
  .Slice => { elems := #alloc_many(#type(info.element_id), count) }
  .Map => {
    k: #type(info.key_id)
    v: #type(info.element_id)
  }
  .Struct => { #for f in info.fields { _ = &#field(dst, f) } }
  .Enum => { #for v in info.variants { dst.* = #variant(T, v) } }
  _ => {}
}
```

`#field(value, f)` accesses the struct field named by a compile-time `TypeMember` `f` from
`#for f in info.fields` (working as an lvalue for assignment and `&`). `#variant(Enum, v)`
constructs the enum variant named by a compile-time `TypeMember` `v` from `#for v in info.variants`
(and `#variant(Enum, v)()` zero-initializes a payload variant).

`enums.all<E>()` (`core/enums`) returns every variant of an enum without payloads, in declaration order, as a
`[]const Enum` in read-only data: `for dir in enums.all<Dir>()`. An enum with payloads is a compile error.

## Removed/deferred syntax

No `inline`, `as`, wrapping operators such as `+%`, `~=`, C-style casts,
`if`/`case` as expressions, `break value`, or chained comparisons.
`#cast(T, value)` and `#bitcast(T, value)` are explicit. Unary `!` is bool-only;
unary `~` is integer-only. Comments do not nest; whitespace is insignificant; semicolons are
unsupported.

The parser also recognizes reserved syntax for editor recovery. Parsing alone
is not a supported-feature claim:

| Syntax | Compiler status |
| --- | --- |
| Module-level transparent type alias | Supported |
| Local type alias inside a function (`type K = ...`) | Supported (block-scoped, no shadowing) |
| Enum declaration-order tags | Supported |
| Explicit enum values | Supported for enums without payloads |
| `.Variant` and `.{ field: value }` where target type is known | Supported (`dyn fix` normalizes both) |
| `break value` in `catch` blocks | Removed; use `catch fallback` or exit with `return`/`fail`/`break`/`continue`/`#panic` |
| Several imports in one `use`, comma-separated | Removed; one module per `use` (`dyn fix` splits them) |
| Import alias after the path, `use "std/fs" fs` | Removed; write `use fs "std/fs"` |
| `Variant: T` payloads, `Variant name =>` bindings | Removed; write `Variant(T)` and `Variant(name) =>` |
| `$T`, `T: type`, `Box(T)` generics, `#instance` | Removed; write `<T>` |
| Trailing-dot floats such as `2.` | Removed; write `2.0` |
| `#len(x)` | Removed; write `x.len` |

`tests/expect/` checks these forms (`bare-variant.dyn`, `local-type-alias.dyn`). See
[toolchain and grammar provenance](tools.md) for generation/release checks.

## Build modes and syntax stability

Debug and release have identical language correctness semantics. Both retain division, bounds, nil
and alignment checks unless proven redundant. Debug records function
frames for panic diagnostics. Release omits that tracing and enables backend optimization/internal
linkage; it may therefore show fewer diagnostic frames, never different valid results.

Core syntax is frozen for the current `0.1` release cycle. A syntax addition requires a language
decision, grammar/editor updates, positive and negative tests, and release notes. Library growth does
not justify new syntax when existing functions/types express the idea.
