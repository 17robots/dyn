#!/usr/bin/env python3
"""Arena formatting, string lists and reset, debug/release."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use strings "core/strings"
use "core/mem"
use "core/bytes"

struct Holder {
  mem: region,
}

fn main() {
  h: Holder
  in h.mem {
    greeting := strings.format("{} + {} = {}", 2, 3, 5)
    if greeting != "2 + 3 = 5" { #panic("format") }
    braces := strings.format("{{{}}}", "x")
    if braces != "{x}" { #panic("braces") }

    list: [..]str
    #push(&list, "a")
    #push(&list, strings.format("b{}", 2))
    #push(&list, "")
    if strings.join(list[..], ", ") != "a, b2, " { #panic("join") }
    empty: [..]str
    if strings.join(empty[..], ",") != "" { #panic("empty join") }

    parts := strings.split("x,,y,", ",")
    if parts.len != 4 || parts[2] != "y" || parts[3].len != 0 { #panic("split") }
    if strings.join(parts, "-") != "x--y-" { #panic("join parts") }
    copied := mem.clone("copy")
    if copied != "copy" { #panic("clone") }
  }
  #clear(&h.mem)
  in h.mem {
    after := strings.format("{}", "reused")
    if after != "reused" { #panic("reset") }
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-arena-strings-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(SOURCE)
    # Misuse and exhaustion panic instead of returning a result.
    # dyn vet reports a literal template that does not match its arguments.
    mismatch = project / 'template'
    mismatch.mkdir()
    (mismatch / 'main.dyn').write_text('use strings "core/strings"\nuse "core/bytes"\n\nfn main() {\n'
                                       '  region { _ = strings.format("{} {}", 1) }\n}\n')
    checked = subprocess.run([DYN, 'vet', str(mismatch)], cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert checked.returncode != 0 and 'format template has 2 holes but the call passes 1 value' in checked.stderr, checked.stderr
    for name, body in (('separator', 'strings.split("a,b", "")'),
                       ('exhausted', 'strings.format("{}", "too long for eight")')):
        panic = project / name
        panic.mkdir()
        (panic / 'main.dyn').write_text('use strings "core/strings"\nuse "core/bytes"\n\nfn main() {\n'
                                        '  storage: [8]u8\n  region storage[..] {\n'
                                        f'    _ = {body}\n  }}\n}}\n')
        subprocess.run([DYN, 'build', str(panic), '--no-cache', '--quiet', '--output', str(panic / 'out')],
                       cwd=ROOT, check=True, timeout=120)
        result = subprocess.run([str(panic / 'out')], capture_output=True, timeout=10)
        assert result.returncode != 0, name
    for release in (False, True):
        output = project / ('release' if release else 'debug')
        subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet',
                        '--output', str(output), *(['--release'] if release else [])],
                       cwd=ROOT, check=True, timeout=120)
        subprocess.run([str(output)], check=True, timeout=10)
print('PASS arena formatting, string lists and reset (debug/release)')
