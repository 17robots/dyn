# Dyn rules

Every rule of the language, in one list. A rule that is not here does not exist; the
[language reference](language.md) gives the details and examples for each one. Library
behavior (std, vendor) is not language and is documented with each module.

## Names and declarations

1. **One namespace per module.** Functions, globals, types and constants share it. Struct
   fields and enum variants have their own scope.
2. **No shadowing.** A local cannot reuse the name of a local, parameter or loop variable that
   is still in scope, or of a global, function or module. A name is free again once its block
   or loop ends.
3. **`:=` declares a mutable local from its value; `name: T` declares one of type `T`.**
   `const` names a compile-time constant. Parameters are mutable copies. Neighbouring parameters
   or struct fields of one type may share it: `fn elapsed(start, end: Instant)`,
   `struct Vec3 { x, y, z: f32 }`.
4. **Zero is a valid value of every type.** A declaration without a value is zero, or its
   struct's field defaults. `#init(p)` makes `*p` that same fresh value.
5. **Types are written in full, with two shorthands.** There are no local type aliases, and
   generic types are inferred only from call arguments, or from the function type a generic
   function is used as. Where an expected type is known (annotation, argument, return, field,
   assignment), `.Variant` names an enum variant and `.{ field: value }` builds a struct literal
   (named fields only).
6. **Generics take `<T>`.** Functions, structs and enums declare type parameters in angle
   brackets, with optional default types such as `<T, E = io.IoErr>`; a call infers them from its
   arguments, fills remaining defaults, or writes them explicitly (`_` leaves a position to be
   inferred or filled from its default), `pool.make<Enemy>(64)`.
   Arguments that give one parameter different types meet at the type the others widen to.

## Values and conversions

7. **Conversions are implicit only when lossless on every target.** `usize` and `isize` count as
   anywhere from 32 to 64 bits. Everything else needs `#cast`. An index or slice bound converts
   to `usize` the same way, so it is an integer of at most 32 bits, `usize` or `isize`; an `i64`
   index needs `#cast(usize, i)` on every target. A negative signed index fails the bounds check.
8. **Literals take the type they go into,** a distinct number type included: `price: Cents = 0`,
   `price == 0`, `price + 1`. So do constant expressions of literals (`100 * 2`) and constants
   declared without a type (`const Ten := 10`). A value of the base type still needs `#cast`.
   With nothing to go into, an integer literal is
   `i32`, a float literal `f64`, a character literal `u32` and a string literal `str`. A string
   literal adapts to `cstr` (NUL-free) or `[]const u8` where expected; `str` coerces one-way to
   read-only `[]const u8` (and `#load("...")` adapts to `str` when valid UTF-8), while `[]const u8`
   converts to `str` explicitly via `#cast(str, bytes)`.
   A range of two literals counts in `usize`.
9. **Mixed number operands meet at the wider type** when one widens to the other without loss.
10. **Arithmetic is target-typed.** Where a value goes into a wider number type of the same kind
   (integer or float), the operators compute in that type. `#cast` and `:=` give no target.
11. **Signed and unsigned integers compare by value.** One operand is read twice, so at least one
    side must contain no calls.
12. **Three operators narrow without a cast** where their range fits: `x & M`, unsigned `x >> k`
    and unsigned `x % M` with a constant `M` or `k`.
13. **Integer overflow panics.** Overflow of `+ - * <<` and negation panics in every build,
    debug and release, in every module, std included; arithmetic inside `#wrapping(...)` wraps.
    `--no-check-overflow` lets all of it wrap. Division by zero always panics.
14. **`*const T` and `[]const T` are shallow.** They forbid writes through that view only.
    `*T` converts to `*const T` and to `rawptr`, never back.

## Evaluation

15. **Everything evaluates left to right, once, in written order:** arguments, struct literal
    fields, operands, range bounds and steps, the target of an assignment before its value, and
    the subject of a `case`.
16. **`&&` and `||` short-circuit.**

## Control flow

17. **`if` and `for` conditions are `bool`.** There is no truthiness. `if cond { a } else { b }`
    and `case x { ... }` also work as expressions; multi-statement branches yield a value with
    `break value` or exit via `return`, `fail`, `break`, `continue` or `#panic`.
18. **`for` has four forms:** condition, infinite, range (`a..b`, `a..=b`, `#reverse(a..b)`), and
    over an array, slice, `[..]T`, `map[K]V`, or `str` (`for value in values`, `for *value`,
    `for value, i`; for maps: `for k in m`, `for k, v in m`, `for k, *v in m`). A range steps by
    one; any other step is a condition loop.
19. **`break` and `continue` act on the innermost loop, or on the loop their label names**
    (`break outer`). `break value` is the one exception (rule 24). A `for` with no condition and
    no `break` leaves only by `return` or a panic, so no `return` needs to follow it.
20. **`case` on an enum lists every variant or has `_`; `case` on an integer or `str` always has `_`.**
    `str` also supports `==` and `!=` by byte content; byte slices (`[]const u8`) compare with `bytes.equal`.
21. **`defer` runs at block exit, last first,** on every exit: fall-through, `return`, `break`,
    `continue`.
22. **`#panic` and failed run-time checks end the program.** They print a message and trace and
    call the handler set with `panic.set_handler`; they do not run defers.

## Errors

23. **A function that can fail returns `T!E`.** `E` is an enum or a union of enums (`A | B`);
    `T!` and `!` fail with no value. `fn main()` may also return `!E`, `!` or `i32!E` (printing
    the error and exiting non-zero on failure). Failure is a return value: no exceptions, no unwinding.
24. **Every failure is handled.** `try` passes it on, `catch fallback` replaces it with a value,
    and `catch err { ... }` handles it; a block on a call with a value must leave with
    `break value`, `return`, `fail`, `break`, `continue` or `#panic`. `break value` ends the
    innermost such block, even from a loop inside it, and the value, typed like a fallback,
    becomes the catch's result. `break name` names a value only when no enclosing loop has that
    label. `errdefer` runs only when the function fails.

## Memory

25. **No hidden allocation.** Normal locals live on the stack; dynamic storage (`#alloc`, `[..]T`,
    `map[K]V`, `in region` helpers) lives in an explicit `region { ... }` block (or a struct-owned
    `mem: region` that auto-releases on scope exit, overwrite, `#delete`, and `#clear`) and is
    reclaimed in bulk at `}`. Returning a local's address, escaping an inner region, mutating a
    container while a local borrow is live, or storing a local address in a global is a compile error.
26. **Bounds, nil and alignment are always checked.** `#slice(pointer, count)` makes a pointer
    range you vouch for, and indexing it is checked against that count. Prefer `bytes.at`,
    `bytes.view` and `c.array`, which check the range too.
27. **A `nocopy` type is never copied.** Built-in `region`, `[..]T`, and `map[K]V` are `nocopy`,
    along with any `nocopy struct` or aggregate containing one. Borrow it with `&value`; `#take(&value)`
    moves it out and leaves `value` fresh.

## The compiler

28. **No code is special.** The compiler treats every module the same, whatever its name or path.
    Std, core and heap are ordinary Dyn code that anyone could write.
29. **Builtins start with `#`** and exist only for what the compiler must provide: `#cast`,
    `#bitcast`, `#wrapping`, `#sizeof`, `#alignof`, `#offsetof`, `#typeof`, `#variants`, `#slice`, `#init`,
    `#take`, `#alloc`, `#try_alloc`, `#clear`, `#adopt`, `#clone`, `#push`, `#pop`, `#delete`, `#reserve`, `#upsert`,
    `#tie`, `#race_sync`, `#assert`, `#panic`, `#reverse`, `#max`, `#min`, `#load`,
    `#sqrt`, `#floor`, `#ceil`, `#trunc`, `#round`, `#fma` where hardware has the
    instruction, `#volatile_load`, `#volatile_store` for device registers, and `#asm` for
    instructions. File directives: `#target`, `#link`, and `#no_race_check`.
30. **Debug and release run valid programs the same way.** Debug adds information for debuggers;
    neither mode changes the meaning of a program.
