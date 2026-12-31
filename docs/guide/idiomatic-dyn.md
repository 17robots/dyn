# Idiomatic Dyn

This is the practical reference for writing clear, correct Dyn. For exact language rules, see
the [language reference](language.md); for the standard library, see [std](std.md); for layout and naming, see [style](style.md).

## The basic shape

A directory is one module. All immediate `.dyn` files share a namespace. Put the executable entry
point in `main.dyn`: `fn main()`, or `fn main() i32` to return the process exit code. `main` is
never `pub` and takes no parameters (call `process.start()` for the arguments). Import other modules with
`use`, and qualify imported declarations. Import aliases are shared by all files in the
module. Repeating an alias for the same module in another file is accepted and
internally deduplicated; different aliases may also refer to the same module.
An alias cannot refer to different modules. Duplicate aliases within one file are
errors; importing the same module under multiple aliases within one file is a
`dyn vet` finding. Run `dyn vet` next to `dyn check`: it also reports print templates whose
specs or value count are wrong.

```dyn
use "std/console"

fn greeting(name: str) {
  console.println("hello, {}", name)
}

fn main() {
  greeting("Dyn")
}
```

Prefer inferred locals when the type is obvious. Write the type when it documents an important
boundary, controls integer width, or declares zero-initialized storage.

```dyn
count := 3                 // inferred
offset: isize = 0         // explicit representation
buffer: [4096]u8          // fixed stack storage, zero-filled
```

Names never shadow: a local cannot reuse the name of anything still in scope, in the same block or
a nested one, nor the name of a global, function or module. Pick a new name
(`parsed := parse(text)`) or reassign the existing variable. A name is free again once its block
or loop ends. Use
`const` for compile-time constants and single-field structs for values that must not mix by accident.

```dyn
const BufferCapacity: usize = 4096
struct UserId { raw: u32 }
```

Fixed-array lengths accept integer constants, simple nonnegative constant
arithmetic (`[BufferCapacity]u8`, `[4 * 1024]u8`), or `[_]T` on a variable
or constant initialized with an array literal (`routes: [_]Route = [...]`).
They do not accept runtime lengths. See the tested
[memory patterns](memory-patterns.md) for complete examples.

## Choose storage from how long it is needed

Dyn does not hide allocation: a plain `fn` without `in region` or a `region` block cannot
heap-allocate. Start by deciding how long the value must live:

- Small, fixed, local value: ordinary local or fixed array on the stack.
- Output whose maximum size is known: caller-provided slice (or `fmt.Buffer`).
- Temporary or scoped dynamic work: a lexical `region { ... }` block (reclaimed in bulk at `}`).
- Bounded zero-syscall scratch: a fixed-buffer `region scratch(buf[..]) { ... }`.
- Long-lived independent object with variable-sized data: a struct owning a `mem: region` field
  (auto-released on scope exit, overwrite, `#delete`, or `#clear`).
- Foreign or OS resource: `nocopy struct` handles (`fs.File`, `fs.Directory`, `net.Connection`,
  `process.Child`, `event.Queue`, etc.)—borrow with `&h`, move with `#take(&h)`, and close
  explicitly with `defer`.

```dyn
fn do_work() {
  region scratch(limit: 64 * 1024) {
    bytes := #alloc_many(u8, 1024)
    _ = bytes
    // bytes is reclaimed automatically when scratch exits at `}`.
  }
}

fn main() {
  do_work()
}
```

A function that allocates into the caller's active region declares `in region` (or `in region out`
to bind `out: *region` so it can open an inner scratch region and switch back with `in out { ... }`):

```dyn
use "core/mem"
use "core/strings"

fn build_greeting(name: str) str in region out {
  region scratch(from: &out) {
    tmp := strings.format("hello, {}!", name)
    in out {
      return mem.clone(tmp)
    }
  }
}
```

Lexical regions keep a 128-byte header on the stack and recycle their primary OS block across
consecutive scopes (~5 ns). Configure a region with `from: &parent`, `limit: N`, `block: N`, or
`label: "name"`. Allocations succeed or panic safely (like an out-of-bounds index); use
`#try_alloc`, `#try_alloc_many`, or `#try_reserve` when allocating untrusted sizes or handling
exhaustion on a `limit:` region, and size `limit:` from your workload using `--region-stats`.

For per-frame or per-request loops where last frame's data must stay readable for one more frame,
keep two `region` handles on a struct, swap them with `#take`, and `#clear` the older one each
frame. For everyday growable lists, maps, and sets inside a region, use built-in `[..]T`,
`map[K]V`, and `map[K]bool`. For an input-dependent fixed slice, use `#alloc_many(Item, count)`: it
checks the size multiplication and returns zeroed `[]Item`.

## Slices, strings, arrays, and pointers

`str` is the distinct immutable text type (pointer and byte count, not zero-terminated, supporting
`==`/`!=` and `case`), `[]const u8` is a read-only byte slice, and `cstr` is a NUL-terminated C
string pointer. String literals default to `str` and adapt to `[]const u8` or `cstr` where
expected; `str` coerces implicitly to `[]const u8`, while `[]const u8` converts to `str`
explicitly via `#cast(str, bytes)`. Source text is UTF-8, but external bytes arrive unchecked:
validate them with `utf8.valid` (`core/unicode/utf8`) where it matters. `const` stops writes
through this view only; another `[]u8` of the same memory can still change the bytes. Slices and
pointers borrow storage; they do not own it.

```dyn
storage: [64]u8
whole := storage[..]
prefix := whole[..8]
length := prefix.len
```

Use arrays for fixed-size owned values and slices for views or API boundaries. Prefer slices over a
pointer plus a separate count. Bounds are checked.

Use `*T` only when you need identity, mutation through a reference, an optional value (`nil`), or an
FFI boundary. Use `*const T` for read-only borrowing. `rawptr` is only for untyped OS/foreign memory;
cast it to a typed pointer before access.

```dyn
fn increment(value: *i32) {
  value.* += 1
}

fn main() {
  value: i32 = 4
  increment(&value)
}
```

Do not keep a pointer or slice after its stack frame, `region`, or mapping has ended. The compiler
rejects region escapes and local container-borrow invalidation at compile time; bounds, nil, and
alignment are always checked, and `--check-memory` faults stale accesses at runtime. The
[four memory rules](memory.md#four-rules) are the whole model.

## Functions and conversions

Pass small values and descriptors by value. Pass large mutable state by pointer. Use a const pointer
when a function only observes a struct.

```dyn
fn lookup(app: *const App, id: UserId) *const User {
  // Return nil when absence is ordinary.
  return nil
}
```

Implicit numeric conversion happens only when every source value is exactly representable on every
target. Thus `u32 -> usize`, `i32 -> isize`, `u8 -> f64` and `i32 -> f64` are implicit, while
`i32 -> usize`, `u64 -> usize`, `i64 -> f64`, and narrowing conversions require `#cast`.

Use native variadics through their named slice:

```dyn
fn sum(values: ...usize) usize {
  total: usize = 0
  for value in values { total += value }
  return total
}
```

Use `...any` only when heterogeneous values are genuinely useful. Values in an `any` pack are
borrowed; inspect them with an exhaustive type `case` and do not retain them.

Dyn has no closures. For stateless callbacks, comparators, or custom `map` key hooks, you can write
a non-capturing inline function literal (`fn(a: i32, b: i32) bool { return a < b }`) which compiles
to an ordinary function pointer with no hidden allocation. A function value that needs outside state
takes it explicitly as a context pointer, and the API that calls it passes the pointer through:
`sort.sort_by_ctx` sorts by a `less` that also receives `*C`, here the scores that the indices name.

```dyn
use "core/sort"

fn higher(a: usize, b: usize, scores: *const []const i32) bool {
  return scores.*[a] > scores.*[b]
}

fn rank(order: []usize, scores: []const i32) {
  sort.sort_by_ctx(order, higher, &scores)
}
```

## Errors and cleanup

Dyn has one error model: plain `T!E` return values where `E` is an enum or a union of enums.
Write paren-free error unions `T!A | B` or `!A | B` when a function can fail in more than one
module's way (parentheses `T!(A | B)` are optional). Small `T!E` values (<= 24 bytes on 64-bit
targets) return in registers, with no heap allocation and no unwinding. `try` passes a failure up,
running `defer` and `errdefer` on the way; `catch` handles it where the program knows what to do.
`core/io`, `std/fs` and `std/process` fail with `io.IoErr`, and printing one gives its meaning
("not found"). Plain `io.IoErr` values stay compact without carrying a heap-allocated message; when
a caller wants structured operation/subject/OS-code diagnostics, the `core/io.ErrorContext` helpers
(and `*_with_context` variants across `std/fs`, `std/net`, `std/db`, and `vendor/sqlite`) capture it
explicitly, or the code that catches the error names what it was working on:

```dyn
fn copy(path: str, copy_path: str) !io.IoErr in region {
  text := try fs.read_all(path, 1 << 20)
  try fs.write_all(copy_path, text)
}
```

```dyn
region {
  copy(path, copy_path) catch err {
    console.eprintln("tool: copy {}: {}", path, err)
    return 1
  }
}
```

React to one kind with `case`: `.NotFound => { ... }`, `_ => fail err`.

`if` and `case` are statements only, and `break` only exits loops (there is no `break value`).
Use `catch fallback` to substitute a default value, or `catch err { ... }` to handle a failure in
a block. On a value-returning call, a `catch` block must exit with `return`, `fail`, `break`,
`continue`, or `#panic` (on a void call it may fall through, as in `catch {}`):

```dyn
limit := parse.value<u32>(text) catch 100
```

When you need to log a warning and still use a default, wrap the fallback in a small helper
function so `return` exits the helper cleanly with the default value:

```dyn
fn parse_limit(text: str) u32 {
  return parse.value<u32>(text) catch err {
    console.eprintln("limit {} is invalid ({}); using 100", text, err)
    return 100
  }
}
```

Parsers and decoders (`core/encoding/*`, `core/parse`, `core/semver`, URLs and
HTTP heads) fail with `parse.ParseErr`: `Invalid(offset)` for malformed input
or `TooLarge(offset)` past a limit, with the byte offset where it went wrong.
A lookup fails with `NotFound` when the value is missing and `InvalidInput`
when it is there but wrong, so an optional value takes a default:

```dyn
fn settings(root: *const json.Value) Settings!io.IoErr {
  port := try json.get<i64>(root, "port")         // required
  debug := json.get<bool>(root, "debug") catch false
  return .{ port: port, debug: debug }
}
```

Iterators advance with `next(&it)` returning `bool` (infallible) or `bool!E` (fallible) and store
the current element in `it.item`; reaching the end returns `false` rather than failing. Cleanup
cannot fail (`fs.close(&file)`), so it works in a `defer` after any failure, and OS handles are
`nocopy struct` values so they cannot be accidentally copied or double-closed.

### Writing a library

1. **Return `T!E`.** System work fails with `io.IoErr`; decoders fail with
   `parse.ParseErr` and the byte offset. A module whose failures mean
   something of their own declares an enum for them, such as `flags.ArgsErr`
   or `text_edits.EditErr`. A core module that cannot use `core/io`, such as a
   crypto primitive, fails with a bare `!`.
2. **Pass failures up with `try`.** A failure from `fs` or `json` reaches your
   caller unchanged; there is nothing to translate. Fail with your own with
   `fail .InvalidInput` or `fail .Invalid(offset)`. A native error code
   becomes an `io.IoErr` with `io.linux_err` and its siblings.
3. **A builder keeps its first failure.** A writer into fixed storage
   (`fmt.Buffer`, the HTML and JSON writers) does nothing after a write does
   not fit, and its `finish` fails once at the end, so the writes read
   straight through.

```dyn
pub fn unpack(data: []const u8, limit: usize) []const u8!parse.ParseErr in region {
  inflated := try deflate.decompress(data)
  if inflated.value.len > limit {
    fail .TooLarge(limit)
  }
  return inflated.value
}
```

Other outcomes are values, not failures:

- **Absence in containers:** `core/container/{list,chain,slot_map,chunk}` pops and lookups return
  `*T!` (failing when empty or absent, with no sentinel stub). Built-in `map[K]V` lookup `#get(&m, k)`
  returns `*V!` (or `*const V!`), while `k in m` tests membership
  without a catch and `#set(&m, k, v)` inserts or overwrites.
- **A search that misses fails:** every byte `find*` (`bytes.find`,
  `find_byte`, `find_last`) and `sort.search` returns `usize!`. Handle the
  miss with `try`, a fallback such as `bytes.find(text, ",") catch text.len`,
  or `catch { ... }`.
- **Iterators** advance with `next(&it)` (or `next_entry`, `next_line`, etc.) returning `bool`
  (infallible) or `bool!E` (fallible), storing the current element in `it.item`, and returning
  `false` at the end. Byte streams (`io.Reader`, `fs.File`) still signal EOF by returning `0`
  bytes read. A step with several normal outcomes says so in an enum, such as
  `Want.Read`/`Want.Write` for a nonblocking socket.
- **Yes-or-no questions** return `bool`: `is_*`, `has_*`, `valid`, `verify`,
  `try_lock`.
- **"Not now" from a non-blocking `try_*` call** is an ordinary value, never
  a failure: `sync.try_send` and `try_receive` return `false`, and
  `socket.try_send` and `try_receive` an `Attempt` with `blocked` set.
- **Math does not fail:** degenerate input (a singular matrix, a zero axis)
  gives the zero value.
- **Invalid UTF-8 or UTF-16 is data:** `utf8.decode` and `utf16.decode`
  return U+FFFD with `valid` false, so text keeps flowing. This is the one
  decode result that carries `valid`; every other decoder fails.
- **A broken invariant** is `#panic`. There is no recovery.

A fallible iterator loop passes failures up with `try` directly in the `for` condition, and an
infallible one loops until `next` returns `false`:

```dyn
dir := try fs.open_directory(path, storage[..])
defer fs.close_directory(&dir)
for try fs.next_entry(&dir) {
  entry := dir.item
  apply(entry)
}
```

```dyn
parts := bytes.splitter(text, ",")
for bytes.next(&parts) {
  part := parts.item
  apply(part)
}
```

`#pop(&xs)` on `[..]T` and `ring.pop` on `core/container/ring` return `T!` and fail
when the container is empty: `last := try #pop(&items)`, or `#pop(&items) catch fallback`.

Ownership is independent of success: say whether a returned slice borrows the
input, occupies caller storage, or lives in the active `region`.

Use `defer` immediately after acquiring a resource. Defers run in LIFO order on normal scope exit
and control transfer; a panic does not run them.

```dyn
resource := acquire()
if resource == nil { return false }
defer { release(resource) }
```

## Control flow and data modeling

Prefer early returns for invalid input and failure. For choosing a value, runtime `if` (with `else`)
and `case` work as expressions (`port := if tls { 443 } else { 80 }`, or `yield value` in
multi-statement blocks). Use `case` when modeling a closed set; every case must be exhaustive. Where the target
type is known, write `.Variant` for enum variants, `.{ field: value }` for struct literals, and
`Config{ port }` for field punning (`dyn fix` normalizes enum/struct shorthands). Use a payload enum when alternatives carry different data:

```dyn
enum State { Pending, Complete(usize) }

fn describe(state: State) str {
  case state {
    .Pending => return "pending"
    .Complete(_) => return "complete"
  }
}
```

Use `for item in values` when copying each element is fine. Use `for *item` when mutating array,
slice, or `[..]T` elements in place. Use `for item, i in values` (or `for *item, i`) when the body
needs the element and its `usize` index. For `map[K]V`, use `for k in m`, `for k, v in m`, or
`for k, *v in m`. Use `for i in 0..count` for index loops instead of a manual counter; use `..=`
when the last value is included. To walk backwards, use a condition loop (`i := values.len; for i > 0 { i -= 1; ... }`). For iterators such as
`bytes.lines(text)`, `bytes.splitter(text, sep)`, `parse.integers(line)`, or `fs.open_directory`,
walk them with a condition loop and read `.item`:
`lines := bytes.lines(text); for bytes.next_line(&lines) { line := lines.item ... }`, or
`for try fs.next_entry(&dir) { entry := dir.item ... }`. Use condition-form `for condition` or bare `for {}` for state
machines and event loops. Loop and block names are reusable once their scope ends, so consecutive
loops can all use `i` or `value`.

Use structs for related state and unsigned integer constants or single-field structs for bit masks. Enums represent one
choice, not an arbitrary collection of flags.

## Text and I/O

`core/io` owns the small `Reader`/`Writer` seam and formatted output to any writer;
`std/console` owns the standard streams and printing to them. `core/fmt` remains useful when text
must first be constructed in caller-owned storage. None of these require printing to be a compiler
builtin or allocate implicitly.

```dyn
use "core/io"
use "std/console"

console.println("count: {}", count)
try io.println_to(log_file, "count: {}", count)
```

`console.print` and `console.println` write to standard output and `console.eprint` and
`console.eprintln` to standard error; they ignore write failures such as a closed pipe.
`console.stdin()`, `console.stdout()` and `console.stderr()` are the streams themselves, as
`io.Reader` and `io.Writer` values. `io.print_to` and `io.println_to` take any writer and return
`!io.IoErr`. All of them support `{}` substitutions and `{{`/`}}` literal braces.
`std/terminal` provides terminal controls.

A `Reader` or `Writer` is a data pointer and one function that returns `usize!io.IoErr`. `io.read`
returns the count read, 0 at the end of the stream:

```dyn
for {
  count := try io.read(reader, chunk[..])
  if count == 0 { break }
  use_bytes(chunk[..count])
}
```

`io.write` writes everything, `io.read_exact` fills its buffer or fails if the stream ends partway,
and `io.copy` copies a reader to a writer.
Treat partial operations and native errors as ordinary results. Do not assume text is C-compatible;
use `core/c` helpers at explicit FFI boundaries.

## Metaprogramming and reflection

Use plain structs, tagged `enum`s, and concrete functions for application logic. Reserve compile-time
reflection for data-driven library plumbing (codecs, DB row mappers, formatters, CLI parsers) and
pluggable checkers. There is one way for each job:

- **Attach compile-time data or checker tags:** `#meta(...)` in trailing header position
  (`struct S #meta(Tag)`, `fn f() R #meta(Tag)`, `x: T #meta(Tag)`, `<T: struct #meta(Tag)>`), or at
  the top of a file for whole-file rules.
- **Check or require metadata:** `#has_meta(target, Tag)` in expressions and `<T: #has_meta(Tag)>`
  in generic signatures (combine multiple constraints with `&`).
- **Read metadata fields:** `#metaof(target, Tag)` (compile-time constant, zero runtime cost).
- **Inspect types and unroll members:** `#typeof(T)` + `#for f in #typeof(T).fields` + `#field(x, f)` /
  `#type(f.type_id)` for structs, `#variant` for enums, `#case T` for exact type dispatch, and `#if`
  for property checks.
- **Put public bounds in the signature** (`<T: struct & #has_meta(Packet)>`, `<T: f32 | f64>`,
  `<T #meta(sync_check.Send)>`) instead of leaving `<T>` unconstrained and failing deep inside the body.
- **No `#[derive]` or marker-tag soup:** plain structs already work with zero `#meta(...)` tags for
  defaults, `==`, all `core/encoding/*` codecs, `std/db/postgres`, `vendor/sqlite`, and `sync_check.Send`.
  Only attach `#meta(...)` for field overrides (`Skip`, `Name`), real config data (prefer **one** config
  struct with defaulted fields over a pile of empty marker tags), or checker boundaries on functions/params.

## C interoperability

Keep foreign declarations narrow and wrap them with a Dyn-shaped API. State ownership in the wrapper.

```dyn
extern fn native_read "read"(descriptor: i32, data: rawptr, count: usize) isize
```

Pass explicit `--link` inputs. C variadics are only for foreign ABI declarations and accept the C-safe
promoted types. Do not expose Dyn slices, strings, or `any` as if they were C values.

## Practical rules

- Make allocation visible in function signatures (`in region`) and document what each result borrows.
- Let callers provide buffers or active regions; do not allocate secretly.
- Group allocations by how long they are needed in lexical `region { ... }` blocks or struct-owned `mem: region` fields.
- Wrap loop-local work in an inner `region scratch { ... }` so outer regions do not grow per iteration.
- Prefer `[]const u8` and `*const T` when mutation is unnecessary.
- Use lossless implicit conversions; make lossy intent visible with `#cast`.
- Check expected failures; panic only when continuing would violate an invariant.
- Make zero a useful empty or inactive value; empty `region`, `[..]T`, and `map[K]V` fields initialize lazily on first use.
- Keep imported names qualified and publish only the module's intended API.
- Use `_ = function()` when intentionally discarding a non-void result.
- Compile with `dyn check DIR`; test debug and release builds.

## Check errors once

When several steps can fail, `try` each one and handle the failure once, where the program knows
what to do with it.

```dyn
use "std/fs"
use "core/io"

fn save(path: str) !io.IoErr {
  file := try fs.create(path)
  defer fs.close(&file)
  try fs.write(&file, "name: ")
  try fs.write(&file, "dyn\n")
}
```

The code stays straight, a failure stops the remaining work, and the `defer` still closes the
`nocopy` file handle.
