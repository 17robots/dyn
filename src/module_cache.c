#define _POSIX_C_SOURCE 200809L
#include "module_internal.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef _WIN32
#include <pthread.h>
#include <stdatomic.h>
#endif

/* Per-project incremental frontend module cache (`ModCache`).
   Stores validated, rewritten `DynSource` payloads (rewritten text, original
   text, spans, compact `ExpNode[]`, module interfaces, and resolved imports)
   in a single mmap'd binary file under `<dyn_cache_dir>/mod/`.

   On warm builds:
   - 0 changed modules: parallel `stat()` verification + parallel restore
     skips all file I/O, lexing, parsing, scope building, ref checking, and
     identifier rewriting (~10-15x faster `load`).
   - 1..4 changed modules (whose imports and exported interface names did not
     change): restores all unchanged modules directly from mmap, and only
     parses, validates, and rewrites the dirty module(s).
   - Manifest/dir-entry/import/interface changes: cleanly falls back to full
     `load()` and atomically refreshes the cache file. */

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "dyn_cache_dir.h"
#include "syntax_depth.h"

#define MOD_CACHE_MAGIC UINT64_C(0x44594e4d4f443036) /* "DYNMOD06" */

enum {
  MOD_FILE_COMPACT_VALIDATED = 1u << 1,
  MOD_FILE_COMPACT_ONLY = 1u << 2,
  MOD_FILE_COMPACT_REFLECTION = 1u << 3,
  MOD_FILE_NEEDS_REFLECTION = 1u << 4,
  MOD_FILE_NO_RACE_CHECK = 1u << 5,
  MOD_FILE_HAS_COMPACT = 1u << 6,
  MOD_FILE_RAW = 1u << 7
};

typedef struct {
  int64_t mtime_sec;
  int64_t mtime_nsec;
  int64_t ctime_sec;
  int64_t ctime_nsec;
  uint64_t ino;
  uint64_t size;
  uint32_t exists;
  uint32_t path_off;
} ModCacheStat;

typedef struct {
  uint64_t magic;
  uint64_t config_key;
  int64_t write_sec; /* CLOCK_REALTIME when written; guards racy-mtime checks. */
  uint32_t module_count;
  uint32_t source_count;
  uint32_t manifest_count;
  uint32_t table_module_count;
  uint32_t table_alias_count;
  uint32_t reserved;
  uint64_t strings_off;
  uint64_t strings_size;
  uint64_t manifests_off;
  uint64_t modules_off;
  uint64_t decls_off;
  uint64_t aliases_off;
  uint64_t table_modules_off;
  uint64_t table_aliases_off;
  uint64_t files_off;
  uint64_t payload_off;
} ModCacheHeader;

typedef struct {
  uint32_t dir_off;
  uint32_t symbol_path_off;
  uint32_t alias_first;
  uint32_t alias_count;
  uint64_t owner_hash;
  uint32_t is_root;
  uint32_t reserved;
} ModCacheTableMod;

typedef struct {
  uint32_t name_off;
  uint32_t target_module_id;
} ModCacheTableAlias;

typedef struct {
  uint32_t dir_off;
  int64_t dir_mtime_sec;
  int64_t dir_mtime_nsec;
  uint64_t dir_ino;
  uint32_t first_source;
  uint32_t source_count;
  uint32_t decl_first;
  uint32_t decl_count;
  uint32_t alias_first;
  uint32_t alias_count;
  uint32_t is_root;
  uint32_t imported_by_other;
  uint64_t interface_hash;
  uint64_t imports_hash;
} ModCacheModule;

typedef struct {
  uint32_t name_off;
  uint32_t is_public;
} ModCacheDecl;

typedef struct {
  uint32_t alias_off;
  uint32_t target_off;
  uint32_t import_path_off;
  uint32_t reserved;
} ModCacheAlias;

typedef struct {
  uint32_t path_off;
  uint32_t flags;
  int32_t target_state;
  uint32_t root_node;
  uint32_t compact_root_start;
  uint32_t compact_root_end;
  int64_t mtime_sec;
  int64_t mtime_nsec;
  int64_t ctime_sec;
  int64_t ctime_nsec;
  uint64_t file_ino;
  uint64_t file_size;
  uint64_t raw_hash;
  uint64_t text_off;
  uint64_t text_len;
  uint32_t node_count;
  uint32_t module_id;
  uint64_t nodes_off;
  uint64_t dep_off;
  uint32_t dep_count;
  uint32_t reserved;
  uint64_t dependency_hash;
} ModCacheFile;

static uint64_t mc_hash_bytes(uint64_t h, const void *data, size_t n) {
  const unsigned char *p = data;
  while (n >= 8) {
    uint64_t w;
    memcpy(&w, p, 8);
    h = (h ^ w) * UINT64_C(0x9e3779b97f4a7c15);
    h ^= h >> 31;
    p += 8;
    n -= 8;
  }
  if (n) {
    uint64_t tail = 0;
    memcpy(&tail, p, n);
    h = (h ^ tail ^ ((uint64_t)n << 56)) * UINT64_C(0x9e3779b97f4a7c15);
    h ^= h >> 31;
  }
  return h ? h : 1;
}

static uint64_t mc_hash_u64(uint64_t h, uint64_t v) {
  h = (h ^ v) * UINT64_C(0x9e3779b97f4a7c15);
  h ^= h >> 31;
  return h ? h : 1;
}

static uint64_t mc_hash_str(uint64_t h, const char *s) {
  if (!s) return mc_hash_u64(h, UINT64_C(0xdeadbeef));
  size_t n = strlen(s);
  h = mc_hash_u64(h, n);
  return mc_hash_bytes(h, s, n);
}

static uint64_t mc_interface_hash(const ModuleInterface *mi) {
  uint64_t h = UINT64_C(1469598103934665603);
  if (!mi) return h;
  h = mc_hash_u64(h, mi->decl_count);
  for (size_t i = 0; i < mi->decl_count; ++i) {
    h = mc_hash_str(h, mi->decls[i].name);
    h = mc_hash_u64(h, mi->decls[i].is_public ? 1u : 0u);
  }
  return h;
}

static uint64_t mc_imports_hash(char *const *aliases, char *const *targets,
                                char *const *paths, size_t count) {
  uint64_t h = UINT64_C(0x517cc1b727220a95);
  h = mc_hash_u64(h, count);
  for (size_t i = 0; i < count; ++i) {
    h = mc_hash_str(h, aliases[i]);
    h = mc_hash_str(h, targets[i]);
    h = mc_hash_str(h, paths ? paths[i] : "");
  }
  return h;
}

bool mod_mc_enabled(const Resolver *r, const DynSources *out, const DynSources *overrides) {
  if (!out || overrides || r->context.no_cache || r->context.work ||
      r->context.syntax_cache || r->context.vet || r->context.fix_pass ||
      r->context.runtime_support || !r->context.compiler_hash)
    return false;
  const char *no_mc = getenv("DYN_NO_MOD_CACHE");
  if (no_mc && *no_mc && strcmp(no_mc, "0")) return false;
  const char *test_moves = getenv("DYN_TEST_MOVES");
  if (test_moves && *test_moves) return false;
  return true;
}

bool mod_mc_cache_path(const Resolver *r, const DynSources *root_sources,
                          uint64_t *out_config_key, char *path, size_t cap) {
  char root_dir[4000];
  if (!dyn_cache_dir_resolve(root_dir, sizeof(root_dir))) return false;
  char mod_dir[4040];
  int dn = snprintf(mod_dir, sizeof(mod_dir), "%s/mod", root_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(mod_dir)) return false;
  if (mkdir(mod_dir, 0777) && errno != EEXIST) return false;

  const DynTarget *target = dyn_context_target(&r->context);
  uint64_t cfg = UINT64_C(1469598103934665603);
  cfg = mc_hash_u64(cfg, MOD_CACHE_MAGIC);
  cfg = mc_hash_u64(cfg, r->context.compiler_hash);
  cfg = mc_hash_str(cfg, DYN_FRONTEND_VERSION);
  cfg = mc_hash_str(cfg, target ? target->name : "");
  uint64_t target_flags = target ? ((target->no_float ? 1u : 0u) | (target->supervisor ? 2u : 0u) |
                                    (target->race ? 4u : 0u)) : 0u;
  cfg = mc_hash_u64(cfg, target_flags);
  cfg = mc_hash_u64(cfg, r->context.include_tests ? 1u : 0u);
  cfg = mc_hash_str(cfg, r->entry);
  cfg = mc_hash_str(cfg, r->root);
  const char *sdk = getenv("DYN_SDK");
  cfg = mc_hash_str(cfg, sdk ? sdk : "");
  /* Distinguish single-file or test-harness runs from plain directory builds. */
  cfg = mc_hash_u64(cfg, root_sources ? root_sources->count : 0);
  if (root_sources && root_sources->count) {
    cfg = mc_hash_str(cfg, root_sources->items[0].path);
    cfg = mc_hash_str(cfg, root_sources->items[root_sources->count - 1].path);
  }
  *out_config_key = cfg;
  int n = snprintf(path, cap, "%s/%016llx.dynmod", mod_dir, (unsigned long long)cfg);
  return n > 0 && (size_t)n < cap;
}

static bool mc_stat_file(const char *path, ModCacheStat *out) {
  struct stat st;
  if (stat(path, &st) == 0) {
    out->exists = 1;
    out->size = (uint64_t)st.st_size;
    out->ino = (uint64_t)st.st_ino;
#ifdef __APPLE__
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
  out->exists = 0;
  out->size = 0;
  out->ino = 0;
  out->mtime_sec = 0;
  out->mtime_nsec = 0;
  out->ctime_sec = 0;
  out->ctime_nsec = 0;
  return false;
}

static bool mc_stat_dir_mtime(const char *path, int64_t *sec, int64_t *nsec, uint64_t *ino) {
  struct stat st;
  if (stat(path, &st) != 0) return false;
  *ino = (uint64_t)st.st_ino;
#ifdef __APPLE__
  *sec = (int64_t)st.st_mtimespec.tv_sec;
  *nsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
  *sec = (int64_t)st.st_mtim.tv_sec;
  *nsec = (int64_t)st.st_mtim.tv_nsec;
#endif
  return true;
}

static bool mc_hash_disk_file(const char *path, uint64_t *out_hash) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  unsigned char buf[16384];
  uint64_t h = UINT64_C(1469598103934665603);
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return false;
    }
    if (n == 0) break;
    h = mc_hash_bytes(h, buf, (size_t)n);
  }
  close(fd);
  *out_hash = h;
  return true;
}

typedef struct {
  char *data;
  size_t len, cap;
  bool failed;
} McStrBuf;

static uint32_t mc_str_add(McStrBuf *sb, const char *s) {
  if (sb->failed) return 0;
  if (!s) s = "";
  size_t n = strlen(s) + 1;
  if (sb->len + n > sb->cap) {
    size_t ncap = sb->cap ? sb->cap * 2 : 8192;
    while (ncap < sb->len + n) ncap *= 2;
    char *g = realloc(sb->data, ncap);
    if (!g) { sb->failed = true; return 0; }
    sb->data = g;
    sb->cap = ncap;
  }
  uint32_t off = (uint32_t)sb->len;
  memcpy(sb->data + sb->len, s, n);
  sb->len += n;
  return off;
}

static const char *mc_str_get(const unsigned char *mapped, uint64_t strings_off,
                              uint64_t strings_size, uint32_t off) {
  if ((uint64_t)off >= strings_size) return NULL;
  const char *s = (const char *)(mapped + strings_off + off);
  if (!memchr(s, 0, (size_t)(strings_size - off))) return NULL;
  return s;
}

/* Reconstruct one DynSource by pread'ing payload straight into heap buffers
   (avoids mapping the entire ~18 MiB payload into RSS alongside heap copies). */
static bool mc_pread_all(int fd, void *buf, size_t len, uint64_t off) {
  unsigned char *p = buf;
  size_t done = 0;
  while (done < len) {
    ssize_t n = pread(fd, p + done, len - done, (off_t)(off + done));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    done += (size_t)n;
  }
  return true;
}

_Static_assert((unsigned)EXP_KIND_LAST < (unsigned)SRC_FILE, "ExpKind overlaps ExpSourceKind");
_Static_assert((unsigned)SRC_KIND_LAST <= UINT16_MAX, "ExpSourceKind exceeds uint16_t");
_Static_assert((unsigned)EXP_TYPE_FROM_ID <= (unsigned)EXP_KIND_LAST, "EXP_TYPE_FROM_ID out of range");
_Static_assert((unsigned)SRC_RAW <= (unsigned)SRC_KIND_LAST, "SRC_RAW out of range");

static bool mc_kind_valid(uint16_t kind) {
  return kind <= EXP_KIND_LAST || (kind >= SRC_FILE && kind <= SRC_KIND_LAST);
}

static bool mc_restore_source(int fd, const unsigned char *meta, size_t file_size,
                              const ModCacheHeader *hdr, const ModCacheFile *mf,
                              const DynContext *context, bool restore_deps,
                              DynSource *dst) {
  memset(dst, 0, sizeof(*dst));
  const char *path = mc_str_get(meta, hdr->strings_off, hdr->strings_size, mf->path_off);
  if (!path) return false;
  if (mf->text_off > file_size || mf->text_len > file_size - mf->text_off ||
      mf->text_len >= UINT32_MAX) return false;
  if (hdr->table_module_count && mf->module_id >= hdr->table_module_count) return false;
  if (mf->flags & MOD_FILE_HAS_COMPACT) {
    if (!mf->node_count || mf->root_node >= mf->node_count ||
        mf->compact_root_start > mf->compact_root_end ||
        mf->compact_root_end > mf->text_len ||
        mf->nodes_off > file_size ||
        mf->node_count > (file_size - mf->nodes_off) / sizeof(ExpNode)) return false;
  }
  size_t nodes_bytes = (size_t)mf->node_count * sizeof(ExpNode);
  if (restore_deps && mf->dep_count &&
      (mf->dep_off > file_size ||
       mf->dep_count > (file_size - mf->dep_off) / sizeof(size_t)))
    return false;
  size_t deps_bytes = (size_t)mf->dep_count * sizeof(size_t);

  dst->path = strdup(path);
  dst->text = malloc((size_t)mf->text_len + 1);
  if (!dst->path || !dst->text) { dyn_source_free(dst); return false; }
  if (mf->text_len && !mc_pread_all(fd, dst->text, (size_t)mf->text_len, mf->text_off)) {
    dyn_source_free(dst); return false;
  }
  dst->text[mf->text_len] = 0;
  dst->length = (size_t)mf->text_len;
  dst->module_id = mf->module_id;

  if (mf->flags & MOD_FILE_HAS_COMPACT) {
    ExpNode *nodes = malloc(nodes_bytes);
    if (!nodes) { dyn_source_free(dst); return false; }
    if (!mc_pread_all(fd, nodes, nodes_bytes, mf->nodes_off)) {
      free(nodes); dyn_source_free(dst); return false;
    }
    for (uint32_t i = 0; i < mf->node_count; ++i) {
      const ExpNode *nd = &nodes[i];
      if (!mc_kind_valid(nd->kind) ||
          nd->start > nd->end || nd->end > dst->length ||
          (nd->first != UINT32_MAX && nd->first >= mf->node_count) ||
          (nd->next != UINT32_MAX && nd->next >= mf->node_count) ||
          (nd->parent != UINT32_MAX && nd->parent >= mf->node_count) ||
          (nd->operator_length && (nd->operator_start > dst->length ||
                                   nd->operator_length > dst->length - nd->operator_start))) {
        free(nodes); dyn_source_free(dst); return false;
      }
    }
    dst->compact = exp_snapshot_adopt_notext(dst->length, nodes, mf->node_count, mf->root_node);
    if (!dst->compact || !exp_depth_certified(exp_snapshot_tree(dst->compact), DYN_SYNTAX_DEPTH_LIMIT)) {
      dyn_source_free(dst); return false;
    }
  }
  if (restore_deps && mf->dep_count) {
    dst->dependency_sources = malloc(deps_bytes);
    if (!dst->dependency_sources) { dyn_source_free(dst); return false; }
    if (!mc_pread_all(fd, dst->dependency_sources, deps_bytes, mf->dep_off)) {
      dyn_source_free(dst); return false;
    }
    dst->dependency_count = mf->dep_count;
    for (uint32_t i = 0; i < mf->dep_count; ++i) {
      if (dst->dependency_sources[i] >= hdr->source_count) {
        dyn_source_free(dst); return false;
      }
    }
    dst->dependency_hash = mf->dependency_hash;
  }
  dst->compact_root_start = mf->compact_root_start;
  dst->compact_root_end = mf->compact_root_end;
  dst->compact_validated = (mf->flags & MOD_FILE_COMPACT_VALIDATED) != 0;
  dst->compact_only = (mf->flags & MOD_FILE_COMPACT_ONLY) != 0;
  dst->compact_reflection = (mf->flags & MOD_FILE_COMPACT_REFLECTION) != 0;
  dst->needs_reflection = (mf->flags & MOD_FILE_NEEDS_REFLECTION) != 0;
  dst->no_race_check = (mf->flags & MOD_FILE_NO_RACE_CHECK) != 0;
  dst->raw = (mf->flags & MOD_FILE_RAW) != 0;
  dst->context = *context;
  dst->target_text = dst->text;
  dst->target_length = dst->length;
  dst->target_for = dyn_context_target(context);
  dst->target_state = mf->target_state;
  return true;
}

typedef struct {
  const unsigned char *mapped;
  size_t mapped_size;
  const ModCacheHeader *hdr;
  const ModCacheModule *mods;
  const ModCacheFile *files;
  const DynSources *root_sources;
  bool *mod_dirty;
  atomic_bool structural_miss;
  atomic_size_t next;
} McVerifyJob;

static void mc_verify_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  McVerifyJob *job = raw;
  for (;;) {
    size_t mi = atomic_fetch_add_explicit(&job->next, 1, memory_order_relaxed);
    if (mi >= job->hdr->module_count || atomic_load_explicit(&job->structural_miss, memory_order_relaxed))
      return;
    const ModCacheModule *m = &job->mods[mi];
    if (m->is_root) {
      if (!job->root_sources || job->root_sources->count != m->source_count) {
        atomic_store_explicit(&job->structural_miss, true, memory_order_relaxed);
        return;
      }
      bool dirty = false;
      for (uint32_t k = 0; k < m->source_count; ++k) {
        const ModCacheFile *mf = &job->files[m->first_source + k];
        const DynSource *rs = &job->root_sources->items[k];
        const char *cpath = mc_str_get(job->mapped, job->hdr->strings_off, job->hdr->strings_size, mf->path_off);
        if (!cpath || strcmp(cpath, rs->path)) {
          atomic_store_explicit(&job->structural_miss, true, memory_order_relaxed);
          return;
        }
        uint64_t rh = mc_hash_bytes(UINT64_C(1469598103934665603), rs->text, rs->length);
        if (rs->length != mf->file_size || rh != mf->raw_hash) dirty = true;
      }
      job->mod_dirty[mi] = dirty;
    } else {
      const char *dir = mc_str_get(job->mapped, job->hdr->strings_off, job->hdr->strings_size, m->dir_off);
      int64_t dsec = 0, dnsec = 0;
      uint64_t dino = 0;
      if (!dir || !mc_stat_dir_mtime(dir, &dsec, &dnsec, &dino) ||
          dino != m->dir_ino || dsec != m->dir_mtime_sec || dnsec != m->dir_mtime_nsec ||
          dsec >= job->hdr->write_sec - 1) {
        atomic_store_explicit(&job->structural_miss, true, memory_order_relaxed);
        return;
      }
      bool dirty = false;
      for (uint32_t k = 0; k < m->source_count; ++k) {
        const ModCacheFile *mf = &job->files[m->first_source + k];
        const char *fpath = mc_str_get(job->mapped, job->hdr->strings_off, job->hdr->strings_size, mf->path_off);
        ModCacheStat st;
        if (!fpath || !mc_stat_file(fpath, &st)) {
          atomic_store_explicit(&job->structural_miss, true, memory_order_relaxed);
          return;
        }
        if (st.size != mf->file_size || st.ino != mf->file_ino ||
            st.mtime_sec != mf->mtime_sec || st.mtime_nsec != mf->mtime_nsec ||
            st.ctime_sec != mf->ctime_sec || st.ctime_nsec != mf->ctime_nsec) {
          dirty = true;
        } else if (st.mtime_sec >= job->hdr->write_sec - 1 || st.ctime_sec >= job->hdr->write_sec - 1) {
          /* Racily clean file (modified within 1s of cache write): verify content bytes. */
          uint64_t rh = 0;
          if (!mc_hash_disk_file(fpath, &rh) || rh != mf->raw_hash) dirty = true;
        }
      }
      job->mod_dirty[mi] = dirty;
    }
  }
}

typedef struct {
  int fd;
  const unsigned char *meta;
  size_t file_size;
  const ModCacheHeader *hdr;
  const ModCacheFile *files;
  const bool *skip;
  const DynContext *context;
  bool restore_deps;
  DynSource *out_items;
  atomic_size_t next;
  atomic_bool failed;
} McRestoreJob;

static void mc_restore_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  McRestoreJob *job = raw;
  for (;;) {
    size_t i = atomic_fetch_add_explicit(&job->next, 1, memory_order_relaxed);
    if (i >= job->hdr->source_count || atomic_load_explicit(&job->failed, memory_order_relaxed))
      return;
    if (job->skip && job->skip[i]) continue;
    if (!mc_restore_source(job->fd, job->meta, job->file_size, job->hdr, &job->files[i],
                           job->context, job->restore_deps, &job->out_items[i]))
      atomic_store_explicit(&job->failed, true, memory_order_relaxed);
  }
}

/* Store a freshly loaded/rewritten project into `<cache_dir>/mod/<cfg>.dynmod`. */
void mod_mc_store(const Resolver *r, const DynSources *root_sources, const DynSources *out,
                     const char *cache_path, uint64_t config_key) {
  if (!r->deferred_count || !out || !out->count) return;
  size_t mod_count = r->deferred_count;
  size_t src_count = out->count;

  /* Count total decls and aliases across modules. */
  size_t total_decls = 0, total_aliases = 0;
  const ModuleInterface **mod_ifaces = calloc(mod_count, sizeof(*mod_ifaces));
  bool *imported_by_other = calloc(mod_count, sizeof(bool));
  if (!mod_ifaces || !imported_by_other) { free(mod_ifaces); free(imported_by_other); return; }

  for (size_t m = 0; m < mod_count; ++m) {
    const DeferredRefs *d = &r->deferred[m];
    mod_ifaces[m] = mod_find_interface((Resolver *)r, d->directory);
    if (mod_ifaces[m]) total_decls += mod_ifaces[m]->decl_count;
    total_aliases += d->alias_count;
  }
  for (size_t m = 0; m < mod_count; ++m) {
    const DeferredRefs *d = &r->deferred[m];
    for (size_t a = 0; a < d->alias_count; ++a) {
      for (size_t t = 0; t < mod_count; ++t) {
        if (t != m && !strcmp(r->deferred[t].directory, d->targets[a])) {
          imported_by_other[t] = true;
          break;
        }
      }
    }
  }

  /* Manifest paths to stat-check on reload (dyn.dcf, dyn.lock, dyn.toml). */
  struct timespec now_ts = {0};
  clock_gettime(CLOCK_REALTIME, &now_ts);
  int64_t write_sec = (int64_t)now_ts.tv_sec;

  char mpaths[6][4096];
  size_t manifest_count = 0;
  static const char *const mnames[3] = {"dyn.dcf", "dyn.lock", "dyn.toml"};
  for (size_t k = 0; k < 3; ++k) {
    if (snprintf(mpaths[manifest_count], sizeof(mpaths[0]), "%s/%s", r->entry, mnames[k]) < (int)sizeof(mpaths[0]))
      ++manifest_count;
  }
  if (strcmp(r->root, r->entry)) {
    for (size_t k = 0; k < 3; ++k) {
      if (snprintf(mpaths[manifest_count], sizeof(mpaths[0]), "%s/%s", r->root, mnames[k]) < (int)sizeof(mpaths[0]))
        ++manifest_count;
    }
  }

  McStrBuf sb = {0};
  ModCacheStat manifests[6] = {{0}};
  for (size_t i = 0; i < manifest_count; ++i) {
    mc_stat_file(mpaths[i], &manifests[i]);
    manifests[i].path_off = mc_str_add(&sb, mpaths[i]);
  }

  size_t tbl_mod_count = out->modules.count;
  size_t tbl_alias_count = 0;
  for (size_t m = 0; m < tbl_mod_count; ++m) tbl_alias_count += out->modules.modules[m].alias_count;

  ModCacheModule *mods = calloc(mod_count, sizeof(*mods));
  ModCacheDecl *decls = calloc(total_decls ? total_decls : 1, sizeof(*decls));
  ModCacheAlias *aliases = calloc(total_aliases ? total_aliases : 1, sizeof(*aliases));
  ModCacheTableMod *tbl_mods = calloc(tbl_mod_count ? tbl_mod_count : 1, sizeof(*tbl_mods));
  ModCacheTableAlias *tbl_aliases = calloc(tbl_alias_count ? tbl_alias_count : 1, sizeof(*tbl_aliases));
  ModCacheFile *files = calloc(src_count, sizeof(*files));
  if (!mods || !decls || !aliases || !tbl_mods || !tbl_aliases || !files || sb.failed) {
    free(mods); free(decls); free(aliases); free(tbl_mods); free(tbl_aliases); free(files); free(sb.data);
    free(mod_ifaces); free(imported_by_other);
    return;
  }

  size_t decl_at = 0, alias_at = 0;
  for (size_t m = 0; m < mod_count; ++m) {
    const DeferredRefs *d = &r->deferred[m];
    bool is_root = !strcmp(d->directory, r->entry);
    mods[m].dir_off = mc_str_add(&sb, d->directory);
    if (!is_root) mc_stat_dir_mtime(d->directory, &mods[m].dir_mtime_sec, &mods[m].dir_mtime_nsec, &mods[m].dir_ino);
    mods[m].first_source = (uint32_t)d->first;
    mods[m].source_count = (uint32_t)d->count;
    mods[m].decl_first = (uint32_t)decl_at;
    if (mod_ifaces[m]) {
      mods[m].decl_count = (uint32_t)mod_ifaces[m]->decl_count;
      for (size_t k = 0; k < mod_ifaces[m]->decl_count; ++k) {
        decls[decl_at].name_off = mc_str_add(&sb, mod_ifaces[m]->decls[k].name);
        decls[decl_at].is_public = mod_ifaces[m]->decls[k].is_public ? 1u : 0u;
        ++decl_at;
      }
      mods[m].interface_hash = mc_interface_hash(mod_ifaces[m]);
    }
    mods[m].alias_first = (uint32_t)alias_at;
    mods[m].alias_count = (uint32_t)d->alias_count;
    for (size_t k = 0; k < d->alias_count; ++k) {
      aliases[alias_at].alias_off = mc_str_add(&sb, d->aliases[k]);
      aliases[alias_at].target_off = mc_str_add(&sb, d->targets[k]);
      aliases[alias_at].import_path_off = mc_str_add(&sb, d->import_paths ? d->import_paths[k] : "");
      ++alias_at;
    }
    mods[m].is_root = is_root ? 1u : 0u;
    mods[m].imported_by_other = imported_by_other[m] ? 1u : 0u;
    mods[m].imports_hash = mc_imports_hash(d->aliases, d->targets, d->import_paths, d->alias_count);
  }

  size_t tbl_alias_at = 0;
  for (size_t m = 0; m < tbl_mod_count; ++m) {
    const DynModuleInfo *mi = &out->modules.modules[m];
    tbl_mods[m].dir_off = mc_str_add(&sb, mi->dir ? mi->dir : "");
    tbl_mods[m].symbol_path_off = mc_str_add(&sb, mi->symbol_path ? mi->symbol_path : "");
    tbl_mods[m].alias_first = (uint32_t)tbl_alias_at;
    tbl_mods[m].alias_count = (uint32_t)mi->alias_count;
    tbl_mods[m].owner_hash = mi->owner_hash;
    tbl_mods[m].is_root = mi->is_root ? 1u : 0u;
    for (size_t k = 0; k < mi->alias_count; ++k) {
      tbl_aliases[tbl_alias_at].name_off = mc_str_add(&sb, mi->aliases[k].name ? mi->aliases[k].name : "");
      tbl_aliases[tbl_alias_at].target_module_id = mi->aliases[k].module_id;
      ++tbl_alias_at;
    }
  }

  for (size_t i = 0; i < src_count; ++i)
    files[i].path_off = mc_str_add(&sb, out->items[i].path);

  if (sb.failed) {
    free(mods); free(decls); free(aliases); free(tbl_mods); free(tbl_aliases); free(files); free(sb.data);
    free(mod_ifaces); free(imported_by_other);
    return;
  }

  /* Compute section offsets (8-byte aligned). */
  uint64_t off = sizeof(ModCacheHeader);
  uint64_t strings_off = off; off += (sb.len + 7u) & ~UINT64_C(7);
  uint64_t manifests_off = off; off += manifest_count * sizeof(ModCacheStat);
  uint64_t modules_off = off; off += mod_count * sizeof(ModCacheModule);
  uint64_t decls_off = off; off += total_decls * sizeof(ModCacheDecl);
  uint64_t aliases_off = off; off += total_aliases * sizeof(ModCacheAlias);
  uint64_t table_modules_off = off; off += tbl_mod_count * sizeof(ModCacheTableMod);
  uint64_t table_aliases_off = off; off += tbl_alias_count * sizeof(ModCacheTableAlias);
  uint64_t files_off = off; off += src_count * sizeof(ModCacheFile);
  uint64_t payload_off = off;

  for (size_t i = 0; i < src_count; ++i) {
    const DynSource *s = &out->items[i];
    ModCacheFile *mf = &files[i];
    const char *raw_text = s->text;
    size_t raw_len = s->length;
    /* Check if this file belongs to root_sources (may be in-memory harness). */
    bool in_root = false;
    if (root_sources) {
      for (size_t k = 0; k < root_sources->count; ++k) {
        if (!strcmp(root_sources->items[k].path, s->path)) {
          in_root = true;
          mf->file_size = root_sources->items[k].length;
          mf->raw_hash = mc_hash_bytes(UINT64_C(1469598103934665603),
                                       root_sources->items[k].text, root_sources->items[k].length);
          break;
        }
      }
    }
    if (!in_root) {
      ModCacheStat st;
      mc_stat_file(s->path, &st);
      mf->file_size = st.size;
      mf->file_ino = st.ino;
      mf->mtime_sec = st.mtime_sec;
      mf->mtime_nsec = st.mtime_nsec;
      mf->ctime_sec = st.ctime_sec;
      mf->ctime_nsec = st.ctime_nsec;
      mf->raw_hash = mc_hash_bytes(UINT64_C(1469598103934665603), raw_text, raw_len);
    }

    uint32_t fl = 0;
    if (s->compact_validated) fl |= MOD_FILE_COMPACT_VALIDATED;
    if (s->compact_only) fl |= MOD_FILE_COMPACT_ONLY;
    if (s->compact_reflection) fl |= MOD_FILE_COMPACT_REFLECTION;
    if (s->needs_reflection) fl |= MOD_FILE_NEEDS_REFLECTION;
    if (s->no_race_check) fl |= MOD_FILE_NO_RACE_CHECK;
    if (s->raw) fl |= MOD_FILE_RAW;
    const ExpSnapshotTree *tree = s->compact ? exp_snapshot_tree(s->compact) : NULL;
    if (tree && !tree->error_count) fl |= MOD_FILE_HAS_COMPACT;
    mf->flags = fl;
    mf->module_id = s->module_id;
    mf->target_state = dyn_source_target_enabled(s);
    mf->compact_root_start = s->compact_root_start;
    mf->compact_root_end = s->compact_root_end;
    mf->dependency_hash = s->dependency_hash;

    mf->text_off = off; mf->text_len = s->length;
    off += (s->length + 7u) & ~UINT64_C(7);
    if (fl & MOD_FILE_HAS_COMPACT) {
      mf->nodes_off = off; mf->node_count = tree->count; mf->root_node = tree->root;
      off += (uint64_t)tree->count * sizeof(ExpNode);
    }
    if (s->dependency_count) {
      mf->dep_off = off; mf->dep_count = (uint32_t)s->dependency_count;
      off += (uint64_t)s->dependency_count * sizeof(size_t);
    }
  }

  ModCacheHeader hdr = {
      .magic = MOD_CACHE_MAGIC, .config_key = config_key, .write_sec = write_sec,
      .module_count = (uint32_t)mod_count, .source_count = (uint32_t)src_count,
      .manifest_count = (uint32_t)manifest_count,
      .table_module_count = (uint32_t)tbl_mod_count,
      .table_alias_count = (uint32_t)tbl_alias_count,
      .strings_off = strings_off, .strings_size = sb.len,
      .manifests_off = manifests_off, .modules_off = modules_off,
      .decls_off = decls_off, .aliases_off = aliases_off,
      .table_modules_off = table_modules_off, .table_aliases_off = table_aliases_off,
      .files_off = files_off, .payload_off = payload_off};

  char tmp[4200];
  int tn = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", cache_path);
  if (tn > 0 && (size_t)tn < sizeof(tmp)) {
    int tfd = mkstemp(tmp);
    FILE *fp = tfd >= 0 ? fdopen(tfd, "wb") : NULL;
    if (!fp && tfd >= 0) {
      close(tfd);
      remove(tmp);
    }
    if (fp) {
      static const unsigned char pad[8] = {0};
      bool ok = fwrite(&hdr, sizeof(hdr), 1, fp) == 1 &&
                fwrite(sb.data, 1, sb.len, fp) == sb.len;
      size_t sp = ((sb.len + 7u) & ~((size_t)7)) - sb.len;
      if (ok && sp) ok = fwrite(pad, 1, sp, fp) == sp;
      if (ok && manifest_count) ok = fwrite(manifests, sizeof(ModCacheStat), manifest_count, fp) == manifest_count;
      if (ok) ok = fwrite(mods, sizeof(ModCacheModule), mod_count, fp) == mod_count;
      if (ok && total_decls) ok = fwrite(decls, sizeof(ModCacheDecl), total_decls, fp) == total_decls;
      if (ok && total_aliases) ok = fwrite(aliases, sizeof(ModCacheAlias), total_aliases, fp) == total_aliases;
      if (ok && tbl_mod_count) ok = fwrite(tbl_mods, sizeof(ModCacheTableMod), tbl_mod_count, fp) == tbl_mod_count;
      if (ok && tbl_alias_count) ok = fwrite(tbl_aliases, sizeof(ModCacheTableAlias), tbl_alias_count, fp) == tbl_alias_count;
      if (ok) ok = fwrite(files, sizeof(ModCacheFile), src_count, fp) == src_count;
      for (size_t i = 0; ok && i < src_count; ++i) {
        const DynSource *s = &out->items[i];
        const ModCacheFile *mf = &files[i];
        if (s->length) ok = fwrite(s->text, 1, s->length, fp) == s->length;
        size_t tp = ((s->length + 7u) & ~((size_t)7)) - s->length;
        if (ok && tp) ok = fwrite(pad, 1, tp, fp) == tp;
        if (ok && (mf->flags & MOD_FILE_HAS_COMPACT)) {
          const ExpSnapshotTree *tree = exp_snapshot_tree(s->compact);
          if (tree->count) ok = fwrite(tree->nodes, sizeof(ExpNode), tree->count, fp) == tree->count;
        }
        if (ok && mf->dep_count)
          ok = fwrite(s->dependency_sources, sizeof(size_t), mf->dep_count, fp) == mf->dep_count;
      }
      if (fclose(fp) != 0) ok = false;
      if (!ok || rename(tmp, cache_path) != 0) remove(tmp);
    }
  }

  free(mods); free(decls); free(aliases); free(tbl_mods); free(tbl_aliases); free(files); free(sb.data);
  free(mod_ifaces); free(imported_by_other);
}

/* Attempt to serve `dyn_module_load_project` from `.dynmod` (full hit or
   surgical 1..4 dirty-module hit).
   Returns:
     -1: cache miss or fallback required (caller runs normal `load()` and `mod_mc_store()`).
      0: success! `out` is fully populated and rewritten.
      1/2: real diagnostic or allocation error during dirty-module check/rewrite. */
int mod_mc_try_load(Resolver *r, const DynSources *root_sources, DynSources *out,
                       const char *cache_path, uint64_t config_key) {
  int fd = open(cache_path, O_RDONLY);
  if (fd < 0) return -1;
  struct stat fst;
  if (fstat(fd, &fst) != 0 || fst.st_size < (off_t)sizeof(ModCacheHeader)) { close(fd); return -1; }
  size_t file_size = (size_t)fst.st_size;
  ModCacheHeader hdr;
  if (!mc_pread_all(fd, &hdr, sizeof(hdr), 0)) { close(fd); return -1; }
  if (hdr.magic != MOD_CACHE_MAGIC || hdr.config_key != config_key ||
      !hdr.module_count || !hdr.source_count || hdr.payload_off > file_size ||
      hdr.payload_off < sizeof(hdr) ||
      hdr.strings_off > hdr.payload_off || hdr.strings_size > hdr.payload_off - hdr.strings_off ||
      hdr.manifests_off > hdr.payload_off ||
      (hdr.manifests_off % _Alignof(ModCacheStat)) != 0 ||
      (uint64_t)hdr.manifest_count > (hdr.payload_off - hdr.manifests_off) / sizeof(ModCacheStat) ||
      hdr.modules_off > hdr.payload_off ||
      (hdr.modules_off % _Alignof(ModCacheModule)) != 0 ||
      (uint64_t)hdr.module_count > (hdr.payload_off - hdr.modules_off) / sizeof(ModCacheModule) ||
      hdr.files_off > hdr.payload_off ||
      (hdr.files_off % _Alignof(ModCacheFile)) != 0 ||
      (uint64_t)hdr.source_count > (hdr.payload_off - hdr.files_off) / sizeof(ModCacheFile) ||
      hdr.decls_off > hdr.payload_off || (hdr.decls_off % _Alignof(ModCacheDecl)) != 0 ||
      hdr.aliases_off > hdr.payload_off || (hdr.aliases_off % _Alignof(ModCacheAlias)) != 0 ||
      hdr.table_modules_off > hdr.payload_off || (hdr.table_modules_off % _Alignof(ModCacheTableMod)) != 0 ||
      (uint64_t)hdr.table_module_count > (hdr.payload_off - hdr.table_modules_off) / sizeof(ModCacheTableMod) ||
      hdr.table_aliases_off > hdr.payload_off || (hdr.table_aliases_off % _Alignof(ModCacheTableAlias)) != 0 ||
      (uint64_t)hdr.table_alias_count > (hdr.payload_off - hdr.table_aliases_off) / sizeof(ModCacheTableAlias)) {
    close(fd);
    return -1;
  }
  /* Read only the small metadata prefix (~150 KiB) into memory; payload bytes are
     pread() straight into destination heap buffers without mapping 18 MiB into RSS. */
  size_t mapped_size = (size_t)hdr.payload_off;
  unsigned char *mapped = malloc(mapped_size);
  if (!mapped || !mc_pread_all(fd, mapped, mapped_size, 0)) {
    free(mapped);
    close(fd);
    return -1;
  }

  /* Verify manifest files (entry & workspace dyn.dcf / dyn.lock / dyn.toml). */
  const ModCacheStat *manifests = (const ModCacheStat *)(mapped + hdr.manifests_off);
  for (uint32_t i = 0; i < hdr.manifest_count; ++i) {
    const char *mp = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, manifests[i].path_off);
    if (!mp) { free(mapped); close(fd); return -1; }
    ModCacheStat cur;
    mc_stat_file(mp, &cur);
    if (cur.exists != manifests[i].exists || cur.size != manifests[i].size || cur.ino != manifests[i].ino ||
        cur.mtime_sec != manifests[i].mtime_sec || cur.mtime_nsec != manifests[i].mtime_nsec ||
        cur.ctime_sec != manifests[i].ctime_sec || cur.ctime_nsec != manifests[i].ctime_nsec ||
        (cur.exists && (cur.mtime_sec >= hdr.write_sec - 1 || cur.ctime_sec >= hdr.write_sec - 1))) {
      free(mapped);
      close(fd);
      return -1;
    }
  }

  const ModCacheModule *mods = (const ModCacheModule *)(mapped + hdr.modules_off);
  const ModCacheFile *files = (const ModCacheFile *)(mapped + hdr.files_off);
  const ModCacheDecl *decls = (const ModCacheDecl *)(mapped + hdr.decls_off);
  const ModCacheAlias *aliases = (const ModCacheAlias *)(mapped + hdr.aliases_off);
  bool *src_claimed = calloc(hdr.source_count, sizeof(bool));
  if (!src_claimed) { free(mapped); close(fd); return -1; }
  for (uint32_t m = 0; m < hdr.module_count; ++m) {
    uint64_t decl_end = (uint64_t)mods[m].decl_first + (uint64_t)mods[m].decl_count;
    uint64_t alias_end = (uint64_t)mods[m].alias_first + (uint64_t)mods[m].alias_count;
    if ((uint64_t)mods[m].first_source + (uint64_t)mods[m].source_count > hdr.source_count ||
        decl_end > (mapped_size - hdr.decls_off) / sizeof(ModCacheDecl) ||
        alias_end > (mapped_size - hdr.aliases_off) / sizeof(ModCacheAlias)) {
      free(src_claimed);
      free(mapped);
      close(fd);
      return -1;
    }
    for (uint32_t k = 0; k < mods[m].source_count; ++k) {
      if (src_claimed[mods[m].first_source + k]) {
        free(src_claimed);
        free(mapped);
        close(fd);
        return -1;
      }
      src_claimed[mods[m].first_source + k] = true;
    }
  }
  free(src_claimed);

  bool *mod_dirty = calloc(hdr.module_count, sizeof(bool));
  if (!mod_dirty) { free(mapped); close(fd); return -1; }

  McVerifyJob vjob = {.mapped = mapped, .mapped_size = mapped_size, .hdr = &hdr,
                      .mods = mods, .files = files, .root_sources = root_sources, .mod_dirty = mod_dirty};
  atomic_init(&vjob.structural_miss, false);
  atomic_init(&vjob.next, 0);
  unsigned workers = dyn_pool_online();
  if (workers > hdr.module_count) workers = hdr.module_count;
  if (workers > 1) dyn_pool_run(mc_verify_worker, &vjob, workers);
  else mc_verify_worker(&vjob, 0, 1);

  if (atomic_load_explicit(&vjob.structural_miss, memory_order_relaxed)) {
    free(mod_dirty);
    free(mapped);
    close(fd);
    return -1;
  }

  size_t dirty_count = 0;
  for (uint32_t m = 0; m < hdr.module_count; ++m) dirty_count += mod_dirty[m] ? 1 : 0;
  if (dirty_count > 4) {
    free(mod_dirty);
    free(mapped);
    close(fd);
    return -1;
  }

  /* Fast Path 1: 0 dirty modules (100% frontend cache hit!). */
  if (dirty_count == 0) {
    bool tbl_ok = true;
    if (hdr.table_module_count) {
      const ModCacheTableMod *tmods = (const ModCacheTableMod *)(mapped + hdr.table_modules_off);
      const ModCacheTableAlias *taliases = (const ModCacheTableAlias *)(mapped + hdr.table_aliases_off);
      out->modules.modules = calloc(hdr.table_module_count, sizeof(*out->modules.modules));
      if (!out->modules.modules) tbl_ok = false;
      else {
        out->modules.count = hdr.table_module_count;
        for (uint32_t m = 0; tbl_ok && m < hdr.table_module_count; ++m) {
          const char *dir = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, tmods[m].dir_off);
          const char *sp = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, tmods[m].symbol_path_off);
          if (!dir || !sp || (uint64_t)tmods[m].alias_first + tmods[m].alias_count > hdr.table_alias_count) {
            tbl_ok = false;
            break;
          }
          DynModuleInfo *dstm = &out->modules.modules[m];
          dstm->dir = *dir ? strdup(dir) : NULL;
          dstm->symbol_path = *sp ? strdup(sp) : NULL;
          dstm->owner_hash = tmods[m].owner_hash;
          dstm->is_root = tmods[m].is_root != 0;
          if ((*dir && !dstm->dir) || (*sp && !dstm->symbol_path)) { tbl_ok = false; break; }
          if (tmods[m].alias_count) {
            dstm->aliases = calloc(tmods[m].alias_count, sizeof(*dstm->aliases));
            if (!dstm->aliases) { tbl_ok = false; break; }
            for (uint32_t k = 0; k < tmods[m].alias_count; ++k) {
              const ModCacheTableAlias *ta = &taliases[tmods[m].alias_first + k];
              const char *an = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, ta->name_off);
              if (!an || ta->target_module_id >= hdr.table_module_count) { tbl_ok = false; break; }
              char *copy = strdup(an);
              if (!copy) { tbl_ok = false; break; }
              dstm->aliases[dstm->alias_count++] = (DynModuleAlias){copy, strlen(copy), ta->target_module_id};
            }
          }
        }
      }
    }
    if (!tbl_ok) {
      dyn_sources_free(out);
      free(mod_dirty);
      free(mapped);
      close(fd);
      return -1;
    }
    out->items = calloc(hdr.source_count, sizeof(*out->items));
    if (!out->items) { dyn_sources_free(out); free(mod_dirty); free(mapped); close(fd); return -1; }
    out->count = hdr.source_count;
    McRestoreJob rjob = {.fd = fd, .meta = mapped, .file_size = file_size, .hdr = &hdr, .files = files,
                         .skip = NULL, .context = &r->context, .restore_deps = true, .out_items = out->items};
    atomic_init(&rjob.next, 0);
    atomic_init(&rjob.failed, false);
    unsigned rworkers = dyn_pool_online();
    if (rworkers > hdr.source_count) rworkers = hdr.source_count;
    if (rworkers > 1) dyn_pool_run(mc_restore_worker, &rjob, rworkers);
    else mc_restore_worker(&rjob, 0, 1);
    free(mod_dirty);
    free(mapped);
    close(fd);
    if (atomic_load_explicit(&rjob.failed, memory_order_relaxed)) {
      dyn_sources_free(out);
      return -1;
    }
    return 0;
  }

  /* Fast Path 2: 1..4 dirty modules — verify imports & exported interfaces didn't change,
     then restore all unchanged modules and only validate + rewrite the dirty module(s). */
  int rc = -1;
  DynSources dirty_loaded[4] = {{0}};
  uint32_t dirty_mods[4] = {0};
  size_t dnum = 0;
  bool *skip_restore = calloc(hdr.source_count, sizeof(bool));
  DynCachedModuleInfo *cmods = calloc(hdr.module_count, sizeof(*cmods));
  const char ***c_decls_arr = calloc(hdr.module_count, sizeof(*c_decls_arr));
  const char ***c_alias_arr = calloc(hdr.module_count, sizeof(*c_alias_arr));
  const char ***c_target_arr = calloc(hdr.module_count, sizeof(*c_target_arr));
  const char ***c_ipath_arr = calloc(hdr.module_count, sizeof(*c_ipath_arr));
  DynScopeIndex *scopes = NULL;
  bool *scope_ready = NULL;
  if (!skip_restore || !cmods || !c_decls_arr || !c_alias_arr || !c_target_arr || !c_ipath_arr) goto bail;

  for (uint32_t m = 0; m < hdr.module_count; ++m) {
    if (!mod_dirty[m]) continue;
    dirty_mods[dnum] = m;
    const char *dir = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, mods[m].dir_off);
    if (!dir) goto bail;
    if (mods[m].is_root) {
      for (size_t k = 0; k < root_sources->count; ++k)
        if (!mod_append_source(&dirty_loaded[dnum], &root_sources->items[k])) goto bail;
    } else {
      if (dyn_sources_load_quiet(&r->context, dir, &dirty_loaded[dnum]) != 0) goto bail;
      if (dirty_loaded[dnum].count != mods[m].source_count) goto bail;
      for (size_t k = 0; k < dirty_loaded[dnum].count; ++k) {
        const char *cp = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, files[mods[m].first_source + k].path_off);
        if (!cp || strcmp(cp, dirty_loaded[dnum].items[k].path)) goto bail;
      }
    }
    /* Extract interface for this dirty module and verify it matches if imported by others. */
    if (mod_extract_interface(r, dir, &dirty_loaded[dnum]) != 0) goto bail;
    const ModuleInterface *mi = mod_find_interface(r, dir);
    if (!mi) goto bail;
    if (mods[m].imported_by_other && mc_interface_hash(mi) != mods[m].interface_hash) goto bail;

    /* Verify direct imports match cached imports_hash exactly. */
    char **d_aliases = NULL, **d_targets = NULL, **d_ipaths = NULL;
    size_t d_ac = 0, d_tc = 0, d_pc = 0, d_acap = 0, d_tcap = 0, d_pcap = 0;
    ModStrChunk *mc_arena = NULL;
    bool imp_ok = true;
    for (size_t si = 0; imp_ok && si < dirty_loaded[dnum].count; ++si) {
      const DynSource *s = &dirty_loaded[dnum].items[si];
      if (dyn_source_target_enabled(s) == 0) continue;
      DynImports imp;
      if (!dyn_imports_open(&imp, s)) { imp_ok = false; break; }
      DynImportView view;
      while (imp_ok && dyn_imports_next(&imp, &view)) {
        char *ip = dyn_import_copy(view.path, view.path_length);
        char *tgt = ip ? mod_resolve(r, dir, ip) : NULL;
        char *al = view.alias_node ? dyn_import_copy(view.alias, view.alias_length) : (ip ? dyn_path_basename(ip) : NULL);
        if (!ip || !tgt || !al || !mod_directory_present(ip, tgt)) {
          imp_ok = false;
        } else {
          size_t ex = mod_alias_index(d_aliases, d_ac, al);
          if (ex < d_ac && strcmp(d_targets[ex], tgt)) imp_ok = false;
          else if (ex == d_ac) {
            if (!mod_push_arena(&mc_arena, &d_aliases, &d_ac, &d_acap, al) ||
                !mod_push_arena(&mc_arena, &d_targets, &d_tc, &d_tcap, tgt) ||
                !mod_push_arena(&mc_arena, &d_ipaths, &d_pc, &d_pcap, ip))
              imp_ok = false;
          }
        }
        free(ip); free(tgt); free(al);
      }
      if (imp.failed) imp_ok = false;
      dyn_imports_close(&imp);
    }
    uint64_t new_ih = imp_ok ? mc_imports_hash(d_aliases, d_targets, d_ipaths, d_ac) : 0;
    free(d_aliases); free(d_targets); free(d_ipaths);
    mod_str_free(mc_arena);
    if (!imp_ok || new_ih != mods[m].imports_hash) goto bail;

    for (uint32_t k = 0; k < mods[m].source_count; ++k)
      skip_restore[mods[m].first_source + k] = true;
    ++dnum;
  }

  /* Populate Resolver interfaces & deferred metadata for all modules from cache. */
  for (uint32_t m = 0; m < hdr.module_count; ++m) {
    const char *dir = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, mods[m].dir_off);
    if (!dir) goto bail;
    if (!mod_dirty[m]) {
      ModuleInterface val = {.directory = strdup(dir)};
      if (!val.directory) goto bail;
      if (mods[m].decl_count) {
        size_t total_bytes = 1;
        for (uint32_t k = 0; k < mods[m].decl_count; ++k) {
          const ModCacheDecl *cd = &decls[mods[m].decl_first + k];
          const char *nm = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, cd->name_off);
          if (!nm) { mod_free_interface(&val); goto bail; }
          total_bytes += strlen(nm) + 1;
        }
        val.decls = malloc(mods[m].decl_count * sizeof(*val.decls));
        val.name_pool = malloc(total_bytes);
        c_decls_arr[m] = malloc(mods[m].decl_count * sizeof(const char *));
        if (!val.decls || !val.name_pool || !c_decls_arr[m]) { mod_free_interface(&val); goto bail; }
        val.decl_capacity = mods[m].decl_count;
        char *cursor = val.name_pool;
        for (uint32_t k = 0; k < mods[m].decl_count; ++k) {
          const ModCacheDecl *cd = &decls[mods[m].decl_first + k];
          const char *nm = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, cd->name_off);
          size_t len = strlen(nm);
          memcpy(cursor, nm, len + 1);
          val.decls[k] = (InterfaceDecl){.name = cursor, .name_len = len, .is_public = cd->is_public != 0, .order = k};
          cursor += len + 1;
          c_decls_arr[m][k] = nm;
          val.decl_count = k + 1;
        }
        if (!mod_interface_index_decls(&val)) { mod_free_interface(&val); goto bail; }
      }
      if (r->interface_count == r->interface_capacity) {
        size_t ncap = r->interface_capacity ? r->interface_capacity * 2 : 64;
        ModuleInterface *g = realloc(r->interfaces, ncap * sizeof(*g));
        if (!g) { mod_free_interface(&val); goto bail; }
        r->interfaces = g; r->interface_capacity = ncap;
      }
      r->interfaces[r->interface_count++] = val;
      if (!mod_index_interfaces(r)) goto bail;
    }

    /* Populate DeferredRefs so check_refs & mc_store have exact module metadata. */
    DeferredRefs dr = {.directory = strdup(dir), .first = mods[m].first_source, .count = mods[m].source_count};
    if (!dr.directory) goto bail;
    if (mods[m].alias_count) {
      dr.aliases = calloc(mods[m].alias_count, sizeof(char *));
      dr.targets = calloc(mods[m].alias_count, sizeof(char *));
      dr.import_paths = calloc(mods[m].alias_count, sizeof(char *));
      c_alias_arr[m] = malloc(mods[m].alias_count * sizeof(const char *));
      c_target_arr[m] = malloc(mods[m].alias_count * sizeof(const char *));
      c_ipath_arr[m] = malloc(mods[m].alias_count * sizeof(const char *));
      if (!dr.aliases || !dr.targets || !dr.import_paths ||
          !c_alias_arr[m] || !c_target_arr[m] || !c_ipath_arr[m]) {
        free(dr.directory); free(dr.aliases); free(dr.targets); free(dr.import_paths); goto bail;
      }
      for (uint32_t k = 0; k < mods[m].alias_count; ++k) {
        const ModCacheAlias *ca = &aliases[mods[m].alias_first + k];
        const char *al = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, ca->alias_off);
        const char *tg = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, ca->target_off);
        const char *ip = mc_str_get(mapped, hdr.strings_off, hdr.strings_size, ca->import_path_off);
        if (!al || !tg || !ip) {
          for (uint32_t j = 0; j < k; ++j) { free(dr.aliases[j]); free(dr.targets[j]); free(dr.import_paths[j]); }
          free(dr.directory); free(dr.aliases); free(dr.targets); free(dr.import_paths); goto bail;
        }
        dr.aliases[k] = strdup(al); dr.targets[k] = strdup(tg); dr.import_paths[k] = strdup(ip);
        if (!dr.aliases[k] || !dr.targets[k] || !dr.import_paths[k]) {
          for (uint32_t j = 0; j <= k; ++j) { free(dr.aliases[j]); free(dr.targets[j]); free(dr.import_paths[j]); }
          free(dr.directory); free(dr.aliases); free(dr.targets); free(dr.import_paths); goto bail;
        }
        c_alias_arr[m][k] = al; c_target_arr[m][k] = tg; c_ipath_arr[m][k] = ip;
        dr.alias_count = k + 1;
      }
    }
    if (r->deferred_count == r->deferred_capacity) {
      size_t ncap = r->deferred_capacity ? r->deferred_capacity * 2 : 32;
      DeferredRefs *grown = realloc(r->deferred, ncap * sizeof(*grown));
      if (!grown) {
        for (size_t k = 0; k < dr.alias_count; ++k) { free(dr.aliases[k]); free(dr.targets[k]); free(dr.import_paths[k]); }
        free(dr.directory); free(dr.aliases); free(dr.targets); free(dr.import_paths); goto bail;
      }
      r->deferred = grown;
      r->deferred_capacity = ncap;
    }
    r->deferred[r->deferred_count++] = dr;

    cmods[m] = (DynCachedModuleInfo){
        .dir = dir, .decls = c_decls_arr[m], .decl_count = mods[m].decl_count,
        .aliases = c_alias_arr[m], .targets = c_target_arr[m], .import_paths = c_ipath_arr[m],
        .alias_count = mods[m].alias_count, .cached_ok = !mod_dirty[m]};
  }

  /* Restore unchanged sources in parallel, and move dirty sources into their slots. */
  out->items = calloc(hdr.source_count, sizeof(*out->items));
  if (!out->items) goto bail;
  out->count = hdr.source_count;
  {
    McRestoreJob rjob = {.fd = fd, .meta = mapped, .file_size = file_size, .hdr = &hdr, .files = files,
                         .skip = skip_restore, .context = &r->context, .restore_deps = false, .out_items = out->items};
    atomic_init(&rjob.next, 0);
    atomic_init(&rjob.failed, false);
    unsigned rworkers = dyn_pool_online();
    if (rworkers > hdr.source_count) rworkers = hdr.source_count;
    if (rworkers > 1) dyn_pool_run(mc_restore_worker, &rjob, rworkers);
    else mc_restore_worker(&rjob, 0, 1);
    if (atomic_load_explicit(&rjob.failed, memory_order_relaxed)) goto bail;
  }
  for (size_t d = 0; d < dnum; ++d) {
    uint32_t m = dirty_mods[d];
    for (uint32_t k = 0; k < mods[m].source_count; ++k)
      out->items[mods[m].first_source + k] = dirty_loaded[d].items[k];
    dirty_loaded[d].count = 0;
  }

  /* Validate refs ONLY on the dirty module(s), keeping DynScopeIndex for rewrite! */
  scopes = calloc(hdr.source_count, sizeof(*scopes));
  scope_ready = calloc(hdr.source_count, sizeof(bool));
  if (!scopes || !scope_ready) goto bail;
  for (size_t d = 0; d < dnum; ++d) {
    uint32_t m = dirty_mods[d];
    const DeferredRefs *dr = &r->deferred[m];
    for (uint32_t k = 0; k < mods[m].source_count; ++k) {
      size_t si = mods[m].first_source + k;
      int cr = mod_check_refs(r, dr, &out->items[si], &scopes[si], &scope_ready[si]);
      if (cr < 0) { rc = 2; goto done; }
      if (cr > 0) { rc = 1; goto done; }
    }
  }

  /* Rewrite ONLY the dirty module(s)! */
  rc = dyn_module_rewrite_project_cached(r->entry, out, scopes, scope_ready, 0, hdr.source_count,
                                         cmods, hdr.module_count);
  /* Only rewrite the ~18 MiB .dynmod file when more than a few dirty files changed;
     for tiny 1-4 file root edits, re-parsing them takes ~0.2 ms vs ~6 ms to rewrite. */
  if (rc == 0) {
    size_t dirty_files = 0;
    for (size_t d = 0; d < dnum; ++d) dirty_files += mods[dirty_mods[d]].source_count;
    if (dirty_files > 4)
      mod_mc_store(r, root_sources, out, cache_path, config_key);
  }
  goto done;

bail:
  rc = -1;
done:
  if (scopes) {
    for (size_t i = 0; i < hdr.source_count; ++i) dyn_scope_free(&scopes[i]);
    free(scopes);
  }
  free(scope_ready);
  for (size_t d = 0; d < 4; ++d) dyn_sources_free(&dirty_loaded[d]);
  if (c_decls_arr) { for (uint32_t m = 0; m < hdr.module_count; ++m) free(c_decls_arr[m]); free(c_decls_arr); }
  if (c_alias_arr) { for (uint32_t m = 0; m < hdr.module_count; ++m) free(c_alias_arr[m]); free(c_alias_arr); }
  if (c_target_arr) { for (uint32_t m = 0; m < hdr.module_count; ++m) free(c_target_arr[m]); free(c_target_arr); }
  if (c_ipath_arr) { for (uint32_t m = 0; m < hdr.module_count; ++m) free(c_ipath_arr[m]); free(c_ipath_arr); }
  free(cmods);
  free(skip_restore);
  free(mod_dirty);
  free(mapped);
  close(fd);
  if (rc != 0) {
    dyn_sources_free(out);
    mod_free_deferred_refs(r);
    r->deferred = NULL; r->deferred_count = 0; r->deferred_capacity = 0;
    for (size_t i = 0; i < r->interface_count; ++i) mod_free_interface(&r->interfaces[i]);
    free(r->interfaces); r->interfaces = NULL; r->interface_count = r->interface_capacity = 0;
    free(r->interface_buckets); r->interface_buckets = NULL; r->interface_bucket_count = 0;
  }
  return rc;
}

#endif /* !_WIN32 */
