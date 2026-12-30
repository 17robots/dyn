#ifndef DYN_MODULE_INTERNAL_H
#define DYN_MODULE_INTERNAL_H

#include "dyn.h"
#include "dyn_pool.h"
#include "dyn_scope.h"
#include "dyn_compact.h"
#include "dyn_imports.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  char *name;
  size_t name_len;
  bool is_public;
  size_t order;
} InterfaceDecl;
typedef struct {
  char *directory;
  char *name_pool;
  InterfaceDecl *decls;
  uint32_t *decl_buckets;
  size_t decl_count, decl_capacity, decl_bucket_mask;
  uint64_t iface_hash;
} ModuleInterface;
typedef struct ModStrChunk {
  struct ModStrChunk *next;
  size_t used, size;
  char data[];
} ModStrChunk;
typedef struct DeferredRefs {
  char *directory;
  char **aliases, **targets, **import_paths;
  size_t alias_count, first, count; /* Sources r->out[first..first + count]. */
  bool arena_owned;
} DeferredRefs;
typedef struct Prefetched {
  char *directory;
  DynSources sources;
  int status;
  bool taken;
} Prefetched;
typedef struct PendingDepCache {
  char *directory;
  char **aliases, **targets, **import_paths;
  size_t alias_count, first, count;
  uint64_t dir_dev, dir_ino, dir_size;
  int64_t dir_mtime_sec, dir_mtime_nsec, dir_ctime_sec, dir_ctime_nsec;
} PendingDepCache;
typedef struct {
  char **visited;
  size_t visited_count, visited_capacity;
  char **stack;
  size_t stack_count, stack_capacity;
  char *root;
  char *entry;
  char **dependency_names;
  char **dependency_roots;
  size_t dependency_count;
  uint64_t manifest_hash;
  DynContext context;
  DynSources *out;
  size_t out_capacity;
  const DynSources *overrides;
  DynModuleDepCache *dep_cache;
  DynCachedModuleInfo *cached_mods;
  size_t cached_mod_count, cached_mod_capacity;
  PendingDepCache *pending_cache;
  size_t pending_cache_count, pending_cache_capacity;
  ModuleInterface *interfaces;
  size_t interface_count, interface_capacity;
  size_t *interface_buckets; /* Open addressing; SIZE_MAX marks empty. */
  size_t interface_bucket_count;
  struct Prefetched *prefetched;
  size_t prefetched_count, prefetched_capacity;
  bool defer_refs;
  struct DeferredRefs *deferred;
  size_t deferred_count, deferred_capacity;
  ModStrChunk *str_arena;
} Resolver;

void mod_str_free(ModStrChunk *c);
bool mod_push_arena(ModStrChunk **arena, char ***v, size_t *n, size_t *cap, const char *s);
bool mod_append_source(DynSources *out, const DynSource *s);
char *mod_resolve(Resolver *r, const char *current, const char *path);
ModuleInterface *mod_find_interface(Resolver *r, const char *directory);
bool mod_index_interfaces(Resolver *r);
void mod_free_interface(ModuleInterface *value);
bool mod_interface_index_decls(ModuleInterface *value);
int mod_extract_interface(Resolver *r, const char *directory, const DynSources *sources);
size_t mod_alias_index(char **aliases, size_t count, const char *name);
bool mod_directory_present(const char *path, const char *target);
int mod_check_refs(Resolver *r, const DeferredRefs *d, const DynSource *s,
                   DynScopeIndex *keep_locals, bool *kept);
void mod_free_deferred_refs(Resolver *r);

bool mod_mc_enabled(const Resolver *r, const DynSources *out, const DynSources *overrides);
bool mod_mc_cache_path(const Resolver *r, const DynSources *root_sources,
                       uint64_t *out_config_key, char *path, size_t cap);
void mod_mc_store(const Resolver *r, const DynSources *root_sources, const DynSources *out,
                  const char *cache_path, uint64_t config_key);
int mod_mc_try_load(Resolver *r, const DynSources *root_sources, DynSources *out,
                    const char *cache_path, uint64_t config_key);

#endif
