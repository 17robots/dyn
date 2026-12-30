#define _POSIX_C_SOURCE 200809L
#include "module_internal.h"
#include "dyn_pool.h"
#include "dyn_scope.h"
#include "dyn_compact.h"
#include "dyn_imports.h"
#include "dyn_hash.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <pthread.h>
#include <stdatomic.h>
#endif
extern char *realpath(const char *, char *);

static char *mod_strdup(ModStrChunk **head, const char *s) {
  size_t len = strlen(s) + 1;
  ModStrChunk *c = *head;
  if (!c || c->size - c->used < len) {
    size_t sz = len > 4096 ? len : 4096;
    c = malloc(sizeof(ModStrChunk) + sz);
    if (!c) return NULL;
    c->next = *head;
    c->used = 0;
    c->size = sz;
    *head = c;
  }
  char *dst = c->data + c->used;
  memcpy(dst, s, len);
  c->used += len;
  return dst;
}
void mod_str_free(ModStrChunk *c) {
  while (c) {
    ModStrChunk *next = c->next;
    free(c);
    c = next;
  }
}
static char *mod_path_join_buf(const char *a, const char *b, char *buf, size_t cap, bool *heap) {
  size_t an = strlen(a), bn = strlen(b);
  bool slash = an && a[an - 1] != '/';
  size_t need = an + (size_t)slash + bn + 1;
  if (need <= cap) {
    memcpy(buf, a, an);
    if (slash) buf[an++] = '/';
    memcpy(buf + an, b, bn + 1);
    *heap = false;
    return buf;
  }
  *heap = true;
  return dyn_path_join(a, b);
}
static char *mod_import_copy_buf(const char *text, size_t length, char *buf, size_t cap, bool *heap) {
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
static char *mod_path_basename_buf(const char *path, char *buf, size_t cap, bool *heap) {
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
/* Module directories parsed ahead of the serial visit. A failed load stays
   empty so visit repeats it and reports the error in the usual order. */
static bool share_syntax(DynSource *, const DynSource *);
static int overlay_source_order(const void *left, const void *right) {
  return strcmp(((const DynSource *)left)->path,
                ((const DynSource *)right)->path);
}
static bool apply_overrides(const DynContext *context, DynSources *sources,
                            const DynSources *overrides,
                            const char *directory) {
  if (!overrides)
    return true;
  size_t directory_length = strlen(directory);
  for (size_t j = 0; j < overrides->count; ++j) {
    const DynSource *replacement = &overrides->items[j];
    const char *path = replacement->path;
    if (!strncmp(path, "file://", 7))
      path += 7;
    const char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) != directory_length ||
        memcmp(path, directory, directory_length))
      continue;
    size_t length = strlen(path);
    if (length < 4 || strcmp(path + length - 4, ".dyn"))
      continue;
    size_t i = 0;
    while (i < sources->count && strcmp(sources->items[i].path, path))
      ++i;
    if (i == sources->count) {
      DynSource added = *replacement;
      added.path = (char *)path;
      added.context = *context;
      if (!mod_append_source(sources, &added))
        return false;
    } else {
      char *text = malloc(replacement->length + 1);
      if (!text)
        return false;
      memcpy(text, replacement->text, replacement->length + 1);
      dyn_source_discard_syntax(&sources->items[i]);
      free(sources->items[i].text);
      sources->items[i].text = text;
      sources->items[i].length = replacement->length;
      if (!share_syntax(&sources->items[i], replacement))
        return false;
    }
  }
  if (sources->count > 1)
    qsort(sources->items, sources->count, sizeof(*sources->items),
          overlay_source_order);
  return true;
}
static bool has(char **v, size_t n, const char *s) {
  for (size_t i = 0; i < n; ++i)
    if (!strcmp(v[i], s))
      return true;
  return false;
}
bool mod_push_arena(ModStrChunk **arena, char ***v, size_t *n, size_t *cap, const char *s) {
  if (*n >= *cap) {
    size_t next = *cap ? *cap * 2 : 8;
    char **p = realloc(*v, next * sizeof(*p));
    if (!p) return false;
    *v = p;
    *cap = next;
  }
  char *copy = mod_strdup(arena, s);
  if (!copy) return false;
  (*v)[(*n)++] = copy;
  return true;
}
static void pop_arena(size_t *n) { --*n; }
/* Text copies share the immutable syntax snapshot of their revision. */
static bool share_syntax(DynSource *d, const DynSource *s) {
  if (s->compact) {
    if (!exp_snapshot_retain(s->compact)) return false;
    d->compact = s->compact;
  }
  /* An error-free source already holds the facts (reflection, certificate)
     of this exact snapshot. Budgeted analysis still charges deriving them. */
  if (s->compact && s->compact_validated && !s->context.work && !d->context.work) {
    d->compact_root_start = s->compact_root_start;
    d->compact_root_end = s->compact_root_end;
    d->compact_validated = d->compact_only = true;
    d->compact_reflection = s->compact_reflection;
    return true;
  }
  /* Facts (reflection, certificate) are derived for the adopted revision. */
  return dyn_source_prepare(d);
}
static bool append_source_cap(DynSources *out, size_t *cap, const DynSource *s) {
  if (cap) {
    if (out->count >= *cap) {
      size_t next = *cap ? *cap * 2 : (out->count ? out->count * 2 : 16);
      if (next <= out->count) next = out->count + 1;
      DynSource *p = realloc(out->items, next * sizeof(*p));
      if (!p) return false;
      out->items = p;
      *cap = next;
    }
  } else {
    DynSource *p = realloc(out->items, (out->count + 1) * sizeof(*p));
    if (!p) return false;
    out->items = p;
  }
  DynSource *d = &out->items[out->count];
  memset(d, 0, sizeof(*d));
  d->context = s->context;
  d->path = strdup(s->path);
  d->text = malloc(s->length + 1);
  d->length = s->length;
  if (!d->path || !d->text) {
    free(d->path);
    free(d->text);
    return false;
  }
  memcpy(d->text, s->text, s->length + 1);
  if (!share_syntax(d, s)) {
    dyn_source_free(d);
    return false;
  }
  ++out->count;
  return true;
}
bool mod_append_source(DynSources *out, const DynSource *s) {
  return append_source_cap(out, NULL, s);
}
static bool within(const char *root, const char *path) {
  size_t n = strlen(root);
  if (n == 1 && root[0] == '/') return path[0] == '/';
  return !strncmp(root, path, n) && (path[n] == 0 || path[n] == '/');
}
/* Sets *oom when an allocation fails, as opposed to an unresolved path. */
static char *resolve_checked(Resolver *r, const char *current, const char *path,
                             bool *oom) {
  if (!path || !*path)
    return NULL;
  if (dyn_sdk_path(path))
    return dyn_sdk_resolve(path, oom);
  const char *slash = strchr(path, '/');
  size_t first = slash ? (size_t)(slash - path) : strlen(path);
  for (size_t i = 0; i < r->dependency_count; ++i) {
    if (strlen(r->dependency_names[i]) == first &&
        !memcmp(path, r->dependency_names[i], first)) {
      char stack_cand[4096];
      bool cand_heap = false;
      const char *candidate = slash ? mod_path_join_buf(r->dependency_roots[i], slash + 1, stack_cand, sizeof(stack_cand), &cand_heap)
                                    : r->dependency_roots[i];
      if (!candidate)
        *oom = true;
      char *result = candidate ? realpath(candidate, NULL) : NULL;
      if (cand_heap) free((char *)candidate);
      if (!result || !within(r->dependency_roots[i], result)) {
        free(result);
        return NULL;
      }
      return result;
    }
  }
  if (!strncmp(path, "./", 2) || !strncmp(path, "../", 3)) {
    char stack_cand[4096];
    bool cand_heap = false;
    char *candidate = mod_path_join_buf(current, path, stack_cand, sizeof(stack_cand), &cand_heap);
    if (!candidate) {
      *oom = true;
      return NULL;
    }
    char *result = realpath(candidate, NULL);
    if (cand_heap) free(candidate);
    if (!result || !within(r->root, result)) {
      free(result);
      return NULL;
    }
    return result;
  }
  if (r->entry && strcmp(r->entry, r->root) != 0) {
    char stack_cand[4096];
    bool cand_heap = false;
    char *candidate = mod_path_join_buf(r->entry, path, stack_cand, sizeof(stack_cand), &cand_heap);
    if (!candidate) {
      *oom = true;
      return NULL;
    }
    char *result = realpath(candidate, NULL);
    if (cand_heap) free(candidate);
    if (result && within(r->root, result))
      return result;
    free(result);
  }
  char stack_cand[4096];
  bool cand_heap = false;
  char *candidate = mod_path_join_buf(r->root, path, stack_cand, sizeof(stack_cand), &cand_heap);
  if (!candidate) {
    *oom = true;
    return NULL;
  }
  char *result = realpath(candidate, NULL);
  if (cand_heap) free(candidate);
  if (!result || !within(r->root, result)) {
    free(result);
    return NULL;
  }
  return result;
}
char *mod_resolve(Resolver *r, const char *current, const char *path) {
  bool oom = false;
  return resolve_checked(r, current, path, &oom);
}
static int load_manifest(Resolver *r) {
  char stack_path[4096];
  bool path_heap = false;
  char *path = mod_path_join_buf(r->root, "dyn.project", stack_path, sizeof(stack_path), &path_heap);
  if (!path)
    return 2;
  FILE *f = fopen(path, "r");
  if (!f) {
    int result = errno == ENOENT ? 0 : 1;
    if (path_heap) free(path);
    return result;
  }
  char line[4096];
  int result = 0;
  unsigned line_number = 0;
  while (fgets(line, sizeof(line), f)) {
    ++line_number;
    char name[128], relative[3072], extra;
    char *p = line;
    while (isspace((unsigned char)*p))
      ++p;
    if (!*p || *p == '#')
      continue;
    if (sscanf(p, "dependency %127s %3071s %c", name, relative, &extra) != 2) {
      dyn_diagnostic(&r->context, "error", path, line_number, 1, line_number, 1,
                     "dyn.project expects 'dependency NAME PATH'");
      result = 1;
      break;
    }
    if (strchr(name, '/') ||
        has(r->dependency_names, r->dependency_count, name)) {
      char message[256];
      snprintf(message, sizeof(message), "invalid or duplicate dependency '%s'",
               name);
      dyn_diagnostic(&r->context, "error", path, line_number, 1, line_number, 1,
                     message);
      result = 1;
      break;
    }
    char stack_cand[4096];
    bool cand_heap = false;
    char *candidate = mod_path_join_buf(r->root, relative, stack_cand, sizeof(stack_cand), &cand_heap);
    char *root = candidate ? realpath(candidate, NULL) : NULL;
    if (cand_heap) free(candidate);
    if (!root || !dyn_path_is_directory(root)) {
      char message[256];
      snprintf(message, sizeof(message),
               "dependency '%s' path does not resolve", name);
      dyn_diagnostic(&r->context, "error", path, line_number, 1, line_number, 1,
                     message);
      free(root);
      result = 1;
      break;
    }
    char **names = malloc((r->dependency_count + 1) * sizeof(char *));
    char **roots = malloc((r->dependency_count + 1) * sizeof(char *));
    if (!names || !roots) {
      free(names);
      free(roots);
      free(root);
      result = 2;
      break;
    }
    for (size_t i = 0; i < r->dependency_count; ++i) {
      names[i] = r->dependency_names[i];
      roots[i] = r->dependency_roots[i];
    }
    free(r->dependency_names);
    free(r->dependency_roots);
    r->dependency_names = names;
    r->dependency_roots = roots;
    r->dependency_names[r->dependency_count] = strdup(name);
    r->dependency_roots[r->dependency_count] = root;
    if (!r->dependency_names[r->dependency_count]) {
      free(root);
      result = 2;
      break;
    }
    ++r->dependency_count;
  }
  if (ferror(f))
    result = 1;
  fclose(f);
  if (path_heap) free(path);
  uint64_t mh = UINT64_C(1469598103934665603);
  mh = dyn_hash_u64(mh, r->dependency_count);
  for (size_t i = 0; i < r->dependency_count; ++i) {
    mh = dyn_hash_bytes(mh, r->dependency_names[i], strlen(r->dependency_names[i]) + 1);
    mh = dyn_hash_bytes(mh, r->dependency_roots[i], strlen(r->dependency_roots[i]) + 1);
  }
  r->manifest_hash = mh;
  return result;
}
static bool has_workspace_manifest(const char *dir, bool *oom) {
  static const char *const files[] = {"dyn.dcf", "dyn.project"};
  for (size_t i = 0; i < 2; ++i) {
    char stack_path[4096];
    bool path_heap = false;
    char *path = mod_path_join_buf(dir, files[i], stack_path, sizeof(stack_path), &path_heap);
    if (!path) {
      *oom = true;
      return false;
    }
    bool exists = access(path, F_OK) == 0 && !dyn_path_is_directory(path);
    if (path_heap) free(path);
    if (exists) return true;
  }
  return false;
}
static char *find_workspace_root(const char *dir) {
  char *at = strdup(dir);
  if (!at) return NULL;
  for (;;) {
    bool oom = false;
    if (has_workspace_manifest(at, &oom)) return at;
    if (oom) {
      free(at);
      return NULL;
    }
    char *slash = strrchr(at, '/');
#ifdef _WIN32
    char *back = strrchr(at, '\\');
    if (back && (!slash || back > slash)) slash = back;
#endif
    if (!slash || slash == at) break;
    *slash = 0;
  }
  free(at);
  return strdup(dir);
}
struct DynImportResolver {
  Resolver r;
  bool valid;
};
DynImportResolver *dyn_module_resolver_open(const DynContext *context, const char *project_root) {
  DynImportResolver *ir = calloc(1, sizeof(*ir));
  if (!ir) return NULL;
  char *entry = realpath(project_root, NULL);
  if (!entry) return ir;
  char *root = find_workspace_root(entry);
  if (!root) {
    free(entry);
    free(ir);
    return NULL;
  }
  ir->r.root = root;
  ir->r.entry = entry;
  if (context) ir->r.context = *context;
  ir->valid = load_manifest(&ir->r) == 0;
  return ir;
}
char *dyn_module_resolver_resolve(DynImportResolver *ir, const char *current, const char *path) {
  if (!ir || !ir->valid) return NULL;
  return mod_resolve(&ir->r, current, path);
}
void dyn_module_resolver_close(DynImportResolver *ir) {
  if (!ir) return;
  for (size_t i = 0; i < ir->r.dependency_count; ++i) {
    free(ir->r.dependency_names[i]);
    free(ir->r.dependency_roots[i]);
  }
  free(ir->r.dependency_names);
  free(ir->r.dependency_roots);
  free(ir->r.root);
  free(ir->r.entry);
  free(ir);
}
char *dyn_module_resolve_import(const DynContext *context,
                                const char *project_root, const char *current,
                                const char *path) {
  char *entry = realpath(project_root, NULL);
  if (!entry)
    return NULL;
  char *root = find_workspace_root(entry);
  if (!root) {
    free(entry);
    return NULL;
  }
  Resolver r = {.root = root, .entry = entry};
  if (context)
    r.context = *context;
  char *result = load_manifest(&r) ? NULL : mod_resolve(&r, current, path);
  for (size_t i = 0; i < r.dependency_count; ++i) {
    free(r.dependency_names[i]);
    free(r.dependency_roots[i]);
  }
  free(r.dependency_names);
  free(r.dependency_roots);
  free(root);
  free(entry);
  return result;
}
static uint64_t interface_hash(const char *s) {
  uint64_t h = UINT64_C(1469598103934665603);
  for (; *s; ++s)
    h = (h ^ (unsigned char)*s) * UINT64_C(1099511628211);
  return h;
}
ModuleInterface *mod_find_interface(Resolver *r, const char *directory) {
  if (!r->interface_bucket_count)
    return NULL;
  size_t mask = r->interface_bucket_count - 1;
  for (size_t at = (size_t)interface_hash(directory) & mask;;
       at = (at + 1) & mask) {
    size_t i = r->interface_buckets[at];
    if (i == SIZE_MAX)
      return NULL;
    if (!strcmp(r->interfaces[i].directory, directory))
      return &r->interfaces[i];
  }
}
bool mod_index_interfaces(Resolver *r) {
  size_t count = 16;
  while (count < r->interface_count * 2)
    count *= 2;
  /* Insert the newest interface; rehash everything only when growing. */
  size_t first = r->interface_count - 1;
  if (count != r->interface_bucket_count) {
    size_t *buckets = malloc(count * sizeof(*buckets));
    if (!buckets)
      return false;
    free(r->interface_buckets);
    r->interface_buckets = buckets;
    r->interface_bucket_count = count;
    memset(buckets, 0xff, count * sizeof(*buckets));
    first = 0;
  }
  for (size_t i = first; i < r->interface_count; ++i)
    for (size_t at = (size_t)interface_hash(r->interfaces[i].directory) & (count - 1);;
         at = (at + 1) & (count - 1))
      if (r->interface_buckets[at] == SIZE_MAX) {
        r->interface_buckets[at] = i;
        break;
      }
  return true;
}
static int interface_decl_order(const void *left, const void *right) {
  const InterfaceDecl *a = left, *b = right;
  int name = strcmp(a->name, b->name);
  return name ? name : (a->order > b->order) - (a->order < b->order);
}
void mod_free_interface(ModuleInterface *value) {
  free(value->directory);
  free(value->name_pool);
  free(value->decls);
  free(value->decl_buckets);
  memset(value, 0, sizeof(*value));
}
static uint64_t interface_hash_len(const char *s, size_t len) {
  uint64_t h = UINT64_C(1469598103934665603);
  for (size_t i = 0; i < len; ++i)
    h = (h ^ (unsigned char)s[i]) * UINT64_C(1099511628211);
  return h;
}
bool mod_interface_index_decls(ModuleInterface *value) {
  uint64_t ih = UINT64_C(1469598103934665603);
  ih = dyn_hash_u64(ih, value->decl_count);
  for (size_t i = 0; i < value->decl_count; ++i) {
    ih = dyn_hash_u64(ih, value->decls[i].name_len);
    ih = dyn_hash_bytes(ih, value->decls[i].name, value->decls[i].name_len);
    ih = dyn_hash_u64(ih, value->decls[i].is_public ? 1u : 0u);
  }
  value->iface_hash = ih ? ih : 1;
  if (!value->decl_count) return true;
  size_t bcap = 16;
  while (bcap < value->decl_count * 2) bcap *= 2;
  value->decl_buckets = malloc(bcap * sizeof(*value->decl_buckets));
  if (!value->decl_buckets) return false;
  memset(value->decl_buckets, 0, bcap * sizeof(*value->decl_buckets));
  value->decl_bucket_mask = bcap - 1;
  for (size_t i = 0; i < value->decl_count; ++i) {
    if (i > 0 && value->decls[i].name_len == value->decls[i - 1].name_len &&
        !memcmp(value->decls[i].name, value->decls[i - 1].name, value->decls[i].name_len))
      continue;
    size_t at = (size_t)interface_hash_len(value->decls[i].name, value->decls[i].name_len) & value->decl_bucket_mask;
    while (value->decl_buckets[at]) at = (at + 1) & value->decl_bucket_mask;
    value->decl_buckets[at] = (uint32_t)(i + 1);
  }
  return true;
}
int mod_extract_interface(Resolver *r, const char *directory,
                             const DynSources *sources) {
  if (mod_find_interface(r, directory))
    return 0;
  ModuleInterface value = {.directory = strdup(directory)};
  if (!value.directory)
    return 2;
  size_t total_decls = 0, total_bytes = 1;
  for (size_t si = 0; si < sources->count; ++si) {
    const DynSource *s = &sources->items[si];
    if (!dyn_work_step(&s->context, 1)) { mod_free_interface(&value); return 2; }
    if (dyn_source_target_enabled(s) == 0)
      continue;
    const ExpSnapshotTree *compact = dyn_compact_tree(s);
    if (!compact) { mod_free_interface(&value); return 2; }
    for (uint32_t wrapper = compact->nodes[compact->root].first;
         wrapper != UINT32_MAX; wrapper = compact->nodes[wrapper].next) {
      if (!dyn_work_step(&s->context, 1)) { mod_free_interface(&value); return 2; }
      uint32_t name = dyn_compact_name(compact, wrapper);
      if (name == UINT32_MAX) continue;
      const ExpNode *n = &compact->nodes[name];
      ++total_decls;
      total_bytes += (size_t)(n->end - n->start) + 1;
    }
  }
  if (total_decls) {
    value.decls = malloc(total_decls * sizeof(*value.decls));
    value.name_pool = malloc(total_bytes);
    if (!value.decls || !value.name_pool) {
      mod_free_interface(&value);
      return 2;
    }
    value.decl_capacity = total_decls;
    char *cursor = value.name_pool;
    for (size_t si = 0; si < sources->count; ++si) {
      const DynSource *s = &sources->items[si];
      if (dyn_source_target_enabled(s) == 0)
        continue;
      const ExpSnapshotTree *compact = dyn_compact_tree(s);
      for (uint32_t wrapper = compact->nodes[compact->root].first;
           wrapper != UINT32_MAX; wrapper = compact->nodes[wrapper].next) {
        uint32_t name = dyn_compact_name(compact, wrapper);
        if (name == UINT32_MAX) continue;
        const ExpNode *n = &compact->nodes[name];
        size_t len = (size_t)(n->end - n->start);
        memcpy(cursor, s->text + n->start, len);
        cursor[len] = 0;
        value.decls[value.decl_count] = (InterfaceDecl){.name = cursor,
          .name_len = len,
          .is_public = (compact->nodes[wrapper].flags & EXP_PUBLIC) != 0,
          .order = value.decl_count};
        cursor += len + 1;
        ++value.decl_count;
      }
    }
  }
  if (r->interface_count == r->interface_capacity) {
    size_t cap = r->interface_capacity ? r->interface_capacity * 2 : 16;
    ModuleInterface *next = realloc(r->interfaces, cap * sizeof(*next));
    if (!next) {
      mod_free_interface(&value);
      return 2;
    }
    r->interfaces = next;
    r->interface_capacity = cap;
  }
  if (value.decl_count > 1)
    qsort(value.decls, value.decl_count, sizeof(*value.decls),
          interface_decl_order);
  if (!mod_interface_index_decls(&value)) {
    mod_free_interface(&value);
    return 2;
  }
  r->interfaces[r->interface_count++] = value;
  if (!mod_index_interfaces(r)) {
    mod_free_interface(&r->interfaces[--r->interface_count]);
    return 2;
  }
  return 0;
}
static bool decl_named_iface(const ModuleInterface *interface, const char *name, size_t len,
                             bool *is_public) {
  if (!interface || !interface->decl_buckets)
    return false;
  size_t mask = interface->decl_bucket_mask;
  for (size_t at = (size_t)interface_hash_len(name, len) & mask;
       interface->decl_buckets[at]; at = (at + 1) & mask) {
    const InterfaceDecl *d = &interface->decls[interface->decl_buckets[at] - 1];
    if (d->name_len == len && !memcmp(d->name, name, len)) {
      *is_public = d->is_public;
      return true;
    }
  }
  return false;
}
static bool decl_named(Resolver *r, const char *directory, const char *name,
                       bool *is_public) {
  return decl_named_iface(mod_find_interface(r, directory), name, strlen(name), is_public);
}
/* Edit distance between two names, giving up past limit. */
static size_t member_distance(const char *a, const char *b, size_t limit) {
  size_t n = strlen(a), m = strlen(b);
  if (n > 63 || m > 63 || (n > m ? n - m : m - n) > limit) return limit + 1;
  size_t row[64];
  for (size_t j = 0; j <= m; ++j) row[j] = j;
  for (size_t i = 1; i <= n; ++i) {
    size_t diagonal = row[0], smallest = row[0] = i;
    for (size_t j = 1; j <= m; ++j) {
      size_t above = row[j];
      size_t best = diagonal + (a[i - 1] != b[j - 1]);
      if (above + 1 < best) best = above + 1;
      if (row[j - 1] + 1 < best) best = row[j - 1] + 1;
      row[j] = best;
      diagonal = above;
      if (best < smallest) smallest = best;
    }
    if (smallest > limit) return limit + 1;
  }
  return row[m];
}
/* The module's public name closest to member, within about a third of its
   length, or NULL. */
static const char *closest_member(Resolver *r, const char *directory, const char *member) {
  ModuleInterface *interface = mod_find_interface(r, directory);
  if (!interface) return NULL;
  size_t limit = strlen(member) / 3;
  if (limit < 2) limit = 2;
  const char *best = NULL;
  size_t best_distance = limit + 1;
  for (size_t i = 0; i < interface->decl_count; ++i) {
    if (!interface->decls[i].is_public) continue;
    size_t distance = member_distance(member, interface->decls[i].name, limit);
    if (distance < best_distance) {
      best_distance = distance;
      best = interface->decls[i].name;
    }
  }
  return best;
}
/* Up to four public members that look related when none is a close
   spelling: one name starts with the other (list for list_dir), or they
   share a word of three letters or more (stdin for read_stdin). */
static size_t related_members(Resolver *r, const char *directory, const char *member, const char **out) {
  ModuleInterface *interface = mod_find_interface(r, directory);
  if (!interface) return 0;
  size_t count = 0, wanted = strlen(member);
  for (int pass = 0; pass < 2 && count < 4; ++pass)
    for (size_t i = 0; i < interface->decl_count && count < 4; ++i) {
      if (!interface->decls[i].is_public) continue;
      const char *name = interface->decls[i].name;
      size_t length = strlen(name);
      bool related = false;
      if (pass == 0) {
        size_t shorter = length < wanted ? length : wanted;
        related = shorter >= 3 && !strncmp(name, member, shorter);
      } else {
        for (const char *word = member; *word && !related;) {
          const char *end = strchr(word, '_');
          size_t size = end ? (size_t)(end - word) : strlen(word);
          for (size_t at = 0; size >= 3 && at + size <= length && !related; ++at)
            related = !strncmp(name + at, word, size) && (at == 0 || name[at - 1] == '_') &&
                      (name[at + size] == 0 || name[at + size] == '_');
          word = end ? end + 1 : word + size;
        }
      }
      bool seen = false;
      for (size_t k = 0; k < count; ++k) seen = seen || out[k] == name;
      if (related && !seen) out[count++] = name;
    }
  return count;
}
size_t mod_alias_index(char **aliases, size_t count, const char *name) {
  for (size_t i = 0; i < count; ++i)
    if (!strcmp(aliases[i], name))
      return i;
  return count;
}
static bool imported_decl(Resolver *r, char **targets, size_t count,
                          const char *name) {
  for (size_t i = 0; i < count; ++i) {
    bool pub = false;
    if (decl_named(r, targets[i], name, &pub))
      return true;
  }
  return false;
}
#include "removed_api.h"
#include "removed_modules.h"
/* The import target bound to a removed_modules path: the alias stays bound
   so its members can name their replacements, but nothing is loaded. Real
   targets are absolute paths, so none starts this way. */
#define GONE_TARGET "?gone:"
static const char *gone_target_path(const char *target) {
  return strncmp(target, GONE_TARGET, sizeof(GONE_TARGET) - 1) ? NULL : target + sizeof(GONE_TARGET) - 1;
}
/* Test hook: DYN_TEST_MOVES adds rows to removed_modules and moved_apis,
   one per line, fields split by '|', so tests/moved-modules.py can run
   moves no shipped table has yet:

     module|OLD|NEW|HINT                                    NEW empty: removed
     member|MODULE|MEMBER|TO_MODULE|TO_MEMBER|SAME|HINT     SAME: 1 or 0

   Reads the row at at into storage and splits it into fields when it is a
   want-field row of kind; otherwise fields[0] is NULL. Returns the next row. */
static const char *test_moves_next(const char *at, const char *kind, size_t want, char *storage, size_t capacity,
                                   char **fields) {
  const char *end = strchr(at, '\n');
  size_t length = end ? (size_t)(end - at) : strlen(at);
  fields[0] = NULL;
  if (length < capacity) {
    memcpy(storage, at, length);
    storage[length] = 0;
    size_t count = 0;
    for (char *field = storage; field && count < want;) {
      fields[count++] = field;
      char *bar = strchr(field, '|');
      if (bar) *bar = 0;
      field = bar ? bar + 1 : NULL;
    }
    if (count != want || strcmp(fields[0], kind)) fields[0] = NULL;
  }
  return end ? end + 1 : at + length;
}
/* The removed_modules row for an import path, or false. Fields may point
   into storage. */
static bool removed_module(const char *path, RemovedModule *out, char *storage, size_t capacity) {
  for (size_t i = 0; i < sizeof(removed_modules) / sizeof(removed_modules[0]); ++i)
    if (!strcmp(removed_modules[i].path, path)) {
      *out = removed_modules[i];
      return true;
    }
  char *fields[4];
  for (const char *at = getenv("DYN_TEST_MOVES"); at && *at;) {
    at = test_moves_next(at, "module", 4, storage, capacity, fields);
    if (fields[0] && !strcmp(fields[1], path)) {
      *out = (RemovedModule){fields[1], fields[2][0] ? fields[2] : NULL, fields[3][0] ? fields[3] : NULL};
      return true;
    }
  }
  return false;
}
/* Whether directory holds a .dyn file of its own. A removed module whose
   directory stays for its submodules (std/os keeps std/os/linux) has none,
   and its removed_modules row applies as if the directory were gone. */
static bool directory_has_sources(const char *directory) {
  DIR *d = opendir(directory);
  if (!d) return false;
  bool found = false;
  for (struct dirent *entry; !found && (entry = readdir(d));) {
    size_t length = strlen(entry->d_name);
    found = length > 4 && !strcmp(entry->d_name + length - 4, ".dyn");
  }
  closedir(d);
  return found;
}
/* Whether target, the directory the import path resolved to, is a module
   there: a directory, and for a removed_modules path one with sources. */
bool mod_directory_present(const char *path, const char *target) {
  if (!dyn_path_is_directory(target)) return false;
  char storage[2048];
  RemovedModule gone;
  return !removed_module(path, &gone, storage, sizeof(storage)) || directory_has_sources(target);
}
bool dyn_module_gone(const char *path, char *message, size_t capacity) {
  char storage[2048];
  RemovedModule gone;
  if (!path || !removed_module(path, &gone, storage, sizeof(storage))) return false;
  const char *hint = gone.hint ? gone.hint : "";
  if (gone.moved)
    snprintf(message, capacity, "moved to '%s'%s%s", gone.moved, hint[0] ? "; " : "", hint);
  else
    snprintf(message, capacity, "was removed: %s", hint[0] ? hint : "nothing replaces it");
  return true;
}
/* Whether directory is the SDK module path (heap/mem, vendor/sqlite). The
   directory ends with that path in a checkout and in an installed SDK, and
   the module also resolves the way `use` resolves it. */
static bool api_module_is(const char *directory, const char *path) {
  size_t length = strlen(directory), module = strlen(path);
  if (length >= module && !strcmp(directory + length - module, path) &&
      (length == module || directory[length - module - 1] == '/' || directory[length - module - 1] == '\\'))
    return true;
  char *resolved = dyn_module_resolve_sdk(path);
  bool same = resolved && !strcmp(resolved, directory);
  free(resolved);
  return same;
}
/* Whether the import target directory is module, which may be a removed
   module's path. */
static bool api_module_matches(const char *directory, const char *module) {
  const char *gone = gone_target_path(directory);
  return gone ? !strcmp(gone, module) : api_module_is(directory, module);
}
/* The entry for member of the module in directory in table, or NULL. */
static const RemovedApi *api_entry(const RemovedApi *table, size_t count, const char *directory, const char *member) {
  for (size_t i = 0; i < count; ++i) {
    const RemovedApi *api = &table[i];
    if (!strcmp(api->member, member) && api_module_matches(directory, api->module)) return api;
  }
  return NULL;
}
/* The moved_apis row for member of the module in directory, or false.
   Fields may point into storage. */
static bool moved_member(const char *directory, const char *member, MovedApi *out, char *storage, size_t capacity) {
  for (size_t i = 0; i < sizeof(moved_apis) / sizeof(moved_apis[0]); ++i)
    if (!strcmp(moved_apis[i].member, member) && api_module_matches(directory, moved_apis[i].module)) {
      *out = moved_apis[i];
      return true;
    }
  char *fields[7];
  for (const char *at = getenv("DYN_TEST_MOVES"); at && *at;) {
    at = test_moves_next(at, "member", 7, storage, capacity, fields);
    if (fields[0] && !strcmp(fields[2], member) && api_module_matches(directory, fields[1])) {
      *out = (MovedApi){fields[1], fields[2], fields[3], fields[4], !strcmp(fields[5], "1"),
                        fields[6][0] ? fields[6] : NULL};
      return true;
    }
  }
  return false;
}
/* Where a new `use` line goes in s: on the line after its last `use`, or
   at the start of the file when it has none. */
static size_t use_insert_offset(const DynSource *s) {
  const ExpSnapshotTree *tree = dyn_compact_tree(s);
  if (!tree || tree->root == UINT32_MAX) return 0;
  size_t at = 0;
  for (uint32_t d = tree->nodes[tree->root].first; d != UINT32_MAX; d = tree->nodes[d].next) {
    uint32_t use = tree->nodes[d].kind == SRC_DECLARATION ? tree->nodes[d].first : UINT32_MAX;
    if (use != UINT32_MAX && tree->nodes[use].kind == SRC_USE) at = tree->nodes[use].end;
  }
  if (!at) {
    /* No use yet: after leading file directives (#target, #raw, #no_race_check). */
    size_t pos = 0;
    while (pos < s->length) {
      size_t trim = pos;
      while (trim < s->length && (s->text[trim] == ' ' || s->text[trim] == '\t' || s->text[trim] == '\r')) ++trim;
      if ((trim + 7 <= s->length && !memcmp(s->text + trim, "#target", 7)) ||
          (trim + 4 <= s->length && !memcmp(s->text + trim, "#raw", 4)) ||
          (trim + 14 <= s->length && !memcmp(s->text + trim, "#no_race_check", 14))) {
        while (pos < s->length && s->text[pos] != '\n') ++pos;
        if (pos < s->length) ++pos;
        at = pos;
        continue;
      }
      break;
    }
    return at;
  }
  while (at < s->length && s->text[at] != '\n') ++at;
  return at < s->length ? at + 1 : at;
}
/* The name s imports the module in directory target under, or NULL. */
static char *file_alias_for(Resolver *r, const char *directory, const DynSource *s, const char *target) {
  DynImports imports;
  DynImportView item;
  char *found = NULL;
  if (!dyn_imports_open(&imports, s)) return NULL;
  while (!found && dyn_imports_next(&imports, &item)) {
    char *path = dyn_import_copy(item.path, item.path_length);
    char *resolved = path ? mod_resolve(r, directory, path) : NULL;
    if (resolved && !strcmp(resolved, target))
      found = item.alias_node ? dyn_import_copy(item.alias, item.alias_length) : dyn_path_basename(path);
    free(path);
    free(resolved);
  }
  dyn_imports_close(&imports);
  return found;
}
static bool local_named(const DynScopeIndex *locals, const char *name) {
  size_t length = strlen(name);
  for (size_t i = 0; locals && i < locals->count; ++i)
    if (locals->items[i].length == length && !memcmp(locals->items[i].name, name, length)) return true;
  return false;
}
/* The files of the module whose references validate_source_refs checks. A
   `use` in one file binds its name in every file, and a local anywhere in
   the module cannot take a module's name, so a name an added `use` would
   bind must be free in all of them. */
static DYN_THREAD_LOCAL const DynSource *module_files;
static DYN_THREAD_LOCAL size_t module_file_count;
/* Whether a local or parameter of a file of the module other than s, whose
   locals the caller has, takes name. Only a fix that adds a `use` asks, so
   the other files' scopes are built here rather than kept. A file whose
   scope cannot be built counts as taking it. */
static bool module_local_named(const DynSource *s, const char *name) {
  for (size_t i = 0; i < module_file_count; ++i) {
    const DynSource *file = &module_files[i];
    if (file->text == s->text) continue;
    DynScopeIndex locals;
    if (!dyn_scope_build(&locals, file)) return true;
    bool named = local_named(&locals, name);
    dyn_scope_free(&locals);
    if (named) return true;
  }
  return false;
}
/* The name s calls the module to_module by at start: the file's alias for
   it, or its basename when the file does not import it (then *use_needed),
   in out. True when that name means something else here, or, for a name
   the added `use` would bind, anywhere in the module; *found says whether
   to_module resolves. */
static bool module_name_taken(Resolver *r, uint32_t start, const DynSource *s, const char *directory, char **aliases,
                              char **targets, size_t count, const DynScopeIndex *locals, const char *to_module,
                              char *out, size_t capacity, bool *use_needed, bool *found) {
  char *base = dyn_path_basename(to_module);
  char *target = mod_resolve(r, directory, to_module);
  if (target && !dyn_path_is_directory(target)) { free(target); target = NULL; }
  char *alias = target ? file_alias_for(r, directory, s, target) : NULL;
  snprintf(out, capacity, "%s", alias ? alias : base ? base : to_module);
  bool taken;
  if (alias)
    taken = dyn_scope_local_at(locals, start, alias);
  else {
    bool pub = false;
    size_t bound = base ? mod_alias_index(aliases, count, base) : count;
    taken = !base || (bound < count && (!target || strcmp(targets[bound], target))) ||
            decl_named(r, directory, base, &pub) || local_named(locals, base) || module_local_named(s, base);
  }
  *use_needed = !alias;
  *found = target != NULL;
  free(base);
  free(target);
  free(alias);
  return taken;
}
/* Adds `use "module"` to the pending fix, after s's last `use`. */
static void fix_add_use(const DynSource *s, const char *module) {
  char use[300];
  size_t at = use_insert_offset(s);
  bool open = at && at == s->length && s->text[at - 1] != '\n';
  snprintf(use, sizeof(use), "%suse \"%s\"%s", open ? "\n" : "", module, open ? "" : "\n");
  dyn_diagnostic_fix_also(s, at, at, use);
}
/* The message for a use of qualifier.member, which api moved to another
   module, and when the move keeps the arguments, the fix: the reference
   rewritten to the new module's name for it, plus the `use` line when this
   file does not import the new module yet. No fix when that name means
   something else here. */
static void moved_member_report(Resolver *r, uint32_t start, uint32_t end, const DynSource *s, const char *directory,
                                char **aliases, char **targets, size_t count, const DynScopeIndex *locals,
                                const char *qualifier, const char *member, const MovedApi *api, char *message,
                                size_t capacity) {
  char name[256];
  bool use_needed = false, found = false;
  bool taken = module_name_taken(r, start, s, directory, aliases, targets, count, locals, api->to_module, name,
                                 sizeof(name), &use_needed, &found);
  const char *hint = api->hint ? api->hint : "";
  size_t bound = mod_alias_index(aliases, count, name);
  const char *gone = bound < count ? gone_target_path(targets[bound]) : NULL;
  if (!api->same_arguments)
    snprintf(message, capacity, "'%s.%s' moved to %s as %s.%s%s%s", qualifier, member, api->to_module, name,
             api->to_member, hint[0] ? ": " : "", hint);
  else if (taken && gone && !strcmp(name, qualifier))
    /* The removed module's own `use` holds the name: report_gone_module
       swaps it for to_module once nothing else needs it. */
    snprintf(message, capacity, "'%s.%s' moved to %s: write %s.%s, importing %s in place of %s%s%s", qualifier,
             member, api->to_module, name, api->to_member, api->to_module, gone, hint[0] ? "; " : "", hint);
  else if (taken)
    snprintf(message, capacity, "'%s.%s' moved to %s: write %s.%s, importing %s under a name that is free here%s%s",
             qualifier, member, api->to_module, name, api->to_member, api->to_module, hint[0] ? "; " : "", hint);
  else
    snprintf(message, capacity, "'%s.%s' moved to %s: write %s.%s%s%s", qualifier, member, api->to_module, name,
             api->to_member, hint[0] ? "; " : "", hint);
  size_t qualifier_length = strlen(qualifier), member_length = strlen(member);
  /* A struct literal's span runs on past the name: fix only qualifier.member. */
  if (end <= s->length && start + qualifier_length + 1 + member_length <= end &&
      !memcmp(s->text + start, qualifier, qualifier_length) && s->text[start + qualifier_length] == '.' &&
      !memcmp(s->text + start + qualifier_length + 1, member, member_length))
    end = start + (uint32_t)(qualifier_length + 1 + member_length);
  bool span = end <= s->length && end - start > qualifier_length + member_length &&
              !memcmp(s->text + start, qualifier, qualifier_length) &&
              !memcmp(s->text + end - member_length, member, member_length);
  if (api->same_arguments && found && !taken && span) {
    /* qualifier.member: a short name, well inside what dyn_diagnostic_fix keeps. */
    char replacement[512];
    snprintf(replacement, sizeof(replacement), "%s.%s", name, api->to_member);
    dyn_diagnostic_fix(s, start, start, end, replacement, true);
    if (use_needed) fix_add_use(s, api->to_module);
  }
}
/* Offers name in place of the member that ends the reference start..end. */
static const RemovedApi *removed_member(const char *directory, const char *member) {
  return api_entry(removed_apis, sizeof(removed_apis) / sizeof(removed_apis[0]), directory, member);
}
static const RemovedApi *foreign_member(const char *directory, const char *member) {
  return api_entry(foreign_names, sizeof(foreign_names) / sizeof(foreign_names[0]), directory, member);
}
/* The reference validate_member_at checks, when it is a callee: the tree
   and the EXP_FIELD node, so a pattern_apis row can rewrite the call. */
static DYN_THREAD_LOCAL const ExpSnapshotTree *pattern_tree;
static DYN_THREAD_LOCAL uint32_t pattern_field = UINT32_MAX;
/* The pattern_apis row for member of the module in directory, or false.
   Test rows: pattern|MODULE|MEMBER|ARGUMENTS|PATTERN|HINT|TO_MODULE (the
   last may be empty). Fields may point into storage. */
static bool pattern_member(const char *directory, const char *member, PatternApi *out, char *storage,
                           size_t capacity) {
  for (size_t i = 0; i < sizeof(pattern_apis) / sizeof(pattern_apis[0]); ++i) {
    const PatternApi *api = &pattern_apis[i];
    if (api->module && !strcmp(api->member, member) && api_module_matches(directory, api->module)) {
      *out = *api;
      return true;
    }
  }
  char *fields[7];
  for (const char *at = getenv("DYN_TEST_MOVES"); at && *at;) {
    at = test_moves_next(at, "pattern", 7, storage, capacity, fields);
    if (fields[0] && !strcmp(fields[2], member) && api_module_matches(directory, fields[1])) {
      *out = (PatternApi){fields[1], fields[2], (unsigned)strtoul(fields[3], NULL, 10), fields[4],
                          fields[5][0] ? fields[5] : NULL, fields[6][0] ? fields[6] : NULL};
      return true;
    }
  }
  return false;
}
/* Appends bytes to out at *used; false when they do not fit. */
static bool pattern_append(char *out, size_t capacity, size_t *used, const char *bytes, size_t length) {
  if (*used + length >= capacity) return false;
  memcpy(out + *used, bytes, length);
  *used += length;
  out[*used] = 0;
  return true;
}
/* The fix for a call of a pattern_apis member: the whole call replaced by
   the expanded template. Nothing when the reference is not the callee of a
   call with the arguments the template takes. */
static void pattern_fix(Resolver *r, const DynSource *s, const char *directory, char **aliases, char **targets,
                        size_t alias_count, const DynScopeIndex *locals, uint32_t at, const PatternApi *api) {
  const ExpSnapshotTree *tree = pattern_tree;
  if (!tree || pattern_field == UINT32_MAX || !api->pattern) return;
  char module_name[256];
  bool use_needed = false, found = false;
  if (api->to_module &&
      (module_name_taken(r, at, s, directory, aliases, targets, alias_count, locals, api->to_module, module_name,
                         sizeof(module_name), &use_needed, &found) ||
       !found))
    return;
  const ExpNode *nodes = tree->nodes;
  uint32_t callee = pattern_field, type_argument = UINT32_MAX, parent = nodes[callee].parent;
  if (parent != UINT32_MAX && nodes[parent].kind == EXP_GENERIC_TYPE && nodes[parent].first == callee) {
    type_argument = nodes[callee].next;
    if (type_argument == UINT32_MAX || nodes[type_argument].next != UINT32_MAX) return;
    callee = parent;
    parent = nodes[parent].parent;
  }
  if (parent == UINT32_MAX || nodes[parent].kind != EXP_CALL || nodes[parent].first != callee) return;
  uint32_t arguments[9];
  unsigned count = 0;
  for (uint32_t argument = nodes[callee].next; argument != UINT32_MAX; argument = nodes[argument].next) {
    if (count == 9) return;
    arguments[count++] = argument;
  }
  if (count != api->arguments) return;
  char out[4096];
  size_t used = 0;
  out[0] = 0;
  for (const char *c = api->pattern; *c; ++c) {
    bool strip = c[0] == '$' && c[1] == '&' && c[2] >= '1' && c[2] <= '9';
    bool group = c[0] == '$' && c[1] == '(' && c[2] >= '1' && c[2] <= '9' && c[3] == ')';
    uint32_t node = UINT32_MAX;
    if (c[0] == '$' && c[1] == 'M') {
      if (!api->to_module || !pattern_append(out, sizeof(out), &used, module_name, strlen(module_name))) return;
      ++c;
      continue;
    }
    if (c[0] == '$' && c[1] == 'Q') {
      node = nodes[pattern_field].first;
      if (node == UINT32_MAX) return;
    } else if (c[0] == '$' && c[1] == 'C') {
      node = callee;
    } else if (c[0] == '$' && c[1] == 'T') {
      if (type_argument == UINT32_MAX) return;
      node = type_argument;
    } else if (c[0] == '$' && (strip || group || (c[1] >= '1' && c[1] <= '9'))) {
      unsigned index = (unsigned)(c[strip || group ? 2 : 1] - '1');
      if (index >= count) return;
      node = arguments[index];
    }
    if (node == UINT32_MAX) {
      if (!pattern_append(out, sizeof(out), &used, c, 1)) return;
      continue;
    }
    const char *text = s->text + nodes[node].start;
    size_t length = nodes[node].end - nodes[node].start;
    if (strip) {
      if (!length || text[0] != '&') return;
      ++text;
      --length;
    }
    /* $(1): an operand of an operator in the template keeps its meaning. */
    bool wrap = group && (nodes[node].kind == EXP_BINARY || nodes[node].kind == EXP_TRY || nodes[node].kind == EXP_CATCH);
    if ((wrap && !pattern_append(out, sizeof(out), &used, "(", 1)) ||
        !pattern_append(out, sizeof(out), &used, text, length) ||
        (wrap && !pattern_append(out, sizeof(out), &used, ")", 1)))
      return;
    c += group ? 3 : strip ? 2 : 1;
  }
  dyn_diagnostic_fix(s, at, nodes[parent].start, nodes[parent].end, out, true);
  if (api->to_module && use_needed) fix_add_use(s, api->to_module);
}
/* The argument count of the call whose callee is the reference being
   validated, or UINT32_MAX when it is not a callee. */
static uint32_t pattern_call_arguments(void) {
  const ExpSnapshotTree *tree = pattern_tree;
  if (!tree || pattern_field == UINT32_MAX) return UINT32_MAX;
  const ExpNode *nodes = tree->nodes;
  uint32_t callee = pattern_field, parent = nodes[callee].parent;
  if (parent != UINT32_MAX && nodes[parent].kind == EXP_GENERIC_TYPE && nodes[parent].first == callee) {
    callee = parent;
    parent = nodes[parent].parent;
  }
  if (parent == UINT32_MAX || nodes[parent].kind != EXP_CALL || nodes[parent].first != callee) return UINT32_MAX;
  uint32_t count = 0;
  for (uint32_t argument = nodes[callee].next; argument != UINT32_MAX; argument = nodes[argument].next) ++count;
  return count;
}
/* For a reordered_apis row: whether the call being validated has the old shape,
   its last argument taking an address or its second a number, arithmetic
   or a slice. A struct literal last is the new shape's options. */
static bool pattern_old_shape(const DynSource *s) {
  const ExpSnapshotTree *tree = pattern_tree;
  if (!tree || pattern_field == UINT32_MAX) return false;
  const ExpNode *nodes = tree->nodes;
  uint32_t callee = pattern_field, parent = nodes[callee].parent;
  if (parent != UINT32_MAX && nodes[parent].kind == EXP_GENERIC_TYPE && nodes[parent].first == callee) callee = parent;
  uint32_t second = UINT32_MAX, last = UINT32_MAX;
  unsigned count = 0;
  for (uint32_t argument = nodes[callee].next; argument != UINT32_MAX; argument = nodes[argument].next) {
    if (++count == 2) second = argument;
    last = argument;
  }
  if (second == UINT32_MAX || nodes[last].kind == EXP_STRUCT) return false;
  if (nodes[last].kind == EXP_PREFIX && nodes[last].start < nodes[last].end && s->text[nodes[last].start] == '&')
    return true;
  unsigned kind = nodes[second].kind;
  return kind == EXP_NUMBER || kind == EXP_BINARY || kind == EXP_SLICE;
}
/* A call of a reshaped_apis member with its old argument count, or of a
   reordered_apis member in its old shape: reports the hint with the rewrite
   as its fix, and returns 1. 0 for anything else. The SDK module path ends
   the directory, so no row costs a resolve. */
static bool target_has_reshaped(const char *target) {
  size_t length = strlen(target);
  size_t reshaped = sizeof(reshaped_apis) / sizeof(reshaped_apis[0]);
  size_t rows = reshaped + sizeof(reordered_apis) / sizeof(reordered_apis[0]);
  for (size_t i = 0; i < rows; ++i) {
    const PatternApi *api = i < reshaped ? &reshaped_apis[i] : &reordered_apis[i - reshaped];
    size_t module = strlen(api->module);
    if (length >= module && !memcmp(target + length - module, api->module, module) &&
        (length == module || target[length - module - 1] == '/' || target[length - module - 1] == '\\'))
      return true;
  }
  return false;
}
static int reshaped_call(Resolver *r, const DynSource *s, uint32_t start, uint32_t end, const char *directory,
                         char **aliases, char **targets, size_t count, const DynScopeIndex *locals,
                         const char *qualifier, const char *member, size_t found) {
  size_t reshaped = sizeof(reshaped_apis) / sizeof(reshaped_apis[0]);
  size_t rows = reshaped + sizeof(reordered_apis) / sizeof(reordered_apis[0]);
  for (size_t i = 0; i < rows; ++i) {
    const PatternApi *api = i < reshaped ? &reshaped_apis[i] : &reordered_apis[i - reshaped];
    size_t length = strlen(targets[found]), module = strlen(api->module);
    if (strcmp(api->member, member) || length < module || strcmp(targets[found] + length - module, api->module) ||
        (length > module && targets[found][length - module - 1] != '/' && targets[found][length - module - 1] != '\\'))
      continue;
    if (pattern_call_arguments() != api->arguments || (i >= reshaped && !pattern_old_shape(s))) return 0;
    char message[1024];
    snprintf(message, sizeof(message), "'%s.%s' takes different arguments now: %s", qualifier, member,
             api->hint);
    pattern_fix(r, s, directory, aliases, targets, count, locals, start, api);
    dyn_diagnostic_source("error", s, start, end, message);
    return 1;
  }
  return 0;
}
static void fix_member(const DynSource *s, uint32_t start, uint32_t end, const char *member, const char *name,
                       bool certain) {
  size_t length = strlen(member);
  if (end - start < length || end > s->length || memcmp(s->text + end - length, member, length)) return;
  dyn_diagnostic_fix(s, start, end - length, end, name, certain);
}
/* One error per unavailable module or member set (key) in a source; its
   other uses fail the same way. The quiet pass (another diagnostic sink)
   keeps its own record, so the reporting pass after it still reports.
   True when key was reported already. */
static bool gap_reported(const DynSource *s, const char *key) {
  static DYN_THREAD_LOCAL char reported[4200];
  static DYN_THREAD_LOCAL const char *reported_text;
  static DYN_THREAD_LOCAL DynDiagnosticSink reported_sink;
  if (reported_text == s->text && reported_sink == s->context.diagnostic && !strcmp(reported, key)) return true;
  reported_text = s->text;
  reported_sink = s->context.diagnostic;
  snprintf(reported, sizeof(reported), "%s", key);
  return false;
}
/* An error inside a module that has no file for the target (an ungated
   file of it naming what only those files have) is that module's: report
   it once, as sema does for errors there. True when start lies in one. */
static bool source_gap_report(const DynSource *s, uint32_t start, uint32_t end) {
  char module[4096], message[5300];
  if (!dyn_source_target_gap(s, start, module, sizeof(module))) return false;
  if (gap_reported(s, module)) return true;
  if (!dyn_source_target_message(s, start, message, sizeof(message)))
    snprintf(message, sizeof(message), "%s is not available for target %s", module, dyn_context_target(&s->context)->name);
  dyn_diagnostic_source("error", s, start, end, message);
  return true;
}
static int validate_member_at(Resolver *r, uint32_t start, uint32_t end, const DynSource *s,
                           const char *directory, char **aliases, char **targets, size_t count,
                           const DynScopeIndex *locals, const char *qualifier, const char *member) {
  size_t found = mod_alias_index(aliases, count, qualifier);
  if (found < count) {
    bool pub = false;
    char message[8192], module[4096], storage[2048];
    MovedApi moved;
    PatternApi pattern;
    if (gone_target_path(targets[found])) {
      /* The module is gone and its `use` says so; a member says more only
         when the tables know where it went. */
      const RemovedApi *api = removed_member(targets[found], member);
      if (moved_member(targets[found], member, &moved, storage, sizeof(storage)))
        moved_member_report(r, start, end, s, directory, aliases, targets, count, locals, qualifier, member, &moved,
                            message, sizeof(message));
      else if (api)
        snprintf(message, sizeof(message), "'%s.%s' was removed: %s", qualifier, member, api->hint);
      else
        return 0;
      dyn_diagnostic_source("error", s, start, end, message);
      return 1;
    }
    if (decl_named(r, targets[found], member, &pub) && pub)
      return reshaped_call(r, s, start, end, directory, aliases, targets, count, locals, qualifier, member, found);
    if (source_gap_report(s, start, end)) return 1;
    if (dyn_module_target_gap(&s->context, targets[found], module, sizeof(module))) {
      if (gap_reported(s, module)) return 1;
      if (!dyn_module_target_message(&s->context, targets[found], message, sizeof(message)))
        snprintf(message, sizeof(message), "%s is not available for target %s", module,
                 dyn_context_target(&s->context)->name);
    } else if (decl_named(r, targets[found], member, &pub)) {
      /* A removed member can live on as a private helper: its row says what
         replaced it. */
      if (pattern_member(targets[found], member, &pattern, storage, sizeof(storage))) {
        snprintf(message, sizeof(message), "'%s.%s' was removed: %s", qualifier, member,
                 pattern.hint ? pattern.hint : "the call changed shape");
        pattern_fix(r, s, directory, aliases, targets, count, locals, start, &pattern);
      } else if (removed_member(targets[found], member)) {
        const RemovedApi *api = removed_member(targets[found], member);
        snprintf(message, sizeof(message), "'%s.%s' was removed: %s", qualifier, member, api->hint);
        if (api->rename) fix_member(s, start, end, member, api->rename, true);
      } else
        snprintf(message, sizeof(message), "'%s.%s' is not pub; only pub declarations can be used from another module",
                 qualifier, member);
    }
    else if (dyn_module_member_gap(&s->context, targets[found], qualifier, member, message, sizeof(message))) {
      /* Declared only in the module's files for other targets: the first
         such member a source uses stands for the rest. */
      char key[4200];
      snprintf(key, sizeof(key), "members of %s", targets[found]);
      if (gap_reported(s, key)) return 1;
    }
    else if (pattern_member(targets[found], member, &pattern, storage, sizeof(storage))) {
      snprintf(message, sizeof(message), "'%s.%s' was removed: %s", qualifier, member,
               pattern.hint ? pattern.hint : "the call changed shape");
      pattern_fix(r, s, directory, aliases, targets, count, locals, start, &pattern);
    } else if (removed_member(targets[found], member)) {
      const RemovedApi *api = removed_member(targets[found], member);
      snprintf(message, sizeof(message), "'%s.%s' was removed: %s", qualifier, member, api->hint);
      if (api->rename) fix_member(s, start, end, member, api->rename, true);
    } else if (moved_member(targets[found], member, &moved, storage, sizeof(storage))) {
      moved_member_report(r, start, end, s, directory, aliases, targets, count, locals, qualifier, member, &moved,
                          message, sizeof(message));
    } else if (foreign_member(targets[found], member)) {
      const RemovedApi *api = foreign_member(targets[found], member);
      snprintf(message, sizeof(message), "'%s' has no pub member '%s': %s", qualifier, member, api->hint);
      if (api->rename) fix_member(s, start, end, member, api->rename, false);
    } else {
      const char *closest = closest_member(r, targets[found], member);
      if (closest) {
        snprintf(message, sizeof(message), "'%s' has no pub member '%s'; did you mean '%s.%s'?", qualifier, member,
                 qualifier, closest);
        fix_member(s, start, end, member, closest, false);
      } else {
        const char *related[4];
        size_t found_related = related_members(r, targets[found], member, related);
        int used = snprintf(message, sizeof(message), "'%s' has no pub member '%s'", qualifier, member);
        for (size_t k = 0; k < found_related && used > 0 && (size_t)used < sizeof(message); ++k)
          used += snprintf(message + used, sizeof(message) - (size_t)used, "%s%s.%s", k ? ", " : "; related: ",
                           qualifier, related[k]);
      }
    }
    dyn_diagnostic_source("error", s, start, end, message);
    return 1;
  }
  if (imported_decl(r, targets, count, member)) {
    char message[512];
    snprintf(message, sizeof(message),
             "unknown import alias '%s' for member '%s'", qualifier, member);
    dyn_diagnostic_source("error", s, start, end, message);
    return 1;
  }
  return 0;
}
#include "module_compact_refs.h"
/* files..files + file_count are the module's sources, s among them. */
static int validate_source_refs(Resolver *r, const DynSource *s, const DynSource *files, size_t file_count,
                                const char *directory, char **aliases, char **targets,
                                size_t count, const DynScopeIndex *locals) {
  module_files = files;
  module_file_count = file_count;
  int errors = validate_compact_refs(r, s, dyn_compact_tree(s), directory, aliases, targets, count, locals);
  module_files = NULL;
  module_file_count = 0;
  return errors;
}
/* Whether any file of the module names alias outside its `use` lines.
   A local of that name counts too, so the answer errs towards yes. */
static bool alias_referenced(const DynSources *sources, const char *alias) {
  size_t length = strlen(alias);
  for (size_t i = 0; i < sources->count; ++i) {
    const DynSource *s = &sources->items[i];
    const ExpSnapshotTree *tree = dyn_compact_tree(s);
    if (!tree) return true;
    for (uint32_t n = 0; n < tree->count; ++n) {
      const ExpNode *node = &tree->nodes[n];
      if (node->kind != EXP_NAME || node->end - node->start != length || memcmp(s->text + node->start, alias, length))
        continue;
      uint32_t up = node->parent;
      while (up != UINT32_MAX && tree->nodes[up].kind != SRC_USE) up = tree->nodes[up].parent;
      if (up == UINT32_MAX) return true;
    }
  }
  return false;
}
/* The module every reference through alias in the module's files moved to,
   by the moved_apis rows of the removed module gone, in out. True only when
   alias is named, and only as alias.member, where member moved to that one
   module under its own name with the same arguments: then importing that
   module under alias in place of gone keeps every reference. A split
   module's members that moved elsewhere are fixed first, so this holds once
   only the rest are left. */
static bool alias_members_moved_to(const DynSources *sources, const char *alias, const char *gone, char *out,
                                   size_t capacity) {
  size_t length = strlen(alias);
  char directory[300], storage[2048], member[256];
  int written = snprintf(directory, sizeof(directory), "%s%s", GONE_TARGET, gone);
  if (written < 0 || (size_t)written >= sizeof(directory)) return false;
  out[0] = 0;
  for (size_t i = 0; i < sources->count; ++i) {
    const DynSource *s = &sources->items[i];
    const ExpSnapshotTree *tree = dyn_compact_tree(s);
    if (!tree) return false;
    const ExpNode *nodes = tree->nodes;
    for (uint32_t n = 0; n < tree->count; ++n) {
      const ExpNode *node = &nodes[n];
      if (node->kind != EXP_NAME || node->end - node->start != length || memcmp(s->text + node->start, alias, length))
        continue;
      uint32_t up = node->parent;
      while (up != UINT32_MAX && nodes[up].kind != SRC_USE) up = nodes[up].parent;
      if (up != UINT32_MAX) continue;
      uint32_t parent = node->parent, next = node->next;
      if (parent == UINT32_MAX || nodes[parent].first != n || next == UINT32_MAX || nodes[next].kind != EXP_NAME ||
          (nodes[parent].kind != EXP_FIELD && nodes[parent].kind != EXP_FIELD_TYPE && nodes[parent].kind != EXP_STRUCT) ||
          nodes[next].end - nodes[next].start >= sizeof(member))
        return false;
      memcpy(member, s->text + nodes[next].start, nodes[next].end - nodes[next].start);
      member[nodes[next].end - nodes[next].start] = 0;
      MovedApi moved;
      if (!moved_member(directory, member, &moved, storage, sizeof(storage)) || !moved.same_arguments ||
          strcmp(moved.to_member, member) || (out[0] && strcmp(out, moved.to_module)))
        return false;
      if (!out[0]) {
        written = snprintf(out, capacity, "%s", moved.to_module);
        if (written < 0 || (size_t)written >= capacity) return false;
      }
    }
  }
  return out[0] != 0;
}
/* The bytes to delete to drop the import that starts at start: the whole
   line of a `use` that imports only it, or it and one neighboring comma in a
   `use` of several. False when the line holds anything else. */
static bool import_removal_span(const DynSource *s, uint32_t start, size_t *from, size_t *to) {
  const ExpSnapshotTree *tree = dyn_compact_tree(s);
  if (!tree || tree->root == UINT32_MAX) return false;
  const ExpNode *nodes = tree->nodes;
  for (uint32_t d = nodes[tree->root].first; d != UINT32_MAX; d = nodes[d].next) {
    uint32_t use = nodes[d].kind == SRC_DECLARATION ? nodes[d].first : UINT32_MAX;
    if (use == UINT32_MAX || nodes[use].kind != SRC_USE) continue;
    for (uint32_t previous = UINT32_MAX, id = nodes[use].first; id != UINT32_MAX; previous = id, id = nodes[id].next) {
      if (nodes[id].start != start) continue;
      if (previous == UINT32_MAX && nodes[id].next == UINT32_MAX) {
        size_t a = nodes[use].start, b = nodes[use].end;
        while (a && (s->text[a - 1] == ' ' || s->text[a - 1] == '\t')) --a;
        while (b < s->length && (s->text[b] == ' ' || s->text[b] == '\t' || s->text[b] == '\r')) ++b;
        if ((a && s->text[a - 1] != '\n') || (b < s->length && s->text[b] != '\n')) return false;
        *from = a;
        *to = b < s->length ? b + 1 : b;
      } else if (nodes[id].next != UINT32_MAX) {
        *from = nodes[id].start;
        *to = nodes[nodes[id].next].start;
      } else {
        *from = nodes[previous].end;
        *to = nodes[id].end;
      }
      return true;
    }
  }
  return false;
}
/* The error for a `use` of a removed_modules path. A moved module's fix
   rewrites the path, writing the old bound name as an alias when the new
   path ends differently. A removed module has no fix until nothing names
   it, and then the fix deletes the import, or until all that still names it
   moved to one module of the same name, and then the fix imports that. */
static void report_gone_module(Resolver *r, const char *directory, const DynSources *sources, const DynSource *s,
                               const DynImportView *item, const char *path, const char *alias,
                               const RemovedModule *gone) {
  char message[2048], storage[2048];
  const char *hint = gone->hint ? gone->hint : "";
  if (gone->moved) {
    char *base = dyn_path_basename(gone->moved);
    bool keep = item->alias_node || (base && !strcmp(base, alias));
    char *resolved = mod_resolve(r, directory, gone->moved);
    RemovedModule next;
    bool reachable = (resolved && dyn_path_is_directory(resolved)) ||
                     removed_module(gone->moved, &next, storage, sizeof(storage));
    free(resolved);
    size_t at = (size_t)(item->path - s->text), end = at + item->path_length;
    bool quoted = at && end < s->length && s->text[at - 1] == '"' && s->text[end] == '"';
    if (keep)
      snprintf(message, sizeof(message), "module '%s' moved to '%s'%s%s", path, gone->moved, hint[0] ? "; " : "",
               hint);
    else
      snprintf(message, sizeof(message), "module '%s' moved to '%s'; write use %s \"%s\" to keep the name '%s'%s%s",
               path, gone->moved, alias, gone->moved, alias, hint[0] ? "; " : "", hint);
    if (reachable && quoted && keep)
      dyn_diagnostic_fix(s, item->start, at, end, gone->moved, true);
    else if (reachable && quoted) {
      char replacement[256];
      int written = snprintf(replacement, sizeof(replacement), "%s \"%s\"", alias, gone->moved);
      if (written > 0 && (size_t)written < sizeof(replacement))
        dyn_diagnostic_fix(s, item->start, at - 1, end + 1, replacement, true);
    }
    free(base);
  } else {
    snprintf(message, sizeof(message), "module '%s' was removed: %s", path, hint[0] ? hint : "nothing replaces it");
    size_t from, to;
    char module[256];
    if (!alias_referenced(sources, alias)) {
      if (import_removal_span(s, item->start, &from, &to)) dyn_diagnostic_fix(s, item->start, from, to, "", true);
    } else if (alias_members_moved_to(sources, alias, path, module, sizeof(module))) {
      /* What is left of a split module lives in one module that binds the
         same name (heap/io's streams in core/io): import it in place. A
         module whose name differs gets its references rewritten instead. */
      char *base = dyn_path_basename(module);
      char *resolved = mod_resolve(r, directory, module);
      size_t at = (size_t)(item->path - s->text), end = at + item->path_length;
      bool quoted = at && end < s->length && s->text[at - 1] == '"' && s->text[end] == '"';
      if (base && !strcmp(base, alias) && resolved && dyn_path_is_directory(resolved) && quoted)
        dyn_diagnostic_fix(s, item->start, at, end, module, true);
      free(base);
      free(resolved);
    }
  }
  dyn_diagnostic_source("error", s, item->start, item->end, message);
}
/* In-memory validated dependency module cache for LSP sessions.
   Caches immutable closed dependency modules (sources + retained ExpSnapshots,
   ModuleInterface, resolved import edges, ABI hash, and validation state),
   verified via full 7-field stat() (plus content-hash fallback for files/dirs
   touched within 1s) and always bypassed for any directory with an open edit. */
typedef struct {
  uint64_t dev, ino, size;
  int64_t mtime_sec, mtime_nsec;
  int64_t ctime_sec, ctime_nsec;
} DepStat;
typedef struct DepCacheEntry {
  char *directory;
  char *target_triple;
  char *scope_key;
  uint64_t manifest_hash;
  bool include_tests;
  uint64_t key_hash;
  int64_t cached_sec;
  DepStat dir_stat;
  DepStat *file_stats;
  uint64_t *file_hashes;
  DynSources sources;
  ModuleInterface iface;
  uint64_t abi;
  char **aliases;
  char **targets;
  char **import_paths;
  uint64_t *dep_iface_hashes;
  size_t alias_count;
  size_t bytes;
  struct DepCacheEntry *prev, *next;
  struct DepCacheEntry *hash_next;
} DepCacheEntry;
enum {
  DEP_CACHE_BUCKETS = 512,
  DEP_CACHE_MAX_ENTRIES = 512,
  DEP_CACHE_MAX_BYTES = 64u * 1024u * 1024u
};
struct DynModuleDepCache {
  DepCacheEntry *head, *tail;
  DepCacheEntry *buckets[DEP_CACHE_BUCKETS];
  size_t count, bytes;
};
static bool dep_stat_path(const char *path, DepStat *out) {
  struct stat st;
  if (stat(path, &st) != 0) return false;
  out->dev = (uint64_t)st.st_dev;
  out->ino = (uint64_t)st.st_ino;
  out->size = (uint64_t)st.st_size;
#ifdef _WIN32
  out->mtime_sec = (int64_t)st.st_mtime;
  out->mtime_nsec = 0;
  out->ctime_sec = (int64_t)st.st_ctime;
  out->ctime_nsec = 0;
#elif defined(__APPLE__)
  out->mtime_sec = (int64_t)st.st_mtimespec.tv_sec;
  out->mtime_nsec = (int64_t)st.st_mtimespec.tv_nsec;
  out->ctime_sec = (int64_t)st.st_ctimespec.tv_sec;
  out->ctime_nsec = (int64_t)st.st_ctimespec.tv_nsec;
#else
  out->mtime_sec = (int64_t)st.st_mtim.tv_sec;
  out->mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
  out->ctime_sec = (int64_t)st.st_ctim.tv_sec;
  out->ctime_nsec = (int64_t)st.st_ctim.tv_nsec;
#endif
  return true;
}
static bool dep_stat_equal(const DepStat *a, const DepStat *b) {
  return a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
         a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec &&
         a->ctime_sec == b->ctime_sec && a->ctime_nsec == b->ctime_nsec;
}
static int64_t dep_now_sec(void) {
#ifdef _WIN32
  return (int64_t)time(NULL);
#else
  struct timespec ts = {0};
  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t)ts.tv_sec;
#endif
}
static bool dep_hash_file(const char *path, uint64_t *out_hash) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  unsigned char buf[16384];
  uint64_t h = UINT64_C(14695981039346656037);
  for (;;) {
    size_t n = fread(buf, 1, sizeof(buf), f);
    if (n) h = dyn_hash_bytes(h, buf, n);
    if (n < sizeof(buf)) {
      bool err = ferror(f) != 0;
      fclose(f);
      if (err) return false;
      break;
    }
  }
  *out_hash = h;
  return true;
}
static bool dep_test_moves_active(void) {
  const char *v = getenv("DYN_TEST_MOVES");
  return v && *v;
}
static bool dep_dir_has_override(const DynSources *overrides, const char *directory) {
  if (!overrides || !overrides->count) return false;
  size_t dlen = strlen(directory);
  for (size_t i = 0; i < overrides->count; ++i) {
    const char *path = overrides->items[i].path;
    if (!path) continue;
    if (!strncmp(path, "file://", 7)) path += 7;
    const char *slash = strrchr(path, '/');
    if (slash && (size_t)(slash - path) == dlen && !memcmp(path, directory, dlen))
      return true;
  }
  return false;
}
static uint64_t dep_key_hash(const char *directory, const char *triple,
                             const char *scope_key, uint64_t manifest_hash,
                             bool include_tests) {
  uint64_t h = UINT64_C(14695981039346656037);
  h = dyn_hash_bytes(h, directory, strlen(directory) + 1);
  h = dyn_hash_bytes(h, triple, strlen(triple) + 1);
  h = dyn_hash_bytes(h, scope_key, strlen(scope_key) + 1);
  h = dyn_hash_u64(h, manifest_hash);
  h = dyn_hash_u64(h, include_tests ? 1u : 0u);
  return h;
}
static void dep_entry_free(DepCacheEntry *e) {
  if (!e) return;
  free(e->directory);
  free(e->target_triple);
  free(e->scope_key);
  free(e->file_stats);
  free(e->file_hashes);
  dyn_sources_free(&e->sources);
  mod_free_interface(&e->iface);
  for (size_t i = 0; i < e->alias_count; ++i) {
    free(e->aliases[i]);
    free(e->targets[i]);
    free(e->import_paths[i]);
  }
  free(e->aliases);
  free(e->targets);
  free(e->import_paths);
  free(e->dep_iface_hashes);
  free(e);
}
static void dep_cache_unlink_hash(DynModuleDepCache *c, DepCacheEntry *e) {
  size_t slot = (size_t)e->key_hash & (DEP_CACHE_BUCKETS - 1);
  DepCacheEntry **at = &c->buckets[slot];
  while (*at && *at != e) at = &(*at)->hash_next;
  if (*at) *at = e->hash_next;
  e->hash_next = NULL;
}
static void dep_cache_unlink_lru(DynModuleDepCache *c, DepCacheEntry *e) {
  if (e->prev) e->prev->next = e->next;
  else c->head = e->next;
  if (e->next) e->next->prev = e->prev;
  else c->tail = e->prev;
  e->prev = e->next = NULL;
}
static void dep_cache_push_front(DynModuleDepCache *c, DepCacheEntry *e) {
  e->prev = NULL;
  e->next = c->head;
  if (c->head) c->head->prev = e;
  else c->tail = e;
  c->head = e;
}
static void dep_cache_promote(DynModuleDepCache *c, DepCacheEntry *e) {
  if (e == c->head) return;
  dep_cache_unlink_lru(c, e);
  dep_cache_push_front(c, e);
}
static void dep_cache_drop(DynModuleDepCache *c, DepCacheEntry *e) {
  dep_cache_unlink_hash(c, e);
  dep_cache_unlink_lru(c, e);
  --c->count;
  c->bytes -= e->bytes;
  dep_entry_free(e);
}
DynModuleDepCache *dyn_module_dep_cache_create(void) {
  return calloc(1, sizeof(DynModuleDepCache));
}
void dyn_module_dep_cache_free(DynModuleDepCache *c) {
  if (!c) return;
  while (c->head) dep_cache_drop(c, c->head);
  free(c);
}
static bool dep_dir_count_matches(const char *directory, bool include_tests, size_t expected) {
  DIR *d = opendir(directory);
  if (!d) return false;
  size_t found = 0;
  struct dirent *entry;
  while ((entry = readdir(d))) {
    size_t n = strlen(entry->d_name);
    if (n < 5 || strcmp(entry->d_name + n - 4, ".dyn") != 0) continue;
    if (!include_tests && n >= 9 && strcmp(entry->d_name + n - 9, "_test.dyn") == 0) continue;
    ++found;
  }
  closedir(d);
  return found == expected;
}
static bool dep_entry_valid(const DepCacheEntry *e) {
  DepStat cur_dir;
  if (!dep_stat_path(e->directory, &cur_dir) || !dep_stat_equal(&cur_dir, &e->dir_stat))
    return false;
  if ((cur_dir.mtime_sec >= e->cached_sec - 1 || cur_dir.ctime_sec >= e->cached_sec - 1) &&
      !dep_dir_count_matches(e->directory, e->include_tests, e->sources.count))
    return false;
  for (size_t i = 0; i < e->sources.count; ++i) {
    DepStat cur;
    if (!dep_stat_path(e->sources.items[i].path, &cur) || !dep_stat_equal(&cur, &e->file_stats[i]))
      return false;
    if (cur.mtime_sec >= e->cached_sec - 1 || cur.ctime_sec >= e->cached_sec - 1) {
      uint64_t h = 0;
      if (!dep_hash_file(e->sources.items[i].path, &h) || h != e->file_hashes[i])
        return false;
    }
  }
  return true;
}
static DepCacheEntry *dep_cache_lookup(Resolver *r, const char *directory) {
  if (!r->dep_cache) return NULL;
  const char *triple = dyn_context_target(&r->context)->triple;
  bool is_lib = dyn_path_in_library(directory);
  const char *scope_key = is_lib ? "" : r->root;
  uint64_t mhash = is_lib ? 0 : r->manifest_hash;
  bool inc_tests = r->context.include_tests;
  uint64_t kh = dep_key_hash(directory, triple, scope_key, mhash, inc_tests);
  size_t slot = (size_t)kh & (DEP_CACHE_BUCKETS - 1);
  for (DepCacheEntry *e = r->dep_cache->buckets[slot]; e; e = e->hash_next) {
    if (e->key_hash == kh && e->manifest_hash == mhash &&
        e->include_tests == inc_tests && !strcmp(e->directory, directory) &&
        !strcmp(e->target_triple, triple) && !strcmp(e->scope_key, scope_key)) {
      if (dep_entry_valid(e)) return e;
      dep_cache_drop(r->dep_cache, e);
      return NULL;
    }
  }
  return NULL;
}
static bool dep_copy_interface(const ModuleInterface *src, ModuleInterface *dst) {
  memset(dst, 0, sizeof(*dst));
  dst->directory = strdup(src->directory);
  if (!dst->directory) return false;
  dst->iface_hash = src->iface_hash;
  if (!src->decl_count) return true;
  size_t pool_bytes = 1;
  for (size_t i = 0; i < src->decl_count; ++i)
    pool_bytes += src->decls[i].name_len + 1;
  size_t bcap = src->decl_bucket_mask + 1;
  dst->decls = malloc(src->decl_count * sizeof(*dst->decls));
  dst->name_pool = malloc(pool_bytes);
  dst->decl_buckets = malloc(bcap * sizeof(*dst->decl_buckets));
  if (!dst->decls || !dst->name_pool || !dst->decl_buckets) {
    mod_free_interface(dst);
    return false;
  }
  char *cursor = dst->name_pool;
  for (size_t i = 0; i < src->decl_count; ++i) {
    size_t len = src->decls[i].name_len;
    memcpy(cursor, src->decls[i].name, len + 1);
    dst->decls[i] = (InterfaceDecl){
        .name = cursor, .name_len = len,
        .is_public = src->decls[i].is_public, .order = src->decls[i].order};
    cursor += len + 1;
  }
  dst->decl_count = dst->decl_capacity = src->decl_count;
  memcpy(dst->decl_buckets, src->decl_buckets, bcap * sizeof(*dst->decl_buckets));
  dst->decl_bucket_mask = src->decl_bucket_mask;
  return true;
}
static bool dep_install_interface(Resolver *r, const ModuleInterface *src) {
  if (mod_find_interface(r, src->directory)) return true;
  ModuleInterface copy;
  if (!dep_copy_interface(src, &copy)) return false;
  if (r->interface_count == r->interface_capacity) {
    size_t cap = r->interface_capacity ? r->interface_capacity * 2 : 16;
    ModuleInterface *next = realloc(r->interfaces, cap * sizeof(*next));
    if (!next) { mod_free_interface(&copy); return false; }
    r->interfaces = next;
    r->interface_capacity = cap;
  }
  r->interfaces[r->interface_count++] = copy;
  if (!mod_index_interfaces(r)) {
    mod_free_interface(&r->interfaces[--r->interface_count]);
    return false;
  }
  return true;
}
static bool dep_append_cached_source(Resolver *r, const DynSource *s) {
  if (!dyn_work_step(&r->context, 1)) return false;
  if (r->out->count >= r->out_capacity) {
    size_t next = r->out_capacity ? r->out_capacity * 2 : 16;
    if (next <= r->out->count) next = r->out->count + 1;
    DynSource *p = realloc(r->out->items, next * sizeof(*p));
    if (!p) return false;
    r->out->items = p;
    r->out_capacity = next;
  }
  DynSource *d = &r->out->items[r->out->count];
  memset(d, 0, sizeof(*d));
  d->context = r->context;
  d->path = strdup(s->path);
  d->text = malloc(s->length + 1);
  d->length = s->length;
  if (!d->path || !d->text) {
    free(d->path);
    free(d->text);
    return false;
  }
  memcpy(d->text, s->text, s->length + 1);
  if (s->compact) {
    if (!exp_snapshot_retain(s->compact)) {
      dyn_source_free(d);
      return false;
    }
    d->compact = s->compact;
    if (r->context.syntax_cache) ++r->context.syntax_cache->hits;
  }
  d->compact_root_start = s->compact_root_start;
  d->compact_root_end = s->compact_root_end;
  d->compact_validated = s->compact_validated;
  d->compact_only = s->compact_only;
  d->compact_reflection = s->compact_reflection;
  d->needs_reflection = s->needs_reflection;
  d->no_race_check = s->no_race_check;
  d->raw = s->raw;
  d->target_text = d->text;
  d->target_length = d->length;
  d->target_for = dyn_context_target(&r->context);
  d->target_state = s->target_state;
  ++r->out->count;
  return true;
}
static uint64_t dep_compute_abi(const char *dir, const DynSource *items, size_t count) {
  uint64_t abi = interface_hash(dir);
  for (size_t i = 0; i < count; ++i) {
    const DynSource *s = &items[i];
    if (!dyn_source_target_enabled(s)) continue;
    const ExpSnapshotTree *tree = dyn_compact_tree(s);
    if (!tree) return 0;
    const ExpNode *nodes = tree->nodes;
    for (uint32_t wrapper = nodes[tree->root].first; wrapper != UINT32_MAX;
         wrapper = nodes[wrapper].next) {
      uint32_t node = nodes[wrapper].kind == SRC_DECLARATION ? nodes[wrapper].first : wrapper;
      if (node == UINT32_MAX || nodes[node].kind == SRC_USE) continue;
      uint32_t start = nodes[wrapper].start, end = nodes[wrapper].end;
      if (nodes[node].kind == SRC_FN) {
        if (!(nodes[wrapper].flags & EXP_PUBLIC)) continue;
        for (uint32_t child = nodes[node].first; child != UINT32_MAX; child = nodes[child].next)
          if (nodes[child].kind == SRC_BLOCK) { end = nodes[child].start; break; }
      }
      size_t length = end - start;
      abi = dyn_hash_bytes(abi, &length, sizeof(length));
      abi = dyn_hash_bytes(abi, s->text + start, length);
    }
  }
  return abi;
}
static bool dep_push_cached_mod(Resolver *r, const DynCachedModuleInfo *info) {
  if (r->cached_mod_count == r->cached_mod_capacity) {
    size_t ncap = r->cached_mod_capacity ? r->cached_mod_capacity * 2 : 32;
    DynCachedModuleInfo *grown = realloc(r->cached_mods, ncap * sizeof(*grown));
    if (!grown) return false;
    r->cached_mods = grown;
    r->cached_mod_capacity = ncap;
  }
  r->cached_mods[r->cached_mod_count++] = *info;
  return true;
}
static void dep_cache_commit(Resolver *r, const DynSources *out) {
  DynModuleDepCache *c = r->dep_cache;
  if (!c || !r->pending_cache_count || !out) return;
  const char *triple = dyn_context_target(&r->context)->triple;
  int64_t now = dep_now_sec();
  for (size_t pi = 0; pi < r->pending_cache_count; ++pi) {
    const PendingDepCache *p = &r->pending_cache[pi];
    if (p->first + p->count > out->count) continue;
    const ModuleInterface *mi = mod_find_interface(r, p->directory);
    if (!mi) continue;
    bool clean = true;
    for (size_t k = 0; k < p->count; ++k) {
      const DynSource *s = &out->items[p->first + k];
      if (dyn_source_target_enabled(s) != 0 && (!s->compact || !s->compact_validated)) {
        clean = false;
        break;
      }
    }
    if (!clean) continue;
    DepCacheEntry *e = calloc(1, sizeof(*e));
    if (!e) continue;
    bool is_lib = dyn_path_in_library(p->directory);
    const char *scope_key = is_lib ? "" : r->root;
    uint64_t mhash = is_lib ? 0 : r->manifest_hash;
    e->directory = strdup(p->directory);
    e->target_triple = strdup(triple);
    e->scope_key = strdup(scope_key);
    e->manifest_hash = mhash;
    e->include_tests = r->context.include_tests;
    e->key_hash = dep_key_hash(p->directory, triple, scope_key, mhash, e->include_tests);
    e->cached_sec = now;
    e->dir_stat = (DepStat){p->dir_dev, p->dir_ino, p->dir_size,
                            p->dir_mtime_sec, p->dir_mtime_nsec,
                            p->dir_ctime_sec, p->dir_ctime_nsec};
    e->abi = dep_compute_abi(p->directory, out->items + p->first, p->count);
    size_t bytes = sizeof(*e) + strlen(p->directory) + strlen(triple) + strlen(scope_key) + 3;
    bool ok = e->directory && e->target_triple && e->scope_key && dep_copy_interface(mi, &e->iface);
    if (ok && p->count) {
      e->sources.items = calloc(p->count, sizeof(*e->sources.items));
      e->file_stats = calloc(p->count, sizeof(*e->file_stats));
      e->file_hashes = calloc(p->count, sizeof(*e->file_hashes));
      if (!e->sources.items || !e->file_stats || !e->file_hashes) ok = false;
      for (size_t k = 0; ok && k < p->count; ++k) {
        const DynSource *src = &out->items[p->first + k];
        DynSource *dst = &e->sources.items[k];
        dst->path = strdup(src->path);
        dst->text = malloc(src->length + 1);
        dst->length = src->length;
        if (!dst->path || !dst->text || !dep_stat_path(src->path, &e->file_stats[k])) {
          free(dst->path); free(dst->text); dst->path = dst->text = NULL;
          ok = false;
          break;
        }
        memcpy(dst->text, src->text, src->length + 1);
        e->file_hashes[k] = dyn_hash_bytes(UINT64_C(14695981039346656037), src->text, src->length);
        if (src->compact) {
          if (!exp_snapshot_retain(src->compact)) { ok = false; break; }
          dst->compact = src->compact;
          const ExpSnapshotTree *tr = exp_snapshot_tree(dst->compact);
          if (tr) bytes += (size_t)tr->count * sizeof(ExpNode);
        }
        dst->compact_root_start = src->compact_root_start;
        dst->compact_root_end = src->compact_root_end;
        dst->compact_validated = src->compact_validated;
        dst->compact_only = src->compact_only;
        dst->compact_reflection = src->compact_reflection;
        dst->needs_reflection = src->needs_reflection;
        dst->no_race_check = src->no_race_check;
        dst->raw = src->raw;
        dst->target_state = dyn_source_target_enabled(src);
        bytes += strlen(src->path) + src->length + 2 + sizeof(DynSource);
        e->sources.count = k + 1;
      }
    }
    if (ok && p->alias_count) {
      e->aliases = calloc(p->alias_count, sizeof(char *));
      e->targets = calloc(p->alias_count, sizeof(char *));
      e->import_paths = calloc(p->alias_count, sizeof(char *));
      e->dep_iface_hashes = calloc(p->alias_count, sizeof(uint64_t));
      if (!e->aliases || !e->targets || !e->import_paths || !e->dep_iface_hashes) ok = false;
      for (size_t a = 0; ok && a < p->alias_count; ++a) {
        const ModuleInterface *ti = mod_find_interface(r, p->targets[a]);
        e->aliases[a] = strdup(p->aliases[a]);
        e->targets[a] = strdup(p->targets[a]);
        e->import_paths[a] = strdup(p->import_paths[a]);
        if (!ti || !e->aliases[a] || !e->targets[a] || !e->import_paths[a]) {
          e->alias_count = a + 1;
          ok = false;
          break;
        }
        e->dep_iface_hashes[a] = ti->iface_hash;
        bytes += strlen(p->aliases[a]) + strlen(p->targets[a]) + strlen(p->import_paths[a]) + 3;
        e->alias_count = a + 1;
      }
    }
    if (!ok || bytes > DEP_CACHE_MAX_BYTES) {
      dep_entry_free(e);
      continue;
    }
    e->bytes = bytes;
    size_t slot = (size_t)e->key_hash & (DEP_CACHE_BUCKETS - 1);
    for (DepCacheEntry *cur = c->buckets[slot]; cur;) {
      DepCacheEntry *next = cur->hash_next;
      if (cur->key_hash == e->key_hash && cur->manifest_hash == e->manifest_hash &&
          cur->include_tests == e->include_tests && !strcmp(cur->directory, e->directory) &&
          !strcmp(cur->target_triple, e->target_triple) && !strcmp(cur->scope_key, e->scope_key))
        dep_cache_drop(c, cur);
      cur = next;
    }
    while (c->tail && (c->count >= DEP_CACHE_MAX_ENTRIES || bytes > DEP_CACHE_MAX_BYTES - c->bytes))
      dep_cache_drop(c, c->tail);
    e->hash_next = c->buckets[slot];
    c->buckets[slot] = e;
    dep_cache_push_front(c, e);
    ++c->count;
    c->bytes += bytes;
  }
}
static int visit(Resolver *r, const char *directory,
                 const DynSources *provided) {
  if (has(r->visited, r->visited_count, directory))
    return 0;
  if (r->stack_count >= 256 || !dyn_work_step(&r->context, 1)) {
    dyn_diagnostic(&r->context, "error", directory, 1, 1, 1, 1,
                   r->stack_count >= 256 ? "module dependency depth exceeds 256" :
                                           "analysis work budget exceeded");
    return 1;
  }
  if (!mod_push_arena(&r->str_arena, &r->stack, &r->stack_count, &r->stack_capacity, directory))
    return 2;
  /* Fast path: serve unchanged closed dependency modules from in-memory cache. */
  if (r->dep_cache && !provided && r->out && !r->context.no_cache &&
      !r->context.fix_pass && !dep_test_moves_active() &&
      !dep_dir_has_override(r->overrides, directory)) {
    DepCacheEntry *cached = dep_cache_lookup(r, directory);
    if (cached) {
      bool can_reuse = true;
      for (size_t a = 0; a < cached->alias_count; ++a) {
        if (has(r->stack, r->stack_count, cached->targets[a])) {
          can_reuse = false;
          break;
        }
        if (!dyn_path_is_directory(cached->targets[a])) {
          dep_cache_drop(r->dep_cache, cached);
          cached = NULL;
          can_reuse = false;
          break;
        }
      }
      if (cached && can_reuse) {
        dep_cache_promote(r->dep_cache, cached);
        if (!dep_install_interface(r, &cached->iface)) {
          pop_arena(&r->stack_count);
          return 2;
        }
        int dep_rc = 0;
        for (size_t a = 0; a < cached->alias_count && !dep_rc; ++a) {
          bool dup = false;
          for (size_t p = 0; p < a && !dup; ++p)
            dup = !strcmp(cached->targets[p], cached->targets[a]);
          if (!dup) dep_rc = visit(r, cached->targets[a], NULL);
        }
        if (dep_rc) {
          pop_arena(&r->stack_count);
          return dep_rc;
        }
        size_t first_out = r->out->count;
        for (size_t i = 0; i < cached->sources.count; ++i) {
          if (!dep_append_cached_source(r, &cached->sources.items[i])) {
            pop_arena(&r->stack_count);
            return 2;
          }
        }
        bool refs_valid = true;
        for (size_t a = 0; a < cached->alias_count; ++a) {
          const ModuleInterface *ti = mod_find_interface(r, cached->targets[a]);
          if (!ti || ti->iface_hash != cached->dep_iface_hashes[a]) {
            refs_valid = false;
            break;
          }
        }
        if (!refs_valid) {
          int ref_res = 0;
          for (size_t i = 0; i < cached->sources.count && !ref_res; ++i) {
            if (!dyn_work_step(&r->context, 1)) { ref_res = 2; break; }
            const DynSource *s = &r->out->items[first_out + i];
            if (dyn_source_target_enabled(s) == 0) continue;
            DynScopeIndex locals = {0};
            if (cached->alias_count && !dyn_scope_build(&locals, s)) ref_res = 2;
            else ref_res += validate_source_refs(r, s, r->out->items + first_out,
                                                 cached->sources.count, directory,
                                                 cached->aliases, cached->targets,
                                                 cached->alias_count, &locals);
            dyn_scope_free(&locals);
          }
          if (ref_res) {
            pop_arena(&r->stack_count);
            return ref_res;
          }
          for (size_t a = 0; a < cached->alias_count; ++a) {
            const ModuleInterface *ti = mod_find_interface(r, cached->targets[a]);
            if (ti) cached->dep_iface_hashes[a] = ti->iface_hash;
          }
        }
        DynCachedModuleInfo info = {
            .dir = cached->directory,
            .aliases = (const char *const *)cached->aliases,
            .targets = (const char *const *)cached->targets,
            .import_paths = (const char *const *)cached->import_paths,
            .alias_count = cached->alias_count,
            .cached_ok = true,
            .abi = cached->abi,
            .has_abi = true};
        if (!dep_push_cached_mod(r, &info) ||
            !mod_push_arena(&r->str_arena, &r->visited, &r->visited_count,
                            &r->visited_capacity, directory)) {
          pop_arena(&r->stack_count);
          return 2;
        }
        pop_arena(&r->stack_count);
        return 0;
      }
    }
  }
  DepStat dir_stat = {0};
  bool have_dir_stat = (r->dep_cache && !provided && r->out &&
                        !r->context.no_cache && !r->context.fix_pass &&
                        !dep_test_moves_active() &&
                        !dep_dir_has_override(r->overrides, directory))
                           ? dep_stat_path(directory, &dir_stat)
                           : false;
  bool had_warning = false;
  DynSources owned = {0};
  const DynSources *sources = provided;
  Prefetched *ready = NULL;
  for (size_t i = 0; !sources && i < r->prefetched_count; ++i)
    if (!r->prefetched[i].taken && !r->prefetched[i].status &&
        !strcmp(r->prefetched[i].directory, directory))
      ready = &r->prefetched[i];
  if (ready) {
    owned = ready->sources;
    memset(&ready->sources, 0, sizeof(ready->sources));
    ready->taken = true;
    sources = &owned;
  }
  if (!sources) {
    int e = dyn_sources_load(&r->context, directory, &owned);
    if (e) {
      pop_arena(&r->stack_count);
      return e;
    }
    sources = &owned;
  } else if (r->overrides) {
    for (size_t i = 0; i < provided->count; ++i)
      if (!mod_append_source(&owned, &provided->items[i])) {
        dyn_sources_free(&owned);
        pop_arena(&r->stack_count);
        return 2;
      }
    sources = &owned;
  }
  if (r->overrides &&
      !apply_overrides(&r->context, &owned, r->overrides, directory)) {
    dyn_sources_free(&owned);
    pop_arena(&r->stack_count);
    return 2;
  }
  int result = 0;
  result = mod_extract_interface(r, directory, sources);
  char **aliases = NULL, **targets = NULL, **import_paths = NULL;
  size_t alias_count = 0, target_count = 0, import_path_count = 0;
  size_t alias_cap = 0, target_cap = 0, import_path_cap = 0;
  /* Resolved import paths, shared by every file whatever alias they use. */
  char **paths = NULL, **resolved = NULL;
  size_t path_count = 0, resolved_count = 0, path_cap = 0, resolved_cap = 0;
  char **file_aliases = NULL, **file_targets = NULL;
  size_t file_alias_cap = 0, file_target_cap = 0;
  ModStrChunk *local_arena = NULL;
  /* Imports of moved or removed modules: reported, then the rest of the
     module is still checked so every one of them and their members shows. */
  size_t gone_imports = 0;
  for (size_t si = 0; si < sources->count && !result; ++si) {
    if (!dyn_work_step(&r->context, 1)) { result = 2; break; }
    if (dyn_source_target_enabled(&sources->items[si]) == 0)
      continue;
    const DynSource *s = &sources->items[si];
    size_t file_alias_count = 0, file_target_count = 0;
    DynImports imports;
    if (!dyn_imports_open(&imports, s)) { result = 2; break; }
    DynImportView item;
    while (!result && dyn_imports_next(&imports, &item)) {
        char path_buf[512];
        bool path_heap = false;
        char *path = mod_import_copy_buf(item.path, item.path_length, path_buf, sizeof(path_buf), &path_heap);
        if (!path) {
          dyn_diagnostic_source("error", s, item.start, item.end, "incomplete import path");
          result = 1;
          break;
        }
        size_t cached = mod_alias_index(paths, path_count, path);
        char *owned_target = cached < path_count ? NULL : mod_resolve(r, directory, path);
        const char *target = cached < path_count ? resolved[cached] : owned_target;
        char alias_buf[256];
        bool alias_heap = false;
        char *alias = item.alias_node ? mod_import_copy_buf(item.alias, item.alias_length, alias_buf, sizeof(alias_buf), &alias_heap)
                                      : mod_path_basename_buf(path, alias_buf, sizeof(alias_buf), &alias_heap);
        if (!alias) {
          if (path_heap) free(path);
          free(owned_target);
          result = 2;
          break;
        }
        size_t existing = mod_alias_index(aliases, alias_count, alias);
        if (has(file_aliases, file_alias_count, alias) ||
            (existing < alias_count && target && strcmp(targets[existing], target))) {
          char message[512];
          snprintf(message, sizeof(message), "duplicate import alias '%s'",
                   alias);
          dyn_diagnostic_source("error", s, item.start, item.end, message);
          result = 1;
        } else if (!target || (cached == path_count && !mod_directory_present(path, target))) {
          char message[1024], storage[2048];
          RemovedModule gone;
          if (removed_module(path, &gone, storage, sizeof(storage))) {
            report_gone_module(r, directory, sources, s, &item, path, alias, &gone);
            ++gone_imports;
            size_t length = strlen(path);
            char *pseudo = malloc(sizeof(GONE_TARGET) + length);
            if (pseudo) {
              memcpy(pseudo, GONE_TARGET, sizeof(GONE_TARGET) - 1);
              memcpy(pseudo + sizeof(GONE_TARGET) - 1, path, length + 1);
            }
            if (!pseudo || !mod_push_arena(&local_arena, &file_aliases, &file_alias_count, &file_alias_cap, alias) ||
                (existing == alias_count &&
                 (!mod_push_arena(&r->str_arena, &aliases, &alias_count, &alias_cap, alias) ||
                  !mod_push_arena(&r->str_arena, &targets, &target_count, &target_cap, pseudo) ||
                  !mod_push_arena(&r->str_arena, &import_paths, &import_path_count, &import_path_cap, path))))
              result = 2;
            free(pseudo);
          } else {
          DynModuleSuggestions sug;
          if (dyn_sdk_suggest_modules(path, NULL, &sug) == 1) {
            snprintf(message, sizeof(message), "module '%s' not found; did you mean '%s'?",
                     path, sug.paths[0]);
            size_t at = (size_t)(item.path - s->text), end = at + item.path_length;
            bool quoted = at && end < s->length && s->text[at - 1] == '"' && s->text[end] == '"';
            if (quoted) dyn_diagnostic_fix(s, item.start, at, end, sug.paths[0], sug.exact);
          } else if (sug.count == 2) {
            snprintf(message, sizeof(message), "module '%s' not found; did you mean '%s' or '%s'?",
                     path, sug.paths[0], sug.paths[1]);
          } else if (sug.count >= 3) {
            snprintf(message, sizeof(message), "module '%s' not found; did you mean '%s', '%s', or '%s'?",
                     path, sug.paths[0], sug.paths[1], sug.paths[2]);
          } else if (dyn_sdk_path(path))
            snprintf(message, sizeof(message),
                     "module '%s' not found in the selected Dyn SDK; install a "
                     "matching SDK or set DYN_SDK to the SDK root containing "
                     "core/, heap/, std/ and vendor/", path);
          else
            snprintf(message, sizeof(message),
                     "import '%s' does not resolve inside project root", path);
          dyn_diagnostic_source("error", s, item.start, item.end, message);
          result = 1;
          }
        } else if (has(r->stack, r->stack_count, target)) {
          char message[2048] = "cyclic import: ";
          size_t at = strlen(message), first = 0;
          while (first < r->stack_count && strcmp(r->stack[first], target))
            ++first;
          for (size_t j = first; j <= r->stack_count && at < sizeof(message) - 1;
               ++j) {
            const char *item = j == r->stack_count ? target : r->stack[j];
            const char *base = strrchr(item, '/');
            int written = snprintf(message + at, sizeof(message) - at, "%s%s",
                                   base ? base + 1 : item,
                                   j == r->stack_count ? "" : " -> ");
            if (written < 0 || (size_t)written >= sizeof(message) - at)
              break;
            at += (size_t)written;
          }
          dyn_diagnostic_source("error", s, item.start, item.end, message);
          result = 1;
        } else {
          const char *vet_path, *vet_text; size_t vet_length, vet_at;
          dyn_source_position(s, item.start, &vet_path, &vet_text, &vet_length, &vet_at);
          /* Only vet asks whether this is the program's own code. */
          if (s->context.vet && vet_path && !dyn_path_in_library(vet_path) &&
              has(file_targets, file_target_count, target)) {
            char message[512];
            snprintf(
                message, sizeof(message),
                "module '%s' is imported more than once under different aliases",
                path);
            dyn_diagnostic_source("warning", s, item.start, item.end, message);
            had_warning = true;
            if (s->context.vet_findings) ++*s->context.vet_findings;
          }
          /* File declarations retain their diagnostics. Module bindings and
             dependency visits are shared across all files in the directory. */
          bool known_target = has(targets, target_count, target);
          if (!mod_push_arena(&local_arena, &file_aliases, &file_alias_count, &file_alias_cap, alias) ||
              !mod_push_arena(&local_arena, &file_targets, &file_target_count, &file_target_cap, target))
            result = 2;
          else if (existing == alias_count &&
                   (!mod_push_arena(&r->str_arena, &aliases, &alias_count, &alias_cap, alias) ||
                    !mod_push_arena(&r->str_arena, &targets, &target_count, &target_cap, target) ||
                    !mod_push_arena(&r->str_arena, &import_paths, &import_path_count, &import_path_cap, path)))
            result = 2;
          else if (cached == path_count &&
                   (!mod_push_arena(&local_arena, &paths, &path_count, &path_cap, path) ||
                    !mod_push_arena(&local_arena, &resolved, &resolved_count, &resolved_cap, target)))
            result = 2;
          else if (!known_target)
            result = visit(r, target, NULL);
        }
        if (path_heap) free(path);
        free(owned_target);
        if (alias_heap) free(alias);
    }
    if (imports.failed) result = 2;
    dyn_imports_close(&imports);
  }
  free(file_aliases); free(file_targets);
  free(paths); free(resolved);
  mod_str_free(local_arena);
  size_t first_out = r->out ? r->out->count : 0;
  for (size_t si = 0; si < sources->count && !result && (!r->defer_refs || gone_imports); ++si) {
    if (!dyn_work_step(&r->context, 1)) { result = 2; break; }
    if (dyn_source_target_enabled(&sources->items[si]) == 0)
      continue;
    const DynSource *s = &sources->items[si];
    DynScopeIndex locals = {0};
    if (alias_count && !dyn_scope_build(&locals, s)) result = 2;
    else result += validate_source_refs(r, s, sources->items, sources->count, directory, aliases,
                                targets, alias_count, &locals);
    dyn_scope_free(&locals);
  }
  if (!result && gone_imports) result = 1;
  if (r->out && sources == &owned && !result && owned.count) {
    /* Hand loaded sources over instead of copying their text and trees. */
    size_t need = r->out->count + owned.count;
    if (need > r->out_capacity) {
      size_t ncap = r->out_capacity ? r->out_capacity * 2 : 16;
      while (ncap < need) ncap *= 2;
      DynSource *grown = realloc(r->out->items, ncap * sizeof(*grown));
      if (!grown)
        result = 2;
      else {
        r->out->items = grown;
        r->out_capacity = ncap;
      }
    }
    if (!result) {
      memcpy(r->out->items + r->out->count, owned.items, owned.count * sizeof(*r->out->items));
      r->out->count += owned.count;
      owned.count = 0;
    }
  } else
    for (size_t i = 0; i < sources->count && !result; ++i)
      if (r->out && !append_source_cap(r->out, &r->out_capacity, &sources->items[i]))
        result = 2;
  if (!result && r->defer_refs) {
    if (r->deferred_count == r->deferred_capacity) {
      size_t ncap = r->deferred_capacity ? r->deferred_capacity * 2 : 32;
      DeferredRefs *grown = realloc(r->deferred, ncap * sizeof(*grown));
      if (!grown) result = 2;
      else {
        r->deferred = grown;
        r->deferred_capacity = ncap;
      }
    }
    char *owned_directory = !result ? mod_strdup(&r->str_arena, directory) : NULL;
    if (!result && !owned_directory) result = 2;
    if (!result) {
      r->deferred[r->deferred_count++] = (DeferredRefs){
          .directory = owned_directory, .aliases = aliases, .targets = targets,
          .import_paths = import_paths,
          .alias_count = alias_count, .first = first_out, .count = r->out->count - first_out,
          .arena_owned = true};
      aliases = targets = import_paths = NULL;
      alias_count = target_count = import_path_count = 0;
    }
  } else if (!result && !gone_imports && !had_warning && have_dir_stat && r->out) {
    if (r->pending_cache_count == r->pending_cache_capacity) {
      size_t ncap = r->pending_cache_capacity ? r->pending_cache_capacity * 2 : 32;
      PendingDepCache *grown = realloc(r->pending_cache, ncap * sizeof(*grown));
      if (grown) {
        r->pending_cache = grown;
        r->pending_cache_capacity = ncap;
      }
    }
    if (r->pending_cache_count < r->pending_cache_capacity) {
      char *owned_directory = mod_strdup(&r->str_arena, directory);
      if (owned_directory) {
        r->pending_cache[r->pending_cache_count++] = (PendingDepCache){
            .directory = owned_directory, .aliases = aliases, .targets = targets,
            .import_paths = import_paths, .alias_count = alias_count,
            .first = first_out, .count = r->out->count - first_out,
            .dir_dev = dir_stat.dev, .dir_ino = dir_stat.ino, .dir_size = dir_stat.size,
            .dir_mtime_sec = dir_stat.mtime_sec, .dir_mtime_nsec = dir_stat.mtime_nsec,
            .dir_ctime_sec = dir_stat.ctime_sec, .dir_ctime_nsec = dir_stat.ctime_nsec};
        aliases = targets = import_paths = NULL;
        alias_count = target_count = import_path_count = 0;
      }
    }
  }
  free(aliases);
  free(targets);
  free(import_paths);
  dyn_sources_free(&owned);
  if (!result && !mod_push_arena(&r->str_arena, &r->visited, &r->visited_count, &r->visited_capacity, directory))
    result = 2;
  pop_arena(&r->stack_count);
  return result;
}
#ifndef _WIN32
/* Directories load on a pool of workers as soon as an import names them,
   instead of level by level, so no level waits for its slowest directory.
   r->prefetched grows under the lock; its order does not matter because
   visit looks directories up by name. */
typedef struct {
  Resolver *resolver;
  size_t next, active;
  bool failed;
  pthread_mutex_t lock;
  pthread_cond_t changed;
} PrefetchQueue;
static bool prefetch_seen(const Resolver *r, const char *directory) {
  for (size_t i = 0; i < r->prefetched_count; ++i)
    if (!strcmp(r->prefetched[i].directory, directory))
      return true;
  return false;
}
/* Every import target of sources, resolved but not yet queued. Invalid
   imports are skipped here; visit reports them. */
static bool prefetch_targets(Resolver *r, const char *directory, const DynSources *sources,
                             char ***targets, size_t *target_count) {
  char **paths = NULL;
  size_t path_count = 0, path_cap = 0, target_cap = 0;
  ModStrChunk *local_arena = NULL;
  bool success = true;
  for (size_t si = 0; si < sources->count && success; ++si) {
    const DynSource *s = &sources->items[si];
    if (dyn_source_target_enabled(s) != 1 || !s->compact) continue;
    DynImports imports;
    if (!dyn_imports_open(&imports, s)) { success = false; break; }
    DynImportView item;
    bool ok = true;
    while (dyn_imports_next(&imports, &item)) {
      char path_buf[512];
      bool path_heap = false;
      char *path = mod_import_copy_buf(item.path, item.path_length, path_buf, sizeof(path_buf), &path_heap);
      if (path && has(paths, path_count, path)) { if (path_heap) free(path); continue; }
      if (path && !mod_push_arena(&local_arena, &paths, &path_count, &path_cap, path)) {
        if (path_heap) free(path);
        ok = false; break;
      }
      bool oom = !path && item.path_node;
      char *target = path ? resolve_checked(r, directory, path, &oom) : NULL;
      if (path_heap) free(path);
      if (oom) { free(target); ok = false; break; }
      if (target && dyn_path_is_directory(target) && !has(*targets, *target_count, target)) {
        if (*target_count == target_cap) {
          size_t ncap = target_cap ? target_cap * 2 : 16;
          char **grown = realloc(*targets, ncap * sizeof(*grown));
          if (!grown) { free(target); ok = false; break; }
          *targets = grown;
          target_cap = ncap;
        }
        (*targets)[(*target_count)++] = target;
      } else
        free(target);
    }
    if (imports.failed) ok = false;
    dyn_imports_close(&imports);
    success = ok;
  }
  free(paths);
  mod_str_free(local_arena);
  return success;
}
/* Queues the targets not seen yet; takes ownership of them. Hold the lock. */
static bool prefetch_queue(Resolver *r, char **targets, size_t count) {
  bool ok = true;
  for (size_t i = 0; i < count; ++i) {
    if (!ok || prefetch_seen(r, targets[i])) { free(targets[i]); continue; }
    if (r->prefetched_count == r->prefetched_capacity) {
      size_t ncap = r->prefetched_capacity ? r->prefetched_capacity * 2 : 32;
      Prefetched *grown = realloc(r->prefetched, ncap * sizeof(*grown));
      if (!grown) { free(targets[i]); ok = false; continue; }
      r->prefetched = grown;
      r->prefetched_capacity = ncap;
    }
    r->prefetched[r->prefetched_count++] = (Prefetched){.directory = targets[i]};
  }
  free(targets);
  return ok;
}
static void prefetch_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  PrefetchQueue *queue = raw;
  Resolver *r = queue->resolver;
  pthread_mutex_lock(&queue->lock);
  for (;;) {
    while (!queue->failed && queue->next >= r->prefetched_count && queue->active)
      pthread_cond_wait(&queue->changed, &queue->lock);
    if (queue->failed || queue->next >= r->prefetched_count) break;
    size_t i = queue->next++;
    const char *directory = r->prefetched[i].directory; /* the string never moves */
    ++queue->active;
    pthread_mutex_unlock(&queue->lock);
    DynSources sources = {0};
    int status = dyn_sources_load_quiet(&r->context, directory, &sources);
    char **targets = NULL;
    size_t target_count = 0;
    bool ok = status != 2 && (status || prefetch_targets(r, directory, &sources, &targets, &target_count));
    pthread_mutex_lock(&queue->lock);
    r->prefetched[i].sources = sources;
    r->prefetched[i].status = status;
    if (!ok) {
      for (size_t k = 0; k < target_count; ++k) free(targets[k]);
      free(targets);
      queue->failed = true;
    } else if (!prefetch_queue(r, targets, target_count))
      queue->failed = true;
    --queue->active;
    pthread_cond_broadcast(&queue->changed);
  }
  pthread_cond_broadcast(&queue->changed);
  pthread_mutex_unlock(&queue->lock);
}
/* Only allocation failure is an error: anything else is left for visit. */
static int prefetch(Resolver *r, const char *entry, const DynSources *root_sources) {
  if (r->overrides || r->context.work || r->context.syntax_cache)
    return 0;
  unsigned workers = dyn_pool_online();
  if (workers < 2)
    return 0;
  char **targets = NULL;
  size_t target_count = 0;
  if (!prefetch_targets(r, entry, root_sources, &targets, &target_count)) {
    for (size_t k = 0; k < target_count; ++k) free(targets[k]);
    free(targets);
    return 2;
  }
  if (!prefetch_queue(r, targets, target_count)) return 2;
  PrefetchQueue queue = {.resolver = r};
  pthread_mutex_init(&queue.lock, NULL);
  pthread_cond_init(&queue.changed, NULL);
  dyn_pool_run(prefetch_worker, &queue, workers);
  pthread_mutex_destroy(&queue.lock);
  pthread_cond_destroy(&queue.changed);
  return queue.failed ? 2 : 0;
}
#endif
static void prefetch_free(Resolver *r) {
  for (size_t i = 0; i < r->prefetched_count; ++i) {
    free(r->prefetched[i].directory);
    dyn_sources_free(&r->prefetched[i].sources);
  }
  free(r->prefetched);
}
/* Scope and reference checks for one source; diagnostics go to its context. */
int mod_check_refs(Resolver *r, const DeferredRefs *d, const DynSource *s,
                      DynScopeIndex *keep_locals, bool *kept) {
  if (kept) *kept = false;
  if (dyn_source_target_enabled(s) == 0)
    return 0;
  DynScopeIndex locals = {0};
  int result;
  if (d->alias_count && !dyn_scope_build(&locals, s)) result = -1;
  else result = validate_source_refs(r, s, r->out->items + d->first, d->count, d->directory, d->aliases,
                              d->targets, d->alias_count, &locals) ? 1 : 0;
  if (!result && keep_locals && d->alias_count) {
    *keep_locals = locals;
    if (kept) *kept = true;
  } else
    dyn_scope_free(&locals);
  return result;
}
#ifndef _WIN32
static void ignore_diagnostic(const char *severity, const char *path, unsigned line,
                              unsigned column, unsigned end_line, unsigned end_column,
                              const char *message, void *data) {
  (void)severity; (void)path; (void)line; (void)column;
  (void)end_line; (void)end_column; (void)message; (void)data;
}
typedef struct {
  Resolver *resolver;
  size_t *owners; /* Deferred record of each source in r->out. */
  int *status;
  DynScopeIndex *scopes;
  bool *scope_ready;
  size_t first, count; /* Sources r->out[first..first + count]. */
  atomic_size_t next;
} RefsWave;
static void refs_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  RefsWave *wave = raw;
  for (;;) {
    size_t i = atomic_fetch_add(&wave->next, 1);
    if (i >= wave->count)
      return;
    Resolver *r = wave->resolver;
    const DeferredRefs *d = &r->deferred[wave->owners[i]];
    DynSource quiet = r->out->items[wave->first + i];
    quiet.context.diagnostic = ignore_diagnostic;
    wave->status[i] = mod_check_refs(r, d, &quiet, wave->scopes ? &wave->scopes[i] : NULL,
                                 wave->scope_ready ? &wave->scope_ready[i] : NULL);
  }
}
#endif
/* Runs every deferred reference check. A parallel quiet pass finds the
   failures; only those run again, in module order, to report diagnostics, so
   output is the same as a serial run. */
static int check_deferred_refs(Resolver *r, DynScopeIndex **out_scopes, bool **out_ready,
                               size_t *out_first, size_t *out_count) {
  *out_scopes = NULL;
  *out_ready = NULL;
  *out_first = 0;
  *out_count = 0;
  if (!r->deferred_count)
    return 0;
  size_t first = r->deferred[0].first;
  size_t count = r->out->count - first;
  size_t *owners = malloc((count ? count : 1) * sizeof(*owners));
  int *status = calloc(count ? count : 1, sizeof(*status));
  DynScopeIndex *scopes = r->out ? calloc(count ? count : 1, sizeof(*scopes)) : NULL;
  bool *scope_ready = r->out ? calloc(count ? count : 1, sizeof(*scope_ready)) : NULL;
  if (!owners || !status || (r->out && (!scopes || !scope_ready))) {
    free(owners); free(status); free(scopes); free(scope_ready); return 2;
  }
  for (size_t d = 0; d < r->deferred_count; ++d)
    for (size_t i = 0; i < r->deferred[d].count; ++i)
      owners[r->deferred[d].first - first + i] = d;
#ifndef _WIN32
  RefsWave wave = {.resolver = r, .owners = owners, .status = status,
                   .scopes = scopes, .scope_ready = scope_ready, .first = first, .count = count};
  atomic_init(&wave.next, 0);
  unsigned workers = dyn_pool_online();
  if (workers > count) workers = (unsigned)count;
  dyn_pool_run(refs_worker, &wave, workers);
#else
  for (size_t i = 0; i < count; ++i) status[i] = 1;
#endif
  /* 1 for reported errors, as visit returned; 2 only for allocation failure. */
  int result = 0;
  for (size_t i = 0; i < count; ++i)
    if (status[i] < 0)
      result = 2; /* Allocation failed in the quiet pass; a retry may not. */
    else if (status[i]) {
      int checked = mod_check_refs(r, &r->deferred[owners[i]], &r->out->items[first + i], NULL, NULL);
      if (checked < 0) result = 2;
      else if (checked && result != 2) result = 1;
      /* The quiet pass failed for a reason the retry did not reproduce, such
         as an allocation failure, which validate_refs reports as an error. */
      else if (!checked) result = 2;
    }
  free(owners);
  free(status);
  if (!result && scopes) {
    *out_scopes = scopes;
    *out_ready = scope_ready;
    *out_first = first;
    *out_count = count;
  } else {
    if (scopes) {
      for (size_t i = 0; i < count; ++i) dyn_scope_free(&scopes[i]);
      free(scopes);
    }
    free(scope_ready);
  }
  return result;
}
void mod_free_deferred_refs(Resolver *r) {
  for (size_t d = 0; d < r->deferred_count; ++d) {
    if (!r->deferred[d].arena_owned) {
      for (size_t i = 0; i < r->deferred[d].alias_count; ++i) {
        free(r->deferred[d].aliases[i]);
        free(r->deferred[d].targets[i]);
        if (r->deferred[d].import_paths) free(r->deferred[d].import_paths[i]);
      }
      free(r->deferred[d].directory);
    }
    free(r->deferred[d].aliases);
    free(r->deferred[d].targets);
    free(r->deferred[d].import_paths);
  }
  free(r->deferred);
  r->deferred = NULL;
  r->deferred_count = r->deferred_capacity = 0;
}
static bool single_source_has_no_uses(const DynSource *s) {
  if (dyn_source_target_enabled(s) == 0) return true;
  const ExpSnapshotTree *tree = dyn_compact_tree(s);
  if (!tree || tree->root == UINT32_MAX) return false;
  for (uint32_t d = tree->nodes[tree->root].first; d != UINT32_MAX; d = tree->nodes[d].next) {
    uint32_t k = tree->nodes[d].kind;
    if (k == SRC_USE) return false;
    if (k == SRC_DECLARATION) {
      uint32_t c = tree->nodes[d].first;
      if (c != UINT32_MAX && tree->nodes[c].kind == SRC_USE) return false;
    }
  }
  for (uint32_t i = 0; i < tree->count; ++i) {
    const ExpNode *n = &tree->nodes[i];
    if (n->kind == EXP_NAME &&
        compact_reserved_vector_name(s->text + n->start, n->end - n->start))
      return false;
  }
  return true;
}
static int load(const char *project_root, const DynSources *root_sources,
                const DynSources *overrides, DynModuleDepCache *dep_cache,
                DynSources *out) {
  if (out)
    memset(out, 0, sizeof(*out));
  if (out && !overrides && root_sources->count == 1 &&
      !root_sources->items[0].context.work && !root_sources->items[0].context.syntax_cache &&
      single_source_has_no_uses(&root_sources->items[0])) {
    /* Fast path for standalone single-file programs with zero imports:
       check only whether a dyn.project manifest exists in project_root
       (which may carry syntax diagnostics); otherwise skip workspace walk,
       interface extraction, and module rewriting completely. */
    char stack_mp[4096];
    bool mp_heap = false;
    char *mp = mod_path_join_buf(project_root, "dyn.project", stack_mp, sizeof(stack_mp), &mp_heap);
    bool has_proj = mp && access(mp, F_OK) == 0;
    if (mp_heap) free(mp);
    if (!has_proj) {
      if (!mod_append_source(out, &root_sources->items[0])) {
        dyn_sources_free(out);
        return 2;
      }
      return 0;
    }
  }
  char *entry = realpath(project_root, NULL);
  if (!entry)
    return 1;
  char *root = find_workspace_root(entry);
  if (!root) {
    free(entry);
    return 2;
  }
  Resolver r = {.root = root, .entry = entry, .out = out, .overrides = overrides,
                .dep_cache = dep_cache};
  if (root_sources->count)
    r.context = root_sources->items[0].context;
  else if (overrides && overrides->count)
    r.context = overrides->items[0].context;
  int result = load_manifest(&r);
#ifndef _WIN32
  char mod_cache_path[4096] = {0};
  uint64_t mod_cache_key = 0;
  bool use_mod_cache = !result && mod_mc_enabled(&r, out, overrides) &&
                       mod_mc_cache_path(&r, root_sources, &mod_cache_key, mod_cache_path, sizeof(mod_cache_path));
  bool served_from_cache = false;
  if (use_mod_cache) {
    int mc_rc = mod_mc_try_load(&r, root_sources, out, mod_cache_path, mod_cache_key);
    if (mc_rc >= 0) {
      result = mc_rc;
      served_from_cache = true;
    }
  }
  if (!served_from_cache) {
    if (!result && out)
      result = prefetch(&r, entry, root_sources);
    r.defer_refs = out && !overrides && !r.context.work && !r.context.syntax_cache;
#endif
    if (!result)
      result = visit(&r, entry, root_sources);
    prefetch_free(&r);
    DynScopeIndex *scopes = NULL;
    bool *scope_ready = NULL;
    size_t scope_first = 0, scope_count = 0;
    if (!result)
      result = check_deferred_refs(&r, &scopes, &scope_ready, &scope_first, &scope_count);
    if (!result && out)
      result = dyn_module_rewrite_project_cached(entry, out, scopes, scope_ready,
                                                 scope_first, scope_count,
                                                 r.cached_mods, r.cached_mod_count);
    if (scopes) {
      for (size_t i = 0; i < scope_count; ++i)
        dyn_scope_free(&scopes[i]);
      free(scopes);
    }
    free(scope_ready);
    if (!result && out && r.dep_cache && r.pending_cache_count)
      dep_cache_commit(&r, out);
#ifndef _WIN32
    if (!result && use_mod_cache)
      mod_mc_store(&r, root_sources, out, mod_cache_path, mod_cache_key);
  }
#endif
  for (size_t pi = 0; pi < r.pending_cache_count; ++pi) {
    free(r.pending_cache[pi].aliases);
    free(r.pending_cache[pi].targets);
    free(r.pending_cache[pi].import_paths);
  }
  free(r.pending_cache);
  free(r.cached_mods);
  mod_free_deferred_refs(&r);
  free(r.visited);
  free(r.stack);
  mod_str_free(r.str_arena);
  for (size_t i = 0; i < r.dependency_count; ++i) {
    free(r.dependency_names[i]);
    free(r.dependency_roots[i]);
  }
  free(r.dependency_names);
  free(r.dependency_roots);
  for (size_t i = 0; i < r.interface_count; ++i) {
    mod_free_interface(&r.interfaces[i]);
  }
  free(r.interfaces);
  free(r.interface_buckets);
  free(root);
  free(entry);
  if (result && out)
    dyn_sources_free(out);
  return result;
}
int dyn_module_validate_imports(const char *root, const DynSources *sources) {
  return load(root, sources, NULL, NULL, NULL);
}
int dyn_module_load_project(const char *root, const DynSources *sources,
                            DynSources *out) {
  return load(root, sources, NULL, NULL, out);
}
int dyn_module_load_project_overlay(const char *root, const DynSources *sources,
                                    const DynSources *overrides,
                                    DynSources *out) {
  return load(root, sources, overrides, NULL, out);
}
int dyn_module_load_project_overlay_cached(const char *root, const DynSources *sources,
                                           const DynSources *overrides,
                                           DynModuleDepCache *dep_cache,
                                           DynSources *out) {
  return load(root, sources, overrides, dep_cache, out);
}
