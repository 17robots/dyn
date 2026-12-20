#include <ctype.h>
#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "dyn_pool.h"
#include "dyn_scope.h"
#include "dyn_imports.h"
#include "dyn_hash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>
#ifndef _WIN32
#include <pthread.h>
#endif
extern char *realpath(const char *, char *);

typedef struct {
  char *name;
} Decl;
/* Alias.module before resolve_aliases runs, and when no module of the
   project has the target directory. */
#define ALIAS_UNRESOLVED SIZE_MAX
#define ALIAS_NO_MODULE (SIZE_MAX - 1)
typedef struct {
  char *name;
  char *target;
  char *path;
  size_t module; /* index of the target's module, or one of the above */
} Alias;
typedef struct {
  char *dir;
  Decl *decls;
  size_t decl_count, decl_capacity;
  size_t *decl_buckets;
  size_t decl_bucket_capacity;
  Alias *aliases;
  size_t alias_count, alias_capacity;
  bool root;
  uint64_t abi;
  /* The module's import path (see dyn_module_symbol_path), in its symbols. */
  char *symbol_path;
  /* Precomputed "dyn_m<hex>_" prefix for symbol(). */
  char *prefix;
  size_t prefix_length;
  /* Everything besides a file's own text that its rewrite depends on. */
  uint64_t rewrite_key;
} Module;
typedef struct {
  uint32_t start, end;
  char *text;
} Edit;
/* Replacement texts live in chunks owned by their Edits. */
typedef struct EditChunk {
  struct EditChunk *next;
  size_t used, size;
  char text[];
} EditChunk;
typedef struct {
  Edit *items;
  size_t count, capacity;
  EditChunk *chunks;
} Edits;
static char *edit_text(Edits *e, size_t length) {
  EditChunk *chunk = e->chunks;
  if (!chunk || chunk->size - chunk->used < length) {
    size_t size = length > 4096 ? length : 4096;
    chunk = malloc(sizeof(EditChunk) + size);
    if (!chunk) return NULL;
    chunk->next = e->chunks;
    chunk->used = 0;
    chunk->size = size;
    e->chunks = chunk;
  }
  char *text = chunk->text + chunk->used;
  chunk->used += length;
  return text;
}
static void edits_free(Edits *e) {
  while (e->chunks) {
    EditChunk *next = e->chunks->next;
    free(e->chunks);
    e->chunks = next;
  }
  free(e->items);
}

static char *source_dir(const char *path) {
  char *full = realpath(path, NULL);
  if (!full) {
    // An editor overlay may name a file which has not been saved yet.
    char *parent = strdup(path);
    if (!parent)
      return NULL;
    char *separator = strrchr(parent, '/');
    if (separator) {
      if (separator == parent)
        separator[1] = 0;
      else
        *separator = 0;
    } else {
      free(parent);
      parent = strdup(".");
      if (!parent)
        return NULL;
    }
    full = realpath(parent, NULL);
    free(parent);
    return full;
  }
  char *slash = strrchr(full, '/');
  if (slash && slash != full)
    *slash = 0;
  return full;
}
static uint64_t hash_path(const char *s);
/* Module directories by hash. Projects have hundreds of modules, and a linear
   search per source and per alias was a measurable share of `dyn check`.
   Slots hold module index + 1; zero is empty. */
typedef struct {
  size_t *slots;
  size_t capacity;
} ModuleIndex;
static size_t module_index_slot(const ModuleIndex *x, const Module *modules, const char *dir) {
  size_t mask = x->capacity - 1, slot = (size_t)hash_path(dir) & mask;
  while (x->slots[slot] && strcmp(modules[x->slots[slot] - 1].dir, dir))
    slot = (slot + 1) & mask;
  return slot;
}
/* Records modules[index], which must not be indexed yet. */
static bool module_index_add(ModuleIndex *x, const Module *modules, size_t index) {
  if ((index + 1) * 2 > x->capacity) {
    size_t capacity = x->capacity ? x->capacity * 2 : 64;
    while ((index + 1) * 2 > capacity) capacity *= 2;
    size_t *slots = calloc(capacity, sizeof(*slots));
    if (!slots) return false;
    free(x->slots);
    *x = (ModuleIndex){slots, capacity};
    for (size_t i = 0; i < index; ++i)
      x->slots[module_index_slot(x, modules, modules[i].dir)] = i + 1;
  }
  x->slots[module_index_slot(x, modules, modules[index].dir)] = index + 1;
  return true;
}
static Module *module_index_find(const ModuleIndex *x, Module *modules, const char *dir) {
  if (!x->capacity) return NULL;
  size_t slot = x->slots[module_index_slot(x, modules, dir)];
  return slot ? &modules[slot - 1] : NULL;
}
static Module *find_module(Module *modules, size_t count, const char *dir) {
  for (size_t i = 0; i < count; ++i)
    if (!strcmp(modules[i].dir, dir))
      return &modules[i];
  return NULL;
}
/* Every alias names its target by directory; resolve each once. */
static void resolve_aliases(Module *modules, size_t count, const ModuleIndex *index) {
  for (size_t i = 0; i < count; ++i)
    for (size_t a = 0; a < modules[i].alias_count; ++a) {
      const Module *target = module_index_find(index, modules, modules[i].aliases[a].target);
      modules[i].aliases[a].module = target ? (size_t)(target - modules) : ALIAS_NO_MODULE;
    }
}
static Module *alias_module(Module *modules, size_t count, const Alias *alias) {
  if (alias->module == ALIAS_UNRESOLVED) return find_module(modules, count, alias->target);
  return alias->module == ALIAS_NO_MODULE ? NULL : &modules[alias->module];
}
static uint64_t declaration_hash(const char *name) {
  uint64_t hash = UINT64_C(14695981039346656037);
  for (; *name; ++name)
    hash = (hash ^ (unsigned char)*name) * UINT64_C(1099511628211);
  return hash;
}
static bool has_decl(const Module *m, const char *name) {
  if (!m->decl_bucket_capacity)
    return false;
  size_t mask = m->decl_bucket_capacity - 1;
  size_t slot = declaration_hash(name) & mask;
  while (m->decl_buckets[slot]) {
    if (!strcmp(m->decls[m->decl_buckets[slot] - 1].name, name))
      return true;
    slot = (slot + 1) & mask;
  }
  return false;
}
static bool add_decl(Module *m, const char *name) {
  if (has_decl(m, name))
    return true;
  if (m->decl_count == m->decl_capacity) {
    size_t capacity = m->decl_capacity ? m->decl_capacity * 2 : 16;
    if (capacity < m->decl_capacity || capacity > SIZE_MAX / sizeof(*m->decls))
      return false;
    Decl *decls = realloc(m->decls, capacity * sizeof(*decls));
    if (!decls)
      return false;
    m->decls = decls;
    m->decl_capacity = capacity;
  }
  if (m->decl_count >= m->decl_bucket_capacity / 2) {
    size_t capacity = m->decl_bucket_capacity ? m->decl_bucket_capacity * 2 : 32;
    if (capacity < m->decl_bucket_capacity ||
        capacity > SIZE_MAX / sizeof(*m->decl_buckets))
      return false;
    size_t *buckets = calloc(capacity, sizeof(*buckets));
    if (!buckets)
      return false;
    for (size_t i = 0; i < m->decl_count; ++i) {
      size_t slot = declaration_hash(m->decls[i].name) & (capacity - 1);
      while (buckets[slot])
        slot = (slot + 1) & (capacity - 1);
      buckets[slot] = i + 1;
    }
    free(m->decl_buckets);
    m->decl_buckets = buckets;
    m->decl_bucket_capacity = capacity;
  }
  char *copy = strdup(name);
  if (!copy)
    return false;
  size_t slot = declaration_hash(name) & (m->decl_bucket_capacity - 1);
  while (m->decl_buckets[slot])
    slot = (slot + 1) & (m->decl_bucket_capacity - 1);
  m->decls[m->decl_count++].name = copy;
  m->decl_buckets[slot] = m->decl_count;
  return true;
}
static bool add_alias(Module *m, const char *name, const char *target, const char *path) {
  for (size_t i = 0; i < m->alias_count; ++i)
    if (!strcmp(m->aliases[i].name, name))
      return !strcmp(m->aliases[i].target, target);
  if (m->alias_count == m->alias_capacity) {
    size_t ncap = m->alias_capacity ? m->alias_capacity * 2 : 8;
    if (ncap < m->alias_capacity || ncap > SIZE_MAX / sizeof(*m->aliases))
      return false;
    Alias *p = realloc(m->aliases, ncap * sizeof(*p));
    if (!p)
      return false;
    m->aliases = p;
    m->alias_capacity = ncap;
  }
  Alias *slot = &m->aliases[m->alias_count];
  *slot = (Alias){strdup(name), strdup(target), strdup(path), ALIAS_UNRESOLVED};
  if (!slot->name || !slot->target || !slot->path) {
    free(slot->name);
    free(slot->target);
    free(slot->path);
    *slot = (Alias){0};
    return false;
  }
  ++m->alias_count;
  return true;
}
static uint64_t hash_path(const char *s) {
  uint64_t h = UINT64_C(1469598103934665603);
  for (; *s; ++s) {
    h ^= (unsigned char)*s;
    h *= UINT64_C(1099511628211);
  }
  return h;
}
/* A module's names in the rewritten source are "dyn_m" + the hex digits of
   its import path + "_" + name: identifiers, so the rewritten text still
   parses, and the path comes back from the name alone (no table, so cached
   chunks name the same symbols). The path is the one a program imports the
   module by, not where it is on disk, so a build gives the same names on
   every machine and from every checkout: SDK modules use their import path
   ("heap/io", "core/embedded/mmio") and project modules "./" plus their path
   from the project root ("./lib", "./../shared/log" for a dependency beside
   the project). The symbol the object file gets is the readable form,
   heap.io.println (dyn_symbol_readable). */
static bool append_path(char *out, size_t capacity, size_t *used, const char *text, size_t length) {
  if (length >= capacity - *used) return false;
  memcpy(out + *used, text, length);
  *used += length;
  out[*used] = 0;
  return true;
}
static bool project_symbol_path(const char *dir, const char *project_root, char *out, size_t capacity) {
  size_t used = 0;
  if (!capacity) return false;
  out[0] = 0;
  if (!project_root) return append_path(out, capacity, &used, dir, strlen(dir));
  /* Both are canonical absolute paths: split at the last common component. */
  size_t common = 0;
  for (size_t i = 0; dir[i] && dir[i] == project_root[i]; ++i)
    if (dir[i] == '/') common = i;
  size_t root_length = strlen(project_root), dir_length = strlen(dir);
  if (!strncmp(dir, project_root, root_length) && (dir[root_length] == '/' || !dir[root_length])) common = root_length;
  else if (!strncmp(dir, project_root, dir_length) && project_root[dir_length] == '/') common = dir_length;
  if (!append_path(out, capacity, &used, "./", 2)) return false;
  /* One "../" for each component of the root after the common prefix. */
  for (size_t i = common; i < root_length; ++i)
    if (project_root[i] == '/' && project_root[i + 1] && !append_path(out, capacity, &used, "../", 3)) return false;
  const char *rest = dir + common + (dir[common] == '/');
  return append_path(out, capacity, &used, rest, strlen(rest));
}
bool dyn_module_symbol_path(const char *dir, const char *project_root, char *out, size_t capacity) {
  const char *library = dyn_library_import_path(dir);
  if (!library) return project_symbol_path(dir, project_root, out, capacity);
  size_t used = 0;
  if (!capacity) return false;
  out[0] = 0;
  return append_path(out, capacity, &used, library, strlen(library));
}
/* The rewrite takes an SDK module's import path from the imports that name
   it, so it needs no SDK lookup of its own. */
static bool assign_symbol_paths(Module *modules, size_t count, const char *root) {
  for (size_t i = 0; i < count; ++i) {
    free(modules[i].symbol_path);
    modules[i].symbol_path = NULL;
  }
  for (size_t i = 0; i < count; ++i)
    for (size_t j = 0; j < modules[i].alias_count; ++j) {
      const Alias *alias = &modules[i].aliases[j];
      if (alias->module >= count || !alias->path || !dyn_sdk_path(alias->path) || modules[alias->module].symbol_path) continue;
      size_t length = strlen(alias->path);
      while (length && alias->path[length - 1] == '/') --length;
      char *path = malloc(length + 1);
      if (!path) return false;
      memcpy(path, alias->path, length);
      path[length] = 0;
      modules[alias->module].symbol_path = path;
    }
  /* Project modules use their path from the root; only a module outside the
     project that no import names by an SDK path needs the SDK's location. */
  size_t root_length = strlen(root);
  for (size_t i = 0; i < count; ++i) {
    if (modules[i].symbol_path) continue;
    const char *dir = modules[i].dir;
    bool inside = !strncmp(dir, root, root_length) && (dir[root_length] == '/' || !dir[root_length]);
    char path[4096];
    bool ok = inside ? project_symbol_path(dir, root, path, sizeof(path)) : dyn_module_symbol_path(dir, root, path, sizeof(path));
    if (!ok || !(modules[i].symbol_path = strdup(path))) return false;
  }
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < count; ++i) {
    if (modules[i].root || !modules[i].symbol_path) continue;
    size_t path_length = strlen(modules[i].symbol_path);
    size_t prefix_length = 5 + 2 * path_length + 1;
    char *prefix = malloc(prefix_length + 1);
    if (!prefix) return false;
    memcpy(prefix, "dyn_m", 5);
    for (size_t k = 0; k < path_length; ++k) {
      prefix[5 + 2 * k] = digits[(unsigned char)modules[i].symbol_path[k] >> 4];
      prefix[6 + 2 * k] = digits[(unsigned char)modules[i].symbol_path[k] & 15];
    }
    prefix[5 + 2 * path_length] = '_';
    prefix[prefix_length] = 0;
    modules[i].prefix = prefix;
    modules[i].prefix_length = prefix_length;
  }
  return true;
}
static char *symbol(Edits *e, const Module *m, const char *name) {
  size_t length = strlen(name);
  if (m->root || !m->prefix) {
    char *r = edit_text(e, length + 1);
    if (r) memcpy(r, name, length + 1);
    return r;
  }
  char *r = edit_text(e, m->prefix_length + length + 1);
  if (!r) return NULL;
  memcpy(r, m->prefix, m->prefix_length);
  memcpy(r + m->prefix_length, name, length + 1);
  return r;
}
/* Collect once, then sort/deduplicate. Tree traversal can revisit a name. */
static bool append_edit(Edits *e, Edit edit) {
  if (!edit.text) return false;
  if (e->count == e->capacity) {
    size_t capacity = e->capacity ? e->capacity * 2 : 32;
    if (capacity < e->capacity || capacity > SIZE_MAX / sizeof(*e->items)) {
      return false;
    }
    Edit *items = realloc(e->items, capacity * sizeof(*items));
    if (!items) return false;
    e->items = items; e->capacity = capacity;
  }
  e->items[e->count++] = edit;
  return true;
}
static Module *target_module(Module *modules, size_t count,
                             const Module *current, const char *alias) {
  for (size_t i = 0; i < current->alias_count; ++i)
    if (!strcmp(current->aliases[i].name, alias))
      return alias_module(modules, count, &current->aliases[i]);
  return NULL;
}
#include "module_compact_rewrite.h"
static int edit_compare(const void *a, const void *b) {
  const Edit *x = a, *y = b;
  if (x->start != y->start) return x->start < y->start ? -1 : 1;
  return x->end < y->end ? -1 : x->end > y->end ? 1 : 0;
}
static size_t original_offset(const DynSource *s, size_t offset) {
  size_t first = 0, end = s->span_count;
  while (first < end) {
    size_t middle = first + (end - first) / 2;
    if (s->spans[middle].generated_end < offset) first = middle + 1;
    else end = middle;
  }
  if (first < s->span_count) {
    DynSourceSpan p = s->spans[first];
    if (offset >= p.generated_start && offset <= p.generated_end) {
      size_t gn = p.generated_end - p.generated_start,
             on = p.original_end - p.original_start;
      return p.original_start +
             (gn ? (offset - p.generated_start) * on / gn : 0);
    }
  }
  return offset;
}
static bool add_span(DynSourceSpan **items, size_t *count, size_t *capacity, size_t gs, size_t ge,
                     size_t os, size_t oe) {
  if (ge == gs && oe == os)
    return true;
  if (*count == *capacity) {
    size_t next = *capacity ? *capacity * 2 : 32;
    if (next < *capacity || next > SIZE_MAX / sizeof(**items)) return false;
    DynSourceSpan *p = realloc(*items, next * sizeof(*p));
    if (!p) return false;
    *items = p; *capacity = next;
  }
  (*items)[(*count)++] = (DynSourceSpan){gs, ge, os, oe};
  return true;
}
static bool copy_spans(const DynSource *s, DynSourceSpan **out, size_t *count,
                       size_t *capacity, size_t *cursor,
                       size_t from, size_t to, size_t at) {
  while (*cursor < s->span_count && s->spans[*cursor].generated_end <= from) ++*cursor;
  for (size_t i = *cursor; i < s->span_count; ++i) {
    DynSourceSpan p = s->spans[i];
    if (p.generated_start >= to) break;
    size_t a = from > p.generated_start ? from : p.generated_start,
           b = to < p.generated_end ? to : p.generated_end;
    if (a >= b)
      continue;
    size_t os = original_offset(s, a), oe = original_offset(s, b);
    if (!add_span(out, count, capacity, at + (a - from), at + (b - from), os, oe))
      return false;
  }
  return true;
}
/* The edits rename a name, or collapse alias.member (an expression field, a
   type path or a struct literal's type) into one name. Parsing the edited
   text gives the same tree with those spans moved and each collapsed pair
   as one name node, so the tree is patched here instead. */
typedef struct {
  const ExpNode *old;
  const Edit *edits;
  size_t edit_count, matched;
  int64_t *shift; /* shift[k]: growth of the text through edit k */
  ExpNode *nodes;
  uint32_t count;
  bool failed;
  /* Cursors: node starts advance in preorder, node ends advance in postorder. */
  size_t start_hint, end_hint, op_hint;
} TreePatch;
static const Edit *patch_edit(TreePatch *p, uint32_t start, uint32_t end) {
  size_t lo = p->start_hint, n = p->edit_count;
  if (lo && p->edits[lo - 1].start >= start) {
    size_t hi = lo;
    lo = 0;
    while (lo < hi) {
      size_t mid = (lo + hi) / 2;
      if (p->edits[mid].start < start) lo = mid + 1; else hi = mid;
    }
  } else {
    size_t step = 0;
    while (lo < n && p->edits[lo].start < start && step < 8) { ++lo; ++step; }
    if (lo < n && p->edits[lo].start < start) {
      size_t hi = n;
      while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->edits[mid].start < start) lo = mid + 1; else hi = mid;
      }
    }
  }
  p->start_hint = lo;
  return lo < n && p->edits[lo].start == start && p->edits[lo].end == end ? &p->edits[lo] : NULL;
}
/* Offsets inside an edit belong to nodes the edit removed. */
static uint32_t patch_offset_at(TreePatch *p, uint32_t offset, size_t *hint) {
  size_t lo = *hint, n = p->edit_count;
  if (lo && p->edits[lo - 1].end > offset) {
    size_t hi = lo;
    lo = 0;
    while (lo < hi) {
      size_t mid = (lo + hi) / 2;
      if (p->edits[mid].end <= offset) lo = mid + 1; else hi = mid;
    }
  } else {
    size_t step = 0;
    while (lo < n && p->edits[lo].end <= offset && step < 8) { ++lo; ++step; }
    if (lo < n && p->edits[lo].end <= offset) {
      size_t hi = n;
      while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->edits[mid].end <= offset) lo = mid + 1; else hi = mid;
      }
    }
  }
  *hint = lo;
  if (lo < n && p->edits[lo].start < offset) p->failed = true;
  return (uint32_t)((int64_t)offset + (lo ? p->shift[lo - 1] : 0));
}
static uint32_t patch_copy_start(TreePatch *p, uint32_t id, uint32_t parent) {
  uint32_t at = p->count++;
  ExpNode node = p->old[id];
  node.start = patch_offset_at(p, node.start, &p->start_hint);
  if (node.operator_length) node.operator_start = patch_offset_at(p, node.operator_start, &p->op_hint);
  node.parent = parent;
  node.first = node.next = UINT32_MAX;
  p->nodes[at] = node;
  return at;
}
/* A name spanning the replacement of edit, in place of old node id. */
static uint32_t patch_name(TreePatch *p, uint32_t id, uint32_t parent, const Edit *edit) {
  uint32_t at = p->count++, start = patch_offset_at(p, edit->start, &p->start_hint);
  ExpNode node = p->old[id];
  node.kind = EXP_NAME;
  node.start = start;
  node.end = start + (uint32_t)strlen(edit->text);
  node.parent = parent;
  node.first = node.next = UINT32_MAX;
  p->nodes[at] = node;
  ++p->matched;
  return at;
}
static uint32_t patch_node(TreePatch *p, uint32_t id, uint32_t parent) {
  const ExpNode *old = &p->old[id];
  const Edit *edit = patch_edit(p, old->start, old->end);
  if (edit && old->kind == EXP_FIELD) return patch_name(p, id, parent, edit);
  uint32_t at = patch_copy_start(p, id, parent), child = old->first, last = UINT32_MAX;
  if (edit && old->kind == EXP_NAME && old->first == UINT32_MAX) ++p->matched;
  else if (edit && old->kind == EXP_FIELD_TYPE && child != UINT32_MAX && p->old[child].kind == EXP_NAME) {
    p->nodes[at].first = patch_name(p, child, at, edit);
    p->nodes[at].end = patch_offset_at(p, old->end, &p->end_hint);
    return at;
  } else if (old->kind == EXP_STRUCT && child != UINT32_MAX && p->old[child].kind == EXP_NAME) {
    uint32_t second = p->old[child].next;
    const Edit *pair = second != UINT32_MAX && p->old[second].kind == EXP_NAME
                           ? patch_edit(p, p->old[child].start, p->old[second].end) : NULL;
    if (pair) {
      last = p->nodes[at].first = patch_name(p, child, at, pair);
      child = p->old[second].next;
    }
  }
  for (; child != UINT32_MAX && !p->failed; child = p->old[child].next) {
    uint32_t copy = patch_node(p, child, at);
    if (last == UINT32_MAX) p->nodes[at].first = copy;
    else p->nodes[last].next = copy;
    last = copy;
  }
  p->nodes[at].end = patch_offset_at(p, old->end, &p->end_hint);
  return at;
}
static void patch_clear_subtree(ExpNode *nodes, uint32_t id) {
  while (id != UINT32_MAX) {
    uint32_t next = nodes[id].next, first = nodes[id].first;
    nodes[id].kind = EXP_NIL;
    nodes[id].start = nodes[id].end = nodes[id].operator_start = 0;
    nodes[id].operator_length = nodes[id].flags = nodes[id].field = 0;
    nodes[id].first = nodes[id].next = nodes[id].parent = UINT32_MAX;
    if (first != UINT32_MAX) patch_clear_subtree(nodes, first);
    id = next;
  }
}
static void patch_node_inplace(TreePatch *p, uint32_t id) {
  ExpNode *node = &p->nodes[id];
  const Edit *edit = patch_edit(p, node->start, node->end);
  if (edit && node->kind == EXP_FIELD) {
    uint32_t start = patch_offset_at(p, edit->start, &p->start_hint);
    patch_clear_subtree(p->nodes, node->first);
    node->kind = EXP_NAME;
    node->start = start;
    node->end = start + (uint32_t)strlen(edit->text);
    node->first = UINT32_MAX;
    ++p->matched;
    return;
  }
  uint32_t old_end = node->end;
  node->start = patch_offset_at(p, node->start, &p->start_hint);
  if (node->operator_length) node->operator_start = patch_offset_at(p, node->operator_start, &p->op_hint);
  uint32_t child = node->first;
  if (edit && node->kind == EXP_NAME && child == UINT32_MAX) {
    ++p->matched;
  } else if (edit && node->kind == EXP_FIELD_TYPE && child != UINT32_MAX && p->nodes[child].kind == EXP_NAME) {
    uint32_t start = patch_offset_at(p, edit->start, &p->start_hint);
    patch_clear_subtree(p->nodes, p->nodes[child].first);
    patch_clear_subtree(p->nodes, p->nodes[child].next);
    p->nodes[child].kind = EXP_NAME;
    p->nodes[child].start = start;
    p->nodes[child].end = start + (uint32_t)strlen(edit->text);
    p->nodes[child].first = UINT32_MAX;
    p->nodes[child].next = UINT32_MAX;
    ++p->matched;
    node->end = patch_offset_at(p, old_end, &p->end_hint);
    return;
  } else if (node->kind == EXP_STRUCT && child != UINT32_MAX && p->nodes[child].kind == EXP_NAME) {
    uint32_t second = p->nodes[child].next;
    const Edit *pair = second != UINT32_MAX && p->nodes[second].kind == EXP_NAME
                           ? patch_edit(p, p->nodes[child].start, p->nodes[second].end) : NULL;
    if (pair) {
      uint32_t start = patch_offset_at(p, pair->start, &p->start_hint);
      uint32_t after = p->nodes[second].next;
      patch_clear_subtree(p->nodes, p->nodes[child].first);
      p->nodes[second].next = UINT32_MAX;
      patch_clear_subtree(p->nodes, second);
      p->nodes[child].kind = EXP_NAME;
      p->nodes[child].start = start;
      p->nodes[child].end = start + (uint32_t)strlen(pair->text);
      p->nodes[child].first = UINT32_MAX;
      p->nodes[child].next = after;
      ++p->matched;
      child = after;
    }
  }
  for (; child != UINT32_MAX && !p->failed; child = p->nodes[child].next)
    patch_node_inplace(p, child);
  node->end = patch_offset_at(p, old_end, &p->end_hint);
}
static bool patch_tree_inplace(ExpSnapshot *snapshot, const Edits *e, size_t new_length, bool *oom) {
  uint32_t count = 0, root = UINT32_MAX;
  ExpNode *nodes = exp_snapshot_mutable_nodes(snapshot, &count, &root, new_length);
  if (!nodes) return false;
  TreePatch p = {.old = nodes, .nodes = nodes, .edits = e->items, .edit_count = e->count};
  p.shift = malloc(e->count * sizeof(*p.shift));
  if (!p.shift) { *oom = true; return false; }
  int64_t growth = 0;
  for (size_t i = 0; i < e->count && !p.failed; ++i) {
    if (e->items[i].start >= e->items[i].end) p.failed = true;
    growth += (int64_t)strlen(e->items[i].text) - (e->items[i].end - e->items[i].start);
    p.shift[i] = growth;
  }
  if (!p.failed) patch_node_inplace(&p, root);
  free(p.shift);
  return !p.failed && p.matched == e->count;
}
/* NULL when an edit does not fit those shapes, and the caller reparses, or
   when allocation fails, which sets *oom. */
static ExpSnapshot *patch_tree(const ExpSnapshotTree *tree, const Edits *e, const char *text, size_t length,
                               bool *oom) {
  if (!tree || tree->error_count || tree->root == UINT32_MAX) return NULL;
  TreePatch p = {.old = tree->nodes, .edits = e->items, .edit_count = e->count};
  p.shift = malloc(e->count * sizeof(*p.shift));
  p.nodes = malloc((size_t)tree->count * sizeof(*p.nodes));
  if (!p.shift || !p.nodes) {
    free(p.shift);
    free(p.nodes);
    *oom = true;
    return NULL;
  }
  int64_t growth = 0;
  for (size_t i = 0; i < e->count && !p.failed; ++i) {
    if (e->items[i].start >= e->items[i].end) p.failed = true;
    growth += (int64_t)strlen(e->items[i].text) - (e->items[i].end - e->items[i].start);
    p.shift[i] = growth;
  }
  uint32_t root = p.failed ? UINT32_MAX : patch_node(&p, tree->root, UINT32_MAX);
  free(p.shift);
  if (p.failed || p.matched != e->count) {
    free(p.nodes);
    return NULL;
  }
  /* Only collapsed pairs drop nodes, so the slack is small. */
  ExpSnapshot *snapshot = exp_snapshot_adopt(text, length, p.nodes, p.count, root);
  if (!snapshot) *oom = true;
  return snapshot;
}
static bool apply_edits(DynSource *s, Edits *e) {
  if (!e->count)
    return true;
  qsort(e->items, e->count, sizeof(*e->items), edit_compare);
  size_t unique = 0;
  for (size_t i = 0; i < e->count; ++i) {
    if (unique && e->items[unique - 1].start == e->items[i].start &&
        e->items[unique - 1].end == e->items[i].end) {
      /* Duplicate rewrites must agree; never select an arbitrary replacement. */
      if (strcmp(e->items[unique - 1].text, e->items[i].text)) return false;
    } else e->items[unique++] = e->items[i];
    if (unique - 1 != i) e->items[i].text = NULL;
  }
  e->count = unique;
  size_t size = s->length, previous = 0;
  for (size_t i = 0; i < e->count; ++i) {
    if (e->items[i].start < previous)
      return false;
    previous = e->items[i].end;
    size =
        size - (e->items[i].end - e->items[i].start) + strlen(e->items[i].text);
  }
  char *out = malloc(size + 1);
  if (!out)
    return false;
  bool adopted_original = !s->original_text;
  if (adopted_original && !s->spans) {
    s->spans = malloc(sizeof(*s->spans));
    if (!s->spans) {
      free(out);
      return false;
    }
    s->spans[0] = (DynSourceSpan){0, s->length, 0, s->length};
    s->span_count = 1;
  }
  DynSourceSpan *spans = NULL;
  size_t span_count = 0, span_capacity = 0, span_cursor = 0;
  size_t in = 0, at = 0;
  for (size_t i = 0; i < e->count; ++i) {
    size_t chunk = e->items[i].start - in;
    if (!copy_spans(s, &spans, &span_count, &span_capacity, &span_cursor, in, e->items[i].start, at)) {
      free(out);
      free(spans);
      return false;
    }
    memcpy(out + at, s->text + in, chunk);
    at += chunk;
    size_t n = strlen(e->items[i].text);
    if (!add_span(&spans, &span_count, &span_capacity, at, at + n,
                  original_offset(s, e->items[i].start),
                  original_offset(s, e->items[i].end))) {
      free(out);
      free(spans);
      return false;
    }
    memcpy(out + at, e->items[i].text, n);
    at += n;
    in = e->items[i].end;
  }
  if (!copy_spans(s, &spans, &span_count, &span_capacity, &span_cursor, in, s->length, at)) {
    free(out);
    free(spans);
    return false;
  }
  memcpy(out + at, s->text + in, s->length - in);
  at += s->length - in;
  out[at] = 0;
  bool oom = false;
  bool inplace = false;
  ExpSnapshot *patched = NULL;
  if (!s->context.syntax_cache && s->compact && exp_snapshot_is_unique(s->compact)) {
    inplace = patch_tree_inplace(s->compact, e, at, &oom);
    if (inplace) patched = s->compact;
  } else {
    patched = patch_tree(dyn_compact_tree(s), e, out, at, &oom);
  }
  /* Budgeted analysis pays for the patched tree about what parsing the text
     would cost: copying and scanning it, plus its nodes. */
  bool charged = !patched ||
      dyn_work_step(&s->context, 2 * (uint64_t)at + exp_snapshot_tree(patched)->count);
  if (oom || !charged) {
    if (patched && !inplace) exp_snapshot_release(patched);
    else if (inplace) dyn_source_discard_syntax(s);
    free(out);
    free(spans);
    return false;
  }
  bool had_reflection = s->compact_reflection;
  bool had_validated = s->compact_validated;
  bool had_target = s->target_text && s->target_text == s->text && s->target_length == s->length &&
                    s->target_for == dyn_context_target(&s->context);
  if (!inplace) dyn_source_discard_syntax(s);
  if (adopted_original) {
    s->original_text = s->text;
    s->original_length = s->length;
  } else {
    free(s->text);
  }
  free(s->spans);
  s->text = out;
  s->length = at;
  s->spans = spans;
  s->span_count = span_count;
  if (patched && had_validated && !s->context.work) {
    const ExpSnapshotTree *tree = exp_snapshot_tree(patched);
    s->compact = patched;
    s->compact_root_start = tree->nodes[tree->root].start;
    s->compact_root_end = tree->nodes[tree->root].end;
    s->compact_validated = s->compact_only = true;
    s->compact_reflection = had_reflection;
    if (had_target) {
      s->target_text = s->text;
      s->target_length = s->length;
    } else {
      dyn_source_target_record(s);
    }
    return true;
  }
  /* Rewritten text must not replace the cached parse of the file on disk. */
  DynSyntaxCache *cache = s->context.syntax_cache;
  s->context.syntax_cache = NULL;
  s->compact = patched;
  dyn_source_target_record(s);
  bool prepared = dyn_source_prepare(s);
  s->context.syntax_cache = cache;
  return prepared;
}
static void free_modules(Module *m, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    free(m[i].dir);
    free(m[i].symbol_path);
    free(m[i].prefix);
    for (size_t j = 0; j < m[i].decl_count; ++j)
      free(m[i].decls[j].name);
    free(m[i].decls);
    free(m[i].decl_buckets);
    for (size_t j = 0; j < m[i].alias_count; ++j) {
      free(m[i].aliases[j].name);
      free(m[i].aliases[j].target);
      free(m[i].aliases[j].path);
    }
    free(m[i].aliases);
  }
  free(m);
}
/* Hash declarations, never function implementations. Include private types and
   constants because public signatures and constant expressions can expose them.
   Syntax ranges avoid matching "pub " inside comments and string literals. */
static uint64_t rewrite_hash(uint64_t hash, const void *data, size_t length) {
  return dyn_hash_bytes(hash, data, length);
}
static bool compact_rewrite_abi(const DynSource *source, const ExpSnapshotTree *tree, Module *module) {
  const ExpNode *nodes = tree->nodes;
  for (uint32_t wrapper = nodes[tree->root].first; wrapper != UINT32_MAX; wrapper = nodes[wrapper].next) {
    if (!dyn_work_step(&source->context, 1)) return false;
    uint32_t node = nodes[wrapper].kind == SRC_DECLARATION ? nodes[wrapper].first : wrapper;
    if (node == UINT32_MAX || nodes[node].kind == SRC_USE) continue;
    uint32_t start = nodes[wrapper].start, end = nodes[wrapper].end;
    if (nodes[node].kind == SRC_FN) {
      if (!(nodes[wrapper].flags & EXP_PUBLIC)) continue;
      for (uint32_t child = nodes[node].first; child != UINT32_MAX; child = nodes[child].next) {
        if (!dyn_work_step(&source->context, 1)) return false;
        if (nodes[child].kind == SRC_BLOCK) { end = nodes[child].start; break; }
      }
    }
    size_t length = end - start;
    if (!dyn_work_step(&source->context, length)) return false;
    module->abi = rewrite_hash(module->abi, &length, sizeof(length));
    module->abi = rewrite_hash(module->abi, source->text + start, length);
  }
  return true;
}
static bool compact_rewrite_declarations(const DynSource *source, const ExpSnapshotTree *tree,
                                          Module *module, bool globals) {
  const ExpNode *nodes = tree->nodes;
  for (uint32_t wrapper = nodes[tree->root].first; wrapper != UINT32_MAX; wrapper = nodes[wrapper].next) {
    if (!dyn_work_step(&source->context, 1)) return false;
    if (nodes[wrapper].kind != SRC_DECLARATION) continue;
    uint32_t node = nodes[wrapper].first;
    if (node == UINT32_MAX) continue;
    bool global = nodes[node].kind == SRC_VARIABLE || nodes[node].kind == SRC_CONST;
    if (global != globals) continue;
    uint32_t name = dyn_compact_name(tree, wrapper);
    if (name == UINT32_MAX) continue;
    DynNameText text_buffer;
    char *text = compact_rewrite_text(&text_buffer, source, tree, name);
    bool ok = text && add_decl(module, text);
    dyn_name_text_free(&text_buffer);
    if (!ok) return false;
  }
  return true;
}
static bool compact_rewrite_imports(const DynSource *source, Module *module, const char *root) {
  DynImports reader;
  if (!dyn_imports_open(&reader, source)) return false;
  DynImportView view;
  bool ok = true;
  while (ok && dyn_imports_next(&reader, &view)) {
    char *path = dyn_import_copy(view.path, view.path_length);
    const char *cached = NULL;
    for (size_t i = 0; path && i < module->alias_count; ++i)
      if (!strcmp(module->aliases[i].path, path)) {
        cached = module->aliases[i].target;
        break;
      }
    char *target = cached ? strdup(cached) :
        (path ? dyn_module_resolve_import(&source->context, root, module->dir, path) : NULL);
    char *alias = view.alias_node ? dyn_import_copy(view.alias, view.alias_length)
                                 : dyn_path_basename(path ? path : "");
    ok = target && alias && add_alias(module, alias, target, path);
    free(path); free(target); free(alias);
  }
  ok = ok && !reader.failed;
  dyn_imports_close(&reader);
  return ok;
}
static bool text_uses_alias(const char *text, size_t length, const char *alias, size_t width) {
  for (size_t at = 0; at + width < length; ++at) {
    if (memcmp(text + at, alias, width) || text[at + width] != '.') continue;
    if (!at || !(isalnum((unsigned char)text[at - 1]) || text[at - 1] == '_' || text[at - 1] == '.'))
      return true;
  }
  return false;
}
/* An import whose module defines an export fn is used by the linker even when
   no code names the module. */
static bool module_has_export(const DynSources *sources, const size_t *owners, const Module *importer,
                              const char *path) {
  size_t target = ALIAS_UNRESOLVED;
  for (size_t i = 0; path && i < importer->alias_count; ++i)
    if (importer->aliases[i].path && !strcmp(importer->aliases[i].path, path)) target = importer->aliases[i].module;
  if (target == ALIAS_UNRESOLVED || target == ALIAS_NO_MODULE) return false;
  for (size_t j = 0; j < sources->count; ++j) {
    if (owners[j] != target) continue;
    const DynSource *s = &sources->items[j];
    const char *text = s->original_text ? s->original_text : s->text;
    size_t length = s->original_text ? s->original_length : s->length;
    for (size_t at = 0; at + 10 <= length; ++at)
      if (!memcmp(text + at, "export fn ", 10) && (!at || text[at - 1] == '\n')) return true;
  }
  return false;
}
/* A text search: a mention in a comment or string counts as a use, so vet stays
   silent rather than reporting an import that is needed. */
static void vet_unused_imports(DynSources *sources, const size_t *owners, const Module *modules) {
  for (size_t i = 0; i < sources->count; ++i) {
    DynSource *source = &sources->items[i];
    if (!source->context.vet || !dyn_source_target_enabled(source)) continue;
    const char *path, *text;
    size_t length, at;
    dyn_source_position(source, 0, &path, &text, &length, &at);
    if (dyn_path_in_library(path)) continue;
    DynImports reader;
    if (!dyn_imports_open(&reader, source)) continue;
    DynImportView view;
    while (dyn_imports_next(&reader, &view)) {
      char *import_path = dyn_import_copy(view.path, view.path_length);
      char *alias = view.alias_node ? dyn_import_copy(view.alias, view.alias_length)
                                    : dyn_path_basename(import_path ? import_path : "");
      bool used = !alias;
      for (size_t j = 0; alias && !used && j < sources->count; ++j)
        if (owners[j] == owners[i])
          used = text_uses_alias(sources->items[j].original_text ? sources->items[j].original_text : sources->items[j].text,
                                 sources->items[j].original_text ? sources->items[j].original_length : sources->items[j].length,
                                 alias, strlen(alias));
      if (!used && !module_has_export(sources, owners, &modules[owners[i]], import_path)) {
        dyn_diagnostic_source("warning", source, view.start, view.end, "import is never used");
        if (source->context.vet_findings) ++*source->context.vet_findings;
      }
      free(import_path);
      free(alias);
    }
    dyn_imports_close(&reader);
  }
}
static bool capture_dependencies(DynSources *sources, Module *modules, size_t count, const size_t *owners) {
  vet_unused_imports(sources, owners, modules);
  bool reflection = false;
  bool *selected = calloc(count, sizeof(*selected));
  if (!selected) return false;
  for (size_t i = 0; i < count; ++i) modules[i].abi = hash_path(modules[i].dir);
  for (size_t i = 0; i < sources->count; ++i) {
    DynSource *source = &sources->items[i];
    Module *module = &modules[owners[i]];
    if (!dyn_source_target_enabled(source)) continue;
    const ExpSnapshotTree *compact = dyn_compact_tree(source);
    if (!compact) { free(selected); return false; }
    reflection |= source->needs_reflection || source->compact_reflection;
    if (!compact_rewrite_abi(source, compact, module)) { free(selected); return false; }
  }
  /* Reflection can expose types introduced while lowering implementations.
     Keep that uncommon case conservative, including enabling/disabling it:
     every key then covers every source's text. That digest is the same for
     each module, so it is taken once, not once per module. */
  uint64_t everything = UINT64_C(1469598103934665603);
  if (reflection)
    for (size_t j = 0; j < sources->count; ++j) {
      everything = rewrite_hash(everything, &sources->items[j].length, sizeof(sources->items[j].length));
      everything = rewrite_hash(everything, sources->items[j].text, sources->items[j].length);
    }
  /* Modules reachable through aliases, walked from a stack. */
  size_t *stack = malloc((count ? count : 1) * sizeof(*stack));
  if (!stack) { free(selected); return false; }
  for (size_t i = 0; i < sources->count; ++i) {
    if (i && owners[i] == owners[i - 1]) continue;
    memset(selected, reflection ? 1 : 0, count * sizeof(*selected));
    selected[owners[i]] = true;
    size_t depth = 0;
    if (!reflection) stack[depth++] = owners[i];
    while (depth) {
      const Module *m = &modules[stack[--depth]];
      for (size_t k = 0; k < m->alias_count; ++k) {
        const Module *target = alias_module(modules, count, &m->aliases[k]);
        if (target && !selected[target - modules]) {
          selected[target - modules] = true;
          stack[depth++] = (size_t)(target - modules);
        }
      }
    }
    DynSource *source = &sources->items[i];
    size_t needed = 0;
    for (size_t j = 0; j < sources->count; ++j) needed += selected[owners[j]];
    source->dependency_sources = malloc(needed * sizeof(size_t));
    if (!source->dependency_sources) { free(selected); free(stack); return false; }
    uint64_t hash = UINT64_C(1469598103934665603);
    hash = rewrite_hash(hash, &reflection, sizeof(reflection));
    for (size_t j = 0; j < count; ++j) if (selected[j])
      hash = rewrite_hash(hash, &modules[j].abi, sizeof(modules[j].abi));
    if (reflection) hash = rewrite_hash(hash, &everything, sizeof(everything));
    for (size_t j = 0; j < sources->count; ++j) if (selected[owners[j]])
      source->dependency_sources[source->dependency_count++] = j;
    source->dependency_hash = hash ? hash : 1;
  }
  free(stack);
  free(selected);
  return true;
}
/* An editor session rewrites every file again on each edit. A file's rewrite
   depends only on its text and its module's rewrite_key, so the result is
   kept per path and reused while both are unchanged. */
enum {
  REWRITE_CACHE_MAX_ENTRIES = 1024,
  REWRITE_CACHE_MAX_BYTES = 32u * 1024u * 1024u
};
struct DynRewriteEntry {
  struct DynRewriteEntry *next;
  struct DynRewriteEntry *lru_prev, *lru_next;
  uint64_t hash;
  char *path, *source, *text;
  size_t source_length, length, bytes;
  uint64_t key;
  bool edited;
  DynSourceSpan *spans;
  size_t span_count;
  ExpSnapshot *snapshot;
  uint32_t root_start, root_end;
  bool reflection;
};
struct DynRewriteTable {
  struct DynRewriteEntry **buckets;
  size_t bucket_capacity;
  size_t count;
  size_t bytes;
  struct DynRewriteEntry *lru_head, *lru_tail;
};
static void rewrite_lru_unlink(DynRewriteTable *table, struct DynRewriteEntry *entry) {
  if (entry->lru_prev) entry->lru_prev->lru_next = entry->lru_next;
  else table->lru_head = entry->lru_next;
  if (entry->lru_next) entry->lru_next->lru_prev = entry->lru_prev;
  else table->lru_tail = entry->lru_prev;
  entry->lru_prev = entry->lru_next = NULL;
}
static void rewrite_lru_push_front(DynRewriteTable *table, struct DynRewriteEntry *entry) {
  entry->lru_prev = NULL;
  entry->lru_next = table->lru_head;
  if (table->lru_head) table->lru_head->lru_prev = entry;
  else table->lru_tail = entry;
  table->lru_head = entry;
}
static void rewrite_entry_free(struct DynRewriteEntry *entry) {
  free(entry->path);
  free(entry->source);
  free(entry->text);
  free(entry->spans);
  exp_snapshot_release(entry->snapshot);
  free(entry);
}
static void rewrite_table_release(DynRewriteTable *table) {
  if (!table) return;
  for (size_t i = 0; i < table->bucket_capacity; ++i) {
    struct DynRewriteEntry *entry = table->buckets[i];
    while (entry) {
      struct DynRewriteEntry *next = entry->next;
      rewrite_entry_free(entry);
      entry = next;
    }
  }
  free(table->buckets);
  free(table);
}
static bool rewrite_table_rehash(DynRewriteTable *table, size_t capacity) {
  if (capacity < table->bucket_capacity ||
      capacity > SIZE_MAX / sizeof(*table->buckets))
    return false;
  struct DynRewriteEntry **buckets = calloc(capacity, sizeof(*buckets));
  if (!buckets) return false;
  size_t mask = capacity - 1;
  for (size_t i = 0; i < table->bucket_capacity; ++i) {
    struct DynRewriteEntry *entry = table->buckets[i];
    while (entry) {
      struct DynRewriteEntry *next = entry->next;
      size_t slot = (size_t)entry->hash & mask;
      entry->next = buckets[slot];
      buckets[slot] = entry;
      entry = next;
    }
  }
  free(table->buckets);
  table->buckets = buckets;
  table->bucket_capacity = capacity;
  return true;
}
static uint64_t rewrite_mix(uint64_t hash, const void *data, size_t length) {
  const unsigned char *bytes = data;
  for (size_t i = 0; i < length; ++i) hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
  return hash;
}
/* Order-independent: declarations and aliases accumulate in source order. */
static void rewrite_module_keys(Module *modules, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    Module *m = &modules[i];
    uint64_t key = rewrite_mix(UINT64_C(14695981039346656037), m->dir, strlen(m->dir) + 1);
    key = rewrite_mix(key, &m->root, sizeof(m->root));
    uint64_t decls = m->decl_count, aliases = m->alias_count;
    for (size_t d = 0; d < m->decl_count; ++d)
      decls += rewrite_mix(UINT64_C(1469598103934665603), m->decls[d].name, strlen(m->decls[d].name));
    for (size_t a = 0; a < m->alias_count; ++a) {
      const Module *target = alias_module(modules, count, &m->aliases[a]);
      unsigned char shape = target ? 1 + (target->root ? 1 : 0) : 0;
      uint64_t alias = rewrite_mix(UINT64_C(1469598103934665603), m->aliases[a].name, strlen(m->aliases[a].name) + 1);
      alias = rewrite_mix(alias, m->aliases[a].target, strlen(m->aliases[a].target) + 1);
      aliases += rewrite_mix(alias, &shape, 1);
    }
    key = rewrite_mix(key, &decls, sizeof(decls));
    m->rewrite_key = rewrite_mix(key, &aliases, sizeof(aliases));
  }
}
static struct DynRewriteEntry **rewrite_find(DynSyntaxCache *cache, const char *path, uint64_t hash) {
  DynRewriteTable *table = cache->rewrites;
  if (!table || !table->bucket_capacity) return NULL;
  size_t slot = (size_t)hash & (table->bucket_capacity - 1);
  struct DynRewriteEntry **at = &table->buckets[slot];
  while (*at && ((*at)->hash != hash || strcmp((*at)->path, path)))
    at = &(*at)->next;
  return at;
}
/* Gives s the cached rewrite of its exact text; false leaves s unchanged. */
static bool rewrite_reuse(DynSyntaxCache *cache, DynSource *s, uint64_t key) {
  if (!s->path) return false;
  uint64_t hash = hash_path(s->path);
  struct DynRewriteEntry **at = rewrite_find(cache, s->path, hash);
  struct DynRewriteEntry *entry = at ? *at : NULL;
  if (!entry || entry->key != key || entry->source_length != s->length || s->original_text ||
      memcmp(entry->source, s->text, s->length)) return false;
  rewrite_lru_unlink(cache->rewrites, entry);
  rewrite_lru_push_front(cache->rewrites, entry);
  if (!entry->edited) return true;
  char *text = malloc(entry->length + 1);
  DynSourceSpan *spans = malloc((entry->span_count ? entry->span_count : 1) * sizeof(*spans));
  if (!text || !spans || !exp_snapshot_retain(entry->snapshot)) {
    free(text);
    free(spans);
    return false;
  }
  memcpy(text, entry->text, entry->length + 1);
  memcpy(spans, entry->spans, entry->span_count * sizeof(*spans));
  dyn_source_discard_syntax(s);
  free(s->spans);
  s->original_text = s->text;
  s->original_length = s->length;
  s->text = text;
  s->length = entry->length;
  s->spans = spans;
  s->span_count = entry->span_count;
  s->compact = entry->snapshot;
  s->compact_root_start = entry->root_start;
  s->compact_root_end = entry->root_end;
  s->compact_validated = s->compact_only = true;
  s->compact_reflection = entry->reflection;
  return true;
}
static void rewrite_table_evict_tail(DynRewriteTable *table) {
  struct DynRewriteEntry *victim = table->lru_tail;
  if (!victim) return;
  rewrite_lru_unlink(table, victim);
  if (table->bucket_capacity) {
    size_t slot = (size_t)victim->hash & (table->bucket_capacity - 1);
    struct DynRewriteEntry **at = &table->buckets[slot];
    while (*at && *at != victim) at = &(*at)->next;
    if (*at == victim) *at = victim->next;
  }
  if (table->count) --table->count;
  table->bytes = table->bytes >= victim->bytes ? table->bytes - victim->bytes : 0;
  rewrite_entry_free(victim);
}
/* Keeps the error-free rewrite of source (the text before rewriting). */
static void rewrite_remember(DynSyntaxCache *cache, const DynSource *s, const char *source, size_t source_length,
                             uint64_t key) {
  bool edited = s->original_text != NULL;
  if (!s->compact || !s->compact_validated || !s->path) return;
  size_t path_len = strlen(s->path);
  size_t entry_bytes = sizeof(struct DynRewriteEntry) + path_len + 1 + source_length + 1 +
                       (edited ? s->length + 1 + s->span_count * sizeof(DynSourceSpan) : 0);
  if (entry_bytes > REWRITE_CACHE_MAX_BYTES) return;
  if (!cache->rewrites) {
    DynRewriteTable *table = calloc(1, sizeof(*table));
    if (!table) return;
    cache->rewrites = table;
    cache->release_rewrites = rewrite_table_release;
  }
  DynRewriteTable *table = cache->rewrites;
  if (!table->bucket_capacity && !rewrite_table_rehash(table, 64)) return;
  struct DynRewriteEntry *entry = calloc(1, sizeof(*entry));
  if (!entry) return;
  entry->path = strdup(s->path);
  entry->source = malloc(source_length + 1);
  entry->text = edited ? malloc(s->length + 1) : NULL;
  entry->spans = edited ? malloc((s->span_count ? s->span_count : 1) * sizeof(*entry->spans)) : NULL;
  if (!entry->path || !entry->source || (edited && (!entry->text || !entry->spans)) ||
      (edited && !exp_snapshot_retain(s->compact))) {
    rewrite_entry_free(entry);
    return;
  }
  entry->hash = hash_path(s->path);
  entry->bytes = entry_bytes;
  memcpy(entry->source, source, source_length);
  entry->source[source_length] = 0;
  entry->source_length = source_length;
  entry->key = key;
  entry->edited = edited;
  if (edited) {
    memcpy(entry->text, s->text, s->length + 1);
    entry->length = s->length;
    memcpy(entry->spans, s->spans, s->span_count * sizeof(*entry->spans));
    entry->span_count = s->span_count;
    entry->snapshot = s->compact;
    entry->root_start = s->compact_root_start;
    entry->root_end = s->compact_root_end;
    entry->reflection = s->compact_reflection;
  }
  struct DynRewriteEntry **at = rewrite_find(cache, s->path, entry->hash);
  if (at && *at) {
    struct DynRewriteEntry *old = *at;
    entry->next = old->next;
    rewrite_lru_unlink(table, old);
    table->bytes = table->bytes >= old->bytes ? table->bytes - old->bytes : 0;
    rewrite_entry_free(old);
    *at = entry;
    table->bytes += entry->bytes;
    rewrite_lru_push_front(table, entry);
  } else {
    while (table->lru_tail &&
           (table->count >= REWRITE_CACHE_MAX_ENTRIES ||
            entry->bytes > REWRITE_CACHE_MAX_BYTES - table->bytes))
      rewrite_table_evict_tail(table);
    if ((table->count + 1) * 2 > table->bucket_capacity)
      rewrite_table_rehash(table, table->bucket_capacity * 2);
    size_t slot = (size_t)entry->hash & (table->bucket_capacity - 1);
    entry->next = table->buckets[slot];
    table->buckets[slot] = entry;
    ++table->count;
    table->bytes += entry->bytes;
    rewrite_lru_push_front(table, entry);
  }
  cache->release_rewrites = rewrite_table_release;
}
typedef struct {
  DynSources *sources;
  Module *modules;
  size_t module_count;
  const size_t *owners;
  DynScopeIndex *scopes;
  const bool *scope_ready;
  size_t scope_first, scope_count;
  /* Per source: a local that takes an import alias's name, as start + 1. */
  size_t *shadowed;
  const bool *skip; /* Already rewritten from ModCache. */
  atomic_size_t next;
  atomic_bool failed;
} RewriteJobs;
/* Locals never take the name of a module the file's module imports: a local
   would otherwise silently hide every `alias.member` use in its scope. */
static size_t alias_shadowed(const DynSource *s, const Module *m, const DynScopeIndex *locals) {
  for (size_t i = 0; i < locals->count; ++i) {
    const DynScopeBinding *b = &locals->items[i];
    for (size_t j = 0; j < m->alias_count; ++j)
      if (strlen(m->aliases[j].name) == b->length && !memcmp(m->aliases[j].name, b->name, b->length) &&
          b->name >= s->text && b->name < s->text + s->length)
        return (size_t)(b->name - s->text) + 1;
  }
  return 0;
}
/* Each source rewrites independently against the read-only module tables. */
static bool rewrite_source(DynSource *s, Module *m, Module *modules, size_t module_count,
                           DynScopeIndex *precomputed, size_t *shadowed) {
  DynSyntaxCache *cache = s->context.syntax_cache;
  if (cache && rewrite_reuse(cache, s, m->rewrite_key)) return true;
  const ExpSnapshotTree *tree = dyn_compact_tree(s);
  if (!tree) return false;
  Edits edits = {0};
  DynScopeIndex owned_locals = {0};
  const DynScopeIndex *locals = precomputed;
  bool fresh = !s->original_text;
  bool ok = true;
  if (!locals) {
    ok = dyn_scope_build(&owned_locals, s);
    locals = &owned_locals;
  }
  if (ok && m->alias_count) *shadowed = alias_shadowed(s, m, locals);
  ok = ok && compact_rewrite_nodes(s, tree, m, modules, module_count, &edits, locals) &&
            apply_edits(s, &edits);
  if (ok && *shadowed) {
    /* Move the offset past the edits before it, into the rewritten text. */
    size_t at = *shadowed - 1, moved = at;
    for (size_t i = 0; i < edits.count && edits.items[i].end <= at; ++i)
      moved = moved - (edits.items[i].end - edits.items[i].start) + strlen(edits.items[i].text);
    *shadowed = moved + 1;
  }
  edits_free(&edits);
  if (precomputed) dyn_scope_free(precomputed);
  else dyn_scope_free(&owned_locals);
  if (ok && cache && fresh && !*shadowed)
    rewrite_remember(cache, s, s->original_text ? s->original_text : s->text,
                     s->original_text ? s->original_length : s->length, m->rewrite_key);
  return ok;
}
static void rewrite_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  RewriteJobs *jobs = raw;
  for (;;) {
    size_t i = atomic_fetch_add(&jobs->next, 1);
    if (i >= jobs->sources->count || atomic_load(&jobs->failed))
      return;
    if (jobs->skip && jobs->skip[i]) continue;
    DynSource *s = &jobs->sources->items[i];
    DynScopeIndex *precomputed = NULL;
    if (jobs->scopes && jobs->scope_ready && i >= jobs->scope_first &&
        i - jobs->scope_first < jobs->scope_count && jobs->scope_ready[i - jobs->scope_first])
      precomputed = &jobs->scopes[i - jobs->scope_first];
    if (dyn_source_target_enabled(s) != 0 &&
        !rewrite_source(s, &jobs->modules[jobs->owners[i]], jobs->modules, jobs->module_count,
                        precomputed, &jobs->shadowed[i]))
      atomic_store(&jobs->failed, true);
  }
}
static void rewrite_parallel(RewriteJobs *jobs, const DynSources *sources) {
#ifndef _WIN32
  unsigned workers = 1;
  /* Budgeted and cached editor analysis share mutable context state. */
  const DynContext *context = sources->count ? &sources->items[0].context : NULL;
  if (context && !context->work && !context->syntax_cache)
    workers = dyn_pool_online();
  if (workers > sources->count)
    workers = (unsigned)sources->count;
  dyn_pool_run(rewrite_worker, jobs, workers);
#else
  (void)sources;
  rewrite_worker(jobs, 0, 1);
#endif
}
int dyn_module_rewrite_project(const char *project_root, DynSources *sources) {
  return dyn_module_rewrite_project_scopes(project_root, sources, NULL, NULL, 0, 0);
}
int dyn_module_rewrite_project_scopes(const char *project_root, DynSources *sources,
                                      DynScopeIndex *scopes, const bool *scope_ready,
                                      size_t scope_first, size_t scope_count) {
  return dyn_module_rewrite_project_cached(project_root, sources, scopes, scope_ready,
                                           scope_first, scope_count, NULL, 0);
}
int dyn_module_rewrite_project_cached(const char *project_root, DynSources *sources,
                                      DynScopeIndex *scopes, const bool *scope_ready,
                                      size_t scope_first, size_t scope_count,
                                      const DynCachedModuleInfo *cached, size_t cached_count) {
  char *root = realpath(project_root, NULL);
  if (!root)
    return 1;
  Module *modules = NULL;
  size_t module_count = 0, module_capacity = 0;
  ModuleIndex index = {0};
  int result = 0;
  /* Each source's module, resolved once: resolving a path is several system calls. */
  size_t *owners = malloc((sources->count ? sources->count : 1) * sizeof(*owners));
  bool *skip_source = cached && cached_count ? calloc(sources->count ? sources->count : 1, sizeof(bool)) : NULL;
  if (!owners || (cached && cached_count && !skip_source))
    result = 2;
  for (size_t i = 0; i < sources->count && !result; ++i) {
    char *dir = source_dir(sources->items[i].path);
    if (!dir) {
      result = 2;
      break;
    }
    Module *found = module_index_find(&index, modules, dir);
    if (found) {
      owners[i] = (size_t)(found - modules);
      free(dir);
    } else {
      if (module_count == module_capacity) {
        size_t ncap = module_capacity ? module_capacity * 2 : 16;
        if (ncap < module_capacity || ncap > SIZE_MAX / sizeof(*modules)) {
          free(dir);
          result = 2;
          break;
        }
        Module *p = realloc(modules, ncap * sizeof(*p));
        if (!p) {
          free(dir);
          result = 2;
          break;
        }
        modules = p;
        module_capacity = ncap;
      }
      modules[module_count] = (Module){.dir = dir, .root = !strcmp(dir, root)};
      if (!module_index_add(&index, modules, module_count)) {
        free(dir);
        result = 2;
        break;
      }
      owners[i] = module_count++;
    }
  }
  bool *cached_mod = cached && cached_count ? calloc(module_count ? module_count : 1, sizeof(bool)) : NULL;
  if (cached && cached_count && !cached_mod) result = 2;
  for (size_t ci = 0; !result && cached && ci < cached_count; ++ci) {
    if (!cached[ci].cached_ok || !cached[ci].dir) continue;
    Module *m = module_index_find(&index, modules, cached[ci].dir);
    if (!m) continue;
    size_t midx = (size_t)(m - modules);
    cached_mod[midx] = true;
    for (size_t d = 0; d < cached[ci].decl_count; ++d)
      if (!add_decl(m, cached[ci].decls[d])) { result = 2; break; }
    for (size_t a = 0; !result && a < cached[ci].alias_count; ++a)
      if (!add_alias(m, cached[ci].aliases[a], cached[ci].targets[a], cached[ci].import_paths[a])) { result = 2; break; }
  }
  if (!result && skip_source && cached_mod) {
    for (size_t si = 0; si < sources->count; ++si)
      skip_source[si] = cached_mod[owners[si]];
  }
  for (size_t si = 0; si < sources->count && !result; ++si) {
    if (skip_source && skip_source[si]) continue;
    if (dyn_source_target_enabled(&sources->items[si]) == 0)
      continue;
    DynSource *s = &sources->items[si];
    Module *m = &modules[owners[si]];
    const ExpSnapshotTree *compact = dyn_compact_tree(s);
    if (!compact || !compact_rewrite_declarations(s, compact, m, false) ||
        !compact_rewrite_imports(s, m, root)) result = 2;
  }
  if (!result) resolve_aliases(modules, module_count, &index);
  if (!result && !assign_symbol_paths(modules, module_count, root)) result = 2;
  free(index.slots);
  for (size_t si = 0; si < sources->count && !result; ++si) {
    if (skip_source && skip_source[si]) continue;
    if (dyn_source_target_enabled(&sources->items[si]) == 0)
      continue;
    DynSource *s = &sources->items[si];
    Module *m = &modules[owners[si]];
    const ExpSnapshotTree *compact = dyn_compact_tree(s);
    if (!compact || !compact_rewrite_declarations(s, compact, m, true)) result = 2;
  }
  if (!result && sources->count && sources->items[0].context.syntax_cache)
    rewrite_module_keys(modules, module_count);
  if (!result) {
    size_t *shadowed = calloc(sources->count ? sources->count : 1, sizeof(*shadowed));
    RewriteJobs jobs = {.sources = sources, .modules = modules,
                        .module_count = module_count, .owners = owners,
                        .scopes = scopes, .scope_ready = scope_ready,
                        .scope_first = scope_first, .scope_count = scope_count,
                        .shadowed = shadowed, .skip = skip_source};
    atomic_init(&jobs.next, 0);
    atomic_init(&jobs.failed, false);
    if (!shadowed)
      result = 2;
    else
      rewrite_parallel(&jobs, sources);
    if (!result && atomic_load(&jobs.failed))
      result = 2;
    for (size_t i = 0; !result && i < sources->count; ++i) {
      if (!shadowed[i]) continue;
      size_t at = shadowed[i] - 1, end = at;
      const DynSource *source = &sources->items[i];
      while (end < source->length && (isalnum((unsigned char)source->text[end]) || source->text[end] == '_')) ++end;
      char message[256];
      snprintf(message, sizeof(message),
               "a local cannot take the name of the imported module '%.*s'; rename the local",
               (int)(end - at), source->text + at);
      dyn_diagnostic_source("error", source, at, end, message);
      shadowed[i] = SIZE_MAX;
    }
    for (size_t i = 0; !result && i < sources->count; ++i)
      if (shadowed[i] == SIZE_MAX) result = 1;
    free(shadowed);
  }
  if (!result && !capture_dependencies(sources, modules, module_count, owners)) result = 2;
  free(skip_source);
  free(cached_mod);
  free(owners);
  free_modules(modules, module_count);
  free(root);
  if (result == 2)
    fprintf(stderr,
            "error: failed to create module-qualified compiler symbols\n");
  return result;
}
