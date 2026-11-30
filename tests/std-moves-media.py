#!/usr/bin/env python3
"""The media group's std moves (preview 48) end to end: what `check` says
about the old names and what `dyn fix` makes of them.

Rows: std/image/color, std/font/ui and std/ui/text moved (removed_modules.inc);
png.Image moved to image.Image with qoi.Image's hint (moved_apis); the
deflate chunk encoders and hash.checksum32 removed (removed_apis)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))


def run(*arguments):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=120, env=ENV)


def project(root, name, text):
    directory = Path(root) / name
    directory.mkdir()
    (directory / 'main.dyn').write_text(text)
    return directory


with tempfile.TemporaryDirectory(prefix='dyn-moves-media-') as temporary:
    # Merged modules: the use is rewritten, keeping the old name as an alias.
    source = ('use "std/image/color"\nuse font_ui "std/font/ui"\nuse "std/ui/text"\nuse "heap/font"\n\n'
              'fn main() {\n  _ = color.luminance(color.rgba(1, 2, 3, 4))\n'
              '  atlas: font.Atlas\n  _ = font_ui.atlas_renderer(&atlas)\n  _ = text.label\n}\n')
    merged = project(temporary, 'merged', source)
    checked = run('check', str(merged))
    assert checked.returncode == 1, checked.stderr
    assert ("module 'std/image/color' moved to 'core/image'; write use color \"core/image\" to keep the name "
            "'color'; its members keep their names") in checked.stderr, checked.stderr
    assert "module 'std/font/ui' moved to 'heap/ui/font'; its members keep their names" in checked.stderr
    assert "module 'std/ui/text' moved to 'heap/ui/font'" in checked.stderr, checked.stderr
    fixed = run('fix', str(merged))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (merged / 'main.dyn').read_text() == source.replace(
        'use "std/image/color"', 'use color "core/image"').replace(
        'use font_ui "std/font/ui"', 'use font_ui "heap/ui/font"').replace(
        'use "std/ui/text"', 'use text "heap/ui/font"'), (merged / 'main.dyn').read_text()
    assert run('check', str(merged)).returncode == 0

    # The codecs' Image is core/image's: the reference and the use are fixed.
    source = ('use png "heap/image/png"\nuse qoi "heap/image/qoi"\n\n'
              'fn main() {\n  a: png.Image\n  b: qoi.Image\n  _ = a\n  _ = b\n}\n')
    codecs = project(temporary, 'codecs', source)
    checked = run('check', str(codecs))
    assert "'png.Image' moved to core/image: write image.Image\n" in checked.stderr, checked.stderr
    assert ("'qoi.Image' moved to core/image: write image.Image; decode reports 4 channels and no srgb; "
            "qoi.inspect(source) reads the header's channels and srgb") in checked.stderr, checked.stderr
    fixed = run('fix', str(codecs))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (codecs / 'main.dyn').read_text() == source.replace(
        'use qoi "heap/image/qoi"\n', 'use qoi "heap/image/qoi"\nuse "core/image"\n').replace(
        'png.Image', 'image.Image').replace('qoi.Image', 'image.Image'), (codecs / 'main.dyn').read_text()
    assert run('check', str(codecs)).returncode == 0

    # Removed members name their replacement and are left for a hand edit.
    source = ('use "heap/compress/deflate"\nuse "core/hash"\n\nfn main() {\n  out: [64]u8\n  table: [16]usize\n'
              '  _ = deflate.deflate_fixed_chunk(out[..], "x", true, table[..])\n  _ = hash.checksum32("x")\n}\n')
    removed = project(temporary, 'removed', source)
    fixed = run('fix', str(removed))
    assert fixed.returncode == 1, (fixed.stdout, fixed.stderr)
    assert ("'deflate.deflate_fixed_chunk' was removed: use deflate.compress_to(destination, source, level, "
            "encoder), which picks stored, fixed or dynamic Huffman per block") in fixed.stderr, fixed.stderr
    assert "'hash.checksum32' was removed: add the bytes in a loop" in fixed.stderr, fixed.stderr
    assert (removed / 'main.dyn').read_text() == source
print('PASS media std moves: merged modules, codec Image, removed chunk encoders and checksum32')
