#!/usr/bin/env python3
"""Standalone Linux media/transfer/grammar provider qualification.

All workflows and the combined C ABI oracle are required by default; missing
providers/fonts fail. --providers selects an explicit subset. No downloads.
Compiler-owned fixtures replace sibling example and test dependencies.
"""
import argparse
import http.server
import json
import os
import platform
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile
import threading
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT/'build')).resolve()
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--providers', nargs='+', help='Explicit workflow subset; default requires all media providers')
options = parser.parse_args()
if platform.system() != 'Linux':
    raise RuntimeError('Media qualification requires native Linux')
env = dict(os.environ)
local = BUILD/'vendor-deps/install'
for key, suffix in [('PKG_CONFIG_PATH', 'lib/pkgconfig'), ('DYN_LIBRARY_PATH', 'lib'), ('LD_LIBRARY_PATH', 'lib')]:
    env[key] = str(local/suffix) + (os.pathsep + env[key] if env.get(key) else '')
dyn = str(Path(env.get('DYN', BUILD/'dyn-release')).resolve())
FIXTURES = {
    'tree-sitter-example': r'''use ts "vendor/tree_sitter"
use "std/console"
use "heap/strings"
use "core/bytes"
// Grammar is separate from runtime. This example uses the packaged C grammar.
#link("tree-sitter-c")
extern fn language "tree_sitter_c"() ts.Language
fn main() {
  parser := ts.parser_create_owned() catch { #panic("unexpected failure") }
  defer ts.parser_destroy_owned(parser)
  ts.parser_language(parser, language()) catch { #panic("unexpected failure") }
  parsed := ts.parse(parser, nil, "int x;") catch { #panic("unexpected failure") }
  defer ts.tree_destroy_owned(parsed)
  node := ts.root(parsed)
  if !bytes.equal(ts.node_type(node, 128), "translation_unit") || ts.node_has_error(node) {
    #panic("root")
  }
  if ts.node_end(node) != 6 || ts.child_count(node) != 1 {
    #panic("range")
  }
  if ts.node_valid(ts.child(node, 99)) {
    #panic("missing child")
  }
  copied := ts.tree_copy_owned(parsed) catch { #panic("unexpected failure") }
  defer ts.tree_destroy_owned(copied)
  edit := ts.Edit{ start_byte: 4, old_end_byte: 5, new_end_byte: 7, start_point: ts.Point{ column: 4 }, old_end_point: ts.Point{ column: 5 }, new_end_point: ts.Point{ column: 7 } }
  ts.tree_edit(parsed, &edit) catch { #panic("unexpected failure") }
  reparsed := ts.parse(parser, parsed, "int xyz;") catch { #panic("unexpected failure") }
  defer ts.tree_destroy_owned(reparsed)
  if ts.node_end(ts.root(reparsed)) != 8 || ts.node_has_error(ts.root(reparsed)) {
    #panic("incremental parse")
  }
  if ts.node_end(ts.root(copied)) != 6 {
    #panic("copy changed")
  }
  malformed := ts.parse(parser, nil, "int = ;") catch { #panic("unexpected failure") }
  defer ts.tree_destroy_owned(malformed)
  if !ts.node_has_error(ts.root(malformed)) {
    #panic("syntax error missing")
  }
  console.println("Tree-sitter: parsed, traversed, copied and incrementally reparsed C")
}
''',
    'regex-example': r'''use regex "vendor/pcre2"
use "std/console"
use "core/bytes"
fn rejected(pattern: regex.Pattern, data: regex.MatchData, subject: []const u8, start: usize) bool {
  _ = regex.match(pattern, data, subject, start) catch { return true }
  return false
}
fn compiles(source: []const u8) bool {
  wrong := regex.compile_owned(source, 0) catch { return false }
  regex.pattern_destroy_owned(wrong)
  return true
}
fn capture_missing(data: regex.MatchData, index: u32) bool {
  _ = regex.capture(data, index) catch err {
    case err {
      .NotFound => { return true }
      _ => { return false }
    }
  }
  return false
}
fn main() {
  compiled := regex.compile_owned("name=([a-z]+)", 0) catch { #panic("unexpected failure") }
  defer regex.pattern_destroy_owned(compiled)
  data := regex.match_data_create_owned(compiled)
  if data == nil {
    #panic("match allocation")
  }
  defer regex.match_data_destroy_owned(data)
  subject := "name=ada"
  if !(regex.match(compiled, data, subject, 0) catch false) {
    #panic("match")
  }
  span := regex.capture(data, 1) catch { #panic("unexpected failure") }
  if !bytes.equal(subject[span.start..span.end], "ada") {
    #panic("capture")
  }
  if (regex.match(compiled, data, "123", 0) catch true) {
    #panic("no-match status")
  }
  if !rejected(compiled, data, subject, 999) {
    #panic("start validation")
  }
  if compiles("(") {
    #panic("invalid pattern accepted")
  }
  unicode := regex.compile_owned("(.)?", regex.Utf | regex.Ucp) catch { #panic("unexpected failure") }
  defer regex.pattern_destroy_owned(unicode)
  unicode_data := regex.match_data_create_owned(unicode)
  if unicode_data == nil {
    #panic("Unicode match data")
  }
  defer regex.match_data_destroy_owned(unicode_data)
  bad_utf: [1]u8 = [255]
  if !rejected(unicode, unicode_data, bad_utf[..], 0) {
    #panic("invalid UTF accepted")
  }
  if !(regex.match(unicode, unicode_data, "", 0) catch false) {
    #panic("empty match")
  }
  if !capture_missing(unicode_data, 1) {
    #panic("unset capture")
  }
  console.println("PCRE2: captured ada; no-match and invalid pattern handled")
}
''',
    'lua-example': r'''use "vendor/lua"
use "std/console"
use "core/bytes"
fn executes(state: lua.State, source: []const u8) bool {
  lua.execute(state, source) catch { return false }
  return true
}
fn bytes_fail(state: lua.State, index: i32) bool {
  _ = lua.bytes(state, index) catch { return true }
  return false
}
fn integer_fails(state: lua.State, index: i32) bool {
  _ = lua.integer(state, index) catch { return true }
  return false
}
fn main() {
  state := lua.create_owned() catch { #panic("unexpected failure") }
  defer lua.destroy_owned(state)
  lua.execute(state, "return 6 * 7") catch { #panic("unexpected failure") }
  if (lua.integer(state, -1) catch 0) != 42 {
    #panic("Lua result")
  }
  lua.pop(state, 1) catch { #panic("unexpected failure") }
  lua.execute(state, "return 'hello'") catch { #panic("unexpected failure") }
  if !bytes.equal(lua.bytes(state, -1) catch "", "hello") {
    #panic("Lua bytes")
  }
  lua.pop(state, 1) catch { #panic("unexpected failure") } // text expires here.
  if executes(state, "return (") || lua.stack_size(state) != 1 {
    #panic("Lua syntax failure")
  }
  lua.pop(state, 1) catch { #panic("unexpected failure") }
  if executes(state, "return missing()") {
    #panic("Lua runtime failure")
  }
  lua.pop(state, 1) catch { #panic("unexpected failure") }
  underflow := false
  lua.pop(state, 1) catch { underflow = true }
  if lua.stack_size(state) != 0 || !underflow {
    #panic("Lua stack balance")
  }
  lua.execute(state, "") catch { #panic("unexpected failure") }
  if lua.stack_size(state) != 1 {
    #panic("empty Lua chunk")
  }
  if !bytes_fail(state, -1) || !integer_fails(state, 0) {
    #panic("Lua result validation")
  }
  lua.pop(state, 1) catch { #panic("unexpected failure") }
  console.println("Lua: 42; protected syntax/runtime failures; balanced stack")
}
''',
    'archive-example': r'''use "vendor/archive"
use "heap/mem"
use "std/fs"
use "std/os/linux"
use "std/console"
fn main() {
  storage := mem.arena_alloc(16 * 1024 * 1024)
  defer {
    mem.arena_release(storage)
  }
  args := linux.process_arguments(storage)
  if args.len != 2 {
    console.println("usage: archive-example ARCHIVE")
    return
  }
  loaded := fs.read_all(storage, args[1], 8 * 1024 * 1024) catch { #panic("cannot read a fixture") }
  reader := archive.open_memory_owned(loaded) catch { #panic("unexpected failure") }
  defer {
    archive.destroy_owned(&reader)
  }
  buffer: [4096]u8
  for true {
    entry := archive.next(&reader) catch { #panic("unexpected failure") }
    if reader.ended {
      break
    }
    name := archive.entry_name(entry, 4096) catch { #panic("entry name") }
    console.println("{}", name)
    for true {
      count := archive.read(&reader, buffer[..]) catch { #panic("unexpected failure") }
      if count == 0 {
        break
      }
      console.print("{}", buffer[..count])
    }
  }
}
''',
    'curl-example': r'''use "vendor/curl"
use "heap/mem"
use "std/os/linux"
use "std/console"
fn main() {
  storage: [65536]u8
  arena := mem.arena_from_buffer(storage[..])
  args := linux.process_arguments(arena)
  if args.len != 2 {
    console.println("usage: curl-example URL")
    return
  }
  curl.init() catch { #panic("unexpected failure") }
  defer curl.cleanup()
  url: [4096]u8
  response: [16384]u8
  result := curl.get_into(args[1], url[..], response[..], 5000) catch { #panic("unexpected failure") }
  console.println("HTTP {}", result.http_status)
  console.print("{}", response[..result.written])
}
''',
    'sdl3-image-example': r'''use "vendor/sdl3"
use image "vendor/sdl3/image"
use "heap/mem"
use "std/fs"
use "std/os/linux"
use "std/console"
fn decodes(bytes: []const u8) bool {
  surface := image.decode_owned(bytes) catch { return false }
  sdl3.surface_destroy_owned(surface)
  return true
}
fn main() {
  storage := mem.arena_alloc(16 * 1024 * 1024)
  defer {
    mem.arena_release(storage)
  }
  args := linux.process_arguments(storage)
  if args.len != 2 {
    console.println("usage: sdl3-image-example IMAGE")
    return
  }
  path: [4096]u8
  surface := image.load_owned(args[1], path[..]) catch { #panic("unexpected failure") }
  defer sdl3.surface_destroy_owned(surface)
  bytes := fs.read_all(storage, args[1], 8 * 1024 * 1024) catch { #panic("cannot read a fixture") }
  decoded := image.decode_owned(bytes) catch { #panic("unexpected failure") }
  defer sdl3.surface_destroy_owned(decoded)
  if decodes("not an image") {
    #panic("malformed image accepted")
  }
  console.println("SDL_image: loaded file and decoded caller buffer")
}
''',
    'sdl3-font-example': r'''use "vendor/sdl3"
use ttf "vendor/sdl3/ttf"
use "heap/mem"
use "std/os/linux"
use "std/console"
fn opens(file: []const u8, buffer: []u8, points: f32) bool {
  font := ttf.open_owned(file, buffer, points) catch { return false }
  ttf.destroy_owned(font)
  return true
}
fn main() {
  storage: [65536]u8
  arena := mem.arena_from_buffer(storage[..])
  args := linux.process_arguments(arena)
  if args.len != 2 {
    console.println("usage: sdl3-font-example FONT.ttf")
    return
  }
  ttf.init() catch { #panic("unexpected failure") }
  defer ttf.quit()
  path: [4096]u8
  font := ttf.open_owned(args[1], path[..], 20.0) catch { #panic("unexpected failure") }
  defer ttf.destroy_owned(font)
  empty := ttf.measure(font, "") catch { #panic("empty text") }
  if empty.width != 0 {
    #panic("empty text")
  }
  measured := ttf.measure(font, "Hello Dyn") catch { #panic("unexpected failure") }
  if measured.width <= 0 || measured.height <= 0 {
    #panic("font measure")
  }
  surface := ttf.render_owned(font, "Hello Dyn", sdl3.Color{ red: 255, green: 255, blue: 255, alpha: 255 }) catch { #panic("unexpected failure") }
  defer sdl3.surface_destroy_owned(surface)
  if opens(args[1], path[..], 0.0) {
    #panic("font size validation")
  }
  console.println("SDL_ttf: measured and rendered text")
}
''',
    'opengl-example': r'''use "vendor/sdl3"
use gl "vendor/opengl"
use "heap/mem"
use "std/os/linux"
use "std/console"
use "heap/strings"
use "core/bytes"
use c "heap/c"
fn shader(api: *gl.Api, kind: u32, source: []const u8) u32 {
  value := api.create_shader(kind)
  if value == 0 {
    #panic("create shader")
  }
  pointer := &source[0]
  length := #cast(i32, source.len)
  api.shader_source(value, 1, &pointer, &length)
  api.compile_shader(value)
  compiled: i32 = 0
  api.get_shader_iv(value, gl.CompileStatus, &compiled)
  if compiled == 0 {
    log: [2048]u8
    written: i32 = 0
    api.get_shader_log(value, 2048, &written, &log[0])
    if written > 0 && written <= 2048 {
      console.eprintln("{}", log[..#cast(usize, written)])
    }
    api.delete_shader(value)
    #panic("compile shader")
  }
  return value
}
fn missing_proc(name: *const u8) rawptr {
  return nil
}
fn atlas_smoke(api: *gl.Api) {
  vertex := shader(api, gl.VertexShader, "#version 330 core\nlayout(location=0) in vec2 p; uniform vec2 uv_scale; out vec2 uv; void main(){uv=(p+1.0)*0.5*uv_scale;gl_Position=vec4(p,0,1);}")
  defer api.delete_shader(vertex)
  fragment := shader(api, gl.FragmentShader, "#version 330 core\nin vec2 uv; uniform sampler2D coverage; uniform vec4 tint; out vec4 color; void main(){color=vec4(tint.rgb,tint.a*texture(coverage,uv).r);}")
  defer api.delete_shader(fragment)
  program := api.create_program()
  defer api.delete_program(program)
  api.attach_shader(program, vertex)
  api.attach_shader(program, fragment)
  api.link_program(program)
  linked: i32 = 0
  api.get_program_iv(program, gl.LinkStatus, &linked)
  if linked == 0 { #panic("atlas shader link") }
  api.use_program(program)
  sampler_name := "coverage\x00"
  scale_name := "uv_scale\x00"
  tint_name := "tint\x00"
  sampler := api.get_uniform_location(program, &sampler_name[0])
  scale := api.get_uniform_location(program, &scale_name[0])
  tint := api.get_uniform_location(program, &tint_name[0])
  if sampler < 0 || scale < 0 || tint < 0 { #panic("atlas uniforms") }
  api.uniform_1i(sampler, 0)
  api.uniform_2f(scale, 1.0, 1.0)
  api.uniform_4f(tint, 1.0, 0.0, 0.0, 0.5)
  vao: u32 = 0
  vbo: u32 = 0
  texture: u32 = 0
  api.gen_vertex_arrays(1, &vao)
  api.gen_buffers(1, &vbo)
  api.gen_textures(1, &texture)
  defer api.delete_vertex_arrays(1, &vao)
  defer api.delete_buffers(1, &vbo)
  defer api.delete_textures(1, &texture)
  if vao == 0 || vbo == 0 || texture == 0 { #panic("atlas objects") }
  api.bind_vertex_array(vao)
  api.bind_buffer(gl.ArrayBuffer, vbo)
  vertices: [6]f32 = [-1.0, -1.0, 3.0, -1.0, -1.0, 3.0]
  api.buffer_data(gl.ArrayBuffer, #cast(isize, #sizeof(vertices)), &vertices[0], gl.DynamicDraw)
  api.enable_vertex_attribute(0)
  api.vertex_attribute(0, 2, gl.Float, 0, 8, nil)
  api.active_texture(gl.Texture0)
  api.bind_sampler(0, 0)
  api.bind_texture(gl.Texture2d, texture)
  api.tex_parameter_i(gl.Texture2d, gl.TextureMinFilter, #cast(i32, gl.Nearest))
  api.tex_parameter_i(gl.Texture2d, gl.TextureMagFilter, #cast(i32, gl.Nearest))
  api.tex_parameter_i(gl.Texture2d, gl.TextureWrapS, #cast(i32, gl.ClampToEdge))
  api.tex_parameter_i(gl.Texture2d, gl.TextureWrapT, #cast(i32, gl.ClampToEdge))
  alignment: i32 = 0
  api.get_integer(gl.UnpackAlignment, &alignment)
  api.pixel_store_i(gl.UnpackAlignment, 1)
  empty: [4]u8
  coverage: [4]u8 = [255, 128, 0, 255]
  api.tex_image_2d(gl.Texture2d, 0, #cast(i32, gl.R8), 2, 2, 0, gl.Red, gl.UnsignedByte, &empty[0])
  api.tex_sub_image_2d(gl.Texture2d, 0, 0, 0, 2, 2, gl.Red, gl.UnsignedByte, &coverage[0])
  api.pixel_store_i(gl.UnpackAlignment, alignment)
  api.viewport(0, 0, 8, 8)
  api.disable(gl.ScissorTest)
  api.clear_color(0.0, 0.0, 1.0, 1.0)
  api.clear(gl.ColorBufferBit)
  api.enable(gl.Blend)
  api.blend_equation_separate(gl.FuncAdd, gl.FuncAdd)
  api.blend_func_separate(gl.SrcAlpha, gl.OneMinusSrcAlpha, gl.One, gl.OneMinusSrcAlpha)
  api.scissor(0, 0, 4, 8)
  api.enable(gl.ScissorTest)
  if api.is_enabled(gl.Blend) == 0 || api.is_enabled(gl.ScissorTest) == 0 { #panic("atlas enables") }
  api.draw_arrays(gl.Triangles, 0, 3)
  pixel: [4]u8
  api.read_pixels(1, 1, 1, 1, gl.Rgba, gl.UnsignedByte, &pixel[0])
  if pixel[0] < 126 || pixel[0] > 130 || pixel[1] != 0 || pixel[2] < 125 || pixel[2] > 129 || pixel[3] != 255 { #panic("atlas solid alpha") }
  api.read_pixels(1, 6, 1, 1, gl.Rgba, gl.UnsignedByte, &pixel[0])
  if pixel[0] != 0 || pixel[1] != 0 || pixel[2] != 255 { #panic("atlas zero coverage") }
  api.read_pixels(6, 1, 1, 1, gl.Rgba, gl.UnsignedByte, &pixel[0])
  if pixel[0] != 0 || pixel[1] != 0 || pixel[2] != 255 { #panic("atlas scissor") }
  api.disable(gl.ScissorTest)
  api.draw_arrays(gl.Triangles, 0, 3)
  api.read_pixels(6, 1, 1, 1, gl.Rgba, gl.UnsignedByte, &pixel[0])
  if pixel[0] < 62 || pixel[0] > 66 || pixel[1] != 0 || pixel[2] < 189 || pixel[2] > 193 || pixel[3] != 255 { #panic("atlas partial coverage") }
  api.disable(gl.Blend)
  api.use_program(0)
  api.bind_vertex_array(0)
  api.bind_buffer(gl.ArrayBuffer, 0)
  api.bind_texture(gl.Texture2d, 0)
  if api.get_error() != 0 { #panic("atlas GL error") }
}
fn load_fails(proc: fn(*const u8) rawptr) bool {
  _ = gl.load(proc) catch { return true }
  return false
}
fn missing_texture_proc(name: *const u8) rawptr {
  text := c.bytes_from_string(name, 64) catch ""
  if bytes.equal(text, "glTexImage2D") { return nil }
  return sdl3.gl_proc(name)
}
fn main() {
  if !load_fails(missing_proc) {
    #panic("missing symbol accepted")
  }
  if !load_fails(nil) {
    #panic("nil loader accepted")
  }
  backing: [65536]u8
  arena := mem.arena_from_buffer(backing[..])
  args := linux.process_arguments(arena)
  smoke := args.len == 2 && bytes.equal(args[1], "--smoke")
  sdl3.init_video() catch { #panic("unexpected failure") }
  defer sdl3.quit()
  sdl3.gl_request_core(3, 3) catch { #panic("unexpected failure") }
  title: [64]u8
  window := sdl3.window_create("Dyn OpenGL triangle", title[..], 640, 480, sdl3.WindowOpenGL | sdl3.WindowResizable) catch { #panic("unexpected failure") }
  defer sdl3.window_destroy_owned(window)
  context := sdl3.gl_create_owned(window) catch { #panic("unexpected failure") }
  defer sdl3.gl_destroy_owned(context)
  sdl3.gl_make_current(window, context) catch { #panic("unexpected failure") }
  loaded := gl.load(sdl3.gl_proc) catch { #panic("unexpected failure") }
  if !load_fails(missing_texture_proc) {
    #panic("partial atlas API accepted")
  }
  api := &loaded
  major: i32 = 0
  minor: i32 = 0
  profile: i32 = 0
  api.get_integer(33307, &major)
  api.get_integer(33308, &minor)
  api.get_integer(37158, &profile)
  if major < 3 || (major == 3 && minor < 3) || (profile & 1) == 0 {
    #panic("GL 3.3 core required")
  }
  if smoke {
    invalid := api.create_shader(gl.VertexShader)
    if invalid == 0 {
      #panic("test shader")
    }
    bad_source := "this is not GLSL"
    bad_pointer := &bad_source[0]
    bad_length := #cast(i32, bad_source.len)
    api.shader_source(invalid, 1, &bad_pointer, &bad_length)
    api.compile_shader(invalid)
    compiled: i32 = 0
    api.get_shader_iv(invalid, gl.CompileStatus, &compiled)
    log: [2048]u8
    written: i32 = 0
    api.get_shader_log(invalid, 2048, &written, &log[0])
    api.delete_shader(invalid)
    if compiled != 0 || written <= 0 || written > 2048 {
      #panic("shader diagnostics")
    }
  }
  if smoke { atlas_smoke(api) }
  // Vsync is optional: a driver without it still renders.
  vsync := false
  sdl3.gl_swap_interval(1) catch { vsync = true }
  _ = vsync
  vertex := shader(api, gl.VertexShader, "#version 330 core\nlayout(location=0) in vec2 p; void main(){gl_Position=vec4(p,0,1);}")
  defer api.delete_shader(vertex)
  fragment := shader(api, gl.FragmentShader, "#version 330 core\nout vec4 color; void main(){color=vec4(1,0,0,1);}")
  defer api.delete_shader(fragment)
  program := api.create_program()
  if program == 0 {
    #panic("program")
  }
  defer api.delete_program(program)
  api.attach_shader(program, vertex)
  api.attach_shader(program, fragment)
  api.link_program(program)
  linked: i32 = 0
  api.get_program_iv(program, gl.LinkStatus, &linked)
  if linked == 0 {
    #panic("link program")
  }
  vao: u32 = 0
  vbo: u32 = 0
  api.gen_vertex_arrays(1, &vao)
  api.gen_buffers(1, &vbo)
  defer api.delete_vertex_arrays(1, &vao)
  defer api.delete_buffers(1, &vbo)
  api.bind_vertex_array(vao)
  api.bind_buffer(gl.ArrayBuffer, vbo)
  vertices: [6]f32 = [-0.8, -0.8, 0.8, -0.8, 0.0, 0.8]
  api.buffer_data(gl.ArrayBuffer, #cast(isize, #sizeof(vertices)), #cast(rawptr, &vertices[0]), gl.StaticDraw)
  api.enable_vertex_attribute(0)
  api.vertex_attribute(0, 2, gl.Float, 0, 8, nil)
  event := sdl3.Event{}
  running := true
  frames: u32 = 0
  for running {
    for sdl3.poll_event(&event) {
      if sdl3.event_requests_close(&event) {
        running = false
      }
    }
    if !running {
      break
    }
    size := sdl3.window_pixel_size(window) catch { #panic("unexpected failure") }
    width := size.width
    height := size.height
    api.viewport(0, 0, width, height)
    api.clear_color(0.0, 0.0, 1.0, 1.0)
    api.clear(gl.ColorBufferBit)
    api.use_program(program)
    api.draw_arrays(gl.Triangles, 0, 3)
    if smoke {
      pixel: [4]u8
      api.read_pixels(width / 2, height / 2, 1, 1, gl.Rgba, gl.UnsignedByte, #cast(rawptr, &pixel[0]))
      if pixel[0] < 200 || pixel[1] > 30 || pixel[2] > 30 {
        #panic("triangle pixel mismatch")
      }
    }
    if api.get_error() != 0 {
      #panic("GL error")
    }
    sdl3.gl_swap(window) catch { #panic("unexpected failure") }
    frames += 1
    if smoke && frames == 3 {
      running = false
    }
  }
  console.println("OpenGL: triangle rendered; resources released on exit")
}
''',
    'curl-contract': r'''use "vendor/curl"
use "heap/mem"
use "std/os/linux"
use "core/bytes"
// Whether a transfer fails; capacity says it failed with Capacity.
fn get_fails(url: []const u8, url_buffer: []u8, destination: []u8, timeout_ms: i32) bool {
  _ = curl.get_into(url, url_buffer, destination, timeout_ms) catch { return true }
  return false
}
fn get_capacity(url: []const u8, url_buffer: []u8, destination: []u8, timeout_ms: i32) bool {
  _ = curl.get_into(url, url_buffer, destination, timeout_ms) catch err {
    case err {
      .Capacity => { return true }
      _ => { return false }
    }
  }
  return false
}
fn main() {
  backing: [65536]u8
  arena := mem.arena_from_buffer(backing[..])
  args := linux.process_arguments(arena)
  if args.len != 3 { #panic("URL required") }
  curl.init() catch { #panic("unexpected failure") }
  defer curl.cleanup()
  url: [4096]u8
  output: [256]u8
  result := curl.get_into(args[1], url[..], output[..], 5000) catch { #panic("unexpected failure") }
  if result.http_status != 200 || !bytes.equal(output[..result.written], "vendor transfer\n") { #panic("transfer") }
  missing := curl.get_into(args[2], url[..], output[..], 5000) catch { #panic("unexpected failure") }
  if missing.http_status != 404 { #panic("HTTP status is not transport error") }
  small: [1]u8
  if !get_capacity(args[1], url[..], small[..], 5000) { #panic("bounded output") }
  if !get_fails(args[1], small[..], output[..], 5000) { #panic("URL capacity") }
  if !get_fails("http://invalid\x00suffix", url[..], output[..], 5000) { #panic("URL NUL") }
  if !get_fails(args[1], url[..], output[..], 0) { #panic("timeout validation") }
  if !get_fails("file:///etc/passwd", url[..], output[..], 5000) { #panic("protocol restriction") }
}
''',
    'provider-abi': r'''use ts "vendor/tree_sitter"
use "vendor/sdl3"
use image "vendor/sdl3/image"
use ttf "vendor/sdl3/ttf"
use "heap/mem"
use "std/os/linux"
extern fn node_size "oracle_node_size"() usize
extern fn node_align "oracle_node_align"() usize
extern fn edit_size "oracle_edit_size"() usize
extern fn color_size "oracle_color_size"() usize
extern fn surface_valid "oracle_surface"(surface: sdl3.Surface) i32
fn main() {
  if #sizeof(ts.Node) != node_size() || #alignof(ts.Node) != node_align() || #sizeof(ts.Edit) != edit_size() || #sizeof(sdl3.Color) != color_size() { #panic("provider ABI mismatch") }
  backing: [65536]u8
  arena := mem.arena_from_buffer(backing[..])
  args := linux.process_arguments(arena)
  if args.len != 3 { #panic("image and font paths required") }
  buffer: [4096]u8
  surface := image.load_owned(args[1], buffer[..]) catch { #panic("unexpected failure") }
  defer sdl3.surface_destroy_owned(surface)
  if surface_valid(surface) == 0 { #panic("image dimensions") }
  ttf.init() catch { #panic("unexpected failure") }
  defer ttf.quit()
  font := ttf.open_owned(args[2], buffer[..], 18.0) catch { #panic("unexpected failure") }
  defer ttf.destroy_owned(font)
  rendered := ttf.render_owned(font, "Dyn", sdl3.Color{ red: 255, green: 127, blue: 64, alpha: 255 }) catch { #panic("unexpected failure") }
  defer sdl3.surface_destroy_owned(rendered)
  if surface_valid(rendered) == 0 { #panic("text dimensions") }
  sdl3.init_video() catch { #panic("unexpected failure") }
  defer sdl3.quit()
  window := sdl3.window_create("provider test", buffer[..], 64, 64, sdl3.WindowHidden) catch { #panic("unexpected failure") }
  defer sdl3.window_destroy_owned(window)
  renderer := sdl3.renderer_create_default_owned(window) catch { #panic("unexpected failure") }
  defer sdl3.renderer_destroy_owned(renderer)
  texture := sdl3.texture_from_surface_owned(renderer, surface) catch { #panic("unexpected failure") }
  defer sdl3.texture_destroy_owned(texture)
  sdl3.texture_draw(renderer, texture) catch { #panic("unexpected failure") }
  sdl3.present(renderer) catch { #panic("unexpected failure") }
}
''',
}
ABI_ORACLE = r'''#include <stddef.h>
#include <tree_sitter/api.h>
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <lua5.4/lua.h>
#include <curl/curl.h>
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
_Static_assert(sizeof(lua_Integer)==8 && sizeof(lua_Number)==8, "Lua default ABI required");
_Static_assert(LUA_VERSION_NUM==504, "Lua 5.4 required");
_Static_assert(PCRE2_UTF==524288 && PCRE2_UCP==131072 && PCRE2_CASELESS==8, "PCRE options");
_Static_assert(CURLOPT_URL==10002 && CURLOPT_WRITEFUNCTION==20011 && CURLOPT_WRITEDATA==10001, "curl pointer options");
_Static_assert(CURLOPT_NOSIGNAL==99 && CURLOPT_TIMEOUT_MS==155 && CURLOPT_PROTOCOLS_STR==10318 && CURLINFO_RESPONSE_CODE==2097154, "curl options");
_Static_assert(SDL_GL_CONTEXT_MAJOR_VERSION==17 && SDL_GL_CONTEXT_MINOR_VERSION==18 && SDL_GL_CONTEXT_PROFILE_MASK==20, "GL attributes");
size_t oracle_node_size(void) { return sizeof(TSNode); }
size_t oracle_node_align(void) { return _Alignof(TSNode); }
size_t oracle_edit_size(void) { return sizeof(TSInputEdit); }
size_t oracle_color_size(void) { return sizeof(SDL_Color); }
int oracle_surface(SDL_Surface *surface) { return surface && surface->w>0 && surface->h>0; }
'''

results = []

def available(packages):
    return subprocess.run(['pkg-config', '--exists', *packages], env=env).returncode == 0

def run(command, **kwargs):
    return subprocess.run(command, cwd=ROOT, env=kwargs.pop('env', env), check=True, timeout=60, **kwargs)

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b'vendor transfer\n'
        self.send_response(404 if self.path == '/missing' else 200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def log_message(self, *args):
        pass

with tempfile.TemporaryDirectory(prefix='dyn-vendors-') as directory:
    work = Path(directory)
    def png_chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind+data))
    image = work/'pixel.png'
    image.write_bytes(b'\x89PNG\r\n\x1a\n' + png_chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 6, 0, 0, 0)) + png_chunk(b'IDAT', zlib.compress(b'\0\xff\0\0\xff')) + png_chunk(b'IEND', b''))
    archive = work/'sample.zip'
    with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED) as writer:
        writer.writestr('hello.txt', 'archive payload\n')
    invalid = work/'invalid.zip'
    invalid.write_bytes(b'not an archive')
    fonts = [Path(env['DYN_TEST_FONT'])] if env.get('DYN_TEST_FONT') else list(Path('/usr/share/fonts').rglob('DejaVuSans.ttf'))
    font = str(fonts[0]) if fonts else None
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    url = f'http://127.0.0.1:{server.server_port}/'
    # Avoid host proxy configuration for local deterministic transfers.
    env['NO_PROXY'] = env['no_proxy'] = '127.0.0.1'
    cases = [
        ('tree-sitter-example', ['tree-sitter', 'tree-sitter-c'], [], 'incrementally reparsed'),
        ('regex-example', ['libpcre2-8'], [], 'captured ada'),
        ('lua-example', ['lua5.4'], [], 'balanced stack'),
        ('archive-example', ['libarchive'], [str(archive)], 'hello.txt\narchive payload'),
        ('curl-example', ['libcurl'], [url], 'HTTP 200\nvendor transfer'),
        ('sdl3-image-example', ['sdl3', 'sdl3-image'], [str(image)], 'decoded caller buffer'),
        ('sdl3-font-example', ['sdl3', 'sdl3-ttf'], [font] if font else [], 'rendered text'),
        ('opengl-example', ['sdl3'], ['--smoke'], 'triangle rendered'),
    ]
    if options.providers:
        unknown = set(options.providers) - {row[0] for row in cases}
        if unknown: parser.error('Unknown workflows: '+', '.join(sorted(unknown)))
        cases = [row for row in cases if row[0] in options.providers]
    try:
        for project, dependencies, arguments, expected in cases:
            if not available(dependencies) or (project == 'sdl3-font-example' and not font):
                message = f'Missing required provider/font for {project}'
                print(message, flush=True)
                raise RuntimeError(message)
            project_dir = work/(project+'-source')
            project_dir.mkdir()
            (project_dir/'main.dyn').write_text(FIXTURES[project])
            versions = subprocess.check_output(['pkg-config', '--modversion', *dependencies], env=env, text=True).splitlines()
            for mode in ([], ['--release']):
                binary = work/project
                run([dyn, 'build', str(project_dir), '--no-cache', '--quiet', '--output', str(binary), *mode])
                runtime_env = dict(env)
                if project == 'opengl-example':
                    runtime_env['SDL_VIDEODRIVER'] = env.get('DYN_TEST_GL_DRIVER', 'offscreen')
                output = run([str(binary), *arguments], env=runtime_env, capture_output=True, text=True)
                assert expected in output.stdout, output.stdout
                if project == 'archive-example':
                    bad = subprocess.run([str(binary), str(invalid)], env=env, capture_output=True, timeout=10)
                    assert bad.returncode != 0, 'corrupt archive accepted'
                if project == 'curl-example':
                    curl_dir = work/'curl-contract'
                    curl_dir.mkdir(exist_ok=True)
                    (curl_dir/'main.dyn').write_text(FIXTURES['curl-contract'])
                    run([dyn, 'build', str(curl_dir), '--no-cache', '--quiet', '--output', str(binary), *mode])
                    run([str(binary), url, url + 'missing'])
            print(f'PASS {project}: native debug/release; metadata versions {dict(zip(dependencies, versions))}', flush=True)
            results.append(dict(project=project, status='passed', versions=dict(zip(dependencies, versions))))
        if not options.providers:
            abi_dir = work/'provider-abi'
            abi_dir.mkdir()
            (abi_dir/'main.dyn').write_text(FIXTURES['provider-abi'])
            (abi_dir/'oracle.c').write_text(ABI_ORACLE)
            oracle = work/'oracle.o'
            flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', 'tree-sitter', 'sdl3', 'sdl3-ttf', 'lua5.4', 'libcurl', 'libpcre2-8'], env=env, text=True))
            run([*shlex.split(env.get('CC', 'cc')), '-std=c11', '-c', str(abi_dir/'oracle.c'), *flags, '-o', str(oracle)])
            for mode in ([], ['--release']):
                binary = work/'abi'
                run([dyn, 'build', str(abi_dir), '--no-cache', '--quiet', '--output', str(binary), '--link', str(oracle), *mode])
                run([str(binary), str(image), font], env=dict(env, SDL_VIDEODRIVER='dummy'))
            print('PASS provider ABI/layout and SDL surface/texture integration', flush=True)
            results.append(dict(project='provider-abi', status='passed'))
    except Exception as error:
        results.append(dict(project='qualification', status='failed', error=str(error)))
        raise
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
        BUILD.mkdir(parents=True, exist_ok=True)
        (BUILD/'vendor-media-results.json').write_text(json.dumps(results, indent=2)+'\n')
