# 08 · site

A static site generator: every `pages/NAME.txt` becomes `NAME.html`, plus an
`index.html` that links to every page, sorted by title.

```sh
dyn run examples/08-site -- examples/08-site/pages build/site
```

A page is plain text. The first line is the title, `# ` starts a heading,
`- ` a list item, and other lines are paragraphs separated by blank lines.
A line that starts with three backticks opens a code block, kept exactly as
written (indentation too) until the next such line. [The Dyn Book](../../docs/book/README.md)
is written in this format; its site generator, [docs/site](../../docs/site/main.dyn),
grew from this program.
[expected/](expected/) holds the HTML the sample pages produce.

## What it teaches

- **Directories.** `fs.list` copies a directory's entries into an arena.
  The order is up to the file system, so the program sorts before it writes
  the index.
- **`try` for the steps, `catch` in `main`.** Listing, reading and writing
  return `T!io.IoErr`. `build_page` passes any failure up with `try`; `main`
  catches each step's failure and names the path it was working on
  (`site: missing: not found`).
- **Paths.** `path.join` and `path.extension` work on text and never touch
  the disk.
- **Safe HTML.** `html.Writer` escapes everything written with `html.text`.
  Markup goes through `html.markup(w, html.trusted("<p>"))`, so text from a
  page, like `<Dyn>` in a title, can never become a tag.
- **Scratch per unit of work.** `build_page` marks the scratch arena and
  defers a rewind. The file's text and the HTML go to scratch and vanish
  when the page is done, so a site of a thousand pages needs no more memory
  than its largest page. What must outlive the page goes to the `keep` arena
  instead: its name and title.
- **Sizing for the worst case.** Escaping turns one byte into at most six
  (`&quot;`), so a buffer of six times the input, plus room for tags, always
  fits, and a failed write would be a bug, a `#panic`.
- **A state machine over lines.** `render_page` keeps one `Block`: nothing
  open, a paragraph, a list or a code block. A code block reads the line
  before trimming it, so indentation survives, and only another fence ends it.
- **Making a directory that may exist.** `fs.make_directory` succeeds when
  the directory is already there; `fs.make_directory_exclusive` would fail.

## Exercises

1. Add `*emphasis*` inside paragraphs, written as `<em>`.
2. Copy every other file in `pages/` (images, stylesheets) to the output
   with `fs.copy_file`.
3. Add a "next page" link at the bottom of each page, following title order.
   What must be known before the first page is written?
