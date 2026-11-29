# Text, strings and codecs (0.1.0-preview.48)

`std/strings` keeps only what builds text in an arena. Its scanner and the
names it forwarded moved to the modules that own them, `std/unicode/text` is
now `std/unicode`, and a few codec details changed. Run `dyn fix` on your
project first: it applies every move that keeps its arguments and adds the
`use` lines they need. Then work through what `dyn check` still reports.

## What dyn fix does

| Before | After |
| --- | --- |
| `use "std/unicode/text"` | `use text "std/unicode"` (the old name stays as an alias) |
| `strings.trim`, `trim_left`, `trim_right` | `bytes.trim`, `trim_left`, `trim_right` |
| `strings.strip_prefix`, `strip_suffix` | `bytes.strip_prefix`, `strip_suffix` |
| `strings.ascii_is_digit`, `ascii_is_alpha`, `ascii_is_whitespace` | `bytes.ascii_is_digit`, `ascii_is_alpha`, `ascii_is_whitespace` |
| `strings.ascii_to_lower`, `ascii_to_upper` | `bytes.ascii_to_lower`, `ascii_to_upper` |
| `strings.parse<T>`, `parse_base<T>`, `valid<T>` | `parse.parse<T>`, `parse.parse_base<T>`, `parse.valid<T>` (`std/parse`) |
| `strings.Scanner`, `strings.scanner` | `scanner.Scanner`, `scanner.scanner` (`std/text/scanner`) |
| `strings.scanner_rest` | `scanner.rest` |
| `strings.scan_until`, `scan_field`, `scan_line` | `scanner.next_until`, `next_field`, `next_line` |
| `edit.boundary` (`std/text/edit`) | `utf8.boundary` (`std/unicode/utf8`) |

```dyn
// Before
use "std/strings"

fn total(text: []const u8) i64 {
  lines := strings.scanner(text)
  sum: i64 = 0
  for {
    line := strings.trim(strings.scan_line(&lines))
    if lines.ended { break }
    sum += strings.parse<i64>(line)
  }
  return sum
}

// After dyn fix
use "std/strings"
use "std/text/scanner"
use "std/bytes"
use "std/parse"

fn total(text: []const u8) i64 {
  lines := scanner.scanner(text)
  sum: i64 = 0
  for {
    line := bytes.trim(scanner.next_line(&lines))
    if lines.ended { break }
    sum += parse.parse<i64>(line)
  }
  return sum
}
```

`dyn fix` leaves `use "std/strings"` in place; delete it when nothing else
in the file uses `strings` (`clone`, `join`, `split`, `replace`, `format`,
`glob_match` and `List` stay there).

## What needs a hand edit

**The new module name is already taken.** When the file already has a
local, function or import named `bytes`, `parse` or `scanner` (a local
`scanner := ...` or a function `parse` are common), `dyn check` says
`write parse.valid, importing std/parse under a name that is free here`
and `dyn fix` changes nothing. Import the module under another name and
write that:

```dyn
// Before
use "std/strings"
pub fn parse(arguments: [][]const u8) Options { ... strings.valid<i64>(text) ... }

// After
use numbers "std/parse"
pub fn parse(arguments: [][]const u8) Options { ... numbers.valid<i64>(text) ... }
```

**A `strings.Scanner` struct literal.** `scanner.Scanner` names its text
`source` and also counts `line` and `column`; write
`scanner.Scanner{ source: text }`, or call `scanner.scanner(text)`.

**`hex.encode` lost its `uppercase` flag.** The compiler reports a wrong
argument count; drop the last argument, and use `encode_upper` for `true`:

```dyn
// Before
lower := hex.encode(arena, digest, false)
upper := hex.encode(arena, digest, true)

// After
lower := hex.encode(arena, digest)
upper := hex.encode_upper(arena, digest)
```

**CBOR, MessagePack and protobuf readers keep their failure in `error`.**
The `error_kind` and `error_offset` fields are gone; `reader.error` is the
`parse.ParseErr` that a failed reader repeats. `failed` is unchanged.

```dyn
// Before
if reader.failed { report(reader.error_offset) }

// After
if reader.failed { report(parse.offset(reader.error)) }
```

**`bytes.Cursor` is gone.** Nothing used it. Keep an offset and slice
(`data[offset..]`), copy with `slice.copy(destination, data[offset..])`, or
read through `io.cursor(data)` and `io.cursor_reader` when you need an
`io.Reader`. `dyn check` names these for each removed member.

## Behavior changes

- `utf8.decode` of invalid UTF-8 now gives `codepoint` U+FFFD instead of 0,
  as `utf16.decode` and `utf8.next` already did. `valid` is still false and
  `width` still 1, so code that checks `valid` is unaffected. At or past the
  end of the text it still returns 0 with width 0. Code that used a zero
  code point to spot bad bytes should test `valid` instead; code that
  substituted U+FFFD itself can drop that step.
- `json.Writer` is 152 bytes instead of 624: it keeps one bit per nesting
  level instead of two `[256]bool` arrays. Output and speed are unchanged.

## Caller-storage codecs

The caller-storage forms added in this release (never in a preview) are
named `_to`, the convention `url.percent_decode_to` uses: hex, Base32 and
Base64 `encode_to(destination, source)` and `decode_to(destination,
source)`; CBOR, MessagePack and protobuf `encode_to(destination, values)`.
