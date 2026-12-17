/* std and vendor modules that moved or were removed. A `use` of an old path
   that no longer resolves reports what replaces it instead of "not found".

   moved: the whole module moved, keeping its members and their arguments
   (a merge into another module whose members keep their names counts too).
   `dyn fix` rewrites the path in the `use`. When the last path segment
   changes, so does the name the module binds, and the fix writes the old
   name as an alias: `use "std/unicode/text"` becomes
   `use text "std/unicode"`, and the rest of the file is unchanged. An alias
   already written stays. hint is an optional note after the message.

   moved NULL: the module was removed or split. hint names the module or
   modules that replace it. Nothing is applied to the `use`, but its
   members still get moved_apis and removed_apis hints (removed_api.inc),
   and `dyn fix` applies the same-argument moves. Once nothing names the
   module any more, `dyn fix` deletes the `use`. When the rest of its
   members all moved to one module that binds the same name (heap/io's
   streams to core/io), the name stays taken and `dyn fix` imports that
   module in place of the removed one instead.

   Add a row in the change that moves or removes the module; the old path
   must no longer exist in the SDK, or the row is never consulted.

   Tests add rows without touching this table through DYN_TEST_MOVES (see
   test_moves in module.c and tests/moved-modules.py). */
typedef struct RemovedModule {
  const char *path, *moved, *hint;
} RemovedModule;
static const RemovedModule removed_modules[] = {
  {"core/crypto/sha2", NULL, "it is split into core/crypto/sha256 (State, init, update, finish, sum, compress) and core/crypto/sha512"},
  {"heap/html/template", NULL, "HTML templates are heap/text/template's: template.parse, then template.render_html"},
  {"heap/encoding/json/read", NULL, "it was experimental; use heap/encoding/json"},
  {"heap/container/hash", "heap/container/chain", "its hash_bytes is core/hash's siphash13"},
  {"std/compress/zstd", "vendor/zstd", "the facade joined its libzstd binding; decompress fails with parse.ParseErr"},
  {"std/errors", NULL, "its contents live in core/io (io.IoErr) and core/parse (parse.ParseErr)"},
  {"std/fail", NULL, "fallible calls return T!io.IoErr from core/io; handle the result with try or catch"},
  {"std/container/string_map", NULL, "use built-in map[str]V or heap/container/chain"},
  {"std/net/http/concurrent", NULL, "serve with std/net/http/evented and http.Router<T>"},
  /* crypto: thin facades merged into the primitives they wrapped */
  {"std/crypto/aes", NULL, "use heap/crypto/aead with aead.Cipher.Aes256Gcm, or core/crypto/aesgcm for caller storage"},
  {"std/crypto/signature", NULL, "use core/crypto/ed25519 or core/crypto/p256"},
  {"std/crypto/exchange", NULL, "use core/crypto/x25519"},
  {"std/crypto/certificate", "core/crypto/x509", "its members keep their names"},
  {"std/crypto/sha512", NULL, "SHA-512 is core/crypto/sha512: State, init, update, finish and sum"},
  /* core: std cleanup for preview 48 (docs/migrations/std-48-core.md) */
  {"std/collections", NULL,
   "use built-in [..]T, map[K]V, or core/container/ring (ring.Ring<T>)"},
  {"std/progress", NULL, "keep the counters in a struct of your own"},
  {"std/debug", NULL, "hex text is in heap/encoding/hex (hex.encode); fill a pattern with slice.fill from core/slice"},
  {"std/container/bit_set", NULL, "index a []u64 directly: words[bit / 64] & (1 << (bit % 64))"},
  {"std/os", NULL,
   "its constants were Linux-only: pick per-target code with #target(kernel: ...) files, and call the system "
   "through std/os/linux, std/os/macos, std/os/windows or std/os/wasi"},
  {"std/cache", "std/sync/cache", NULL},
  {"std/mmio", "core/embedded/mmio", NULL},

  /* text group (0.1.0-preview.48) */
  {"std/unicode/text", "heap/unicode", NULL},

  /* os group (0.1.0-preview.48) */
  {"std/os/wasi/raw", NULL, "use std/os/wasi: wasi.read_raw and wasi.write_raw take the same arguments; wasi.read and wasi.write take slices"},

  /* media: std cleanup phase B */
  {"std/image/color", "core/image", "its members keep their names"},
  {"std/font/ui", "heap/ui/font", "its members keep their names"},
  {"std/ui/text", "heap/ui/font", "label keeps its name"},

  /* layers: core and heap modules leave std/ (0.1.0-preview.49) */
  {"std/archive/tar", "core/archive/tar", NULL},
  {"std/archive/zip", "heap/archive/zip", NULL},
  {"std/audio/wav", "heap/audio/wav", NULL},
  {"std/bufio", "core/bufio", NULL},
  {"std/bytes", "core/bytes", NULL},
  {"std/bytes/builder", "heap/strings", NULL},
  {"heap/bytes/builder", "heap/strings", NULL},
  {"std/bytes/search", "core/bytes/search", NULL},
  {"std/c", "heap/c", NULL},
  {"std/compress/deflate", "heap/compress/deflate", NULL},
  {"std/compress/gzip", "heap/compress/gzip", NULL},
  {"std/container/array", NULL, "use built-in dynamic arrays '[..]T' with '#push', '#pop', '#delete', '#reserve'"},
  {"std/container/chunk", "heap/container/chunk", NULL},
  {"std/container/hash", "heap/container/chain", "its hash_bytes is core/hash's siphash13"},
  {"std/container/list", "core/container/list", NULL},
  {"std/container/map", NULL, "use built-in hash maps 'map[K]V' with 'm[k]', 'k in m', '#upsert', '#delete'"},
  {"std/container/ring", "core/container/ring", NULL},
  {"std/container/slot_map", "core/container/slot_map", NULL},
  {"std/crypto/aead", "heap/crypto/aead", NULL},
  {"std/crypto/aesgcm", "core/crypto/aesgcm", NULL},
  {"std/crypto/blake2b", "core/crypto/blake2b", NULL},
  {"std/crypto/chacha20", "core/crypto/chacha20", NULL},
  {"std/crypto/chacha20poly1305", "core/crypto/chacha20poly1305", NULL},
  {"std/crypto/core", "core/crypto/core", NULL},
  {"std/crypto/curve25519", "core/crypto/curve25519", NULL},
  {"std/crypto/der", "core/crypto/der", NULL},
  {"std/crypto/ed25519", "core/crypto/ed25519", NULL},
  {"std/crypto/hmac", "core/crypto/hmac", NULL},
  {"std/crypto/kdf", "core/crypto/kdf", NULL},
  {"std/crypto/p256", "core/crypto/p256", NULL},
  {"std/crypto/password", "core/crypto/password", NULL},
  {"std/crypto/pem", "heap/crypto/pem", NULL},
  {"std/crypto/poly1305", "core/crypto/poly1305", NULL},
  {"std/crypto/sha2", NULL, "it is split into core/crypto/sha256 and core/crypto/sha512"},
  {"std/crypto/x25519", "core/crypto/x25519", NULL},
  {"std/crypto/x509", "core/crypto/x509", NULL},
  {"std/embedded/interrupt", "core/embedded/interrupt", NULL},
  {"std/embedded/mmio", "core/embedded/mmio", NULL},
  {"std/embedded/timer", "core/embedded/timer", NULL},
  {"std/embedded/uart", "core/embedded/uart", NULL},
  {"std/encoding/base32", "heap/encoding/base32", NULL},
  {"std/encoding/base64", "heap/encoding/base64", NULL},
  {"std/encoding/binary", "core/encoding/binary", NULL},
  {"std/encoding/cbor", "heap/encoding/cbor", NULL},
  {"std/encoding/csv", "core/encoding/csv", NULL},
  {"std/encoding/hex", "heap/encoding/hex", NULL},
  {"std/encoding/ini", "heap/encoding/ini", NULL},
  {"std/encoding/json", "heap/encoding/json", NULL},
  {"std/encoding/json/read", NULL, "it was experimental; use heap/encoding/json"},
  {"std/encoding/json/scan", "core/encoding/json/scan", NULL},
  {"std/encoding/jsonrpc", "core/encoding/jsonrpc", NULL},
  {"std/encoding/mdesk", "heap/encoding/mdesk", NULL},
  {"std/encoding/msgpack", "heap/encoding/msgpack", NULL},
  {"std/encoding/protobuf", "heap/encoding/protobuf", NULL},
  {"std/encoding/toml", "heap/encoding/toml", NULL},
  {"std/encoding/xml", "heap/encoding/xml", NULL},
  {"std/enums", "core/enums", NULL},
  {"std/flags", "heap/flags", NULL},
  {"std/fmt", "core/fmt", NULL},
  {"std/font", "heap/font", NULL},
  {"std/hash", "core/hash", NULL},
  {"std/html", "core/html", NULL},
  {"std/html/template", NULL, "HTML templates are heap/text/template's: template.parse, then template.render_html"},
  {"std/image", "core/image", NULL},
  {"std/image/bmp", "heap/image/bmp", NULL},
  {"std/image/gif", "heap/image/gif", NULL},
  {"std/image/jpeg", "heap/image/jpeg", NULL},
  {"std/image/png", "heap/image/png", NULL},
  {"std/image/pnm", "heap/image/pnm", NULL},
  {"std/image/qoi", "heap/image/qoi", NULL},
  {"std/image/tga", "heap/image/tga", NULL},
  {"std/io", NULL, "streams and IoErr moved to core/io; terminal print/println/stdin/stdout/stderr moved to std/console"},
  {"std/log", "core/log", NULL},
  {"std/math", "core/math", NULL},
  {"std/math/big", "heap/math/big", NULL},
  {"std/mem", NULL, "use built-in regions ('region { ... }', 'in region', '#alloc', '#clone')"},
  {"std/mem/heap", NULL, "use built-in regions ('region { ... }') or 'heap/container/pool'"},
  /* Built-in regions, [..]T, and map[K]V replaced heap/mem and generic containers */
  {"heap/mem", NULL, "use built-in regions ('region { ... }', 'in region', '#alloc', '#clone')"},
  {"heap/mem/heap", NULL, "use built-in regions ('region { ... }') or 'heap/container/pool'"},
  {"heap/mem/box", NULL, "use '#alloc(T)' inside a 'region' or a struct-owned 'mem: region'"},
  {"heap/mem/rc", NULL, "use pointers inside a lexical 'region { ... }'"},
  {"heap/mem/arc", NULL, "use an outer 'region' with 'sync.Locked<T>'"},
  {"heap/container/array", NULL, "use built-in dynamic arrays '[..]T' with '#push', '#pop', '#delete', '#reserve'"},
  {"heap/container/map", NULL, "use built-in hash maps 'map[K]V' with 'm[k]', 'k in m', '#upsert', '#delete'"},
  {"heap/container/set", NULL, "use built-in 'map[K]struct{}' with 'k in m', 'm[k] = struct{}{}', '#delete'"},
  {"std/net/http/hpack", "core/net/http/hpack", NULL},
  {"std/net/http/qpack", "core/net/http/qpack", NULL},
  {"std/net/url", "heap/net/url", NULL},
  {"std/observe", "core/observe", NULL},
  {"std/panic", "core/panic", NULL},
  {"std/parse", "core/parse", NULL},
  {"std/path", "heap/path", NULL},
  {"std/rand", "core/rand", NULL},
  {"std/reflect", "core/reflect", NULL},
  {"std/semver", "core/semver", NULL},
  {"std/simd", "core/simd", NULL},
  {"std/slice", "core/slice", NULL},
  {"std/sort", "core/sort", NULL},
  {"std/strings", "heap/strings", NULL},
  {"std/text/diff", "heap/text/diff", NULL},
  {"std/text/edit", "heap/text/edit", NULL},
  {"std/text/fuzzy", "core/text/fuzzy", NULL},
  {"std/text/layout", "heap/text/layout", NULL},
  {"std/text/position", "core/text/position", NULL},
  {"std/text/regex", "heap/text/regex", NULL},
  {"std/text/scanner", "core/text/scanner", NULL},
  {"std/text/template", "heap/text/template", NULL},
  {"std/ui", "heap/ui", NULL},
  {"std/ui/box", "heap/ui/box", NULL},
  {"std/ui/font", "heap/ui/font", NULL},
  {"std/ui/software", "heap/ui/software", NULL},
  {"std/unicode", "heap/unicode", NULL},
  {"std/unicode/utf16", "core/unicode/utf16", NULL},
  {"std/unicode/utf8", "core/unicode/utf8", NULL},

  /* pure 3-layer split: OS streams to std/console, pure modules to core/ */
  {"heap/io", NULL, "streams and IoErr moved to core/io; terminal print/println/stdin/stdout/stderr moved to std/console"},
  {"heap/fmt", "core/fmt", "region-allocating format_* helpers moved to heap/strings"},
  {"heap/bufio", "core/bufio", NULL},
  {"heap/log", "core/log", NULL},
  {"heap/html", "core/html", NULL},
  {"heap/encoding/csv", "core/encoding/csv", NULL},
  {"heap/archive/tar", "core/archive/tar", NULL},
};
