#ifndef DYN_SYMBOLS_H
#define DYN_SYMBOLS_H
/* Module-owned names are "dyn_m" + the hex digits of the module's import
   path + "_" + name in the rewritten source (src/module_rewrite.c symbol),
   so the path comes back from the name alone. The object-file symbol is the
   readable form: heap.io.println. Header-only: every tool links it. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
static inline bool dyn_symbol_append(char *out, size_t capacity, size_t *used, const char *text, size_t length) {
  if (length >= capacity - *used) return false;
  memcpy(out + *used, text, length);
  *used += length;
  out[*used] = 0;
  return true;
}
static inline size_t dyn_module_prefix_length(const char *text, size_t length) {
  if (length < 9 || memcmp(text, "dyn_m", 5)) return 0;
  size_t i = 5;
  while (i < length && ((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f'))) ++i;
  if (i == 5 || (i - 5) % 2 || i >= length || text[i] != '_' || i + 1 >= length) return 0;
  return i + 1;
}
static inline size_t dyn_module_prefix_path(const char *text, size_t prefix, char *out, size_t capacity) {
  size_t n = 0;
  if (!capacity) return 0;
  for (size_t i = 5; i + 2 <= prefix - 1 && n + 1 < capacity; i += 2) {
    unsigned high = text[i] <= '9' ? (unsigned)(text[i] - '0') : (unsigned)(text[i] - 'a' + 10);
    unsigned low = text[i + 1] <= '9' ? (unsigned)(text[i + 1] - '0') : (unsigned)(text[i + 1] - 'a' + 10);
    out[n++] = (char)(high * 16 + low);
  }
  out[n] = 0;
  return n;
}
static inline uint64_t dyn_module_owner_value(const char *path) {
  uint64_t h = UINT64_C(1469598103934665603);
  for (; *path; ++path) h = (h ^ (unsigned char)*path) * UINT64_C(1099511628211);
  return h ? h : 1;
}
/* heap/io -> heap.io; ./drivers/uart -> drivers.uart; ./../shared -> ^.shared. */
static inline bool dyn_symbol_readable_path(const char *path, char *out, size_t capacity, size_t *used) {
  if (!strncmp(path, "./", 2)) path += 2;
  while (*path) {
    const char *end = strchr(path, '/');
    size_t length = end ? (size_t)(end - path) : strlen(path);
    if (length == 2 && !memcmp(path, "..", 2)) {
      if (!dyn_symbol_append(out, capacity, used, "^", 1)) return false;
    } else if (length && !dyn_symbol_append(out, capacity, used, path, length)) return false;
    if (!end) break;
    path = end + 1;
    if (*path && !dyn_symbol_append(out, capacity, used, ".", 1)) return false;
  }
  return true;
}
static inline size_t dyn_symbol_readable(const char *name, char *out, size_t capacity) {
  size_t length = strlen(name), used = 0;
  if (!capacity) return 0;
  out[0] = 0;
  size_t prefix = dyn_module_prefix_length(name, length);
  if (!prefix) {
    if (!dyn_symbol_append(out, capacity, &used, name, length)) return 0;
    return used;
  }
  char path[2048];
  dyn_module_prefix_path(name, prefix, path, sizeof(path));
  if (!dyn_symbol_readable_path(path, out, capacity, &used) || !dyn_symbol_append(out, capacity, &used, ".", 1) ||
      !dyn_symbol_append(out, capacity, &used, name + prefix, length - prefix))
    return 0;
  return used;
}
#endif
