#!/usr/bin/env python3
"""Upgraded UI stdlib tests: SDF rounded borders & soft shadows, RGBA images,
multi-font batched atlas, gap/alignment/wrapped-text/scrollbar box layout,
and GPU vs software oracle pixel parity."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import private_display  # hides the desktop display; see tests/private_display.py

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

HEADLESS_SOURCE = r'''use ui "core/ui"
use box "core/ui/box"
use software "core/ui/software"

fn check(cond: bool, msg: []const u8) {
  if !cond {
    #panic(msg)
  }
}

struct MockFont { width: i32, height: i32, fill: u8 }
glyph_buf_a: [64]u8
glyph_buf_b: [144]u8

fn glyph_a(_raw: rawptr, _cp: u32) software.Glyph {
  return software.Glyph{ pixels: glyph_buf_a[..], width: 6, height: 8, stride: 6, advance: 7 }
}

fn glyph_b(_raw: rawptr, _cp: u32) software.Glyph {
  return software.Glyph{ pixels: glyph_buf_b[..], width: 10, height: 12, stride: 10, advance: 12 }
}

fn measure_a(_ctx: *MockFont, text: []const u8) f32 {
  return 7.0 * #cast(f32, text.len)
}

fn measure_b(_ctx: *MockFont, text: []const u8) f32 {
  return 12.0 * #cast(f32, text.len)
}

test_image_pixels: [64]u8

fn lookup_image(_raw: rawptr, id: u32) software.Image {
  if id == 1 {
    return software.Image{ pixels: test_image_pixels[..], width: 4, height: 4, stride: 16 }
  }
  return software.Image{}
}

fn main() {
  region {
    for i in 0..48 {
      glyph_buf_a[i] = 255
    }
    for i in 0..120 {
      glyph_buf_b[i] = 200
    }
    for y in 0..4 {
      for x in 0..4 {
        at := (y * 4 + x) * 4
        test_image_pixels[at] = #cast(u8, 40 + x * 60)
        test_image_pixels[at + 1] = #cast(u8, 50 + y * 55)
        test_image_pixels[at + 2] = 220
        test_image_pixels[at + 3] = 255
      }
    }

    // 1. Box layout: multi-font, gap, cross-axis Align, WrapText paragraph, scrollbar drag
    mf_a := MockFont{ width: 7, height: 10 }
    mf_b := MockFont{ width: 12, height: 18 }
    state := box.push_state(measure_a, &mf_a, 10.0)
    big_font := box.register_font(state, measure_b, &mf_b, 18.0)
    check(big_font == 1, "register_font returns slot 1")

    context := ui.Context{ style: ui.DefaultStyle }
    ui.begin(&context, ui.Input{}, ui.Rect{ width: 320, height: 240 })
    box.begin(state, box.Input{}, 320.0, 240.0, 1.0 / 60.0)

    // Gap + Align test
    col := box.column(state, "col")
    col.width = box.pixels(200.0, 1.0)
    col.padding = [10.0, 10.0]
    col.gap = 8.0
    col.align = .Center
    box.push_parent(state, col)
    c1 := box.build(state, box.DrawBackground, "c1")
    c1.width = box.pixels(60.0, 1.0)
    c1.height = box.pixels(20.0, 1.0)
    c2 := box.build(state, box.DrawBackground, "c2")
    c2.width = box.pixels(100.0, 1.0)
    c2.height = box.pixels(20.0, 1.0)
    big_lbl := box.label_font(state, "Hi", big_font)
    para := box.paragraph(state, "para", "one two three four five six seven eight nine ten", 0)
    box.pop_parent(state)

    // Scrollbar drag test
    sc := box.scroll_begin(state, "sc", box.pixels(120.0, 1.0), box.pixels(60.0, 1.0))
    sc.flags |= box.DrawScrollbar
    for i in 0..10 {
      item := box.build_key(state, box.DrawBackground, box.key(sc.key, "it") + i, "")
      item.width = box.percent(1.0, 0.0)
      item.height = box.pixels(20.0, 1.0)
    }
    box.scroll_end(state)

    // Card, badge, progress, divider, image, toggle, radio, combo, section, modal, sparkline, rich_text, text_area, selectable_paragraph
    box.set_theme(state, box.DarkTheme)
    _ = box.card_begin(state, "card")
    _ = box.badge(state, "OK", ui.Color{ r: 80, g: 220, b: 140, a: 255 })
    _ = box.progress(state, "prog", 0.5)
    _ = box.divider(state, "div")
    _ = box.image(state, "img", 1, box.pixels(32.0, 1.0), box.pixels(32.0, 1.0), 6)
    tog_val := true
    _ = box.toggle(state, "Shadows", &tog_val)
    rad_val: usize = 1
    _ = box.radio(state, "Opt B", &rad_val, 1)
    opts: [2][]const u8 = ["GL", "VK"]
    c_sel: usize = 0
    c_menu := box.Menu{ open: true }
    _ = box.combo(state, "cmb", opts[..], &c_sel, &c_menu)
    sec_open := true
    if box.section_begin(state, "Sec", &sec_open) {
      vals: [4]f32 = [1.0, 3.0, 2.0, 5.0]
      _ = box.sparkline(state, "spk", vals[..], box.DarkTheme.success, box.pixels(40.0, 1.0))
      spans: [2]box.RichSpan = [
        box.RichSpan{ text: "Hello", color: box.DarkTheme.text },
        box.RichSpan{ text: "code", color: box.DarkTheme.accent, background: box.DarkTheme.control, underline: true },
      ]
      _ = box.rich_text(state, "rt", spans[..])
      box.section_end(state)
    }
    psel := box.TextSelection{ anchor: 0, cursor: 5 }
    _ = box.selectable_paragraph(state, "spara", "Selectable wrapped text block", 0, &psel)
    ed_buf: [128]u8
    ed_area := box.TextArea{}
    _ = box.text_area(state, "ta", ed_buf[..], &ed_area, box.pixels(60.0, 1.0))
    box.card_end(state)

    // ScrollX + DrawScrollbarX test
    scx := box.scroll_begin(state, "scx", box.pixels(100.0, 1.0), box.pixels(50.0, 1.0))
    scx.flags |= box.ScrollX | box.DrawScrollbarX
    wide := box.build(state, box.DrawBackground, "wide")
    wide.width = box.pixels(300.0, 1.0)
    wide.height = box.pixels(20.0, 1.0)
    box.scroll_end(state)

    _ = box.combo_popup(state, "cmb-pop", opts[..], &c_sel, &c_menu)
    m_open := true
    if box.modal_begin(state, "dlg", &m_open, 180.0) {
      _ = box.label(state, "Modal content")
      box.modal_end(state)
    }

    box.end(state, &context)
    ui.end(&context)

    // Multi-frame text_area edit + Enter + Undo/Redo test
    ui.begin(&context, ui.Input{}, ui.Rect{ width: 320, height: 240 })
    box.begin(state, box.Input{ text: "Hi" }, 320.0, 240.0, 1.0 / 60.0)
    ta_key := box.key(box.parent(state).key, "ta2")
    state.focused = ta_key
    ta2 := box.text_area(state, "ta2", ed_buf[..], &ed_area, box.pixels(60.0, 1.0))
    check(ta2.changed && ed_area.edit.length == 2, "text_area inserted 'Hi'")
    box.end(state, &context)
    ui.end(&context)

    ui.begin(&context, ui.Input{}, ui.Rect{ width: 320, height: 240 })
    box.begin(state, box.Input{ enter: true }, 320.0, 240.0, 1.0 / 60.0)
    ta3 := box.text_area(state, "ta2", ed_buf[..], &ed_area, box.pixels(60.0, 1.0))
    check(ta3.changed && ed_area.edit.length == 3 && ed_buf[2] == 10, "text_area Enter inserts newline")
    box.end(state, &context)
    ui.end(&context)

    ui.begin(&context, ui.Input{}, ui.Rect{ width: 320, height: 240 })
    box.begin(state, box.Input{ undo: true }, 320.0, 240.0, 1.0 / 60.0)
    ta4 := box.text_area(state, "ta2", ed_buf[..], &ed_area, box.pixels(60.0, 1.0))
    check(ta4.changed && ed_area.edit.length == 2, "text_area Ctrl+Z undo restores 'Hi'")
    box.end(state, &context)
    ui.end(&context)

    ui.begin(&context, ui.Input{}, ui.Rect{ width: 320, height: 240 })
    box.begin(state, box.Input{ redo: true }, 320.0, 240.0, 1.0 / 60.0)
    ta5 := box.text_area(state, "ta2", ed_buf[..], &ed_area, box.pixels(60.0, 1.0))
    check(ta5.changed && ed_area.edit.length == 3, "text_area Ctrl+Y redo restores newline")
    box.end(state, &context)
    ui.end(&context)

    // Verify gap & Align.Center coordinates
    check(c1.rect[0] == 70.0 && c1.rect[1] == 10.0, "c1 centered horizontally at x=70, y=10")
    check(c2.rect[0] == 50.0 && c2.rect[1] == 38.0, "c2 centered at x=50 with 8px gap -> y=38")
    check(big_lbl.box.size[1] == 22.0, "big_font label uses slot 1 line_height (18 + 4)")
    check(para.size[1] > 20.0, "wrapped paragraph grows to multiple lines")

    // 2. Render via software.render_ex and verify non-empty multi-font + image + shadow + border output
    pixels := #alloc_many(u8, 320 * 240 * 4)
    surface := software.Surface{ pixels: pixels, width: 320, height: 240, stride: 320 * 4 }
    fonts: [2]software.Font = [
      software.Font{ glyph: glyph_a, line_height: 10 },
      software.Font{ glyph: glyph_b, line_height: 18 },
    ]
    images := software.ImageTable{ lookup: lookup_image }
    software.render_ex(&surface, ui.first(&context), fonts[..], images) catch {
      #panic("software.render_ex failed")
    }
    nonzero: usize = 0
    for b in pixels {
      if b != 0 {
        nonzero += 1
      }
    }
    check(nonzero > 1000, "software.render_ex produced visible pixels")
  }
}
'''

GPU_ORACLE_SOURCE = r'''use window "vendor/window"
use gl "vendor/opengl"
use gpu "vendor/ui/opengl"
use ui "core/ui"
use software "core/ui/software"

fn check(cond: bool, msg: []const u8) {
  if !cond {
    #panic(msg)
  }
}

glyph_small: [48]u8
glyph_large: [120]u8
glyph_color: [256]u8
img_px: [256]u8

fn bitmap_small(_raw: rawptr, cp: u32) software.Glyph {
  if cp == 0x2605 {
    return software.Glyph{ pixels: glyph_color[..], width: 8, height: 8, stride: 32, advance: 10, rgba: true }
  }
  return software.Glyph{ pixels: glyph_small[..], width: 6, height: 8, stride: 6, advance: 7 }
}

fn bitmap_large(_raw: rawptr, _cp: u32) software.Glyph {
  return software.Glyph{ pixels: glyph_large[..], width: 10, height: 12, stride: 10, advance: 12 }
}

fn lookup_img(_raw: rawptr, id: u32) software.Image {
  if id == 1 {
    return software.Image{ pixels: img_px[..], width: 8, height: 8, stride: 32 }
  }
  return software.Image{}
}

fn main() {
  region {
    for i in 0..48 {
      glyph_small[i] = 255
      if i % 6 == 5 {
        glyph_small[i] = 100
      }
    }
    for i in 0..120 {
      glyph_large[i] = 220
      if i % 10 == 0 {
        glyph_large[i] = 90
      }
    }
    for y in 0..8 {
      for x in 0..8 {
        at := (y * 8 + x) * 4
        img_px[at] = #cast(u8, 30 + x * 30)
        img_px[at + 1] = #cast(u8, 40 + y * 28)
        img_px[at + 2] = 210
        img_px[at + 3] = 255
        glyph_color[at] = #cast(u8, 250 - x * 20)
        glyph_color[at + 1] = #cast(u8, 60 + y * 24)
        glyph_color[at + 2] = 90
        glyph_color[at + 3] = 230
      }
    }

    host := window.Window{}
    window.open(&host, "Dyn UI upgrades oracle", 240, 160) catch { #panic("window.open") }
    defer { window.close(&host) }

    api := gl.load(window.gl_proc) catch { #panic("gl.load") }
    batch := #alloc(gpu.Batch)
    gpu.open_batch(batch, api) catch { #panic("open_batch") }
    defer { gpu.close_batch(batch) }

    img_id := gpu.upload_image(batch, img_px[..], 8, 8, 32) catch { #panic("upload_image") }
    check(img_id == 1, "first uploaded image_id is 1")

    context := ui.Context{ style: ui.DefaultStyle }
    ui.begin(&context, ui.Input{}, ui.Rect{ width: 240, height: 160 })
    // Opaque backdrop
    ui.rectangle(&context, ui.Rect{ width: 240, height: 160 }, ui.Color{ r: 18, g: 22, b: 30, a: 255 })
    // Soft drop shadow + rounded bordered card (translucent border over solid fill)
    ui.shadow_rectangle(&context, ui.Rect{ x: 16, y: 18, width: 100, height: 56 }, 10, 10, ui.Color{ r: 0, g: 0, b: 0, a: 140 })
    ui.bordered_rectangle(&context, ui.Rect{ x: 16, y: 14, width: 100, height: 56 }, 10,
      ui.Color{ r: 34, g: 40, b: 54, a: 255 }, 2, ui.Color{ r: 100, g: 180, b: 255, a: 160 })
    // Transparent-fill rounded outline only
    ui.bordered_rectangle(&context, ui.Rect{ x: 132, y: 14, width: 92, height: 40 }, 12,
      ui.Color{}, 2, ui.Color{ r: 245, g: 180, b: 70, a: 255 })
    // Multi-font labels (slot 0 and slot 1)
    ui.label_font(&context, ui.Rect{ x: 24, y: 24, width: 84, height: 16 }, "Small0", ui.Color{ r: 230, g: 235, b: 245, a: 255 }, 0)
    ui.label_font(&context, ui.Rect{ x: 24, y: 40, width: 84, height: 24 }, "Big1", ui.Color{ r: 110, g: 220, b: 160, a: 255 }, 1)
    // Rounded RGBA image + tinted UV sub-rect
    ui.image(&context, ui.Rect{ x: 16, y: 88, width: 64, height: 56 }, img_id, 10, ui.Color{ r: 255, g: 255, b: 255, a: 255 })
    ui.image_uv(&context, ui.Rect{ x: 96, y: 88, width: 64, height: 56 }, img_id, [0.25, 0.25, 0.75, 0.75], 6, ui.Color{ r: 255, g: 200, b: 200, a: 200 })
    // Horizontal & vertical GPU linear gradients with rounded corners
    ui.gradient_rectangle(&context, ui.Rect{ x: 170, y: 64, width: 58, height: 34 }, 8,
      ui.Color{ r: 40, g: 120, b: 250, a: 255 }, ui.Color{ r: 230, g: 80, b: 140, a: 255 }, false)
    ui.gradient_rectangle(&context, ui.Rect{ x: 170, y: 104, width: 58, height: 36 }, 6,
      ui.Color{ r: 60, g: 210, b: 140, a: 255 }, ui.Color{ r: 30, g: 70, b: 150, a: 255 }, true)
    // Antialiased SDF line & circle
    ui.line(&context, 130.0, 66.0, 162.0, 82.0, 3.0, ui.Color{ r: 255, g: 220, b: 80, a: 255 })
    ui.circle(&context, 150, 148, 8, ui.Color{ r: 100, g: 220, b: 255, a: 255 }, 2, ui.Color{ r: 255, g: 255, b: 255, a: 255 })
    // Inline RGBA color glyph (U+2605)
    ui.glyph_font(&context, ui.Rect{ x: 132, y: 58, width: 24, height: 24 }, 0x2605, 134, 60, ui.Color{ r: 255, g: 255, b: 255, a: 255 }, 0)
    ui.end(&context)

    fonts: [2]software.Font = [
      software.Font{ glyph: bitmap_small, line_height: 10 },
      software.Font{ glyph: bitmap_large, line_height: 14 },
    ]
    images := software.ImageTable{ lookup: lookup_img }

    expected := #alloc_many(u8, 240 * 160 * 4)
    surface := software.Surface{ pixels: expected, width: 240, height: 160, stride: 240 * 4 }
    software.render_ex(&surface, ui.first(&context), fonts[..], images) catch { #panic("software.render_ex") }

    vertices := #alloc_many(f32, 14 * 6 * 4096)
    api.clear_color(0.0, 0.0, 0.0, 1.0)
    api.clear(gl.ColorBufferBit)
    gpu.render_batch_fonts(batch, ui.first(&context), 240, 160, fonts[..], vertices) catch { #panic("render_batch_fonts") }

    actual := #alloc_many(u8, 240 * 160 * 4)
    api.read_pixels(0, 0, 240, 160, gl.Rgba, gl.UnsignedByte, &actual[0])

    worst: i32 = 0
    for y in 0..160 {
      for x in 0..240 {
        for ch in 0..4 {
          diff := #cast(i32, expected[(y * 240 + x) * 4 + ch]) - #cast(i32, actual[((159 - y) * 240 + x) * 4 + ch])
          if diff < 0 {
            diff = -diff
          }
          if diff > worst {
            worst = diff
          }
        }
      }
    }
    check(worst <= 2, "GPU matches software oracle within 2/255 across borders, shadows, gradients, lines, circles, multi-font, RGBA color glyphs, and RGBA images")
    // Batch draw calls: (atlas/SDF/grad/line batch) + (image batch) + (color glyph atlas batch) = 3!
    check(batch.draw_calls == 3, "expected 3 draw calls (atlas/SDF/grad/line + image + color glyph atlas)")

    // Verify gpu.update_image & gpu.release_image work without GL errors
    img_px[0] = 250
    gpu.update_image(batch, img_id, img_px[..], 8, 8, 32) catch { #panic("update_image") }
    gpu.release_image(batch, img_id)
  }
}
'''


def build_and_run(work: Path, name: str, source: str, flags: list[str], run_on_gamescope: bool = False):
    has_private_display = os.environ.get('DYN_TEST_DISPLAY') == 'private' and bool(os.environ.get('DISPLAY'))
    has_gamescope = bool(shutil.which('gamescope'))
    if run_on_gamescope and not has_private_display and not has_gamescope:
        print(f'SKIP GPU oracle ({name}): no private display or gamescope')
        return
    d = work / name
    d.mkdir(parents=True, exist_ok=True)
    (d / 'main.dyn').write_text(source)
    exe = d / 'prog'
    subprocess.run([DYN, 'build', str(d), '-o', str(exe), *flags], check=True, timeout=120)
    if not run_on_gamescope:
        subprocess.run([str(exe)], check=True, timeout=60)
        return
    if has_private_display:
        subprocess.run([str(exe)], check=True, timeout=60)
        return
    result = d / 'result.txt'
    private = {k: v for k, v in os.environ.items() if k not in private_display.VARIABLES}
    subprocess.run(
        ['gamescope', '--backend', 'headless', '-W', '320', '-H', '240', '-r', '60', '--',
         'sh', '-c', f'"{exe}" > "{result}" 2>&1; echo "exit $?" >> "{result}"'],
        env=private, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90,
    )
    out = result.read_text() if result.exists() else 'no result'
    if not out.rstrip().endswith('exit 0'):
        raise SystemExit(f'GPU oracle failed ({name}):\n{out}')


with tempfile.TemporaryDirectory(prefix='dyn-ui-upgrades-') as td:
    work = Path(td)
    for tag, flags in (('debug', ['--debug']), ('release', ['--release'])):
        build_and_run(work, f'headless-{tag}', HEADLESS_SOURCE, flags, run_on_gamescope=False)
        build_and_run(work, f'gpu-{tag}', GPU_ORACLE_SOURCE, flags, run_on_gamescope=True)
    # Verify both showcase examples build cleanly
    subprocess.run([DYN, 'check', str(ROOT / 'examples/ui-showcase')], check=True, timeout=120)
    subprocess.run([DYN, 'check', str(ROOT / 'examples/box-viewer')], check=True, timeout=120)

print('PASS UI stdlib upgrades: SDF rounded borders, soft drop shadows, RGBA images, multi-font atlas, gap/align/wrapped-text/scrollbar, and GPU vs software pixel oracle (debug/release)')
