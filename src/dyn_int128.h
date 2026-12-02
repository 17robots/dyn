#ifndef DYN_INT128_H
#define DYN_INT128_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
  uint64_t lo, hi;
} DynU128;

static inline DynU128 dyn_u128_from_u64(uint64_t v) { return (DynU128){v, 0}; }
static inline DynU128 dyn_u128_from_i64(int64_t v) {
  return (DynU128){(uint64_t)v, v < 0 ? ~UINT64_C(0) : 0};
}
static inline bool dyn_u128_is_zero(DynU128 a) { return (a.lo | a.hi) == 0; }
static inline bool dyn_u128_eq(DynU128 a, DynU128 b) { return a.lo == b.lo && a.hi == b.hi; }
static inline int dyn_u128_cmp(DynU128 a, DynU128 b) {
  if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
  if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
  return 0;
}
static inline int dyn_i128_cmp(DynU128 a, DynU128 b) {
  int64_t ah = (int64_t)a.hi, bh = (int64_t)b.hi;
  if (ah != bh) return ah < bh ? -1 : 1;
  if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
  return 0;
}
static inline DynU128 dyn_u128_add(DynU128 a, DynU128 b) {
  uint64_t lo = a.lo + b.lo;
  uint64_t carry = lo < a.lo ? 1u : 0u;
  return (DynU128){lo, a.hi + b.hi + carry};
}
static inline DynU128 dyn_u128_sub(DynU128 a, DynU128 b) {
  uint64_t borrow = a.lo < b.lo ? 1u : 0u;
  return (DynU128){a.lo - b.lo, a.hi - b.hi - borrow};
}
static inline DynU128 dyn_u128_neg(DynU128 a) {
  return dyn_u128_sub((DynU128){0, 0}, a);
}
static inline DynU128 dyn_u128_shl(DynU128 a, unsigned s) {
  if (s == 0) return a;
  if (s >= 128) return (DynU128){0, 0};
  if (s >= 64) return (DynU128){0, a.lo << (s - 64)};
  return (DynU128){a.lo << s, (a.hi << s) | (a.lo >> (64 - s))};
}
static inline DynU128 dyn_u128_shr(DynU128 a, unsigned s) {
  if (s == 0) return a;
  if (s >= 128) return (DynU128){0, 0};
  if (s >= 64) return (DynU128){a.hi >> (s - 64), 0};
  return (DynU128){(a.lo >> s) | (a.hi << (64 - s)), a.hi >> s};
}
static inline DynU128 dyn_u128_sar(DynU128 a, unsigned s) {
  uint64_t sign = (a.hi >> 63) ? ~UINT64_C(0) : 0;
  if (s == 0) return a;
  if (s >= 128) return (DynU128){sign, sign};
  if (s >= 64) {
    unsigned k = s - 64;
    uint64_t lo = k ? ((a.hi >> k) | (sign << (64 - k))) : a.hi;
    return (DynU128){lo, sign};
  }
  uint64_t hi = (a.hi >> s) | (sign << (64 - s));
  return (DynU128){(a.lo >> s) | (a.hi << (64 - s)), hi};
}
static inline uint64_t dyn_u64_mulh(uint64_t a, uint64_t b) {
  uint64_t a0 = (uint32_t)a, a1 = a >> 32;
  uint64_t b0 = (uint32_t)b, b1 = b >> 32;
  uint64_t p00 = a0 * b0;
  uint64_t p01 = a0 * b1;
  uint64_t p10 = a1 * b0;
  uint64_t p11 = a1 * b1;
  uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
  return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}
static inline DynU128 dyn_u128_mul(DynU128 a, DynU128 b) {
  uint64_t lo = a.lo * b.lo;
  uint64_t hi = dyn_u64_mulh(a.lo, b.lo) + a.lo * b.hi + a.hi * b.lo;
  return (DynU128){lo, hi};
}
static inline void dyn_u128_divmod(DynU128 a, DynU128 b, DynU128 *q_out, DynU128 *r_out) {
  DynU128 q = {0, 0}, r = {0, 0};
  for (int i = 127; i >= 0; --i) {
    r = dyn_u128_shl(r, 1);
    uint64_t bit = i >= 64 ? ((a.hi >> (i - 64)) & 1u) : ((a.lo >> i) & 1u);
    r.lo |= bit;
    if (dyn_u128_cmp(r, b) >= 0) {
      r = dyn_u128_sub(r, b);
      if (i >= 64) q.hi |= UINT64_C(1) << (i - 64);
      else q.lo |= UINT64_C(1) << i;
    }
  }
  if (q_out) *q_out = q;
  if (r_out) *r_out = r;
}
static inline bool dyn_u128_parse(const char *s, size_t n, DynU128 *out) {
  unsigned base = 10;
  size_t i = 0;
  if (n > 2 && s[0] == '0') {
    if (s[1] == 'x' || s[1] == 'X') { base = 16; i = 2; }
    else if (s[1] == 'b' || s[1] == 'B') { base = 2; i = 2; }
    else if (s[1] == 'o' || s[1] == 'O') { base = 8; i = 2; }
  }
  DynU128 v = {0, 0};
  for (; i < n; ++i) {
    char c = s[i];
    if (c == '_') continue;
    unsigned d = (c >= '0' && c <= '9') ? (unsigned)(c - '0')
               : (c >= 'a' && c <= 'f') ? (unsigned)(c - 'a' + 10)
               : (c >= 'A' && c <= 'F') ? (unsigned)(c - 'A' + 10)
               : 99u;
    if (d >= base) return false;
    /* Check overflow: v * base + d <= MAX_U128 */
    uint64_t hi_mul_hi = dyn_u64_mulh(v.hi, base);
    if (hi_mul_hi != 0) return false;
    uint64_t lo_mul_hi = dyn_u64_mulh(v.lo, base);
    uint64_t new_lo = v.lo * base;
    uint64_t new_hi = v.hi * base + lo_mul_hi;
    if (new_hi < lo_mul_hi) return false;
    uint64_t added_lo = new_lo + d;
    uint64_t carry = added_lo < new_lo ? 1u : 0u;
    if (carry && new_hi == ~UINT64_C(0)) return false;
    v.lo = added_lo;
    v.hi = new_hi + carry;
  }
  *out = v;
  return true;
}

/* Exact IEEE 754 binary16 <-> binary32 conversions (round-to-nearest-even). */
static inline uint16_t dyn_f32_to_f16(float f) {
  uint32_t bits = 0;
  memcpy(&bits, &f, 4);
  uint16_t sign = (uint16_t)((bits >> 16) & 0x8000u);
  uint32_t abs_bits = bits & 0x7fffffffu;
  if (abs_bits > 0x7f800000u) {
    uint16_t payload = (uint16_t)((bits >> 13) & 0x03ffu);
    return (uint16_t)(sign | 0x7e00u | (payload ? payload : 1u));
  }
  if (abs_bits >= 0x47800000u)
    return (uint16_t)(sign | 0x7c00u);
  if (abs_bits < 0x38800000u) {
    uint32_t exp = abs_bits >> 23;
    if (exp < 102u) return sign;
    unsigned shift = 126u - exp; /* 1..24 */
    uint32_t mant = (abs_bits & 0x007fffffu) | 0x00800000u;
    uint32_t half = UINT32_C(1) << (shift - 1u);
    uint32_t rem = mant & ((UINT32_C(1) << shift) - 1u);
    uint32_t q = mant >> shift;
    if (rem > half || (rem == half && (q & 1u))) ++q;
    return (uint16_t)(sign | q);
  }
  uint32_t biased = abs_bits - (112u << 23);
  uint32_t rounded = biased + 0x0fffu + ((biased >> 13) & 1u);
  return (uint16_t)(sign | (rounded >> 13));
}
static inline float dyn_f16_to_f32(uint16_t h) {
  uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
  uint32_t exp = (h >> 10) & 0x1fu;
  uint32_t mant = h & 0x03ffu;
  uint32_t bits;
  if (exp == 0) {
    if (mant == 0) {
      bits = sign;
    } else {
      float v = (float)mant * (1.0f / 16777216.0f); /* mant * 2^-24 */
      memcpy(&bits, &v, 4);
      bits |= sign;
    }
  } else if (exp == 31) {
    bits = sign | 0x7f800000u | (mant << 13);
  } else {
    bits = sign | ((exp + 112u) << 23) | (mant << 13);
  }
  float out = 0.0f;
  memcpy(&out, &bits, 4);
  return out;
}
static inline uint16_t dyn_f64_to_f16(double d) {
  /* Convert double directly to binary16 without double-rounding. */
  uint64_t bits = 0;
  memcpy(&bits, &d, 8);
  uint16_t sign = (uint16_t)((bits >> 48) & 0x8000u);
  uint64_t abs_bits = bits & UINT64_C(0x7fffffffffffffff);
  if (abs_bits > UINT64_C(0x7ff0000000000000)) {
    uint16_t payload = (uint16_t)((bits >> 42) & 0x03ffu);
    return (uint16_t)(sign | 0x7e00u | (payload ? payload : 1u));
  }
  if (abs_bits >= UINT64_C(0x40f0000000000000))
    return (uint16_t)(sign | 0x7c00u);
  if (abs_bits < UINT64_C(0x3f10000000000000)) {
    uint32_t exp = (uint32_t)(abs_bits >> 52);
    if (exp < 998u) return sign;
    unsigned shift = 1022u - exp + 29u; /* 30..53 */
    uint64_t mant = (abs_bits & UINT64_C(0x000fffffffffffff)) | UINT64_C(0x0010000000000000);
    uint64_t half = UINT64_C(1) << (shift - 1u);
    uint64_t rem = mant & ((UINT64_C(1) << shift) - 1u);
    uint64_t q = mant >> shift;
    if (rem > half || (rem == half && (q & 1u))) ++q;
    return (uint16_t)(sign | q);
  }
  uint64_t biased = abs_bits - (UINT64_C(1008) << 52);
  uint64_t half = UINT64_C(1) << 41;
  uint64_t rem = biased & ((UINT64_C(1) << 42) - 1u);
  uint64_t q = biased >> 42;
  if (rem > half || (rem == half && (q & 1u))) ++q;
  return (uint16_t)(sign | q);
}

#endif
