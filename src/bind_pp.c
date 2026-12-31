#define _XOPEN_SOURCE 700
#include "bind_internal.h"
#include "host.h"
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Dynamic buffer & string utilities ---- */

void bind_buf_init(BindBuf *b) {
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

void bind_buf_free(BindBuf *b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

bool bind_buf_reserve(BindBuf *b, size_t extra) {
  if (extra > SIZE_MAX - b->len - 1) return false;
  size_t need = b->len + extra + 1;
  if (need <= b->cap) return true;
  size_t ncap = b->cap ? b->cap * 2 : 64;
  while (ncap < need) {
    if (ncap > SIZE_MAX / 2) {
      ncap = need;
      break;
    }
    ncap *= 2;
  }
  char *p = realloc(b->data, ncap);
  if (!p) return false;
  b->data = p;
  b->cap = ncap;
  return true;
}

bool bind_buf_push(BindBuf *b, char c) {
  if (!bind_buf_reserve(b, 1)) return false;
  b->data[b->len++] = c;
  b->data[b->len] = '\0';
  return true;
}

bool bind_buf_append(BindBuf *b, const char *s, size_t n) {
  if (!n) {
    if (!b->data) {
      if (!bind_buf_reserve(b, 1)) return false;
      b->data[0] = '\0';
    }
    return true;
  }
  if (!bind_buf_reserve(b, n)) return false;
  memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
  return true;
}

bool bind_buf_puts(BindBuf *b, const char *s) {
  return bind_buf_append(b, s, strlen(s));
}

bool bind_buf_printf(BindBuf *b, const char *fmt, ...) {
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (n < 0) {
    va_end(ap2);
    return false;
  }
  if (!bind_buf_reserve(b, (size_t)n)) {
    va_end(ap2);
    return false;
  }
  vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
  va_end(ap2);
  b->len += (size_t)n;
  return true;
}

char *bind_buf_take(BindBuf *b) {
  if (!b->data) return bind_strdup("");
  char *out = b->data;
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
  return out;
}

char *bind_strdup(const char *s) {
  if (!s) return NULL;
  size_t n = strlen(s);
  char *p = malloc(n + 1);
  if (p) {
    memcpy(p, s, n + 1);
  }
  return p;
}

char *bind_strndup(const char *s, size_t n) {
  char *p = malloc(n + 1);
  if (p) {
    if (n) memcpy(p, s, n);
    p[n] = '\0';
  }
  return p;
}

void bind_strlist_free(BindStrList *l) {
  for (size_t i = 0; i < l->count; ++i) free(l->items[i]);
  free(l->items);
  l->items = NULL;
  l->count = 0;
  l->cap = 0;
}

bool bind_strlist_push_owned(BindStrList *l, char *s) {
  if (!s) return false;
  if (l->count == l->cap) {
    size_t ncap = l->cap ? l->cap * 2 : 16;
    char **ni = realloc(l->items, ncap * sizeof(*ni));
    if (!ni) {
      free(s);
      return false;
    }
    l->items = ni;
    l->cap = ncap;
  }
  l->items[l->count++] = s;
  return true;
}

bool bind_strlist_push(BindStrList *l, const char *s) {
  return bind_strlist_push_owned(l, bind_strdup(s));
}

bool bind_strlist_contains(const BindStrList *l, const char *s) {
  for (size_t i = 0; i < l->count; ++i)
    if (!strcmp(l->items[i], s)) return true;
  return false;
}

bool bind_strlist_add_unique(BindStrList *l, const char *s) {
  if (bind_strlist_contains(l, s)) return true;
  return bind_strlist_push(l, s);
}

/* ---- File & JSON helpers ---- */

char *bind_read_file(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  BindBuf b;
  bind_buf_init(&b);
  char chunk[8192];
  size_t n;
  while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
    if (!bind_buf_append(&b, chunk, n)) {
      fclose(f);
      bind_buf_free(&b);
      return NULL;
    }
  }
  bool err = ferror(f) != 0;
  fclose(f);
  if (err) {
    bind_buf_free(&b);
    return NULL;
  }
  if (out_len) *out_len = b.len;
  return bind_buf_take(&b);
}

bool bind_write_file(const char *path, const char *data, size_t len) {
  FILE *f = fopen(path, "wb");
  if (!f) return false;
  bool ok = (len == 0 || fwrite(data, 1, len, f) == len) && !ferror(f);
  if (fclose(f) != 0) ok = false;
  return ok;
}

void bind_json_escape(BindBuf *b, const char *s) {
  bind_buf_push(b, '"');
  for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
    unsigned char c = *p;
    if (c == '"') bind_buf_puts(b, "\\\"");
    else if (c == '\\') bind_buf_puts(b, "\\\\");
    else if (c == '\b') bind_buf_puts(b, "\\b");
    else if (c == '\f') bind_buf_puts(b, "\\f");
    else if (c == '\n') bind_buf_puts(b, "\\n");
    else if (c == '\r') bind_buf_puts(b, "\\r");
    else if (c == '\t') bind_buf_puts(b, "\\t");
    else if (c < 0x20) bind_buf_printf(b, "\\u%04x", (unsigned)c);
    else bind_buf_push(b, (char)c);
  }
  bind_buf_push(b, '"');
}

/* ---- Keywords & safe_name ---- */

bool bind_is_keyword(const char *name) {
  static const char *const keywords[] = {
      "packed", "align", "is", "union", "use", "type", "struct", "enum", "pub", "fn",
      "extern", "const", "if", "else", "for", "in", "return", "yield", "break", "continue",
      "defer", "errdefer", "case", "true", "false", "nil", "rawptr", "bool", "void",
      "any", "string", "str", "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32",
      "u64", "u128", "f32", "f64", "usize", "isize", "try", "catch", "fail", "thread_local",
  };
  for (size_t i = 0; i < sizeof(keywords) / sizeof(*keywords); ++i)
    if (!strcmp(name, keywords[i])) return true;
  return false;
}

char *bind_safe_name(const char *name) {
  if (!bind_is_keyword(name)) return bind_strdup(name);
  BindBuf b;
  bind_buf_init(&b);
  bind_buf_puts(&b, "c_");
  bind_buf_puts(&b, name);
  return bind_buf_take(&b);
}

/* ---- 128-bit signed integer arithmetic ---- */

BindI128 bind_i128_from_i64(int64_t v) {
  BindI128 r;
  r.lo = (uint64_t)v;
  r.hi = v < 0 ? -1 : 0;
  return r;
}

BindI128 bind_i128_from_u64(uint64_t v) {
  BindI128 r;
  r.lo = v;
  r.hi = 0;
  return r;
}

bool bind_i128_is_zero(BindI128 a) {
  return a.hi == 0 && a.lo == 0;
}

bool bind_i128_is_neg(BindI128 a) {
  return a.hi < 0;
}

int bind_i128_cmp(BindI128 a, BindI128 b) {
  if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
  if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
  return 0;
}

bool bind_i128_fits_u64(BindI128 a) {
  return a.hi == 0;
}

bool bind_i128_fits_i64(BindI128 a) {
  if (a.hi == 0) return a.lo <= (uint64_t)INT64_MAX;
  if (a.hi == -1) return a.lo >= (uint64_t)INT64_MIN;
  return false;
}

bool bind_i128_fits_i32(BindI128 a) {
  if (!bind_i128_fits_i64(a)) return false;
  int64_t v = (int64_t)a.lo;
  return v >= INT32_MIN && v <= INT32_MAX;
}

BindI128 bind_i128_add(BindI128 a, BindI128 b) {
  BindI128 r;
  r.lo = a.lo + b.lo;
  uint64_t carry = r.lo < a.lo ? 1u : 0u;
  r.hi = (int64_t)((uint64_t)a.hi + (uint64_t)b.hi + carry);
  return r;
}

BindI128 bind_i128_sub(BindI128 a, BindI128 b) {
  BindI128 r;
  uint64_t borrow = a.lo < b.lo ? 1u : 0u;
  r.lo = a.lo - b.lo;
  r.hi = (int64_t)((uint64_t)a.hi - (uint64_t)b.hi - borrow);
  return r;
}

BindI128 bind_i128_neg(BindI128 a) {
  BindI128 z = {0, 0};
  return bind_i128_sub(z, a);
}

static BindI128 bind_i128_not(BindI128 a) {
  BindI128 r;
  r.hi = (int64_t)(~(uint64_t)a.hi);
  r.lo = ~a.lo;
  return r;
}

static BindI128 bind_i128_and(BindI128 a, BindI128 b) {
  BindI128 r;
  r.hi = (int64_t)((uint64_t)a.hi & (uint64_t)b.hi);
  r.lo = a.lo & b.lo;
  return r;
}

static BindI128 bind_i128_or(BindI128 a, BindI128 b) {
  BindI128 r;
  r.hi = (int64_t)((uint64_t)a.hi | (uint64_t)b.hi);
  r.lo = a.lo | b.lo;
  return r;
}

static BindI128 bind_i128_xor(BindI128 a, BindI128 b) {
  BindI128 r;
  r.hi = (int64_t)((uint64_t)a.hi ^ (uint64_t)b.hi);
  r.lo = a.lo ^ b.lo;
  return r;
}

static BindI128 bind_i128_shl(BindI128 a, unsigned s) {
  if (s == 0) return a;
  BindI128 r;
  if (s >= 64) {
    r.hi = (int64_t)(a.lo << (s - 64));
    r.lo = 0;
  } else {
    r.hi = (int64_t)(((uint64_t)a.hi << s) | (a.lo >> (64 - s)));
    r.lo = a.lo << s;
  }
  return r;
}

static BindI128 bind_i128_shr(BindI128 a, unsigned s) {
  if (s == 0) return a;
  BindI128 r;
  uint64_t uhi = (uint64_t)a.hi;
  uint64_t sign_fill = a.hi < 0 ? ~(uint64_t)0 : 0;
  if (s >= 64) {
    r.hi = a.hi < 0 ? -1 : 0;
    unsigned k = s - 64;
    r.lo = k == 0 ? uhi : ((uhi >> k) | (sign_fill << (64 - k)));
  } else {
    r.lo = (a.lo >> s) | (uhi << (64 - s));
    r.hi = (int64_t)((uhi >> s) | (sign_fill << (64 - s)));
  }
  return r;
}

static BindI128 bind_u128_mul(uint64_t ahi, uint64_t alo, uint64_t bhi, uint64_t blo) {
  uint64_t a0 = alo & 0xffffffffu, a1 = alo >> 32;
  uint64_t b0 = blo & 0xffffffffu, b1 = blo >> 32;
  uint64_t p00 = a0 * b0;
  uint64_t p01 = a0 * b1;
  uint64_t p10 = a1 * b0;
  uint64_t p11 = a1 * b1;
  uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffu) + (p10 & 0xffffffffu);
  uint64_t lo = (p00 & 0xffffffffu) | (mid << 32);
  uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) + ahi * blo + alo * bhi;
  BindI128 r;
  r.hi = (int64_t)hi;
  r.lo = lo;
  return r;
}

static BindI128 bind_i128_mul(BindI128 a, BindI128 b) {
  return bind_u128_mul((uint64_t)a.hi, a.lo, (uint64_t)b.hi, b.lo);
}

static void bind_u128_divmod(uint64_t nhi, uint64_t nlo, uint64_t dhi, uint64_t dlo,
                             uint64_t *qhi, uint64_t *qlo, uint64_t *rhi, uint64_t *rlo) {
  uint64_t qh = 0, ql = 0, rh = 0, rl = 0;
  for (int bit = 127; bit >= 0; --bit) {
    rh = (rh << 1) | (rl >> 63);
    rl = (rl << 1);
    uint64_t nbit = (bit >= 64) ? ((nhi >> (bit - 64)) & 1u) : ((nlo >> bit) & 1u);
    rl |= nbit;
    if (rh > dhi || (rh == dhi && rl >= dlo)) {
      uint64_t borrow = rl < dlo ? 1u : 0u;
      rl -= dlo;
      rh -= dhi + borrow;
      if (bit >= 64) qh |= (uint64_t)1u << (bit - 64);
      else ql |= (uint64_t)1u << bit;
    }
  }
  *qhi = qh;
  *qlo = ql;
  *rhi = rh;
  *rlo = rl;
}

static BindI128 bind_i128_divrem(BindI128 a, BindI128 b, bool want_rem) {
  bool neg_a = bind_i128_is_neg(a);
  bool neg_b = bind_i128_is_neg(b);
  BindI128 ua = neg_a ? bind_i128_neg(a) : a;
  BindI128 ub = neg_b ? bind_i128_neg(b) : b;
  uint64_t qh, ql, rh, rl;
  bind_u128_divmod((uint64_t)ua.hi, ua.lo, (uint64_t)ub.hi, ub.lo, &qh, &ql, &rh, &rl);
  BindI128 q = {(int64_t)qh, ql};
  if (neg_a != neg_b) q = bind_i128_neg(q);
  if (!want_rem) return q;
  /* C truncating remainder: a - q * b */
  return bind_i128_sub(a, bind_i128_mul(q, b));
}

/* ---- Const environment ---- */

void bind_const_env_free(BindConstEnv *env) {
  for (size_t i = 0; i < env->count; ++i) free(env->items[i].name);
  free(env->items);
  env->items = NULL;
  env->count = 0;
  env->cap = 0;
}

bool bind_const_env_set(BindConstEnv *env, const char *name, BindI128 val) {
  for (size_t i = 0; i < env->count; ++i) {
    if (!strcmp(env->items[i].name, name)) {
      env->items[i].val = val;
      return true;
    }
  }
  if (env->count == env->cap) {
    size_t ncap = env->cap ? env->cap * 2 : 32;
    BindConstEntry *ni = realloc(env->items, ncap * sizeof(*ni));
    if (!ni) return false;
    env->items = ni;
    env->cap = ncap;
  }
  char *dup = bind_strdup(name);
  if (!dup) return false;
  env->items[env->count].name = dup;
  env->items[env->count].val = val;
  env->count++;
  return true;
}

bool bind_const_env_get(const BindConstEnv *env, const char *name, BindI128 *out) {
  if (!env) return false;
  for (size_t i = 0; i < env->count; ++i) {
    if (!strcmp(env->items[i].name, name)) {
      *out = env->items[i].val;
      return true;
    }
  }
  return false;
}

/* ---- C literal parsers ---- */

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool bind_parse_c_int(const char *tok, size_t len, BindI128 *out) {
  if (!len) return false;
  size_t end = len;
  while (end > 0 && (tok[end - 1] == 'u' || tok[end - 1] == 'U' || tok[end - 1] == 'l' || tok[end - 1] == 'L'))
    end--;
  if (!end) return false;
  unsigned base = 10;
  size_t i = 0;
  if (end >= 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
    base = 16;
    i = 2;
    if (i == end) return false;
  } else if (end >= 2 && tok[0] == '0' && (tok[1] == 'b' || tok[1] == 'B')) {
    base = 2;
    i = 2;
    if (i == end) return false;
  } else if (end > 1 && tok[0] == '0') {
    base = 8;
    i = 1;
  }
  BindI128 acc = {0, 0};
  BindI128 b128 = bind_i128_from_u64(base);
  for (; i < end; ++i) {
    int d = hex_val(tok[i]);
    if (d < 0 || (unsigned)d >= base) return false;
    acc = bind_i128_add(bind_i128_mul(acc, b128), bind_i128_from_u64((uint64_t)d));
  }
  *out = acc;
  return true;
}

bool bind_parse_c_char(const char *tok, size_t len, BindI128 *out) {
  if (len < 3 || tok[0] != '\'' || tok[len - 1] != '\'') return false;
  const char *inner = tok + 1;
  size_t ilen = len - 2;
  if (ilen == 0) return false;
  if (inner[0] != '\\') {
    *out = bind_i128_from_u64((unsigned char)inner[0]);
    return true;
  }
  if (ilen < 2) return false;
  char c = inner[1];
  if (c >= '0' && c <= '7') {
    unsigned val = 0;
    size_t j = 1;
    while (j < ilen && j < 4 && inner[j] >= '0' && inner[j] <= '7') {
      val = val * 8u + (unsigned)(inner[j] - '0');
      j++;
    }
    *out = bind_i128_from_u64(val);
    return true;
  }
  switch (c) {
    case 'a': *out = bind_i128_from_u64(7); return true;
    case 'b': *out = bind_i128_from_u64(8); return true;
    case 'f': *out = bind_i128_from_u64(12); return true;
    case 'n': *out = bind_i128_from_u64(10); return true;
    case 'r': *out = bind_i128_from_u64(13); return true;
    case 't': *out = bind_i128_from_u64(9); return true;
    case 'v': *out = bind_i128_from_u64(11); return true;
    case '\\': *out = bind_i128_from_u64(92); return true;
    case '\'': *out = bind_i128_from_u64(39); return true;
    case '"': *out = bind_i128_from_u64(34); return true;
    case '?': *out = bind_i128_from_u64(63); return true;
    case 'x': {
      if (ilen < 3) return false;
      uint64_t val = 0;
      for (size_t j = 2; j < ilen; ++j) {
        int d = hex_val(inner[j]);
        if (d < 0) return false;
        val = (val << 4) | (uint64_t)d;
      }
      *out = bind_i128_from_u64(val);
      return true;
    }
    default:
      *out = bind_i128_from_u64((unsigned char)inner[ilen - 1]);
      return true;
  }
}

bool bind_translate_string_literal(const char *value, size_t len, char **out, char **err) {
  if (len < 2 || value[0] != '"' || value[len - 1] != '"') {
    if (err) *err = bind_strdup("not a single ordinary C string literal");
    return false;
  }
  /* Verify single string literal without unescaped inner quotes or newlines. */
  for (size_t i = 1; i + 1 < len; ++i) {
    if (value[i] == '\\') {
      if (i + 1 >= len - 1) {
        if (err) *err = bind_strdup("not a single ordinary C string literal");
        return false;
      }
      i++;
      continue;
    }
    if (value[i] == '"' || value[i] == '\n') {
      if (err) *err = bind_strdup("not a single ordinary C string literal");
      return false;
    }
  }
  BindBuf raw;
  bind_buf_init(&raw);
  size_t at = 1;
  while (at < len - 1) {
    if (value[at] != '\\') {
      bind_buf_push(&raw, value[at++]);
      continue;
    }
    at++;
    char c = value[at++];
    switch (c) {
      case 'a': bind_buf_push(&raw, 7); break;
      case 'b': bind_buf_push(&raw, 8); break;
      case 'f': bind_buf_push(&raw, 12); break;
      case 'n': bind_buf_push(&raw, 10); break;
      case 'r': bind_buf_push(&raw, 13); break;
      case 't': bind_buf_push(&raw, 9); break;
      case 'v': bind_buf_push(&raw, 11); break;
      case '\\': bind_buf_push(&raw, 92); break;
      case '"': bind_buf_push(&raw, 34); break;
      case '\'': bind_buf_push(&raw, 39); break;
      case '?': bind_buf_push(&raw, 63); break;
      case '0': case '1': case '2': case '3':
      case '4': case '5': case '6': case '7': {
        unsigned num = (unsigned)(c - '0');
        int count = 1;
        while (at < len - 1 && count < 3 && value[at] >= '0' && value[at] <= '7') {
          num = num * 8u + (unsigned)(value[at++] - '0');
          count++;
        }
        if (num > 255) {
          bind_buf_free(&raw);
          if (err) *err = bind_strdup("octal escape outside one byte");
          return false;
        }
        bind_buf_push(&raw, (char)(unsigned char)num);
        break;
      }
      case 'x': {
        size_t start = at;
        unsigned num = 0;
        bool overflow = false;
        while (at < len - 1 && hex_val(value[at]) >= 0) {
          num = num * 16u + (unsigned)hex_val(value[at++]);
          if (num > 255) overflow = true;
        }
        if (at == start) {
          bind_buf_free(&raw);
          if (err) *err = bind_strdup("empty hex escape");
          return false;
        }
        if (overflow) {
          bind_buf_free(&raw);
          if (err) *err = bind_strdup("hex escape outside one byte");
          return false;
        }
        bind_buf_push(&raw, (char)(unsigned char)num);
        break;
      }
      default:
        bind_buf_free(&raw);
        if (err) *err = bind_strdup("unsupported C string escape");
        return false;
    }
  }
  BindBuf res;
  bind_buf_init(&res);
  bind_buf_push(&res, '"');
  for (size_t i = 0; i < raw.len; ++i) {
    unsigned char byte = (unsigned char)raw.data[i];
    if (byte == 10) bind_buf_puts(&res, "\\n");
    else if (byte == 13) bind_buf_puts(&res, "\\r");
    else if (byte == 9) bind_buf_puts(&res, "\\t");
    else if (byte == 34) bind_buf_puts(&res, "\\\"");
    else if (byte == 92) bind_buf_puts(&res, "\\\\");
    else if (byte >= 32 && byte < 127) bind_buf_push(&res, (char)byte);
    else bind_buf_printf(&res, "\\x%02x", (unsigned)byte);
  }
  bind_buf_push(&res, '"');
  bind_buf_free(&raw);
  *out = bind_buf_take(&res);
  return true;
}

/* ---- C11 Constant Expression Evaluator ---- */

typedef enum {
  CE_INT,
  CE_CHAR,
  CE_ID,
  CE_OP
} CeTokKind;

typedef struct {
  CeTokKind kind;
  const char *text;
  size_t len;
} CeTok;

typedef struct {
  CeTok *toks;
  size_t count, cap, at;
  const BindConstEnv *env;
  bool undefined_zero;
  bool failed;
} CeEval;

static bool ce_push(CeEval *e, CeTokKind kind, const char *s, size_t len) {
  if (e->count == e->cap) {
    size_t ncap = e->cap ? e->cap * 2 : 32;
    CeTok *nt = realloc(e->toks, ncap * sizeof(*nt));
    if (!nt) return false;
    e->toks = nt;
    e->cap = ncap;
  }
  e->toks[e->count].kind = kind;
  e->toks[e->count].text = s;
  e->toks[e->count].len = len;
  e->count++;
  return true;
}

static bool ce_is_id_start(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool ce_is_id_cont(char c) {
  return ce_is_id_start(c) || (c >= '0' && c <= '9');
}

static bool ce_tokenize(CeEval *e, const char *expr) {
  size_t i = 0, n = strlen(expr);
  while (i < n) {
    if (isspace((unsigned char)expr[i])) {
      i++;
      continue;
    }
    char c = expr[i];
    if (c >= '0' && c <= '9') {
      size_t start = i;
      if (c == '0' && i + 1 < n && (expr[i + 1] == 'x' || expr[i + 1] == 'X')) {
        i += 2;
        if (i >= n || hex_val(expr[i]) < 0) return false;
        while (i < n && hex_val(expr[i]) >= 0) i++;
      } else if (c == '0' && i + 1 < n && (expr[i + 1] == 'b' || expr[i + 1] == 'B')) {
        i += 2;
        if (i >= n || (expr[i] != '0' && expr[i] != '1')) return false;
        while (i < n && (expr[i] == '0' || expr[i] == '1')) i++;
      } else {
        while (i < n && expr[i] >= '0' && expr[i] <= '9') i++;
      }
      while (i < n && (expr[i] == 'u' || expr[i] == 'U' || expr[i] == 'l' || expr[i] == 'L')) i++;
      if (!ce_push(e, CE_INT, expr + start, i - start)) return false;
      continue;
    }
    if (c == '\'') {
      size_t start = i++;
      while (i < n && expr[i] != '\'') {
        if (expr[i] == '\\' && i + 1 < n) i += 2;
        else i++;
      }
      if (i >= n || expr[i] != '\'' || i == start + 1) return false;
      i++;
      if (!ce_push(e, CE_CHAR, expr + start, i - start)) return false;
      continue;
    }
    if (ce_is_id_start(c)) {
      size_t start = i++;
      while (i < n && ce_is_id_cont(expr[i])) i++;
      if (!ce_push(e, CE_ID, expr + start, i - start)) return false;
      continue;
    }
    if (i + 1 < n) {
      char c2 = expr[i + 1];
      if ((c == '<' && c2 == '<') || (c == '>' && c2 == '>') ||
          (c == '<' && c2 == '=') || (c == '>' && c2 == '=') ||
          (c == '=' && c2 == '=') || (c == '!' && c2 == '=') ||
          (c == '&' && c2 == '&') || (c == '|' && c2 == '|')) {
        if (!ce_push(e, CE_OP, expr + i, 2)) return false;
        i += 2;
        continue;
      }
    }
    if (strchr("+-*/%&|^~!<>=?:()", c)) {
      if (!ce_push(e, CE_OP, expr + i, 1)) return false;
      i++;
      continue;
    }
    return false;
  }
  return true;
}

static bool ce_peek_op(const CeEval *e, const char *op) {
  if (e->at >= e->count) return false;
  const CeTok *t = &e->toks[e->at];
  return t->kind == CE_OP && strlen(op) == t->len && memcmp(t->text, op, t->len) == 0;
}

static BindI128 ce_parse_ternary(CeEval *e);

static BindI128 ce_parse_primary(CeEval *e) {
  if (e->failed || e->at >= e->count) {
    e->failed = true;
    return bind_i128_from_i64(0);
  }
  CeTok t = e->toks[e->at];
  if (t.kind == CE_OP && t.len == 1 && t.text[0] == '(') {
    e->at++;
    BindI128 v = ce_parse_ternary(e);
    if (!ce_peek_op(e, ")")) {
      e->failed = true;
      return bind_i128_from_i64(0);
    }
    e->at++;
    return v;
  }
  if (t.kind == CE_INT) {
    e->at++;
    BindI128 v;
    if (!bind_parse_c_int(t.text, t.len, &v)) {
      e->failed = true;
      return bind_i128_from_i64(0);
    }
    return v;
  }
  if (t.kind == CE_CHAR) {
    e->at++;
    BindI128 v;
    if (!bind_parse_c_char(t.text, t.len, &v)) {
      e->failed = true;
      return bind_i128_from_i64(0);
    }
    return v;
  }
  if (t.kind == CE_ID) {
    e->at++;
    char *name = bind_strndup(t.text, t.len);
    BindI128 v = bind_i128_from_i64(0);
    bool found = name && bind_const_env_get(e->env, name, &v);
    free(name);
    if (found) return v;
    if (e->undefined_zero) return bind_i128_from_i64(0);
    e->failed = true;
    return bind_i128_from_i64(0);
  }
  e->failed = true;
  return bind_i128_from_i64(0);
}

static BindI128 ce_parse_unary(CeEval *e) {
  if (ce_peek_op(e, "+")) {
    e->at++;
    return ce_parse_unary(e);
  }
  if (ce_peek_op(e, "-")) {
    e->at++;
    return bind_i128_neg(ce_parse_unary(e));
  }
  if (ce_peek_op(e, "~")) {
    e->at++;
    return bind_i128_not(ce_parse_unary(e));
  }
  if (ce_peek_op(e, "!")) {
    e->at++;
    return bind_i128_from_i64(bind_i128_is_zero(ce_parse_unary(e)) ? 1 : 0);
  }
  return ce_parse_primary(e);
}

static BindI128 ce_parse_mul(CeEval *e) {
  BindI128 v = ce_parse_unary(e);
  while (!e->failed && (ce_peek_op(e, "*") || ce_peek_op(e, "/") || ce_peek_op(e, "%"))) {
    char op = e->toks[e->at++].text[0];
    BindI128 r = ce_parse_unary(e);
    if (e->failed) return v;
    if (op == '*') v = bind_i128_mul(v, r);
    else {
      if (bind_i128_is_zero(r)) {
        e->failed = true;
        return bind_i128_from_i64(0);
      }
      v = bind_i128_divrem(v, r, op == '%');
    }
  }
  return v;
}

static BindI128 ce_parse_add(CeEval *e) {
  BindI128 v = ce_parse_mul(e);
  while (!e->failed && (ce_peek_op(e, "+") || ce_peek_op(e, "-"))) {
    char op = e->toks[e->at++].text[0];
    BindI128 r = ce_parse_mul(e);
    v = (op == '+') ? bind_i128_add(v, r) : bind_i128_sub(v, r);
  }
  return v;
}

static BindI128 ce_parse_shift(CeEval *e) {
  BindI128 v = ce_parse_add(e);
  while (!e->failed && (ce_peek_op(e, "<<") || ce_peek_op(e, ">>"))) {
    bool is_l = e->toks[e->at++].text[0] == '<';
    BindI128 r = ce_parse_add(e);
    if (e->failed) return v;
    if (bind_i128_is_neg(r) || r.hi != 0 || r.lo > 63) {
      e->failed = true;
      return bind_i128_from_i64(0);
    }
    v = is_l ? bind_i128_shl(v, (unsigned)r.lo) : bind_i128_shr(v, (unsigned)r.lo);
  }
  return v;
}

static BindI128 ce_parse_rel(CeEval *e) {
  BindI128 v = ce_parse_shift(e);
  while (!e->failed && (ce_peek_op(e, "<") || ce_peek_op(e, "<=") || ce_peek_op(e, ">") || ce_peek_op(e, ">="))) {
    CeTok t = e->toks[e->at++];
    BindI128 r = ce_parse_shift(e);
    int c = bind_i128_cmp(v, r);
    bool res;
    if (t.len == 1 && t.text[0] == '<') res = c < 0;
    else if (t.len == 2 && t.text[0] == '<') res = c <= 0;
    else if (t.len == 1 && t.text[0] == '>') res = c > 0;
    else res = c >= 0;
    v = bind_i128_from_i64(res ? 1 : 0);
  }
  return v;
}

static BindI128 ce_parse_eq(CeEval *e) {
  BindI128 v = ce_parse_rel(e);
  while (!e->failed && (ce_peek_op(e, "==") || ce_peek_op(e, "!="))) {
    bool is_eq = e->toks[e->at++].text[0] == '=';
    BindI128 r = ce_parse_rel(e);
    int c = bind_i128_cmp(v, r);
    v = bind_i128_from_i64((is_eq ? (c == 0) : (c != 0)) ? 1 : 0);
  }
  return v;
}

static BindI128 ce_parse_band(CeEval *e) {
  BindI128 v = ce_parse_eq(e);
  while (!e->failed && ce_peek_op(e, "&")) {
    e->at++;
    v = bind_i128_and(v, ce_parse_eq(e));
  }
  return v;
}

static BindI128 ce_parse_bxor(CeEval *e) {
  BindI128 v = ce_parse_band(e);
  while (!e->failed && ce_peek_op(e, "^")) {
    e->at++;
    v = bind_i128_xor(v, ce_parse_band(e));
  }
  return v;
}

static BindI128 ce_parse_bor(CeEval *e) {
  BindI128 v = ce_parse_bxor(e);
  while (!e->failed && ce_peek_op(e, "|")) {
    e->at++;
    v = bind_i128_or(v, ce_parse_bxor(e));
  }
  return v;
}

static BindI128 ce_parse_land(CeEval *e) {
  BindI128 v = ce_parse_bor(e);
  while (!e->failed && ce_peek_op(e, "&&")) {
    e->at++;
    BindI128 r = ce_parse_bor(e);
    v = bind_i128_from_i64((!bind_i128_is_zero(v) && !bind_i128_is_zero(r)) ? 1 : 0);
  }
  return v;
}

static BindI128 ce_parse_lor(CeEval *e) {
  BindI128 v = ce_parse_land(e);
  while (!e->failed && ce_peek_op(e, "||")) {
    e->at++;
    BindI128 r = ce_parse_land(e);
    v = bind_i128_from_i64((!bind_i128_is_zero(v) || !bind_i128_is_zero(r)) ? 1 : 0);
  }
  return v;
}

static BindI128 ce_parse_ternary(CeEval *e) {
  BindI128 cond = ce_parse_lor(e);
  if (!e->failed && ce_peek_op(e, "?")) {
    e->at++;
    BindI128 t = ce_parse_ternary(e);
    if (!ce_peek_op(e, ":")) {
      e->failed = true;
      return bind_i128_from_i64(0);
    }
    e->at++;
    BindI128 f = ce_parse_ternary(e);
    return !bind_i128_is_zero(cond) ? t : f;
  }
  return cond;
}

bool bind_eval_const_expr(const char *expr, const BindConstEnv *env, bool undefined_zero, BindI128 *out) {
  CeEval e;
  memset(&e, 0, sizeof(e));
  e.env = env;
  e.undefined_zero = undefined_zero;
  if (!ce_tokenize(&e, expr) || e.count == 0) {
    free(e.toks);
    return false;
  }
  BindI128 val = ce_parse_ternary(&e);
  bool ok = !e.failed && e.at == e.count;
  free(e.toks);
  if (ok) *out = val;
  return ok;
}

/* ---- C11 Preprocessor ---- */

enum {
  BIND_MAX_EXPAND_STEPS = 50000,
  BIND_MAX_EXPAND_CHARS = 2 * 1024 * 1024
};

void bind_pp_init(BindPP *pp) {
  memset(pp, 0, sizeof(*pp));
}

static void bind_macro_clear(BindMacro *m) {
  free(m->name);
  for (size_t i = 0; i < m->param_count; ++i) free(m->params[i]);
  free(m->params);
  free(m->body);
  memset(m, 0, sizeof(*m));
}

void bind_pp_free(BindPP *pp) {
  bind_strlist_free(&pp->include_dirs);
  for (size_t i = 0; i < pp->macro_count; ++i) bind_macro_clear(&pp->macros[i]);
  free(pp->macros);
  bind_strlist_free(&pp->pragma_once);
  for (size_t i = 0; i < pp->const_macro_count; ++i) {
    free(pp->const_macros[i].name);
    free(pp->const_macros[i].body);
  }
  free(pp->const_macros);
  bind_strlist_free(&pp->unsupported_macros);
  free(pp->pack_stack);
  free(pp->error);
  memset(pp, 0, sizeof(*pp));
}

static BindMacro *pp_find_macro(BindPP *pp, const char *name, size_t nlen) {
  for (size_t i = 0; i < pp->macro_count; ++i) {
    if (strlen(pp->macros[i].name) == nlen && memcmp(pp->macros[i].name, name, nlen) == 0)
      return &pp->macros[i];
  }
  return NULL;
}

static bool pp_set_macro(BindPP *pp, const char *name, bool is_fn, char **params, size_t param_count, const char *body) {
  BindMacro *existing = pp_find_macro(pp, name, strlen(name));
  if (existing) {
    bind_macro_clear(existing);
    existing->name = bind_strdup(name);
    existing->is_fn = is_fn;
    existing->params = params;
    existing->param_count = param_count;
    existing->body = bind_strdup(body);
    return existing->name && existing->body;
  }
  if (pp->macro_count == pp->macro_cap) {
    size_t ncap = pp->macro_cap ? pp->macro_cap * 2 : 64;
    BindMacro *nm = realloc(pp->macros, ncap * sizeof(*nm));
    if (!nm) return false;
    pp->macros = nm;
    pp->macro_cap = ncap;
  }
  BindMacro *m = &pp->macros[pp->macro_count++];
  m->name = bind_strdup(name);
  m->is_fn = is_fn;
  m->params = params;
  m->param_count = param_count;
  m->body = bind_strdup(body);
  return m->name && m->body;
}

bool bind_pp_define_obj(BindPP *pp, const char *name, const char *body) {
  return pp_set_macro(pp, name, false, NULL, 0, body);
}

static void pp_undef_macro(BindPP *pp, const char *name) {
  for (size_t i = 0; i < pp->macro_count; ++i) {
    if (!strcmp(pp->macros[i].name, name)) {
      bind_macro_clear(&pp->macros[i]);
      if (i + 1 < pp->macro_count)
        pp->macros[i] = pp->macros[pp->macro_count - 1];
      pp->macro_count--;
      return;
    }
  }
}

static bool pp_push_const_macro(BindPP *pp, const char *name, const char *body) {
  if (pp->const_macro_count == pp->const_macro_cap) {
    size_t ncap = pp->const_macro_cap ? pp->const_macro_cap * 2 : 32;
    BindStrPair *np = realloc(pp->const_macros, ncap * sizeof(*np));
    if (!np) return false;
    pp->const_macros = np;
    pp->const_macro_cap = ncap;
  }
  pp->const_macros[pp->const_macro_count].name = bind_strdup(name);
  pp->const_macros[pp->const_macro_count].body = bind_strdup(body);
  pp->const_macro_count++;
  return true;
}

static void pp_set_error(BindPP *pp, const char *msg) {
  if (!pp->error) pp->error = bind_strdup(msg);
}

char *bind_pp_strip_comments(const char *text) {
  /* First strip backslash-newline continuations. */
  BindBuf joined;
  bind_buf_init(&joined);
  size_t n = strlen(text);
  for (size_t i = 0; i < n; ) {
    if (text[i] == '\\') {
      if (i + 1 < n && text[i + 1] == '\n') {
        i += 2;
        continue;
      }
      if (i + 2 < n && text[i + 1] == '\r' && text[i + 2] == '\n') {
        i += 3;
        continue;
      }
    }
    bind_buf_push(&joined, text[i++]);
  }
  const char *s = joined.data ? joined.data : "";
  size_t len = joined.len;
  BindBuf out;
  bind_buf_init(&out);
  for (size_t i = 0; i < len; ) {
    char c = s[i];
    if (c == '"' || c == '\'') {
      char q = c;
      bind_buf_push(&out, s[i++]);
      while (i < len) {
        if (s[i] == '\\' && i + 1 < len) {
          bind_buf_push(&out, s[i++]);
          bind_buf_push(&out, s[i++]);
          continue;
        }
        char ch = s[i++];
        bind_buf_push(&out, ch);
        if (ch == q) break;
      }
      continue;
    }
    if (c == '/' && i + 1 < len && s[i + 1] == '*') {
      bind_buf_puts(&out, "  ");
      i += 2;
      while (i < len) {
        if (s[i] == '*' && i + 1 < len && s[i + 1] == '/') {
          bind_buf_puts(&out, "  ");
          i += 2;
          break;
        }
        bind_buf_push(&out, s[i] == '\n' ? '\n' : ' ');
        i++;
      }
      continue;
    }
    if (c == '/' && i + 1 < len && s[i + 1] == '/') {
      while (i < len && s[i] != '\n') {
        bind_buf_push(&out, ' ');
        i++;
      }
      continue;
    }
    bind_buf_push(&out, s[i++]);
  }
  bind_buf_free(&joined);
  return bind_buf_take(&out);
}

static char *pp_expand_defined(BindPP *pp, const char *expr) {
  BindBuf out;
  bind_buf_init(&out);
  size_t i = 0, n = strlen(expr);
  while (i < n) {
    if (ce_is_id_start(expr[i])) {
      size_t start = i++;
      while (i < n && ce_is_id_cont(expr[i])) i++;
      if (i - start == 7 && memcmp(expr + start, "defined", 7) == 0) {
        size_t j = i;
        while (j < n && isspace((unsigned char)expr[j])) j++;
        bool parens = false;
        if (j < n && expr[j] == '(') {
          parens = true;
          j++;
          while (j < n && isspace((unsigned char)expr[j])) j++;
        }
        if (j < n && ce_is_id_start(expr[j])) {
          size_t id_start = j++;
          while (j < n && ce_is_id_cont(expr[j])) j++;
          size_t id_len = j - id_start;
          bool ok = true;
          if (parens) {
            while (j < n && isspace((unsigned char)expr[j])) j++;
            if (j < n && expr[j] == ')') j++;
            else ok = false;
          }
          if (ok) {
            bind_buf_push(&out, pp_find_macro(pp, expr + id_start, id_len) ? '1' : '0');
            i = j;
            continue;
          }
        }
      }
      bind_buf_append(&out, expr + start, i - start);
      continue;
    }
    bind_buf_push(&out, expr[i++]);
  }
  return bind_buf_take(&out);
}

static char *trim_dup(const char *s, size_t len) {
  size_t a = 0, b = len;
  while (a < b && isspace((unsigned char)s[a])) a++;
  while (b > a && isspace((unsigned char)s[b - 1])) b--;
  return bind_strndup(s + a, b - a);
}

static bool pp_split_macro_args(const char *text, size_t n, size_t start,
                                BindStrList *args, size_t *end_pos) {
  if (start >= n || text[start] != '(') return false;
  int depth = 0;
  size_t i = start;
  char in_str = 0;
  BindBuf cur;
  bind_buf_init(&cur);
  while (i < n) {
    char ch = text[i];
    if (in_str) {
      bind_buf_push(&cur, ch);
      if (ch == '\\' && i + 1 < n) {
        i++;
        bind_buf_push(&cur, text[i]);
      } else if (ch == in_str) {
        in_str = 0;
      }
      i++;
      continue;
    }
    if (ch == '"' || ch == '\'') {
      in_str = ch;
      bind_buf_push(&cur, ch);
    } else if (ch == '(') {
      if (depth > 0) bind_buf_push(&cur, ch);
      depth++;
    } else if (ch == ')') {
      depth--;
      if (depth == 0) {
        char *arg = trim_dup(cur.data ? cur.data : "", cur.len);
        if ((arg && arg[0]) || args->count > 0) {
          bind_strlist_push_owned(args, arg);
        } else {
          free(arg);
        }
        bind_buf_free(&cur);
        *end_pos = i + 1;
        return true;
      }
      bind_buf_push(&cur, ch);
    } else if (ch == ',' && depth == 1) {
      char *arg = trim_dup(cur.data ? cur.data : "", cur.len);
      bind_strlist_push_owned(args, arg);
      cur.len = 0;
      if (cur.data) cur.data[0] = '\0';
    } else {
      bind_buf_push(&cur, ch);
    }
    i++;
  }
  bind_buf_free(&cur);
  bind_strlist_free(args);
  return false;
}

typedef struct SeenNode {
  const char *name;
  const struct SeenNode *prev;
} SeenNode;

static bool seen_contains(const SeenNode *seen, const char *name, size_t len) {
  for (const SeenNode *p = seen; p; p = p->prev)
    if (strlen(p->name) == len && memcmp(p->name, name, len) == 0) return true;
  return false;
}

static char *pp_subst_fn_body(const BindMacro *m, const BindStrList *args) {
  /* Step 1: Stringification: single #param (not ##). */
  const char *s = m->body;
  size_t n = strlen(s);
  BindBuf pass1;
  bind_buf_init(&pass1);
  for (size_t i = 0; i < n; ) {
    if (s[i] == '#' && (i == 0 || s[i - 1] != '#') && (i + 1 >= n || s[i + 1] != '#')) {
      size_t j = i + 1;
      while (j < n && isspace((unsigned char)s[j])) j++;
      if (j < n && ce_is_id_start(s[j])) {
        size_t id_start = j++;
        while (j < n && ce_is_id_cont(s[j])) j++;
        size_t id_len = j - id_start;
        bool matched = false;
        for (size_t p = 0; p < m->param_count; ++p) {
          if (strlen(m->params[p]) == id_len && memcmp(m->params[p], s + id_start, id_len) == 0) {
            bind_json_escape(&pass1, args->items[p]);
            i = j;
            matched = true;
            break;
          }
        }
        if (matched) continue;
      }
    }
    bind_buf_push(&pass1, s[i++]);
  }

  /* Step 2: Identifier substitution. */
  const char *p1 = pass1.data ? pass1.data : "";
  size_t p1len = pass1.len;
  BindBuf pass2;
  bind_buf_init(&pass2);
  for (size_t i = 0; i < p1len; ) {
    if (ce_is_id_start(p1[i])) {
      size_t start = i++;
      while (i < p1len && ce_is_id_cont(p1[i])) i++;
      size_t id_len = i - start;
      bool matched = false;
      for (size_t p = 0; p < m->param_count; ++p) {
        if (strlen(m->params[p]) == id_len && memcmp(m->params[p], p1 + start, id_len) == 0) {
          bind_buf_puts(&pass2, args->items[p]);
          matched = true;
          break;
        }
      }
      if (!matched) bind_buf_append(&pass2, p1 + start, id_len);
      continue;
    }
    bind_buf_push(&pass2, p1[i++]);
  }
  bind_buf_free(&pass1);

  /* Step 3: Token pasting: remove \s*##\s*. */
  const char *p2 = pass2.data ? pass2.data : "";
  size_t p2len = pass2.len;
  BindBuf pass3;
  bind_buf_init(&pass3);
  for (size_t i = 0; i < p2len; ) {
    if (p2[i] == '#' && i + 1 < p2len && p2[i + 1] == '#') {
      while (pass3.len > 0 && isspace((unsigned char)pass3.data[pass3.len - 1]))
        pass3.len--;
      if (pass3.data) pass3.data[pass3.len] = '\0';
      i += 2;
      while (i < p2len && isspace((unsigned char)p2[i])) i++;
      continue;
    }
    bind_buf_push(&pass3, p2[i++]);
  }
  bind_buf_free(&pass2);
  return bind_buf_take(&pass3);
}

static bool pp_expand_rec(BindPP *pp, const char *text, const SeenNode *seen,
                          int *steps_left, int *chars_left, BindBuf *out) {
  size_t i = 0, n = strlen(text);
  while (i < n) {
    char ch = text[i];
    if (ch == '"' || ch == '\'') {
      char q = ch;
      size_t j = i + 1;
      while (j < n) {
        if (text[j] == '\\' && j + 1 < n) {
          j += 2;
          continue;
        }
        if (text[j] == q) {
          j++;
          break;
        }
        j++;
      }
      size_t chunk_len = j - i;
      if ((int)chunk_len > *chars_left) {
        pp_set_error(pp, "macro expansion output exceeds limit");
        return false;
      }
      *chars_left -= (int)chunk_len;
      bind_buf_append(out, text + i, chunk_len);
      i = j;
      continue;
    }
    if (ce_is_id_start(ch)) {
      size_t j = i + 1;
      while (j < n && ce_is_id_cont(text[j])) j++;
      size_t id_len = j - i;
      BindMacro *macro = pp_find_macro(pp, text + i, id_len);
      if (macro && !seen_contains(seen, text + i, id_len)) {
        if (!macro->is_fn) {
          (*steps_left)--;
          if (*steps_left < 0) {
            pp_set_error(pp, "macro expansion step limit exceeded");
            return false;
          }
          SeenNode next_seen = {macro->name, seen};
          if (!pp_expand_rec(pp, macro->body, &next_seen, steps_left, chars_left, out))
            return false;
          i = j;
          continue;
        }
        size_t k = j;
        while (k < n && isspace((unsigned char)text[k])) k++;
        BindStrList args = {0};
        size_t end_pos = 0;
        if (pp_split_macro_args(text, n, k, &args, &end_pos)) {
          if (args.count == macro->param_count) {
            (*steps_left)--;
            if (*steps_left < 0) {
              bind_strlist_free(&args);
              pp_set_error(pp, "macro expansion step limit exceeded");
              return false;
            }
            char *body = pp_subst_fn_body(macro, &args);
            bind_strlist_free(&args);
            if (!body) return false;
            if ((int)strlen(body) > *chars_left) {
              free(body);
              pp_set_error(pp, "macro expansion output exceeds limit");
              return false;
            }
            SeenNode next_seen = {macro->name, seen};
            bool ok = pp_expand_rec(pp, body, &next_seen, steps_left, chars_left, out);
            free(body);
            if (!ok) return false;
            i = end_pos;
            continue;
          }
          bind_strlist_free(&args);
        }
      }
      if ((int)id_len > *chars_left) {
        pp_set_error(pp, "macro expansion output exceeds limit");
        return false;
      }
      *chars_left -= (int)id_len;
      bind_buf_append(out, text + i, id_len);
      i = j;
      continue;
    }
    (*chars_left)--;
    if (*chars_left < 0) {
      pp_set_error(pp, "macro expansion output exceeds limit");
      return false;
    }
    bind_buf_push(out, ch);
    i++;
  }
  return true;
}

char *bind_pp_expand(BindPP *pp, const char *text) {
  BindBuf out;
  bind_buf_init(&out);
  int steps = BIND_MAX_EXPAND_STEPS;
  int chars = BIND_MAX_EXPAND_CHARS;
  if (!pp_expand_rec(pp, text, NULL, &steps, &chars, &out)) {
    bind_buf_free(&out);
    return NULL;
  }
  return bind_buf_take(&out);
}

static bool is_regular_file(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static char *pp_dirname(const char *path) {
  if (!path) return NULL;
  const char *slash = strrchr(path, '/');
#ifdef _WIN32
  const char *bslash = strrchr(path, '\\');
  if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
  if (!slash) return bind_strdup(".");
  if (slash == path) return bind_strdup("/");
  return bind_strndup(path, (size_t)(slash - path));
}

static char *pp_join_path(const char *dir, const char *name) {
  BindBuf b;
  bind_buf_init(&b);
  bind_buf_puts(&b, dir);
  if (b.len > 0 && b.data[b.len - 1] != '/'
#ifdef _WIN32
      && b.data[b.len - 1] != '\\'
#endif
  ) {
    bind_buf_push(&b, '/');
  }
  bind_buf_puts(&b, name);
  return bind_buf_take(&b);
}

static char *pp_resolve_include(BindPP *pp, const char *name, const char *current_dir, bool system) {
  BindStrList cands = {0};
  if (!system && current_dir)
    bind_strlist_push_owned(&cands, pp_join_path(current_dir, name));
  for (size_t i = 0; i < pp->include_dirs.count; ++i)
    bind_strlist_push_owned(&cands, pp_join_path(pp->include_dirs.items[i], name));
  if (system && current_dir)
    bind_strlist_push_owned(&cands, pp_join_path(current_dir, name));
  char *resolved = NULL;
  for (size_t i = 0; i < cands.count; ++i) {
    if (is_regular_file(cands.items[i])) {
      resolved = realpath(cands.items[i], NULL);
      if (!resolved) resolved = bind_strdup(cands.items[i]);
      break;
    }
  }
  bind_strlist_free(&cands);
  return resolved;
}

typedef struct {
  bool parent_active;
  bool this_active;
  bool any_taken;
} CondFrame;

static bool cond_is_active(const CondFrame *stack, size_t depth) {
  return depth == 0 || stack[depth - 1].this_active;
}

static bool all_digits(const char *s) {
  if (!s || !*s) return false;
  for (; *s; ++s)
    if (*s < '0' || *s > '9') return false;
  return true;
}

char *bind_pp_preprocess(BindPP *pp, const char *text, const char *current_file, int depth) {
  if (depth > 32) {
    pp_set_error(pp, "include nesting too deep");
    return NULL;
  }
  char *stripped_text = bind_pp_strip_comments(text);
  if (!stripped_text) return NULL;

  char *current_dir = pp_dirname(current_file);
  CondFrame *conds = NULL;
  size_t cond_count = 0, cond_cap = 0;
  BindBuf out;
  bind_buf_init(&out);
  bool first_line = true;

  const char *p = stripped_text;
  while (*p) {
    const char *line_start = p;
    const char *nl = strchr(p, '\n');
    size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
    p = nl ? nl + 1 : p + line_len;
    if (line_len > 0 && line_start[line_len - 1] == '\r') line_len--;

    size_t ls = 0;
    while (ls < line_len && isspace((unsigned char)line_start[ls])) ls++;
    if (ls < line_len && line_start[ls] == '#') {
      size_t ds = ls + 1;
      while (ds < line_len && isspace((unsigned char)line_start[ds])) ds++;
      size_t ce = ds;
      while (ce < line_len && !isspace((unsigned char)line_start[ce])) ce++;
      char *cmd = bind_strndup(line_start + ds, ce - ds);
      char *rest = trim_dup(line_start + ce, line_len - ce);

      if (!strcmp(cmd, "ifdef") || !strcmp(cmd, "ifndef")) {
        bool parent = cond_is_active(conds, cond_count);
        size_t ie = 0;
        while (rest[ie] && !isspace((unsigned char)rest[ie])) ie++;
        bool defined = ie > 0 && pp_find_macro(pp, rest, ie) != NULL;
        bool taken = parent && (!strcmp(cmd, "ifdef") ? defined : !defined);
        if (cond_count == cond_cap) {
          size_t ncap = cond_cap ? cond_cap * 2 : 16;
          CondFrame *nc = realloc(conds, ncap * sizeof(*nc));
          if (!nc) { free(cmd); free(rest); goto fail; }
          conds = nc;
          cond_cap = ncap;
        }
        conds[cond_count++] = (CondFrame){parent, taken, taken};
        free(cmd);
        free(rest);
        continue;
      }
      if (!strcmp(cmd, "if")) {
        bool parent = cond_is_active(conds, cond_count);
        bool taken = false;
        if (parent) {
          char *def_exp = pp_expand_defined(pp, rest);
          char *exp = def_exp ? bind_pp_expand(pp, def_exp) : NULL;
          free(def_exp);
          if (!exp) { free(cmd); free(rest); goto fail; }
          BindI128 val;
          if (bind_eval_const_expr(exp, NULL, true, &val))
            taken = !bind_i128_is_zero(val);
          free(exp);
        }
        if (cond_count == cond_cap) {
          size_t ncap = cond_cap ? cond_cap * 2 : 16;
          CondFrame *nc = realloc(conds, ncap * sizeof(*nc));
          if (!nc) { free(cmd); free(rest); goto fail; }
          conds = nc;
          cond_cap = ncap;
        }
        conds[cond_count++] = (CondFrame){parent, taken, taken};
        free(cmd);
        free(rest);
        continue;
      }
      if (!strcmp(cmd, "elif")) {
        if (cond_count > 0) {
          CondFrame prev = conds[--cond_count];
          bool taken = false;
          if (prev.parent_active && !prev.any_taken) {
            char *def_exp = pp_expand_defined(pp, rest);
            char *exp = def_exp ? bind_pp_expand(pp, def_exp) : NULL;
            free(def_exp);
            if (!exp) { free(cmd); free(rest); goto fail; }
            BindI128 val;
            if (bind_eval_const_expr(exp, NULL, true, &val))
              taken = !bind_i128_is_zero(val);
            free(exp);
          }
          conds[cond_count++] = (CondFrame){prev.parent_active, taken, prev.any_taken || taken};
        }
        free(cmd);
        free(rest);
        continue;
      }
      if (!strcmp(cmd, "else")) {
        if (cond_count > 0) {
          CondFrame prev = conds[--cond_count];
          bool taken = prev.parent_active && !prev.any_taken;
          conds[cond_count++] = (CondFrame){prev.parent_active, taken, true};
        }
        free(cmd);
        free(rest);
        continue;
      }
      if (!strcmp(cmd, "endif")) {
        if (cond_count > 0) cond_count--;
        free(cmd);
        free(rest);
        continue;
      }

      if (!cond_is_active(conds, cond_count)) {
        free(cmd);
        free(rest);
        continue;
      }

      if (!strcmp(cmd, "define")) {
        if (ce_is_id_start(rest[0])) {
          size_t ne = 1;
          while (ce_is_id_cont(rest[ne])) ne++;
          char *mname = bind_strndup(rest, ne);
          if (rest[ne] == '(') {
            const char *close = strchr(rest + ne + 1, ')');
            if (close) {
              char **params = NULL;
              size_t pcount = 0, pcap = 0;
              const char *ps = rest + ne + 1;
              while (ps < close) {
                const char *comma = memchr(ps, ',', (size_t)(close - ps));
                const char *pe = comma ? comma : close;
                char *param = trim_dup(ps, (size_t)(pe - ps));
                if (param && param[0]) {
                  if (pcount == pcap) {
                    size_t ncap = pcap ? pcap * 2 : 8;
                    char **np = realloc(params, ncap * sizeof(*np));
                    if (!np) { free(param); break; }
                    params = np;
                    pcap = ncap;
                  }
                  params[pcount++] = param;
                } else {
                  free(param);
                }
                ps = comma ? comma + 1 : close;
              }
              const char *after = close + 1;
              while (*after && isspace((unsigned char)*after)) after++;
              char *mbody = trim_dup(after, strlen(after));
              pp_set_macro(pp, mname, true, params, pcount, mbody);
              BindBuf umsg;
              bind_buf_init(&umsg);
              bind_buf_printf(&umsg, "macro %s: function-like macros require a C wrapper", mname);
              bind_strlist_push_owned(&pp->unsupported_macros, bind_buf_take(&umsg));
              free(mbody);
            }
          } else if (rest[ne] == '\0' || isspace((unsigned char)rest[ne])) {
            const char *after = rest + ne;
            while (*after && isspace((unsigned char)*after)) after++;
            char *mbody = trim_dup(after, strlen(after));
            pp_set_macro(pp, mname, false, NULL, 0, mbody);
            if (mbody[0]) pp_push_const_macro(pp, mname, mbody);
            free(mbody);
          }
          free(mname);
        }
      } else if (!strcmp(cmd, "undef")) {
        size_t ie = 0;
        while (rest[ie] && !isspace((unsigned char)rest[ie])) ie++;
        if (ie > 0) {
          char *ident = bind_strndup(rest, ie);
          pp_undef_macro(pp, ident);
          free(ident);
        }
      } else if (!strcmp(cmd, "include")) {
        if ((rest[0] == '"' || rest[0] == '<')) {
          bool is_sys = rest[0] == '<';
          char close_c = is_sys ? '>' : '"';
          const char *end = strchr(rest + 1, close_c);
          if (end && end > rest + 1) {
            char *inc_name = bind_strndup(rest + 1, (size_t)(end - (rest + 1)));
            char *inc_path = pp_resolve_include(pp, inc_name, current_dir, is_sys);
            free(inc_name);
            if (inc_path) {
              if (!bind_strlist_contains(&pp->pragma_once, inc_path)) {
                char *inc_text = bind_read_file(inc_path, NULL);
                if (inc_text) {
                  char *inc_out = bind_pp_preprocess(pp, inc_text, inc_path, depth + 1);
                  free(inc_text);
                  if (!inc_out) {
                    free(inc_path);
                    free(cmd);
                    free(rest);
                    goto fail;
                  }
                  if (!first_line) bind_buf_push(&out, '\n');
                  bind_buf_puts(&out, inc_out);
                  first_line = false;
                  free(inc_out);
                }
              }
              free(inc_path);
            }
          }
        }
      } else if (!strcmp(cmd, "pragma")) {
        if (!strcmp(rest, "once") && current_file) {
          char *res = realpath(current_file, NULL);
          if (!res) res = bind_strdup(current_file);
          bind_strlist_add_unique(&pp->pragma_once, res);
          free(res);
        } else if (!strncmp(rest, "pack", 4)) {
          const char *q = rest + 4;
          while (*q && isspace((unsigned char)*q)) q++;
          if (*q == '(') {
            const char *close = strrchr(q + 1, ')');
            if (close) {
              char *parg = trim_dup(q + 1, (size_t)(close - (q + 1)));
              if (!strncmp(parg, "push", 4)) {
                if (pp->pack_count == pp->pack_cap) {
                  size_t ncap = pp->pack_cap ? pp->pack_cap * 2 : 8;
                  int *np = realloc(pp->pack_stack, ncap * sizeof(*np));
                  if (np) { pp->pack_stack = np; pp->pack_cap = ncap; }
                }
                if (pp->pack_count < pp->pack_cap)
                  pp->pack_stack[pp->pack_count++] = pp->current_pack;
                const char *last_comma = strrchr(parg, ',');
                if (last_comma) {
                  char *num = trim_dup(last_comma + 1, strlen(last_comma + 1));
                  if (all_digits(num)) {
                    pp->current_pack = atoi(num);
                    if (!first_line) bind_buf_push(&out, '\n');
                    bind_buf_printf(&out, "__DYN_PACK_SET__(%d);", pp->current_pack);
                    first_line = false;
                  }
                  free(num);
                }
              } else if (!strncmp(parg, "pop", 3)) {
                pp->current_pack = pp->pack_count > 0 ? pp->pack_stack[--pp->pack_count] : 0;
                if (!first_line) bind_buf_push(&out, '\n');
                bind_buf_printf(&out, "__DYN_PACK_SET__(%d);", pp->current_pack);
                first_line = false;
              } else if (parg[0] == '\0') {
                pp->current_pack = 0;
                if (!first_line) bind_buf_push(&out, '\n');
                bind_buf_puts(&out, "__DYN_PACK_SET__(0);");
                first_line = false;
              } else if (all_digits(parg)) {
                pp->current_pack = atoi(parg);
                if (!first_line) bind_buf_push(&out, '\n');
                bind_buf_printf(&out, "__DYN_PACK_SET__(%d);", pp->current_pack);
                first_line = false;
              }
              free(parg);
            }
          }
        }
      }
      free(cmd);
      free(rest);
      continue;
    }

    if (!cond_is_active(conds, cond_count)) continue;
    char *line = bind_strndup(line_start, line_len);
    char *expanded = bind_pp_expand(pp, line);
    free(line);
    if (!expanded) goto fail;
    if (!first_line) bind_buf_push(&out, '\n');
    bind_buf_puts(&out, expanded);
    first_line = false;
    free(expanded);
  }

  free(conds);
  free(current_dir);
  free(stripped_text);
  return bind_buf_take(&out);

fail:
  free(conds);
  free(current_dir);
  free(stripped_text);
  bind_buf_free(&out);
  return NULL;
}
