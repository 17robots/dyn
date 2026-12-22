#!/usr/bin/env python3
"""OS handles (fs.File, net.Listener) are nocopy and rejected at compile time;
for user-defined copyable structs, dyn vet warns when a copy and the original
are both passed by mutable pointer to the same function."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

COPYABLE_SOURCE = '''struct Pool { size: i32 }
struct Handle { fd: i32 }

fn release(pool: *Pool) {
  pool.size = 0
}

fn close_handle(h: *Handle) {
  h.fd = -1
}

fn grow(pool: *Pool) {
  pool.size += 1
}

fn main() {
  first := Pool{}
  second := first
  release(&first)
  release(&second)
  h := Handle{ fd: 3 }
  dup := h
  close_handle(&h)
  close_handle(&dup)
  alone := Pool{}
  spare := alone
  grow(&alone)
  _ = spare
}
'''

NOCOPY_SOURCE = '''use "std/fs"
use "std/net"

fn main() {
  opened := fs.open("main.dyn") catch { return }
  copy := opened
  fs.close(&opened)
  fs.close(&copy)
  listener := net.Listener{}
  other := listener
  net.listener_close(&other)
  net.listener_close(&listener)
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-vet-copied-') as temporary:
    project = Path(temporary) / 'copyable'
    project.mkdir()
    (project / 'main.dyn').write_text(COPYABLE_SOURCE)
    vetted = subprocess.run([DYN, 'vet', str(project)], capture_output=True, text=True, timeout=60)
    warnings = [line for line in vetted.stderr.splitlines() if 'is a copy of' in line]
    assert vetted.returncode == 1 and len(warnings) == 2, vetted.stderr
    assert "'second' is a copy of 'first', and both are passed to release" in warnings[0], warnings
    assert "'dup' is a copy of 'h', and both are passed to close_handle" in warnings[1], warnings
    checked = subprocess.run([DYN, 'check', str(project)], capture_output=True, text=True, timeout=60)
    assert checked.returncode == 0, checked.stderr

    nc = Path(temporary) / 'nocopy'
    nc.mkdir()
    (nc / 'main.dyn').write_text(NOCOPY_SOURCE)
    r = subprocess.run([DYN, 'check', str(nc)], capture_output=True, text=True, timeout=60)
    assert r.returncode != 0 and 'cannot copy nocopy type' in r.stderr, r.stderr

print('PASS vet copied handles & nocopy OS handles')
