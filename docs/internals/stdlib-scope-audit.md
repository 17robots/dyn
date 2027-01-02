# Core, Standard Library, and Vendor Architecture

Updated: 2027-01-02 (supersedes the 2026-12-30 Tier-3 extraction proposal).

## Philosophy: Batteries-Included, Strictly Layered

Dyn ships a **batteries-included SDK** across three roots — `core/`, `std/`, and `vendor/` — combining
Odin's out-of-the-box systems/media/vendor ergonomics with Go's out-of-the-box web/network/database
ergonomics in ~129k LOC total (~1/9th of Odin or Go).

Nothing in `core/` or `std/` is scheduled for removal into external repositories before 1.0. Instead,
the SDK stays manageable and easy to deepen through **three strict invariants**:

1. **A strict 6-layer downward DAG** enforced automatically by `tools/std-lint.py`:
   - `core/` never imports `std/` or `vendor/` (100% OS-free, bare-metal and Wasm safe).
   - `std/` never imports `vendor/` (pure-Dyn defaults link zero C libraries unless the app opts in).
   - `vendor/<lib>/raw*` imports only `core/` (`core/c`, `core/io`).
   - `vendor/<lib>` sits at the top and plugs *downward* into canonical `core/` and `std/` seams.
2. **Five canonical plug-and-play seams** (thin borrowed vtable handles or plain data structs defined
   *once* in the lowest shared layer, with zero-value pure-Dyn defaults):
   - **Byte streams (`core/io`):** `io.Reader` / `io.Writer` / `io.IoErr` — implemented by files, sockets,
     pure-Dyn TLS, `deflate`/`gzip`, and `vendor/{openssl, zstd, lz4, archive}`.
   - **TLS (`std/net/tls`):** canonical `tls.Transport` + `tls.Dialer` — pure-Dyn TLS 1.3 by default,
     with `vendor/openssl/tls.dialer(&ctx)` plugging directly into `std/net/http`, `std/db/postgres`,
     and `std/db/redis` through one shared contract.
   - **SQL databases (`std/db`):** canonical `db.Conn` + `db.Value` + `db.Rows` + `db.ExecResult` —
     opt-in borrowed view implemented by `std/db/postgres` (`postgres.as_db`) and `vendor/sqlite`
     (`sqlite.as_db`), while concrete handles stay first-class.
   - **Images (`core/image`):** shared `image.Image` + `image.View` pixel buffers consumed by pure-Dyn
     codecs (`png`, `jpeg`, `bmp`, `gif`, `qoi`, `tga`, `pnm`) and native `vendor/{stb, sdl3/image}`.
   - **UI & rendering (`core/ui`, `core/font`):** data-oriented draw lists and input events shared
     between `core/ui/software` and native `vendor/{window, ui/opengl, ui/vulkan, freetype, harfbuzz}`.
3. **Two-layer `vendor/` packaging + `vendor/manifest.json`:**
   - Every C-backed vendor library pairs auto-generated 1:1 C bindings (`raw_generated.dyn` / `raw/`)
     with a thin, region-aware Dyn facade, tracked in `vendor/manifest.json` with generic cross-OS
     library discovery in `compiler/src/main.c`.

---

## Inventory Summary

| Layer | Role | Bare-metal / Wasm | Native C FFI |
| --- | --- | --- | --- |
| `core/` | Pure-Dyn foundations, data structures, math/SIMD, encodings, pure codecs, pure crypto, pure UI/layout | Yes | Never |
| `std/` | Hosted OS syscalls (`std/os/*/sys`), I/O, fibers/threads, networking, HTTP, TLS, DB clients, static checkers, browser Wasm | Hosted / Wasm | OS / libc only |
| `vendor/` | Curated C/C++ native library bindings (`raw` + ergonomic facade) & platform GUI bridges | Native hosts | Explicit opt-in |

---

## Support Tiers (All Shipped in the SDK)

Every package remains shipped in the SDK and falls into one of four clear support tiers:

### Tier 1 — Permanent SDK Core (Frozen 1.0 API, Full Multi-OS CI Bar)

Orthogonal foundations that almost every Dyn program or library depends on, or that bind directly to
compiler/runtime/OS primitives:

- `core/mem`, `core/slice`, `core/bytes/*`, `core/strings`, `core/c`, `core/panic`, `core/enums`, `core/reflect`
- `core/io`, `core/bufio`, `core/fmt`, `core/parse`, `core/path`, `core/flags`, `core/log`
- `core/container/*`, `core/sort`, `core/hash`, `core/rand`, `core/semver`
- `core/math`, `core/math/{big,complex,decimal,fixed,linalg,stats}`, `core/simd`
- `core/unicode`, `core/unicode/{utf8,utf16}`
- `core/sync/{atomic,seqlock,spsc}`
- `core/arch/*`, `core/embedded/*`
- `core/encoding/{binary,hex,base64,base32}`
- `core/net/url`
- `std/os/*`, `std/fs`, `std/fs/watch`, `std/process/*`, `std/console`, `std/terminal`, `std/dynlib/*`
- `std/event`, `std/fiber`, `std/sync/*`, `std/thread/*`, `std/time/*`, `std/profile`, `std/testing`, `std/crypto/random`
- `std/net`, `std/net/socket`, `std/net/dns`

### Tier 2 — Included Pure-Dyn Batteries (Shipped, Tested, Conformance-Hardened)

Zero-dependency pure-Dyn implementations shipped right in the SDK so programs work out of the box,
with explicit seams to drop in `vendor/` libraries for compliance or peak native throughput:

- **Security & Web:** `core/crypto/*`, `std/net/tls` (pluggable `tls.Dialer` for `vendor/openssl/tls`),
  `std/net/http`, `std/net/http/session`, `std/net/websocket`, `core/net/http/{hpack,qpack}`, `core/html`
  *(Note: pure-Dyn crypto & TLS are tested with constant-time traces, Wycheproof vectors, and fuzzing,
  but are not third-party audited; use `vendor/openssl/{tls,crypto}` for audited/compliance production workloads.)*
- **Databases:** `std/db` (shared SQL seam), `std/db/postgres`, `std/db/redis` (both accept `tls.Dialer`)
- **Encodings & Compression:** `core/encoding/{json,json/scan,csv,toml,xml,ini,cbor,msgpack,protobuf,mdesk,jsonrpc,cobs}`,
  `core/compress/{deflate,gzip}`, `core/archive/{tar,zip}`
- **Text, Media, UI & Domain:** `core/text/{regex,diff,scanner,position,layout,fuzzy,edit,template}`,
  `core/image/*`, `core/audio/wav`, `core/font`, `std/font/system`, `core/ui/*`,
  `core/sim`, `core/observe`, `core/control`, `core/grid`, `core/net/grpc`
- **Static Checkers:** `std/checker`, `std/vet`, `std/taint`, `std/units`, `std/effects`, `std/region_check`, `std/sync_check`

### Tier 3 — Curated `vendor/` Ecosystem (Opt-In Native C/C++ Bindings)

Tracked in `vendor/manifest.json` with pinned upstream library metadata, cross-OS linker discovery
(`compiler/src/main.c`), and two-layer `raw` + ergonomic Dyn facades:

- **Cross-platform CI qualified (Linux, macOS ARM64, Windows x64):** `vendor/openssl/{tls,crypto}`
- **Curated native libraries (expanding cross-OS CI matrix):** `vendor/sqlite`, `vendor/zstd`, `vendor/lz4`,
  `vendor/archive`, `vendor/curl`, `vendor/pcre2`, `vendor/tree_sitter`, `vendor/window/*`, `vendor/ui/*`,
  `vendor/opengl`, `vendor/vulkan/*`, `vendor/sdl3/*`, `vendor/microui`, `vendor/freetype`, `vendor/harfbuzz`,
  `vendor/fribidi`, `vendor/text/layout`, `vendor/stb/*`, `vendor/miniaudio`, `vendor/ffmpeg`, `vendor/box2d`,
  `vendor/cgltf`, `vendor/enet`, `vendor/lua`, `vendor/ggml`

### Tier 4 — Experimental (`Experimental:` doc prefix)

- `std/browser/*` (until `wasm32-browser` leaves experimental status)
- HTTP/3 & QUIC in `std/net/http/evented`

---

## Ongoing Engineering Rules

1. **Enforce the layer DAG in CI (`tools/std-lint.py`):** no new upward imports (`core -> std`,
   `core -> vendor`, `std -> vendor`, or `vendor/**/raw* -> std`).
2. **Keep seams minimal and concrete-first:** only the 5 high-value seams (`core/io`, `std/net/tls`,
   `std/db`, `core/image`, `core/ui`) use vtable or shared-data inversion; concrete handles stay first-class.
3. **Centralize OS ABI bindings in `std/os/<platform>/sys`:** avoid scattering duplicate `extern fn`
   and C struct layouts across `std/` and `vendor/`.
4. **Drive depth from conformance suites & real usage:** harden pure-Dyn batteries against external
   corpora (`Wycheproof`, `JSONTestSuite`, `toml-test`, `PngSuite`, `h2spec`) and expand `vendor/<lib>/raw`
   + cross-OS CI coverage for high-leverage native libraries.
