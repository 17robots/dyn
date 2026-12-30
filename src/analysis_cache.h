#ifndef DYN_ANALYSIS_CACHE_H
#define DYN_ANALYSIS_CACHE_H
#include "frontend.h"

typedef struct {
  const char *path, *text;
  size_t length;
  uint64_t version,
      content_hash; /* Hash cached by the buffer owner per revision. */
} DynAnalysisInput;
typedef struct {
  char severity[8], path[4096], message[256];
  unsigned line, column, end_line, end_column;
  /* The diagnostic's fix, in its own file, when has_fix. */
  bool has_fix, fix_certain;
  unsigned fix_line, fix_column, fix_end_line, fix_end_column;
  char replacement[256];
  /* The fix's second edit, when has_also. */
  bool has_also;
  unsigned also_line, also_column, also_end_line, also_end_column;
  char also[256];
} DynAnalysisDiagnostic;
typedef struct {
  DynAnalysisDiagnostic *items;
  size_t count, capacity;
  bool allocation_failed;
} DynAnalysisDiagnostics;
uint64_t dyn_analysis_text_hash(const char *, size_t);
typedef struct {
  DynSource source;
  DynAstProgram ast;
  DynAnalysisResult result;
  size_t references;
  DynAnalysisDiagnostics diagnostics;
} DynAnalysisSnapshot;
typedef struct DynAnalysisCacheEntry DynAnalysisCacheEntry;
typedef struct DynModuleSnapshotEntry DynModuleSnapshotEntry;
typedef struct DynModuleBinding DynModuleBinding;
typedef struct DynInterfaceCacheEntry DynInterfaceCacheEntry;
struct DynModuleDepCache;
enum {
  DYN_ANALYSIS_MODULE_ENTRIES = 512,
  DYN_ANALYSIS_MODULE_BYTES = 128u * 1024u * 1024u,
  DYN_ANALYSIS_INTERFACE_ENTRIES = 512,
  DYN_ANALYSIS_INTERFACE_BYTES = 32u * 1024u * 1024u,
  DYN_ANALYSIS_INTERFACE_BUCKETS = 512
};
typedef struct {
  DynAnalysisCacheEntry *entries;
  DynModuleSnapshotEntry *modules;
  DynModuleBinding *bindings;
  DynSyntaxCache syntax;
  DynInterfaceCacheEntry *interfaces, *interface_tail;
  DynInterfaceCacheEntry *interface_buckets[DYN_ANALYSIS_INTERFACE_BUCKETS];
  size_t interface_count, interface_bytes;
  size_t interface_entry_limit, interface_byte_limit;
  uint64_t interface_hits, interface_misses;
  size_t count, retained_bytes;
  uint64_t clock, hits, misses;
  size_t module_count, module_bytes;
  size_t module_entry_limit, module_byte_limit;
  uint64_t module_hits, module_misses;
  size_t binding_count;
  struct DynModuleDepCache *dep_cache;
  void (*dep_cache_free)(struct DynModuleDepCache *);
} DynAnalysisCache;
/* Canonical interface payloads keyed by exact rewritten source bytes, ordered
   paths, and target. Returned payloads are owned by the caller. */
bool dyn_analysis_interface_get(DynAnalysisCache *, const DynSources *, DynInterface *);
void dyn_analysis_interface_put(DynAnalysisCache *, const DynSources *, const DynInterface *);
/* Exact composed module text and source maps. Disk validation and overlays are
   applied before composing the input, independent of watcher notifications. */
DynAnalysisSnapshot *dyn_analysis_module_get(DynAnalysisCache *, const DynSource *);
DynAnalysisSnapshot *dyn_analysis_module_put(DynAnalysisCache *, DynSource *,
                                             DynAstProgram *, DynAnalysisResult);
/* Fingerprint-validated lookup of a retained modular snapshot by (root, module),
   avoiding repeated project walks on consecutive interactive LSP requests. */
DynAnalysisSnapshot *dyn_analysis_module_fast_get(DynAnalysisCache *,
                                                  const char *root,
                                                  const char *module_path,
                                                  const DynAnalysisInput *,
                                                  size_t);
void dyn_analysis_module_bind(DynAnalysisCache *, const char *root,
                              const char *module_path,
                              const DynSources *dependencies,
                              const DynAnalysisInput *, size_t,
                              DynAnalysisSnapshot *);
bool dyn_analysis_cache_has_root(const DynAnalysisCache *, const char *root);
/* Retained immutable snapshots survive eviction and cache destruction. */
DynAnalysisSnapshot *dyn_analysis_cache_get(DynAnalysisCache *,
                                            const char *root,
                                            const DynAnalysisInput *, size_t);
/* On success, moves source/ast into the cache and returns a retained snapshot.
   On allocation failure inputs remain owned by the caller. */
DynAnalysisSnapshot *
dyn_analysis_cache_put(DynAnalysisCache *, const char *root,
                       const DynSources *dependencies, const DynAnalysisInput *,
                       size_t, DynSource *, DynAstProgram *, DynAnalysisResult,
                       const DynAnalysisDiagnostics *);
void dyn_analysis_snapshot_release(DynAnalysisSnapshot *);
void dyn_analysis_cache_clear(DynAnalysisCache *);
#endif
