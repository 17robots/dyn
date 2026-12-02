#!/usr/bin/env python3
"""Production hardening tests for pure-Dyn RSA, TLS 1.3 (live OpenSSL 3 interop
with 3-cert RSA/ECDSA chains, SAN/wildcard/IP matching, OS roots), Postgres
(SSLRequest->TLS13, full SCRAM-SHA-256 auth, binary decoding, connection pool),
and Redis (TLS 1.3 + command pipelining)."""

import base64
import hashlib
import hmac
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get("DYN", ROOT / "build/dyn-release")).resolve())


def pick_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def test_tls13_openssl_interop():
    if not shutil.which("openssl"):
        print("  [1/2] SKIP openssl not installed")
        return
    print("  [1/2] Pure-Dyn RSA & TLS 1.3 live interop with OpenSSL 3 s_server...")
    with tempfile.TemporaryDirectory(prefix="dyn-tls13-openssl-") as td:
        w = Path(td)
        (w / "ca.cnf").write_text(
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
subjectAltName = DNS:localhost, DNS:*.example.test, IP:127.0.0.1
"""
        )

        def ossl(*args):
            subprocess.run(["openssl", *args], cwd=w, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        ossl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "root.key")
        ossl("req", "-x509", "-new", "-key", "root.key", "-sha256", "-days", "30",
             "-subj", "/CN=DynTestRoot", "-config", "ca.cnf", "-extensions", "v3_ca", "-out", "root.pem")
        ossl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "inter.key")
        ossl("req", "-new", "-key", "inter.key", "-subj", "/CN=DynTestInter", "-out", "inter.csr")
        ossl("x509", "-req", "-in", "inter.csr", "-CA", "root.pem", "-CAkey", "root.key", "-CAcreateserial",
             "-sha384", "-days", "30", "-extfile", "ca.cnf", "-extensions", "v3_ca", "-out", "inter.pem")
        ossl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "leaf_rsa.key")
        ossl("req", "-new", "-key", "leaf_rsa.key", "-subj", "/CN=leaf.example.test", "-out", "leaf_rsa.csr")
        ossl("x509", "-req", "-in", "leaf_rsa.csr", "-CA", "inter.pem", "-CAkey", "inter.key", "-CAcreateserial",
             "-sha256", "-days", "30", "-extfile", "ca.cnf", "-extensions", "v3_leaf", "-out", "leaf_rsa.pem")

        ossl("genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-out", "leaf_ec.key")
        ossl("req", "-new", "-key", "leaf_ec.key", "-subj", "/CN=ec.example.test", "-out", "leaf_ec.csr")
        ossl("x509", "-req", "-in", "leaf_ec.csr", "-CA", "inter.pem", "-CAkey", "inter.key", "-CAcreateserial",
             "-sha256", "-days", "30", "-extfile", "ca.cnf", "-extensions", "v3_leaf", "-out", "leaf_ec.pem")

        mod = w / "client"
        mod.mkdir()
        (mod / "main.dyn").write_text(
            '''use bytes "core/bytes"
use parse "core/parse"
use console "std/console"
use fs "std/fs"
use net "std/net"
use socket "std/net/socket"
use tls13 "std/net/tls13"
use process "std/process"

fn main() {
  prog := process.start()
  arena := prog.arena
  _ = tls13.load_system_roots(arena) catch []
  pem := fs.read_all(arena, prog.args[1], 1024 * 1024) catch { #panic("read root") }
  anchors := tls13.load_pem_roots(arena, pem) catch { #panic("parse pem") }
  port := parse.value<u16>(prog.args[2]) catch { #panic("port") }
  host := prog.args[3]
  expect_fail := prog.args.len > 4 && bytes.equal(prog.args[4], "fail")

  addr := socket.ipv4(127, 0, 0, 1, port)
  conn := net.connect_tcp_ipv4(&addr) catch { #panic("tcp connect") }
  defer net.connection_close(&conn)
  cfg := tls13.ClientConfig{ hostname: host, anchors: anchors }
  sess := tls13.client_handshake(arena, net.connection_reader(&conn), net.connection_writer(&conn), cfg) catch {
    if expect_fail {
      console.println("EXPECTED_FAIL_OK")
      return
    }
    #panic("tls13 handshake failed")
  }
  if expect_fail { #panic("should have failed verification") }
  req := "GET / HTTP/1.0\\r\\nHost: localhost\\r\\n\\r\\n"
  _ = tls13.write(sess, req) catch { #panic("tls write") }
  buf: [4096]u8
  n := tls13.read(sess, buf[..]) catch { #panic("tls read") }
  if n == 0 || !bytes.contains(buf[..n], "200 ok") { #panic("bad openssl response") }
  _ = tls13.close_notify(sess) catch {}
  console.println("OPENSSL_TLS13_OK")
}
'''
        )
        exe = w / "client_bin"
        subprocess.run([DYN, "build", str(mod), "--release", "--no-cache", "--quiet", "--output", str(exe)], check=True)

        for label, cert_file, key_file, host, extra in [
            ("RSA-2048 3-cert chain + exact SAN", "leaf_rsa.pem", "leaf_rsa.key", "localhost", []),
            ("RSA-2048 3-cert chain + wildcard SAN", "leaf_rsa.pem", "leaf_rsa.key", "api.example.test", []),
            ("RSA-2048 3-cert chain + IP SAN", "leaf_rsa.pem", "leaf_rsa.key", "127.0.0.1", []),
            ("RSA-2048 wrong hostname rejected", "leaf_rsa.pem", "leaf_rsa.key", "evil.example.com", ["fail"]),
            ("ECDSA P-256 leaf signed by RSA inter + root", "leaf_ec.pem", "leaf_ec.key", "localhost", []),
        ]:
            port = pick_port()
            srv = subprocess.Popen(
                ["openssl", "s_server", "-accept", f"127.0.0.1:{port}", "-tls1_3",
                 "-cert", str(w / cert_file), "-cert_chain", str(w / "inter.pem"), "-key", str(w / key_file),
                 "-ciphersuites", "TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256",
                 "-www", "-naccept", "1"],
                cwd=w, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            time.sleep(0.25)
            try:
                r = subprocess.run([str(exe), str(w / "root.pem"), str(port), host, *extra],
                                   capture_output=True, text=True, timeout=15)
                assert r.returncode == 0, (label, r.stdout, r.stderr)
            finally:
                srv.terminate()
                srv.wait()


def test_postgres_scram_tls_pool_and_redis_tls_pipeline():
    print("  [2/2] Postgres (SSLRequest->TLS13, SCRAM-SHA-256, binary, Pool) + Redis (TLS13 + Pipeline)...")
    with tempfile.TemporaryDirectory(prefix="dyn-db-hardening-") as td:
        w = Path(td)
        # Generate self-signed RSA-2048 cert for mock TLS servers using Python ssl
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
             "-keyout", str(w / "srv.key"), "-out", str(w / "srv.pem"),
             "-days", "7", "-subj", "/CN=localhost",
             "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"],
            check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        import ssl
        ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ssl_ctx.minimum_version = ssl.TLSVersion.TLSv1_3
        ssl_ctx.load_cert_chain(str(w / "srv.pem"), str(w / "srv.key"))

        # --- Mock Postgres server supporting SSLRequest + full SCRAM-SHA-256 + binary query ---
        pg_sock = socket.socket()
        pg_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        pg_sock.bind(("127.0.0.1", 0))
        pg_port = pg_sock.getsockname()[1]
        pg_sock.listen(4)
        pg_err = []

        def recv_exact(conn, n):
            buf = bytearray()
            while len(buf) < n:
                chunk = conn.recv(n - len(buf))
                if not chunk:
                    raise EOFError("short read")
                buf.extend(chunk)
            return bytes(buf)

        def pg_send(conn, tag, body):
            conn.sendall(tag + struct.pack("!I", len(body) + 4) + body)

        def pg_server():
            try:
                raw, _ = pg_sock.accept()
                # Expect SSLRequest (8 bytes)
                ssl_req = recv_exact(raw, 8)
                assert struct.unpack("!II", ssl_req) == (8, 80877103), ssl_req
                raw.sendall(b"S")
                conn = ssl_ctx.wrap_socket(raw, server_side=True)
                # StartupMessage
                slen = struct.unpack("!I", recv_exact(conn, 4))[0]
                _startup = recv_exact(conn, slen - 4)
                # Send AuthenticationSASL (10)
                pg_send(conn, b"R", struct.pack("!I", 10) + b"SCRAM-SHA-256\x00\x00")
                # Read SASLInitialResponse ('p')
                tag = recv_exact(conn, 1)
                assert tag == b"p", tag
                mlen = struct.unpack("!I", recv_exact(conn, 4))[0]
                body = recv_exact(conn, mlen - 4)
                z = body.index(0)
                assert body[:z] == b"SCRAM-SHA-256"
                flen = struct.unpack("!I", body[z + 1 : z + 5])[0]
                c_first = body[z + 5 : z + 5 + flen].decode()
                assert c_first.startswith("n,,n=,r="), c_first
                c_first_bare = c_first[3:]
                c_nonce = c_first_bare.split("r=", 1)[1]
                full_nonce = c_nonce + "SERVERNONCE"
                salt = b"0123456789abcdef"
                iters = 4096
                s_first = f"r={full_nonce},s={base64.b64encode(salt).decode()},i={iters}"
                pg_send(conn, b"R", struct.pack("!I", 11) + s_first.encode())
                # Read SASLResponse ('p')
                tag = recv_exact(conn, 1)
                assert tag == b"p"
                mlen = struct.unpack("!I", recv_exact(conn, 4))[0]
                c_final = recv_exact(conn, mlen - 4).decode()
                cf_wo, p_part = c_final.rsplit(",p=", 1)
                salted = hashlib.pbkdf2_hmac("sha256", b"supersecret", salt, iters)
                client_key = hmac.new(salted, b"Client Key", hashlib.sha256).digest()
                stored_key = hashlib.sha256(client_key).digest()
                auth_msg = f"{c_first_bare},{s_first},{cf_wo}".encode()
                client_sig = hmac.new(stored_key, auth_msg, hashlib.sha256).digest()
                expected_proof = bytes(a ^ b for a, b in zip(client_key, client_sig))
                assert base64.b64decode(p_part) == expected_proof, "SCRAM proof mismatch!"
                server_key = hmac.new(salted, b"Server Key", hashlib.sha256).digest()
                server_sig = hmac.new(server_key, auth_msg, hashlib.sha256).digest()
                s_final = f"v={base64.b64encode(server_sig).decode()}".encode()
                pg_send(conn, b"R", struct.pack("!I", 12) + s_final)
                pg_send(conn, b"R", struct.pack("!I", 0))
                pg_send(conn, b"Z", b"I")
                # Serve 2 queries on the SAME pooled connection!
                for _ in range(2):
                    while True:
                        t = recv_exact(conn, 1)
                        ml = struct.unpack("!I", recv_exact(conn, 4))[0]
                        _b = recv_exact(conn, ml - 4)
                        if t == b"S":
                            break
                        if t == b"X":
                            conn.close()
                            return
                    # RowDescription (2 cols: num int4, big int8)
                    rd = struct.pack("!H", 2)
                    rd += b"num\x00" + struct.pack("!IHHIHIH", 0, 1, 23, 4, 0, 1) if False else b""
                    col1 = b"num\x00" + struct.pack("!IHIHiH", 0, 1, 23, 4, -1, 1)
                    col2 = b"big\x00" + struct.pack("!IHIHiH", 0, 2, 20, 8, -1, 1)
                    pg_send(conn, b"T", struct.pack("!H", 2) + col1 + col2)
                    val1 = struct.pack("!i", 42)
                    val2 = struct.pack("!q", 9876543210123)
                    dr = struct.pack("!H", 2) + struct.pack("!I", 4) + val1 + struct.pack("!I", 8) + val2
                    pg_send(conn, b"D", dr)
                    pg_send(conn, b"C", b"SELECT 1\x00")
                    pg_send(conn, b"Z", b"I")
                # Terminate
                t = recv_exact(conn, 1)
                ml = struct.unpack("!I", recv_exact(conn, 4))[0]
                _ = recv_exact(conn, ml - 4)
                conn.close()
            except Exception as e:
                pg_err.append(e)
            finally:
                pg_sock.close()

        # --- Mock TLS Redis server supporting pipelined commands ---
        rd_sock = socket.socket()
        rd_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        rd_sock.bind(("127.0.0.1", 0))
        rd_port = rd_sock.getsockname()[1]
        rd_sock.listen(4)
        rd_err = []

        def rd_server():
            try:
                raw, _ = rd_sock.accept()
                conn = ssl_ctx.wrap_socket(raw, server_side=True)
                data = b""
                # Expect 3 pipelined commands in the stream
                while data.count(b"PING") + data.count(b"SET") + data.count(b"GET") < 3:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                conn.sendall(b"+PONG\r\n+OK\r\n$5\r\nhello\r\n")
                time.sleep(0.1)
                conn.close()
            except Exception as e:
                rd_err.append(e)
            finally:
                rd_sock.close()

        t_pg = threading.Thread(target=pg_server, daemon=True)
        t_rd = threading.Thread(target=rd_server, daemon=True)
        t_pg.start()
        t_rd.start()

        mod = w / "dbtest"
        mod.mkdir()
        (mod / "main.dyn").write_text(
            f'''use bytes "core/bytes"
use console "std/console"
use fs "std/fs"
use socket "std/net/socket"
use tls13 "std/net/tls13"
use pg "std/db/postgres"
use redis "std/db/redis"
use process "std/process"

fn main() {{
  prog := process.start()
  arena := prog.arena
  pem := fs.read_all(arena, prog.args[1], 1024 * 1024) catch {{ #panic("read pem") }}
  anchors := tls13.load_pem_roots(arena, pem) catch {{ #panic("parse pem") }}

  // 1. Postgres Pool + SSLRequest->TLS13 + SCRAM-SHA-256 + binary query + pool reuse
  pool := pg.pool_init(pg.PoolConfig{{
    addr: socket.ipv4(127, 0, 0, 1, {pg_port}),
    user: "dynuser",
    database: "dyndb",
    password: "supersecret",
    use_tls: true,
    tls: tls13.ClientConfig{{ hostname: "localhost", anchors: anchors }},
  }})
  defer pg.pool_close(&pool)

  params: [1][]const u8 = ["1"]
  for _ in 0..2 {{
    slot := pg.pool_acquire(&pool, arena) catch {{ #panic("pg pool_acquire") }}
    res := pg.query_binary(&slot.pg, arena, "SELECT 42, 9876543210123", params[..]) catch {{ #panic("pg query_binary") }}
    if res.rows.len != 1 || res.rows[0].fields.len != 2 {{ #panic("pg row count") }}
    v1 := pg.decode_i32_be(res.rows[0].fields[0].value) catch {{ #panic("decode i32") }}
    v2 := pg.decode_i64_be(res.rows[0].fields[1].value) catch {{ #panic("decode i64") }}
    if v1 != 42 || v2 != 9876543210123 {{ #panic("pg binary values") }}
    pg.pool_release(slot)
  }}

  // 2. Redis over TLS 1.3 + command pipelining
  raddr := socket.ipv4(127, 0, 0, 1, {rd_port})
  rc := redis.connect_tls(arena, &raddr, tls13.ClientConfig{{ hostname: "localhost", anchors: anchors }}) catch {{ #panic("redis connect_tls") }}
  defer redis.close_tls(rc)

  pipe := redis.pipeline_init(arena)
  c1: [1][]const u8 = ["PING"]
  c2: [3][]const u8 = ["SET", "k", "hello"]
  c3: [2][]const u8 = ["GET", "k"]
  redis.pipeline_push(&pipe, arena, c1[..])
  redis.pipeline_push(&pipe, arena, c2[..])
  redis.pipeline_push(&pipe, arena, c3[..])
  replies := redis.pipeline_exec(&rc.redis, &pipe, arena) catch {{ #panic("redis pipeline") }}
  if replies.len != 3 {{ #panic("redis reply count") }}
  if !bytes.equal(replies[0].text, "PONG") || !bytes.equal(replies[1].text, "OK") || !bytes.equal(replies[2].text, "hello") {{
    #panic("redis pipeline replies")
  }}
  console.println("DB_HARDENING_OK")
}}
'''
        )
        exe = w / "dbtest_bin"
        subprocess.run([DYN, "build", str(mod), "--release", "--no-cache", "--quiet", "--output", str(exe)], check=True)
        r = subprocess.run([str(exe), str(w / "srv.pem")], capture_output=True, text=True, timeout=20)
        t_pg.join(timeout=5)
        t_rd.join(timeout=5)
        assert not pg_err, f"pg mock error: {pg_err}"
        assert not rd_err, f"rd mock error: {rd_err}"
        assert r.returncode == 0 and "DB_HARDENING_OK" in r.stdout, (r.returncode, r.stdout, r.stderr)


if __name__ == "__main__":
    test_tls13_openssl_interop()
    test_postgres_scram_tls_pool_and_redis_tls_pipeline()
    print("PASS hardening-tls-db")
