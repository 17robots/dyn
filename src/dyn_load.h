#ifndef DYN_LOAD_H
#define DYN_LOAD_H
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "dyn_hash.h"
#ifndef _WIN32
extern char *realpath(const char *, char *);
#endif

/* #load reads a file next to the source that names it. The path must be relative without `..` so a module cannot read outside its directory. */
#define DYN_MAX_LOAD_BYTES (64u * 1024u * 1024u)

static inline bool dyn_load_within(const char *root, const char *path) {
  size_t n = strlen(root);
  if (!n) return false;
#ifdef _WIN32
  if (n > 1 && (root[n - 1] == '/' || root[n - 1] == '\\')) {
    return !_strnicmp(root, path, n);
  }
  return !_strnicmp(root, path, n) &&
         (path[n] == 0 || path[n] == '/' || path[n] == '\\');
#else
  if (n == 1 && root[0] == '/') return path[0] == '/';
  return !strncmp(root, path, n) && (path[n] == 0 || path[n] == '/');
#endif
}

static inline char *dyn_load_path(const char *source_path, const char *relative, size_t length) {
  if (!length || relative[0] == '/' || memchr(relative, '\\', length) ||
      memchr(relative, 0, length))
    return NULL;
#ifdef _WIN32
  if (memchr(relative, ':', length)) return NULL;
#endif
  for (size_t i = 0; i < length;) {
    size_t end = i;
    while (end < length && relative[end] != '/')
      ++end;
    if (end - i == 2 && relative[i] == '.' && relative[i + 1] == '.')
      return NULL;
    i = end + 1;
  }
  const char *slash = strrchr(source_path, '/');
#ifdef _WIN32
  const char *bslash = strrchr(source_path, '\\');
  if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
  size_t dir_len;
  const char *dir_src;
  if (!slash) {
    dir_src = ".";
    dir_len = 1;
  } else if (slash == source_path) {
    dir_src = "/";
    dir_len = 1;
  } else {
    dir_src = source_path;
    dir_len = (size_t)(slash - source_path);
#ifdef _WIN32
    if (dir_len == 2 && dir_src[1] == ':') dir_len = 3;
#endif
  }
  char *dir_buf = (char *)malloc(dir_len + 1);
  if (!dir_buf) return NULL;
  memcpy(dir_buf, dir_src, dir_len);
  dir_buf[dir_len] = 0;
  bool trailing_sep = dir_buf[dir_len - 1] == '/'
#ifdef _WIN32
                      || dir_buf[dir_len - 1] == '\\'
#endif
      ;
  size_t sep = trailing_sep ? 0 : 1;
  char *out = (char *)malloc(dir_len + sep + length + 1);
  if (!out) {
    free(dir_buf);
    return NULL;
  }
  memcpy(out, dir_buf, dir_len);
  if (sep) out[dir_len] = '/';
  memcpy(out + dir_len + sep, relative, length);
  out[dir_len + sep + length] = 0;
#ifdef _WIN32
  char *real_dir = _fullpath(NULL, dir_buf, 0);
  char *real_out = _fullpath(NULL, out, 0);
  free(dir_buf);
  free(out);
  if (!real_dir || !real_out || !dyn_load_within(real_dir, real_out)) {
    free(real_dir);
    free(real_out);
    return NULL;
  }
  free(real_dir);
  return real_out;
#else
  char *real_dir = realpath(dir_buf, NULL);
  free(dir_buf);
  if (!real_dir) {
    free(out);
    return NULL;
  }
  char *real_out = realpath(out, NULL);
  if (real_out) {
    bool ok = dyn_load_within(real_dir, real_out);
    free(real_dir);
    free(out);
    if (!ok) {
      free(real_out);
      return NULL;
    }
    return real_out;
  }
  if (errno == ENOENT) {
    bool escaped = false;
    for (size_t i = dir_len + sep; out[i]; ++i) {
      if (out[i] == '/') {
        out[i] = 0;
        char *anc = realpath(out, NULL);
        out[i] = '/';
        if (anc) {
          if (!dyn_load_within(real_dir, anc)) escaped = true;
          free(anc);
        } else if (errno != ENOENT) {
          escaped = true;
        }
        if (escaped) break;
      }
    }
    struct stat st;
    if (!escaped && lstat(out, &st) != 0 && errno == ENOENT) {
      free(real_dir);
      return out;
    }
  }
  free(real_dir);
  free(out);
  return NULL;
#endif
}
static inline unsigned char *dyn_load_read(const char *path, size_t *length) {
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  long size = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
  unsigned char *data = NULL;
  if (size >= 0 && (unsigned long)size <= DYN_MAX_LOAD_BYTES &&
      !fseek(f, 0, SEEK_SET) && (data = malloc((size_t)size + 1))) {
    *length = fread(data, 1, (size_t)size, f);
    if (*length != (size_t)size || ferror(f)) {
      free(data);
      data = NULL;
    }
  }
  fclose(f);
  return data;
}
/* A load argument may contain lexer trivia between its tokens. Unknown or escaped spellings fail closed instead of trusting an incomplete dependency list; semantic analysis remains responsible for diagnostics. */
static inline size_t dyn_load_trivia(const char *text, size_t length, size_t at) {
  for (;;) {
    while (at < length && (text[at] == ' ' || text[at] == '\t' ||
           text[at] == '\r' || text[at] == '\n' || text[at] == '\f' || text[at] == '\v')) ++at;
    if (at + 1 >= length || text[at] != '/') return at;
    if (text[at + 1] == '/') {
      while (at < length && text[at] != '\n') ++at;
    } else if (text[at + 1] == '*') {
      at += 2;
      while (at + 1 < length && !(text[at] == '*' && text[at + 1] == '/')) ++at;
      if (at + 1 >= length) return length;
      at += 2;
    } else return at;
  }
}

/* Calls visit with the path of every file text's #load calls read, in
   order. Returns false when a call cannot be read exactly or visit does,
   so an incomplete dependency list never passes for a complete one. */
static inline bool dyn_load_scan(const char *source_path, const char *text, size_t length,
                                 bool (*visit)(const char *path, void *context), void *context) {
  static const char marker[] = "#load";
  /* Most files call no #load: find the marker anywhere before reading the
     text token by token. */
  const char *probe = text, *end = text + length;
  while ((probe = memchr(probe, '#', (size_t)(end - probe))) &&
         ((size_t)(end - probe) < sizeof(marker) - 1 || memcmp(probe, marker, sizeof(marker) - 1)))
    ++probe;
  if (!probe) return true;
  for (size_t i = 0; i + sizeof(marker) - 1 <= length; ++i) {
    size_t token = dyn_load_trivia(text, length, i);
    if (token != i) {
      if (token >= length) break;
      i = token;
    }
    if (text[i] == '"' || text[i] == '\'') {
      char quote = text[i++];
      while (i < length && text[i] != quote) {
        if (text[i] == '\\' && i + 1 < length) ++i;
        ++i;
      }
      continue;
    }
    if (length - i < sizeof(marker) - 1 || memcmp(text + i, marker, sizeof(marker) - 1)) continue;
    size_t at = dyn_load_trivia(text, length, i + sizeof(marker) - 1);
    if (at >= length || text[at] != '(') return false;
    at = dyn_load_trivia(text, length, at + 1);
    if (at >= length || text[at] != '"') return false;
    size_t start = ++at;
    while (at < length && text[at] != '"' && text[at] != '\n') {
      if (text[at] == '\\') return false;
      ++at;
    }
    if (at >= length || text[at] != '"') return false;
    char *path = dyn_load_path(source_path, text + start, at - start);
    bool ok = path && visit(path, context);
    free(path);
    if (!ok) return false;
    i = at;
  }
  return true;
}
static inline bool dyn_load_hash_file(const char *path, void *context) {
  uint64_t *hash = (uint64_t *)context;
  size_t size = 0;
  unsigned char *data = dyn_load_read(path, &size);
  if (!data) return false;
  *hash = dyn_hash_bytes(*hash, data, size);
  free(data);
  return true;
}
/* Folds loaded-file contents into source keys. Failure must remain zero so
   unavailable dependencies cannot accidentally produce reusable artifacts. */
static inline uint64_t dyn_load_hash(uint64_t hash, const char *source_path, const char *text, size_t length) {
  if (!hash) return 0;
  return dyn_load_scan(source_path, text, length, dyn_load_hash_file, &hash) ? hash : 0;
}
#endif
