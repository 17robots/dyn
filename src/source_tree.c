#include "dyn.h"
#include "dyn_compact.h"
#include "syntax_depth.h"
#include <stdlib.h>
#include <string.h>

static bool compact_source_work(void *data, uint64_t units) {
  return dyn_work_step(data, units);
}

/* Cache only parsed source, never diagnostics or semantic state. Compare exact
   freshly-read bytes so missed watcher events cannot preserve stale syntax. */
struct DynSyntaxCacheEntry {
  char *path, *text;
  size_t length, charge;
  uint64_t hash;
  ExpSnapshot *snapshot;
  struct DynSyntaxCacheEntry *prev, *next;
  struct DynSyntaxCacheEntry *hash_next;
};
static uint64_t syntax_cache_hash(const char *path) {
  uint64_t h = UINT64_C(14695981039346656037);
  for (; *path; ++path) h = (h ^ (unsigned char)*path) * UINT64_C(1099511628211);
  return h;
}
static bool syntax_cache_rehash(DynSyntaxCache *cache, size_t capacity) {
  if (capacity < cache->bucket_capacity ||
      capacity > SIZE_MAX / sizeof(*cache->buckets))
    return false;
  DynSyntaxCacheEntry **buckets = calloc(capacity, sizeof(*buckets));
  if (!buckets) return false;
  size_t mask = capacity - 1;
  for (DynSyntaxCacheEntry *e = cache->entries; e; e = e->next) {
    size_t slot = (size_t)e->hash & mask;
    e->hash_next = buckets[slot];
    buckets[slot] = e;
  }
  free(cache->buckets);
  cache->buckets = buckets;
  cache->bucket_capacity = capacity;
  return true;
}
static DynSyntaxCacheEntry *syntax_cache_find(DynSyntaxCache *cache, const char *path,
                                              uint64_t hash) {
  if (!cache->bucket_capacity) return NULL;
  size_t slot = (size_t)hash & (cache->bucket_capacity - 1);
  for (DynSyntaxCacheEntry *e = cache->buckets[slot]; e; e = e->hash_next)
    if (e->hash == hash && !strcmp(e->path, path)) return e;
  return NULL;
}
static void syntax_cache_unlink_hash(DynSyntaxCache *cache, DynSyntaxCacheEntry *entry) {
  if (!cache->bucket_capacity) return;
  size_t slot = (size_t)entry->hash & (cache->bucket_capacity - 1);
  DynSyntaxCacheEntry **at = &cache->buckets[slot];
  while (*at && *at != entry) at = &(*at)->hash_next;
  if (*at) *at = entry->hash_next;
  entry->hash_next = NULL;
}
static void syntax_cache_unlink_lru(DynSyntaxCache *cache, DynSyntaxCacheEntry *entry) {
  if (entry->prev) entry->prev->next = entry->next;
  else cache->entries = entry->next;
  if (entry->next) entry->next->prev = entry->prev;
  else cache->tail = entry->prev;
  entry->prev = entry->next = NULL;
}
static void syntax_cache_push_front(DynSyntaxCache *cache, DynSyntaxCacheEntry *entry) {
  entry->prev = NULL;
  entry->next = cache->entries;
  if (cache->entries) cache->entries->prev = entry;
  else cache->tail = entry;
  cache->entries = entry;
}
static void syntax_cache_promote(DynSyntaxCache *cache, DynSyntaxCacheEntry *entry) {
  if (entry == cache->entries) return;
  syntax_cache_unlink_lru(cache, entry);
  syntax_cache_push_front(cache, entry);
}
static void syntax_cache_drop(DynSyntaxCache *cache, DynSyntaxCacheEntry *entry) {
  syntax_cache_unlink_hash(cache, entry);
  syntax_cache_unlink_lru(cache, entry);
  cache->bytes -= entry->charge;
  --cache->count;
  free(entry->path); free(entry->text);
  exp_snapshot_release(entry->snapshot); free(entry);
}
void dyn_syntax_cache_clear(DynSyntaxCache *cache) {
  while (cache->entries) syntax_cache_drop(cache, cache->entries);
  free(cache->buckets);
  cache->buckets = NULL;
  cache->bucket_capacity = 0;
  cache->tail = NULL;
}
/* Snapshots are immutable; a hit shares one with an extra reference. */
static void syntax_cache_store(DynSyntaxCache *cache, const DynSource *source,
                               ExpSnapshot *snapshot) {
  const size_t limit = cache->byte_limit ? cache->byte_limit : DYN_SYNTAX_CACHE_BYTES;
  const size_t entries = cache->entry_limit ? cache->entry_limit : DYN_SYNTAX_CACHE_ENTRIES;
  const ExpSnapshotTree *tree = exp_snapshot_tree(snapshot);
  size_t path_bytes = strlen(source->path) + 1;
  /* Copied text twice (entry and snapshot), nodes, errors and metadata. */
  size_t charge = 2 * (source->length + 1) + sizeof(DynSyntaxCacheEntry);
  if (source->length > limit || charge > limit || path_bytes > limit - charge) return;
  charge += path_bytes;
  if (tree->count > (limit - charge) / sizeof(ExpNode)) return;
  charge += (size_t)tree->count * sizeof(ExpNode) + tree->error_count * sizeof(ExpSyntaxError);
  if (charge > limit) return;
  if (!cache->bucket_capacity && !syntax_cache_rehash(cache, 64)) return;
  DynSyntaxCacheEntry *entry = calloc(1, sizeof(*entry));
  if (!entry) return;
  entry->path = malloc(path_bytes);
  entry->text = malloc(source->length + 1);
  if (!entry->path || !entry->text || !exp_snapshot_retain(snapshot)) {
    free(entry->path); free(entry->text); free(entry); return;
  }
  memcpy(entry->path, source->path, path_bytes);
  memcpy(entry->text, source->text, source->length);
  entry->text[source->length] = 0;
  entry->length = source->length; entry->charge = charge;
  entry->hash = syntax_cache_hash(source->path);
  entry->snapshot = snapshot;
  DynSyntaxCacheEntry *existing = syntax_cache_find(cache, source->path, entry->hash);
  if (existing) syntax_cache_drop(cache, existing);
  while (cache->tail &&
         (cache->count >= entries || cache->bytes > limit || charge > limit - cache->bytes))
    syntax_cache_drop(cache, cache->tail);
  if ((cache->count + 1) * 2 > cache->bucket_capacity)
    syntax_cache_rehash(cache, cache->bucket_capacity * 2);
  size_t slot = (size_t)entry->hash & (cache->bucket_capacity - 1);
  entry->hash_next = cache->buckets[slot];
  cache->buckets[slot] = entry;
  syntax_cache_push_front(cache, entry);
  ++cache->count; cache->bytes += charge;
}
static ExpSnapshot *source_parse(DynSource *source, ExpSnapshotError *error) {
  DynSyntaxCache *cache = source->path ? source->context.syntax_cache : NULL;
  bool readonly = source->context.syntax_cache_readonly;
  if (cache) {
    uint64_t hash = syntax_cache_hash(source->path);
    DynSyntaxCacheEntry *entry = syntax_cache_find(cache, source->path, hash);
    if (entry) {
      if (entry->length == source->length &&
          !memcmp(entry->text, source->text, source->length) &&
          exp_snapshot_retain(entry->snapshot)) {
        ++cache->hits;
        syntax_cache_promote(cache, entry);
        *error = (ExpSnapshotError){EXP_OK, NULL, 0, NULL};
        return entry->snapshot;
      }
      if (!readonly) syntax_cache_drop(cache, entry);
    }
    ++cache->misses;
  }
  /* Every parse recovers: batch commands report the errors, editors keep the
     partial tree. */
  ExpOptions options = {.work = compact_source_work, .data = &source->context, .recover = true};
  ExpSnapshot *snapshot = cache
      ? exp_snapshot_create(source->text, source->length, &options, error)
      : exp_snapshot_create_notext(source->text, source->length, &options, error);
  if (snapshot && cache && !readonly) syntax_cache_store(cache, source, snapshot);
  return snapshot;
}
static bool source_has_bidi_trojan(const char *text, size_t length, uint32_t *offset_out) {
  const unsigned char *p = (const unsigned char *)text;
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = p[i];
    if (c < 0x80u) continue;
    /* U+061C (ARABIC LETTER MARK): D8 9C */
    if (c == 0xd8u && i + 1 < length && p[i + 1] == 0x9cu) {
      *offset_out = (uint32_t)i;
      return true;
    }
    /* U+200E/U+200F (LRM/RLM): E2 80 8E..8F
       U+202A..U+202E (LRE/RLE/PDF/LRO/RLO): E2 80 AA..AE
       U+2066..U+2069 (LRI/RLI/FSI/PDI): E2 81 A6..A9 */
    if (c == 0xe2u && i + 2 < length) {
      unsigned char b1 = p[i + 1], b2 = p[i + 2];
      if ((b1 == 0x80u && ((b2 >= 0xaau && b2 <= 0xaeu) || b2 == 0x8eu || b2 == 0x8fu)) ||
          (b1 == 0x81u && (b2 >= 0xa6u && b2 <= 0xa9u))) {
        *offset_out = (uint32_t)i;
        return true;
      }
    }
  }
  return false;
}
/* A source may arrive with an adopted snapshot of its exact text; its facts
   are derived here either way. */
bool dyn_source_prepare(DynSource *source) {
  uint32_t bidi_off = 0;
  if (source->text && source_has_bidi_trojan(source->text, source->length, &bidi_off)) {
    source->syntax_error = "invisible Unicode bidirectional control character is forbidden (Trojan Source)";
    source->syntax_expected = NULL;
    source->syntax_error_offset = bidi_off;
    source->compact_validated = source->compact_only = false;
    return false;
  }
  if (!source->compact) {
    source->syntax_too_deep = false;
    source->syntax_error = source->syntax_expected = NULL;
    ExpSnapshotError error;
    source->compact = source_parse(source, &error);
    if (!source->compact) {
      if (error.kind == EXP_LIMIT_ERROR && error.message && strstr(error.message, "nesting"))
        source->syntax_too_deep = true;
      return false;
    }
  }
  const ExpSnapshotTree *tree = dyn_compact_tree(source);
  bool depth_ok = tree && tree->max_depth != UINT32_MAX
                      ? tree->max_depth < DYN_SYNTAX_DEPTH_LIMIT
                      : exp_depth_certified(tree, DYN_SYNTAX_DEPTH_LIMIT);
  if (!depth_ok) {
    exp_snapshot_release(source->compact); source->compact = NULL;
    source->syntax_too_deep = true;
    return false;
  }
  source->compact_root_start = tree->nodes[tree->root].start;
  source->compact_root_end = tree->nodes[tree->root].end;
  source->compact_validated = source->compact_only = !tree->error_count;
  dyn_source_scan_file_directives(source->text, &source->no_race_check, &source->raw);
  if (tree->error_count) {
    source->syntax_error = tree->errors[0].message;
    source->syntax_expected = tree->errors[0].expected;
    source->syntax_error_offset = tree->errors[0].offset;
    /* Batch commands stop here; editors keep the partial tree. */
    if (source->context.strict_syntax) return false;
  }
  source->compact_reflection = false;
  if (tree->max_depth != UINT32_MAX) {
    if (source->context.work && !dyn_work_step(&source->context, tree->count)) {
      exp_snapshot_release(source->compact); source->compact = NULL;
      source->compact_reflection = false; return false;
    }
    source->compact_reflection = tree->has_reflection;
  } else if (!source->context.work) {
    if (memchr(source->text, '#', source->length)) {
      for (uint32_t i = 0; i < tree->count; ++i) {
        if (tree->nodes[i].parent != UINT32_MAX &&
            (tree->nodes[i].kind == EXP_TYPEOF ||
             (tree->nodes[i].kind == EXP_NAME && tree->nodes[i].start < source->length &&
              source->text[tree->nodes[i].start] == '#'))) {
          source->compact_reflection = true;
          break;
        }
      }
    }
  } else {
    for (uint32_t i = 0; i < tree->count; ++i) {
      if (!dyn_work_step(&source->context, 1)) {
        exp_snapshot_release(source->compact); source->compact = NULL;
        source->compact_reflection = false; return false;
      }
      /* #typeof and the math builtins (#sqrt and the others, parsed as names)
         use the compiler's prelude. */
      if (tree->nodes[i].parent != UINT32_MAX &&
          (tree->nodes[i].kind == EXP_TYPEOF ||
           (tree->nodes[i].kind == EXP_NAME && tree->nodes[i].start < source->length &&
            source->text[tree->nodes[i].start] == '#')))
        source->compact_reflection = true;
    }
  }
  return true;
}
bool dyn_source_reflection(const DynSource *source, bool *reflection) {
  *reflection = source->needs_reflection || source->compact_reflection;
  return true;
}
void dyn_source_discard_syntax(DynSource *source) {
  source->syntax_error = source->syntax_expected = NULL;
  source->compact_only = false;
  source->compact_validated = false;
  source->compact_root_start = source->compact_root_end = 0;
  exp_snapshot_release(source->compact);
  source->compact = NULL;
  source->compact_reflection = false;
}
