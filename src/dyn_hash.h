#ifndef DYN_HASH_H
#define DYN_HASH_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Fingerprints of source text, files and cache keys. Bytes go in eight at a
   time over four independent lanes, so a megabyte takes about a tenth of a
   millisecond instead of the milliseconds a byte-at-a-time FNV-1a chain
   takes. Each step is invertible in its lane, and the lanes and the length
   meet in a final avalanche. Keys are local to one machine and one compiler
   build (the compiler's own hash is part of every cache key), so values may
   differ between little- and big-endian hosts. Not for adversarial input. */
#define DYN_HASH_K0 UINT64_C(0x9e3779b97f4a7c15)
#define DYN_HASH_K1 UINT64_C(0xbf58476d1ce4e5b9)
#define DYN_HASH_K2 UINT64_C(0x94d049bb133111eb)
#define DYN_HASH_K3 UINT64_C(0xd6e8feb86659fd93)

static inline uint64_t dyn_hash_word(const unsigned char *p) {
  uint64_t word;
  memcpy(&word, p, sizeof(word));
  return word;
}
static inline uint64_t dyn_hash_lane(uint64_t lane, uint64_t word, uint64_t k) {
  lane = (lane ^ word) * k;
  return lane ^ (lane >> 29);
}
static inline uint64_t dyn_hash_finish(uint64_t h) {
  h ^= h >> 31;
  h *= DYN_HASH_K1;
  h ^= h >> 29;
  h *= DYN_HASH_K2;
  return h ^ (h >> 32);
}
/* Hash of length bytes at data, continuing from seed. */
static inline uint64_t dyn_hash_bytes(uint64_t seed, const void *data, size_t length) {
  const unsigned char *p = data;
  uint64_t a = seed ^ DYN_HASH_K0, b = seed + DYN_HASH_K1, c = ~seed, d = seed ^ DYN_HASH_K3;
  size_t n = length;
  for (; n >= 32; n -= 32, p += 32) {
    a = dyn_hash_lane(a, dyn_hash_word(p), DYN_HASH_K0);
    b = dyn_hash_lane(b, dyn_hash_word(p + 8), DYN_HASH_K1);
    c = dyn_hash_lane(c, dyn_hash_word(p + 16), DYN_HASH_K2);
    d = dyn_hash_lane(d, dyn_hash_word(p + 24), DYN_HASH_K3);
  }
  for (; n >= 8; n -= 8, p += 8) a = dyn_hash_lane(a, dyn_hash_word(p), DYN_HASH_K0);
  if (n) {
    unsigned char tail[8] = {0};
    memcpy(tail, p, n);
    b = dyn_hash_lane(b, dyn_hash_word(tail), DYN_HASH_K1);
  }
  uint64_t h = dyn_hash_lane(a, (uint64_t)length, DYN_HASH_K2);
  h = dyn_hash_lane(h, b, DYN_HASH_K3);
  h = dyn_hash_lane(h, c, DYN_HASH_K0);
  h = dyn_hash_lane(h, d, DYN_HASH_K1);
  return dyn_hash_finish(h);
}
/* One word into a running hash. */
static inline uint64_t dyn_hash_u64(uint64_t hash, uint64_t value) {
  return dyn_hash_finish(dyn_hash_lane(hash, value, DYN_HASH_K0));
}

#endif
