# TLS

Dyn provides two TLS implementations with distinct security boundaries:

| Implementation | Trust / audit status | Best fit |
| --- | --- | --- |
| **`vendor/openssl/tls`** (OpenSSL 3 on Linux, macOS, Windows) | Delegates cryptography and X.509 validation to OpenSSL 3 | Security-critical or compliance-sensitive production workloads, TLS 1.2/1.3, HTTP/2 ALPN, QUIC/HTTP/3 |
| **`std/net/tls`** (pure Dyn, zero C dependencies) | **Unaudited.** Covered by known-answer, constant-time, Wycheproof/adversarial, fuzz, and OpenSSL interop tests — not an independent cryptographic audit | Zero-dependency CLIs, embedded/bootstrap tools, local development, cross-platform builds where no C TLS provider is linked |

- **`std/net/tls` (pure Dyn, zero C dependencies):** RFC 8446 TLS 1.3 client and server
  supporting `TLS_AES_256_GCM_SHA384` (hardware-accelerated AES-NI/PCLMULQDQ via
  `core/crypto/aesgcm`) and `TLS_CHACHA20_POLY1305_SHA256`, X25519 key exchange,
  Ed25519/P-256/RSA certificate verification, SNI/SAN hostname matching, OS trust-store
  loading, and region-allocated `*Session` state. Also defines the canonical `tls.Dialer`
  and `tls.Transport` pluggable seam used by `std/net/http`, `std/db/postgres`, and
  `std/db/redis` (zero-value `tls.Dialer{}` uses built-in pure-Dyn TLS 1.3).
- **`vendor/openssl/tls` (OpenSSL 3 on Linux, macOS, Windows):** Client and server TLS
  through OpenSSL 3. Exposes `openssl.dialer(&ctx) -> std/net/tls.Dialer` so one dialer
  plugs straight into `std/net/http`, `std/db/postgres`, and `std/db/redis` without
  `#file(raw)` or glue code.
The binding uses `SSL_get1_peer_certificate`; OpenSSL 1.1.1 is not supported.

## Plugging OpenSSL 3 into HTTP, Postgres, and Redis

`std/net/http` (`pool_set_tls_dialer`), `std/db/postgres` (`config_set_tls_dialer`,
`pool_set_tls_dialer`, `connect_url_with_dialer`), and `std/db/redis` (`connect_with_dialer`,
`connect_url_with_dialer`) all accept the same canonical `std/net/tls.Dialer` without pulling
OpenSSL link dependencies into programs that do not import `vendor/openssl/tls`:

```dyn
use http "std/net/http"
use postgres "std/db/postgres"
use redis "std/db/redis"
use openssl "vendor/openssl/tls"

ctx := try openssl.client_config_alloc()
defer openssl.config_release(&ctx)
dialer := openssl.dialer(&ctx) // canonical std/net/tls.Dialer

pool := http.ClientPool{}
http.pool_set_tls_dialer(&pool, dialer)
defer http.pool_close(&pool)

pg := try postgres.connect_url_with_dialer("postgres://user:pass@pg.example.com/app?sslmode=verify-full", dialer)
defer postgres.close(pg)

rd := try redis.connect_url_with_dialer("rediss://cache.example:6379/0", dialer)
defer redis.close(rd)
```

Use `openssl.client_config_alloc()` for system trust roots or
`openssl.client_config_with_ca_alloc("/path/to/ca.pem")` for a private CA bundle, and release
the shared context with `openssl.config_release(&ctx)` after all connections close.

## OpenSSL 3 provider contracts

- `client_config_alloc` loads provider-default trust roots and enables peer verification;
  `client_config_with_ca_alloc` trusts a specific PEM CA bundle instead.
- `server_config_alloc` uses a temporary region for PEM path strings.
- `client_connection_create` uses temporary region scratch for hostname verification and SNI,
  and does not retain it.
- `server_connection_create` attaches an existing descriptor to a server configuration.
- Successful configurations require `config_release(&context)`; connections
  require `connection_release(&connection)`. Both clear the handle, so a second
  release does nothing. Failed constructors release partially created handles.
- Provider allocations are owned by OpenSSL, outside Dyn regions. Sockets remain
  caller-owned. Destroy connections before their configuration; close sockets separately.
- `peer_certificate_owned` returns a provider reference requiring `certificate_release(&certificate)`.
- ALPN input is validated length-prefixed wire format. Selected ALPN bytes borrow the
  connection until renegotiation or destruction. Servers choose with
  `server_alpn(context, &preference)`: the first protocol of `preference` the
  client offers wins; `preference` must outlive the context. Certificate subject/error text uses caller buffers.
- Constructors reclaim temporary scratch on every return. Output slices and adapters never own it.

Calls that can fail return `T!io.IoErr`: a bad argument fails with
`InvalidInput`, a failed certificate check with `PermissionDenied`, and any
other provider failure with `System` and the provider's code.

`handshake`, `server_handshake`, `read`, and `write` return a `Want` (`Read` or
`Write`) for nonblocking operations; waiting is not a failure. Retry after the corresponding readiness event, preserving operation
arguments as required by OpenSSL. A clean `close_notify` read succeeds with zero bytes;
a truncated connection fails.

The `reader`/`writer` adapters target blocking sockets. They borrow both the live connection
and the caller's `Connection` slot; neither may be destroyed while an adapter is used.
Use the native TLS results for nonblocking retry handling.

`vendor/openssl/tls` declares `ssl` and `crypto` libraries. The compiler finds them through
platform directories or `DYN_LIBRARY_PATH`; explicit `--link` paths also work.
Dynamic TLS providers on macOS and Windows are not implemented.

Provider contracts: [SSL_get_error](https://docs.openssl.org/3.0/man3/SSL_get_error/),
[SSL_read](https://docs.openssl.org/3.0/man3/SSL_read/).
