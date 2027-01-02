#define _POSIX_C_SOURCE 200809L
#include "dyn_hash.h"
#include "dyn_load.h"
#include "dyn.h"
#include "board.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t hash_bytes(uint64_t hash, const void *data, size_t length) {
  if (!hash)
    return 0; /* Zero is reserved for an unavailable cache key. */
  hash = dyn_hash_bytes(hash, data, length);
  return hash ? hash : 1;
}

static bool make_directories(char *path) {
  char *start = path + 1;
#ifdef _WIN32
  if (strlen(path) > 2 && path[1] == ':') start = path + 3;
#endif
  for (char *p = start; *p; ++p)
    if (*p == '/') {
      *p = 0;
      if (mkdir(path, 0777) && errno != EEXIST) {
        *p = '/';
        return false;
      }
      *p = '/';
    }
  return !mkdir(path, 0777) || errno == EEXIST;
}

static bool secure_tmp_cache_base(char *base, size_t capacity) {
#ifdef _WIN32
  int n = snprintf(base, capacity, "/tmp/dyn-cache-%ld", (long)GetCurrentProcessId());
  return n > 0 && (size_t)n < capacity;
#else
  uid_t uid = getuid();
  int n = snprintf(base, capacity, "/tmp/dyn-cache-%ld", (long)uid);
  if (n <= 0 || (size_t)n >= capacity) return false;
  if (mkdir(base, 0700) != 0 && errno != EEXIST) return false;
  struct stat st;
  if (lstat(base, &st) != 0) return false;
  if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode) ||
      st.st_uid != uid || (st.st_mode & 077) != 0)
    return false;
  return true;
#endif
}

bool dyn_cache_directory(char *path, size_t capacity) {
  const char *configured = getenv("DYN_CACHE_DIR");
  const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
#ifdef _WIN32
  if (!home) home = getenv("USERPROFILE");
  if (!xdg) xdg = getenv("LOCALAPPDATA");
#endif
  int n;
  if (configured && *configured)
    n = snprintf(path, capacity, "%s", configured);
  else if (xdg && *xdg)
    n = snprintf(path, capacity, "%s/dyn/c-frontend-" DYN_FRONTEND_VERSION, xdg);
  else if (home && *home)
    n = snprintf(path, capacity, "%s/.cache/dyn/c-frontend-" DYN_FRONTEND_VERSION, home);
  else {
    char base[128];
    if (!secure_tmp_cache_base(base, sizeof(base))) return false;
    n = snprintf(path, capacity, "%s/c-frontend-" DYN_FRONTEND_VERSION, base);
    if (n <= 0 || (size_t)n >= capacity) return false;
    return !mkdir(path, 0700) || errno == EEXIST;
  }
  return n > 0 && (size_t)n < capacity && make_directories(path);
}

static int cache_walk_depth(const char *path, bool remove_files, uint64_t *bytes,
                            uint64_t *files, unsigned depth) {
  if (depth > 64)
    return 2;
  DIR *directory = opendir(path);
  if (!directory)
    return errno == ENOENT ? 0 : 2;
  struct dirent *entry;
  int result = 0;
  while (!result && (entry = readdir(directory))) {
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
      continue;
    char child[4096];
    if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) >=
        (int)sizeof(child)) {
      result = 2;
      break;
    }
    struct stat st;
    if (lstat(child, &st)) {
      result = 2;
      break;
    }
    if (S_ISDIR(st.st_mode)) {
      result = cache_walk_depth(child, remove_files, bytes, files, depth + 1);
      if (remove_files && !result && rmdir(child))
        result = 2;
    } else {
      *bytes += (uint64_t)st.st_size;
      ++*files;
      if (remove_files && unlink(child))
        result = 2;
    }
  }
  closedir(directory);
  return result;
}

static int cache_walk(const char *path, bool remove_files, uint64_t *bytes,
                      uint64_t *files) {
  return cache_walk_depth(path, remove_files, bytes, files, 0);
}

int dyn_cache_command(const char *action) {
  char path[4096];
  if (!dyn_cache_directory(path, sizeof(path)))
    return 2;
  uint64_t bytes = 0, files = 0;
  if (!action || !strcmp(action, "stats")) {
    int result = cache_walk(path, false, &bytes, &files);
    if (!result)
      printf("cache %s: %llu files, %llu bytes\n", path,
             (unsigned long long)files, (unsigned long long)bytes);
    return result;
  }
  if (!strcmp(action, "clean")) {
    int result = cache_walk(path, true, &bytes, &files);
    if (!result)
      printf("removed %llu cache files (%llu bytes)\n",
             (unsigned long long)files, (unsigned long long)bytes);
    return result;
  }
  fprintf(stderr, "error: cache expects 'stats' or 'clean'\n");
  return 2;
}

static uint64_t hash_file(uint64_t hash, const char *path) {
  if (!hash)
    return 0;
  FILE *file = fopen(path, "rb");
  if (!file)
    return 0;
  unsigned char bytes[65536];
  size_t count;
  do {
    count = fread(bytes, 1, sizeof(bytes), file);
    hash = hash_bytes(hash, bytes, count);
    if (ferror(file)) {
      hash = 0;
      break;
    }
  } while (count == sizeof(bytes));
  if (fclose(file))
    hash = 0;
  return hash;
}

static int hash_module(const DynSources *sources, size_t first, size_t count,
                       void *context, uint64_t *value) {
  (void)context;
  uint64_t hash = UINT64_C(1469598103934665603);
  for (size_t i = first; i < first + count; ++i) {
    size_t path_length = strlen(sources->items[i].path);
    hash = hash_bytes(hash, &path_length, sizeof(path_length));
    hash = hash_bytes(hash, sources->items[i].path, path_length);
    hash = hash_bytes(hash, &sources->items[i].length, sizeof(sources->items[i].length));
    hash = hash_bytes(hash, sources->items[i].text, sources->items[i].length);
    hash = dyn_load_hash(hash, sources->items[i].path, sources->items[i].text,
                         sources->items[i].length);
  }
  *value = hash;
  return 0;
}

uint64_t dyn_cache_file_hash(const char *compiler_path) {
  return hash_file(UINT64_C(1469598103934665603), compiler_path);
}
static uint64_t compiler_key(const DynOptions *options, const char *path) {
  return options->compiler_hash ? options->compiler_hash
                                : dyn_cache_file_hash(path);
}
static uint64_t hash_project_sources(uint64_t hash, const DynSources *sources) {
  /* Fingerprinting is short CPU work. Forking a build worker for each module
     costs more than hashing its bytes. Preserve the existing grouped key. */
  for (size_t first = 0; first < sources->count;) {
    const char *path = sources->items[first].path, *slash = strrchr(path, '/');
    size_t length = slash ? (size_t)(slash - path) : 0, end = first + 1;
    while (end < sources->count) {
      const char *next = sources->items[end].path, *last = strrchr(next, '/');
      size_t size = last ? (size_t)(last - next) : 0;
      if (size != length || memcmp(path, next, length)) break;
      ++end;
    }
    uint64_t module = 0;
    hash_module(sources, first, end - first, NULL, &module);
    if (!module) return 0;
    hash = hash_bytes(hash, &module, sizeof(module));
    first = end;
  }
  return hash;
}

/* The runtime objects the link takes (dyn_runtime_objects, as codegen.c
   picks them): on bare metal the board's choice of the UEFI, hooks or SBI
   runtime, not just the target's. */
static uint64_t hash_runtime(uint64_t hash, const DynOptions *options,
                             const char *compiler_path) {
  const DynTarget *target = dyn_target_find(options->target);
  if (!target) return 0;
  DynRuntimeObjects objects;
  dyn_runtime_objects(target->name, target->kernel, target->arch, (const DynBoard *)options->optimization.board,
                      options->release && !options->debug_info, &objects);
  const char *slash = strrchr(compiler_path, '/');
  if (!slash) return 0;
  size_t directory = (size_t)(slash - compiler_path);
  if (directory > 4000) return 0;
  bool darwin = !strcmp(target->kernel, "darwin");
  const char *names[] = {objects.start, objects.support, objects.firmware, "libSystem.tbd"};
  for (size_t i = 0; hash && i < (darwin ? 4u : 3u); ++i) {
    if (!names[i][0]) continue;
    char path[4096];
    int n = snprintf(path, sizeof(path), "%.*s/%s", (int)directory, compiler_path, names[i]);
    if (n < 0 || (size_t)n >= sizeof(path)) return 0;
    if (access(path, R_OK)) {
      n = snprintf(path, sizeof(path), "%.*s/../lib/dyn/%s", (int)directory, compiler_path, names[i]);
      if (n < 0 || (size_t)n >= sizeof(path)) return 0;
    }
    if (i == 3) {
      bool present = !access(path, R_OK);
      hash = hash_bytes(hash, &present, sizeof(present));
      if (!present) continue; /* Matches the linker's optional system stub. */
    }
    hash = hash_file(hash, path);
  }
  return hash;
}

/* Include resolved host features, not just the word "native": caches can be
   shared by machines. Profile content changes must invalidate final outputs. */
static uint64_t optimization_key(uint64_t hash, const DynOptions *options) {
  const DynOptimization *o = &options->optimization;
  unsigned level = o->level ? o->level : 2;
  hash = hash_bytes(hash, &level, sizeof(level));
  const char *cpu = o->cpu ? o->cpu : "generic";
  const char *features = o->features ? o->features : "";
  hash = hash_bytes(hash, cpu, strlen(cpu) + 1);
  hash = hash_bytes(hash, features, strlen(features) + 1);
  hash = hash_bytes(hash, &o->check_overflow, sizeof(o->check_overflow));
  hash = hash_bytes(hash, &o->check_memory, sizeof(o->check_memory));
  hash = hash_bytes(hash, &o->region_stats, sizeof(o->region_stats));
  hash = hash_bytes(hash, &o->race, sizeof(o->race));
  hash = hash_bytes(hash, &o->no_float, sizeof(o->no_float));
  /* The board decides placement, stack checks and the link layout. */
  uint64_t board = o->board ? ((const DynBoard *)o->board)->hash : 0;
  bool runtime_none = o->board && ((const DynBoard *)o->board)->runtime_none;
  hash = hash_bytes(hash, &board, sizeof(board));
  hash = hash_bytes(hash, &runtime_none, sizeof(runtime_none));
  const char *script = options->linker_script ? options->linker_script : "";
  hash = hash_bytes(hash, script, strlen(script) + 1);
  if (options->linker_script) hash = hash_file(hash, options->linker_script);
  hash = hash_bytes(hash, &o->linked_symbol_count, sizeof(o->linked_symbol_count));
  for (size_t i = 0; i < o->linked_symbol_count; ++i)
    hash = hash_bytes(hash, o->linked_symbols[i], strlen(o->linked_symbols[i]) + 1);
  bool has_profile = o->sample_profile != NULL;
  hash = hash_bytes(hash, &has_profile, sizeof(has_profile));
  if (has_profile) hash = hash_bytes(hash, &o->profile_hash, sizeof(o->profile_hash));
  /* An instrumented program embeds its profile's path. */
  const char *generate = o->profile_generate ? o->profile_generate : "";
  hash = hash_bytes(hash, generate, strlen(generate) + 1);
  bool use = o->profile_use != NULL;
  hash = hash_bytes(hash, &use, sizeof(use));
  if (use) hash = hash_bytes(hash, &o->profile_use_hash, sizeof(o->profile_use_hash));
  return hash;
}

/* Linker arguments are not all files. Include spelling/order (SONAME and
   search semantics can depend on paths), and contents of file-valued options.
   Unknown options cannot be safely fingerprinted without resolving their
   dependencies, so leave executable caching unavailable for those commands. */
static uint64_t hash_link_inputs(uint64_t hash, const DynOptions *options) {
  const char *selection = getenv("DYN_LINKER");
  if (selection && *selection && strcmp(selection, "builtin")) return 0;
  hash = hash_bytes(hash, &options->link_input_count, sizeof(options->link_input_count));
  for (size_t i = 0; hash && i < options->link_input_count; ++i) {
    const char *input = options->link_inputs[i];
    hash = hash_bytes(hash, input, strlen(input) + 1);
    if (!strncmp(input, "-rpath=", 7) || !strncmp(input, "--rpath=", 8)) continue;
    if (!strncmp(input, "--version-script=", 17)) input += 17;
    else if (*input == '-') return 0;
    hash = hash_file(hash, input);
  }
  return hash;
}

static uint64_t build_key(const DynSources *sources, const DynOptions *options,
                          const char *compiler_path) {
  uint64_t hash = compiler_key(options, compiler_path);
  hash = hash_bytes(hash, options->target, strlen(options->target));
  hash = hash_bytes(hash, &options->release, sizeof(options->release));
  hash = optimization_key(hash, options);
  hash = hash_bytes(hash, &options->debug_info, sizeof(options->debug_info));
  hash = hash_bytes(hash, &options->no_pie, sizeof(options->no_pie));
  hash = hash_bytes(hash, &options->strip, sizeof(options->strip));
  hash = hash_bytes(hash, &options->native_backend, sizeof(options->native_backend));
  hash = hash_project_sources(hash, sources);
  hash = hash_link_inputs(hash, options);
  return hash_runtime(hash, options, compiler_path);
}

static uint64_t codegen_key(const DynSources *sources,
                            const DynOptions *options,
                            const char *compiler_path) {
  uint64_t hash = compiler_key(options, compiler_path);
  hash = hash_bytes(hash, options->target, strlen(options->target));
  hash = hash_bytes(hash, &options->release, sizeof(options->release));
  hash = optimization_key(hash, options);
  hash = hash_bytes(hash, &options->debug_info, sizeof(options->debug_info));
  hash = hash_bytes(hash, &options->native_backend, sizeof(options->native_backend));
  /* Input contents still affect only linking, but their presence preserves
     public function roots. Never restore a pruned executable object here. */
  bool external_roots = options->link_input_count != 0;
  hash = hash_bytes(hash, &external_roots, sizeof(external_roots));
  hash = hash_project_sources(hash, sources);
  return hash;
}

static char *suffixed_path(const char *output, const char *suffix) {
  size_t a = strlen(output), b = strlen(suffix);
  char *path = malloc(a + b + 1);
  if (!path)
    return NULL;
  memcpy(path, output, a);
  memcpy(path + a, suffix, b + 1);
  return path;
}

static bool copy_file_hashed_stream(const char *from, FILE *output, uint64_t *out_digest) {
  FILE *input = fopen(from, "rb");
  if (!input) {
    fclose(output);
    return false;
  }
  unsigned char bytes[65536];
  size_t count;
  uint64_t hash = UINT64_C(1469598103934665603);
  bool ok = true;
  do {
    count = fread(bytes, 1, sizeof(bytes), input);
    if (ferror(input) || fwrite(bytes, 1, count, output) != count) {
      ok = false;
      break;
    }
    if (out_digest)
      hash = hash_bytes(hash, bytes, count);
  } while (count == sizeof(bytes));
  if (ferror(input))
    ok = false;
  if (fclose(output) != 0)
    ok = false;
  fclose(input);
  if (ok && out_digest)
    *out_digest = hash;
  return ok;
}

static bool cache_replace(const char *from, const char *to) {
#ifdef _WIN32
  return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
#else
  return rename(from, to) == 0;
#endif
}

/* Publish complete artifacts only; failed restore must preserve the caller's
   output. A unique temporary also keeps concurrent writers independent. */
static bool copy_file_verified(const char *from, const char *to, uint64_t digest) {
  char *temporary = suffixed_path(to, ".XXXXXX");
  if (!temporary) return false;
  int descriptor = mkstemp(temporary);
  FILE *output = descriptor < 0 ? NULL : fdopen(descriptor, "wb");
  if (!output && descriptor >= 0) close(descriptor);
  uint64_t actual = 0;
  bool ok = output != NULL && copy_file_hashed_stream(from, output, digest ? &actual : NULL);
  if (ok && digest) ok = actual == digest;
  if (ok) ok = cache_replace(temporary, to);
  if (!ok) remove(temporary);
  free(temporary);
  return ok;
}

static bool copy_file_store(const char *from, const char *to, uint64_t *out_digest) {
  char *temporary = suffixed_path(to, ".XXXXXX");
  if (!temporary) return false;
  int descriptor = mkstemp(temporary);
  FILE *output = descriptor < 0 ? NULL : fdopen(descriptor, "wb");
  if (!output && descriptor >= 0) close(descriptor);
  uint64_t digest = 0;
  bool ok = output != NULL && copy_file_hashed_stream(from, output, &digest) && digest != 0;
  if (ok) ok = cache_replace(temporary, to);
  if (!ok) remove(temporary);
  else if (out_digest) *out_digest = digest;
  free(temporary);
  return ok;
}

static bool store_digest(const char *path, uint64_t key, uint64_t digest) {
  char *temporary = suffixed_path(path, ".XXXXXX");
  if (!temporary) return false;
  int descriptor = mkstemp(temporary);
  FILE *file = descriptor < 0 ? NULL : fdopen(descriptor, "w");
  if (!file && descriptor >= 0) close(descriptor);
  bool ok = file && fprintf(file, "%016llx %016llx\n",
                            (unsigned long long)key, (unsigned long long)digest) > 0;
  if (file && fclose(file)) ok = false;
  if (ok) ok = cache_replace(temporary, path);
  if (!ok) remove(temporary);
  free(temporary);
  return ok;
}

#ifndef _WIN32
extern char *realpath(const char *, char *);
#endif
/* The executable cache's stamp for output: "key digest", the build key and
   the hash of the executable it wrote. It lives in the cache directory
   under builds/, named by the output's absolute path, so a build leaves
   nothing beside its output. The digest is checked against the file on
   every hit, so a stamp can never vouch for an executable it did not see;
   a stale one only costs a build. Each output path has one 34-byte stamp;
   `dyn cache clean` removes them. */
static char *cache_path(const char *output) {
  char root[4096];
  char *absolute = realpath(output, NULL);
  if (!absolute || !dyn_cache_directory(root, sizeof(root))) {
    free(absolute);
    return NULL;
  }
  uint64_t hash = hash_bytes(UINT64_C(1469598103934665603), absolute, strlen(absolute) + 1);
  free(absolute);
  size_t capacity = strlen(root) + sizeof("/builds/") + 16;
  char *path = malloc(capacity);
  if (!path)
    return NULL;
  snprintf(path, capacity, "%s/builds", root);
  if (!make_directories(path)) {
    free(path);
    return NULL;
  }
  snprintf(path, capacity, "%s/builds/%016llx", root, (unsigned long long)hash);
  return path;
}

uint64_t dyn_cache_build_key(const DynSources *sources, const DynOptions *options,
                             const char *compiler_path) {
  return options->build_cache_key ? options->build_cache_key
                                  : build_key(sources, options, compiler_path);
}

uint64_t dyn_cache_codegen_key(const DynSources *sources, const DynOptions *options,
                               const char *compiler_path) {
  return options->codegen_cache_key ? options->codegen_cache_key
                                    : codegen_key(sources, options, compiler_path);
}

bool dyn_cache_hit(const DynSources *sources, const DynOptions *options,
                   const char *compiler_path, const char *output) {
  struct stat status;
  if (options->no_cache || stat(output, &status) != 0 ||
      !S_ISREG(status.st_mode))
    return false;
  char *path = cache_path(output);
  if (!path)
    return false;
  FILE *file = fopen(path, "r");
  unsigned long long stored = 0, artifact = 0;
  bool hit =
      file && fscanf(file, "%llx %llx", &stored, &artifact) == 2 && stored &&
      artifact &&
      (uint64_t)stored == dyn_cache_build_key(sources, options, compiler_path) &&
      (uint64_t)artifact == hash_file(UINT64_C(1469598103934665603), output);
  if (file)
    fclose(file);
  free(path);
  return hit;
}

void dyn_cache_store(const DynSources *sources, const DynOptions *options,
                     const char *compiler_path, const char *output) {
  if (options->no_cache)
    return;
  char *path = cache_path(output);
  if (!path)
    return;
  uint64_t key = dyn_cache_build_key(sources, options, compiler_path);
  uint64_t digest = hash_file(UINT64_C(1469598103934665603), output);
  if (key && digest) store_digest(path, key, digest);
  free(path);
  /* Earlier compilers kept the stamp beside the output: remove it. */
  char *old = suffixed_path(output, ".dyncache");
  if (old) remove(old);
  free(old);
}

static bool object_cache_paths(uint64_t key, char *artifact, size_t capacity,
                               char *metadata, size_t metadata_capacity) {
  char root[4096];
  if (!key || !dyn_cache_directory(root, sizeof(root))) return false;
  int n = snprintf(artifact, capacity, "%s/native-%016llx.o", root,
                   (unsigned long long)key);
  if (n < 0 || (size_t)n >= capacity) return false;
  n = snprintf(metadata, metadata_capacity, "%s.sum", artifact);
  return n >= 0 && (size_t)n < metadata_capacity;
}

bool dyn_object_cache_restore(const DynSources *sources,
                              const DynOptions *options,
                              const char *compiler_path, const char *output,
                              const char *object) {
  (void)output; /* Native objects are reusable across output paths and run. */
  if (options->no_cache) return false;
  char artifact[4096], metadata[4096];
  uint64_t key = dyn_cache_codegen_key(sources, options, compiler_path);
  if (!object_cache_paths(key, artifact, sizeof(artifact), metadata, sizeof(metadata))) return false;
  FILE *file = fopen(metadata, "r");
  unsigned long long stored = 0, digest = 0;
  bool hit = file && fscanf(file, "%llx %llx", &stored, &digest) == 2 &&
             stored == key && digest;
  if (file) fclose(file);
  return hit && copy_file_verified(artifact, object, (uint64_t)digest);
}

void dyn_object_cache_store(const DynSources *sources,
                            const DynOptions *options,
                            const char *compiler_path, const char *output,
                            const char *object) {
  (void)output;
  if (options->no_cache) return;
  char artifact[4096], metadata[4096];
  uint64_t key = dyn_cache_codegen_key(sources, options, compiler_path);
  if (!object_cache_paths(key, artifact, sizeof(artifact), metadata, sizeof(metadata))) return;
  uint64_t digest = 0;
  if (copy_file_store(object, artifact, &digest))
    store_digest(metadata, key, digest);
}

/* One artifact per rewritten module. The key deliberately excludes output and
   link inputs: identical module code is reusable across executables and a
   link-only change never triggers code generation. Stores are atomic, so process workers
   may populate the same cache safely. */
/* A chunk depends on its own source files and on the program interface
   (types, globals, signatures). Edits to other files' function bodies leave
   its key unchanged. */
static uint64_t module_key(const DynSources *sources, size_t first,
                           size_t count, unsigned chunk, unsigned chunks,
                           uint64_t interface_hash, const DynOptions *options,
                           const char *compiler_path, const char *object) {
  uint64_t hash = compiler_key(options, compiler_path);
  hash = hash_bytes(hash, &chunk, sizeof(chunk));
  hash = hash_bytes(hash, &chunks, sizeof(chunks));
  hash = hash_bytes(hash, options->target, strlen(options->target));
  hash = hash_bytes(hash, &options->release, sizeof(options->release));
  hash = optimization_key(hash, options);
  hash = hash_bytes(hash, &options->debug_info, sizeof(options->debug_info));
  size_t object_length = strlen(object);
  bool bitcode =
      object_length >= 3 && !strcmp(object + object_length - 3, ".bc");
  hash = hash_bytes(hash, &bitcode, sizeof(bitcode));
  hash = hash_bytes(hash, &interface_hash, sizeof(interface_hash));
  /* The module's directory decides symbol names, even for an empty chunk. */
  hash = hash_bytes(hash, sources->items[first].path,
                    strlen(sources->items[first].path));
  for (size_t i = first; i < first + count; ++i) {
    const DynSource *source = &sources->items[i];
    if (dyn_chunk_of_path(source->path, chunks) != chunk)
      continue;
    hash = hash_bytes(hash, source->path, strlen(source->path));
    hash = hash_bytes(hash, &source->length, sizeof(source->length));
    hash = hash_bytes(hash, source->text, source->length);
    hash = dyn_load_hash(hash, source->path, source->text, source->length);
  }
  return hash;
}

static bool module_artifact(char *path, size_t capacity, const char *root,
                            uint64_t key) {
  if (mkdir(root, 0777) && errno != EEXIST)
    return false;
  int n =
      snprintf(path, capacity, "%s/%016llx.o", root, (unsigned long long)key);
  return n > 0 && (size_t)n < capacity;
}

bool dyn_module_cache_restore(const DynSources *sources, size_t first,
                              size_t count, unsigned chunk, unsigned chunks, uint64_t interface_hash, const DynOptions *options,
                              const char *compiler_path, const char *cache_root,
                              const char *object) {
  if (options->no_cache || !cache_root)
    return false;
  char artifact[4096];
  uint64_t key =
      module_key(sources, first, count, chunk, chunks, interface_hash, options, compiler_path, object);
  if (!key || !module_artifact(artifact, sizeof(artifact), cache_root, key))
    return false;
  char metadata[4096];
  if (snprintf(metadata, sizeof(metadata), "%s.sum", artifact) >=
      (int)sizeof(metadata))
    return false;
  FILE *file = fopen(metadata, "r");
  unsigned long long digest = 0;
  bool valid = file && fscanf(file, "%llx", &digest) == 1 && digest;
  if (file)
    fclose(file);
  return valid && copy_file_verified(artifact, object, (uint64_t)digest);
}

void dyn_module_cache_store(const DynSources *sources, size_t first,
                            size_t count, unsigned chunk, unsigned chunks, uint64_t interface_hash, const DynOptions *options,
                            const char *compiler_path, const char *cache_root,
                            const char *object) {
  if (options->no_cache || !cache_root)
    return;
  char artifact[4096], metadata[4096];
  uint64_t key =
      module_key(sources, first, count, chunk, chunks, interface_hash, options, compiler_path, object);
  if (!key || !module_artifact(artifact, sizeof(artifact), cache_root, key) ||
      snprintf(metadata, sizeof(metadata), "%s.sum", artifact) >=
          (int)sizeof(metadata))
    return;
  uint64_t digest = 0;
  if (!copy_file_store(object, artifact, &digest) || !digest)
    return;
  char *metadata_temporary = suffixed_path(metadata, ".XXXXXX");
  if (!metadata_temporary)
    return;
  int fd = mkstemp(metadata_temporary);
  FILE *file = fd < 0 ? NULL : fdopen(fd, "w");
  if (!file && fd >= 0) close(fd);
  bool ok = file && fprintf(file, "%016llx\n", (unsigned long long)digest) > 0;
  if (file && fclose(file)) ok = false;
  if (ok) ok = cache_replace(metadata_temporary, metadata);
  if (!ok) remove(metadata_temporary);
  free(metadata_temporary);
}

/* Script mode: `dyn run` keeps the program it built in the cache with a
   stamp listing every file the build read (size, modification time and a
   content hash) and the directory of each imported module. The next run
   stats those files and, when none changed, executes the program without
   loading a source. The key names the input and every option that changes
   the program; it reads no file but the stamp. */
static uint64_t run_stat_key(uint64_t hash, const char *path) {
  struct stat status;
  if (stat(path, &status)) return 0;
  uint64_t size = (uint64_t)status.st_size;
  int64_t seconds = (int64_t)status.st_mtim.tv_sec, nanoseconds = (int64_t)status.st_mtim.tv_nsec;
  hash = hash_bytes(hash, path, strlen(path) + 1);
  hash = hash_bytes(hash, &size, sizeof(size));
  hash = hash_bytes(hash, &seconds, sizeof(seconds));
  return hash_bytes(hash, &nanoseconds, sizeof(nanoseconds));
}
bool dyn_run_cache_directory(const DynOptions *options, const char *compiler_path, const char *input,
                             char *directory, size_t capacity) {
  char root[4096];
  char *absolute = realpath(input, NULL);
  if (!dyn_cache_directory(root, sizeof(root)) || !absolute) {
    free(absolute);
    return false;
  }
  uint64_t hash = hash_bytes(UINT64_C(1469598103934665603), "dyn-run " DYN_VERSION, sizeof("dyn-run " DYN_VERSION));
  hash = run_stat_key(hash, compiler_path);
  hash = hash_bytes(hash, absolute, strlen(absolute) + 1);
  free(absolute);
  const char *names[] = {"DYN_SDK", "DYN_LINKER", "DYN_LIBRARY_PATH", "DYN_TEST_MOVES"};
  for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
    const char *value = getenv(names[i]);
    hash = hash_bytes(hash, value ? value : "", value ? strlen(value) + 1 : 1);
  }
  hash = hash_bytes(hash, options->target, strlen(options->target) + 1);
  hash = hash_bytes(hash, &options->release, sizeof(options->release));
  hash = hash_bytes(hash, &options->debug_info, sizeof(options->debug_info));
  hash = hash_bytes(hash, &options->no_pie, sizeof(options->no_pie));
  hash = hash_bytes(hash, &options->strip, sizeof(options->strip));
  hash = hash_bytes(hash, &options->native_backend, sizeof(options->native_backend));
  hash = optimization_key(hash, options);
  hash = hash_link_inputs(hash, options);
  if (!hash) return false;
  int n = snprintf(directory, capacity, "%s/run/%016llx", root, (unsigned long long)hash);
  if (n <= 0 || (size_t)n >= capacity) return false;
  return make_directories(directory);
}
/* One line per file: F size seconds nanoseconds hash path, or D seconds
   nanoseconds path for a directory, whose time changes when a file is
   added or removed. A file changed within two seconds of the stamp may
   keep its time on a coarse clock, so its contents are compared instead. */
static bool run_stamp_line(FILE *file, const char *relative, bool directory, int64_t written) {
  /* Absolute, so a run from another directory checks the same files. */
  char *path = realpath(relative, NULL);
  struct stat status;
  if (!path || stat(path, &status)) {
    free(path);
    return false;
  }
  int64_t seconds = (int64_t)status.st_mtim.tv_sec;
  long nanoseconds = (long)status.st_mtim.tv_nsec;
  bool ok;
  if (directory) {
    ok = fprintf(file, "D %lld %ld %s\n", (long long)seconds, nanoseconds, path) > 0;
  } else {
    uint64_t content = hash_file(UINT64_C(1469598103934665603), path);
    (void)written;
    ok = content && fprintf(file, "F %llu %lld %ld %016llx %s\n", (unsigned long long)status.st_size,
                            (long long)seconds, nanoseconds, (unsigned long long)content, path) > 0;
  }
  free(path);
  return ok;
}
struct RunLoads { FILE *file; int64_t written; };
static bool run_stamp_line(FILE *file, const char *relative, bool directory, int64_t written);
static bool run_stamp_load(const char *path, void *context) {
  struct RunLoads *loads = context;
  return run_stamp_line(loads->file, path, false, loads->written);
}
static bool run_listed(char **seen, size_t count, const char *path) {
  for (size_t i = 0; i < count; ++i)
    if (!strcmp(seen[i], path)) return true;
  return false;
}
bool dyn_run_stamp_write(const char *directory, const DynSources *sources, const DynOptions *options,
                         const char *compiler_path, const char *single_file) {
  char path[4200];
  if (snprintf(path, sizeof(path), "%s/stamp", directory) >= (int)sizeof(path)) return false;
  char *temporary = suffixed_path(path, ".XXXXXX");
  if (!temporary) return false;
  int descriptor = mkstemp(temporary);
  FILE *file = descriptor < 0 ? NULL : fdopen(descriptor, "w");
  if (!file && descriptor >= 0) close(descriptor);
  int64_t written = (int64_t)time(NULL);
  bool ok = file && fprintf(file, "dyn-run 1 %lld\n", (long long)written) > 0;
  ok = ok && run_stamp_line(file, compiler_path, false, written);
  /* The runtime objects beside the compiler are linked into the program. */
  const char *slash = strrchr(compiler_path, '/');
  const char *runtime[] = {"dynrt_start.o", "dynrt_release.o", "dynrt_support.o", "dynrt_aarch64_start.o",
                           "dynrt_aarch64_release.o", "dynrt_aarch64_support.o", "dynrt_macos_start.o",
                           "dynrt_macos_support.o", "dynrt_macos_x64_start.o", "dynrt_macos_x64_support.o",
                           "dynrt_riscv64_start.o", "dynrt_riscv64_release.o", "dynrt_riscv64_support.o",
                           "dynrt_windows_start.o", "dynrt_windows_support.o", "dynrt_windows_arm64_start.o",
                           "dynrt_windows_arm64_support.o"};
  for (size_t i = 0; ok && slash && i < sizeof(runtime) / sizeof(*runtime); ++i) {
    char object[4200];
    int n = snprintf(object, sizeof(object), "%.*s/%s", (int)(slash - compiler_path), compiler_path, runtime[i]);
    if (n <= 0 || (size_t)n >= sizeof(object)) { ok = false; break; }
    if (access(object, R_OK)) {
      n = snprintf(object, sizeof(object), "%.*s/../lib/dyn/%s", (int)(slash - compiler_path), compiler_path, runtime[i]);
      if (n <= 0 || (size_t)n >= sizeof(object)) { ok = false; break; }
    }
    if (!access(object, R_OK)) ok = run_stamp_line(file, object, false, written);
  }
  char **seen = calloc(sources->count + 1, sizeof(char *));
  size_t seen_count = 0;
  if (!seen) ok = false;
  for (size_t i = 0; ok && i < sources->count; ++i) {
    const char *source = sources->items[i].path;
    if (!source || run_listed(seen, seen_count, source)) continue;
    seen[seen_count++] = (char *)source;
    ok = run_stamp_line(file, source, false, written);
    /* And every file its #load calls read. */
    const DynSource *item = &sources->items[i];
    const char *text = item->text;
    size_t length = item->length;
    struct RunLoads loads = {file, written};
    if (ok && text) ok = dyn_load_scan(source, text, length, run_stamp_load, &loads);
  }
  /* Module directories: a new or removed file there changes the module. A
     single-file script's own directory is not a module. */
  char **directories = calloc(sources->count + 1, sizeof(char *));
  size_t directory_count = 0;
  if (!directories) ok = false;
  for (size_t i = 0; ok && i < sources->count; ++i) {
    const char *source = sources->items[i].path, *end = source ? strrchr(source, '/') : NULL;
    if (!end) continue;
    char *parent = strndup(source, (size_t)(end - source));
    if (!parent) { ok = false; break; }
    bool own = single_file && !strcmp(source, single_file);
    if (own || run_listed(directories, directory_count, parent)) { free(parent); continue; }
    directories[directory_count++] = parent;
    ok = run_stamp_line(file, parent, true, written);
  }
  for (size_t i = 0; directories && i < directory_count; ++i) free(directories[i]);
  free(directories);
  free(seen);
  (void)options;
  if (file && fclose(file)) ok = false;
  if (ok) ok = cache_replace(temporary, path);
  if (!ok) remove(temporary);
  free(temporary);
  return ok;
}
bool dyn_run_stamp_valid(const char *directory) {
  char path[4200];
  if (snprintf(path, sizeof(path), "%s/stamp", directory) >= (int)sizeof(path)) return false;
  FILE *file = fopen(path, "r");
  if (!file) return false;
  char line[4400];
  long long written = 0;
  bool ok = fgets(line, sizeof(line), file) && sscanf(line, "dyn-run 1 %lld", &written) == 1;
  size_t entries = 0;
  while (ok && fgets(line, sizeof(line), file)) {
    size_t length = strlen(line);
    if (!length || line[length - 1] != '\n') { ok = false; break; }
    line[length - 1] = 0;
    unsigned long long size = 0, content = 0;
    long long seconds = 0;
    long nanoseconds = 0;
    int consumed = 0;
    struct stat status;
    if (line[0] == 'D') {
      ok = sscanf(line, "D %lld %ld %n", &seconds, &nanoseconds, &consumed) == 2 && consumed > 0 &&
           !stat(line + consumed, &status) && (long long)status.st_mtim.tv_sec == seconds &&
           (long)status.st_mtim.tv_nsec == nanoseconds;
      if (ok) ++entries;
      continue;
    }
    ok = line[0] == 'F' && sscanf(line, "F %llu %lld %ld %llx %n", &size, &seconds, &nanoseconds, &content, &consumed) == 4 &&
         consumed > 0 && !stat(line + consumed, &status) && (unsigned long long)status.st_size == size;
    if (!ok) break;
    bool same_time = (long long)status.st_mtim.tv_sec == seconds && (long)status.st_mtim.tv_nsec == nanoseconds;
    if (!same_time || seconds + 2 >= written)
      ok = hash_file(UINT64_C(1469598103934665603), line + consumed) == content;
    if (ok) ++entries;
  }
  fclose(file);
  return ok && entries > 0;
}
