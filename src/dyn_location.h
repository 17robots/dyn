#ifndef DYN_LOCATION_H
#define DYN_LOCATION_H
#include "dyn.h"
#include <stdlib.h>
#include <string.h>

/* Immutable original-source line tables, owned by one code generation pass. */
typedef struct {
  const char *text;
  size_t *lines, count;
} DynLocationFile;
typedef struct { DynLocationFile *files; size_t count; } DynLocationIndex;
static inline void dyn_location_free(DynLocationIndex *index) {
  for (size_t i = 0; i < index->count; ++i) free(index->files[i].lines);
  free(index->files); memset(index, 0, sizeof(*index));
}
static inline bool dyn_location_build(DynLocationIndex *index, const DynSource *s) {
  index->files = (DynLocationFile*)calloc(s->map_count + 1, sizeof(*index->files));
  if (!index->files) return false;
  index->count = s->map_count + 1;
  for (size_t i = 0; i < index->count; ++i) {
    DynLocationFile *file = &index->files[i];
    file->text = i ? s->text + s->maps[i - 1].start : s->text;
    size_t length = i ? s->maps[i - 1].end - s->maps[i - 1].start : s->length;
    size_t count = 1;
    for (size_t j = 0; j < length; ++j) count += file->text[j] == '\n';
    if (count > SIZE_MAX / sizeof(*file->lines)) { dyn_location_free(index); return false; }
    file->lines = (size_t*)malloc(count * sizeof(*file->lines));
    if (!file->lines) { dyn_location_free(index); return false; }
    file->lines[file->count++] = 0;
    for (size_t j = 0; j < length; ++j)
      if (file->text[j] == '\n') file->lines[file->count++] = j + 1;
  }
  return true;
}
static inline void dyn_location_get(const DynLocationIndex *index, const DynSource *s, size_t byte, const char **path, unsigned *line, unsigned *column) {
  size_t mi = dyn_source_map_index(s, byte);
  size_t length, offset;
  if (mi != SIZE_MAX) {
    const DynSourceMap *m = &s->maps[mi];
    *path = m->path;
    length = m->end - m->start;
    offset = byte - m->start;
  } else {
    *path = s->path;
    length = s->length;
    offset = byte;
  }
  if (offset > length) offset = length;
  /* Code generation asks for one function's statements in order, so probe
     the previous line cursor before falling back to binary search. */
  static DYN_THREAD_LOCAL const size_t *last_lines;
  static DYN_THREAD_LOCAL size_t last_first;
  size_t fi = mi != SIZE_MAX ? mi + 1 : 0;
  const DynLocationFile *file = fi < index->count ? &index->files[fi] : NULL;
  if (file && file->count) {
    size_t first;
    if (file->lines == last_lines && last_first >= 1 && last_first <= file->count &&
        file->lines[last_first - 1] <= offset) {
      size_t probe = last_first;
      if (probe == file->count || offset < file->lines[probe]) {
        first = probe;
        goto resolved;
      }
      for (unsigned step = 0; step < 4 && probe < file->count; ++step) {
        ++probe;
        if (probe == file->count || offset < file->lines[probe]) {
          first = probe;
          last_first = first;
          goto resolved;
        }
      }
    }
    first = 0;
    size_t end = file->count;
    while (first < end) {
      size_t mid = first + (end - first) / 2;
      if (file->lines[mid] <= offset) first = mid + 1;
      else end = mid;
    }
    last_lines = file->lines;
    last_first = first;
  resolved:
    *line = (unsigned)first;
    *column = (unsigned)(offset - file->lines[first - 1] + 1);
    return;
  }
  dyn_source_location(s, byte, path, line, column);
}
#endif
