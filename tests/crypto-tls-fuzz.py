#!/usr/bin/env python3
"""Fuzz core/crypto (DER, X.509, RSA, P-256, Ed25519, AEAD), heap/crypto/pem,
and std/net/tls13 (client/server handshake & PEM roots) via `dyn fuzz`."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get("DYN", ROOT / "build/dyn-release")).resolve()
ENV = {**os.environ, "DYN_SDK": str(ROOT)}
ITERATIONS = os.environ.get("DYN_CRYPTO_FUZZ_ITERS", "2000")

FUZZ_SOURCE = r'''
use "core/io"
use "core/crypto/der"
use "core/crypto/x509"
use "core/crypto/rsa"
use "core/crypto/p256"
use "core/crypto/ed25519"
use "core/crypto/aesgcm"
use "core/crypto/chacha20poly1305"
use "heap/mem"
use "heap/crypto/pem"
use "std/net/tls13"

struct SliceReader {
  data: []const u8,
  pos: usize,
}

fn slice_read(ctx: rawptr, dst: []u8) usize!io.IoErr {
  r := #cast(*SliceReader, ctx)
  if r.pos >= r.data.len { return 0 }
  avail := r.data.len - r.pos
  n := avail
  if dst.len < n { n = dst.len }
  for i in 0..n {
    dst[i] = r.data[r.pos + i]
  }
  r.pos += n
  return n
}

fn sink_write(_ctx: rawptr, src: []const u8) usize!io.IoErr {
  return src.len
}

pub fn fuzz_der_and_x509(data: []const u8) {
  c := der.cursor(data)
  steps: usize = 0
  for !der.finished(&c) && steps < 32 {
    elem := der.next(&c) catch { break }
    sub := der.enter(elem)
    _ = der.next(&sub) catch { break }
    steps += 1
  }
  c1 := x509.parse(data) catch { return }
  _ = c1
  _ = x509.inspect(data) catch { return }
  _ = rsa.parse_pkcs1(data) catch { return }
  _ = rsa.parse_spki(data) catch { return }
}

pub fn fuzz_x509_inspect(data: []const u8) {
  _ = x509.inspect(data) catch { return }
}

pub fn fuzz_rsa_keys(data: []const u8) {
  _ = rsa.parse_pkcs1(data) catch { return }
  _ = rsa.parse_spki(data) catch { return }
}

pub fn fuzz_pem_and_roots(data: []const u8) {
  arena := mem.arena_alloc(32768)
  defer mem.arena_release(arena)
  b := pem.decode(arena, data) catch {
    mem.arena_reset(arena)
    _ = tls13.load_pem_roots(arena, data) catch { return }
    return
  }
  _ = b
  mem.arena_reset(arena)
  _ = tls13.load_pem_roots(arena, data) catch { return }
}

pub fn fuzz_signatures_and_aead(data: []const u8) {
  _ = p256.valid_public_key(data)
  _ = ed25519.valid_public_key(data)
  if data.len >= 32 {
    key := data[0..32]
    _ = ed25519.verify(data, data, key)
    _ = p256.verify_hash(data, key, data)
  }
  if data.len >= 44 {
    key := data[0..16]
    nonce := data[16..28]
    tag := data[28..44]
    ct := data[44..]
    out: [256]u8
    n := ct.len
    if n > 256 { n = 256 }
    aesgcm.open(out[0..n], ct[0..n], tag, data[0..8], key, nonce) catch {}
    if data.len >= 60 {
      key32 := data[0..32]
      nonce12 := data[32..44]
      tag16 := data[44..60]
      ct2 := data[60..]
      m := ct2.len
      if m > 256 { m = 256 }
      chacha20poly1305.open(out[0..m], ct2[0..m], tag16, data[0..8], key32, nonce12) catch {}
    }
  }
}

pub fn fuzz_tls13_client(data: []const u8) {
  arena := mem.arena_alloc(131072)
  defer mem.arena_release(arena)
  src := SliceReader{ data: data, pos: 0 }
  r := io.Reader{ data: #cast(rawptr, &src), read: slice_read }
  w := io.Writer{ data: nil, write: sink_write }
  ccfg := tls13.ClientConfig{ hostname: "example.com" }
  _ = tls13.client_handshake(arena, r, w, ccfg) catch { return }
}

pub fn fuzz_tls13_server(data: []const u8) {
  arena := mem.arena_alloc(131072)
  defer mem.arena_release(arena)
  src := SliceReader{ data: data, pos: 0 }
  r := io.Reader{ data: #cast(rawptr, &src), read: slice_read }
  w := io.Writer{ data: nil, write: sink_write }
  scfg := tls13.ServerConfig{}
  _ = tls13.server_handshake(arena, r, w, scfg) catch { return }
}
'''


def run(*args):
    p = subprocess.run(args, env=ENV, capture_output=True, text=True, timeout=300)
    if p.returncode != 0:
        raise AssertionError(f"failed ({p.returncode}): {args}\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}")
    return p


def main():
    with tempfile.TemporaryDirectory(prefix="dyn-crypto-tls-fuzz-") as td:
        proj = Path(td)
        (proj / "fuzz_test.dyn").write_text(FUZZ_SOURCE)
        run(str(DYN), "fuzz", str(proj), "--iterations", ITERATIONS, "--no-cache")
        run(str(DYN), "fuzz", str(proj), "--release", "--check-lifetimes", "--iterations", ITERATIONS, "--no-cache")
    print(f"PASS crypto/TLS fuzz ({ITERATIONS} iterations per target, debug + release --check-lifetimes)")


if __name__ == "__main__":
    main()
