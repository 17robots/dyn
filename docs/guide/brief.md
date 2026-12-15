# Dyn in brief

One page for writing Dyn without guessing. `dyn guide rules` lists every
language rule; `dyn guide` lists the other topics.

## Work loop

```sh
dyn docs std/fs            # public declarations of a module (--json for tools)
dyn check app              # type-check; --diagnostics json for tools
dyn vet app                # check, then warn on likely mistakes: print templates, stale arena views
dyn fix app                # apply the fixes check reports, then check again
dyn run app -- arguments   # build and run; dyn build app --release for a binary
```

A diagnostic's `fix:` line is safe to apply as written; `dyn fix` applies
those. A `suggestion:` line is a guess to check by hand.

## A whole program

```dyn
use "std/console"
use "std/fs"
use "heap/mem"
use "std/process"
use "heap/strings"

struct Tally {
  lines: usize,
  words: usize,
}

fn count(arena: *mem.Arena, text: str) Tally {
  tally := Tally{}
  for line in strings.split(arena, text, "\n") {
    if line.len == 0 { continue }
    tally.lines += 1
    in_word := false
    for byte in line {
      space := byte == ' ' || byte == '\t'
      if !space && !in_word { tally.words += 1 }
      in_word = !space
    }
  }
  return tally
}

fn main() i32 {
  program := process.start()
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  text: str = "one two\nthree\n"
  if program.args.len > 1 {
    path := program.args[1]
    text = fs.read_text(arena, path) catch err {
      console.eprintln("count: {}: {}", path, err)
      return 1
    }
  }
  tally := count(arena, text)
  console.println("{} lines, {} words", tally.lines, tally.words)
  return 0
}
```

## Shape

- A directory is a module. Its `.dyn` files share one namespace; `main.dyn`
  holds `fn main()`, `fn main() i32`, or a fallible entry (`!E`, `!`, `i32!E`).
  Imports are `use "std/console"` and every imported name is qualified: `console.println`, `io.IoErr`.
- One statement per line, no semicolons. `x := value` declares, `x: T`
  declares a zero (or field-default) value. No shadowing: pick a new name.
- Struct literals name their type (`Tally{ lines: 1 }`), or use `.{ lines: 1 }`
  where the struct type is already known. An enum variant may
  hold a value: `enum Shape { Dot, Circle(f64) }`. Write `Shape.Circle(1.5)`,
  or `.Circle(1.5)` where the enum type is already known. Conversions that
  can lose information need `#cast(T, value)`.
- `str` is the distinct immutable text type (supports `==`/`!=` and `case`),
  `[]const u8` is a byte slice, and `cstr` is a NUL-terminated C string pointer.
  String literals default to `str` and adapt to `cstr` or `[]const u8` when expected;
  `str` coerces implicitly to read-only `[]const u8` (and `#load("...")` adapts to `str` when valid UTF-8),
  while `[]const u8` converts to `str` explicitly via `#cast(str, bytes)`.
  `[N]T` is an array (`x: [_]T = [...]` infers `N`), `[]T` a slice (`xs.len`),
  `*T` a pointer (`p.*` reads it; fields auto-deref). Raw strings use backticks.
- Vector primitives (`f32x2`, `f32x3`, `f32x4`, `f64x3`, `i32x2`, `i32x3`,
  `u32x2`, `u32x3`, `u8x4`, plus 128/256-bit SIMD lanes) support elementwise
  arithmetic, scalar broadcast (`v * s`), `.x/.y/.z/.w` lanes, and swizzles (`v.xyz`).
- `for` is the only loop: `for cond`, `for {}`, `for i in 0..n`,
  `for value in values`, `for *value in values`, `for value, i in values`,
  and `for line in bytes.lines(text)` over an iterator (a struct with an `item` field and a
  `next...(*S) bool` function in its module).
  A label names a loop for `break` and `continue`: `outer: for { break outer }`.
- `if cond { a } else { b }` and `case x { ... }` also work as expressions
  (multi-statement branches yield a value with `break value`).
- `case` arms are `pattern => { ... }` or a single statement/expression `pattern => value`.
  Enum cases list every variant or have `_`; integer and `str` cases always have
  `_`. Unit variants compare directly with `==` / `!=` (`if err == .NotFound`),
  and `if`/`for` conditions can bind a payload (`if tok == .Name(n) && ...`).
- Generics use `<T>`: `fn max<T>(a: T, b: T) T` infers `T` from arguments;
  `mem.push<Node>(arena)` names it. Inside a generic, `case T { ... }` picks
  code per type at compile time.
- Print templates: `{}` the next value, `{x}`/`{X}` hexadecimal, `{c}` an
  integer as its character (`'#'`, not `35`), `{:N}` pads to N columns
  (numbers right, text left), `{:<N}`/`{:>N}` left/right, `{:0N}`
  zero-padded number, `{:.P}` float decimals, `{:N.P}` both, `{:08x}` hex
  with width, `{{`/`}}` a brace. Structs and enums print their fields and
  variants, arrays and slices their elements: `[1, 2, 3]`. `dyn vet` reports a literal template whose specs or
  value count are wrong; at run time a mismatch prints a marker such as
  `{!missing}` or `{!extra: 42}` in place.
- `defer` runs at block exit. A panic ends the program; it is for bugs.
  `panic.assert(condition, "message")` (`core/panic`) checks one at run time,
  in every build; `#assert` checks constants at compile time.

## Failure: `T!E`, `try` and `catch`

1. A function that can fail returns `T!E`: a `T`, or an error `E`, an enum
   (or a union of enums, `FsErr | ParseErr`). `!E` returns nothing on
   success. `fail .NotFound` fails; `return value` succeeds.
2. `try f()` passes a failure up to the caller (running `defer` and
   `errdefer`); the caller's error type must include it. `f() catch err { ... }`
   handles it: on a call with a value the block ends with `break value`
   (the catch's result, such as a default after logging) or leaves with
   `return`, `fail`, `break`, `continue` or `#panic`. `f() catch fallback`
   gives a value instead, and a void call can `catch {}`.
3. `if err == .NotFound { ... }` or `case err { .NotFound => ... _ => ... }`
   reacts to one kind. `io.IoErr` is the error of `core/io`, `std/fs` and
   `std/process`; `console.println("{}", err)` prints its meaning, such as
   "not found". Name the path in your message: the error does not carry it. A
   vendor wrapper's own failure is `.Library(code)`, printed as "library
   error"; the wrapper's `error_text(code)` (or `sdl3.last_error`) explains it.
   Other error enums print their variant, such as `Invalid(4)`, and a union
   prints the error it holds.

Iterators return their value and set `ended` on their state at the end:
`entry := try fs.next_entry(&directory)`, then
`if directory.ended { break }`. Cleanup cannot fail (`fs.close(&file)`,
`mem.arena_release(arena)`).

Decoders fail with `parse.ParseErr` and the byte offset where the input went
wrong. A builder into fixed storage, such as `fmt.Buffer`, keeps its first
overflow: check `fmt.overflowed(&buffer)` once, or let `finish` fail.

## Memory: arenas only

- `arena := mem.arena_alloc(0)` then `defer mem.arena_release(arena)`.
  Fixed storage: `mem.arena_from_buffer(storage[..])`.
- `mem.push<T>(arena)`, `mem.push_value(arena, value)`,
  `mem.push_array<T>(arena, n)` (zeroed), `mem.push_bytes(arena, n)` (uninitialized);
  use `mem.try_push*` for fallible allocation (`T!mem.AllocErr`).
- Temporary work: `tmp := mem.temp_begin(arena)`, `defer mem.temp_end(tmp)`
  (or `mark := mem.arena_mark(arena)`, `defer mem.arena_rewind(arena, mark)`).
  Per loop or request: `mem.arena_reset(arena)`. `dyn vet` warns on stale arena views.
- `mem.push*` panics on out-of-memory; `mem.try_push*` returns an error. Functions
  that allocate take the arena first: `fs.read_all(arena, path, maximum)`.
- Growing lists, maps and sets: `heap/container/array`, `heap/container/map`
  (`make` for arena-backed, `make_heap` + `destroy` for standalone heap-backed),
  `heap/container/set`, and `strings.Builder` (`heap/strings`).

## Where things are

Qualify with the module's last path element: `use "heap/encoding/json"` gives
`json.parse`. `dyn docs MODULE` lists everything in one (`dyn docs` lists all
modules, `dyn docs --search QUERY` searches them). The first path element is
the layer: `core/` needs no operating system and no arena, `heap/` takes an
arena, and `std/` needs an operating system.

| Module | Use it for |
| --- | --- |
| `std/console` | `print`, `println`, `eprint`, `eprintln`, `read_line`, `read_all`, `stdin()`, `stdout()`, `stderr()` |
| `core/io` | `Reader`, `Writer`, `read`, `write`, `copy`, `print_to`, `Cursor`, `IoErr` |
| `core/fmt` | `Buffer`, `print`, `{x}`, `{X}`, `{:<8}`, `{:08x}`, `{:04}`, `{:.2}`, `write_f64_shortest` |
| `core/bufio` | `reader(console.stdin(), storage)`, `read_line`, buffered `writer` |
| `std/fs` | `open`, `create`, `read`, `write`, `close`, `read_all`, `write_all`, `copy_file_in`, `remove_tree_in`, `exists`, `list`, `remove`, `rename`, `metadata`, `make_directory`, `make_directory_all`, `atomic_begin`/`atomic_commit` |
| `std/process` | `start().args`, `current_directory`, `set_current_directory`, `process_id`, `exit`, `environment`, `spawn`, `wait` |
| `heap/encoding/json` | `parse`, `get<T>(value, key)`, `is_string`, `is_number`, `writer` |
| `heap/strings` | `format`, `format_u64`, `Builder`, `split`, `join`, `concat`, `ascii_lower`, `clone`, `integers` |
| `core/bytes` | `equal`, `find`, `cut`, `trim`, `lines`, `fields`, `contains`, `starts_with`, `ends_with`, `glob_match` |
| `core/parse` | `value<T>(text)`, every integer in a line: `integers`/`next_integer`, `integers_to(storage, text)` |
| `heap/path` | `join`, `basename`, `dirname`, `stem`, `extension` |
| `core/grid` | `view(text)` lines as a grid, `Point`, `add`, `Steps4`, `Steps8`, `in_bounds`, `get`, `get_or`, `find`, `index` |
| `heap/container/array`, `map`, `set`, `pqueue`, `pool`, `core/container/ring` | `array.make<T>()`, `map.make<K, V>()`, `set.make<K>()`, `pqueue.make<T>(less)` (own their memory; `release`), `pool.make<T>(n)`; `ring.make<T>(storage)` |
| `std/net/http`, `tls13`, `std/db/{postgres,redis}` | Evented HTTP/1.1 & HTTP/2, pure-Dyn TLS 1.3, WebSockets, Postgres & Redis clients |
| `std/thread`, `std/fiber`, `std/sync` | `parallel_for`, `scope`/`scope_spawn`/`scope_join`, `sync.Locked<T>` (`acquire`/`release`), `channel<T>`, `fiber.WorkPool` |

## Not X, write Y

From Go, Rust, Zig and C:

| Not | Write |
| --- | --- |
| `let x = 1`, `var x = 1`, `let mut x = 1` | `x := 1` |
| `let x: i32 = 1`, `var x: i32 = 1` | `x: i32 = 1` |
| `while cond { }`, `loop { }` | `for cond { }`, `for { }` |
| `for (i = 0; i < n; i++)` | `for i in 0..n { }` |
| `x++`, `x--` | `x += 1`, `x -= 1` |
| `elif`, `func`, `def`, `a and not b` | `else if`, `fn`, `fn`, `a && !b` |
| `const n = 1` | `const n := 1` |
| `fn(x: i32) i32 { ... }` as a value, closures | a named `fn` at module level, state passed as arguments |
| `cond ? a : b` | `if cond { x = a } else { x = b }` |
| `if x { }` on a number or pointer | `if x != 0 { }`, `if p != nil { }` |
| `a + b` on strings | `strings.format(arena, "{}{}", a, b)` |
| `values` where a slice goes | `values[..]` |
| `.{ .x = 1 }` | `Point{ x: 1 }` |
| `x as u32`, `@intCast(x)`, `(u32)x` | `#cast(u32, x)` |
| `file.close()`, methods | `fs.close(&file)` |
| `f()?`, `err != nil` | `try f()`, `f() catch err { ... }` |
| `malloc`, `Box::new`, `allocator.create` | `mem.push<T>(arena)` |
| `Vec<T>`, `ArrayList(T)`, `append` | `items := array.make<T>()`, `array.push(&items, v)`, `defer array.release(&items)` (`heap/container/array`) |
| `fmt.Printf("%d", n)`, `println!("{}", n)` | `console.println("{}", n)` |
| `printf("%#lx", n)`, `println!("{:#x}", n)` | `console.println("0x{x}", n)` |
| `printf("%-8s %6.2f", s, x)`, `{:<8} {:>6.2}` | `console.println("{:<8} {:6.2}", s, x)` |
| `import "fmt"`, `@import("std")` | `use "core/fmt"` |
