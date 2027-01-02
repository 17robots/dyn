#!/usr/bin/env python3
"""Verify vendor/archive + vendor/zstd core/io streaming seams and vendor/sdl3 core/image helpers."""
import ctypes
import ctypes.util
import io
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve()
if not DYN.is_file():
    print('SKIP vendor-seams: compiler unavailable:', DYN)
    raise SystemExit(0)

HAS_ARCHIVE = ctypes.util.find_library('archive') is not None
HAS_ZSTD = ctypes.util.find_library('zstd') is not None
HAS_SDL3 = ctypes.util.find_library('SDL3') is not None


def make_tar_bytes() -> bytes:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w') as tf:
        for name, payload in [
            ('hello.txt', b'hello from streamed tar\n'),
            ('nested/data.bin', bytes((i * 37 + 11) % 251 for i in range(4096))),
        ]:
            info = tarfile.TarInfo(name=name)
            info.size = len(payload)
            tf.addfile(info, io.BytesIO(payload))
    return buf.getvalue()


ARCHIVE_STREAM_SRC = r'''#file(raw)
use archive "vendor/archive"
use z "vendor/zstd"
use bufio "core/bufio"
use bytes "core/bytes"
use io "core/io"
use "core/slice"
use fs "std/fs"

struct ChunkReader {
  data: []const u8,
  at: usize,
  chunk: usize,
  fail_after: usize,
  calls: usize,
}

fn chunk_read(raw: rawptr, dst: []u8) usize!io.IoErr {
  r := #cast(*ChunkReader, raw)
  r.calls += 1
  if r.calls > r.fail_after { fail .PermissionDenied }
  rem := r.data.len - r.at
  if rem == 0 { return 0 }
  n := rem
  if n > r.chunk { n = r.chunk }
  if n > dst.len { n = dst.len }
  _ = slice.copy(dst[..n], r.data[r.at..r.at + n])
  r.at += n
  return n
}

struct VecSink {
  data: []u8,
  len: usize,
}

fn vec_write(raw: rawptr, src: []const u8) usize!io.IoErr {
  s := #cast(*VecSink, raw)
  if src.len > s.data.len - s.len { fail .Capacity }
  _ = slice.copy(s.data[s.len..s.len + src.len], src)
  s.len += src.len
  return src.len
}

fn check_archive(ar: *archive.Reader) in region {
  e1 := archive.next(ar) catch { #panic("archive next 1") }
  if ar.ended { #panic("archive unexpectedly ended 1") }
  name1 := archive.entry_name(e1, 256) catch { #panic("entry_name 1") }
  if !bytes.equal(name1, "hello.txt") { #panic("name1 mismatch") }
  body1 := bufio.read_all(archive.entry_reader(ar), 65536) catch { #panic("entry_reader 1") }
  if !bytes.equal(body1, "hello from streamed tar\n") { #panic("body1 mismatch") }

  e2 := archive.next(ar) catch { #panic("archive next 2") }
  if ar.ended { #panic("archive unexpectedly ended 2") }
  name2 := archive.entry_name(e2, 256) catch { #panic("entry_name 2") }
  if !bytes.equal(name2, "nested/data.bin") { #panic("name2 mismatch") }
  body2 := bufio.read_all(archive.entry_reader(ar), 65536) catch { #panic("entry_reader 2") }
  if body2.len != 4096 { #panic("body2 len mismatch") }
  for i in 0..4096 {
    expected := #cast(u8, (i * 37 + 11) % 251)
    if body2[i] != expected { #panic("body2 content mismatch") }
  }

  _ = archive.next(ar) catch { #panic("archive next eof") }
  if !ar.ended { #panic("archive expected eof") }
}

fn main() {
  region {
    tar_bytes := fs.read_all("TAR_PATH", 1024 * 1024) catch { #panic("read tar fixture") }

    // 1. Stream raw tar from a small-chunk io.Reader into archive.open_reader_owned
    //    and extract each entry through archive.entry_reader (io.Reader).
    chunk_in := ChunkReader{ data: tar_bytes, chunk: 37, fail_after: 100000 }
    stream_buf: [64]u8
    src := archive.StreamSource{
      source: io.Reader{ data: &chunk_in, read: chunk_read },
      buffer: stream_buf[..],
    }
    ar := archive.open_reader_owned(&src) catch { #panic("open_reader_owned raw") }
    defer archive.destroy_owned(&ar)
    check_archive(&ar)

    // 2. Full streaming pipeline: tar -> zstd.encoder_writer -> zstd.decoder_reader
    //    -> archive.open_reader_owned -> archive.entry_reader -> bufio.read_all.
    enc_ws := #alloc_many(u8, z.encoder_workspace_size(3))
    zst_out := #alloc_many(u8, 131072)
    sink := VecSink{ data: zst_out }
    enc_buf: [256]u8
    enc := z.encoder(io.Writer{ data: &sink, write: vec_write }, enc_buf[..], enc_ws, 3)
    io.write(z.encoder_writer(&enc), tar_bytes) catch { #panic("zstd encode tar") }
    z.encoder_finish(&enc) catch { #panic("zstd finish tar") }

    dec_ws := #alloc_many(u8, z.decoder_workspace_size(21))
    zst_in := ChunkReader{ data: sink.data[..sink.len], chunk: 29, fail_after: 100000 }
    dec_buf: [128]u8
    dec := z.decoder(io.Reader{ data: &zst_in, read: chunk_read }, dec_buf[..], dec_ws, 21)
    pipe_buf: [128]u8
    pipe_src := archive.StreamSource{
      source: z.decoder_reader(&dec),
      buffer: pipe_buf[..],
    }
    ar2 := archive.open_reader_owned(&pipe_src) catch { #panic("open_reader_owned zstd pipe") }
    defer archive.destroy_owned(&ar2)
    check_archive(&ar2)

    // 3. Upstream io.Reader error propagates out of open_reader_owned.
    bad_in := ChunkReader{ data: tar_bytes, chunk: 32, fail_after: 0 }
    bad_buf: [64]u8
    bad_src := archive.StreamSource{
      source: io.Reader{ data: &bad_in, read: chunk_read },
      buffer: bad_buf[..],
    }
    got_perm := false
    _ = archive.open_reader_owned(&bad_src) catch err {
      case err {
        .PermissionDenied => { got_perm = true }
        _ => {}
      }
    }
    if !got_perm { #panic("expected upstream PermissionDenied") }
  }
}
'''

SDL3_IMAGE_CHECK_SRC = r'''use core_image "core/image"
use sdl_img "vendor/sdl3/image"

fn load_and_decode(path: str, raw: []const u8) usize in region {
  a := sdl_img.load_image(path) catch { return 0 }
  b := sdl_img.decode_image(raw) catch { return a.pixels.len }
  v := core_image.view(b.pixels, b.info.width, b.info.height, b.info.width * 4, .Rgba8)
  return a.pixels.len + v.pixels.len
}

fn main() {
  region {
    _ = load_and_decode("", "")
  }
}
'''

SDL3_SURFACE_RUN_SRC = r'''#file(raw)
use core_image "core/image"
use io "core/io"
use sdl3 "vendor/sdl3"

extern fn sdl_create_surface "SDL_CreateSurface"(width: i32, height: i32, format: u32) sdl3.Surface
extern fn sdl_write_pixel "SDL_WriteSurfacePixel"(surface: sdl3.Surface, x: i32, y: i32, r: u8, g: u8, b: u8, a: u8) bool

const FormatRgb24: u32 = 0x17101803

fn main() {
  region {
    // Reject nil surface cleanly.
    nil_rejected := false
    _ = sdl3.surface_to_image(nil) catch err {
      case err {
        .InvalidInput => { nil_rejected = true }
        _ => {}
      }
    }
    if !nil_rejected { #panic("nil surface should fail InvalidInput") }

    // Create a 3x2 RGB24 SDL_Surface and convert into RGBA8 core/image.Image.
    surface := sdl_create_surface(3, 2, FormatRgb24)
    if surface == nil { #panic("SDL_CreateSurface failed") }
    defer sdl3.surface_destroy_owned(surface)

    if !sdl_write_pixel(surface, 0, 0, 10, 20, 30, 255) { #panic("write (0,0)") }
    if !sdl_write_pixel(surface, 2, 0, 40, 50, 60, 255) { #panic("write (2,0)") }
    if !sdl_write_pixel(surface, 1, 1, 70, 80, 90, 255) { #panic("write (1,1)") }

    img := sdl3.surface_to_image(surface) catch { #panic("surface_to_image failed") }
    if img.info.width != 3 || img.info.height != 2 || img.info.channels != 4 {
      #panic("unexpected image dimensions")
    }
    if img.pixels.len != 3 * 2 * 4 {
      #panic("unexpected pixel buffer len")
    }
    // (0,0) => offset 0
    if img.pixels[0] != 10 || img.pixels[1] != 20 || img.pixels[2] != 30 || img.pixels[3] != 255 {
      #panic("pixel (0,0) mismatch")
    }
    // (2,0) => offset 8
    if img.pixels[8] != 40 || img.pixels[9] != 50 || img.pixels[10] != 60 || img.pixels[11] != 255 {
      #panic("pixel (2,0) mismatch")
    }
    // (1,1) => row 1, col 1 => (1*3 + 1)*4 = 16
    if img.pixels[16] != 70 || img.pixels[17] != 80 || img.pixels[18] != 90 || img.pixels[19] != 255 {
      #panic("pixel (1,1) mismatch")
    }
    // Confirm it feeds straight into core/image.view without conversion.
    view := core_image.view(img.pixels, img.info.width, img.info.height, img.info.width * 4, .Rgba8)
    if view.width != 3 || view.height != 2 { #panic("core/image.view failed") }
  }
}
'''


def main() -> None:
    checked = []
    with tempfile.TemporaryDirectory(prefix='dyn-vendor-seams-') as td:
        tmp = Path(td)

        # Always typecheck vendor/sdl3/image core/image helpers.
        sdl_img_dir = tmp / 'sdl-img-check'
        sdl_img_dir.mkdir()
        (sdl_img_dir / 'main.dyn').write_text(SDL3_IMAGE_CHECK_SRC)
        subprocess.run([str(DYN), 'check', str(sdl_img_dir), '--quiet'], cwd=ROOT, check=True, timeout=60)
        checked.append('sdl3/image check')

        # Run native SDL3 surface_to_image test when libSDL3 is present.
        if HAS_SDL3:
            sdl_run_dir = tmp / 'sdl-surface-run'
            sdl_run_dir.mkdir()
            (sdl_run_dir / 'main.dyn').write_text(SDL3_SURFACE_RUN_SRC)
            for mode in ([], ['--release']):
                out = sdl_run_dir / ('run-rel' if mode else 'run-dbg')
                subprocess.run([str(DYN), 'build', str(sdl_run_dir), '--quiet', '--no-cache', '--output', str(out), *mode], cwd=ROOT, check=True, timeout=120)
                subprocess.run([str(out)], cwd=ROOT, check=True, timeout=30)
            checked.append('sdl3.surface_to_image run(dbg+rel)')

        # Run native archive + zstd streaming pipeline test when both libs are present.
        if HAS_ARCHIVE and HAS_ZSTD:
            tar_path = tmp / 'fixture.tar'
            tar_path.write_bytes(make_tar_bytes())
            ar_dir = tmp / 'archive-stream'
            ar_dir.mkdir()
            (ar_dir / 'main.dyn').write_text(ARCHIVE_STREAM_SRC.replace('TAR_PATH', str(tar_path)))
            for mode in ([], ['--release']):
                out = ar_dir / ('run-rel' if mode else 'run-dbg')
                subprocess.run([str(DYN), 'build', str(ar_dir), '--quiet', '--no-cache', '--output', str(out), *mode], cwd=ROOT, check=True, timeout=120)
                subprocess.run([str(out)], cwd=ROOT, check=True, timeout=30)
            checked.append('archive+zstd streaming run(dbg+rel)')

    print('PASS vendor-seams:', ', '.join(checked))


if __name__ == '__main__':
    main()
