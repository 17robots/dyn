# Pre-freeze cleanup

The last breaking release before the language and std freeze. It removes
second spellings, duplicate APIs and mixed result shapes, so each thing is
written one way when the freeze starts. The audit behind it is
`projects/prefreeze-audit/AUDIT.md` in the workspace.

Run `dyn fix` on every source directory, then work through what `dyn check`
still reports. Each section below says what `dyn fix` does and what needs a
person.

## Tooling

- `dyn fix` rewrites renamed struct fields and enum variants, calls whose
  shape changed (from a template), and deletes `try`, `catch` and `_ = ` on
  calls that no longer fail or return a value.
- `dyn fix` writes `Enum.Variant` as `.Variant` wherever exactly that enum is
  expected, and `_ = f()` of a call that returns nothing as `f()`. Both
  spellings compile; the fix keeps code to one.

## Language

- `str` is removed. `dyn fix` writes `[]const u8` in its place, in types,
  generic arguments and compile-time `case` patterns.
- `pub fn main` is an error; `dyn fix` deletes the `pub`.
- A `use` imports one module; `dyn fix` splits `use a "x", "y"` into one line
  per import.
- `#step(first..last, n)` is removed. Rewrite each loop by hand as
  `i := first` then `for i < last { ...; i += n }` (`<=` for `..=`).
