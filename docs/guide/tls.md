# TLS

Dyn provides two TLS implementations:

- **`std/net/tls` (pure Dyn, zero C dependencies):** RFC 8446 TLS 1.3 client and server
  supporting `TLS_AES_256_GCM_SHA384` (hardware-accelerated AES-NI/PCLMULQDQ via
  `core/crypto/aesgcm`) and `TLS_CHACHA20_POLY1305_SHA256`, X25519 key exchange,
  Ed25519/P-256/RSA certificate verification, SNI/SAN hostname matching, OS trust-store
  loading, and region-allocated `*Session` state. Used automatically by `std/net/http` for
  `https://` requests on every hosted target (Linux, macOS, Windows).
- **`vendor/openssl/tls` (OpenSSL 3 on Linux):** Client and server TLS through OpenSSL 3
  (used by `std/net/http/evented/tls` for non-blocking ALPN/HTTP2/QUIC).
The binding uses `SSL_get1_peer_certificate`; OpenSSL 1.1.1 is not supported.

- `client_config_create` loads provider-default trust roots and enables peer verification.
- `server_config_create` uses a temporary region for PEM path strings.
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
