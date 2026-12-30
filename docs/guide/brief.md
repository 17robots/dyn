# Dyn in brief

One page for writing Dyn without guessing. `dyn guide rules` lists every
language rule; `dyn guide` lists the other topics.

## Work loop

```sh
dyn docs std/fs            # public declarations of a module (--json for tools)
dyn check app              # type-check; --diagnostics json for tools
dyn vet app                # check, then warn on likely mistakes: print templates, region lints
dyn fix app                # apply the fixes check reports, then check again
dyn run app -- arguments   # build and run; dyn build app --release for a binary
```

A diagnostic's `fix:` line is safe to apply as written; `dyn fix` applies
those. A `suggestion:` line is a guess to check by hand.

## A whole program

```dyn
use "std/console"
use "std/fs"
use "std/process"
use "core/strings"

struct Tally {
  lines: usize,
  words: usize,
}

fn count(text: str) Tally in region {
  tally := Tally{}
  for line in strings.split(text, "\n") {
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
  region {
    text: str = "one two\nthree\n"
    if program.args.len > 1 {
      path := program.args[1]
      text = fs.read_text(path) catch err {
        console.eprintln("count: {}: {}", path, err)
        return 1
      }
    }
    tally := count(text)
    console.println("{} lines, {} words", tally.lines, tally.words)
  }
  return 0
}
```

## Shape

- A directory is a module. Its `.dyn` files share one namespace; `main.dyn`
  holds `fn main()`, `fn main() i32`, or a fallible entry (`!E`, `!`, `i32!E`).
  Imports are `use "std/console"` and every imported name is qualified: `console.println`, `io.IoErr`.
- One statement per line, no semicolons. `x := value` declares, `x: T`
  declares a zero (or struct field-default) value. No shadowing: pick a new name.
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
  `[N]T` is a fixed array (`x: [_]T = [...]` infers `N`), `[]T` a slice (`xs.len`),
  `[..]T` a built-in dynamic array, `map[K]V` a built-in hash map,
  `*T` a pointer (`p.*` reads it; fields auto-deref). Raw strings use backticks.
- Fixed-width 128-bit SIMD primitives (`u8x16`, `i8x16`, `u16x8`, `i16x8`,
  `u32x4`, `i32x4`, `u64x2`, `i64x2`, `f32x4`, `f64x2`) support elementwise
  arithmetic, bitwise ops, scalar broadcast (`v * s`), and lane indexing (`v[i]`).
- `for` is the only loop: `for cond`, `for {}`, `for i in 0..n`,
  `for value in values`, `for *value in values`, and `for value, i in values`
  (over arrays, slices, `[..]T`, `map[K]V`, and `str`).
  A label names a loop for `break` and `continue`: `outer: for { break outer }`.
- `if` (with `else`) and `case` work as statements or as expressions: single-expression
  branches (`if tls { 443 } else { 80 }`, `.Ok => "ok"`) yield directly, and multi-statement
  blocks produce a value explicitly with `yield value`. `case` statement arms are
  `pattern => { ... }` or a single statement `pattern => stmt`.
  Enum cases list every variant or have `_`; integer and `str` cases always have
  `_`. Unit variants compare directly with `==` / `!=` (`if err == .NotFound`),
  and `if`/`for` conditions can bind a payload (`if tok == .Name(n) && ...`).
- Generics use `<T>`: `fn max<T>(a: T, b: T) T` infers `T` from arguments or a known
  expected return type (`port: u16 = try parse.value(raw)`); `pool.make<Enemy>(64)` names
  it explicitly. Inside a generic, `#case T { ... }` picks code per type at compile time.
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

1. A function that can fail returns `T!E` (or `T!A | B` for a union of error
   enums; no parentheses). `!E` returns nothing on
   success; `T!` and `!` fail without an error payload. `fail .NotFound` fails;
   `return value` succeeds.
2. `try f()` passes a failure up to the caller (running `defer` and
   `errdefer`); the caller's error type must include it. `f() catch fallback`
   substitutes a value on failure, `f() catch fail .Err` / `catch return 0` /
   `catch break` exits on one line, and `f() catch err { ... }` handles it in a
   block: on a value-returning call the block must exit with `yield value`,
   `return`, `fail`, `break`, `continue`, or `#panic` (void calls and discarded
   `_ = f() catch { ... }` calls can fall through, e.g. `catch {}`; value
   fallbacks and `yield` are disallowed with `_ =`).
3. `if err == .NotFound { ... }` or `case err { .NotFound => ... _ => ... }`
   reacts to one kind. `io.IoErr` is the error of `core/io`, `std/fs` and
   `std/process`; `console.println("{}", err)` prints its meaning, such as
   "not found". Name the path in your message: the error does not carry it. A
   vendor wrapper's own failure is `.Library(code)`, printed as "library
   error"; the wrapper's `error_text(code)` (or `sdl3.last_error`) explains it.
   Other error enums print their variant, such as `Invalid(4)`, and a union
   prints the error it holds.

Iterators advance with `next(&it)` returning `bool` (or `bool!E` when advancing
can fail) and store the current element in `it.item`:
`for try fs.next_entry(&directory) { entry := directory.item ... }`, or
`for bytes.next_line(&lines) { line := lines.item ... }`. OS resource handles
(`fs.File`, `net.Connection`, `process.Child`, etc.) are `nocopy struct` values
closed with explicit `defer` (`defer fs.close(&file)`); cleanup cannot fail.

Decoders fail with `parse.ParseErr` and the byte offset where the input went
wrong. A builder into fixed storage, such as `fmt.Buffer`, keeps its first
overflow: check `fmt.overflowed(&buffer)` once, or let `finish` fail.

## Memory: built-in regions

- Values live on the stack; dynamic memory lives in a `region { ... }` and is bulk-reclaimed at `}`.
  Fixed storage: `region scratch(buf[..]) { ... }`. Options: `from: &parent`, `limit: N`, `block: N`, `label: "name"`, `zero_on_exit: true`.
- Functions that allocate in the caller's region declare `in region` (or `in region out` to switch back
  with `in out { ... }` from an inner scratch region). A plain `fn` without `in region` or a `region` block
  cannot heap-allocate.
- Struct-owned `mem: region` fields (`nocopy`, moved with `#take`) auto-release on scope exit, overwrite,
  `#clear`, and discarded `#remove` / `#delete` / `_ =`. Enter with `in doc.mem { ... }`.
- Region builtins: `#alloc(T) -> *T`, `#alloc_many(T, n) -> []T`, `#clear(&r)` (panic safely on OOM/limit); fallible `#try_alloc(T) -> *T!`, `#try_alloc_many(T, n) -> []T!`, `#try_reserve(&c, n) -> !` return `!` for capped regions or untrusted sizes. Deep-clone via `core/mem` (`mem.clone`, `mem.clone_array`, `mem.clone_map`, plus `try_*`).
- Built-in containers (bound to the active `region`): `[..]T` (`#push`, `#pop` -> `T!`, `#remove` -> `T`, `#reserve`, `#try_reserve` -> `!`, `#clear`,
  `xs[i]`, `xs[..]`, `for x in xs`) and `map[K]V` (`#set(&m, k, v)` -> `*V`, `#get(&m, k)` -> `*V!`, `k in m`,
  `#delete(&m, k)` -> `V!`, `#reserve`, `#try_reserve` -> `!`, `#clear`, `for k, v in m`). Sets are `map[K]bool`. Inspect usage with `--region-stats`.

## Where things are

Qualify with the module's last path element: `use "core/encoding/json"` gives
`json.parse`. `dyn docs MODULE` lists everything in one (`dyn docs` lists all
modules, `dyn docs --search QUERY` searches them). The first path element is
the layer: `core/` is OS-free and works on bare metal and embedded (functions
that allocate declare `in region`), and `std/` needs an operating system or
browser.

| Module | Use it for |
| --- | --- |
| `std/console` | `print`, `println`, `eprint`, `eprintln`, `read_line`, `read_all`, `stdin()`, `stdout()`, `stderr()` |
| `core/io` | `Reader`, `Writer`, `read`, `write`, `copy`, `print_to`, `Cursor`, `IoErr` |
| `core/fmt` | `Buffer`, `print`, `{x}`, `{X}`, `{:<8}`, `{:08x}`, `{:04}`, `{:.2}`, `write_f64_shortest` |
| `core/bufio` | `reader(console.stdin(), storage)`, `read_line`, buffered `writer` |
| `std/fs` | `open`, `create`, `read`, `write`, `close`, `read_all`, `write_all`, `write_atomic`, `write_atomic_text`, `copy_file_in`, `remove_tree_in`, `exists`, `list`, `remove`, `rename`, `metadata`, `make_directory`, `make_directory_all` |
| `std/process` | `start().args`, `current_directory`, `set_current_directory`, `process_id`, `exit`, `environment`, `spawn`, `wait`, `run`, `run_with`, `run_checked` |
| `core/encoding/json` | `parse`, `marshal`, `unmarshal`, `get<T>(value, key)`, `is_string`, `is_number`, `writer` |
| `core/strings` | `format`, `format_u64`, `Builder`, `split`, `join`, `concat`, `ascii_lower`, `integers` |
| `core/bytes` | `equal`, `find`, `cut`, `trim`, `lines`, `fields`, `contains`, `starts_with`, `ends_with`, `glob_match` |
| `core/parse` | `value<T>(text)`, every integer in a line: `integers`/`next_integer`, `integers_to(storage, text)` |
| `core/path` | `join`, `basename`, `dirname`, `stem`, `extension` |
| `core/grid` | `view(text)` lines as a grid, `Point`, `add`, `Steps4`, `Steps8`, `in_bounds`, `get`, `get_or`, `find`, `index` |
| `core/container/{pqueue,pool,chunk,chain,ring}` | `pqueue.make<T>(less)`, `pool.make<T>(n)`, `chunk.List<T>`, `chain.slots<T>(n)`, `ring.make<T>(storage)` (everyday lists/maps/sets are built-in `[..]T` and `map[K]V`) |
| `std/net/http`, `std/net/tls`, `std/db/{postgres,redis}` | Evented HTTP/1.1 & HTTP/2, pure-Dyn TLS 1.3, WebSockets, Postgres & Redis clients |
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
| `a + b` on strings | `strings.format("{}{}", a, b)` (inside a `region`) |
| `values` where a slice goes | `values[..]` |
| `.{ .x = 1 }` | `Point{ x: 1 }` (or `.{ x: 1 }` when `Point` is expected) |
| `x as u32`, `@intCast(x)`, `(u32)x` | `#cast(u32, x)` |
| `file.close()`, methods | `fs.close(&file)` |
| `f()?`, `err != nil` | `try f()`, `f() catch err { ... }` |
| `malloc`, `Box::new`, `allocator.create` | `#alloc(T)` (inside a `region`) |
| `Vec<T>`, `ArrayList(T)`, `append` | `items: [..]T`, `#push(&items, v)` (inside a `region`) |
| `HashMap<K, V>`, `map[K]V` (Go) | `m: map[K]V`, `#set(&m, k, v)`, `#get(&m, k)` -> `*V!` |
| `fmt.Printf("%d", n)`, `println!("{}", n)` | `console.println("{}", n)` |
| `printf("%#lx", n)`, `println!("{:#x}", n)` | `console.println("0x{x}", n)` |
| `printf("%-8s %6.2f", s, x)`, `{:<8} {:>6.2}` | `console.println("{:<8} {:6.2}", s, x)` |
| `import "fmt"`, `@import("std")` | `use "core/fmt"` |
