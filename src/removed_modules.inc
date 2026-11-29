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
   module any more, `dyn fix` deletes the `use`.

   Add a row in the change that moves or removes the module; the old path
   must no longer exist in the SDK, or the row is never consulted.

   Tests add rows without touching this table through DYN_TEST_MOVES (see
   test_moves in module.c and tests/moved-modules.py). */
typedef struct RemovedModule {
  const char *path, *moved, *hint;
} RemovedModule;
static const RemovedModule removed_modules[] = {
  {"std/errors", NULL, "its contents live in std/io (io.IoErr) and std/parse (parse.ParseErr)"},
  {"std/fail", NULL, "fallible calls return T!io.IoErr from std/io; handle the result with try or catch"},
  {"std/container/string_map", NULL, "use a std/container/hash slot table; see docs/migrations/containers.md"},
  {"std/net/http/concurrent", NULL, "serve with std/net/http/evented and http.Routes(T)"},
  /* crypto: thin facades merged into the primitives they wrapped */
  {"std/crypto/aes", NULL, "use std/crypto/aead with aead.Cipher.Aes256Gcm, or std/crypto/aesgcm for caller storage"},
  {"std/crypto/signature", NULL, "use std/crypto/ed25519 or std/crypto/p256"},
  {"std/crypto/exchange", NULL, "use std/crypto/x25519"},
  {"std/crypto/certificate", "std/crypto/x509", "its members keep their names"},
  {"std/crypto/sha512", NULL, "SHA-512 is in std/crypto/sha2: Sha512, init512, update512, finish512 and sum512"},
  /* core: std cleanup for preview 48 (docs/migrations/std-48-core.md) */
  {"std/collections", NULL,
   "use std/container/array (array.Array<T>), std/container/map (map.Map<K, V>) or std/container/ring "
   "(ring.Ring<T>); see docs/migrations/std-48-core.md"},
  {"std/progress", NULL, "keep the counters in a struct of your own"},
  {"std/debug", NULL, "hex text is in std/encoding/hex (hex.encode); fill a pattern with slice.fill from std/slice"},
  {"std/container/bit_set", NULL, "index a []u64 directly: words[bit / 64] & (1 << (bit % 64))"},
  {"std/os", NULL,
   "its constants were Linux-only: pick per-target code with #target(kernel: ...) files, and call the system "
   "through std/os/linux, std/os/macos, std/os/windows or std/os/wasi"},
  {"std/cache", "std/sync/cache", NULL},
  {"std/mmio", "std/embedded/mmio", NULL},

  /* text group (0.1.0-preview.48) */
  {"std/unicode/text", "std/unicode", NULL},

  /* os group (0.1.0-preview.48) */
  {"std/os/wasi/raw", NULL, "use std/os/wasi: wasi.read_raw and wasi.write_raw take the same arguments; wasi.read and wasi.write take slices"},

  /* media: std cleanup phase B */
  {"std/image/color", "std/image", "its members keep their names"},
  {"std/font/ui", "std/ui/font", "its members keep their names"},
  {"std/ui/text", "std/ui/font", "label keeps its name"},

};
