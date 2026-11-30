#!/usr/bin/env python3
"""Rule 4: producers take the arena first, retry blocks of unknown size, and push nothing on failure."""
import gzip
import os
from pathlib import Path
import subprocess
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
PAYLOAD = bytes((i * 7 + i // 13) % 251 for i in range(20000))
RAW = zlib.compressobj(9, zlib.DEFLATED, -15)
DEFLATED = RAW.compress(PAYLOAD) + RAW.flush()
GZIPPED = gzip.compress(PAYLOAD, mtime=0)


def literal(data):
    return '"' + ''.join('\\x%02x' % b for b in data) + '"'


SOURCE = f'''use mem "heap/mem"
use strings "heap/strings"
use "core/bytes"
use fmt "heap/fmt"
use base64 "heap/encoding/base64"
use json "heap/encoding/json"
use deflate "heap/compress/deflate"
use gzip "heap/compress/gzip"
use path "heap/path"
fn check(ok: bool, message: []const u8) {{
  if !ok {{
    #panic(message)
  }}
}}
fn decode_fails(arena: *mem.Arena, text: []const u8) bool {{
  _ = base64.decode(arena, text) catch {{ return true }}
  return false
}}
fn inflate_fails(arena: *mem.Arena, data: []const u8) bool {{
  _ = deflate.decompress(arena, data) catch {{ return true }}
  return false
}}
fn main() {{
  arena := mem.arena_alloc(0)
  check(bytes.equal(strings.join(arena, strings.split(arena, "a,b,c", ","), "+"), "a+b+c"), "join split")
  check(bytes.equal(strings.replace(arena, "a-b-c", "-", "::"), "a::b::c"), "replace")
  check(bytes.equal(fmt.format_i64(arena, -42), "-42") && bytes.equal(fmt.format_u64_base(arena, 255, 16, false), "ff"), "fmt")
  digits: [3 + mem.ArenaBufferOverhead]u8
  fixed := mem.arena_from_buffer(digits[..])
  check(bytes.equal(fmt.format_u64(fixed, 123), "123") && mem.arena_used(fixed) == 3, "fixed storage")
  encoded := base64.encode(arena, "hello")
  check(bytes.equal(encoded, "aGVsbG8="), "base64 encode")
  before := mem.arena_used(arena)
  check(decode_fails(arena, "a!==") && mem.arena_used(arena) == before, "failed decode pushes nothing")
  decoded := base64.decode(arena, encoded) catch {{ #panic("base64 decode") }}
  check(bytes.equal(decoded, "hello"), "base64 decode")
  doc := json.push_object(arena)
  _ = json.add_member(doc, "name", json.push_string(arena, "boss"))
  check(bytes.equal(json.encode(arena, doc), "{{\\"name\\":\\"boss\\"}}"), "json encode")
  mark := mem.arena_used(arena)
  big := deflate.decompress(arena, {literal(DEFLATED)}) catch {{ #panic("inflate") }}
  check(big.value.len == {len(PAYLOAD)} && big.value[{len(PAYLOAD) - 1}] == {PAYLOAD[-1]}, "inflate grows")
  check(mem.arena_used(arena) == mark + {len(PAYLOAD)}, "retries leave only the output")
  member := gzip.decompress(arena, {literal(GZIPPED)}) catch {{ #panic("gunzip") }}
  check(member.value.len == {len(PAYLOAD)} && member.consumed == {len(GZIPPED)}, "gunzip")
  check(inflate_fails(arena, "\\xff\\xff"), "corrupt inflate")
  joined := path.join(arena, "a/b", "c")
  check(bytes.equal(joined, "a/b/c"), "path join")
}}
'''
with tempfile.TemporaryDirectory(prefix='dyn-arena-producers-') as temporary:
    project = Path(temporary)
    source = project / 'main.dyn'
    output = project / ('program.exe' if os.name == 'nt' else 'program')
    source.write_text(SOURCE)
    for release in (False, True):
        subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output),
                        *(['--release'] if release else [])], check=True, timeout=120)
        subprocess.run([str(output)], check=True, timeout=20)
    source.write_text('use mem "heap/mem"\nuse json "heap/encoding/json"\nfn main() {\n  storage: [8 + mem.ArenaBufferOverhead]u8\n  arena := mem.arena_from_buffer(storage[..])\n  _ = json.write_string(arena, "a long string that cannot fit")\n}\n')
    subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output)], check=True, timeout=120)
    result = subprocess.run([str(output)], capture_output=True, text=True, timeout=10)
    assert result.returncode != 0 and 'arena exhausted' in result.stderr, result.stderr
print('PASS arena producers: one arena-first form, trial growth with rewinds, fixed storage, nothing pushed on failure (debug/release)')
