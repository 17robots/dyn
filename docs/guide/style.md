# Dyn style

`dyn fmt` and editor formatting apply the layout rules below. Run `dyn fmt --check DIR` in CI.
The naming rules are conventions; the formatter does not rename anything.

## Layout (enforced by `dyn fmt`)

- One statement per line. A block's statements never share a line with `{`, `}`, or each other,
  except that a block written on one line with one simple statement stays there:
  `if ready { return }`.
- `} else {` shares a line. An `if` whose two branches are one statement each may be one line:
  `if wide { return 8 } else { return 4 }`. `else if` chains stay on separate lines.
- One space after every comma: `add(4, 2)`, `[1, 2, 3]`. A comma before a closing bracket or at a
  line end gets no space.
- A space before the `{` of a block or a declaration: `fn main() {`, `struct Point { x: i32 }`,
  `case kind {`. A struct literal's `{` follows its type, with a space inside each brace when it
  is not empty: `Point{ x: 1, y: 2 }`, `Point{}`.
- No parentheses around a whole `if` or `for` condition: `if (x > 2) {` becomes `if x > 2 {`.
  They stay when the condition needs them: around a `catch` with a fallback
  (`if (read() catch 0) == 1 {`) or a struct literal.
- LF line endings, no trailing spaces or tabs, and a final newline.

## Layout (by convention)

- Indent with two spaces per block level. Never use tabs.
- Put spaces around binary operators and `:=`: `total := a + b`.
- Empty blocks stay on one line: `fn noop() {}`.

```dyn
fn clamp(value: i32, low: i32, high: i32) i32 {
  if value < low {
    return low
  } else if value > high {
    return high
  }
  return value
}
```

## Naming

- Functions, locals, parameters, fields, and module paths: `snake_case`.
- Structs, enums, enum variants, and constants: `PascalCase`.
- Import aliases: short `snake_case` module names.
- Verbs say what happens to memory: `push_*` allocates from a caller's arena,
  `alloc`/`release` make and free an owner, `open`/`close` hold an OS resource,
  and `init(&x)` fills storage that already exists. Conversions are
  `X_from_Y`: the result first, then the source.
- The short name is the safe one. A riskier variant carries a marker: `_ref`
  for an address into storage that can move, `_borrowing` for pointers kept but
  not owned, `_unchecked` for a skipped check. See
  [names say the risk](memory.md#names-say-the-risk).

## Number types in public APIs

- Counts, lengths, sizes in memory and indexes are `usize`, as `.len` is.
- File sizes and offsets are `u64` (or `isize` for a signed seek): a file can
  be larger than the address space of a 32-bit target.
- On-screen geometry is `i32`, beside signed `x` and `y`.
- A field defined by a format, protocol or C struct keeps that width (a
  glyph index is `u16`, a ChaCha20 block counter `u32`); a wrapper converts
  once, at the boundary.

## Imports

- Inside a library, import its own modules with `./` or `../` paths. Never use
  a path from the project root, such as `use "src/util"`: it breaks when the
  library is copied into another project. `std/` and `vendor/` paths are fine.
- Std lint (`tools/std-lint.py`) enforces this rule for `std/` and `vendor/`.

## Third-party code

List each library in the project's `dyn.dcf` and run `dyn get`: it pins the
exact commit and file hash in `dyn.lock` and copies the files to
`deps/NAME`, which the project imports as `use json "deps/dynjson"`. See
[packages](packages.md). Copying a library's directory in by hand, for
example `third_party/dynjson`, still works: the copy is the pin, and updating
means copying the new version over the old one and reviewing the diff.
Unused code costs nothing in release executables, which keep only functions
reachable from `main`, global initializers and function values.

For idioms beyond layout, see [idiomatic Dyn](idiomatic-dyn.md).
