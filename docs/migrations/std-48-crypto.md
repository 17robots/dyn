# Crypto modules in preview 48

Each algorithm now lives in one module. The facades that only renamed a
primitive (`std/crypto/aes`, `signature`, `exchange`) are gone,
`std/crypto/certificate` and `std/crypto/sha512` merged into the modules they
belong with, and SHA-256 and HMAC moved out of `std/crypto/core` into
`std/crypto/sha2` and `std/crypto/hmac`, which already named them.

Every old name gets an error that names its replacement. Run `dyn fix` first:
it rewrites each move that keeps its arguments and adds the `use` the new name
needs. What is left takes a hand edit, shown below.

| Old | New | `dyn fix` |
| --- | --- | --- |
| `use "std/crypto/certificate"` | `use certificate "std/crypto/x509"`: `Certificate`, `parse`, `fingerprint_sha256` keep their names | yes |
| `sha512.State`, `update`, `finish`, `digest` | `sha2.Sha512`, `update512`, `finish512`, `sum512` | yes |
| `sha512.init()` | `state: sha2.Sha512` (zero is empty), or `sha2.init512(&state)` | no |
| `core.Sha256`, `sha256_init`, `sha256_update`, `sha256_finish`, `sha256` | `sha2.Sha256`, `init`, `update`, `finish`, `sum256` | yes |
| `core.HmacSha256`, `hmac_sha256` | `hmac.Sha256Key`, `hmac.sha256` | yes |
| `core.hmac_sha256_init(&state, key)` | `state = hmac.sha256_key(key)` | no |
| `core.hmac_sha256_sum(&state, destination, message)` | `hmac.sha256_with(destination, &state, message)` | no |
| `core.secure_random` | `random.fill` (`std/crypto/random`) | yes |
| `sha2.equal_constant_time` | `core.equal_constant_time` | yes |
| `signature.ed25519_verify`, `p256_verify` | `ed25519.verify`, `p256.verify` | yes |
| `signature.ed25519_public`, `ed25519_sign` | `ed25519.public_key`, `ed25519.sign` | no |
| `signature.p256_public`, `p256_sign` | `p256.public_key`, `p256.sign` | no |
| `exchange.x25519_public`, `exchange.x25519` | `x25519.public_key`, `x25519.shared` | no |
| `aes.gcm_seal`, `aes.gcm_open` | `aead.seal`, `aead.open` with `aead.Cipher.Aes256Gcm` | no |
| `kdf.hkdf_expand(d, key, info, scratch)`, `kdf.hkdf(d, salt, key, info, scratch)` | the same without `scratch` | no |

`dyn fix` leaves a `use` of a removed module (`std/crypto/sha512`,
`signature`, `exchange`, `aes`) in place while anything still names it, and
deletes it on a later run once nothing does.

## Signatures and key exchange

The facades returned the written prefix of the destination; the primitives
fail or return nothing, and the result is the start of the destination: 32
bytes for an Ed25519 or X25519 key and an X25519 secret, 64 for a signature,
65 for a P-256 public key. Their failure and overlap rules are the ones the
facades forwarded.

```dyn
// Before
use sig "std/crypto/signature"
use exchange "std/crypto/exchange"
signature := try sig.ed25519_sign(storage[..], message, private_key)
secret := try exchange.x25519(shared[..], private_key, peer)

// After
use ed "std/crypto/ed25519"
use x "std/crypto/x25519"
try ed.sign(storage[..], message, private_key)
signature := storage[..64]
try x.shared(shared[..], private_key, peer)
secret := shared[..32]
```

## AES-256-GCM into an arena

`std/crypto/aead` takes the cipher as its second argument:

```dyn
// Before
use aes "std/crypto/aes"
sealed := try aes.gcm_seal(arena, plaintext, additional, key, nonce)
opened := try aes.gcm_open(arena, sealed.ciphertext, sealed.tag, additional, key, nonce)

// After
use aead "std/crypto/aead"
sealed := try aead.seal(arena, .Aes256Gcm, plaintext, additional, key, nonce)
opened := try aead.open(arena, .Aes256Gcm, sealed.ciphertext, sealed.tag, additional, key, nonce)
```

For caller storage, `aesgcm.seal(output, tag, input, aad, key, nonce)` is
unchanged.

## SHA-512

SHA-512 sits beside SHA-256 in `std/crypto/sha2`, with `512` on the names that
would collide. A zero `Sha512` is an empty stream, as a zero `Sha256` is;
`init512` takes the state, like `init`, and resets a used one.

```dyn
// Before
use sha512 "std/crypto/sha512"
state := sha512.init()
sha512.update(&state, message)
digest := sha512.finish(&state, output[..])

// After
use sha2 "std/crypto/sha2"
state: sha2.Sha512
sha2.update512(&state, message)
digest := sha2.finish512(&state, output[..])
```

## HMAC with a prepared key

```dyn
// Before
use core "std/crypto/core"
state: core.HmacSha256
core.hmac_sha256_init(&state, key)
mac := core.hmac_sha256_sum(&state, destination[..], message)

// After
use hmac "std/crypto/hmac"
prepared := hmac.sha256_key(key)
mac := hmac.sha256_with(destination[..], &prepared, message)
```

`sha2.compress256(state, blocks)` is new: the raw SHA-256 compression of whole
64-byte blocks into a chaining value, which HMAC's prepared keys resume from.

## HKDF

`scratch` was unused; delete the last argument. An old call fails with the
new arity:

```text
error: kdf.hkdf takes 4 arguments (destination: []u8, salt: []const u8, input_key_material: []const u8, info: []const u8), got 5
```

```dyn
// Before
try kdf.hkdf(output[..], salt, secret, "info", scratch[..])
// After
try kdf.hkdf(output[..], salt, secret, "info")
```

## `std/crypto/core`

`core` now holds only what the crypto modules share: `equal_constant_time`
and `aead_valid`, the argument checks of `aesgcm` and `chacha20poly1305`.
Dyn has no module-private names, so these stay public; import the algorithm
modules for everything else.
