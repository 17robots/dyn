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
  Alias *aliases;
  size_t alias_count, alias_capacity;
  bool root;
  bool has_cached_abi;
  uint64_t abi;
  /* The module's import path (see dyn_module_symbol_path), in its symbols. */
  char *symbol_path;
} Module;

static char *source_dir(const char *path) {
  char *full = realpath(path, NULL);
  if (!full) {
    /* An editor overlay may name a file which has not been saved yet. */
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
  size_t common = 0;
  for (size_t i = 0; dir[i] && dir[i] == project_root[i]; ++i)
    if (dir[i] == '/') common = i;
  size_t root_length = strlen(project_root), dir_length = strlen(dir);
  if (!strncmp(dir, project_root, root_length) && (dir[root_length] == '/' || !dir[root_length])) common = root_length;
  else if (!strncmp(dir, project_root, dir_length) && project_root[dir_length] == '/') common = dir_length;
  if (!append_path(out, capacity, &used, "./", 2)) return false;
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
  size_t root_length = strlen(root);
  for (size_t i = 0; i < count; ++i) {
    if (modules[i].symbol_path) continue;
    const char *dir = modules[i].dir;
    bool inside = !strncmp(dir, root, root_length) && (dir[root_length] == '/' || !dir[root_length]);
    char path[4096];
    bool ok = inside ? project_symbol_path(dir, root, path, sizeof(path)) : dyn_module_symbol_path(dir, root, path, sizeof(path));
    if (!ok || !(modules[i].symbol_path = strdup(path))) return false;
  }
  return true;
}
static void free_modules(Module *m, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    free(m[i].dir);
    free(m[i].symbol_path);
    for (size_t j = 0; j < m[i].alias_count; ++j) {
      free(m[i].aliases[j].name);
      free(m[i].aliases[j].target);
      free(m[i].aliases[j].path);
    }
    free(m[i].aliases);
  }
  free(m);
}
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
static char *rewrite_import_copy_buf(const char *text, size_t length, char *buf, size_t cap, bool *heap) {
  if (!text) { *heap = false; return NULL; }
  if (length + 1 <= cap) {
    memcpy(buf, text, length);
    buf[length] = 0;
    *heap = false;
    return buf;
  }
  *heap = true;
  return dyn_import_copy(text, length);
}
static char *rewrite_path_basename_buf(const char *path, char *buf, size_t cap, bool *heap) {
  if (strcmp(path, ".") != 0 && strcmp(path, "..") != 0) {
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') --n;
    size_t start = n;
    while (start > 0 && path[start - 1] != '/') --start;
    size_t len = n - start;
    if (len + 1 <= cap) {
      memcpy(buf, path + start, len);
      buf[len] = 0;
      *heap = false;
      return buf;
    }
  }
  *heap = true;
  return dyn_path_basename(path);
}
static bool compact_rewrite_imports(const DynSource *source, Module *module, const char *root,
                                    DynImportResolver **resolver) {
  DynImports reader;
  if (!dyn_imports_open(&reader, source)) return false;
  DynImportView view;
  bool ok = true;
  while (ok && dyn_imports_next(&reader, &view)) {
    char path_buf[512];
    bool path_heap = false;
    char *path = rewrite_import_copy_buf(view.path, view.path_length, path_buf, sizeof(path_buf), &path_heap);
    const char *cached = NULL;
    for (size_t i = 0; path && i < module->alias_count; ++i)
      if (!strcmp(module->aliases[i].path, path)) {
        cached = module->aliases[i].target;
        break;
      }
    char *owned_target = NULL;
    if (!cached && path) {
      if (resolver) {
        if (!*resolver) *resolver = dyn_module_resolver_open(&source->context, root);
        owned_target = dyn_module_resolver_resolve(*resolver, module->dir, path);
      } else {
        owned_target = dyn_module_resolve_import(&source->context, root, module->dir, path);
      }
    }
    const char *target = cached ? cached : owned_target;
    char alias_buf[256];
    bool alias_heap = false;
    char *alias = view.alias_node ? rewrite_import_copy_buf(view.alias, view.alias_length, alias_buf, sizeof(alias_buf), &alias_heap)
                                 : rewrite_path_basename_buf(path ? path : "", alias_buf, sizeof(alias_buf), &alias_heap);
    ok = target && alias && add_alias(module, alias, target, path);
    if (path_heap) free(path);
    free(owned_target);
    if (alias_heap) free(alias);
  }
  ok = ok && !reader.failed;
  dyn_imports_close(&reader);
  return ok;
}
static bool text_uses_alias(const char *text, size_t length, const char *alias, size_t width) {
  if (!width || width >= length) return false;
  char first = alias[0];
  size_t limit = length - width;
  const char *p = text, *end = text + limit;
  while (p < end) {
    const char *hit = memchr(p, first, (size_t)(end - p));
    if (!hit) return false;
    size_t at = (size_t)(hit - text);
    if (text[at + width] == '.' &&
        (width == 1 || !memcmp(hit + 1, alias + 1, width - 1)) &&
        (!at || !(isalnum((unsigned char)text[at - 1]) || text[at - 1] == '_' || text[at - 1] == '.')))
      return true;
    p = hit + 1;
  }
  return false;
}
static bool module_has_export(const DynSources *sources, const size_t *owners, const Module *importer,
                              const char *path) {
  size_t target = ALIAS_UNRESOLVED;
  for (size_t i = 0; path && i < importer->alias_count; ++i)
    if (importer->aliases[i].path && !strcmp(importer->aliases[i].path, path)) target = importer->aliases[i].module;
  if (target == ALIAS_UNRESOLVED || target == ALIAS_NO_MODULE) return false;
  for (size_t j = 0; j < sources->count; ++j) {
    if (owners[j] != target) continue;
    const DynSource *s = &sources->items[j];
    const char *text = s->text;
    size_t length = s->length;
    for (size_t at = 0; at + 10 <= length; ++at)
      if (!memcmp(text + at, "export fn ", 10) && (!at || text[at - 1] == '\n')) return true;
  }
  return false;
}
static void vet_unused_imports(DynSources *sources, const size_t *owners, const Module *modules) {
  /* Remember (owner, alias) pairs already proven used across this pass so
     repeated `use "core/slice"` across many files in one module do not rescan. */
  typedef struct { size_t owner; char *alias; size_t len; } UsedAlias;
  UsedAlias *known = NULL;
  size_t known_count = 0, known_cap = 0;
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
      size_t alias_len = alias ? strlen(alias) : 0;
      bool used = !alias;
      for (size_t k = 0; !used && k < known_count; ++k)
        if (known[k].owner == owners[i] && known[k].len == alias_len &&
            !memcmp(known[k].alias, alias, alias_len))
          used = true;
      if (!used) {
        used = text_uses_alias(sources->items[i].text, sources->items[i].length, alias, alias_len);
        for (size_t j = 0; !used && j < sources->count; ++j)
          if (j != i && owners[j] == owners[i])
            used = text_uses_alias(sources->items[j].text, sources->items[j].length, alias, alias_len);
        if (used) {
          if (known_count == known_cap) {
            size_t next_cap = known_cap ? known_cap * 2 : 32;
            UsedAlias *grown = realloc(known, next_cap * sizeof(*grown));
            if (grown) { known = grown; known_cap = next_cap; }
          }
          if (known_count < known_cap) {
            char *copy = strdup(alias);
            if (copy) known[known_count++] = (UsedAlias){owners[i], copy, alias_len};
          }
        }
      }
      if (!used && !module_has_export(sources, owners, &modules[owners[i]], import_path)) {
        dyn_diagnostic_source("warning", source, view.start, view.end, "import is never used");
        if (source->context.vet_findings) ++*source->context.vet_findings;
      }
      free(import_path);
      free(alias);
    }
    dyn_imports_close(&reader);
  }
  for (size_t k = 0; k < known_count; ++k) free(known[k].alias);
  free(known);
}
static bool capture_dependencies(DynSources *sources, Module *modules, size_t count, const size_t *owners) {
  vet_unused_imports(sources, owners, modules);
  bool reflection = false;
  bool *selected = calloc(count, sizeof(*selected));
  if (!selected) return false;
  for (size_t i = 0; i < count; ++i)
    if (!modules[i].has_cached_abi) modules[i].abi = hash_path(modules[i].dir);
  for (size_t i = 0; i < sources->count; ++i) {
    DynSource *source = &sources->items[i];
    Module *module = &modules[owners[i]];
    if (!dyn_source_target_enabled(source)) continue;
    if (module->has_cached_abi) {
      reflection |= source->needs_reflection || source->compact_reflection;
      continue;
    }
    const ExpSnapshotTree *compact = dyn_compact_tree(source);
    if (!compact) { free(selected); return false; }
    reflection |= source->needs_reflection || source->compact_reflection;
    if (!compact_rewrite_abi(source, compact, module)) { free(selected); return false; }
  }
  uint64_t everything = UINT64_C(1469598103934665603);
  if (reflection)
    for (size_t j = 0; j < sources->count; ++j) {
      everything = rewrite_hash(everything, &sources->items[j].length, sizeof(sources->items[j].length));
      everything = rewrite_hash(everything, sources->items[j].text, sources->items[j].length);
    }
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
    free(source->dependency_sources);
    source->dependency_sources = NULL;
    source->dependency_count = 0;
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

/* Locals never take the name of a module the file's module imports: a local
   would otherwise silently hide every `alias.member` use in its scope. */
static size_t alias_shadowed(const DynSource *s, const Module *m, const DynScopeIndex *locals) {
  if (!m->alias_count || !locals->count) return 0;
  size_t stack_lens[64];
  size_t *alias_lens = m->alias_count <= 64 ? stack_lens : malloc(m->alias_count * sizeof(*alias_lens));
  if (!alias_lens) return 0;
  for (size_t j = 0; j < m->alias_count; ++j)
    alias_lens[j] = strlen(m->aliases[j].name);
  size_t result = 0;
  const char *text_end = s->text + s->length;
  for (size_t i = 0; i < locals->count && !result; ++i) {
    const DynScopeBinding *b = &locals->items[i];
    if (!b->length || b->name < s->text || b->name >= text_end) continue;
    char first = b->name[0];
    for (size_t j = 0; j < m->alias_count; ++j)
      if (alias_lens[j] == b->length && m->aliases[j].name[0] == first &&
          !memcmp(m->aliases[j].name, b->name, b->length)) {
        result = (size_t)(b->name - s->text) + 1;
        break;
      }
  }
  if (alias_lens != stack_lens) free(alias_lens);
  return result;
}
typedef struct {
  DynSources *sources;
  Module *modules;
  size_t module_count;
  const size_t *owners;
  DynScopeIndex *scopes;
  const bool *scope_ready;
  size_t scope_first, scope_count;
  size_t *shadowed;
  const bool *skip;
  atomic_size_t next;
  atomic_bool failed;
} ShadowJobs;
static void shadow_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  ShadowJobs *jobs = raw;
  for (;;) {
    size_t i = atomic_fetch_add(&jobs->next, 1);
    if (i >= jobs->sources->count || atomic_load(&jobs->failed))
      return;
    DynSource *s = &jobs->sources->items[i];
    Module *m = &jobs->modules[jobs->owners[i]];
    DynScopeIndex *precomputed = NULL;
    if (jobs->scopes && jobs->scope_ready && i >= jobs->scope_first &&
        i - jobs->scope_first < jobs->scope_count && jobs->scope_ready[i - jobs->scope_first])
      precomputed = &jobs->scopes[i - jobs->scope_first];
    if ((jobs->skip && jobs->skip[i]) || !m->alias_count || dyn_source_target_enabled(s) == 0) {
      if (precomputed) dyn_scope_free(precomputed);
      continue;
    }
    DynScopeIndex owned = {0};
    const DynScopeIndex *locals = precomputed;
    bool ok = true;
    if (!locals) {
      ok = dyn_scope_build(&owned, s);
      locals = &owned;
    }
    if (ok) jobs->shadowed[i] = alias_shadowed(s, m, locals);
    if (precomputed) dyn_scope_free(precomputed);
    else dyn_scope_free(&owned);
    if (!ok) atomic_store(&jobs->failed, true);
  }
}
static bool build_module_table(DynSources *sources, const Module *modules, size_t count, const size_t *owners) {
  dyn_module_table_free(&sources->modules);
  if (!count) return true;
  sources->modules.modules = calloc(count, sizeof(*sources->modules.modules));
  if (!sources->modules.modules) return false;
  sources->modules.count = count;
  for (size_t i = 0; i < count; ++i) {
    const Module *m = &modules[i];
    DynModuleInfo *out = &sources->modules.modules[i];
    out->is_root = m->root;
    out->owner_hash = (!m->root && m->symbol_path) ? dyn_module_owner_value(m->symbol_path) : 0;
    if (m->dir && !(out->dir = strdup(m->dir))) { dyn_module_table_free(&sources->modules); return false; }
    if (m->symbol_path && !(out->symbol_path = strdup(m->symbol_path))) { dyn_module_table_free(&sources->modules); return false; }
    size_t resolved = 0;
    for (size_t a = 0; a < m->alias_count; ++a)
      if (m->aliases[a].module < count) ++resolved;
    if (resolved) {
      out->aliases = calloc(resolved, sizeof(*out->aliases));
      if (!out->aliases) { dyn_module_table_free(&sources->modules); return false; }
      for (size_t a = 0; a < m->alias_count; ++a) {
        if (m->aliases[a].module >= count) continue;
        char *copy = strdup(m->aliases[a].name);
        if (!copy) { dyn_module_table_free(&sources->modules); return false; }
        out->aliases[out->alias_count++] = (DynModuleAlias){copy, strlen(copy), (uint32_t)m->aliases[a].module};
      }
    }
  }
  for (size_t i = 0; i < sources->count; ++i)
    sources->items[i].module_id = (uint32_t)owners[i];
  return true;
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
  size_t *owners = malloc((sources->count ? sources->count : 1) * sizeof(*owners));
  bool *skip_source = cached && cached_count ? calloc(sources->count ? sources->count : 1, sizeof(bool)) : NULL;
  if (!owners || (cached && cached_count && !skip_source))
    result = 2;
  /* Index cached canonical dirs so files inside cached modules skip realpath(). */
  size_t *cached_dir_slots = NULL;
  size_t cached_dir_mask = 0;
  if (!result && cached && cached_count) {
    size_t cap = 16;
    while (cap < cached_count * 2) cap *= 2;
    cached_dir_slots = calloc(cap, sizeof(*cached_dir_slots));
    if (cached_dir_slots) {
      cached_dir_mask = cap - 1;
      for (size_t ci = 0; ci < cached_count; ++ci) {
        if (!cached[ci].cached_ok || !cached[ci].dir) continue;
        size_t slot = (size_t)hash_path(cached[ci].dir) & cached_dir_mask;
        while (cached_dir_slots[slot]) slot = (slot + 1) & cached_dir_mask;
        cached_dir_slots[slot] = ci + 1;
      }
    }
  }
  for (size_t i = 0; i < sources->count && !result; ++i) {
    char *dir = NULL;
    if (cached_dir_slots) {
      const char *p = sources->items[i].path;
      const char *slash = strrchr(p, '/');
      if (slash && slash > p) {
        size_t dlen = (size_t)(slash - p);
        uint64_t h = UINT64_C(1469598103934665603);
        for (size_t k = 0; k < dlen; ++k) {
          h ^= (unsigned char)p[k];
          h *= UINT64_C(1099511628211);
        }
        size_t slot = (size_t)h & cached_dir_mask;
        while (cached_dir_slots[slot]) {
          const char *cdir = cached[cached_dir_slots[slot] - 1].dir;
          if (strlen(cdir) == dlen && !memcmp(cdir, p, dlen)) {
            dir = strdup(cdir);
            break;
          }
          slot = (slot + 1) & cached_dir_mask;
        }
      }
    }
    if (!dir) dir = source_dir(sources->items[i].path);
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
  free(cached_dir_slots);
  bool *cached_mod = cached && cached_count ? calloc(module_count ? module_count : 1, sizeof(bool)) : NULL;
  if (cached && cached_count && !cached_mod) result = 2;
  for (size_t ci = 0; !result && cached && ci < cached_count; ++ci) {
    if (!cached[ci].cached_ok || !cached[ci].dir) continue;
    Module *m = module_index_find(&index, modules, cached[ci].dir);
    if (!m) continue;
    size_t midx = (size_t)(m - modules);
    cached_mod[midx] = true;
    if (cached[ci].has_abi) {
      m->abi = cached[ci].abi;
      m->has_cached_abi = true;
    }
    for (size_t a = 0; !result && a < cached[ci].alias_count; ++a)
      if (!add_alias(m, cached[ci].aliases[a], cached[ci].targets[a], cached[ci].import_paths[a])) { result = 2; break; }
  }
  if (!result && skip_source && cached_mod) {
    for (size_t si = 0; si < sources->count; ++si)
      skip_source[si] = cached_mod[owners[si]];
  }
  DynImportResolver *import_resolver = NULL;
  for (size_t si = 0; si < sources->count && !result; ++si) {
    if (skip_source && skip_source[si]) continue;
    if (dyn_source_target_enabled(&sources->items[si]) == 0)
      continue;
    DynSource *s = &sources->items[si];
    Module *m = &modules[owners[si]];
    if (!compact_rewrite_imports(s, m, root, &import_resolver)) result = 2;
  }
  dyn_module_resolver_close(import_resolver);
  if (!result) resolve_aliases(modules, module_count, &index);
  if (!result && !assign_symbol_paths(modules, module_count, root)) result = 2;
  free(index.slots);
  if (!result) {
    size_t *shadowed = calloc(sources->count ? sources->count : 1, sizeof(*shadowed));
    ShadowJobs jobs = {.sources = sources, .modules = modules,
                       .module_count = module_count, .owners = owners,
                       .scopes = scopes, .scope_ready = scope_ready,
                       .scope_first = scope_first, .scope_count = scope_count,
                       .shadowed = shadowed, .skip = skip_source};
    atomic_init(&jobs.next, 0);
    atomic_init(&jobs.failed, false);
    if (!shadowed) {
      result = 2;
    } else {
#ifndef _WIN32
      unsigned workers = 1;
      const DynContext *context = sources->count ? &sources->items[0].context : NULL;
      if (context && !context->work && !context->syntax_cache)
        workers = dyn_pool_online();
      if (workers > sources->count) workers = (unsigned)sources->count;
      dyn_pool_run(shadow_worker, &jobs, workers);
#else
      shadow_worker(&jobs, 0, 1);
#endif
    }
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
  if (!result && !build_module_table(sources, modules, module_count, owners)) result = 2;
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
