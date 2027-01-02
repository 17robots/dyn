# Standard library

Every std package is ordinary Dyn source shipped with the SDK. The source is the
API reference: `dyn docs core/strings` (or short names like `dyn docs strings`,
`dyn docs json`, `dyn docs pool`) prints a module's public declarations and
their contracts, and `--json` gives the same as JSON. If you guess the wrong
layer (`use "std/json"`) or omit a `use` line (`console.println(...)`),
`dyn check` points to the exact SDK path and `dyn fix` / `dyn lsp`
can insert or rewrite the import automatically.
[The std index](std-index.md) lists every public declaration in one page, one line each, so a
search for a word finds the function that does it.

## Find a module by task

| Need | Module | Notes |
| --- | --- | --- |
| Print & read console I/O | `std/console` | `println`, `eprintln`, `print`, `read_line`, `read_all` |
| Format into a buffer / writer | `core/fmt` | Allocation-free formatting |
| Byte search, trim, lines, ASCII case | `core/bytes` | Allocation-free slice ops (`lines`, `fields`, `find_byte`, `trim`) |
| Parse numbers from text | `core/parse` | `parse.value<T>`; every integer in a line with `parse.integers` |
| Allocate/split/join/build strings | `core/strings` | Region-backed `Builder`, `format`, `split`, `join` |
| Regions, dynamic arrays, maps & sets | Built-in (`region`, `[..]T`, `map[K]V`) | Lexical `region`, `mem: region`, `#alloc`, `#alloc_many`, `#push`, `#get`, `#set`, `core/mem` |
| Priority queues, pools, chunk lists, chains | `core/container/{pqueue,pool,chunk,chain}` | `pqueue.make(less)`, `pool.make`, `chunk.List`, `chain.slots` |
| Intrusive lists, rings, slot maps | `core/container/{list,ring,slot_map}` | Zero-allocation containers (`*T!` pops and lookups) |
| Character grids from text | `core/grid` | `grid.view(text)`, `Point`, `Steps4`/`Steps8`, `get_or`, `find` |
| JSON, TOML, CSV, XML | `core/encoding/{json,toml,xml,csv}` | Streaming JSON scanner in `core/encoding/json/scan` |
| Regular expressions & diffs | `core/text/regex`, `core/text/diff` | Region-backed (`in region`) |
| CLI flags | `core/flags` | Typed flag parsing |
| Files, paths, watching | `std/fs`, `core/path`, `std/fs/watch` | `read_all`, `write_all`, `copy_file_in`, `remove_tree_in`, `path.stem` |
| Processes, cwd, PTYs, terminal | `std/process`, `std/process/pty`, `std/terminal` | `start`, `current_directory`, `set_current_directory`, `spawn`, `exit` |
| HTTP, TLS 1.3, WebSockets, URLs | `std/net/http`, `std/net/tls`, `std/net/websocket`, `core/net/url` | Evented HTTP/1.1 & HTTP/2, pure-Dyn TLS 1.3 (`vendor/openssl/tls` adapts OpenSSL) |
| Databases (Postgres, Redis, SQLite) | `std/db/{postgres,redis}`, `vendor/sqlite` | Pure-Dyn Postgres & Redis clients in `std/`; SQLite C binding in `vendor/` |
| Hashing & crypto | `core/crypto/{sha256,ed25519,aesgcm,pem}`, `std/crypto/random` | Primitives in `core/`, OS entropy in `std/` |
| Threads, fibers, atomics, sync, time | `std/thread`, `std/fiber`, `core/sync/atomic`, `std/sync`, `std/time` | Scoped threads, work-stealing fibers, locks, channels, clocks |
| Compression & archives | `core/compress/{gzip,deflate}`, `core/archive/{tar,zip}` | `tar` is zero-alloc; `zip`/`gzip` use the active `region` |
| Tests & temporary dirs | `std/testing` | Used with `dyn test` (`temporary_directory`, `remove_temporary_in`) |

## Conventions

- **No hidden allocation.** A function that allocates declares `in region` or
  takes a caller slice. Region allocations panic when exhausted; a caller slice
  that is too short fails with `io.IoErr.Capacity`, and the function's comment
  says how large it must be. See [memory](memory.md) and
  [buffer contracts](buffer-contracts.md).
- **Borrowing is the default.** Returned slices borrow the input, the caller's
  buffer or the active `region`, as each function's comment says. Reader-backed
  scanners return views that last until the next call.
- **Zero is initialization.** A zeroed data struct is a valid empty value:
  `process.Options{}` (inherit every stream), scanners given only their
  `source`, and empty `region`, `[..]T`, and `map[K]V` fields.
- **Failure is a return value.** Dyn has one error model: plain `T!E` enums
  and paren-free enum unions (`T!A | B`, `!A | B`; parentheses are optional).
  Small `T!E` values (<= 24 bytes on 64-bit targets) return in registers.
  `io.IoErr` covers the filesystem, processes and the network (one shared
  set of kinds, with `System(code)` keeping the system's code and
  `Library(code)` a native library's own code), and
  `parse.ParseErr` (`Invalid(offset)`, `TooLarge(offset)` or
  `Unsupported(offset)`) covers parsers and decoders.
  Callers use `try` to pass a failure on, `catch fallback` for a fallback value,
  and `catch err { ... }` to handle a failure in a block (for a value-returning
  call, the block exits with `return`, `fail`, `break`, `continue`, or `#panic`;
  there is no `break value`). See [idiomatic Dyn](idiomatic-dyn.md#errors-and-cleanup)
  for the rules. A module with failures of its own names them in an enum
  (`flags.ArgsErr`, `text_edits.EditErr`); a core-layer primitive such as a
  cipher fails with a bare `!`. Builders into fixed storage keep their first
  overflow and fail once at `finish`. Scanners and readers that fail stay
  failed.
  Predicates return `bool`. Iterators advance with `next(&it)` (or `next_entry`,
  `next_line`, etc.) returning `bool` (infallible) or `bool!E` (fallible),
  storing the current element in `it.item` and returning `false` at the end
  (`io.Reader` / `fs.File` EOF is still 0 bytes read). Pops and lookups in
  `core/container/{list,chain,slot_map,chunk}` return `*T!`. A lookup fails
  with `NotFound` when the value is missing;
  where a missing value is normal, an `X_or(..., fallback)` form returns the
  fallback and still fails on malformed input (`http.form_or`,
  `process.environment_or`).
- **Text (`str`) vs raw bytes (`[]const u8`).** Use `core/strings` for `str`
  work: both zero-allocation helpers (`contains`, `find`, `find_last`,
  `starts_with`, `ends_with`, `trim`, `strip_prefix`, `strip_suffix`,
  `glob_match`, `lines`, `fields`) and `in region` helpers (`split`, `join`,
  `format`, `replace`, `ascii_lower`, `ascii_upper`, `Builder`). Use
  `core/bytes` for binary `[]const u8` slices (`equal`, `find`, `find_byte`,
  ASCII byte classes and case folding). `core/parse` owns number parsing
  (`parse.value<T>(text)` and `parse.value_base<T>(text, base)`, both
  `T!parse.ParseErr`), and `core/text/scanner` reads lines and fields with
  line/column tracking. Every `find*` (and `sort.search`) returns `usize!`—a miss
  fails instead of returning a sentinel length: handle it with `try`,
  `strings.find(text, ",") catch text.len`, or `catch { ... }`.
- **Names say what happens to memory.** `in region` functions allocate in the
  caller's active region (`json.parse`, `strings.format`, `fs.read_all`).
  `open` and `close` acquire and give back an OS resource. `init(&x, ...)` fills
  storage the caller already has. A conversion names its result first, then its
  source: `X_from_Y`.
- **Callbacks are typed.** A function `f<C>` that calls back takes
  `fn(*C, ...)` and the matching `context: *C`, so the callback receives its
  own type. Only
  stored, type-erased seams (`io.Reader`, `io.Writer`, `thread.Spawner`) and
  C ABI boundaries keep `rawptr`.
- **Panics are for bugs.** Broken invariants, out-of-bounds access and
  exhausted regions panic. There is no recovery.
- **Native resources are explicit `nocopy` handles.** OS resource handles
  (`fs.File`, `fs.Directory`, `fs/watch.Watcher`, `net.Connection`,
  `net.Listener`, `process.Child`, `process.Pipe`, `event.Queue`,
  `event.Waker`, etc.) are `nocopy struct` values: borrow them with `&h`,
  move ownership with `#take(&h)`, and close them explicitly with `defer`.
  Exiting or clearing a region closes nothing.

## Layers

The SDK has two roots—`core/` and `std/`—plus `vendor/` for optional native
library bindings, and the first part of a module's import path names its root:
`use "core/bytes"`, `use "core/strings"`, `use "std/console"`, `use "std/fs"`.
There is no `heap/` layer.

- **`core/`**: OS-free and works on every target, including bare metal and
  embedded. Functions that allocate declare `in region` and use Dyn's built-in
  regions, `[..]T`, and `map[K]V`; functions without `in region` allocate
  nothing. Includes bytes, strings (`core/strings`), UTF-8/Unicode, hashing,
  crypto primitives, containers (`list`, `ring`, `slot_map`, `pqueue`, `pool`,
  `chunk`, `chain`), `core/io` streams and `IoErr`, `core/fmt` buffer
  formatting, `core/bufio`, `core/log`, `core/html`, `core/parse`, `core/path`,
  `core/flags`, `core/c`, `core/math`, encoders/decoders (`json`, `toml`, `xml`,
  `csv`, `cbor`, `msgpack`, `protobuf`, `hex`, `base32`, `base64`), compression
  and archives, images, fonts, and the portable UI core.
- **`std/`**: needs an operating system or browser: `std/console` (`print`,
  `println`, `stdin`, `stdout`, `stderr`), files (`std/fs`), sockets and HTTP
  (`std/net`), processes, threads, fibers, event queues, clocks, databases,
  browser bindings, and raw system bindings in `std/os/linux`, `std/os/macos`,
  `std/os/windows`, `std/os/wasi`, and `std/os/android`. Native C bindings live
  in `vendor/` with their Dyn facades (such as `vendor/openssl/tls`, `vendor/zstd`,
  and `vendor/sqlite`); `vendor/openssl/http` adapts `vendor/openssl/tls` for `std/net/http/evented`
  for evented HTTP/2 & HTTP/3 ALPN.

`core/` builds for every target, bare metal included, and never imports `std/`.
A family such as bytes/text can pair zero-allocation and `in region` modules:
`core/bytes` searches and compares without allocating, while `core/strings`
builds, formats and grows text in the active region. `tests/std-layers.py`
checks the layer boundary on `riscv64-none`, `riscv32-none`, and
`thumbv7em-none`. On bare metal, regions come from the memory between the
program image and the stack (see [bare metal](bare-metal.md)).

## Packages

### Bytes, text, containers and math

| Package | Purpose |
| --- | --- |
| `core/bytes` | Byte-slice operations, search, trimming, ASCII classes and case folding, and splitter, line and whitespace-field iterators |
| `core/bytes/search` | Prepared KMP search |
| `core/strings` | String (`str`) search, trimming, prefix/suffix, `glob_match`, `lines`/`fields` iterators (allocation-free), plus `in region` split, join, format, replace, ASCII case, `integers`, `Builder`, and string lists |
| `core/fmt` | Formatting into a bounded caller buffer: the template specs `{}` `{x}` `{X}` `{:N}` `{:<N}` `{:>N}` `{:0N}` `{:.P}` `{:N.P}` `{:08x}` (see [Format templates](language.md#format-templates)), structs and enums through `TypeInfo`, and shortest round-trip floats |
| `core/unicode`, `core/unicode/utf8`, `utf16` | Case folding, normalization, and grapheme, word and line segmentation; strict UTF-8 and UTF-16 |
| `core/text/scanner` | Line, field and delimiter scanner with line and column positions |
| `core/grid` | Equal-length lines of text as a grid of cells: `i32` points, side and corner steps, bounds-checked reads, `find` and per-cell indexes |
| `core/text/position` | Line/column positions in bytes, UTF-16 units or code points and the byte offsets they name, with LSP line breaks |
| `core/text/fuzzy` | Allocation-free fuzzy scoring with match positions, word-prefix and case-insensitive substring matching, for pickers and palettes |
| `core/text/diff` | Exact line diffs as insert, delete and change hunks: Myers within a caller's edit bound, memory from the active region |
| `core/text/regex` | Thompson-NFA regular expressions compiled into the active region; reusable workspace |
| `core/html`, `core/text/template` | HTML text escaping into bounded buffers; text templates, rendered as text or (`render_html`) escaping text and quoted attributes |
| `core/container/list` | Intrusive stacks, queues, doubly linked lists, trees and free lists (`*T!` pops) |
| `core/container/chain` | Intrusive chained hash tables (`*T!` lookups; use `core/hash` for SipHash-1-3) |
| `core/container/chunk` | Chunk lists that grow in the active region without copying or moving elements (`*T!` `at`) |
| `core/container/pool` | Owning generation-checked handle pools (fixed-capacity or zero-heap `make_in`, or explicitly grown via `reserve`) |
| `core/container/slot_map` | Generation handles into caller slot arrays (`*T!` `resolve`) |
| `core/container/pqueue` | Binary-heap priority queues backed by `[..]T` ordered by a `less` function |
| `core/container/ring` | Ring buffer of any element type over caller storage |
| `core/sort` | In-place sort and binary search for any ordered element type |
| `core/simd` | Portable 128-bit integer and floating-point lanes; supported O3 operations use SSE2/NEON |
| `core/math` | Scalar arithmetic, bit helpers, concrete vectors, matrices, quaternions and ranges |
| `core/math/big` | Region-backed arbitrary-precision integers: arithmetic, division, shifts, bases, bytes, `power_mod` and `gcd` |
| `core/hash` | Stable non-cryptographic hashes (FNV-1a, wyhash, SipHash-1-3), CRC-32 and checksums |
| `core/rand` | Deterministic caller-owned PRNG; not for cryptography |

### Encoding and formats

| Package | Purpose |
| --- | --- |
| `core/encoding/json` | Validation, region-backed mutable DOM parsing, queries, streaming writer, and `#typeof` reflection `marshal`/`unmarshal`/`write_value` |
| `core/encoding/jsonrpc` | Content-Length message framing (LSP and DAP base protocol): headers, and an incremental decoder with header and body limits |
| `core/encoding/csv` | RFC 4180 field scanner, stream scanners (read-ahead, or a record at a time in caller storage) and writer |
| `core/encoding/ini` | INI scanner and one-pass `parse` into the active region |
| `core/encoding/toml` | TOML 1.0 region-owned tree, queries and normalized writing |
| `core/encoding/xml` | XML document trees, event scanner, attributes, namespaces and writer |
| `core/encoding/mdesk` | Metadesk-style labeled trees with tags |
| `core/encoding/hex`, `base32`, `base64` | Codecs into caller buffers or active region that validate before writing |
| `core/encoding/binary` | Fixed-width endian and unsigned LEB128 encoding |
| `core/semver` | Semantic Versioning 2.0 values |
| `core/compress/deflate`, `gzip` | DEFLATE encode (zlib-level sizes) and decode, gzip members; zstd compress and decompress is the `vendor/zstd` facade over libzstd |
| `core/archive/tar`, `core/archive/zip` | TAR (ustar, PAX, GNU) and ZIP reading |
| `core/image` | The decoded `Image` every codec returns, strided pixel views and RGBA color |
| `core/image/png`, `qoi` | PNG and QOI encode and decode, with caller RGBA storage |
| `core/image/bmp`, `tga`, `gif`, `jpeg` | BMP/TGA read-write, first-frame GIF and baseline JPEG decode |

#### Reading JSON

`json.parse(text)` (`in region`) returns the root `*const json.Value` or fails with
`parse.ParseErr`. `json.get<T>(object, key)` reads one member as an integer type, `f32`,
`f64`, `bool`, `str`, `[]const u8` or `*const json.Value`, and fails with `NotFound`
when it is missing or null, so `catch` gives an optional member its default.
`json.as<T>(value)` reads a value itself by the same rules, and `json.kind`
says what a value is.

Objects and arrays are linked lists of their children: start at `value.first`
and follow `next` until `nil`. An object member carries its name in `key`; an
array element has an empty key. `json.at(array, i)` and `json.count(value)`
also exist, but each walks the list, so loop with `first`/`next`:

```dyn
use "core/encoding/json"
use "std/console"

fn main() {
  region {
    source: str = `{"name": "ada", "scores": [90, 85, 77], "admin": true}`
    root := json.parse(source) catch {
      console.eprintln("not valid JSON")
      return
    }
    member := root.first
    for member != nil {
      console.println("{}: {}", member.key, json.kind(member))
      member = member.next
    }
    total: i64 = 0
    score := json.object_get(root, "scores").first
    for score != nil {
      total += json.as<i64>(score) catch 0
      score = score.next
    }
    name := json.get<str>(root, "name") catch "anonymous"
    console.println("{} scored {}", name, total)
  }
}
```

This prints `name: String`, `scores: Array`, `admin: Bool` and
`ada scored 252`. A lookup that misses returns the read-only `json.Nil` stub
(kind `Missing`), so `json.object_get(root, "absent").first` is `nil` and the
loop simply does not run.

### Operating system

| Package | Purpose |
| --- | --- |
| `core/io` | `Reader`/`Writer` callbacks, `Cursor`, `buffer_writer`, `print_to`, `copy` and `IoErr` |
| `std/console` | Standard streams (`stdin`, `stdout`, `stderr`) and `print`/`println`/`eprint`/`eprintln` |
| `core/bufio` | Buffered readers and writers over caller storage |
| `std/fs` | Files, directories, metadata, `exists`, links, permissions, private files, atomic writes, clones, locks, read-only mappings, and `Root` for files named from outside the program |
| `std/fs`, `std/fs/watch` | Files, directories, metadata, `fs.Root` (with kernel-enforced `openat2` on Linux), and filesystem watch events |
| `std/fs/watch` | File watching: inotify, kqueue or ReadDirectoryChangesW |
| `core/path` | Lexical slash-separated paths |
| `core/flags` | Typed command-line flag parsing |
| `std/process` | Spawn, capture, process trees, nonblocking pipes, PATH lookup, shell and Windows quoting, environment and arguments (no spawning on iOS) |
| `std/process/pty` | Pseudo-terminals: a child on a terminal this program reads, types into and resizes; POSIX ptys and Windows ConPTY (not iOS) |
| `std/process/signal` | Interrupt, terminate, hangup, window-change, suspend and continue signals as queued events, read with `poll` or `wait`; `stop_job` for job control |
| `std/thread`, `std/sync` | Region-backed thread handles, scopes that join every thread (auto-uses libc pthreads when libc is linked on Linux); portable synchronization and bounded channels |
| `std/thread/posix` | Explicit POSIX pthread spawner (`posix.spawner()`) and handles; on Linux `std/thread` already switches to pthreads automatically whenever libc is linked |
| `std/thread/pool` | Fixed worker pool over a bounded region-backed queue with typed `submit`, and wait groups |
| `std/fiber` | Multi-threaded stackful fibers on Linux, macOS and Windows: `resume`/`yield_now`, guarded stacks, per-thread panic hooks, isolated fibers whose panics stop only the fiber |
| `std/sync/cache` | Per-worker copies of shared data: writers call `changed`, each worker rebuilds when `stale` says so |
| `std/time` | Monotonic and realtime clocks, durations, deadlines, calendar dates and UTC ISO-8601 |
| `std/time/zone` | Time zones from TZif files, POSIX rules or the Windows zone; local time, strftime-style formatting and RFC 3339 |
| `std/terminal` | Raw mode, terminal size, key decoding, virtual-terminal sequences on Windows, and full-screen sessions: alternate screen, bracketed paste, mouse and kitty keyboard modes, suspend to the shell and restore on a crash |
| `std/dynlib` | Dynamic library loading (on Linux, link libc explicitly) |
| `std/os/linux`, `macos`, `macos/objc`, `unix`, `windows`, `wasi` | Platform services, including the macOS Objective-C runtime bridge (`std/os/macos/objc`), WASI Preview 1 and a Preview 2-shaped interface (both in `std/os/wasi`), and POSIX startup; prefer the portable packages above |
| `core/parse` | Allocation-free number and bool parsing, and the shared failures for parsers, decoders and stream decoders |
| `core/c` | C ABI scalar aliases and C-string helpers |

### Networking and crypto

| Package | Purpose |
| --- | --- |
| `std/font/system` | System and explicit-directory TrueType discovery, owned family/style metadata, weight/slant matching, defaults and cmap fallback; no fontconfig dependency |
| `core/font` | TrueType simple/composite rasterizer and atlas packing |
| `core/ui` | Immediate-mode buttons, checkboxes, integer sliders and region-owned draw commands |
| `core/ui/box` | Box-model UI: keyed boxes, semantic layout, custom rendering, animation, UTF-8 selection/editing, keyboard focus, tabs, menus, tooltips, splitters, scrolling and virtual lists |
| `core/ui/software` | RGBA software rendering with caller-provided bitmap glyphs |
| `core/ui/font` | TrueType glyphs for `core/ui`: software renderer fonts from a face or atlas, a layout font, and laid-out labels |
| `core/text/layout` | Unicode line layout and Latin pair kerning |
| `core/embedded/uart`, `timer`, `interrupt`, `mmio` | Polling UART, CLINT/SysTick, bare-metal critical sections and device register access |
| `core/audio/wav` | PCM and IEEE floating-point WAVE decoding and encoding |
| `core/image/pnm` | Plain/binary PPM and PGM decoding and binary encoding |
| `core/encoding/protobuf`, `msgpack`, `cbor` | Borrowed streaming tokens and region-owned wire encoders |
| `std/event` | Portable readiness queues: epoll, kqueue, WSAPoll, and Windows IOCP, with `std/fiber` scheduler integration |
| `std/net` | Stream `Listener` and `Connection` values (`nocopy struct`) over TCP (IPv4, IPv6) and Unix sockets |
| `std/net/socket` | Socket descriptors, addresses, options, UDP, IPv4 multicast and polling; readiness queues are `std/event` |
| `std/net/dns` | DNS queries into caller storage |
| `std/net/http`, `http/evented`, `http/session` | HTTP/1 client (with keep-alive pooling, redirects, and pure-Dyn `https://`), protocol core, typed router, cookies, static assets, pages, multipart, SSE and rate limits; the event-loop server (epoll/kqueue) with thread-pool jobs, streams, WebSockets, HTTP/2 and HTTP/3; and cookie sessions with a per-worker cache. See [web apps](web-apps.md) |
| `std/net/websocket` | RFC 6455 handshake and frame codec |
| `core/net/url` | URL parsing and component encoding |
| `std/net/tls` | Pure-Dyn RFC 8446 TLS 1.3 client and server (`AES_256_GCM_SHA384` and `CHACHA20_POLY1305_SHA256`, X25519, Ed25519/P-256/RSA, no C dependencies); OpenSSL 3 interop lives in `vendor/openssl/tls` |
| `std/db/redis`, `std/db/postgres` | Pure-Dyn RESP2/RESP3 Redis client and PostgreSQL v3.0 wire-protocol client (simple/extended query, SCRAM-SHA-256, TLS, pooling) |
| `std/browser`, `browser/websocket`, `browser/webgl`, `browser/audio` | Browser DOM, dynamic listener tables, timers, fetch, canvas, WebSocket, WebGL2, and WebAudio bindings for `wasm32-browser` |
| `core/crypto/sha256`, `sha512`, `blake2b`, `hmac`, `kdf`, `password` | SHA-256 and SHA-512, BLAKE2b, HMAC-SHA-256 with prepared keys, HKDF, PBKDF2 and Argon2id |
| `core/crypto/aead`, `core/crypto/chacha20` | AES-256-GCM and ChaCha20-Poly1305 into the active region, chosen by `aead.Cipher`; the ChaCha20 stream cipher |
| `core/crypto/aesgcm`, `chacha20poly1305`, `poly1305` | Native caller-storage AEAD and one-time authentication |
| `core/crypto/x25519`, `ed25519`, `p256` | Native X25519, Ed25519 and deterministic ECDSA P-256 |
| `core/crypto/der`, `core/crypto/pem`, `core/crypto/x509` | Borrowed DER and PEM, certificate envelopes and explicit native trust-path validation |
| `core/crypto/core` | Constant-time comparison and the AEAD argument checks the crypto modules share |
| `std/crypto/random` | OS entropy |

### Tooling

| Package | Purpose |
| --- | --- |
| `std/testing` | Expectations, benchmarks, temporary paths, property checks with shrinking, mutation fuzzing and structured fuzz input |
| `std/profile` | Monotonic spans recorded into caller storage: how long named work took |
| `core/observe` | Optional allocation-free event log for file capabilities and application code: what happened to which resource, with no clock, so it works in core |
| `core/log` | Logging to an explicit writer |
| `core/reflect` | Categories over `#typeof` metadata |

## Platforms

Linux x86-64 has the broadest coverage, with Linux AArch64, macOS AArch64 and
Windows x86-64 close behind. Threads, sync, processes and file watching work on
all four, and so do `std/terminal` and `std/dynlib`. `std/fs` has one interface on
Linux, macOS and Windows; where a system cannot do the same thing, the function's
comment says what it does there. On Windows,
`std/terminal` uses console modes and `std/dynlib` reports `GetLastError`
codes instead of loader messages. On WASI, `std/terminal` reports
`Unsupported` and only `key_decode` is useful. On wasm32, see
[WebAssembly](webassembly.md). Packages gated to a platform say so with
`#target` at the top of their files.

## Vendor packages

Optional bindings to native libraries live under `vendor/`. Importing one adds
its native dependency, and each package documents its supported subset. See
[vendor packages](vendor.md).

## Math conventions

`core/math` uses concrete `Vec2`, `Vec3`, `Vec4` (f32) and `Vec2i` (i32)
structs. Functions use type prefixes such as `vec3_dot` and `vec3_normalize`.
Vector multiplication is componentwise; matrix multiplication composes
transforms. Finite vector normalization widens its intermediate arithmetic to
f64. Zero normalization returns a zero vector. Integer vector arithmetic is
checked, including intermediate dot products.

`Mat3` and `Mat4` store columns and multiply column vectors; the right operand
is applied first. Mat3 transforms are homogeneous 2D transforms. Rotations use
radians and a right-handed convention. Cameras look down −Z; projection depth
maps the near plane to −1 and the far plane to +1. Inverses and degenerate
constructors (a singular matrix, a zero axis) return the zero value. Inversion uses
partial pivoting and does not guarantee a useful answer for ill-conditioned
matrices. Quaternions store `x, y, z, w`.

`Rng1u64`, `Rng1i64`, `Rng1f32`, `Rng2f32` and `Rng2i32` are half-open
ranges: `min` is included and `max` is excluded. Equal endpoints are empty;
rectangles are empty when either dimension is zero. Endpoints must be ordered
and must not be NaN. Overlap excludes touching edges. Union treats empty
ranges as identities. Range clamp uses the closed endpoint interval, so its
result can equal `max`. Integer centers round toward the lower endpoint;
integer dimensions and padding panic if their result cannot be represented.

The floating-point implementation has sampled host and RV32/Thumb execution
tests. It assumes round to
nearest, ties to even, and requires no host libm at runtime. Sampled comparisons
with host libm are not a global accuracy proof. Direct calls to trusted SDK math leaves use native instructions when the target permits them. Square root uses hardware FP on hard-float targets; copy-sign uses integer bits. AArch64 also lowers floor, ceil, truncation, ties-away rounding and fused FMA. RV32/RV64 and Thumb hard-float lower fused FMA. On x86, `--cpu native` enables SSE4.1 rounding and FMA only when CPU and OS support are present. Generic x86 and soft-float keep portable fallbacks where needed. Wasm lowers square root, floor, ceil, truncation and copy-sign; its nearest instruction does not implement ties-away round. Address-taken functions retain ordinary callable bodies.

### Multicast and local streams

`net.listen_tcp_ipv6` and `connect_tcp_ipv6` use the same `nocopy struct` `Listener`
and `Connection` handles as IPv4 (pass `&h`, move with `#take(&h)`, close with `defer`). `listen_unix` and `connect_unix` accept
`socket.unix(path)`; empty, oversized and embedded-NUL paths are invalid. The
caller removes the filesystem socket path after closing its listener. Windows
requires OS support for AF_UNIX.

For IPv4 UDP multicast, call `socket.multicast_join_ipv4` with network-order group
and interface octets; an all-zero interface selects the system default.
`multicast_interface_ipv4` selects the outgoing interface, `multicast_ttl_ipv4`
sets its TTL, and `multicast_leave_ipv4` drops membership. The loop option
controls outgoing loopback on POSIX and receipt on Windows, matching the native
socket semantics. Multicast delivery still depends on interface configuration.

### Readiness queues

`event.open(capacity)` (`in region`) creates a single-owner, single-thread `nocopy struct` `Queue` with
caller-owned registration storage (pass `&queue` and close with `defer event.close(&queue)`; `event.Waker` is likewise `nocopy`). Add nonblocking socket descriptors with
`event.add(queue, descriptor, event.Readable | event.Writable, token)`, change
interests with `modify`, and remove them before closing or reusing descriptors.
The queue does not own registered sockets. Unix descriptors supported by the
native backend may also be registered; Windows accepts sockets only.

`event.wait(queue, milliseconds)` (`in region`) returns region-owned events carrying
the descriptor, caller token, and readiness/error/hangup flags. Run each wait in an
inner `region scratch { ... }` so per-batch events are reclaimed every iteration. Zero timeout polls; negative waits
indefinitely. Interrupted finite waits preserve the original deadline. Readiness
is level triggered and may become stale before an I/O call. macOS can return
separate read and write events for one descriptor. Native control failures
poison the queue because a multi-filter update can partially succeed: close and
rebuild it. Validation errors do not poison it. Close is idempotent.

Linux uses epoll, macOS uses kqueue, and Windows uses WSAPoll. Windows waits
scan the registered sockets; this is not an IOCP operation-completion API.
Timeouts let a caller run timers between batches; callbacks, timer scheduling,
GUI message pumping and cross-thread wakeups remain application responsibilities.

### Threads, channels and fibers

Five rules keep threads from reaching the same memory by accident, as the
[four memory rules](memory.md#four-rules) do for one thread:

1. **A thread ends in the scope that starts it.** Join before the function
   returns, so everything the caller owns is still there for the whole run.
2. **Split the work.** Each thread gets its own part, its own output slot and
   its own `region`; read the results after the join.
3. **Move rather than share.** A channel carries plain values, or a `nocopy`
   owner such as a struct owning a `mem: region` sent with `#take`; once sent it is the
   receiver's.
4. **Reading is fine** while nobody writes the data until the join.
5. **Lock only what is left,** with the lock next to its data.

`thread.parallel_for(count, &shared, body)` runs `body(shared, start, end)` over one
part of `0..count` per core, requiring `S #meta(sync_check.Sync)` on `shared` (`*const S`), and joins
them all before it returns. `thread.parallel_for_slice(items, &shared, body)` hands
each core its own disjoint sub-slice `[]T` (`T #meta(sync_check.Send)`, `S #meta(sync_check.Sync)`) with zero locking
inside the loop. For shared mutable state, `sync.Locked<T>` keeps a value
behind its mutex, so it is reachable only through `sync.acquire`:

```dyn
hits := sync.locked<u64>(0)
count := sync.acquire(&hits)
defer sync.release(&hits)
count.* += 1
```

`sync.Mutex` stays as the building block for `Locked` and condition waits.

`thread.scope()` collects the threads that `thread.scope_spawn` (`C #meta(sync_check.Send)`, moves `job` by value)
or `thread.scope_spawn_shared` (`S #meta(sync_check.Sync)`, shares `*const S`) starts (`in region`),
and `thread.scope_join` waits for all of them. Defer the join right after
making the scope: it then also runs when `try` or `fail` leaves early, so
shared `Sync` contexts can live on the caller's stack.

```dyn
scope := thread.scope()
defer thread.scope_join(&scope)
try thread.scope_spawn(&scope, work, job, thread.SpawnOptions{ stack_size: 65536 })
```

`sync.channel<T>(capacity)` (`in region`) makes a bounded queue whose storage all
comes from the active region. Values move through it: `T` is plain data, or `nocopy`,
sent as `sync.send(c, #take(&owner))` so the sender no longer has it. A `T`
that holds other pointers, such as text, needs `sync.channel_borrowing`, which
says both threads may reach what it points to. `send` waits while it is full and `receive` while it is
empty; `try_send(c, value)` and `try_receive(c, &value)` never wait and return
`false` instead. After `close` (which may be called more than once), `send`
and `try_send` fail with `.Closed` at once, and `receive` returns the values
still queued before it fails with `.Closed`, the one `sync.ChannelErr`. A nil channel panics.

```dyn
done := sync.channel<Page>(4)
sync.send(done, #take(&page)) catch {}
ready := sync.receive(done) catch { return }
```

Pick the narrowest primitive that fits (in multi-threaded programs, non-`#file(raw)`
code requires mutable globals to be `Sync` or `thread_local`, and `dyn test --strict`
runs under `--race`):

| Workload | Reach for |
| --- | --- |
| Split a slice or loop across CPU cores | `thread.parallel_for_slice` / `thread.parallel_for` |
| Move variable-sized results or `mem: region` owners across threads | `sync.channel<T>` + `#take` (sleeps when empty/full) |
| One independent scalar counter or stop flag | `core/sync/atomic` (not for multi-field invariants) |
| Shared struct, collection, or multi-field state | `sync.Locked<T>` (`acquire` + `defer release`) |
| Many short jobs on reusable OS workers | `std/thread/pool` (`pool.open` / `pool.submit`) |
| Manual lock-free / custom-synchronized threads (`#file(raw)`) | `thread.spawn_raw`, `thread.scope_spawn_raw`, `pool.submit_raw` |

`pool.submit(pool, work, &shared)` queues `work(shared)` with zero allocation for
any `S #meta(sync_check.Sync)` (`work: fn(*const S)`); it returns false when the queue is full or
the pool is stopping. Manual `#file(raw)` callers can use `pool.submit_raw(pool, work, rawptr)`.

`std/fiber` runs functions on stacks of their own. `fiber.alloc(size, work, &context)` (`in region`)
makes a suspended fiber; `fiber.resume` runs it until
it calls `fiber.yield_now`, finishes or panics, and returns its state.
Fibers run only inside `resume`, on the resuming thread. A fiber made with
`alloc_isolated` (or run by `fiber.run_isolated`) does not stop the process
when it panics: `resume` returns `Panicked`, and `panic_message` keeps the
text. The panic does not run the fiber's defers. One thread at a time uses
fibers.

Fibers work the same on Linux (x86-64, AArch64, RISC-V), macOS (x86-64,
AArch64) and Windows (x86-64, AArch64). Each stack is its own mapping with
`fiber.StackGuard` (64 KiB) below it, so an overflow faults instead of
writing over other memory, and a debug build then prints `memory fault` and
a trace and exits with 101. On Linux and macOS the guard is no access and
the report runs on the signal stack. On Windows the guard is laid out as
below a thread's stack: a guard page, then reserve that Windows grows the
stack into, the last 32 KiB of which it keeps free while the fiber runs, so
the stack overflow exception is raised with a stack to report on (a release
build ends with `STATUS_STACK_OVERFLOW`, as a thread does). On Windows the
stack is committed up front, which counts against the commit limit but
takes memory only where touched. A switch saves the platform's callee-saved
registers: on Windows also `xmm6` to `xmm15` (x86-64) or `d8` to `d15`
(AArch64), and the thread's stack bounds and guaranteed stack bytes in the
TEB, which Windows reads when it handles an exception. A resume and a yield cost
6.6 ns each on x86-64 Linux and 8.7 ns on x86-64 Windows (under Wine, which
runs the code natively). The macOS switch is the same machine code as the
Linux one for each architecture; it is checked by comparing the two, not
yet run on a Mac.

### Portable lanes

`core/simd` provides `U8x16`, `I8x16`, `U16x8`, `I16x8`, `U32x4`, `I32x4`,
`U64x2`, `I64x2`, `F32x4` and `F64x2`. Each is a 16-byte array alias with
ordinary element alignment and indexing. Functions use the lane type as a
prefix, for example `u32x4_add(a, b)`, `u32x4_splat(value)`, `u32x4_load(slice)`
and `u32x4_store(slice, value)`. Loads and stores require a full lane value's
worth of elements, panic on short slices, and leave any trailing elements alone.

Integer add, subtract and multiply wrap independently per element in every
build mode. Integer and/or/xor operate on bits. Equality returns all-one or
zero masks per element; select takes bits from its first input where the mask
is one and from its second input otherwise. Float add/subtract/multiply/divide
use ordinary scalar float semantics.

At O3, supported 32/64-bit integer add/subtract and bitwise loops use SSE2 on
x86-64 or NEON on ARM64. Other operations and targets retain scalar code;
float lanes do not currently promise hardware SIMD. These values are not native
vector ABI types and must not be passed to C functions expecting vector types.

`core/simd` is the one spelling of vectors. The lowercase names `u8x16` …
`f64x2` are reserved for built-in vector types that may come later; if they do,
`U32x4` becomes an alias of `u32x4` and the `u32x4_*` functions stay, so code
written against `core/simd` keeps building.

### Immediate-mode UI

`core/ui` is a portable UI core with no window system or native library dependency.
Construct `ui.Context{ style: ui.DefaultStyle }` once, then call `begin`, submit widgets, and call `end`
for each frame. The application supplies integer rectangle bounds and stable,
nonzero widget IDs; IDs must be unique within a frame. `button`, `checkbox` and
`slider` return responses containing activation, focus, hover, capture and change
flags. Checkboxes and sliders update caller-owned values. Disabled widgets do
not accept input. Sliders normalize enabled values into the supplied inclusive
range, which must have distinct ordered endpoints.

`Input` contains pointer coordinates and the current left-button state. Press
and release edges are derived from consecutive frames; explicit `pressed` and
`released` fields also preserve a complete click arriving between frames.
Pointer capture persists while dragging, and release activates a button only
inside its visible rectangle. A release without capture does not activate it.
Tab advances focus in submission order, `activate` triggers a focused button or
checkbox, and `left`/`right` adjust a focused slider. Window hosts supply these
logical input events, including any desired keyboard repeat. Missing or disabled
widgets lose focus and capture. Overlapping widgets give pointer priority to the
first submitted widget. Submit non-overlapping controls when visual stacking
would otherwise imply a different order.

The frame region owns command nodes and copies of label text. `first` and `next`
iterate the list until `Kind.None`; misses return `nil_command`. Render only
after `end` and before clearing or exiting the frame region. Keep the context and application
state outside that region. `begin` discards the old list. Building outside a frame,
starting a second frame, reading an unfinished list, or using ID zero panics in
both debug and release. `push_clip` returns the previous clip; pass it to
`pop_clip` to restore it. Each command snapshots its clip and color.

`core/ui/software` renders this list into caller-owned straight-alpha RGBA bytes.
A surface provides width, height and byte stride; its pixel slice must contain
all full row strides, including padding. The renderer clips to the surface and
the command bounds and performs source-over alpha blending. A caller-provided
`Font` callback returns alpha-coverage glyphs, offsets and advances for Unicode
code points. Invalid UTF-8 is replaced with U+FFFD. Glyph coverage may borrow
scratch storage until the next callback. Text supports newlines and clipping;
font loading, wrapping, kerning and shaping are separate work. Invalid surface,
font or glyph data returns `InvalidInput`; a glyph error can leave earlier draws
visible because rendering modifies the surface in place.

The [headless example](../../tests/ui-demo/main.dyn) demonstrates controls,
keyboard-capable state, bitmap text and PNG output. From the compiler directory:

```sh
build/dyn-release build tests/ui-demo --release --output build/ui-demo
(cd build && ./ui-demo)
```

The example writes `build/ui-demo.png`. Its small bitmap alphabet belongs to the
example; it is not a built-in std font. Native windows, OpenGL/Vulkan backends and general text layout remain planned.
TrueType font support is described below.

### TrueType fonts and atlases

`font.open(bytes)` reads one SFNT TrueType face. The returned face borrows the
bytes, which must remain immutable and alive. Unicode cmap formats 4 and 12,
short/long loca, horizontal metrics and simple/composite quadratic glyf outlines are
supported. `glyph_index` returns glyph zero on a miss. `raster(face,
index, pixels_per_em)` (`in region`) produces a region-owned alpha bitmap with horizontal
advance and baseline-relative offsets. It ignores hint instructions and uses
flattened quadratic curves with nonzero winding and 4x4 supersampling.

Composite glyphs support signed byte/word XY offsets, contour-point attachment,
uniform and independent-axis scale, full 2x2 transforms, nested components, and
component-selected horizontal metrics. Unspecified or conflicting offset-scaling
flags use the OpenType-recommended unscaled default. Hint programs and grid-fit
rounding are ignored. Phantom-point attachment returns `Unsupported`.
Component-selected metrics require a diagonal transform with nonnegative
horizontal scale; other transforms return `Unsupported` rather than an approximation. Cyclic graphs,
invalid component indices, contradictory transform flags and truncated records
return `InvalidInput`. Other OpenType features—collections, CFF, variable-instance
selection, hinting and complex-script shaping—remain unimplemented. Legacy horizontal
`kern` format 0 pair adjustments and Latin text layout are provided separately. A face can open successfully while an individual glyph returns `Unsupported` or
`InvalidInput`. Structural checks are not a complete font-conformance validator;
checksums are not verified. Parse errors use portable `kind`, native `error`
(zero for parser failures), and `offset` when known. Failed raster/atlas calls
reclaim their scratch allocations.

Rasterization accepts 1..256 pixels per em. Limits are 8,192 total leaf outline
points, 256 glyph nodes per expansion, 16 active glyph levels, transformed
coordinates/selected metrics within 1,048,576 design units in magnitude,
1,048,576 bitmap pixels, 4,096 per dimension, and 16,777,216 pixel-edge pairs
before supersampling. Larger work returns `Capacity`. Temporary storage includes
points, flags, accumulated component copies and up to 129 edges per point; it is
rewound before returning. Output reserves at most one extra row/column around
the initial bounds to allow component-selected metric origins to change fractional
pixel alignment; the returned slice contains only the actual bitmap pixels.
This CPU reference renderer favors portability and bounded storage over speed.

`font.atlas(face, codepoints, pixels_per_em, width, height)` (`in region`) shelf-packs
coverage into a caller-sized atlas with transparent padding. Codepoints must be
strictly increasing Unicode scalars; dimensions are 1..4096. The atlas also
caches glyph zero for lookup misses. `atlas_glyph` performs binary lookup and
returns that fallback, or `nil_glyph` for an empty atlas. Atlas bytes and glyph
records belong to the active region. Cached output does not borrow font bytes.

`ui/font.atlas_renderer(atlas)` adapts a stable atlas descriptor to the software
renderer without allocation or rasterization. The direct `Adapter` alternative
rasterizes on demand into its active region and keeps a sticky failure category;
the software renderer returns `InvalidInput` for that failed callback. Both use
hhea ascent/descent/line gap for baseline placement and newline spacing. Glyph
coverage permits unused padding after the last row to be omitted, so atlas
subregions do not require copied buffers.

The [TrueType UI example](../../tests/font-ui-demo/main.dyn) accepts a font and
output path. Font data is not bundled:

```sh
build/dyn-release build tests/font-ui-demo --release --output build/font-ui-demo
build/font-ui-demo /path/to/font.ttf build/font-ui-demo.png
```

The reader follows the OpenType [glyf](https://learn.microsoft.com/en-us/typography/opentype/spec/glyf),
[cmap](https://learn.microsoft.com/en-us/typography/opentype/spec/cmap),
[head](https://learn.microsoft.com/en-us/typography/opentype/spec/head),
[hhea](https://learn.microsoft.com/en-us/typography/opentype/spec/hhea) and
[hmtx](https://learn.microsoft.com/en-us/typography/opentype/spec/hmtx) specifications.


### Text layout and embedded helpers

`text/layout.build(source, font, options)` (`in region`) owns a text copy, positioned
glyphs and line records. NFC normalization is enabled by default; glyph/line byte
offsets refer to the returned text, not the original source. Layout preserves
grapheme clusters, uses Unicode line-break opportunities, handles mandatory
breaks, tabs and conditional soft hyphens, and supports left/center/right alignment.
Oversized words use emergency wrapping. Combining marks have zero advance; bidi,
GSUB/GPOS and complex-script shaping are not implemented. `ui/font.LayoutAdapter`
provides atlas advances and legacy TrueType pair kerning. `ui/font.label` snapshots
positioned glyph commands into the active UI frame region.

Embedded UART descriptors provide caller-selected register addresses, access
width and readiness polarity, including NS16550 and CMSDK defaults. Writes poll
without a timeout. The timer package provides coherent CLINT reads and safe split
compare writes, and SysTick periods from 2 through 2^24 ticks. CLINT helpers require
strongly ordered little-endian device I/O; they do not configure memory attributes.
Interrupt helpers preserve nested RISC-V MIE or Thumb PRIMASK state. Vector checks
validate only architectural minimum alignment; the board must enforce any larger
alignment required by its vector table. Thumb also exposes NVIC operations.

### Portable media and wire formats

`audio/wav.decode` returns owned interleaved f32 samples from PCM8/16/24/32 and
IEEE32/64 WAVE, including extensible PCM/IEEE headers. Encoding supports PCM8/16/24/32
and IEEE32, writing channel masks and float fact chunks when needed. Integer output
clamps and rounds finite samples; IEEE32 preserves raw floating-point bits. RF64,
RIFX and compressed formats return `Unsupported`.

`image/pnm.decode` reads P2/P3/P5/P6, scales 1..65535 sample ranges to 8-bit Gray/RGB,
and reports consumed bytes for concatenated raw images. Binary headers consume
exactly one raster delimiter: later whitespace and `#` bytes are pixels. Encoding
writes P5/P6 with Maxval 255. Transfer functions are preserved without conversion.

The protobuf, MessagePack and CBOR readers borrow their source and token payloads.
Their encoders own output in the active region. Input must remain alive during
encoding. Parse errors are sticky and include byte
offsets; encoding errors use token indexes. Nesting is bounded to 64 active frames.
Protobuf emits explicit group fields and supports fixed/varint/length-delimited
fields plus ZigZag helpers; schemas and generated code are outside this module.
MessagePack emits preorder tokens with array/map counts and opaque extensions,
including timestamps; text payloads preserve invalid UTF-8 bytes. CBOR emits End
only for indefinite containers/strings, validates UTF-8 and chunk structure, wraps
one child per tag, and preserves its full negative-integer range as -1-n. Tag
semantics and duplicate-key policy belong to the caller. Neither codec promises
a canonical serialization profile. Multiple top-level values are supported.

Every image decoder returns `image.Image` (`core/image`): an `Info` with width,
height and samples per pixel, and the tightly packed pixels. PNG and PNM keep
the file's channels; BMP, TGA, GIF, JPEG and QOI return RGBA8. `qoi.inspect`
reads the channels a QOI file stores and whether it is sRGB.

The additional image decoders return region-owned RGBA8 pixels and cap images at
16,777,216 pixels. BMP supports known Windows DIB headers, indexed 1/4/8-bit,
16/24/32-bit and contiguous bitfields; RLE and OS/2 headers are unsupported. TGA
supports true-color/gray, RLE and all origins, but omits color maps, 15/16-bit true
color and interleaving. GIF returns the first composited image with transparency
and interlace; later animation timing/disposal is not processed. JPEG supports
8-bit baseline sequential Huffman gray/RGB/YCbCr, interleaved/separate scans and
restart markers, with nearest chroma upsampling and a portable reference IDCT.
Progressive, arithmetic, lossless and CMYK JPEG are unsupported. Decode failures
reclaim temporary scratch allocations.

`encoding/toml.parse` owns all keys, strings and scalar lexemes in the active region. `member` and
`index` return `toml.Nil` on misses. Parsing covers TOML 1.0 table/array-of-table
rules, dotted/quoted keys, all four string forms, arrays, inline tables, signed
64-bit integer syntax, floats and date/time syntax, with 64-level nesting.
Scalar lexemes preserve precision, leap seconds and year 0000 without requiring
conversion to a platform datetime. The normalized writer uses quoted keys and
inline tables and preserves scalar spelling. Failed parse/write calls reclaim
scratch allocations; manual malformed or cyclic/deep trees are rejected.


### Native authenticated encryption

`crypto/aead` uses native Dyn implementations without OpenSSL.
The existing region, alias-rejection, and failure-zeroing contracts remain.
Key size is 32 bytes; tags are 16 bytes; ChaCha nonces are 12 bytes and AES-GCM
nonces are 1..128 bytes. The facade preserves the existing INT_MAX payload/AAD
limits. `provider_code` remains for source compatibility and is always zero.

The lower-level `aesgcm.seal/open` and `chacha20poly1305.seal/open` write exact-sized
caller storage and allow exact in-place payload operation. Partial overlap and
output overlap with other inputs are rejected. Authentication is checked before
decryption; failed operations preserve caller output. Nonce uniqueness is the
caller's responsibility. `poly1305` keys are one-time keys and must never be reused.

AES uses a table-free finite-field S-box and fixed-iteration GHASH, favoring
portability over throughput. Poly1305 uses bounded five-limb arithmetic. Source
avoids secret indexes and secret branches, but that does not establish machine
constant-time behavior on every target. Selected O2/O3 mask and comparison
sites are inspected on x86-64, AArch64 and RISC-V. Full scope and limitations are
recorded in the [crypto review](../internals/native-crypto-review.md). State clearing
is not a guarantee that optimized code erases every stack/register copy.


### Native signatures and trust paths

X25519 and Ed25519 now use native fixed-limb arithmetic. X25519 rejects all-zero
shared secrets. Ed25519 verifies canonical encodings and scalars, nonidentity
prime-subgroup public keys, and signature equations. SHA-512 is a native streaming
implementation. P-256 uses uncompressed SEC1 65-byte public keys and raw 64-byte
r||s signatures; message APIs use SHA-256, with separate digest APIs in `p256`.
Signing uses deterministic RFC 6979 and does not normalize to low-S. Keys,
secrets and signatures go into the start of a caller's destination; bytes past
them are never touched. Ed25519 and P-256 reject a destination that overlaps an
input and leave it unchanged on any failure; X25519 allows overlap, and clears
the 32 bytes when the peer key gives an all-zero secret.

`x509.inspect` borrows strict DER fields and validates supported public keys.
`x509.validate` takes a leaf-first ordered chain, explicit DER anchors and caller
Unix time, DNS name or raw IP, and optional server/client purpose. It verifies
Ed25519/ECDSA-SHA256 signatures, inclusive validity times, SAN identity, basic
constraints, path lengths, key usage and extended key usage. DNS matching uses
ASCII/A-labels, one complete leftmost wildcard label, and no CN fallback. IP
references use `options.ip`, not numeric DNS names. Issuer/subject names match
exact DER; normalized directory-name comparison is not implemented. Chain depth
is limited to 16. Exact terminal-anchor matches also permit direct leaf pins.
A trusted chain returns `x509.Validation{ anchor }`, the index of the anchor that
matched; a rejected one fails with `x509.CertErr`, which `inspect` uses too.

This is a restricted explicit-path validator, not complete browser PKIX policy:
RSA/other curves, name/policy constraints and unsupported critical extensions
fail closed. Unsupported constructed SAN forms and legacy Teletex names are
rejected. Path discovery, system trust stores, AIA fetching, revocation, IDNA
conversion and public-suffix policy remain caller responsibilities. External
anchors are explicit trust policy; chain entries are time-checked. Native TLS
continues to use its separate OpenSSL provider; these modules do not replace
TLS handshake or trust-store behavior.

HKDF expansion and PBKDF2 require destination (and PBKDF2's scratch) to be
disjoint from each other and borrowed inputs, including provided slice tails.
Invalid lengths and aliases are rejected before writes. HMAC itself permits
destination overlap with inputs because it consumes inputs before emitting the
digest; oversized inputs return an empty slice. These contracts prevent key
corruption across KDF blocks.

### Vendor graphics and fonts

Native windows and UI backends are in `vendor/window` and `vendor/ui/opengl` or
`vendor/ui/vulkan`; see their READMEs for native bridge builds and ownership.
`listen_events` opts into a bounded ordered key/text stream with caller-owned
UTF-8 event values and explicit overflow; `wake` is the cross-thread operation
that interrupts GUI waiting. Basic IME preedit/candidate placement and owned
ordered clipboard replies are available; surrounding-text correction and real
IME sessions still need qualification.
See the window README for lifetime, scancode and platform commit limits.
The OpenGL path presents native windows; Vulkan currently renders offscreen via
compute and copies completed RGBA pixels to caller storage. FreeType and HarfBuzz
provide dynamic native font/raster/shaping tables; HarfBuzz copies shaped glyph
records into the active region, and the FreeType adapter supports Unicode or shaped
glyph IDs. Complex-script run shaping is distinct from paragraph bidi, fallback
and line layout, which remain application policy.

### Revision-checked text editing

`core/text/edit` provides bounded surrounding-text snapshots, revision tokens,
UTF-8 byte-boundary checks and transactional caller-buffer replacements.
`Tracker` owns up to 4096 bytes; `apply` uses caller scratch and preserves the
destination on rejection. Native integration is documented in
[window corrections](../../vendor/window/README.md#surrounding-text-corrections).
