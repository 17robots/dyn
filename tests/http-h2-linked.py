#!/usr/bin/env python3
"""HTTP/2 and HTTP/3 are opt-in: an HTTP/1.1 evented server that uses
response helpers (arena, worker_index, job) without Config.http2 links none
of HTTP/2, HTTP/3, HPACK or QPACK."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = r'''use "heap/mem"
use "std/net/socket"
use "heap/io"
use "std/net/http"
use "std/net/http/evented"

struct Site {}
site: Site

fn page(response: *http.Response, request: *const http.Request, state: *Site) !io.IoErr {
  _ = request
  _ = state
  _ = evented.worker_index(response)
  _ = evented.arena(response)
  try http.text(response, 200, "hello\n")
}

fn main() {
  workers: [1]evented.Worker
  config := evented.default_config()
  PROTO
  arena := mem.arena_alloc(evented.storage_size(config, workers.len) + mem.MiB)
  defer mem.arena_release(arena)
  evented.serve(arena, workers[..], socket.ipv4(127, 0, 0, 1, 0), config, page, &site) catch { #panic("serve") }
}
'''
H2_SYMBOLS = ('h2_write_stream', 'h2_output', 'h3_write', 'hpack.encode_field', 'qpack.encode_field')

if shutil.which('nm') is None:
    print('SKIP http2 linking: no nm')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='dyn-http-h2-linked-') as temporary:
    work = Path(temporary)
    sizes = {}
    for name, line in (('plain', ''), ('h2', 'config.http2 = evented.http2()')):
        project = work / name
        project.mkdir()
        (project / 'main.dyn').write_text(SOURCE.replace('PROTO', line))
        binary = work / (name + '.bin')
        subprocess.run([DYN, 'build', str(project), '--release', '--quiet', '--no-cache', '--output', str(binary)], check=True,
                       timeout=300)
        symbols = subprocess.run(['nm', str(binary)], capture_output=True, text=True, check=True).stdout
        linked = [s for s in H2_SYMBOLS if s in symbols]
        if name == 'plain':
            assert not linked, linked
        else:
            assert len(linked) >= 3, linked
        sizes[name] = binary.stat().st_size
    assert sizes['plain'] < sizes['h2'], sizes
print(f"PASS http2 linking: {sizes['h2'] - sizes['plain']} bytes only with evented.http2()")
