# Core and Standard Library Scope Audit

Audit date: 2026-12-30.

## Why this audit exists

The Dyn language is frozen until stage-0 self-hosting ([stability](../guide/stability.md#language-freeze)),
but the shipped SDK has grown to **183 packages (98,516 LOC)** across `core/` and `std/` — nearly matching
the **118,344 LOC** of the C11 compiler itself — plus **28 provider families (11,722 LOC)** under `vendor/`.

AI-assisted development makes authoring new standard-library packages cheap, while **ongoing maintenance,
cross-target verification, documentation drift, and security accountability scale with total shipped surface**.
In particular:

1. **Unaudited cryptography and TLS** (`core/crypto/*`, `std/net/tls/*`, ~10.4k LOC plus target assembly)
   cannot be presented as production-audited defaults without six-figure third-party review; Dyn already has
   an audited C escape hatch in `vendor/openssl/tls` (and `vendor/openssl/crypto`).
2. **Domain-heavy subsystems** (UI box layout, software rasterization, 8 image codecs, database clients,
   16 encoding formats, gRPC, HTTP/3) belong in versioned `dyn get` packages or `vendor/` bindings so the
   compiler SDK stays small, boring, and reliable.

## Inventory summary

| Layer | Packages | LOC | Notes |
| --- | ---: | ---: | --- |
| `core/` | 132 | 60,274 | Bare-metal compatible (`riscv64-none`, `riscv32-none`, `thumbv7em-none`) |
| `std/` | 51 | 38,242 | Hosted OS + Wasm/browser runtime (`std/net` alone is 15,875 LOC — 41% of `std/`) |
| `vendor/` | 28 families | 11,722 | Optional C library wrappers + generated raw bindings (Linux x86-64 qualified) |

---

## Classification tiers

Every `core/` and `std/` package falls into one of three maintenance tiers before 1.0.

### Tier 1 — Permanent SDK Core (Freeze API, invest in soundness & Tier-1 targets)

Small, orthogonal foundations that almost every Dyn program or library depends on, or that bind directly to
compiler/runtime/OS primitives. **Policy:** high verification bar, no speculative expansion, strict API
stability.

| Family | Packages | LOC | Rationale |
| --- | ---: | ---: | --- |
| `core/mem`, `core/slice`, `core/bytes/*`, `core/strings`, `core/c`, `core/panic`, `core/enums`, `core/reflect` | 9 | 2,163 | Language/memory/FFI primitives |
| `core/io`, `core/bufio`, `core/fmt`, `core/parse`, `core/path`, `core/flags`, `core/log` | 7 | 4,543 | Fundamental I/O, formatting, CLI |
| `core/container/*`, `core/sort`, `core/hash`, `core/rand` | 11 | 2,368 | Core data structures and hashing |
| `core/math`, `core/math/{big,complex,decimal,fixed,linalg,stats}`, `core/simd` | 8 | 6,094 | Numeric & SIMD primitives (consider splitting `decimal`/`stats` if growth continues) |
| `core/unicode`, `core/unicode/{utf8,utf16}` | 3 | 4,147 | Required for `str` and portable text handling |
| `core/sync/{atomic,seqlock,spsc}` | 3 | 2,009 | Lock-free / memory-model primitives |
| `core/arch/*`, `core/embedded/*` | 18 | 4,610 | Target/bare-metal hardware interfaces |
| `core/encoding/{binary,hex,base64,base32}` | 4 | 1,304 | Wire-level binary and ASCII encodings |
| `core/net/url` | 1 | 371 | Shared URL parser |
| `std/fs`, `std/fs/watch`, `std/os/*`, `std/process/*`, `std/console`, `std/terminal`, `std/dynlib/*` | 20 | 11,384 | Core OS/syscall/process abstractions |
| `std/event`, `std/fiber`, `std/sync/*`, `std/thread/*`, `std/time/*`, `std/profile`, `std/testing`, `std/crypto/random` | 12 | 7,154 | Concurrency, scheduling, CSPRNG, testing |
| `std/net`, `std/net/socket`, `std/net/dns` | 3 | 2,184 | Core OS networking |

**Tier 1 total:** 99 packages, ~48,331 LOC.

---

### Tier 2 — Maintenance-Frozen Batteries (Bugfixes & Verification Only — No New Features)

Shipped packages with meaningful existing tests and downstream use, where expanding scope further creates
disproportionate maintenance or security risk. **Policy:** fix bugs, harden fuzz/vector/differential
verification, and document clear boundaries (including when to prefer `vendor/`). Do **not** add new
ciphers, protocol versions, or format dialects.

| Family | Packages | LOC | Boundary & vendor alternative |
| --- | ---: | ---: | --- |
| `core/crypto/*` | 21 | 7,809 | **Unaudited pure-Dyn.** Keep constant-time traces (`tests/crypto-ct.py`), Wycheproof/adversarial tests, and fuzzing. Recommend `vendor/openssl/crypto` for compliance/audited production use. |
| `std/net/tls` | 1 | 2,587 | **Unaudited pure-Dyn RFC 8446 TLS 1.3.** Great for zero-dependency tools, tests, and bootstrapping; recommend `vendor/openssl/tls` for security-critical production workloads. |
| `std/net/http`, `std/net/http/session`, `std/net/websocket`, `core/net/http/{hpack,qpack}` | 5 | 6,328 | Keep HTTP/1.1 + HTTP/2 client/server stable; keep TLS pluggable via `TlsTransport` (`vendor/openssl/tls`). |
| `std/net/http/evented`, `std/net/http/evented/tls` | 2 | 5,795 | HTTP/3 & QUIC remain `Experimental:` ([stability](../guide/stability.md)); production TLS already delegates to `vendor/openssl/tls`. |
| `core/encoding/{json,json/scan,csv}` | 3 | 2,984 | Everyday data interchange; bugfixes/fuzzing only. |
| `core/compress/{deflate,gzip}`, `core/archive/{tar,zip}` | 4 | 2,490 | Basic zero-dep archive/compression; heavy/high-throughput workloads should use `vendor/zstd`, `vendor/lz4`, `vendor/archive`. |
| `core/text/{regex,diff,scanner,position}` | 4 | 1,258 | Core text utilities; heavy regex workloads have `vendor/pcre2`. |
| `core/semver` | 1 | 213 | Used by package tooling (`dyn get`). |

**Tier 2 total:** 41 packages, ~29,464 LOC.

---

### Tier 3 — Package / Vendor Extraction Candidates (Before 1.0)

Domain-specific libraries that do not need compiler-coupled release cadences. Moving these out of the
compiler SDK into versioned `dyn get` packages (using `src/removed_modules.inc` + `dyn fix` mechanical
migrations per [stability](../guide/stability.md#moving-std-modules)) would cut `core/` + `std/` by
**~20.7k LOC (21%)** and **41 packages** without losing functionality.

| Family | Packages | LOC | Recommended destination |
| --- | ---: | ---: | --- |
| `core/ui`, `core/ui/{box,font,software}` | 4 | 4,610 | External UI package (alongside `vendor/window`, `vendor/ui`, `vendor/sdl3`, `vendor/microui`) |
| `core/font`, `std/font/system` | 2 | 1,205 | External font/text package (or `vendor/freetype` + `vendor/harfbuzz`) |
| `core/image/*`, `core/audio/wav` | 9 | 2,204 | External media packages (`vendor/stb`, `vendor/sdl3/image`, `vendor/miniaudio` already exist) |
| `std/db/postgres`, `std/db/redis` | 2 | 2,510 | Versioned DB packages alongside `dyn-orm/` (with pluggable `TlsTransport` for OpenSSL) |
| `core/encoding/{xml,toml,cbor,msgpack,protobuf,mdesk,jsonrpc,ini,cobs}` | 9 | 6,333 | Versioned `dyn get` encoding packages |
| `core/text/{layout,fuzzy,edit,template}`, `core/html` | 5 | 1,125 | External editor/web packages |
| `core/sim`, `core/observe`, `core/control`, `core/grid`, `core/net/grpc` | 5 | 1,871 | Domain packages (simulation, robotics/PID, telemetry, gRPC) |
| `std/browser/*` | 7 | 700 | Keep marked `Experimental:` until `wasm32-browser` leaves experimental status |

**Tier 3 total:** 43 packages, ~20,558 LOC. (99 + 41 + 43 = 183 packages total.)

---

## Immediate policy rules

1. **No new top-level `core/` or `std/` families before 1.0** without an explicit decision recorded in
   [decisions.md](decisions.md). New domain libraries start as `dyn get` packages or `vendor/` bindings.
2. **Pluggable audited TLS across every TLS-speaking stdlib client:** `std/net/http`, `std/db/postgres`,
   and `std/db/redis` all expose a uniform `TlsTransport` / `TlsDialFn` seam so applications can plug in
   `vendor/openssl/tls` (or any audited C TLS provider) without linking OpenSSL into programs that do not use it.
3. **Qualification gap to close next:** `vendor/` bindings (starting with `vendor/openssl/tls`) are
   currently qualified on Linux x86-64 only ([vendor.md](../guide/vendor.md)); extending audited TLS
   provider support to macOS and Windows removes the last reason a production app would be forced onto
   unaudited pure-Dyn TLS on desktop platforms.
4. **Verification budget priority:** Spend engineering and CI time on (a) compiler/SSA/backend soundness
   (differential testing, fuzzing, ASan/UBSan, Tier-1 native runners), (b) adversarial crypto/TLS test
   suites (Wycheproof vectors, TLS state-machine attacks, constant-time traces), and (c) stage-0
   self-hosting — not on adding more stdlib modules.
