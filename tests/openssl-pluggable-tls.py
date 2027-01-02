#!/usr/bin/env python3
"""End-to-end tests for plugging vendor/openssl/tls (OpenSSL 3) into
std/net/http, std/db/postgres (connect, connect_url_with_tls, Pool), and
std/db/redis (connect_with_tls, connect_url_with_tls), including CA
verification, untrusted-CA rejection, wrong-hostname rejection, and
fail-closed behavior when no TLS dialer is provided."""

import os
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DYN = ROOT / ("build/dyn-release.exe" if os.name == "nt" else "build/dyn-release")
DYN = str(Path(os.environ.get("DYN", DEFAULT_DYN)).resolve())


def pick_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def gen_certs(work: Path):
    (work / "ca.cnf").write_text(
        """
[req]
distinguished_name = dn
[dn]
[v3_ca]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
[v3_leaf]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
subjectAltName = DNS:localhost, IP:127.0.0.1
"""
    )

    def ossl(*args):
        subprocess.run(
            ["openssl", *args],
            cwd=work,
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )

    # Trusted CA + server leaf
    ossl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "ca.key")
    ossl("req", "-x509", "-new", "-key", "ca.key", "-sha256", "-days", "30",
         "-subj", "/CN=DynOpenSSLTestCA", "-config", "ca.cnf", "-extensions", "v3_ca", "-out", "ca.pem")
    ossl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "server.key")
    ossl("req", "-new", "-key", "server.key", "-subj", "/CN=localhost", "-out", "server.csr")
    ossl("x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial",
         "-sha256", "-days", "30", "-extfile", "ca.cnf", "-extensions", "v3_leaf", "-out", "server.pem")

    # Separate untrusted CA for negative verification check
    ossl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "other_ca.key")
    ossl("req", "-x509", "-new", "-key", "other_ca.key", "-sha256", "-days", "30",
         "-subj", "/CN=DynOtherCA", "-config", "ca.cnf", "-extensions", "v3_ca", "-out", "other_ca.pem")


def make_ssl_context(cert_path: Path, key_path: Path, tls12_only: bool = False):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(str(cert_path), str(key_path))
    if tls12_only:
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    else:
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    return ctx


def start_https_server(ctx: ssl.SSLContext, body: bytes):
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(8)
    port = srv.getsockname()[1]
    stop = threading.Event()

    def run():
        srv.settimeout(0.2)
        while not stop.is_set():
            try:
                raw, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                raw.settimeout(5.0)
                with ctx.wrap_socket(raw, server_side=True) as tls:
                    req = b""
                    while b"\r\n\r\n" not in req:
                        chunk = tls.recv(4096)
                        if not chunk:
                            break
                        req += chunk
                    if req:
                        resp = (
                            b"HTTP/1.1 200 OK\r\n"
                            b"Content-Type: text/plain\r\n"
                            b"Content-Length: " + str(len(body)).encode() + b"\r\n"
                            b"Connection: close\r\n\r\n" + body
                        )
                        tls.sendall(resp)
            except Exception:
                try:
                    raw.close()
                except Exception:
                    pass
        srv.close()

    t = threading.Thread(target=run, daemon=True)
    t.start()
    return port, stop, t


def pg_msg(tag: bytes, payload: bytes) -> bytes:
    return tag + struct.pack(">I", len(payload) + 4) + payload


def recv_exact(sock, n: int) -> bytes:
    out = bytearray()
    while len(out) < n:
        chunk = sock.recv(n - len(out))
        if not chunk:
            raise EOFError("short read")
        out.extend(chunk)
    return bytes(out)


def start_pg_ssl_server(ctx: ssl.SSLContext):
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(8)
    port = srv.getsockname()[1]
    stop = threading.Event()

    def handle(raw: socket.socket):
        try:
            raw.settimeout(5.0)
            # Expect PostgreSQL SSLRequest: 8 bytes (len=8, code=80877103)
            hdr = recv_exact(raw, 8)
            length, code = struct.unpack(">II", hdr)
            if length != 8 or code != 80877103:
                raw.sendall(b"N")
                return
            raw.sendall(b"S")
            with ctx.wrap_socket(raw, server_side=True) as tls:
                # StartupMessage: 4-byte len + payload
                slen = struct.unpack(">I", recv_exact(tls, 4))[0]
                _ = recv_exact(tls, slen - 4)
                # AuthenticationOk + ReadyForQuery('I')
                tls.sendall(pg_msg(b"R", struct.pack(">I", 0)) + pg_msg(b"Z", b"I"))
                while True:
                    tag = tls.recv(1)
                    if not tag:
                        break
                    mlen = struct.unpack(">I", recv_exact(tls, 4))[0]
                    body = recv_exact(tls, mlen - 4) if mlen > 4 else b""
                    if tag == b"X":
                        break
                    if tag == b"Q":
                        # RowDescription: 1 column "ans"
                        col = b"ans\x00" + struct.pack(">IhIhih", 0, 0, 23, 4, -1, 0)
                        row_desc = pg_msg(b"T", struct.pack(">H", 1) + col)
                        val = b"42"
                        data_row = pg_msg(b"D", struct.pack(">HI", 1, len(val)) + val)
                        cmd_done = pg_msg(b"C", b"SELECT 1\x00")
                        ready = pg_msg(b"Z", b"I")
                        tls.sendall(row_desc + data_row + cmd_done + ready)
        except Exception:
            try:
                raw.close()
            except Exception:
                pass

    def run():
        srv.settimeout(0.2)
        while not stop.is_set():
            try:
                raw, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=handle, args=(raw,), daemon=True).start()
        srv.close()

    t = threading.Thread(target=run, daemon=True)
    t.start()
    return port, stop, t


def read_resp_array(f):
    line = f.readline()
    if not line or not line.startswith(b"*"):
        return None
    count = int(line[1:].strip())
    items = []
    for _ in range(count):
        hdr = f.readline()
        if not hdr.startswith(b"$"):
            return None
        n = int(hdr[1:].strip())
        data = f.read(n)
        f.read(2)  # CRLF
        items.append(data.decode("utf-8"))
    return items


def start_redis_tls_server(ctx: ssl.SSLContext):
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(8)
    port = srv.getsockname()[1]
    stop = threading.Event()

    def handle(raw: socket.socket):
        try:
            raw.settimeout(5.0)
            with ctx.wrap_socket(raw, server_side=True) as tls:
                rf = tls.makefile("rb")
                authed = False
                selected_db = "0"
                while True:
                    cmd = read_resp_array(rf)
                    if not cmd:
                        break
                    op = cmd[0].upper()
                    if op == "AUTH":
                        if len(cmd) >= 2 and cmd[-1] == "secret":
                            authed = True
                            tls.sendall(b"+OK\r\n")
                        else:
                            tls.sendall(b"-WRONGPASS invalid\r\n")
                    elif op == "SELECT":
                        selected_db = cmd[1]
                        tls.sendall(b"+OK\r\n")
                    elif op == "PING":
                        tls.sendall(b"+PONG\r\n")
                    elif op == "GET":
                        val = f"{cmd[1]}:auth={int(authed)}:db={selected_db}".encode()
                        tls.sendall(f"${len(val)}\r\n".encode() + val + b"\r\n")
                    else:
                        tls.sendall(b"-ERR unknown\r\n")
        except Exception:
            try:
                raw.close()
            except Exception:
                pass

    def run():
        srv.settimeout(0.2)
        while not stop.is_set():
            try:
                raw, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=handle, args=(raw,), daemon=True).start()
        srv.close()

    t = threading.Thread(target=run, daemon=True)
    t.start()
    return port, stop, t


DYN_PROGRAM = r'''use bytes "core/bytes"
use io "core/io"
use mem "core/mem"
use parse "core/parse"
use strings "core/strings"
use console "std/console"
use net "std/net"
use socket "std/net/socket"
use http "std/net/http"
use postgres "std/db/postgres"
use redis "std/db/redis"
use process "std/process"
use openssl "vendor/openssl/tls"
use ocrypto "vendor/openssl/crypto"

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

fn main() {
  prog := process.start()
  region top {
  ca_path := mem.clone(prog.args[1])
  other_ca_path := mem.clone(prog.args[2])
  http_port := mem.clone(prog.args[3])
  http12_port := mem.clone(prog.args[4])
  pg_port := mem.clone(prog.args[5])
  redis_port := mem.clone(prog.args[6])

  ctx := openssl.client_config_with_ca_alloc(ca_path) catch { #panic("ca ctx") }
  defer openssl.config_release(&ctx)
  bad_ctx := openssl.client_config_with_ca_alloc(other_ca_path) catch { #panic("other ca ctx") }
  defer openssl.config_release(&bad_ctx)

  // One canonical std/net/tls.Dialer plugs straight into HTTP, Postgres, and Redis
  // with zero #file(raw) and zero per-client glue callbacks.
  dialer := openssl.dialer(&ctx)
  bad_dialer := openssl.dialer(&bad_ctx)

  // 0. OpenSSL 3 crypto (AEAD AES-256-GCM, ChaCha20-Poly1305, X25519, Ed25519)
  {
    key: [32]u8
    nonce: [12]u8
    for i in 0..32 { key[i] = #cast(u8, i + 1) }
    for i in 0..12 { nonce[i] = #cast(u8, i + 10) }
    plain := "dyn-openssl-cross-platform"
    aad := "hdr"
    ct: [64]u8
    pt: [64]u8
    tag: [16]u8
    for cipher in [ocrypto.CipherAes256Gcm, ocrypto.CipherChacha20Poly1305] {
      cn := ocrypto.aead_seal(cipher, ct[..plain.len], tag[..], plain, aad, key[..], nonce[..]) catch { #panic("aead seal") }
      check(cn == plain.len, "aead seal len")
      pn := ocrypto.aead_open(cipher, pt[..plain.len], ct[..cn], tag[..], aad, key[..], nonce[..]) catch { #panic("aead open") }
      check(pn == plain.len && bytes.equal(pt[..pn], plain), "aead open roundtrip")
    }
    sk1: [32]u8
    sk2: [32]u8
    for i in 0..32 {
      sk1[i] = #cast(u8, i * 3 + 5)
      sk2[i] = #cast(u8, i * 7 + 11)
    }
    pk1: [32]u8
    pk2: [32]u8
    sh1: [32]u8
    sh2: [32]u8
    _ = ocrypto.x25519_public(pk1[..], sk1[..]) catch { #panic("x25519 pub1") }
    _ = ocrypto.x25519_public(pk2[..], sk2[..]) catch { #panic("x25519 pub2") }
    _ = ocrypto.x25519_shared(sh1[..], sk1[..], pk2[..]) catch { #panic("x25519 sh1") }
    _ = ocrypto.x25519_shared(sh2[..], sk2[..], pk1[..]) catch { #panic("x25519 sh2") }
    check(bytes.equal(sh1[..], sh2[..]), "x25519 shared secret")
    ed_pub: [32]u8
    ed_sig: [64]u8
    _ = ocrypto.ed25519_public(ed_pub[..], sk1[..]) catch { #panic("ed25519 pub") }
    _ = ocrypto.ed25519_sign(ed_sig[..], plain, sk1[..]) catch { #panic("ed25519 sign") }
    check(ocrypto.ed25519_verify(ed_sig[..], plain, ed_pub[..]), "ed25519 verify")
  }

  // 1. HTTP ClientPool with OpenSSL 3 (TLS 1.3 and TLS 1.2) + untrusted CA rejection
  region {
    pool := http.ClientPool{}
    http.pool_set_tls_dialer(&pool, dialer)
    defer http.pool_close(&pool)
    url1 := strings.format("https://127.0.0.1:{}/hello", http_port)
    resp1 := http.client_fetch_with(&pool, url1, http.FetchOptions{}) catch { #panic("http tls13 get failed") }
    check(resp1.status == 200 && bytes.equal(resp1.body, "openssl-http-ok"), "http tls13 body")

    // OpenSSL also handles TLS 1.2-only servers seamlessly
    url12 := strings.format("https://127.0.0.1:{}/legacy", http12_port)
    resp12 := http.client_fetch_with(&pool, url12, http.FetchOptions{}) catch { #panic("http tls12 get failed") }
    check(resp12.status == 200 && bytes.equal(resp12.body, "openssl-tls12-ok"), "http tls12 body")

    // Untrusted CA must fail closed with PermissionDenied
    bad_pool := http.ClientPool{}
    http.pool_set_tls_dialer(&bad_pool, bad_dialer)
    defer http.pool_close(&bad_pool)
    rejected := false
    _ = http.client_fetch_with(&bad_pool, url1, http.FetchOptions{}) catch err {
      check(err == .PermissionDenied, "expected PermissionDenied on untrusted CA")
      rejected = true
    }
    check(rejected, "untrusted CA should have been rejected")
  }

  // 2. Postgres connect + connect_url_with_dialer + Pool with OpenSSL 3 + fail-closed checks
  region {
    pg_addr := strings.format("127.0.0.1:{}", pg_port)
    // Fail-closed when require_tls=true and no tls_dial
    fail_closed := false
    _ = postgres.connect(postgres.ConnectConfig{
      address: pg_addr,
      user: "dyn",
      database: "testdb",
      require_tls: true,
    }) catch err {
      check(err == .Unsupported, "pg require_tls without dialer must fail Unsupported")
      fail_closed = true
    }
    check(fail_closed, "pg fail_closed")

    // Direct connect with OpenSSL 3 + SNI override "localhost"
    pg_cfg := postgres.ConnectConfig{
      address: pg_addr,
      user: "dyn",
      database: "testdb",
      require_tls: true,
      tls_hostname: "localhost",
    }
    postgres.config_set_tls_dialer(&pg_cfg, dialer)
    c := postgres.connect(pg_cfg) catch { #panic("pg openssl connect failed") }
    defer postgres.close(c)
    res := postgres.query(&c.pg, "SELECT 42") catch { #panic("pg query failed") }
    check(!res.has_error && res.rows.len == 1 && res.rows[0].fields[0].value == "42", "pg query result")

    // Wrong hostname must fail verification
    wrong_host_rejected := false
    bad_host_cfg := postgres.ConnectConfig{
      address: pg_addr,
      user: "dyn",
      database: "testdb",
      require_tls: true,
      tls_hostname: "wrong.example.test",
    }
    postgres.config_set_tls_dialer(&bad_host_cfg, dialer)
    _ = postgres.connect(bad_host_cfg) catch err {
      check(err == .PermissionDenied, "pg wrong hostname expected PermissionDenied")
      wrong_host_rejected = true
    }
    check(wrong_host_rejected, "pg wrong hostname rejected")

    // connect_url_with_dialer with sslmode=verify-full
    pg_url := strings.format("postgres://dyn@127.0.0.1:{}/testdb?sslmode=verify-full", pg_port)
    c_url := postgres.connect_url_with_dialer(pg_url, dialer) catch { #panic("pg url openssl failed") }
    defer postgres.close(c_url)
    res_url := postgres.query(&c_url.pg, "SELECT 42") catch { #panic("pg url query failed") }
    check(res_url.rows.len == 1 && res_url.rows[0].fields[0].value == "42", "pg url result")

    // Pool with OpenSSL 3
    pnum := parse.value<u16>(pg_port) catch { #panic("pg port") }
    pool_cfg := postgres.PoolConfig{
      addr: socket.ipv4(127, 0, 0, 1, pnum),
      user: "dyn",
      database: "testdb",
      tls_hostname: "localhost",
    }
    postgres.pool_set_tls_dialer(&pool_cfg, dialer)
    pg_pool := postgres.pool_open(pool_cfg)
    defer postgres.pool_close(&pg_pool)
    slot := postgres.pool_acquire(&pg_pool) catch { #panic("pg pool acquire failed") }
    res_pool := postgres.query(&slot.pg, "SELECT 42") catch { #panic("pg pool query failed") }
    check(res_pool.rows.len == 1 && res_pool.rows[0].fields[0].value == "42", "pg pool result")
    postgres.pool_release(slot)
  }

  // 3. Redis connect_with_dialer + connect_url_with_dialer (rediss://) + fail-closed
  region {
    r_addr := strings.format("127.0.0.1:{}", redis_port)
    r_url := strings.format("rediss://:secret@127.0.0.1:{}/2", redis_port)

    // Fail-closed on rediss:// without dialer
    r_fail_closed := false
    _ = redis.connect_url(r_url) catch err {
      check(err == .Unsupported, "rediss without dialer must fail Unsupported")
      r_fail_closed = true
    }
    check(r_fail_closed, "redis fail_closed")

    // connect_with_dialer + PING
    rc := redis.connect_with_dialer(r_addr, "localhost", dialer) catch { #panic("redis openssl connect failed") }
    defer redis.close(rc)
    pong := redis.ping(&rc.redis) catch { #panic("redis ping failed") }
    check(pong, "redis ping result")

    // connect_url_with_dialer with rediss:// + AUTH + SELECT 2 + GET
    rc_url := redis.connect_url_with_dialer(r_url, dialer) catch { #panic("redis url openssl failed") }
    defer redis.close(rc_url)
    got := redis.get(&rc_url.redis, "k") catch { #panic("redis get failed") }
    check(got.kind == .BulkString && got.text == "k:auth=1:db=2", "redis url auth+db result")

    // Untrusted CA must fail verification
    r_bad := false
    _ = redis.connect_with_dialer(r_addr, "localhost", bad_dialer) catch err {
      check(err == .PermissionDenied, "redis untrusted CA expected PermissionDenied")
      r_bad = true
    }
    check(r_bad, "redis untrusted CA rejected")
  }

  console.println("OPENSSL_PLUGGABLE_TLS_OK")
  }
}
'''


def main():
    require_openssl = "--require-openssl" in sys.argv[1:]
    if not shutil.which("openssl"):
        if require_openssl:
            raise SystemExit("FAIL openssl-pluggable-tls: openssl CLI required but not installed")
        print("SKIP openssl-pluggable-tls: openssl CLI not installed")
        return
    with tempfile.TemporaryDirectory(prefix="dyn-openssl-pluggable-") as td:
        work = Path(td)
        gen_certs(work)
        ctx = make_ssl_context(work / "server.pem", work / "server.key", tls12_only=False)
        ctx12 = make_ssl_context(work / "server.pem", work / "server.key", tls12_only=True)

        http_port, stop_http, t_http = start_https_server(ctx, b"openssl-http-ok")
        http12_port, stop_http12, t_http12 = start_https_server(ctx12, b"openssl-tls12-ok")
        pg_port, stop_pg, t_pg = start_pg_ssl_server(ctx)
        redis_port, stop_redis, t_redis = start_redis_tls_server(ctx)

        try:
            proj = work / "app"
            proj.mkdir()
            (proj / "main.dyn").write_text(DYN_PROGRAM)
            for mode in ("debug", "release"):
                suffix = ".exe" if os.name == "nt" else ""
                binary = work / f"app-{mode}{suffix}"
                cmd = [DYN, "build", str(proj), "--no-cache", "--quiet", "--output", str(binary)]
                if mode == "release":
                    cmd.append("--release")
                built = subprocess.run(cmd, env={**os.environ, "DYN_SDK": str(ROOT)},
                                       capture_output=True, text=True, timeout=120)
                assert built.returncode == 0, f"build ({mode}) failed:\n{built.stdout}\n{built.stderr}"
                res = subprocess.run(
                    [str(binary), str(work / "ca.pem"), str(work / "other_ca.pem"),
                     str(http_port), str(http12_port), str(pg_port), str(redis_port)],
                    capture_output=True, text=True, timeout=30,
                )
                assert res.returncode == 0, f"run ({mode}) failed:\n{res.stdout}\n{res.stderr}"
                assert "OPENSSL_PLUGGABLE_TLS_OK" in res.stdout, res.stdout
        finally:
            stop_http.set()
            stop_http12.set()
            stop_pg.set()
            stop_redis.set()
            for t in (t_http, t_http12, t_pg, t_redis):
                t.join(timeout=2)

    print("PASS openssl-pluggable-tls: OpenSSL 3 crypto + client transport verified across HTTP (TLS 1.3/1.2), Postgres (connect/URL/Pool), and Redis (connect/rediss://) in debug + release")


if __name__ == "__main__":
    main()
