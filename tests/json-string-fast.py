#!/usr/bin/env python3
"""JSON owned-string fast path: independent expected bytes, errors and rollback."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve()

def literal(data):
    return '[' + ','.join(str(b) for b in data) + ']'


def initializer(data):
    # An empty array needs no initializer: a declaration is already zero.
    return f' = {literal(data)}' if data else ''

valid = [
    (b'""', b''), (b'"plain ASCII"', b'plain ASCII'),
    (b'"' + b'x' * 4096 + b'"', b'x' * 4096),
    (b'"\\\"\\\\\\/\\b\\f\\n\\r\\t"', bytes([34, 92, 47, 8, 12, 10, 13, 9])),
    (b'"\\u0000\\u007f\\u0080\\u07ff\\u0800"', '\0\x7f\x80\u07ff\u0800'.encode()),
    (b'"\\ud83d\\ude00"', '😀'.encode()),
    ('"café ☃ 😀"'.encode(), 'café ☃ 😀'.encode()),
    (b'"ascii\\u00e9 tail"', 'asciié tail'.encode()),
]
# Exercise the scanner threshold and decoder resumption after an ASCII block.
valid += [(b'"' + b'x' * n + b'"', b'x' * n) for n in (14, 15, 16, 17, 31, 32)]
valid += [(b'"' + b'x' * 16 + b'\\u00e9"', b'x' * 16 + 'é'.encode()),
          (b'"' + b'x' * 16 + 'é'.encode() + b'"', b'x' * 16 + 'é'.encode())]
invalid = [b'"unterminated', b'"bad\\q"', b'"bad\\"', b'"\\u12"',
           b'"\\u00xz"', b'"\\ud800"', b'"\\udc00"', b'"\\ud800\\u0041"',
           b'"\xc0\xaf"', b'"\xed\xa0\x80"', b'"\xf4\x90\x80\x80"',
           b'"\xe2\x82"', b'"\x80"', b'"\\\xff"']
invalid += [b'"a' + bytes([c]) + b'b"' for c in range(32)]
invalid += [b'"' + b'a' * 16 + tail for tail in (b'\\q"', b'\xc0\xaf"', b'\x00"', b'')]

checks = []
# Depth rejection and rollback do not depend on the optimized string route.
deep = b'[' * 257 + b'"plain"' + b']' * 257
checks.append(f'''  region {{
    data: [{len(deep)}]u8{initializer(deep)}
    result := parse(data[..])
    require(result.code != 0 && result.code == 1, "depth rollback")
  }}''')
for n, (raw, expected) in enumerate(valid):
    # Both object keys and values must survive mutation of all source bytes.
    doc = b'{' + raw + b':' + raw + b'}'
    checks.append(f'''  region {{
    data: [{len(doc)}]u8{initializer(doc)}
    expected: [{len(expected)}]u8{initializer(expected)}
    result := parse(data[..])
    require(result.code == 0, "valid {n}")
    member := result.root.first
    for i in 0..data.len {{ data[i] = 255 }}
    require(member.key == #cast(str, expected[..]) && member.text == #cast(str, expected[..]), "owned key/value {n}")
  }}''')
for n, raw in enumerate(invalid):
    checks.append(f'''  region {{
    data: [{len(raw)}]u8{initializer(raw)}
    result := parse(data[..])
    require(result.code != 0 && result.offset == 1 && result.code == 1 && json.is_missing(result.root), "invalid {n}")
  }}''')
source = '''use json "core/encoding/json"
fn require(ok: bool, message: str) { if !ok { #panic(message) } }
// code: 0 parsed, 1 Invalid, 2 TooLarge; a failed parse leaves the missing root.
struct Parsed { root: *const json.Value, offset: usize, code: u8 }
fn parse(source: []const u8) Parsed in region {
  root := json.parse_bytes(source) catch err {
    case err {
      .Invalid(at) => { return Parsed{ root: &json.Nil, offset: at, code: 1 } }
      .TooLarge(at) => { return Parsed{ root: &json.Nil, offset: at, code: 2 } }
      .Unsupported(at) => { return Parsed{ root: &json.Nil, offset: at, code: 2 } }
    }
  }
  return Parsed{ root: root }
}
fn main() {
''' + '\n'.join(checks) + '''
  region {
    trailing := parse("\\\"abc\\\" x")
    require(trailing.code != 0 && trailing.offset == 6, "trailing rollback")
  }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-json-string-') as directory:
    work = Path(directory)
    project = work / 'main'
    project.mkdir()
    (project / 'main.dyn').write_text(source)
    capacity = work / 'capacity'
    capacity.mkdir()
    (capacity / 'main.dyn').write_text('use json "core/encoding/json"\nfn main() {\n  backing: [16]u8\n  region backing[..] {\n    _ = json.parse("\\"plain\\"") catch err {\n      if err == .TooLarge(_) { return }\n      #panic("expected TooLarge")\n    }\n    #panic("expected failure")\n  }\n}\n')
    for mode in ('--debug', '--release'):
        output = work / 'out'
        subprocess.run([str(DYN), 'build', str(project), '--no-cache', '--quiet', '--output', str(output), mode], cwd=ROOT, check=True, timeout=120)
        subprocess.run([str(output)], check=True, timeout=30)
        subprocess.run([str(DYN), 'build', str(capacity), '--no-cache', '--quiet', '--output', str(output), mode], cwd=ROOT, check=True, timeout=120)
        result = subprocess.run([str(output)], capture_output=True, timeout=30)
        assert result.returncode == 0, (mode, 'fixed region must fail TooLarge cleanly', result.stderr)
print(f'PASS JSON owned keys/strings, UTF-8, escapes, surrogates, controls, error offsets and rollback: {len(valid)} valid/{len(invalid)} invalid (debug/release)')
