#!/usr/bin/env python3
"""core/image/png encoder: every level and the small-arena fallback write PNGs
that an independent decoder (zlib and the RFC 2083 filters, here) reads back
to the same pixels, with valid chunk CRCs and zlib headers; compressed levels
are smaller than the raw rows, and level 0 stores them."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def read_png(data):
    assert data[:8] == b'\x89PNG\r\n\x1a\n'
    at, chunks = 8, []
    while at < len(data):
        length, kind = struct.unpack('>I4s', data[at:at + 8])
        body = data[at + 8:at + 8 + length]
        (crc,) = struct.unpack('>I', data[at + 8 + length:at + 12 + length])
        assert crc == zlib.crc32(kind + body), kind
        chunks.append((kind, body))
        at += 12 + length
    assert [kind for kind, _ in chunks] == [b'IHDR', b'IDAT', b'IEND'], chunks
    width, height, depth, color, compression, filtering, interlace = struct.unpack('>IIBBBBB', chunks[0][1])
    assert (depth, compression, filtering, interlace) == (8, 0, 0, 0)
    channels = {0: 1, 4: 2, 2: 3, 6: 4}[color]
    idat = chunks[1][1]
    assert (idat[0] * 256 + idat[1]) % 31 == 0 and idat[0] == 0x78
    rows = zlib.decompress(idat)
    stride = width * channels
    assert len(rows) == (stride + 1) * height
    pixels, previous, filters = bytearray(), bytearray(stride), []
    for y in range(height):
        kind = rows[y * (stride + 1)]
        filters.append(kind)
        line = bytearray(rows[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            left = line[x - channels] if x >= channels else 0
            up = previous[x]
            corner = previous[x - channels] if x >= channels else 0
            predictor = [0, left, up, (left + up) // 2, paeth(left, up, corner)][kind]
            line[x] = (line[x] + predictor) & 255
        pixels += line
        previous = line
    return width, height, channels, bytes(pixels), idat, filters


def expected_pixels(name):
    if name == 'gradient':
        return 97, 61, 4, bytes(v for y in range(61) for x in range(97)
                                 for v in ((x * 2) & 255, (y * 4) & 255, (x + y) & 255, (255 - x) & 255))
    if name == 'gray':
        return 300, 2, 1, bytes((i // 7) & 255 for i in range(600))
    if name == 'pixel':
        return 1, 1, 2, bytes([200, 40])
    return None


with tempfile.TemporaryDirectory(prefix='dyn-png-encode-') as temporary:
    work = Path(temporary)
    for mode in ('--debug', '--release'):
        program = work / 'png-encode'
        subprocess.run([DYN, 'build', str(ROOT / 'tests/png-encode'), mode, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=180)
        output = work / mode.strip('-')
        output.mkdir()
        result = subprocess.run([str(program), str(output)], capture_output=True, timeout=120)
        assert result.returncode == 0 and result.stdout == b'png encode ok\n', result
        noise = None
        for name in ('gradient', 'noise', 'gray', 'pixel'):
            decoded = {}
            for variant in ('0', '1', '6', '9', 'default', 'small'):
                path = output / f'{name}-{variant}.png'
                if not path.exists():
                    assert variant == 'small' and name in ('gradient', 'noise'), path
                    continue
                decoded[variant] = read_png(path.read_bytes())
            pixels = {value[3] for value in decoded.values()}
            assert len(pixels) == 1, name
            expected = expected_pixels(name)
            if expected is not None:
                assert decoded['6'][:4] == expected, name
            raw = len(decoded['0'][3]) + decoded['0'][1]
            # Level 0 stores unfiltered rows; small fixed-buffer region still compresses via png's scratch region.
            width, height, channels, _, idat, filters = decoded['0']
            assert set(filters) == {0} and idat[2] & 6 == 0 and len(idat) > raw, (name, '0')
            if 'small' in decoded:
                assert decoded['small'][4] == decoded['6'][4], (name, 'small')
            assert decoded['default'][4] == decoded['6'][4], name
            if name in ('gradient', 'gray'):
                for level in ('1', '6', '9'):
                    assert len(decoded[level][4]) < raw // 4, (name, level, len(decoded[level][4]), raw)
                assert set(decoded['6'][5]) - {0}, name
print('PASS png encode: levels 0-9, filters, small-arena fallback, independent decoder (debug/release)')
