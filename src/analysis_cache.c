#define _POSIX_C_SOURCE 200809L
#include "dyn_load.h"
#include "analysis_cache.h"
#include "dyn_hash.h"
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Bound retained projects. Oversized sources still analyze without caching. */
enum {
  ANALYSIS_CACHE_LIMIT = 4,
  ANALYSIS_CACHE_SOURCE_LIMIT = 16 * 1024 * 1024,
  ANALYSIS_CACHE_BYTE_LIMIT = 128 * 1024 * 1024
};
typedef struct {
  char **directories;
  size_t directory_count, directory_capacity;
  uint64_t *directory_stamps;
  char **files;
  size_t file_count, file_capacity;
} AnalysisInventory;
struct DynAnalysisCacheEntry {
  char *root;
  AnalysisInventory inv;
  uint64_t fingerprint, used;
  size_t bytes;
  DynAnalysisSnapshot *snapshot;
  struct DynAnalysisCacheEntry *next;
};
struct DynModuleBinding {
  char *root;
  char *module_dir;
  AnalysisInventory inv;
  uint64_t fingerprint, used;
  DynAnalysisSnapshot *snapshot;
  struct DynModuleBinding *next;
};
struct DynModuleSnapshotEntry {
  DynAnalysisSnapshot *snapshot;
  size_t bytes;
  struct DynModuleSnapshotEntry *next;
};
/* This cache stores payloads only; source maps and disk validation continue
   through project loading on every request. No mtime-only invalidation. */
struct DynInterfaceCacheEntry {
  char *key, *data;
  size_t key_length, length;
  uint64_t key_hash, source_hash, interface_hash;
  struct DynInterfaceCacheEntry *next;
};
/* Account owned capacities, not just source bytes. Cached AST snapshots do not
   need to retain a second syntax tree. Saturation rejects oversized entries. */
static size_t retained_add(size_t total, size_t count, size_t width) {
  return width && count > (SIZE_MAX - total) / width ? SIZE_MAX : total + count * width;
}
static size_t retained_index(size_t total, const DynNameIndex *index) {
  return retained_add(total, index->capacity, sizeof(DynNameSlot));
}
static size_t snapshot_bytes(const DynSource *s, const DynAstProgram *a) {
  size_t total = sizeof(DynAnalysisSnapshot) + 2; /* Text terminators. */
  total = retained_add(total, s->length, 1);
  total = retained_add(total, s->path ? strlen(s->path) + 1 : 0, 1);
  total = retained_add(total, s->dependency_count, sizeof(*s->dependency_sources));
  total = retained_add(total, s->map_count, sizeof(*s->maps));
  for (size_t i = 0; i < s->map_count; ++i) {
    total = retained_add(total, strlen(s->maps[i].path) + 1, 1);
  }
  total = retained_add(total, s->modules.count, sizeof(*s->modules.modules));
  for (size_t i = 0; i < s->modules.count; ++i) {
    const DynModuleInfo *m = &s->modules.modules[i];
    if (m->dir) total = retained_add(total, strlen(m->dir) + 1, 1);
    if (m->symbol_path) total = retained_add(total, strlen(m->symbol_path) + 1, 1);
    total = retained_add(total, m->alias_count, sizeof(*m->aliases));
    for (size_t j = 0; j < m->alias_count; ++j)
      if (m->aliases[j].name) total = retained_add(total, strlen(m->aliases[j].name) + 1, 1);
  }
#define OWNED(array, capacity) total = retained_add(total, a->capacity, sizeof(*a->array))
  OWNED(expressions, expression_capacity);
  OWNED(items, item_capacity);
  OWNED(fields, field_capacity);
  OWNED(structs, struct_capacity);
  OWNED(enums, enum_capacity);
  OWNED(variants, variant_capacity);
  OWNED(params, param_capacity);
  OWNED(functions, function_capacity);
  OWNED(globals, global_capacity);
  OWNED(pointers, pointer_capacity);
  OWNED(arrays, array_capacity);
  OWNED(const_vals, const_val_capacity);
  OWNED(slices, slice_capacity);
  OWNED(fn_types, fn_type_capacity);
  OWNED(fn_type_params, fn_type_param_capacity);
  OWNED(aliases, alias_capacity);
  OWNED(strings, string_capacity);
  OWNED(statements, statement_capacity);
  OWNED(patterns, pattern_capacity);
  OWNED(case_arms, case_arm_capacity);
  OWNED(children, child_capacity);
  OWNED(locals, local_capacity);
  OWNED(dyn_array_cache, dyn_array_cache_capacity);
  OWNED(fallible_cache, fallible_cache_capacity);
#undef OWNED
  if (a->global_init_order) total = retained_add(total, a->global_count, sizeof(*a->global_init_order));
  for (size_t i = 0; i < a->string_count; ++i)
    total = retained_add(total, a->strings[i].length + 1, 1);
  total = retained_index(total, &a->struct_names);
  total = retained_index(total, &a->enum_names);
  total = retained_index(total, &a->alias_names);
  for (size_t i = 0; i < a->struct_count; ++i) total = retained_index(total, &a->structs[i].field_names);
  for (size_t i = 0; i < a->enum_count; ++i) total = retained_index(total, &a->enums[i].variant_names);
  return total;
}
static void analysis_interface_drop(DynAnalysisCache *cache, DynInterfaceCacheEntry **at) {
  DynInterfaceCacheEntry *entry = *at;
  *at = entry->next;
  --cache->interface_count;
  cache->interface_bytes -= entry->key_length + entry->length;
  free(entry->key); free(entry->data); free(entry);
}
static bool analysis_interface_hash(const DynSources *sources, size_t *length, uint64_t *hash_out) {
  if (sources->count && !dyn_work_step(&sources->items[0].context, 0)) return false;
  const size_t limit = 8u * 1024u * 1024u;
  const char *target = sources->count ? dyn_context_target(&sources->items[0].context)->triple : "";
  size_t target_len = strlen(target) + 1;
  size_t total = target_len;
  uint64_t hash = dyn_hash_bytes(UINT64_C(14695981039346656037), target, target_len);
  for (size_t i = 0; i < sources->count; ++i) {
    const DynSource *source = &sources->items[i];
    size_t path = strlen(source->path) + 1;
    if (path > limit - total) return false;
    total += path;
    if (sizeof(size_t) > limit - total) return false;
    total += sizeof(size_t);
    if (source->length > limit - total) return false;
    total += source->length;
    hash = dyn_hash_bytes(hash, source->path, path);
    hash = dyn_hash_bytes(hash, &source->length, sizeof(source->length));
    hash = dyn_hash_bytes(hash, source->text, source->length);
  }
  *length = total;
  *hash_out = hash;
  return true;
}
static bool analysis_interface_matches(const DynInterfaceCacheEntry *entry, const DynSources *sources) {
  const char *target = sources->count ? dyn_context_target(&sources->items[0].context)->triple : "";
  size_t at = strlen(target) + 1;
  if (at > entry->key_length || memcmp(entry->key, target, at)) return false;
  for (size_t i = 0; i < sources->count; ++i) {
    const DynSource *source = &sources->items[i];
    size_t path = strlen(source->path) + 1;
    if (path > entry->key_length - at || memcmp(entry->key + at, source->path, path)) return false;
    at += path;
    if (sizeof(source->length) > entry->key_length - at ||
        memcmp(entry->key + at, &source->length, sizeof(source->length)))
      return false;
    at += sizeof(source->length);
    if (source->length > entry->key_length - at ||
        memcmp(entry->key + at, source->text, source->length))
      return false;
    at += source->length;
  }
  return at == entry->key_length;
}
static char *analysis_interface_key(const DynSources *sources, size_t *length, uint64_t *hash_out) {
  size_t total = 0;
  uint64_t hash = 0;
  if (!analysis_interface_hash(sources, &total, &hash)) return NULL;
  const char *target = sources->count ? dyn_context_target(&sources->items[0].context)->triple : "";
  char *key = malloc(total);
  if (!key) return NULL;
  size_t at = strlen(target) + 1;
  memcpy(key, target, at);
  for (size_t i = 0; i < sources->count; ++i) {
    const DynSource *source = &sources->items[i];
    size_t path = strlen(source->path) + 1;
    memcpy(key + at, source->path, path); at += path;
    memcpy(key + at, &source->length, sizeof(source->length)); at += sizeof(source->length);
    memcpy(key + at, source->text, source->length); at += source->length;
  }
  *length = total;
  *hash_out = hash;
  return key;
}
bool dyn_analysis_interface_get(DynAnalysisCache *cache, const DynSources *sources,
                                DynInterface *out) {
  size_t length = 0;
  uint64_t key_hash = 0;
  if (analysis_interface_hash(sources, &length, &key_hash)) {
    for (DynInterfaceCacheEntry **at = &cache->interfaces; *at; at = &(*at)->next) {
      DynInterfaceCacheEntry *entry = *at;
      if (entry->key_length != length || entry->key_hash != key_hash ||
          !analysis_interface_matches(entry, sources))
        continue;
      char *data = malloc(entry->length + 1);
      if (!data) break;
      memcpy(data, entry->data, entry->length + 1);
      *out = (DynInterface){data, entry->length, entry->source_hash, entry->interface_hash};
      *at = entry->next; entry->next = cache->interfaces; cache->interfaces = entry;
      ++cache->interface_hits; return true;
    }
  }
  ++cache->interface_misses; return false;
}
void dyn_analysis_interface_put(DynAnalysisCache *cache, const DynSources *sources,
                                const DynInterface *value) {
  if (sources->count && !dyn_work_step(&sources->items[0].context, 0)) return;
  const size_t limit = cache->interface_byte_limit ? cache->interface_byte_limit : DYN_ANALYSIS_INTERFACE_BYTES;
  const size_t entries = cache->interface_entry_limit ? cache->interface_entry_limit : DYN_ANALYSIS_INTERFACE_ENTRIES;
  size_t length = 0;
  uint64_t key_hash = 0;
  char *key = analysis_interface_key(sources, &length, &key_hash);
  if (!key) return;
  if (value->length > limit - length) { free(key); return; }
  DynInterfaceCacheEntry *entry = calloc(1, sizeof(*entry));
  char *data = malloc(value->length + 1);
  if (!entry || !data) { free(entry); free(data); free(key); return; }
  memcpy(data, value->data, value->length + 1);
  *entry = (DynInterfaceCacheEntry){key, data, length, value->length,
      key_hash, value->source_hash, value->interface_hash, NULL};
  for (DynInterfaceCacheEntry **at = &cache->interfaces; *at;) {
    if ((*at)->key_length == length && (*at)->key_hash == key_hash &&
        !memcmp((*at)->key, key, length))
      analysis_interface_drop(cache, at);
    else
      at = &(*at)->next;
  }
  while (cache->interfaces && (cache->interface_count >= entries ||
         length + value->length > limit - cache->interface_bytes)) {
    DynInterfaceCacheEntry **last = &cache->interfaces;
    while ((*last)->next) last = &(*last)->next;
    analysis_interface_drop(cache, last);
  }
  entry->next = cache->interfaces; cache->interfaces = entry;
  ++cache->interface_count; cache->interface_bytes += length + value->length;
}
static void analysis_module_drop(DynAnalysisCache *cache, DynModuleSnapshotEntry **at) {
  DynModuleSnapshotEntry *entry = *at;
  *at = entry->next;
  --cache->module_count; cache->module_bytes -= entry->bytes;
  dyn_analysis_snapshot_release(entry->snapshot); free(entry);
}
static bool analysis_str_equal(const char *a, const char *b) {
  if (a == b) return true;
  if (!a || !b) return false;
  return !strcmp(a, b);
}
static bool analysis_module_equal(const DynSource *a, const DynSource *b) {
  if (strcmp(a->path, b->path) || a->length != b->length ||
      memcmp(a->text, b->text, a->length) || a->map_count != b->map_count ||
      a->module_id != b->module_id || a->modules.count != b->modules.count) return false;
  for (size_t i = 0; i < a->map_count; ++i) {
    const DynSourceMap *x = &a->maps[i], *y = &b->maps[i];
    if (strcmp(x->path, y->path) || x->start != y->start || x->end != y->end ||
        x->module_id != y->module_id) return false;
  }
  for (size_t i = 0; i < a->modules.count; ++i) {
    const DynModuleInfo *x = &a->modules.modules[i], *y = &b->modules.modules[i];
    if (x->is_root != y->is_root || x->owner_hash != y->owner_hash ||
        x->alias_count != y->alias_count ||
        !analysis_str_equal(x->dir, y->dir) ||
        !analysis_str_equal(x->symbol_path, y->symbol_path)) return false;
    for (size_t j = 0; j < x->alias_count; ++j)
      if (x->aliases[j].module_id != y->aliases[j].module_id ||
          !analysis_str_equal(x->aliases[j].name, y->aliases[j].name)) return false;
  }
  return true;
}
DynAnalysisSnapshot *dyn_analysis_module_get(DynAnalysisCache *cache, const DynSource *source) {
  for (DynModuleSnapshotEntry **at = &cache->modules; *at; at = &(*at)->next) {
    DynModuleSnapshotEntry *entry = *at;
    if (analysis_module_equal(&entry->snapshot->source, source)) {
      *at = entry->next; entry->next = cache->modules; cache->modules = entry;
      ++cache->module_hits; ++entry->snapshot->references;
      return entry->snapshot;
    }
  }
  ++cache->module_misses; return NULL;
}
DynAnalysisSnapshot *dyn_analysis_module_put(DynAnalysisCache *cache, DynSource *source,
                                             DynAstProgram *ast, DynAnalysisResult result) {
  const size_t limit = cache->module_byte_limit ? cache->module_byte_limit : DYN_ANALYSIS_MODULE_BYTES;
  const size_t entries = cache->module_entry_limit ? cache->module_entry_limit : DYN_ANALYSIS_MODULE_ENTRIES;
  if (!dyn_work_step(&source->context, 0)) return NULL;
  if (!result.checked || ast->allocation_failed || source->length > limit) return NULL;
  size_t bytes = retained_add(snapshot_bytes(source, ast), 1, sizeof(DynModuleSnapshotEntry));
  if (bytes > limit) return NULL;
  DynModuleSnapshotEntry *entry = calloc(1, sizeof(*entry));
  DynAnalysisSnapshot *snapshot = calloc(1, sizeof(*snapshot));
  if (!entry || !snapshot) { free(entry); free(snapshot); return NULL; }
  for (DynModuleSnapshotEntry **at = &cache->modules; *at;) {
    if (!strcmp((*at)->snapshot->source.path, source->path)) analysis_module_drop(cache, at);
    else at = &(*at)->next;
  }
  while (cache->modules && (cache->module_count >= entries || bytes > limit - cache->module_bytes)) {
    DynModuleSnapshotEntry **last = &cache->modules;
    while ((*last)->next) last = &(*last)->next;
    analysis_module_drop(cache, last);
  }
  dyn_source_discard_syntax(source);
  snapshot->source = *source; snapshot->ast = *ast; snapshot->result = result;
  snapshot->references = 2;
  snapshot->source.context.diagnostic = NULL;
  snapshot->source.context.diagnostic_data = NULL;
  memset(source, 0, sizeof(*source)); memset(ast, 0, sizeof(*ast));
  entry->snapshot = snapshot; entry->bytes = bytes; entry->next = cache->modules;
  cache->modules = entry; ++cache->module_count; cache->module_bytes += bytes;
  return snapshot;
}
static uint64_t analysis_hash(uint64_t hash, const void *data, size_t length) {
  return dyn_hash_bytes(hash, data, length);
}
uint64_t dyn_analysis_text_hash(const char *text, size_t length) {
  return analysis_hash(UINT64_C(14695981039346656037), text, length);
}
static uint64_t analysis_stat(const char *path) {
  struct stat value = {0};
  uint64_t hash =
      analysis_hash(UINT64_C(14695981039346656037), path, strlen(path));
  if (stat(path, &value))
    return hash;
  uint64_t fields[] = {
      (uint64_t)value.st_dev,          (uint64_t)value.st_ino,
      (uint64_t)value.st_size,         (uint64_t)value.st_mtim.tv_sec,
      (uint64_t)value.st_mtim.tv_nsec, (uint64_t)value.st_ctim.tv_sec,
      (uint64_t)value.st_ctim.tv_nsec};
  /* Hash numeric values in a defined byte order, independently of host object
   * representation and the analyzer's external stat model. */
  for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
    for (unsigned shift = 0; shift < 64; shift += 8)
      hash = (hash ^ ((fields[i] >> shift) & UINT64_C(255))) *
             UINT64_C(1099511628211);
  return hash;
}
static void analysis_inventory_free(AnalysisInventory *inv) {
  for (size_t i = 0; i < inv->directory_count; ++i)
    free(inv->directories[i]);
  free(inv->directories);
  free(inv->directory_stamps);
  for (size_t i = 0; i < inv->file_count; ++i)
    free(inv->files[i]);
  free(inv->files);
}
static bool analysis_directory_add(AnalysisInventory *inv,
                                   const char *path, bool file) {
  size_t length = strlen(path);
  if (file) {
    const char *slash = strrchr(path, '/');
    if (!slash)
      return false;
    length = slash == path ? 1 : (size_t)(slash - path);
  }
  for (size_t i = 0; i < inv->directory_count; ++i)
    if (strlen(inv->directories[i]) == length &&
        !memcmp(path, inv->directories[i], length))
      return true;
  if (inv->directory_count == inv->directory_capacity) {
    size_t ncap = inv->directory_capacity ? inv->directory_capacity * 2 : 8;
    if (ncap < inv->directory_capacity || ncap > SIZE_MAX / sizeof(*inv->directories))
      return false;
    char **next = realloc(inv->directories, ncap * sizeof(*next));
    if (!next) return false;
    inv->directories = next;
    inv->directory_capacity = ncap;
  }
  char *copy = strndup(path, length);
  if (!copy)
    return false;
  inv->directories[inv->directory_count++] = copy;
  return true;
}
static bool analysis_in_directory(const char *path, const char *directory) {
  size_t length = strlen(directory);
  if (length == 1 && directory[0] == '/')
    return path[0] == '/' && !strchr(path + 1, '/');
  return !strncmp(path, directory, length) && path[length] == '/' &&
         !strchr(path + length + 1, '/');
}
typedef struct {
  char **items;
  size_t count, capacity;
} AnalysisPathList;
static bool analysis_path_seen(char *const *items, size_t count, const char *path) {
  for (size_t i = 0; i < count; ++i)
    if (!strcmp(items[i], path)) return true;
  return false;
}
static bool analysis_path_push(char ***items, size_t *count, size_t *capacity, const char *path) {
  if (*count == *capacity) {
    size_t ncap = *capacity ? *capacity * 2 : 16;
    if (ncap < *capacity || ncap > SIZE_MAX / sizeof(**items)) return false;
    char **grown = realloc(*items, ncap * sizeof(*grown));
    if (!grown) return false;
    *items = grown;
    *capacity = ncap;
  }
  char *copy = strdup(path);
  if (!copy) return false;
  (*items)[(*count)++] = copy;
  return true;
}
typedef struct {
  AnalysisInventory *inv;
  AnalysisPathList *seen;
  uint64_t *hash;
  bool capture;
  bool oom;
} AnalysisLoadCtx;
static bool analysis_load_visit(const char *load_path, void *raw) {
  AnalysisLoadCtx *ctx = raw;
  char *const *list = ctx->capture ? ctx->inv->files : ctx->seen->items;
  size_t count = ctx->capture ? ctx->inv->file_count : ctx->seen->count;
  if (analysis_path_seen(list, count, load_path)) return true;
  if (ctx->capture) {
    if (!analysis_path_push(&ctx->inv->files, &ctx->inv->file_count, &ctx->inv->file_capacity, load_path)) {
      ctx->oom = true;
      return false;
    }
  } else {
    if (!analysis_path_push(&ctx->seen->items, &ctx->seen->count, &ctx->seen->capacity, load_path)) {
      ctx->oom = true;
      return false;
    }
  }
  *ctx->hash ^= analysis_stat(load_path);
  return true;
}
static bool analysis_scan_disk_loads(const char *path, AnalysisLoadCtx *ctx) {
  FILE *f = fopen(path, "rb");
  if (!f) return true;
  if (fseek(f, 0, SEEK_END)) { fclose(f); return true; }
  long size = ftell(f);
  if (size <= 0 || (unsigned long)size > DYN_MAX_LOAD_BYTES || fseek(f, 0, SEEK_SET)) {
    fclose(f);
    return true;
  }
  char stack_buf[4096];
  char *buf = (size_t)size <= sizeof(stack_buf) ? stack_buf : malloc((size_t)size);
  if (!buf) {
    fclose(f);
    return false;
  }
  size_t got = fread(buf, 1, (size_t)size, f);
  bool read_ok = got == (size_t)size && !ferror(f);
  fclose(f);
  if (read_ok)
    (void)dyn_load_scan(path, buf, got, analysis_load_visit, ctx);
  if (buf != stack_buf) free(buf);
  return !ctx->oom;
}
/* Keep a file inventory while directory membership is unchanged. File stats
   still run on every hit, so missed watcher events cannot preserve stale text.
 */
static bool analysis_fingerprint(AnalysisInventory *inv,
                                 const DynAnalysisInput *inputs, size_t count,
                                 uint64_t *out, bool capture) {
  bool scan = capture;
  for (size_t i = 0; !scan && i < inv->directory_count; ++i)
    scan = analysis_stat(inv->directories[i]) != inv->directory_stamps[i];
  uint64_t hash = 0;
  if (!scan) {
    for (size_t i = 0; i < inv->file_count; ++i)
      hash ^= analysis_stat(inv->files[i]);
  } else {
    AnalysisPathList seen = {0};
    AnalysisLoadCtx load_ctx = {.inv = inv, .seen = &seen, .hash = &hash, .capture = capture};
    bool ok = true;
    for (size_t i = 0; ok && i < inv->directory_count; ++i) {
      const char *directory = inv->directories[i];
      /* Stamp before scanning: a concurrent membership change forces another
         scan. A mismatched fingerprint evicts this entry, including its
         inventory. */
      inv->directory_stamps[i] = analysis_stat(directory);
      DIR *dir = opendir(directory);
      if (!dir) {
        ok = false;
        break;
      }
      struct dirent *item;
      while ((item = readdir(dir))) {
        size_t length = strlen(item->d_name);
        bool is_dyn = length >= 4 && !strcmp(item->d_name + length - 4, ".dyn");
        if (!is_dyn &&
            strcmp(item->d_name, "dyn.project") &&
            strcmp(item->d_name, "dyn.dcf"))
          continue;
        char *path = dyn_path_join(directory, item->d_name);
        if (!path) {
          ok = false;
          break;
        }
        char *const *list = capture ? inv->files : seen.items;
        size_t lcount = capture ? inv->file_count : seen.count;
        if (!analysis_path_seen(list, lcount, path)) {
          bool pushed = capture
                            ? analysis_path_push(&inv->files, &inv->file_count, &inv->file_capacity, path)
                            : analysis_path_push(&seen.items, &seen.count, &seen.capacity, path);
          if (!pushed) {
            free(path);
            ok = false;
            break;
          }
          hash ^= analysis_stat(path);
        }
        if (is_dyn && !analysis_scan_disk_loads(path, &load_ctx)) {
          free(path);
          ok = false;
          break;
        }
        free(path);
      }
      closedir(dir);
    }
    for (size_t i = 0; i < seen.count; ++i) free(seen.items[i]);
    free(seen.items);
    if (!ok) return false;
  }
  for (size_t i = 0; i < inv->directory_count; ++i)
    for (size_t j = 0; j < count; ++j) {
      if (!analysis_in_directory(inputs[j].path, inv->directories[i]))
        continue;
      uint64_t h = analysis_hash(UINT64_C(14695981039346656037), inputs[j].path,
                                 strlen(inputs[j].path));
      uint64_t content =
          inputs[j].content_hash
              ? inputs[j].content_hash
              : dyn_analysis_text_hash(inputs[j].text, inputs[j].length);
      content = dyn_load_hash(content, inputs[j].path, inputs[j].text, inputs[j].length);
      hash ^= analysis_hash(h, &content, sizeof(content));
    }
  *out = hash;
  return true;
}
void dyn_analysis_snapshot_release(DynAnalysisSnapshot *snapshot) {
  if (!snapshot || --snapshot->references)
    return;
  dyn_ast_program_free(&snapshot->ast);
  dyn_source_free(&snapshot->source);
  free(snapshot->diagnostics.items);
  free(snapshot);
}
static void analysis_entry_free(DynAnalysisCacheEntry *entry) {
  analysis_inventory_free(&entry->inv);
  free(entry->root);
  dyn_analysis_snapshot_release(entry->snapshot);
  free(entry);
}
static void analysis_binding_free(DynModuleBinding *binding) {
  analysis_inventory_free(&binding->inv);
  free(binding->root);
  free(binding->module_dir);
  dyn_analysis_snapshot_release(binding->snapshot);
  free(binding);
}
static size_t analysis_module_dir_length(const char *path) {
  const char *slash = strrchr(path, '/');
  return slash ? (slash == path ? 1 : (size_t)(slash - path)) : 0;
}
bool dyn_analysis_cache_has_root(const DynAnalysisCache *cache, const char *root) {
  for (const DynAnalysisCacheEntry *entry = cache->entries; entry; entry = entry->next)
    if (!strcmp(root, entry->root))
      return true;
  return false;
}
DynAnalysisSnapshot *dyn_analysis_module_fast_get(DynAnalysisCache *cache,
                                                  const char *root,
                                                  const char *module_path,
                                                  const DynAnalysisInput *inputs,
                                                  size_t count) {
  size_t mlen = analysis_module_dir_length(module_path);
  for (DynModuleBinding **at = &cache->bindings; *at; at = &(*at)->next) {
    DynModuleBinding *b = *at;
    if (strcmp(root, b->root) || strlen(b->module_dir) != mlen ||
        memcmp(b->module_dir, module_path, mlen))
      continue;
    uint64_t fingerprint;
    if (analysis_fingerprint(&b->inv, inputs, count, &fingerprint, false) &&
        fingerprint == b->fingerprint) {
      b->used = ++cache->clock;
      ++cache->module_hits;
      ++b->snapshot->references;
      return b->snapshot;
    }
    *at = b->next;
    analysis_binding_free(b);
    --cache->binding_count;
    break;
  }
  return NULL;
}
void dyn_analysis_module_bind(DynAnalysisCache *cache, const char *root,
                              const char *module_path,
                              const DynSources *dependencies,
                              const DynAnalysisInput *inputs, size_t count,
                              DynAnalysisSnapshot *snapshot) {
  if (!cache || !root || !module_path || !dependencies || !snapshot) return;
  size_t mlen = analysis_module_dir_length(module_path);
  DynModuleBinding *binding = calloc(1, sizeof(*binding));
  if (!binding) return;
  binding->root = strdup(root);
  binding->module_dir = strndup(module_path, mlen);
  struct stat root_stat;
  bool root_is_file = stat(root, &root_stat) == 0 && !S_ISDIR(root_stat.st_mode);
  if (!binding->root || !binding->module_dir ||
      !analysis_directory_add(&binding->inv, root, root_is_file))
    goto fail;
  for (size_t i = 0; i < dependencies->count; ++i)
    if (!analysis_directory_add(&binding->inv, dependencies->items[i].path, true))
      goto fail;
  binding->inv.directory_stamps =
      calloc(binding->inv.directory_count, sizeof(*binding->inv.directory_stamps));
  if (!binding->inv.directory_stamps ||
      !analysis_fingerprint(&binding->inv, inputs, count, &binding->fingerprint, true))
    goto fail;
  for (DynModuleBinding **at = &cache->bindings; *at; at = &(*at)->next) {
    DynModuleBinding *existing = *at;
    if (!strcmp(root, existing->root) && !strcmp(binding->module_dir, existing->module_dir)) {
      *at = existing->next;
      analysis_binding_free(existing);
      --cache->binding_count;
      break;
    }
  }
  while (cache->bindings && cache->binding_count >= 32) {
    DynModuleBinding **oldest = &cache->bindings;
    for (DynModuleBinding **at = &cache->bindings; *at; at = &(*at)->next)
      if ((*at)->used < (*oldest)->used)
        oldest = at;
    DynModuleBinding *old = *oldest;
    *oldest = old->next;
    analysis_binding_free(old);
    --cache->binding_count;
  }
  ++snapshot->references;
  binding->snapshot = snapshot;
  binding->used = ++cache->clock;
  binding->next = cache->bindings;
  cache->bindings = binding;
  ++cache->binding_count;
  return;
fail:
  analysis_binding_free(binding);
}
void dyn_analysis_cache_clear(DynAnalysisCache *cache) {
  while (cache->interfaces) analysis_interface_drop(cache, &cache->interfaces);
  while (cache->modules) analysis_module_drop(cache, &cache->modules);
  while (cache->bindings) {
    DynModuleBinding *binding = cache->bindings;
    cache->bindings = binding->next;
    analysis_binding_free(binding);
  }
  cache->binding_count = 0;
  while (cache->entries) {
    DynAnalysisCacheEntry *entry = cache->entries;
    cache->entries = entry->next;
    analysis_entry_free(entry);
  }
  cache->count = 0; cache->retained_bytes = 0;
  dyn_syntax_cache_clear(&cache->syntax);
}
DynAnalysisSnapshot *dyn_analysis_cache_get(DynAnalysisCache *cache,
                                            const char *root,
                                            const DynAnalysisInput *inputs,
                                            size_t count) {
  for (DynAnalysisCacheEntry **at = &cache->entries; *at; at = &(*at)->next) {
    DynAnalysisCacheEntry *entry = *at;
    if (strcmp(root, entry->root))
      continue;
    uint64_t fingerprint;
    if (analysis_fingerprint(&entry->inv, inputs, count, &fingerprint, false) &&
        fingerprint == entry->fingerprint) {
      entry->used = ++cache->clock;
      ++cache->hits;
      ++entry->snapshot->references;
      return entry->snapshot;
    }
    *at = entry->next;
    cache->retained_bytes -= entry->bytes;
    analysis_entry_free(entry);
    --cache->count;
    break;
  }
  ++cache->misses;
  return NULL;
}
DynAnalysisSnapshot *dyn_analysis_cache_put(
    DynAnalysisCache *cache, const char *root, const DynSources *dependencies,
    const DynAnalysisInput *inputs, size_t count, DynSource *source,
    DynAstProgram *ast, DynAnalysisResult result,
    const DynAnalysisDiagnostics *diagnostics) {
  if (!dyn_work_step(&source->context, 0)) return NULL;
  if (!result.parsed || ast->allocation_failed ||
      source->length > ANALYSIS_CACHE_SOURCE_LIMIT)
    return NULL;
  size_t bytes = snapshot_bytes(source, ast);
  if (diagnostics) bytes = retained_add(bytes, diagnostics->count, sizeof(*diagnostics->items));
  if (bytes > ANALYSIS_CACHE_BYTE_LIMIT) return NULL;
  DynAnalysisCacheEntry *entry = calloc(1, sizeof(*entry));
  if (!entry)
    return NULL;
  entry->bytes = bytes;
  entry->root = strdup(root);
  entry->snapshot = calloc(1, sizeof(*entry->snapshot));
  if (entry->snapshot)
    entry->snapshot->references = 1;
  if (!entry->root || !entry->snapshot ||
      !analysis_directory_add(&entry->inv, root, false))
    goto fail;
  for (size_t i = 0; i < dependencies->count; ++i)
    if (!analysis_directory_add(&entry->inv, dependencies->items[i].path, true))
      goto fail;
  entry->inv.directory_stamps =
      calloc(entry->inv.directory_count, sizeof(*entry->inv.directory_stamps));
  if (!entry->inv.directory_stamps)
    goto fail;
  if (!analysis_fingerprint(&entry->inv, inputs, count, &entry->fingerprint, true))
    goto fail;
  if (diagnostics) {
    DynAnalysisDiagnostics *copy = &entry->snapshot->diagnostics;
    copy->allocation_failed = diagnostics->allocation_failed;
    if (diagnostics->count) {
      copy->items = malloc(diagnostics->count * sizeof(*copy->items));
      if (!copy->items) goto fail;
      memcpy(copy->items, diagnostics->items, diagnostics->count * sizeof(*copy->items));
      copy->count = copy->capacity = diagnostics->count;
    }
  }
  bytes = retained_add(bytes, 1, sizeof(*entry));
  bytes = retained_add(bytes, strlen(entry->root) + 1, 1);
  bytes = retained_add(bytes, entry->inv.directory_count,
                        sizeof(*entry->inv.directories) + sizeof(*entry->inv.directory_stamps));
  bytes = retained_add(bytes, entry->inv.file_count, sizeof(*entry->inv.files));
  for (size_t i = 0; i < entry->inv.directory_count; ++i)
    bytes = retained_add(bytes, strlen(entry->inv.directories[i]) + 1, 1);
  for (size_t i = 0; i < entry->inv.file_count; ++i)
    bytes = retained_add(bytes, strlen(entry->inv.files[i]) + 1, 1);
  if (bytes > ANALYSIS_CACHE_BYTE_LIMIT) goto fail;
  entry->bytes = bytes;
  /* Build the entire replacement before modifying the cache or taking
   * ownership. */
  for (DynAnalysisCacheEntry **at = &cache->entries; *at; at = &(*at)->next)
    if (!strcmp(root, (*at)->root)) {
      DynAnalysisCacheEntry *old = *at;
      *at = old->next;
      cache->retained_bytes -= old->bytes;
      analysis_entry_free(old);
      --cache->count;
      break;
    }
  while (cache->entries && (cache->count >= ANALYSIS_CACHE_LIMIT ||
         bytes > ANALYSIS_CACHE_BYTE_LIMIT - cache->retained_bytes)) {
    /* Count and list are one invariant; corruption must not masquerade as a
     * cache miss or silently discard the new snapshot. */
    if (cache->count > ANALYSIS_CACHE_LIMIT || !cache->entries)
      abort();
    DynAnalysisCacheEntry **oldest = &cache->entries;
    for (DynAnalysisCacheEntry **at = &cache->entries; *at; at = &(*at)->next)
      if ((*at)->used < (*oldest)->used)
        oldest = at;
    DynAnalysisCacheEntry *old = *oldest;
    *oldest = old->next;
    cache->retained_bytes -= old->bytes;
    analysis_entry_free(old);
    --cache->count;
  }
  dyn_source_discard_syntax(source);
  entry->snapshot->source = *source;
  entry->snapshot->ast = *ast;
  entry->snapshot->result = result;
  entry->snapshot->references = 2;
  /* Retained snapshots never keep a request's borrowed diagnostic collector. */
  entry->snapshot->source.context.diagnostic = NULL;
  entry->snapshot->source.context.diagnostic_data = NULL;
  memset(source, 0, sizeof(*source));
  memset(ast, 0, sizeof(*ast));
  entry->used = ++cache->clock;
  entry->next = cache->entries;
  cache->entries = entry;
  ++cache->count; cache->retained_bytes += bytes;
  return entry->snapshot;
fail:
  analysis_entry_free(entry);
  return NULL;
}
