# 04 · journal

An interactive note keeper that reads commands from standard input.

```sh
dyn run examples/04-journal < examples/04-journal/commands.txt
dyn run examples/04-journal          # then type: note hello, list, stats, undo
```

## What it teaches

This project is about **lifetimes**: for every piece of data, ask how long it
must live, and put it where it lives that long.

| Storage | Lives until | Holds |
| --- | --- | --- |
| `input_storage: [512]u8` on the stack | the next line is read | the command being run |
| `frame` region | `}` at the end of each `find` command | lowercase copies for `find` |
| `permanent` region | `}` when `main` returns | the notes |

- **Copy what outlives its storage.** A note's text arrives in `line`, which
  the next read overwrites, so `add_note` copies it into the active region
  with `#clone`. Keeping the slice instead would show the wrong text later.
- **Scoped scratch per command.** Everything `find` puts in `region frame`
  disappears in one step at `}`. However long the session, `stats` shows
  the frame's peak stays the size of one command.
- **Regions are lexical.** `region permanent { ... }` opens a region whose
  backing memory is released automatically at `}`. Functions that allocate
  into the caller's region declare `in region`, and `#alloc(Note)` returns a
  zeroed `*Note` with its field defaults.
- **Linked lists in a region** need no individual frees: `Note.previous`
  points at the older note, and `nil` ends the list.
- **Reading lines.** `bufio.reader` buffers standard input, and
  `bufio.read_line` returns the next line, borrowed from that buffer until
  the next read. `reader.ended` turns true at the end of the input. A line
  longer than the buffer fails with `Capacity`, which `main` picks out with
  `case`; the next read carries on after that line.

## Exercises

1. Add `edit TEXT`, which replaces the newest note. Where should the new
   text go, and what happens to the old text's memory?
2. Make `find` print matches oldest first without allocating.
3. Add `save FILE`, writing every note to a file, using a local `region` for
   the text you build.
