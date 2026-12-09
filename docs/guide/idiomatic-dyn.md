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

fn greeting(name: []const u8) {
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
`const` for compile-time constants and `distinct type` for values that must not mix by accident.

```dyn
const BufferCapacity: usize = 4096
distinct type UserId = u32
```

Fixed-array lengths accept integer constants, simple nonnegative constant
arithmetic (`[BufferCapacity]u8`, `[4 * mem.KiB]u8`), or `[_]T` on a variable
or constant initialized with an array literal (`routes: [_]Route = [...]`).
They do not accept runtime lengths. See the tested
[memory patterns](memory-patterns.md) for complete examples.

## Choose storage from how long it is needed

Dyn does not hide allocation. Start by deciding how long the value must live.

- Small, fixed, local value: ordinary local or fixed array.
- Output whose maximum size is known: caller-provided slice.
- Many values needed for the same span: arena.
- Temporary work inside a function: mark and rewind a scratch arena.
- Per-frame or per-request data: reset a dedicated arena after each iteration.
- Foreign or OS resource: use its explicit acquire/release pair.

```dyn
use "heap/mem"

fn do_work(scratch: *mem.Arena) {
  mark := mem.arena_mark(scratch)
  defer { mem.arena_rewind(scratch, mark) }

  bytes := mem.push_bytes(scratch, 1024)
  _ = bytes
  // bytes becomes invalid when this function rewinds scratch.
}

fn main() {
  root := mem.arena_alloc(mem.MiB)
  defer mem.arena_release(root)
  do_work(root)
}
```

An arena is a `*mem.Arena`, with its header in its first backing block. Create it
explicitly: `mem.arena_alloc(0)` chooses the target's default block size. Owned
arenas add blocks when needed without moving earlier allocations. For a backing
budget, use `mem.arena_from_source(mem.pages(limit))`; the limit includes every
block's header. Pushes succeed or panic, like an index out of range.

A nil owner pointer is inactive, not a lazily allocating arena. Pass the pointer
directly. Never copy or reconstruct a live header through `arena.*`; pointer
handles do not enforce uncopiability. Reset invalidates all allocations and frees
later blocks, retaining the first block. Rewind invalidates later allocations and
frees blocks added after the mark. Release invalidates the arena pointer too:
release an owner once, then discard or nil the pointer. Releasing nil is safe.

Where running out is an expected outcome, such as a fixed buffer sized for
typical input, `mem.try_push<T>`, `try_push_array<T>`, `try_push_value` and
`try_push_bytes` fail with `mem.AllocErr` instead of panicking.

Caller-buffer arenas never grow. The aligned header consumes `mem.ArenaHeader`
bytes plus up to 15 initial alignment bytes, so provide payload size plus
`mem.ArenaBufferOverhead` bytes to guarantee that payload capacity. A smaller
buffer that cannot hold the header panics. After releasing a buffer arena,
initialize its backing with `arena_from_buffer` again before reuse.

For long-running programs, partition one root arena by how long each part is needed:

```dyn
root := mem.arena_alloc(mem.MiB)
defer mem.arena_release(root)
permanent := mem.arena_from_source(mem.within(root, 512 * mem.KiB))
frame := mem.arena_from_source(mem.within(root, 256 * mem.KiB))
scratch := mem.arena_from_source(mem.within(root, 256 * mem.KiB))
```

Store application state in `permanent`, reset `frame` once per loop/request, and rewind `scratch`
inside temporary operations. Each child takes its blocks from the parent as it
grows, and each child limit includes its blocks' headers. A result returned from a scratch operation must be copied
into storage that lives long enough.

`mem.KiB`, `mem.MiB`, and `mem.GiB` express binary byte units, not recommended
budgets. The capacities above are illustrative. Name application limits and measure
use with `mem.arena_used` before selecting budgets. For an input-dependent array count, use
`mem.push_array<Item>(arena, count)`: it checks the size multiplication and returns
zeroed `[]Item`.

## Slices, strings, arrays, and pointers

A string is a `[]const u8`: a pointer and a byte count, not zero-terminated. Text from source files
is UTF-8, but the type does not guarantee it: check outside input with `utf8.valid`
(`core/unicode/utf8`) where it matters. `const` stops writes through this view only; another `[]u8`
of the same memory can still change the bytes. Slices and pointers borrow storage; they do not own it.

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

Do not keep a pointer or slice after its stack frame, arena mark, reset, or mapping has ended. Dyn
checks bounds, nil, and alignment always; `--check-memory` catches a use after the memory went
away. The [four memory rules](memory.md#four-rules) are the whole model.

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
`i32 -> usize`, `u64 -> usize`, `i64 -> f64`, narrowing, and distinct-type conversion require `#cast`.
A literal needs no cast into a distinct type: `id: UserId = 7`.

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

Dyn has no closures. A function value that needs outside state takes it as a context pointer, and
the API that calls it passes the pointer through: `sort.sort_by_ctx` sorts by a `less` that also
receives `*C`, here the scores that the indices name.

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

A function that can fail returns `T!E`: its value, or an error `E`. `E` is
an enum, or a union of enums (`FsErr | ParseErr`) when a function can fail in
more than one module's way. `try` passes a failure up, running `defer` and
`errdefer` on the way; `catch` handles it where the program knows what to do.
`core/io`, `std/fs` and `std/process` fail with `io.IoErr`, and printing one
gives its meaning ("not found"). The error does not carry the path, so the
code that catches it names what it was working on:

```dyn
fn copy(arena: *mem.Arena, path: []const u8, copy_path: []const u8) !io.IoErr {
  text := try fs.read_all(arena, path, 1 << 20)
  try fs.write_all(copy_path, text)
}
```

```dyn
copy(arena, path, copy_path) catch err {
  console.eprintln("tool: copy {}: {}", path, err)
  return 1
}
```

React to one kind with `case`: `.NotFound => { ... }`, `_ => { fail err }`.
When an application layer needs human-readable messages with context (paths,
names, nested operations) without inventing ad-hoc `{ ok: bool, error: str }`
structs, return `T!errors.Err` from `heap/errors`:

```dyn
raw := fs.read_all(arena, path, mem.MiB) catch err {
  fail errors.wrap(arena, err, "reading config {}", path)
}
```

`errors.message(err)` yields the formatted message, and `errors.io_cause(err)` /
`errors.parse_cause(err)` preserve the underlying cause across nested wraps.

To report a failure and go on with a value, end the block with `break value`;
use `catch fallback` when there is nothing to report:

```dyn
limit := parse.value<u32>(text) catch {
  console.eprintln("limit {} is not a number; using 100", text)
  break 100
}
```

Parsers and decoders (`heap/encoding/*`, `core/parse`, `core/semver`, URLs and
HTTP heads) fail with `parse.ParseErr`: `Invalid(offset)` for malformed input
or `TooLarge(offset)` past a limit, with the byte offset where it went wrong.
A lookup fails with `NotFound` when the value is missing and `InvalidInput`
when it is there but wrong, so an optional value takes a default:

```dyn
fn settings(root: *const json.Value) Settings!io.IoErr {
  port := try json.get<i64>(root, "port")         // required
  debug := json.get<bool>(root, "debug") catch false
  return Settings{ port: port, debug: debug }
}
```

Iterators return their value and set `ended` on their state at the end;
the end of the input is not a failure. Cleanup cannot fail (`fs.close`,
`mem.arena_release`), so it works in a `defer` after any failure.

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
pub fn unpack(arena: *mem.Arena, data: []const u8, limit: usize) []const u8!parse.ParseErr {
  inflated := try deflate.decompress(arena, data)
  if inflated.value.len > limit {
    fail .TooLarge(limit)
  }
  return inflated.value
}
```

Other outcomes are values, not failures:

- **Absence in memory you own:** tree navigation returns an empty stub.
  `map.get` fails with `NotFound`, like lookups into input (JSON, INI,
  HTTP); `map.contains` and `map.get_or` answer without a catch.
- **A search that misses fails:** every byte `find*` (`bytes.find`,
  `find_byte`, `find_last`) and `sort.search` returns `usize!`. Handle the
  miss with `try`, a fallback such as `bytes.find(text, ",") catch text.len`,
  or `catch { ... }`.
- **The end of an iterator** is `ended` on its state, set by the call that
  found nothing left; it is the one end-of-input flag. A field that says one
  unit is whole, such as `websocket.WebSocketFrame.complete`, is not about
  the end of the input. A step with several normal outcomes says so in an
  enum, such as `Want.Read`/`Want.Write` for a nonblocking socket.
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

A scanner loop passes a failure up with `try` and stops at `ended`:

```dyn
reader := bufio.reader(input, storage[..])
for {
  line := try bufio.read_line(&reader)
  if reader.ended {
    break
  }
  apply(line)
}
```

`pop` on `heap/container/array` and `core/container/ring` returns `T!` and fails
when the container is empty: `last := try array.pop(&items)`, or
`array.pop(&items) catch fallback`.

Ownership is independent of success: say whether a returned slice borrows the
input, occupies caller storage or lives in a supplied arena, and never allocate
on failure.

Use `defer` immediately after acquiring a resource. Defers run in LIFO order on normal scope exit
and control transfer; a panic does not run them.

```dyn
resource := acquire()
if resource == nil { return false }
defer { release(resource) }
```

## Control flow and data modeling

Prefer early returns for invalid input and failure. Use `case` when modeling a closed set; every case
must be exhaustive. Use a kind enum beside a struct when the alternatives carry different data.

```dyn
enum State { Pending, Complete(usize) }

fn describe(state: State) []const u8 {
  case state {
    State.Pending => { return "pending" }
    State.Complete(_) => { return "complete" }
  }
}
```

Use `for item in values` when copying each element is fine. Use `for *item` when mutating array/slice
elements in place. Use `for item, i in values` (or `for *item, i`) when the body needs the element
and its `usize` index. Use `for i in 0..count` for index loops instead of a manual counter; use `..=`
when the last value is included. Use `for i in #reverse(0..count)` or `for value in
#reverse(values)` to walk backwards instead of a manual down-counter. Use `for line in
bytes.lines(text)` (or `map.walk`, `set.walk`, `parse.integers`) instead of a `for next(&it)` loop
that reads `it.item` by hand; give your own iterator struct an `item` field and a `next...` function
to get the same form. Use condition-form `for condition` or bare `for {}` for state
machines and event loops. Loop and block names are reusable once their scope ends, so consecutive
loops can all use `i` or `value`.

Use structs for related state and distinct unsigned integer types for bit masks. Enums represent one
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
use `heap/c` helpers at explicit FFI boundaries.

## C interoperability

Keep foreign declarations narrow and wrap them with a Dyn-shaped API. State ownership in the wrapper.

```dyn
extern fn native_read "read"(descriptor: i32, data: rawptr, count: usize) isize
```

Pass explicit `--link` inputs. C variadics are only for foreign ABI declarations and accept the C-safe
promoted types. Do not expose Dyn slices, strings, or `any` as if they were C values.

## Practical rules

- Make ownership visible in parameter names and documentation: say which arena a result lives in.
- Let callers provide buffers or arenas; do not allocate secretly.
- Group allocations by how long they are needed instead of freeing objects individually.
- Use scratch results before the scratch arena is rewound or released.
- Prefer `[]const u8` and `*const T` when mutation is unnecessary.
- Use lossless implicit conversions; make lossy intent visible with `#cast`.
- Check expected failures; panic only when continuing would violate an invariant.
- Make zero a useful empty or inactive value; initialize arena pointers before allocation.
- Keep imported names qualified and publish only the module's intended API.
- Use `_ = function()` when intentionally discarding a non-void result.
- Compile with `dyn check DIR`; test debug and release builds.

## Check errors once

When several steps can fail, `try` each one and handle the failure once, where the program knows
what to do with it.

```dyn
use "std/fs"
use "core/io"

fn save(path: []const u8) !io.IoErr {
  file := try fs.create(path)
  defer fs.close(&file)
  try fs.write(&file, "name: ")
  try fs.write(&file, "dyn\n")
}
```

The code stays straight, a failure stops the remaining work, and the `defer` still closes the
file.
