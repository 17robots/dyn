#!/usr/bin/env python3
"""Tests DNS host lookup, HTTP client DNS/convenience/retry/error preservation, and SSL_CERT_FILE."""

def _with_raw(s): return s if s.lstrip().startswith(("#file(raw)", "#!")) else "#file(raw)\n" + s
import http.server
import os
import pathlib
import socket
import socketserver
import struct
import subprocess
import tempfile
import threading

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}


def start_mock_dns(target_host: str, target_ip: tuple[int, int, int, int]):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(('127.0.0.1', 0))
    port = sock.getsockname()[1]
    stop = threading.Event()
    sock.settimeout(0.2)

    def serve():
        while not stop.is_set():
            try:
                data, addr = sock.recvfrom(2048)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) < 12:
                continue
            txid = data[:2]
            # Parse question name end
            pos = 12
            while pos < len(data) and data[pos] != 0:
                pos += 1 + data[pos]
            qend = pos + 5
            if qend > len(data):
                continue
            question = data[12:qend]
            # Build A response pointing to target_ip
            header = txid + struct.pack('!HHHHH', 0x8180, 1, 1, 0, 0)
            answer = struct.pack('!HHHLH', 0xC00C, 1, 1, 60, 4) + bytes(target_ip)
            sock.sendto(header + question + answer, addr)

    t = threading.Thread(target=serve, daemon=True)
    t.start()
    return port, stop, sock


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    hits = 0

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        Handler.hits += 1
        if self.path == '/close-after':
            body = b'first-close'
            self.send_response(200)
            self.send_header('Content-Length', str(len(body)))
            self.send_header('Connection', 'close')
            self.end_headers()
            self.wfile.write(body)
            self.close_connection = True
            return
        if self.path == '/redir':
            self.send_response(302)
            self.send_header('Location', '/final')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        body = f'ok:{self.path}'.encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        n = int(self.headers.get('Content-Length', '0'))
        data = self.rfile.read(n)
        body = b'echo:' + data
        self.send_response(201)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    dns_port, dns_stop, dns_sock = start_mock_dns('app.local.test', (127, 0, 0, 1))
    httpd = socketserver.ThreadingTCPServer(('127.0.0.1', 0), Handler)
    httpd.daemon_threads = True
    http_port = httpd.server_address[1]
    http_thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    http_thread.start()

    # Optional IPv6 loopback HTTP server (skip cleanly on IPv4-only environments).
    httpd6 = None
    http6_port = 0
    try:
        class V6Server(socketserver.ThreadingTCPServer):
            address_family = socket.AF_INET6
        httpd6 = V6Server(('::1', 0), Handler)
        httpd6.daemon_threads = True
        http6_port = httpd6.server_address[1]
        threading.Thread(target=httpd6.serve_forever, daemon=True).start()
    except OSError:
        httpd6 = None
        http6_port = 0

    # Reserve a closed port to verify ConnectionRefused propagation
    closed_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    closed_sock.bind(('127.0.0.1', 0))
    closed_port = closed_sock.getsockname()[1]
    closed_sock.close()

    try:
        with tempfile.TemporaryDirectory(prefix='dyn-http-dns-') as d:
            proj = pathlib.Path(d) / 'app'
            proj.mkdir()
            # Minimal valid PEM certificate block for SSL_CERT_FILE loading check
            pem_path = pathlib.Path(d) / 'test-roots.pem'
            pem_path.write_text(
                '-----BEGIN CERTIFICATE-----\n'
                'MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA\n'
                '-----END CERTIFICATE-----\n'
            )

            (proj / 'main.dyn').write_text(_with_raw(f'''
use "core/bytes"
use "core/io"
use "core/panic"
use "std/console"
use "std/net"
use "std/net/dns"
use "std/net/http"
use "std/net/socket"
use tls13 "std/net/tls"
use "std/time"

fn passthrough_tls_dial(user: rawptr, conn: *net.Connection, host: str) http.TlsTransport!io.IoErr in region {{
  _ = host
  called := #cast(*u32, user)
  called.* += 1
  return http.TlsTransport{{
    handle: nil,
    reader: net.connection_reader(conn),
    writer: net.connection_writer(conn),
    close: nil,
  }}
}}

fn main() {{
  region {{
    // 1. Direct literal and localhost lookup (IPv4 + IPv6)
    ips_lit := dns.lookup_ipv4("127.0.0.1", 2 * time.Second) catch {{ #panic("lit") }}
    panic.assert(ips_lit.len == 1 && ips_lit[0].a == 127 && ips_lit[0].d == 1, "lit ip")
    ips_loc := dns.lookup_ipv4("localhost", 2 * time.Second) catch {{ #panic("localhost") }}
    panic.assert(ips_loc.len >= 1 && ips_loc[0].a == 127 && ips_loc[0].d == 1, "localhost ip")
    ip6_loop := dns.parse_ipv6_literal("::1") catch {{ #panic("ipv6 ::1") }}
    panic.assert(ip6_loop.bytes[15] == 1 && ip6_loop.bytes[0] == 0, "ipv6 ::1 bytes")
    ip6_full := dns.parse_ipv6_literal("[2001:db8::1]") catch {{ #panic("ipv6 bracketed") }}
    panic.assert(ip6_full.bytes[0] == 0x20 && ip6_full.bytes[1] == 0x01 && ip6_full.bytes[15] == 1, "ipv6 2001:db8::1")
    ip6_v4 := dns.parse_ipv6_literal("::ffff:127.0.0.1") catch {{ #panic("ipv6 mapped") }}
    panic.assert(ip6_v4.bytes[10] == 0xff && ip6_v4.bytes[11] == 0xff && ip6_v4.bytes[12] == 127 && ip6_v4.bytes[15] == 1, "ipv6 mapped")
    ips6_loc := dns.lookup_ipv6("localhost", 2 * time.Second) catch {{ #panic("localhost ipv6") }}
    panic.assert(ips6_loc.len >= 1 && ips6_loc[0].bytes[15] == 1, "localhost ::1")

    // 2. Pooled client resolving a real hostname through custom DNS server + redirect
    pool := http.ClientPool{{
      timeout_ns: 5 * time.Second,
      dns_server: socket.ipv4(127, 0, 0, 1, {dns_port}),
      has_dns_server: true,
    }}
    defer http.pool_close(&pool)
    no_hdrs: []const http.Header
    r1 := http.client_fetch(&pool, "http://app.local.test:{http_port}/redir", "GET", no_hdrs, "", 5) catch {{
      #panic("dns fetch failed")
    }}
    panic.assert(r1.status == 200 && bytes.equal(r1.body, "ok:/final"), "dns redirect body")

    // 3. One-shot client_get and client_post
    r2 := http.client_get("http://localhost:{http_port}/hello") catch {{ #panic("client_get") }}
    panic.assert(r2.status == 200 && bytes.equal(r2.body, "ok:/hello"), "client_get body")

    r3 := http.client_post("http://localhost:{http_port}/submit", "text/plain", "ping") catch {{ #panic("client_post") }}
    panic.assert(r3.status == 201 && bytes.equal(r3.body, "echo:ping"), "client_post body")

    // 4. Connection close on pool followed by next request succeeds cleanly
    r4 := http.client_fetch(&pool, "http://app.local.test:{http_port}/close-after", "GET", no_hdrs, "", 0) catch {{ #panic("close-after") }}
    panic.assert(r4.status == 200 && bytes.equal(r4.body, "first-close"), "close-after body")
    r5 := http.client_fetch(&pool, "http://app.local.test:{http_port}/after", "GET", no_hdrs, "", 0) catch {{ #panic("after-close") }}
    panic.assert(r5.status == 200 && bytes.equal(r5.body, "ok:/after"), "after-close body")

    // 5. Real io.IoErr preserved (not collapsed to InvalidInput)
    got_not_invalid := false
    for {{
      _ = http.client_get("http://127.0.0.1:{closed_port}/") catch err {{
        panic.assert(err != .InvalidInput, "should preserve real network error")
        got_not_invalid = true
        break
      }}
      break
    }}
    panic.assert(got_not_invalid, "expected connection error")

    // 6. SSL_CERT_FILE honored by tls13.load_system_roots
    roots := tls13.load_system_roots() catch {{ #panic("load_system_roots") }}
    panic.assert(roots.len == 1, "expected 1 root from SSL_CERT_FILE")

    // 7. IPv6 loopback fetch + relative redirect preserving [::1] brackets
    if {http6_port} > 0 {{
      r6 := http.client_get("http://[::1]:{http6_port}/redir") catch {{ #panic("ipv6 fetch") }}
      panic.assert(r6.status == 200 && bytes.equal(r6.body, "ok:/final"), "ipv6 redirect body")
    }}

    // 8. Custom TLS dialer hook on ClientPool + per-request region reuse
    dial_calls: u32 = 0
    tls_pool := http.ClientPool{{
      timeout_ns: 5 * time.Second,
      tls_dial: passthrough_tls_dial,
      tls_dial_user: &dial_calls,
    }}
    defer http.pool_close(&tls_pool)
    region req1 {{
      r_custom := http.client_fetch(&tls_pool, "https://127.0.0.1:{http_port}/custom-tls", "GET", no_hdrs, "", 0) catch {{
        #panic("custom tls_dial fetch")
      }}
      panic.assert(dial_calls == 1 && r_custom.status == 200 && bytes.equal(r_custom.body, "ok:/custom-tls"), "custom tls_dial")
    }}
    region req2 {{
      r_custom2 := http.client_fetch(&tls_pool, "https://127.0.0.1:{http_port}/custom-tls-2", "GET", no_hdrs, "", 0) catch {{
        #panic("custom tls_dial reuse after region exit")
      }}
      panic.assert(dial_calls == 1 && r_custom2.status == 200 && bytes.equal(r_custom2.body, "ok:/custom-tls-2"), "custom tls_dial reuse")
    }}

    console.println("http client dns+tls ok")
  }}
}}
'''))
            for tag, flags in (('debug', ['--debug']), ('memory', ['--debug', '--check-memory']), ('release', ['--release'])):
                out = pathlib.Path(d) / f'prog-{tag}'
                subprocess.run([DYN, 'build', str(proj), *flags, '--no-cache', '--quiet', '--output', str(out)],
                               env=ENV, check=True)
                run_env = {**ENV, 'SSL_CERT_FILE': str(pem_path)}
                res = subprocess.run([str(out)], env=run_env, capture_output=True, text=True, check=True)
                assert 'http client dns+tls ok' in res.stdout, res.stdout
    finally:
        dns_stop.set()
        dns_sock.close()
        httpd.shutdown()
        httpd.server_close()
        if httpd6 is not None:
            httpd6.shutdown()
            httpd6.server_close()

    print('PASS http client DNS resolution, convenience helpers, error preservation, and SSL_CERT_FILE (debug/release)')


if __name__ == '__main__':
    main()
