#!/usr/bin/env python3
"""Run expansion contract fixtures on the native host, without cross-toolchains.

Reuse each result suite's fixture-definition prefix; its top-level temporary
build/execution block is deliberately excluded. This keeps the independent
vectors identical to the full suites while avoiding their cross-target matrix.
"""
import ast
import io
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import wave

ROOT = Path(__file__).resolve().parents[1]
SUFFIX = '.exe' if os.name == 'nt' else ''
DYN = str(Path(os.environ.get('DYN', ROOT / ('build/dyn-release' + SUFFIX))).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))


def fixture(name):
    path = ROOT / 'tests' / name
    parsed = ast.parse(path.read_text(encoding='utf-8'), filename=str(path))
    prefix = []
    for statement in parsed.body:
        if isinstance(statement, (ast.With, ast.AsyncWith)):
            break
        prefix.append(statement)
    else:
        raise AssertionError(f'{name}: expected top-level fixture/execution boundary')
    namespace = {'__file__': str(path), '__name__': 'host_fixture'}
    exec(compile(ast.Module(body=prefix, type_ignores=[]), str(path), 'exec'), namespace)
    return namespace


def dyn_bytes(data):
    return '"' + ''.join(f'\\x{x:02x}' for x in data) + '"'


def segment(marker, payload):
    return bytes([255, marker]) + struct.pack('>H', len(payload) + 2) + payload


# Minimal independently specified baseline JPEG: DC0/EOB0, then six one pad bits.
jpeg = (b'\xff\xd8' + segment(219, b'\0' + bytes([1]) * 64)
        + segment(192, bytes([8, 0, 1, 0, 1, 1, 1, 17, 0]))
        + segment(196, bytes([0, 1]) + bytes(15) + b'\0'
                  + bytes([16, 1]) + bytes(15) + b'\0')
        + segment(218, bytes([1, 1, 0, 0, 63, 0])) + b'\x3f\xff\xd9')
gif = (b'GIF89a\x01\0\x01\0\x80\0\0\xff\0\0\0\0\0'
       b',\0\0\0\0\x01\0\x01\0\0\x02\x02\x44\x01\0;')
FORMATS = r'''use bmp "core/image/bmp"
use tga "core/image/tga"
use gif "core/image/gif"
use jpeg "core/image/jpeg"
use toml "core/encoding/toml"
use bytes "core/bytes"
fn check(ok: bool) { if !ok { #panic("host formats") } }
fn rejected(kind: u8, source: []const u8) bool {
 region {
  if kind == 0 { _ = bmp.decode(source) catch { return true } }
  if kind == 1 { _ = tga.decode(source) catch { return true } }
  if kind == 2 { _ = gif.decode(source) catch { return true } }
  if kind == 3 { _ = jpeg.decode(source) catch { return true } }
  if kind == 4 { _ = toml.parse(source) catch { return true } }
 }
 return false
}
fn main() {
 region {
  pixels: [8]u8 = [255,0,0,255,0,128,255,64]
  bitmap := bmp.encode(pixels[..],2,1,4) catch { #panic("unexpected failure") }
  decoded := bmp.decode(bitmap) catch { #panic("unexpected failure") }
  check(bytes.equal(decoded.pixels,pixels[..]))
  targa := tga.encode(pixels[..],2,1,4) catch { #panic("unexpected failure") }
  uncompressed := tga.decode(targa) catch { #panic("unexpected failure") }
  check(bytes.equal(uncompressed.pixels,pixels[..]))
  animation := gif.decode(GIF_BYTES) catch { #panic("unexpected failure") }
  check(bytes.equal(animation.image.pixels,"\xff\0\0\xff"))
  photo := jpeg.decode(JPEG_BYTES) catch { #panic("unexpected failure") }
  check(bytes.equal(photo.pixels,"\x80\x80\x80\xff"))
  check(rejected(0,"BM"))
  check(rejected(1,"bad"))
  check(rejected(2,"GIF89a"))
  check(rejected(3,"\xff\xd8"))
  root := toml.parse("[owner]\nname='Dyn'\nports=[8000,8001]\n[[products]]\nx=1979-05-27T07:32:00Z\n") catch { #panic("toml") }
  owner := toml.member(root,"owner")
  check(bytes.equal(toml.member(owner,"name").text,"Dyn"))
  check(bytes.equal(toml.index(toml.member(owner,"ports"),1).text,"8001"))
  encoded := toml.encode(root) catch { #panic("toml encode") }
  _ = toml.parse(encoded) catch { #panic("toml reparse") }
  check(rejected(4,"a=1\na=2"))
 }
}'''.replace('GIF_BYTES', dyn_bytes(gif)).replace('JPEG_BYTES', dyn_bytes(jpeg))

cases = []
for script, key in (
    ('crypto-results.py', 'AEAD'), ('crypto-results.py', 'KEYS'),
    ('curve25519-results.py', 's'), ('p256-results.py', 's'),
    ('x509-results.py', 'SOURCE'), ('der-pem-results.py', 'SOURCE'),
    ('image-results.py', 'SOURCE'), ('pnm-results.py', 'SOURCE'),
    ('wav-results.py', 'source'), ('cbor-results.py', 'SOURCE'),
    ('msgpack-results.py', 'SOURCE'), ('protobuf-results.py', 'SOURCE'),
    ('text-layout.py', 'SOURCE'),
):
    cases.append((script.removesuffix('.py') + '-' + key.lower(), fixture(script)[key]))
font = fixture('font-results.py')
for long_loca, cmap12 in ((False, False), (True, True)):
    data, _ = font['fixture'](long_loca, cmap12)
    declaration = 'data: [' + str(len(data)) + ']u8 = [' + ','.join(map(str, data)) + ']\n'
    font_src = font['SOURCE']
    if font_src.startswith('#file(raw)\n'):
        font_src = '#file(raw)\n' + declaration + font_src[len('#file(raw)\n'):]
    else:
        font_src = declaration + font_src
    cases.append(('font-' + ('long' if long_loca else 'short'), font_src))
cases.append(('bmp-tga-gif-jpeg-toml', FORMATS))

for script in ('ui-box-edit.py', 'ui-box-extras.py', 'ui-box-cache.py', 'ui-box-ime.py', 'text-edit-results.py', 'ui-box-correction.py'):
    cases.append((script.removesuffix('.py'), fixture(script)['SOURCE']))
system = fixture('font-system-results.py')
system_regular = system['face']('Test 😀', mono=True)
system_bold = system['face']('Test 😀', 'Bold Italic', 700, True, True)
system_invalid = system['face'](b'\xd8\x00\x00A')
declarations = ''.join(f'{name}: [{len(data)}]u8 = [{",".join(map(str, data))}]\n'
                       for name, data in [('regular_data', system_regular), ('bold_data', system_bold), ('invalid_data', system_invalid)])
sys_src = system['SOURCE']
if sys_src.startswith('#file(raw)\n'):
    sys_src = '#file(raw)\n' + declarations + sys_src[len('#file(raw)\n'):]
else:
    sys_src = declarations + sys_src
cases.append(('font-system-metadata', sys_src))
cases.append(('font-system-scan', system['SCAN_SOURCE'].replace('FONT_DIRECTORY', 'fonts')))

with tempfile.TemporaryDirectory(prefix='dyn-expansion-host-') as directory:
    work = Path(directory)
    for name, source in cases:
        project = work / name
        project.mkdir()
        (project / 'main.dyn').write_text(source, encoding='utf-8')
        if name == 'font-system-scan':
            fonts = project / 'fonts'
            (fonts / 'nested').mkdir(parents=True)
            (fonts / 'regular.TTF').write_bytes(system_regular)
            (fonts / 'nested/bold.ttf').write_bytes(system_bold)
            (fonts / 'invalid.ttf').write_bytes(system_invalid)
            (fonts / 'ignored.txt').write_bytes(system_regular)
        if name == 'wav-results-source':
            reference = io.BytesIO()
            with wave.open(reference, 'wb') as writer:
                writer.setnchannels(1)
                writer.setsampwidth(2)
                writer.setframerate(22050)
                writer.writeframes(struct.pack('<5h', -32768, -16384, 0, 16384, 32767))
            (project / 'reference.wav').write_bytes(reference.getvalue())
        for flags in (['--debug'], ['--release'], ['--release', '--opt-level', '3']):
            output = project / ('program' + SUFFIX)
            subprocess.run([DYN, 'build', str(project), *flags, '--quiet', '--no-cache',
                            '--output', str(output)], env=ENV, check=True, timeout=300)
            subprocess.run([str(output)], cwd=project, env=ENV, check=True, timeout=180)
            if name == 'wav-results-source':
                for bits in (8, 16, 24, 32):
                    with wave.open(str(project / f'{bits}.wav'), 'rb') as decoded:
                        assert (decoded.getnchannels(), decoded.getframerate(), decoded.getnframes()) == (2, 48000, 3)
                        maximum = 1 << (bits - 1)
                        values = [min(maximum - 1, max(-maximum, math.floor(x * maximum + 0.5)))
                                  for x in (-1, -.5, 0, .25, .5, 1)]
                        expected = b''.join(bytes([x + 128]) if bits == 8 else x.to_bytes(bits // 8, 'little', signed=True)
                                            for x in values)
                        assert decoded.readframes(3) == expected
        print('PASS native host ' + name + ': debug/O2/O3', flush=True)
print('PASS std expansion native host: crypto, certificates, image/audio/wire formats, TOML, fonts and text layout')
