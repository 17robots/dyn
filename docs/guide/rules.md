# Dyn rules

Every rule of the language, in one list. A rule that is not here does not exist; the
[language reference](language.md) gives the details and examples for each one. Library
behavior (std, vendor) is not language and is documented with each module.

## Names and declarations

1. **One namespace per module.** Functions, globals, types and constants share it. Struct
   fields and enum variants have their own scope. The compiler prelude defines the reflection
   types `TypeInfo`, `TypeKind` and `TypeMember`.
2. **No shadowing.** A local cannot reuse the name of a local, parameter or loop variable that
   is still in scope, or of a global, function, type or module. A name is free again once its
   block or loop ends.
3. **`:=` declares a mutable local from its value; `name: T` declares one of type `T`.**
   `const` names a compile-time constant. Parameters are mutable copies. Neighbouring parameters
   or struct fields of one type may share it: `fn elapsed(start, end: Instant)`,
   `struct Vec3 { x, y, z: f32 }`.
4. **Zero is a valid value of every type.** Every declaration without an initializer, every omitted
   struct field, and every allocated element starts at zero — or, for single struct values, at its
   compile-time field defaults (`struct Player { health: i32 = 100 }`). Bulk memory (`[N]T`,
   `#alloc_many`, `#try_alloc_many`) stays zeroed.
5. **Types are written in full, with two shorthands.** Local `type` aliases (`type K = #type(info.key_id)`)
   are block-scoped and follow the no-shadowing rule; generic types are inferred only from call arguments, or from the function type a generic
   function is used as. Where an expected type is known (annotation, argument, return, field,
   assignment), `.Variant` names an enum variant and `.{ field: value }` builds a struct literal
   (named fields only).
6. **Generics take `<T>`.** Functions, structs and enums declare type parameters in angle
   brackets, with optional constraints (`struct`, `enum`, `#has_meta(M)`, or concrete
   type sets like `f32 | f64`, combined with `&` or `|`), optional `#meta(...)` tags for pluggable
   checkers (such as `<T #meta(sync_check.Send)>` / `<T #meta(sync_check.Sync)>`), and optional
   default types such as `<T, E = io.IoErr>`; a call checks constraints at the call site, infers
   type arguments from its arguments, fills remaining defaults, or writes them explicitly (`_`
   leaves a position to be inferred or filled from its default), `pool.make<Enemy>(64)`.
   Arguments that give one parameter different types meet at the type the others widen to.

## Values and conversions

7. **Conversions are implicit only when lossless on every target.** `usize` and `isize` count as
   anywhere from 32 to 64 bits. Everything else needs `#cast`. An index or slice bound converts
   to `usize` the same way, so it is an integer of at most 32 bits, `usize` or `isize`; an `i64`
   index needs `#cast(usize, i)` on every target. A negative signed index fails the bounds check.
8. **Literals take the type they go into.** So do constant expressions of literals (`100 * 2`)
   and constants declared without a type (`const Ten := 10`). With nothing to go into, an integer literal is
   `i32`, a float literal `f64`, a character literal `u32` and a string literal `str`. A string
   literal adapts to `cstr` (NUL-free) or `[]const u8` where expected; `str` coerces one-way to
   read-only `[]const u8` (and `#load("...")` adapts to `str` when valid UTF-8), while `[]u8` or
   `[]const u8` converts to `str` explicitly via `#cast(str, bytes)` (a shallow read-only view,
   like `[]const u8`).
   A range of two literals counts in `usize`.
9. **Mixed number operands meet at the wider type** when one widens to the other without loss.
10. **Arithmetic is target-typed.** Where a value goes into a wider number type of the same kind
   (integer or float), the operators compute in that type. `#cast` and `:=` give no target.
11. **Signed and unsigned integers compare by value.** Each operand is evaluated once, left to right.
12. **Three operators narrow without a cast** where their range fits: `x & M`, unsigned `x >> k`
    and unsigned `x % M` with a constant `M` or `k`.
13. **Integer overflow panics.** Overflow of `+ - * <<` and negation panics in every build,
    debug and release, in every module, std included; arithmetic inside `#wrapping(...)` wraps.
    Shift counts mask modulo bit-width. `--no-check-overflow` lets all of it wrap. Division by
    zero always panics.
14. **`*const T` and `[]const T` are shallow.** They forbid writes through that view only.
    `*T` converts to `*const T` and to `rawptr`, never back.

## Evaluation

15. **Everything evaluates left to right, once, in written order:** arguments, struct literal
    fields, operands (including struct `==` and mixed-sign comparisons), range bounds and steps,
    the target of an assignment before its value, and the subject of a `case`.
16. **`&&` and `||` short-circuit.**

## Control flow

17. **`if` and `for` conditions are `bool`.** There is no truthiness. `if` (with `else`) and `case`
    may be used as expressions: single-expression branches (`if tls { 443 } else { 80 }`, `.Ok => "ok"`)
    produce their expression, and multi-statement blocks produce a value explicitly with `yield value`
    (or exit with `return`, `fail`, `break`, `continue`, or `#panic`). `#if` and `#case` are statements only.
18. **`for` has four forms:** condition, infinite, range (`a..b`, `a..=b`), and
    over an array, slice, `[..]T`, `map[K]V`, or `str` (`for value in values`, `for *value`,
    `for value, i`; for maps: `for k in m`, `for k, v in m`, `for k, *v in m`). A range steps up
    by one; reverse or custom steps use a condition loop.
19. **`break` and `continue` act only on the innermost loop, or on the loop their label names**
    (`break outer`). There is no `break value`. A `for` with no condition and
    no `break` leaves only by `return` or a panic, so no `return` needs to follow it.
20. **`case` on an enum lists every variant or has `_`; `case` on an integer or `str` always has `_`.**
    `str` also supports `==` and `!=` by byte content; byte slices (`[]const u8`) compare with `bytes.equal`.
21. **`defer` runs at block exit, last first,** on every exit: fall-through, `return`, `break`,
    `continue`.
22. **`#panic` and failed run-time checks end the program.** They print a message and trace and
    call the handler set with `panic.set_handler`; they do not run defers.

## Errors

23. **A function that can fail returns `T!E`.** `E` is an enum or a union of enums (`T!A | B`,
    without parentheses). `T!` and `!` fail with no value. `fn main()` may also
    return `!E`, `!` or `i32!E` (printing the error and exiting non-zero on failure). Failure is a
    return value: no exceptions, no unwinding.
24. **Every failure is handled.** `try` passes it on, `catch fallback` replaces it with a value,
    `catch return ...` / `catch fail ...` / `catch break` / `catch continue` / `catch #panic(...)`
    (and `catch err fail ...`) exit on one line, and `catch err { ... }` handles it in a block; a
    block on a value-returning call must exit with `yield value`, `return`, `fail`, `break`,
    `continue`, or `#panic` unless the value is discarded with `_ = call() catch { ... }`
    (discarding forbids value fallbacks and `yield`). `errdefer` runs only when the function fails.

## Memory

25. **No hidden allocation.** Normal locals live on the stack; dynamic storage (`#alloc`, `[..]T`,
    `map[K]V`, `in region` helpers) lives in an explicit `region { ... }` block (or a struct-owned
    `mem: region` that auto-releases on scope exit, overwrite, `#clear`, or discarded `#remove` /
    `#delete` / `_ =`) and is
    reclaimed in bulk at `}`. Returning a local's address, escaping an inner region, mutating a
    container while a local borrow (including one stored in a local struct) is live, passing
    overlapping mutable borrows of the same local or global at a call site, or storing a local
    address in a global is a compile error.
26. **Safe by default; bounds, nil and alignment are always checked.** Files default to safe Dyn:
    raw pointer `#cast`, `#slice(pointer, count)`, `#volatile_load`/`#volatile_store`,
    untagged `union` field access, `extern`/`export` declarations, `#file(link(...))`, `#file(no_race_check)`,
    and `#asm` require `#file(raw)` at the top of the file, and in multi-threaded programs non-`#file(raw)`
    code requires mutable globals to be `Sync` (`sync.Locked<T>`, `core/sync/atomic`) or
    `thread_local`. `#slice` makes a pointer range you vouch for, and indexing it is checked
    against that count; prefer `bytes.at`, `bytes.view` and `c.array`, which check the range too.
27. **A `nocopy` type is never copied.** Built-in `region`, `[..]T`, and `map[K]V` are `nocopy`,
    along with any `nocopy struct` (including OS resource handles like `fs.File` and `net.Connection`)
    or aggregate containing one. Borrow it with `&value`; `#take(&value)` moves it out and resets
    `value` to its fresh default value (zero, then any struct field defaults).

## The compiler

28. **No code is special.** The compiler treats every module the same, whatever its name or path.
    `core/` and `std/` are ordinary Dyn code that anyone could write.
29. **Builtins start with `#`** and exist only for what the compiler must provide.
    Core language builtins: `#cast`, `#bitcast`, `#wrapping`, `#typeof`, `#type`, `#field`,
    `#variant`, `#meta`, `#has_meta`, `#metaof`, `#if`, `#for`, `#case`, `#target`, `#slice`,
    `#take`, `#alloc`, `#alloc_many`, `#try_alloc`, `#try_alloc_many`, `#clear`, `#push`, `#pop`,
    `#delete`, `#remove`, `#get`, `#set`, `#reserve`, `#try_reserve`, `#assert`, `#panic`, `#load`,
    `#volatile_load`, `#volatile_store` for device registers, and `#asm` for instructions.
    Portable hardware intrinsics: `#sqrt`, `#floor`, `#ceil`, `#trunc`, `#round`, `#fma`, `#clz`,
    `#ctz`, `#popcnt`, and `#simd(.min | .max | .shuffle | .lookup | .movemask | .eq | .lt, ...)`
    where hardware has the instruction.
    File directives: `#file(target(...), raw, link("..."), no_race_check)`.
30. **Debug and release run valid programs the same way.** Debug adds information for debuggers;
    neither mode changes the meaning of a program.
