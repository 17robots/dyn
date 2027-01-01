#ifndef DYN_DECL_HASH_H
#define DYN_DECL_HASH_H

#include "dyn_hash.h"
#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Hash canonical Dyn token stream in [src, src+len), ignoring whitespace and
   line/block comments while preserving string/char literals and token boundaries. */
static inline uint64_t dyn_decl_hash_tokens(const char *src, size_t len, uint64_t seed) {
  uint64_t h = seed ? seed : DYN_HASH_K0;
  size_t i = 0;
  while (i < len) {
    unsigned char c = (unsigned char)src[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++i;
      continue;
    }
    if (c == '/' && i + 1 < len && src[i + 1] == '/') {
      i += 2;
      while (i < len && src[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < len && src[i + 1] == '*') {
      i += 2;
      unsigned depth = 1;
      while (i < len && depth) {
        if (src[i] == '/' && i + 1 < len && src[i + 1] == '*') {
          ++depth;
          i += 2;
        } else if (src[i] == '*' && i + 1 < len && src[i + 1] == '/') {
          --depth;
          i += 2;
        } else {
          ++i;
        }
      }
      continue;
    }
    size_t start = i;
    if (c == '"' || c == '\'') {
      char q = (char)c;
      ++i;
      while (i < len) {
        if (src[i] == '\\' && i + 1 < len) {
          i += 2;
        } else if (src[i] == q) {
          ++i;
          break;
        } else {
          ++i;
        }
      }
    } else if (isalpha(c) || c == '_' || c == '#') {
      ++i;
      while (i < len && (isalnum((unsigned char)src[i]) || src[i] == '_')) ++i;
    } else if (isdigit(c)) {
      ++i;
      while (i < len && (isalnum((unsigned char)src[i]) || src[i] == '_' || src[i] == '.')) ++i;
    } else {
      /* Multi-char operators stay distinct from single-char tokens via boundary separator. */
      ++i;
      if (i < len && (src[i] == '=' || src[i] == '>' || src[i] == '<' ||
                      src[i] == '&' || src[i] == '|' || src[i] == '.' || src[i] == ':')) {
        ++i;
      }
    }
    h = dyn_hash_bytes(h, src + start, i - start);
    h = dyn_hash_u64(h, UINT64_C(0xff));
  }
  return h ? h : 1;
}

/* For a function declaration slice, find byte offset of the top-level `{` opening
   its body. Returns `len` if no body block is present (e.g. extern fn). */
static inline size_t dyn_decl_fn_sig_end(const char *src, size_t len) {
  int paren = 0, bracket = 0, angle = 0;
  size_t i = 0;
  while (i < len) {
    char c = src[i];
    if (c == '/' && i + 1 < len && src[i + 1] == '/') {
      i += 2;
      while (i < len && src[i] != '\n') ++i;
      continue;
    }
    if (c == '"' || c == '\'') {
      char q = c;
      ++i;
      while (i < len) {
        if (src[i] == '\\' && i + 1 < len) i += 2;
        else if (src[i] == q) { ++i; break; }
        else ++i;
      }
      continue;
    }
    if (c == '(') ++paren;
    else if (c == ')' && paren > 0) --paren;
    else if (c == '[') ++bracket;
    else if (c == ']' && bracket > 0) --bracket;
    else if (c == '<' && paren == 0 && bracket == 0) ++angle;
    else if (c == '>' && angle > 0) --angle;
    else if (c == '{' && paren == 0 && bracket == 0 && angle == 0) return i;
    ++i;
  }
  return len;
}

/* Compute (sig_hash, body_hash) for a declaration slice.
   - `is_function == true`: sig_hash covers everything before `{`, body_hash covers `{...}`.
   - `is_function == false`: sig_hash and body_hash both cover the canonical declaration tokens. */
static inline void dyn_decl_compute_hashes(const char *src, size_t len, bool is_function,
                                           uint64_t *out_sig, uint64_t *out_body) {
  if (!src || !len) {
    if (out_sig) *out_sig = 0;
    if (out_body) *out_body = 0;
    return;
  }
  if (is_function) {
    size_t split = dyn_decl_fn_sig_end(src, len);
    uint64_t sh = dyn_decl_hash_tokens(src, split, UINT64_C(0x51600001));
    uint64_t bh = split < len ? dyn_decl_hash_tokens(src + split, len - split, UINT64_C(0xb0d70001)) : sh;
    if (out_sig) *out_sig = sh;
    if (out_body) *out_body = bh;
  } else {
    uint64_t h = dyn_decl_hash_tokens(src, len, UINT64_C(0x51600002));
    if (out_sig) *out_sig = h;
    if (out_body) *out_body = h;
  }
}

#endif
