#!/usr/bin/env python3
"""Base32 portable parser results and preflight against Python byte oracles."""
import base64
import os
from pathlib import Path
import random
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[1]
DYN=str(Path(os.environ.get('DYN',ROOT/'build/dyn-release')).resolve())
def literal(data): return '"'+''.join('\\x%02x'%b for b in data)+'"'
source='''use parse "core/parse"
use codec "core/encoding/base32"
use "core/slice"
use bytes "core/bytes"
fn good(raw,encoded:[]const u8) {
  backing:[2048]u8
  slice.fill(backing[..],99)
  region backing[..] {
    _= #alloc_many(u8,7)
    decoded:=codec.decode(encoded) catch { #panic("base32 oracle") }
    if !bytes.equal(decoded,raw) { #panic("base32 oracle") }
    if !bytes.equal(codec.encode(raw),encoded) { #panic("base32 encode") }
  }
}
fn bad(encoded:[]const u8,offset:usize) {
  backing:[256]u8
  slice.fill(backing[..],99)
  region backing[..] {
    prefix:=#alloc_many(u8,7)
    prefix[0]=91
    at:usize=0
    _=codec.decode(encoded) catch err {
      case err {
        .Invalid(where) => { at = where }
        _ => { #panic("base32 failure kind") }
      }
      if at!=offset || prefix[0]!=91 { #panic("base32 failure preflight") }
      dst:[16]u8
      slice.fill(dst[..],77)
      _=codec.decode_to(dst[..],encoded) catch {
        for b in dst { if b != 77 { #panic("base32 decode_to clobbered") } }
        return
      }
      #panic("base32 decode_to accepted bad input")
    }
    #panic("base32 accepted bad input")
  }
}
fn main() {
'''
rng=random.Random(32)
for n in range(66):
    raw=rng.randbytes(n)
    source+=f'good({literal(raw)},{literal(base64.b32encode(raw))})\n'
for raw,at in [(b'M',1),(b'MY',2),(b'========',0),(b'M!======',1),(b'MZ======',1),(b'MY=====A',7),(b'MY======MZXW6YTB',2)]:
    source+=f'bad({literal(raw)},{at})\n'
for at in range(8):
    raw=bytearray(b'MZXW6YTB');raw[at]=255
    source+=f'bad({literal(raw)},{at})\n'
source+='}\n'
# Overlapping source and destination in decode_to is a caller bug: panics.
OVERLAP='''use codec "core/encoding/base32"
use "core/slice"
fn main() {
  backing:[16]u8
  _=slice.copy(backing[..],"MZXW6YTB")
  _=codec.decode_to(backing[..],backing[..8]) catch { return }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-base32-results-') as directory:
    work=Path(directory)
    for mode in ('debug','release'):
        (work/'main.dyn').write_text(source)
        subprocess.run([DYN,'build',str(work),'--'+mode,'--quiet','--no-cache','--output',str(work/'test')],check=True,timeout=120)
        subprocess.run([str(work/'test')],check=True,timeout=10)
        (work/'main.dyn').write_text(OVERLAP)
        subprocess.run([DYN,'build',str(work),'--'+mode,'--quiet','--no-cache','--output',str(work/'overlap')],check=True,timeout=120)
        result=subprocess.run([str(work/'overlap')],capture_output=True,timeout=10)
        assert result.returncode!=0 and b'source and destination overlap' in result.stderr, result
        print('PASS base32 results, 66 Python oracles, offsets, rollback, overlap '+mode,flush=True)
