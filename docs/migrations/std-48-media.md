# Media std changes in preview 48

Images, compression, fonts and UI: two modules merge into their natural home,
the codecs share one image type, and three functions nothing used are gone.
`dyn check` names the replacement for every old name, and `dyn fix` applies
the mechanical ones:

```sh
dyn check app
dyn fix app
```

| Old | New | `dyn fix` |
| --- | --- | --- |
| `use "std/image/color"` | `use color "std/image"` | Rewrites the `use` |
| `use "std/font/ui"` | `use ui "std/ui/font"` | Rewrites the `use` |
| `use "std/ui/text"` | `use text "std/ui/font"` | Rewrites the `use` |
| `png.Image`, `png.Info` (also `bmp`, `gif`, `jpeg`, `pnm`, `tga`) | `image.Image`, `image.Info` | Rewrites the name, adds `use "std/image"` |
| `qoi.Image` | `image.Image` | Rewrites the name; `srgb` reads need a hand edit |
| `deflate.deflate_fixed_chunk`, `deflate.deflate_dynamic_chunk` | `deflate.deflate` | Hand edit |
| `hash.checksum32` | `hash.crc32` or `hash.adler32` | Hand edit |
| `zstd.error_name` (`std/compress/zstd`) | `vendor/zstd`'s `error_name`, if you hold a raw code | Hand edit |

## std/image/color is std/image

`Rgba`, `rgba`, `premultiply` and `luminance` now live in `std/image`, next to
the `Image` the codecs return. `ui.Color` is still `Rgba`.

```dyn
// Before
use color "std/image/color"
tint := color.rgba(255, 128, 0, 255)

// After (what dyn fix writes)
use color "std/image"
tint := color.rgba(255, 128, 0, 255)

// Or, in a file that already imports std/image
use image "std/image"
tint := image.rgba(255, 128, 0, 255)
```

## std/font/ui and std/ui/text are std/ui/font

The software-renderer fonts (`Adapter`, `renderer`, `atlas_renderer`), the
layout font (`LayoutAdapter`, `layout_font`) and `label`, which draws a
`text/layout` result, are one module under `std/ui`. Every member keeps its
name.

```dyn
// Before
use font_ui "std/font/ui"
use ui_text "std/ui/text"
metrics := font_ui.LayoutAdapter{ atlas: &atlas, face: &face, pixels_per_em: 24 }
ui_text.label(&context, bounds, &positioned, tint)

// After: dyn fix keeps both aliases, pointing at std/ui/font
use font_ui "std/ui/font"
use ui_text "std/ui/font"

// Tidier: one alias
use ui_font "std/ui/font"
metrics := ui_font.LayoutAdapter{ atlas: &atlas, face: &face, pixels_per_em: 24 }
ui_font.label(&context, bounds, &positioned, tint)
```

A plain `use "std/font/ui"` binds the name `ui`, so `dyn fix` writes
`use ui "std/ui/font"`. If the file also imports `std/ui` as `ui`, rename one
of them.

## One image type for every codec

`png`, `bmp`, `gif`, `jpeg`, `pnm` and `tga` returned `image.Image` already,
under their own alias names; the aliases are gone. Code that only calls
`decode` and reads `.info` and `.pixels` needs no change. Code that names the
type:

```dyn
// Before
use png "std/image/png"
fn thumbnail(source: png.Image) png.Info { ... }

// After (what dyn fix writes)
use png "std/image/png"
use "std/image"
fn thumbnail(source: image.Image) image.Info { ... }
```

`qoi.decode` now returns `image.Image` too. Two things change for QOI and need
a hand edit:

- `info.srgb` is gone from the decoded image. Read the color space from the
  header with `qoi.inspect`, which still returns `qoi.Info` with `width`,
  `height`, `channels` and `srgb`.
- `info.channels` is 4, the samples per pixel of the RGBA8 pixels decode
  writes, as for BMP, TGA, GIF and JPEG. It used to be the channels the file
  stores (3 or 4); `qoi.inspect(source).channels` still reports those.

```dyn
// Before
decoded := try qoi.decode(arena, source)
linear := !decoded.info.srgb
stored := decoded.info.channels

// After
decoded := try qoi.decode(arena, source)
header := try qoi.inspect(source)
linear := !header.srgb
stored := header.channels
```

## Removed deflate chunk encoders

`deflate_fixed_chunk` and `deflate_dynamic_chunk` wrote one Huffman block with
a greedy matcher and caller hash table; they predate the real encoder.
`deflate.deflate` compresses a whole stream and picks stored, fixed or dynamic
coding for each block, at zlib's sizes:

```dyn
// Before
table: [4096]usize
written := deflate.deflate_dynamic_chunk(destination, source, true, table[..])

// After
encoder := mem.push<deflate.Encoder>(arena)
compressed := try deflate.deflate(destination, source, deflate.DefaultLevel, encoder)
```

`destination` needs `deflate.deflate_bound(source.len)` bytes to always
succeed. `deflate_stored_chunk` stays, for stored blocks without a workspace.

## Removed hash.checksum32 and zstd.error_name

`hash.checksum32` summed the bytes into a `u32`. To detect corruption use
`hash.crc32` or `hash.adler32`; if you need the plain sum, add the bytes in a
loop.

`std/compress/zstd` fails with `io.IoErr`, so its `error_name(code, maximum)`
had no code to name. Code that calls the zstd provider directly can use
`vendor/zstd`'s `error_name`.
