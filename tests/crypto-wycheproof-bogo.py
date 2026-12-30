#!/usr/bin/env python3
"""Wycheproof-class adversarial crypto vectors (X25519, Ed25519, P-256,
AES-256-GCM, ChaCha20-Poly1305 with independent OpenSSL EVP differential
oracle) and BoGo-style TLS 1.3 protocol state-machine attack tests against
pure-Dyn core/crypto and std/net/tls."""

import os
import shlex
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get("DYN", ROOT / "build/dyn-release")).resolve())
CC = shlex.split(os.environ.get("CC", "cc"))


def c_hex_lit(data: bytes) -> str:
    return '"' + "".join(f"\\x{b:02x}" for b in data) + '"'


OPENSSL_ORACLE_C = r'''
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed) {
    uint32_t x = seed ? seed : 0x9e3779b9u;
    for (size_t i = 0; i < len; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        buf[i] = (uint8_t)(x & 0xff);
    }
}

static void print_hex(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; ++i) printf("%02x", buf[i]);
}

static int emit_case(const char *kind, const EVP_CIPHER *cipher, size_t pt_len, size_t aad_len, uint32_t seed) {
    uint8_t key[32], nonce[12], tag[16];
    uint8_t *pt = pt_len ? malloc(pt_len) : NULL;
    uint8_t *ct = pt_len ? malloc(pt_len) : NULL;
    uint8_t *aad = aad_len ? malloc(aad_len) : NULL;
    fill_pattern(key, 32, seed ^ 0x11111111u);
    fill_pattern(nonce, 12, seed ^ 0x22222222u);
    if (pt_len) fill_pattern(pt, pt_len, seed ^ 0x33333333u);
    if (aad_len) fill_pattern(aad, aad_len, seed ^ 0x44444444u);

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int outl = 0, finl = 0;
    if (!ctx) return 1;
    if (EVP_EncryptInit_ex(ctx, cipher, NULL, NULL, NULL) != 1) return 2;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, 12, NULL) != 1) return 3;
    if (EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce) != 1) return 4;
    if (aad_len && EVP_EncryptUpdate(ctx, NULL, &outl, aad, (int)aad_len) != 1) return 5;
    if (pt_len && EVP_EncryptUpdate(ctx, ct, &outl, pt, (int)pt_len) != 1) return 6;
    if (EVP_EncryptFinal_ex(ctx, ct ? ct + outl : NULL, &finl) != 1) return 7;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, tag) != 1) return 8;
    EVP_CIPHER_CTX_free(ctx);

    printf("%s %zu %zu ", kind, pt_len, aad_len);
    print_hex(key, 32); putchar(' ');
    print_hex(nonce, 12); putchar(' ');
    print_hex(aad, aad_len); putchar(' ');
    print_hex(pt, pt_len); putchar(' ');
    print_hex(ct, pt_len); putchar(' ');
    print_hex(tag, 16); putchar('\n');

    free(pt); free(ct); free(aad);
    return 0;
}

int main(void) {
    const size_t pt_lens[] = {0, 1, 15, 16, 17, 31, 32, 63, 64, 65, 127, 128, 255, 257, 1025};
    const size_t aad_lens[] = {0, 1, 15, 16, 17, 65};
    uint32_t seed = 1001;
    for (size_t i = 0; i < sizeof(pt_lens)/sizeof(pt_lens[0]); ++i) {
        size_t al = aad_lens[i % (sizeof(aad_lens)/sizeof(aad_lens[0]))];
        if (emit_case("aes", EVP_aes_256_gcm(), pt_lens[i], al, seed++)) return 10;
        if (emit_case("chacha", EVP_chacha20_poly1305(), pt_lens[i], al, seed++)) return 11;
    }
    return 0;
}
'''


def build_aead_oracle_vectors(work: Path):
    if not shutil.which(CC[0]):
        return []
    src = work / "aead_oracle.c"
    exe = work / "aead_oracle"
    src.write_text(OPENSSL_ORACLE_C)
    comp = subprocess.run([*CC, "-O2", str(src), "-lcrypto", "-o", str(exe)],
                          capture_output=True, text=True, timeout=60)
    if comp.returncode != 0:
        return []
    out = subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=30).stdout
    rows = []
    for line in out.strip().splitlines():
        kind, _pl, _al, key_h, nonce_h, aad_h, pt_h, ct_h, tag_h = line.split(" ")
        rows.append((
            kind,
            bytes.fromhex(key_h),
            bytes.fromhex(nonce_h),
            bytes.fromhex(aad_h),
            bytes.fromhex(pt_h),
            bytes.fromhex(ct_h),
            bytes.fromhex(tag_h),
        ))
    return rows


def generate_wycheproof_dyn(aead_rows) -> str:
    # Curve25519 small-order points (Wycheproof / RFC 7748)
    x25519_small_order = [
        bytes.fromhex("00" * 32),  # 0
        bytes.fromhex("01" + "00" * 31),  # 1
        bytes.fromhex("e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800"),  # order 8
        bytes.fromhex("5f9c95bca3508c24b1d0b1559c83ef5b04445cc4581c8e86d8224eddd09f1157"),  # order 8
        bytes.fromhex("ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f"),  # p - 1
        bytes.fromhex("edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f"),  # p
        bytes.fromhex("eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f"),  # p + 1
    ]

    # Ed25519 RFC 8032 test vector 1 (empty message)
    ed_pk = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
    ed_sig = bytes.fromhex(
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"
    )
    # L = 2^252 + 27742317777372353535851937790883648493
    L = (1 << 252) + 27742317777372353535851937790883648493
    s_int = int.from_bytes(ed_sig[32:], "little")
    ed_sig_malleated = ed_sig[:32] + (s_int + L).to_bytes(32, "little")
    ed_sig_s_max = ed_sig[:32] + b"\xff" * 32

    ed_bad_pks = [
        bytes.fromhex("edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f"),  # y == p (non-canonical)
        bytes.fromhex("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f"),  # y > p
        bytes.fromhex("edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"),  # y == p with sign bit
    ]

    # P-256 curve order N and prime P
    N_P256 = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
    P_P256 = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
    zero32 = b"\x00" * 32
    one32 = (1).to_bytes(32, "big")
    n32 = N_P256.to_bytes(32, "big")
    n_plus1_32 = (N_P256 + 1).to_bytes(32, "big")
    max32 = b"\xff" * 32
    p32 = P_P256.to_bytes(32, "big")

    # Valid P-256 RFC 6979 vector ("sample")
    p256_pk = bytes.fromhex(
        "0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6"
        "7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299"
    )
    p256_sig = bytes.fromhex(
        "efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
        "f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8"
    )

    lines = [
        'use bytes "core/bytes"',
        'use aead "core/crypto/aead"',
        'use ed "core/crypto/ed25519"',
        'use p256 "core/crypto/p256"',
        'use x25519 "core/crypto/x25519"',
        'use console "std/console"',
        '',
        'fn check(ok: bool, msg: str) {',
        '  if !ok { #panic(msg) }',
        '}',
        '',
        'fn x25519_must_fail(priv: []const u8, peer: []const u8, msg: str) {',
        '  out: [32]u8',
        '  x25519.shared(out[..], priv, peer) catch { return }',
        '  #panic(msg)',
        '}',
        '',
        'fn check_aead_case(kind: aead.Cipher, key: []const u8, nonce: []const u8, aad: []const u8, pt: []const u8, exp_ct: []const u8, exp_tag: []const u8) {',
        '  region {',
        '    sealed := aead.seal(kind, pt, aad, key, nonce) catch { #panic("aead seal failed") }',
        '    check(bytes.equal(sealed.ciphertext, exp_ct), "aead ciphertext mismatch vs OpenSSL oracle")',
        '    check(bytes.equal(sealed.tag, exp_tag), "aead tag mismatch vs OpenSSL oracle")',
        '    opened := aead.open(kind, sealed.ciphertext, sealed.tag, aad, key, nonce) catch { #panic("aead open failed") }',
        '    check(bytes.equal(opened, pt), "aead roundtrip mismatch")',
        '    // Flip every single byte of the 16-byte tag and verify open rejects each one.',
        '    mut_tag: [16]u8',
        '    for i in 0..16 { mut_tag[i] = exp_tag[i] }',
        '    for i in 0..16 {',
        '      mut_tag[i] ^= 1',
        '      rejected := false',
        '      _ = aead.open(kind, exp_ct, mut_tag[..], aad, key, nonce) catch { rejected = true }',
        '      check(rejected, "aead accepted tampered tag byte")',
        '      mut_tag[i] ^= 1',
        '    }',
        '  }',
        '}',
        '',
        'fn main() {',
        '  // ---- 1. X25519 Wycheproof / RFC 7748 ----',
        '  priv: []const u8 = ' + c_hex_lit(bytes.fromhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")),
    ]
    for idx, pt in enumerate(x25519_small_order):
        lines.append(f'  x25519_must_fail(priv, {c_hex_lit(pt)}, "x25519 accepted small-order point #{idx}")')

    # RFC 7748 MSB masking + non-canonical p + 9 equivalence
    peer_base = bytes.fromhex("09" + "00" * 31)
    peer_msb = bytes.fromhex("09" + "00" * 30 + "80")
    peer_noncanon = ((1 << 255) - 19 + 9).to_bytes(32, "little")
    lines += [
        '  s1: [32]u8',
        '  s2: [32]u8',
        '  s3: [32]u8',
        f'  x25519.shared(s1[..], priv, {c_hex_lit(peer_base)}) catch {{ #panic("x25519 base") }}',
        f'  x25519.shared(s2[..], priv, {c_hex_lit(peer_msb)}) catch {{ #panic("x25519 msb") }}',
        f'  x25519.shared(s3[..], priv, {c_hex_lit(peer_noncanon)}) catch {{ #panic("x25519 noncanon") }}',
        '  check(bytes.equal(s1[..], s2[..]), "x25519 high-bit mask mismatch")',
        '  check(bytes.equal(s1[..], s3[..]), "x25519 non-canonical u=p+9 mismatch")',
        '',
        '  // ---- 2. Ed25519 Wycheproof ----',
        f'  ed_pk: []const u8 = {c_hex_lit(ed_pk)}',
        f'  ed_sig: []const u8 = {c_hex_lit(ed_sig)}',
        '  check(ed.valid_public_key(ed_pk), "ed25519 valid pk")',
        '  check(ed.verify(ed_sig, "", ed_pk), "ed25519 valid rfc8032 vec1")',
        f'  check(!ed.verify({c_hex_lit(ed_sig_malleated)}, "", ed_pk), "ed25519 accepted malleated S+L")',
        f'  check(!ed.verify({c_hex_lit(ed_sig_s_max)}, "", ed_pk), "ed25519 accepted S=0xff..ff")',
        '  check(!ed.verify(ed_sig, "x", ed_pk), "ed25519 accepted modified message")',
    ]
    for idx, bpk in enumerate(ed_bad_pks):
        lines.append(f'  check(!ed.valid_public_key({c_hex_lit(bpk)}), "ed25519 accepted non-canonical pk #{idx}")')
        lines.append(f'  check(!ed.verify(ed_sig, "", {c_hex_lit(bpk)}), "ed25519 verified with non-canonical pk #{idx}")')

    # P-256 Wycheproof edge cases
    p256_bad_sigs = [
        ("r=0", zero32 + p256_sig[32:]),
        ("s=0", p256_sig[:32] + zero32),
        ("r=n", n32 + p256_sig[32:]),
        ("s=n", p256_sig[:32] + n32),
        ("r=n+1", n_plus1_32 + p256_sig[32:]),
        ("s=n+1", p256_sig[:32] + n_plus1_32),
        ("r=max", max32 + one32),
        ("s=max", one32 + max32),
    ]
    p256_bad_pks = [
        ("infinity-zeros", b"\x04" + zero32 + zero32),
        ("bad-prefix-02", b"\x02" + p256_pk[1:33]),
        ("bad-prefix-05", b"\x05" + p256_pk[1:]),
        ("x=p", b"\x04" + p32 + one32),
        ("y=p", b"\x04" + one32 + p32),
        ("off-curve", b"\x04" + one32 + one32),
    ]
    lines += [
        '',
        '  // ---- 3. ECDSA P-256 Wycheproof ----',
        f'  p256_pk: []const u8 = {c_hex_lit(p256_pk)}',
        f'  p256_sig: []const u8 = {c_hex_lit(p256_sig)}',
        '  check(p256.valid_public_key(p256_pk), "p256 valid pk")',
        '  check(p256.verify(p256_sig, "sample", p256_pk), "p256 valid rfc6979")',
    ]
    for label, bsig in p256_bad_sigs:
        lines.append(f'  check(!p256.verify({c_hex_lit(bsig)}, "sample", p256_pk), "p256 accepted bad sig {label}")')
    for label, bpk in p256_bad_pks:
        lines.append(f'  check(!p256.valid_public_key({c_hex_lit(bpk)}), "p256 accepted bad pk {label}")')
        lines.append(f'  check(!p256.verify(p256_sig, "sample", {c_hex_lit(bpk)}), "p256 verified with bad pk {label}")')

    # AEAD differential cases against OpenSSL EVP oracle
    lines.append('')
    lines.append('  // ---- 4. AEAD differential vs OpenSSL EVP oracle ----')
    for kind, key, nonce, aad, pt, ct, tag in aead_rows:
        enum_val = "aead.Cipher.Aes256Gcm" if kind == "aes" else "aead.Cipher.Chacha20Poly1305"
        lines.append(
            f'  check_aead_case({enum_val}, {c_hex_lit(key)}, {c_hex_lit(nonce)}, '
            f'{c_hex_lit(aad)}, {c_hex_lit(pt)}, {c_hex_lit(ct)}, {c_hex_lit(tag)})'
        )

    lines += [
        '  console.println("WYCHEPROOF_CRYPTO_OK")',
        '}',
    ]
    return "\n".join(lines) + "\n"


def tls_record(rec_type: int, payload: bytes, legacy_ver: int = 0x0303) -> bytes:
    return struct.pack("!BHH", rec_type, legacy_ver, len(payload)) + payload


def hs_msg(hs_type: int, body: bytes) -> bytes:
    return bytes([hs_type]) + len(body).to_bytes(3, "big") + body


def build_server_hello(
    session_id: bytes,
    cipher_suite: int = 0x1302,
    random_bytes: bytes = b"\x42" * 32,
    legacy_ver: int = 0x0303,
    key_share_group: int = 0x001D,
    key_share_pub: bytes = b"\x09" + b"\x00" * 31,
    include_supported_versions: bool = True,
) -> bytes:
    exts = bytearray()
    if include_supported_versions:
        # supported_versions (0x002b) = TLS 1.3 (0x0304)
        exts += struct.pack("!HHH", 0x002B, 2, 0x0304)
    if key_share_group is not None:
        ks = struct.pack("!HH", key_share_group, len(key_share_pub)) + key_share_pub
        exts += struct.pack("!HH", 0x0033, len(ks)) + ks
    body = bytearray()
    body += struct.pack("!H", legacy_ver)
    body += random_bytes
    body += bytes([len(session_id)]) + session_id
    body += struct.pack("!HB", cipher_suite, 0)
    body += struct.pack("!H", len(exts)) + exts
    return hs_msg(2, bytes(body))


def read_client_hello_session_id(conn: socket.socket) -> bytes:
    hdr = b""
    while len(hdr) < 5:
        c = conn.recv(5 - len(hdr))
        if not c:
            return b""
        hdr += c
    rec_len = struct.unpack("!H", hdr[3:5])[0]
    body = b""
    while len(body) < rec_len:
        c = conn.recv(rec_len - len(body))
        if not c:
            break
        body += c
    # HS header(4) + legacy_ver(2) + random(32) + sid_len(1)
    if len(body) < 39:
        return b""
    sid_len = body[38]
    return body[39:39 + sid_len]


BOGO_ATTACKS = [
    ("downgrade_tls12_canary", "PermissionDenied"),
    ("downgrade_tls11_canary", "PermissionDenied"),
    ("unoffered_cipher_suite", "Unsupported"),
    ("bad_legacy_version", "InvalidInput"),
    ("wrong_session_id_echo", "InvalidInput"),
    ("bad_key_share_group", "InvalidInput"),
    ("small_order_x25519_key_share", "PermissionDenied"),
    ("duplicate_key_share_ext", "InvalidInput"),
    ("trailing_garbage_after_sh_exts", "InvalidInput"),
    ("oversized_record_header", "InvalidInput"),
    ("unexpected_finished_before_sh", "InvalidInput"),
    ("fatal_alert_handshake_failure", "PermissionDenied"),
    ("truncated_server_hello", "InvalidInput"),
    ("excessive_ccs_flood", "InvalidInput"),
]


def run_bogo_attack_server(attack_name: str):
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(4)
    port = srv.getsockname()[1]

    def serve_one():
        srv.settimeout(10.0)
        try:
            conn, _ = srv.accept()
        except Exception:
            srv.close()
            return
        try:
            conn.settimeout(5.0)
            sid = read_client_hello_session_id(conn)
            if attack_name == "downgrade_tls12_canary":
                rnd = b"\x11" * 24 + b"DOWNGRD\x01"
                conn.sendall(tls_record(22, build_server_hello(sid, random_bytes=rnd)))
            elif attack_name == "downgrade_tls11_canary":
                rnd = b"\x11" * 24 + b"DOWNGRD\x00"
                conn.sendall(tls_record(22, build_server_hello(sid, random_bytes=rnd)))
            elif attack_name == "unoffered_cipher_suite":
                # 0x002f is TLS_RSA_WITH_AES_128_CBC_SHA (not offered in TLS 1.3)
                conn.sendall(tls_record(22, build_server_hello(sid, cipher_suite=0x002F)))
            elif attack_name == "bad_legacy_version":
                conn.sendall(tls_record(22, build_server_hello(sid, legacy_ver=0x0301)))
            elif attack_name == "wrong_session_id_echo":
                bad_sid = bytes([(b ^ 0xFF) for b in sid]) if sid else b"\x01\x02\x03\x04"
                conn.sendall(tls_record(22, build_server_hello(bad_sid)))
            elif attack_name == "bad_key_share_group":
                conn.sendall(tls_record(22, build_server_hello(sid, key_share_group=0x0017, key_share_pub=b"\x04" + b"\x01" * 64)))
            elif attack_name == "small_order_x25519_key_share":
                conn.sendall(tls_record(22, build_server_hello(sid, key_share_group=0x001D, key_share_pub=b"\x00" * 32)))
            elif attack_name == "duplicate_key_share_ext":
                # Two key_share extensions in ServerHello (RFC 8446 §4.2 violation)
                ks = struct.pack("!HH", 0x001D, 32) + (b"\x09" + b"\x00" * 31)
                exts = struct.pack("!HHH", 0x002B, 2, 0x0304) + struct.pack("!HH", 0x0033, len(ks)) + ks + struct.pack("!HH", 0x0033, len(ks)) + ks
                body = struct.pack("!H", 0x0303) + b"\x42" * 32 + bytes([len(sid)]) + sid + struct.pack("!HBH", 0x1302, 0, len(exts)) + exts
                conn.sendall(tls_record(22, hs_msg(2, body)))
            elif attack_name == "trailing_garbage_after_sh_exts":
                # Extra 4 bytes after ServerHello extensions block
                sh = build_server_hello(sid)
                sh_body = sh[4:] + b"\xde\xad\xbe\xef"
                conn.sendall(tls_record(22, hs_msg(2, sh_body)))
            elif attack_name == "oversized_record_header":
                # Claim a record larger than MAX_RECORD (16384 + 256)
                conn.sendall(struct.pack("!BHH", 22, 0x0303, 16384 + 512) + b"\x00" * 64)
            elif attack_name == "unexpected_finished_before_sh":
                # Send Finished (type 20) instead of ServerHello (type 2)
                conn.sendall(tls_record(22, hs_msg(20, b"\xaa" * 32)))
            elif attack_name == "fatal_alert_handshake_failure":
                # Fatal alert (level=2, desc=40 handshake_failure)
                conn.sendall(tls_record(21, bytes([2, 40])))
            elif attack_name == "truncated_server_hello":
                sh = tls_record(22, build_server_hello(sid))
                conn.sendall(sh[:18])
                conn.shutdown(socket.SHUT_WR)
            elif attack_name == "excessive_ccs_flood":
                # 10 consecutive ChangeCipherSpec records (exceeds anti-DoS cap of 4)
                conn.sendall(tls_record(20, b"\x01") * 10)
            # Keep the socket open (do NOT half-close) so the client MUST reject
            # the protocol violation itself rather than failing on premature EOF!
            if attack_name != "truncated_server_hello":
                try:
                    conn.settimeout(3.0)
                    conn.recv(64)
                except Exception:
                    pass
        finally:
            conn.close()
            srv.close()

    t = threading.Thread(target=serve_one, daemon=True)
    t.start()
    return port, t


BOGO_CLIENT_DYN = r'''use io "core/io"
use parse "core/parse"
use console "std/console"
use net "std/net"
use socket "std/net/socket"
use tls13 "std/net/tls"
use process "std/process"

fn err_name(err: io.IoErr) str {
  case err {
    .InvalidInput => { return "InvalidInput" }
    .PermissionDenied => { return "PermissionDenied" }
    .Unsupported => { return "Unsupported" }
    .WouldBlock => { return "WouldBlock" }
    _ => { return "Other" }
  }
}

fn main() {
  prog := process.start()
  region {
    port := parse.value<u16>(prog.args[1]) catch { #panic("bad port") }
    addr := socket.ipv4(127, 0, 0, 1, port)
    conn := net.connect_tcp_ipv4(&addr) catch { #panic("tcp connect") }
    defer net.connection_close(&conn)
    _ = socket.receive_timeout(conn.descriptor, 1500 * 1000 * 1000) catch {}
    cfg := tls13.ClientConfig{ hostname: "example.test", insecure_skip_verify: true }
    _ = tls13.client_handshake(net.connection_reader(&conn), net.connection_writer(&conn), cfg) catch err {
      console.println("REJECTED:{}", err_name(err))
      return
    }
    #panic("client unexpectedly accepted adversarial TLS 1.3 handshake")
  }
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix="dyn-wycheproof-bogo-") as td:
        work = Path(td)
        aead_rows = build_aead_oracle_vectors(work)
        assert len(aead_rows) >= 30, "expected >=30 OpenSSL EVP AEAD differential vectors"

        # 1. Wycheproof + AEAD differential suite (debug + release)
        wp_proj = work / "wycheproof"
        wp_proj.mkdir()
        (wp_proj / "main.dyn").write_text(generate_wycheproof_dyn(aead_rows))
        for mode in ("debug", "release"):
            exe = work / f"wycheproof-{mode}"
            cmd = [DYN, "build", str(wp_proj), "--no-cache", "--quiet", "--output", str(exe)]
            if mode == "release":
                cmd.append("--release")
            built = subprocess.run(cmd, env={**os.environ, "DYN_SDK": str(ROOT)},
                                   capture_output=True, text=True, timeout=180)
            assert built.returncode == 0, f"wycheproof build ({mode}) failed:\n{built.stdout}\n{built.stderr}"
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            assert res.returncode == 0 and "WYCHEPROOF_CRYPTO_OK" in res.stdout, (
                f"wycheproof run ({mode}) failed:\n{res.stdout}\n{res.stderr}"
            )

        # 2. BoGo-style adversarial TLS 1.3 protocol state-machine suite (release)
        bogo_proj = work / "bogo"
        bogo_proj.mkdir()
        (bogo_proj / "main.dyn").write_text(BOGO_CLIENT_DYN)
        bogo_exe = work / "bogo-client"
        built = subprocess.run(
            [DYN, "build", str(bogo_proj), "--release", "--no-cache", "--quiet", "--output", str(bogo_exe)],
            env={**os.environ, "DYN_SDK": str(ROOT)},
            capture_output=True, text=True, timeout=180,
        )
        assert built.returncode == 0, f"bogo client build failed:\n{built.stdout}\n{built.stderr}"

        for attack, expected_err in BOGO_ATTACKS:
            port, t = run_bogo_attack_server(attack)
            res = subprocess.run([str(bogo_exe), str(port)], capture_output=True, text=True, timeout=10)
            t.join(timeout=2)
            assert res.returncode == 0 and f"REJECTED:{expected_err}" in res.stdout, (
                f"BoGo attack '{attack}' expected REJECTED:{expected_err}!\n"
                f"rc={res.returncode}\nstdout={res.stdout}\nstderr={res.stderr}"
            )

    print(
        f"PASS crypto-wycheproof-bogo: X25519/Ed25519/P-256 Wycheproof vectors + "
        f"{len(aead_rows)} OpenSSL EVP AEAD differential cases (debug+release) + "
        f"{len(BOGO_ATTACKS)} BoGo-style TLS 1.3 protocol attacks rejected"
    )


if __name__ == "__main__":
    main()
