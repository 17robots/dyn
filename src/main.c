#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "board.h"
#include "dyn_compact.h"
#include "ir.h"
#include "ir_dump.h"
#include "emit_c.h"
#include "frontend.h"
#include "native_opt.h"
#include "native_cpu.h"
#include "native_asm.h"
#include "link_elf.h"
#include "asm.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#ifndef DYN_VERSION
#define DYN_VERSION "0.1.0-dev"
#endif

extern char *realpath(const char *, char *);
static bool native_link_matches(const char *path, const char *name) {
  const char *slash = strrchr(path, '/');
  const char *bslash = strrchr(path, '\\');
  const char *sep = (!slash || (bslash && bslash > slash)) ? bslash : slash;
  const char *base = sep ? sep + 1 : path;
  size_t name_length = strlen(name), base_length = strlen(base);
  /* Windows MSVC `<name>.lib` and macOS `<Name>.framework`. */
  if (base_length == name_length + 4 && !memcmp(base, name, name_length) && !strcmp(base + name_length, ".lib"))
    return true;
  if (base_length == name_length + 10 && !memcmp(base, name, name_length) && !strcmp(base + name_length, ".framework"))
    return true;
  if (base_length < 3 + name_length || strncmp(base, "lib", 3) || memcmp(base + 3, name, name_length)) return false;
  const char *suffix = base + 3 + name_length;
  return !strcmp(suffix, ".so") || !strncmp(suffix, ".so.", 4) || !strcmp(suffix, ".dylib") ||
         !strcmp(suffix, ".dll.a") || !strcmp(suffix, ".lib");
}
static char *native_link_in_directory(const DynContext *context, const char *directory, const char *name) {
  const char *kernel = dyn_context_target(context)->kernel;
  bool is_darwin = !strcmp(kernel, "darwin");
  bool is_windows = !strcmp(kernel, "windows");
  char filename[160], candidate[4096];
  if (is_darwin) {
    /* Support `#link("Metal.framework")` or `#link("Metal")` finding a framework bundle. */
    size_t nlen = strlen(name);
    if (nlen > 10 && !strcmp(name + nlen - 10, ".framework")) {
      if (snprintf(candidate, sizeof(candidate), "%s/%s", directory, name) < (int)sizeof(candidate)) {
        char *r = realpath(candidate, NULL);
        if (r) return r;
      }
    } else if (snprintf(candidate, sizeof(candidate), "%s/%s.framework", directory, name) < (int)sizeof(candidate)) {
      char *r = realpath(candidate, NULL);
      if (r) return r;
    }
  }
  const char *format = is_darwin ? "lib%s.dylib" : is_windows ? "lib%s.dll.a" : "lib%s.so";
  if (snprintf(filename, sizeof(filename), format, name) < (int)sizeof(filename) &&
      snprintf(candidate, sizeof(candidate), "%s/%s", directory, filename) < (int)sizeof(candidate)) {
    char *resolved = realpath(candidate, NULL);
    if (resolved) return resolved;
  }
  if (is_windows) {
    /* MSVC import/static library naming: `<name>.lib` and `lib<name>.lib`. */
    const char *win_fmts[2] = {"%s.lib", "lib%s.lib"};
    for (int i = 0; i < 2; ++i) {
      if (snprintf(filename, sizeof(filename), win_fmts[i], name) < (int)sizeof(filename) &&
          snprintf(candidate, sizeof(candidate), "%s/%s", directory, filename) < (int)sizeof(candidate)) {
        char *resolved = realpath(candidate, NULL);
        if (resolved) return resolved;
      }
    }
    return NULL;
  }
  if (strcmp(kernel, "linux")) return NULL;
  if (snprintf(filename, sizeof(filename), format, name) >= (int)sizeof(filename)) return NULL;
  DIR *entries = opendir(directory);
  if (!entries) return NULL;
  size_t prefix = strlen(filename);
  struct dirent *entry;
  char *resolved = NULL;
  while ((entry = readdir(entries))) {
    if (strncmp(entry->d_name, filename, prefix) || entry->d_name[prefix] != '.') continue;
    if (snprintf(candidate, sizeof(candidate), "%s/%s", directory, entry->d_name) >= (int)sizeof(candidate)) continue;
    resolved = realpath(candidate, NULL);
    if (resolved) break;
  }
  closedir(entries);
  return resolved;
}
static char *native_link_in_keg_root(const DynContext *context, const char *opt_root, const char *name) {
  DIR *entries = opendir(opt_root);
  if (!entries) return NULL;
  struct dirent *entry;
  char lib_dir[4096];
  char *resolved = NULL;
  while ((entry = readdir(entries))) {
    if (entry->d_name[0] == '.') continue;
    if (snprintf(lib_dir, sizeof(lib_dir), "%s/%s/lib", opt_root, entry->d_name) >= (int)sizeof(lib_dir)) continue;
    resolved = native_link_in_directory(context, lib_dir, name);
    if (resolved) break;
  }
  closedir(entries);
  return resolved;
}
static char *find_native_link(const DynContext *context, const char *name) {
  const char *configured = getenv("DYN_LIBRARY_PATH");
  if (configured && *configured) {
    const char *at = configured;
    while (*at) {
      const char *end = strchr(at, DYN_PATH_SEPARATOR);
      if (!end) end = at + strlen(at);
      if (end > at && (size_t)(end - at) < 4096) {
        char directory[4096];
        memcpy(directory, at, (size_t)(end - at));
        directory[end - at] = 0;
        char *found = native_link_in_directory(context, directory, name);
        if (found) return found;
      }
      at = *end ? end + 1 : end;
    }
  }
  /* Android system libraries come from Dyn's import stubs: a host has no
     bionic libraries to link against, and the NDK is not needed. */
  if (!strcmp(dyn_context_target(context)->libc, "bionic")) {
    char stub[4096], file[160];
    if (snprintf(file, sizeof(file), "android/lib%s.so", name) < (int)sizeof(file) &&
        dyn_host_runtime_file(file, stub, sizeof(stub)))
      return strdup(stub);
    return NULL;
  }
  /* Prefer our supported libSystem ABI metadata; fall back to the target SDK. */
  if (!strcmp(dyn_context_target(context)->kernel, "darwin")) {
    if (!strcmp(name, "System")) {
      char stub[4096];
      if (dyn_host_runtime_file("libSystem.tbd", stub, sizeof(stub))) return strdup(stub);
      return strdup("-lSystem");
    }
    /* Framework link request: `#link("framework:Metal")` or `#link("Metal.framework")`. */
    const char *fw = NULL;
    size_t fwlen = 0;
    if (!strncmp(name, "framework:", 10) && name[10]) {
      fw = name + 10;
      fwlen = strlen(fw);
    } else {
      size_t nlen = strlen(name);
      if (nlen > 10 && !strcmp(name + nlen - 10, ".framework")) {
        fw = name;
        fwlen = nlen - 10;
      }
    }
    if (fw && fwlen > 0 && fwlen < 128) {
      static const char *fw_dirs[] = {"/System/Library/Frameworks", "/Library/Frameworks"};
      char bundle[4096];
      for (size_t i = 0; i < 2; ++i) {
        if (snprintf(bundle, sizeof(bundle), "%s/%.*s.framework", fw_dirs[i], (int)fwlen, fw) < (int)sizeof(bundle)) {
          char *r = realpath(bundle, NULL);
          if (r) return r;
        }
      }
      char flag[160];
      if (snprintf(flag, sizeof(flag), "-framework %.*s", (int)fwlen, fw) < (int)sizeof(flag))
        return strdup(flag);
    }
  }
  static const char *directories[] = {
      "/usr/lib",
      "/usr/local/lib",
      "/lib",
      "/usr/lib/x86_64-linux-gnu",
      "/lib/x86_64-linux-gnu",
      "/usr/lib/riscv64-linux-gnu",
      "/lib/riscv64-linux-gnu",
      "/usr/lib/aarch64-linux-gnu",
      "/lib/aarch64-linux-gnu",
      "/opt/homebrew/lib",
  };
  for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i) {
    char *found = native_link_in_directory(context, directories[i], name);
    if (found) return found;
  }
  /* Generic Homebrew keg-only discovery on macOS (openssl@3, sqlite, curl, libarchive, ...). */
  if (!strcmp(dyn_context_target(context)->kernel, "darwin")) {
    const char *brew_prefix = getenv("HOMEBREW_PREFIX");
    if (brew_prefix && *brew_prefix) {
      char brew_lib[4096], brew_opt[4096];
      if (snprintf(brew_lib, sizeof(brew_lib), "%s/lib", brew_prefix) < (int)sizeof(brew_lib)) {
        char *found = native_link_in_directory(context, brew_lib, name);
        if (found) return found;
      }
      if (snprintf(brew_opt, sizeof(brew_opt), "%s/opt", brew_prefix) < (int)sizeof(brew_opt)) {
        char *found = native_link_in_keg_root(context, brew_opt, name);
        if (found) return found;
      }
    }
    static const char *keg_roots[] = {"/opt/homebrew/opt", "/usr/local/opt"};
    for (size_t i = 0; i < sizeof(keg_roots) / sizeof(keg_roots[0]); ++i) {
      char *found = native_link_in_keg_root(context, keg_roots[i], name);
      if (found) return found;
    }
  }
  /* Generic MSYS2 / vcpkg / standard library discovery on Windows. */
  if (!strcmp(dyn_context_target(context)->kernel, "windows")) {
    const char *msys_prefix = getenv("MSYSTEM_PREFIX");
    if (msys_prefix && *msys_prefix) {
      char msys_lib[4096];
      if (snprintf(msys_lib, sizeof(msys_lib), "%s/lib", msys_prefix) < (int)sizeof(msys_lib)) {
        char *found = native_link_in_directory(context, msys_lib, name);
        if (found) return found;
      }
    }
    const char *vcpkg_root = getenv("VCPKG_ROOT");
    if (vcpkg_root && *vcpkg_root) {
      char vcpkg_lib[4096];
      if (snprintf(vcpkg_lib, sizeof(vcpkg_lib), "%s/installed/x64-windows/lib", vcpkg_root) < (int)sizeof(vcpkg_lib)) {
        char *found = native_link_in_directory(context, vcpkg_lib, name);
        if (found) return found;
      }
    }
    static const char *win_dirs[] = {
        "/clang64/lib",
        "C:/msys64/clang64/lib",
        "C:/msys64/ucrt64/lib",
        "C:/msys64/mingw64/lib",
        "C:/Program Files/OpenSSL-Win64/lib/VC/x64/MD",
    };
    for (size_t i = 0; i < sizeof(win_dirs) / sizeof(win_dirs[0]); ++i) {
      char *found = native_link_in_directory(context, win_dirs[i], name);
      if (found) return found;
    }
  }
  return NULL;
}

static uint32_t source_file_direct_caps(const DynSource *s) {
  uint32_t caps = 0;
  if (!s) return 0;
  if (s->raw) caps |= DYN_CAP_RAW;
  const ExpSnapshotTree *tree = dyn_compact_tree(s);
  if (tree && tree->root != UINT32_MAX) {
    for (uint32_t id = tree->nodes[tree->root].first; id != UINT32_MAX; id = tree->nodes[id].next) {
      uint16_t k = tree->nodes[id].kind;
      if (k == SRC_FILE_DIRECTIVE) {
        for (uint32_t item = tree->nodes[id].first; item != UINT32_MAX; item = tree->nodes[item].next) {
          if (tree->nodes[item].kind == SRC_LINK) caps |= DYN_CAP_FFI;
          else if (tree->nodes[item].kind == SRC_RAW) caps |= DYN_CAP_RAW;
        }
      } else if (k == SRC_LINK) {
        caps |= DYN_CAP_FFI;
      } else if (k == SRC_DECLARATION) {
        uint32_t first = tree->nodes[id].first;
        if (first != UINT32_MAX) {
          uint16_t fk = tree->nodes[first].kind;
          if (fk == SRC_EXTERN_FN || fk == SRC_EXTERN_VARIABLE) caps |= DYN_CAP_FFI;
        }
      }
    }
    for (uint32_t n = 0; n < tree->count; ++n) {
      if (tree->nodes[n].kind == EXP_ASM) {
        caps |= DYN_CAP_RAW;
        break;
      }
    }
  }
  return caps;
}

static uint32_t path_std_caps(const char *path) {
  if (!path) return 0;
  if (strstr(path, "/std/fs/") || strstr(path, "\\std\\fs\\")) return DYN_CAP_FS;
  if (strstr(path, "/std/net/") || strstr(path, "\\std\\net\\")) return DYN_CAP_NET;
  if (strstr(path, "/std/process/") || strstr(path, "\\std\\process\\")) return DYN_CAP_PROCESS;
  if (strstr(path, "/std/os/") || strstr(path, "\\std\\os\\")) return DYN_CAP_ENV;
  if (strstr(path, "/std/dynlib/") || strstr(path, "\\std\\dynlib\\")) return DYN_CAP_FFI;
  if (strstr(path, "/core/c/") || strstr(path, "\\core\\c\\")) return DYN_CAP_FFI;
  if (strstr(path, "/core/arch/") || strstr(path, "\\core\\arch\\")) return DYN_CAP_RAW;
  if (strstr(path, "/core/embedded/") || strstr(path, "\\core\\embedded\\")) return DYN_CAP_RAW;
  if (strstr(path, "/vendor/") || strstr(path, "\\vendor\\")) return DYN_CAP_FFI;
  return 0;
}

static void format_caps(uint32_t mask, char *buf, size_t cap) {
  if (mask == 0) { snprintf(buf, cap, "pure"); return; }
  static const struct { uint32_t bit; const char *name; } table[] = {
      {DYN_CAP_FS, "fs"}, {DYN_CAP_NET, "net"}, {DYN_CAP_PROCESS, "process"},
      {DYN_CAP_ENV, "env"}, {DYN_CAP_FFI, "ffi"}, {DYN_CAP_RAW, "raw"}, {DYN_CAP_CHECK, "check"},
  };
  size_t pos = 0;
  buf[0] = 0;
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
    if (!(mask & table[i].bit)) continue;
    int n = snprintf(buf + pos, cap - pos, "%s%s", pos ? ", " : "", table[i].name);
    if (n > 0 && pos + (size_t)n < cap) pos += (size_t)n;
  }
}

static bool extract_dep_name(const char *path, char *out, size_t cap, char *dep_root, size_t root_cap) {
  if (!path) return false;
  const char *p = strstr(path, "/deps/");
  size_t prefix_len = 6;
  if (!p) { p = strstr(path, "\\deps\\"); }
  if (!p) {
    if (!strncmp(path, "deps/", 5) || !strncmp(path, "deps\\", 5)) { p = path; prefix_len = 5; }
    else return false;
  }
  const char *name_start = p + prefix_len;
  const char *name_end = name_start;
  while (*name_end && *name_end != '/' && *name_end != '\\') ++name_end;
  size_t nlen = (size_t)(name_end - name_start);
  if (!nlen || nlen >= cap) return false;
  memcpy(out, name_start, nlen);
  out[nlen] = 0;
  if (dep_root && root_cap) {
    size_t rlen = (size_t)(name_end - path);
    if (rlen < root_cap) { memcpy(dep_root, path, rlen); dep_root[rlen] = 0; }
    else dep_root[0] = 0;
  }
  return true;
}

static int check_dependency_capabilities(const DynSources *sources, const char *input_path, bool print_caps) {
  if (!sources || sources->count == 0) return 0;
  /* Find project directory holding dyn.dcf (walk up from input_path if needed). */
  char proj_dir[4096] = {0};
  if (input_path) {
    if (dyn_path_is_directory(input_path)) snprintf(proj_dir, sizeof(proj_dir), "%s", input_path);
    else {
      const char *slash = strrchr(input_path, '/');
      if (slash && (size_t)(slash - input_path) < sizeof(proj_dir)) {
        size_t n = (size_t)(slash - input_path);
        memcpy(proj_dir, input_path, n);
        proj_dir[n] = 0;
      } else {
        snprintf(proj_dir, sizeof(proj_dir), ".");
      }
    }
  }
  DynDepAllow *allows = NULL;
  size_t allow_count = 0;
  if (proj_dir[0]) {
    if (!dyn_package_read_allows(proj_dir, &allows, &allow_count))
      return 1;
  }
  /* Collect distinct deps/<name> packages present in loaded sources. */
  typedef struct { char name[128]; char root[4096]; uint32_t caps; char binary_blob[256]; } DepSummary;
  DepSummary *deps = NULL;
  size_t dep_count = 0, dep_cap = 0;
  const DynModuleTable *mt = &sources->modules;
  bool *visited_mods = mt->count ? calloc(mt->count, sizeof(bool)) : NULL;
  uint32_t *mod_queue = mt->count ? malloc(mt->count * sizeof(uint32_t)) : NULL;
  for (size_t i = 0; i < sources->count; ++i) {
    const DynSource *src = &sources->items[i];
    if (dyn_source_target_enabled(src) == 0) continue;
    char dname[128], droot[4096];
    if (!extract_dep_name(src->path, dname, sizeof(dname), droot, sizeof(droot))) continue;
    size_t idx = dep_count;
    for (size_t k = 0; k < dep_count; ++k)
      if (!strcmp(deps[k].name, dname)) { idx = k; break; }
    if (idx == dep_count) {
      if (dep_count == dep_cap) {
        size_t nc = dep_cap ? dep_cap * 2 : 8;
        DepSummary *nd = realloc(deps, nc * sizeof(*nd));
        if (!nd) { free(visited_mods); free(mod_queue); free(deps); dyn_package_free_allows(allows, allow_count); return 2; }
        deps = nd; dep_cap = nc;
      }
      memset(&deps[idx], 0, sizeof(deps[idx]));
      snprintf(deps[idx].name, sizeof(deps[idx].name), "%s", dname);
      snprintf(deps[idx].root, sizeof(deps[idx].root), "%s", droot);
      if (droot[0] && dyn_package_find_binary_blob(droot, deps[idx].binary_blob, sizeof(deps[idx].binary_blob)))
        deps[idx].caps |= DYN_CAP_FFI;
      ++dep_count;
    }
    deps[idx].caps |= source_file_direct_caps(src);
    /* BFS the true module import graph starting from this file's module_id. */
    if (visited_mods && mod_queue && src->module_id < mt->count) {
      memset(visited_mods, 0, mt->count * sizeof(bool));
      size_t qh = 0, qt = 0;
      visited_mods[src->module_id] = true;
      mod_queue[qt++] = src->module_id;
      while (qh < qt) {
        uint32_t cur = mod_queue[qh++];
        const DynModuleInfo *mi = &mt->modules[cur];
        for (size_t ai = 0; ai < mi->alias_count; ++ai) {
          uint32_t target_mod = mi->aliases[ai].module_id;
          if (target_mod < mt->count && !visited_mods[target_mod]) {
            visited_mods[target_mod] = true;
            mod_queue[qt++] = target_mod;
          }
        }
      }
      for (size_t j = 0; j < sources->count; ++j) {
        const DynSource *ds = &sources->items[j];
        if (ds->module_id >= mt->count || !visited_mods[ds->module_id]) continue;
        if (dyn_source_target_enabled(ds) == 0) continue;
        deps[idx].caps |= path_std_caps(ds->path);
        char other[128];
        if (extract_dep_name(ds->path, other, sizeof(other), NULL, 0))
          deps[idx].caps |= source_file_direct_caps(ds);
      }
    }
  }
  free(visited_mods);
  free(mod_queue);
  int status = 0;
  for (size_t k = 0; k < dep_count; ++k) {
    if (print_caps) {
      char cbuf[128];
      format_caps(deps[k].caps, cbuf, sizeof(cbuf));
      printf("deps/%-20s %s\n", deps[k].name, cbuf);
    }
    for (size_t a = 0; a < allow_count; ++a) {
      if (strcmp(allows[a].name, deps[k].name) != 0 || !allows[a].has_allow) continue;
      uint32_t disallowed = deps[k].caps & ~allows[a].allow_mask;
      if (disallowed) {
        char got[128], permitted[128];
        format_caps(disallowed, got, sizeof(got));
        format_caps(allows[a].allow_mask, permitted, sizeof(permitted));
        fprintf(stderr, "error: dependency 'deps/%s' uses disallowed capability [%s] (dyn.dcf allow = [%s])\n",
                deps[k].name, got, allows[a].allow_mask ? permitted : "");
        if (deps[k].binary_blob[0] && (disallowed & DYN_CAP_FFI))
          fprintf(stderr, "note: prebuilt binary file found in deps/%s/%s\n", deps[k].name, deps[k].binary_blob);
        status = 1;
      }
    }
  }
  free(deps);
  dyn_package_free_allows(allows, allow_count);
  return status;
}

static int add_source_native_links(const DynContext *context, const DynSources *sources, DynOptions *options) {
  char names[32][128];
  size_t name_count = 0;
  for (size_t i = 0; i < sources->count; ++i) {
    if (dyn_source_target_enabled(&sources->items[i]) == 0) continue;
    const ExpSnapshotTree *compact = dyn_compact_tree(&sources->items[i]);
    if (!compact) return 2;
    for (uint32_t id = compact->nodes[compact->root].first; id != UINT32_MAX; id = compact->nodes[id].next) {
      if (!dyn_work_step(&sources->items[i].context, 1)) return 2;
      if (compact->nodes[id].kind != SRC_FILE_DIRECTIVE) continue;
      for (uint32_t item = compact->nodes[id].first; item != UINT32_MAX; item = compact->nodes[item].next) {
        if (compact->nodes[item].kind != SRC_LINK) continue;
        uint32_t value = dyn_compact_field(compact, item, EXP_ROLE_LIBRARY);
        if (value == UINT32_MAX) return 2;
        uint32_t start = compact->nodes[value].start, end = compact->nodes[value].end;
        if (end <= start + 2 || end - start - 2 >= sizeof(names[0])) {
          fprintf(stderr, "error: invalid #file(link(...)) library in %s\n", sources->items[i].path);
          return 1;
        }
        char name[128];
        size_t length = (size_t)(end - start - 2);
        memcpy(name, sources->items[i].text + start + 1, length);
        name[length] = 0;
        for (size_t byte = 0; byte < length; ++byte)
          if (!(name[byte] == '_' || name[byte] == '-' || name[byte] == '.' || (name[byte] >= '0' && name[byte] <= '9') || (name[byte] >= 'A' && name[byte] <= 'Z') || (name[byte] >= 'a' && name[byte] <= 'z'))) {
            fprintf(stderr, "error: invalid #file(link(...)) library '%s' in %s\n", name, sources->items[i].path);
            return 1;
          }
        bool duplicate = false;
        for (size_t j = 0; j < name_count; ++j)
          if (!strcmp(names[j], name)) {
            duplicate = true;
            break;
          }
        if (!duplicate) {
          if (name_count == 32) {
            fprintf(stderr, "error: too many native libraries\n");
            return 2;
          }
          strcpy(names[name_count++], name);
        }
      }
    }
  }
  for (size_t i = 0; i < name_count; ++i) {
    bool supplied = false;
    for (size_t j = 0; j < options->link_input_count; ++j)
      if (native_link_matches(options->link_inputs[j], names[i])) {
        supplied = true;
        break;
      }
    if (supplied) continue;
    char *library = find_native_link(context, names[i]);
    if (!library) {
      fprintf(stderr, "error: package requires native library '%s' for %s; install " "its development package, set DYN_LIBRARY_PATH, or pass --link\n", names[i], dyn_context_target(context)->kernel);
      return 1;
    }
    if (options->link_input_count == 64) {
      free(library);
      fprintf(stderr, "error: at most 64 native link inputs are supported\n");
      return 2;
    }
    options->link_inputs[options->link_input_count++] = library;
  }
  return 0;
}
static double elapsed_ms(struct timespec start) {
  struct timespec end;
  clock_gettime(CLOCK_MONOTONIC, &end);
  return (double)(end.tv_sec - start.tv_sec) * 1000.0 + (double)(end.tv_nsec - start.tv_nsec) / 1000000.0;
}
static struct timespec timer_start(void) {
  struct timespec value;
  clock_gettime(CLOCK_MONOTONIC, &value);
  return value;
}
/* Every supported target uses independent emission. */
/* Release builds consume the input IR's expressions and statements. */
static int emit_native(const DynSource *source, DynIrProgram *input, const char *object, const char *asm_path, const DynOptions *options) {
  const DynIrProgram *ir = input;
  bool report = true;
  struct timespec phase = timer_start();
  DynNativeOptimization optimized = {0};
  if (options->release) {
    unsigned level = options->optimization.level ? options->optimization.level : 2;
    if (!dyn_native_optimize_owned(source, input, level, !options->debug_info, &optimized)) return 2;
    ir = &optimized.ir;
  }
  int result = !strcmp(dyn_context_target(&source->context)->arch, "wasm32") ? dyn_wasm_object(source, ir, object, !options->release, report) : dyn_native_object(source, ir, object, !options->release, options->debug_info, options->shared, report);
  if (!result && asm_path)
    result = !strcmp(dyn_context_target(&source->context)->arch, "wasm32") ? dyn_wasm_assembly(source, ir, asm_path, !options->release, report) : dyn_native_assembly(object, asm_path);
  if (options->release) dyn_native_optimization_free(&optimized);
  if (options->timings) fprintf(stderr, "timing detail native emit %.3f ms\n", elapsed_ms(phase));
  return result;
}

#if defined(__SANITIZE_ADDRESS__)
#define DYN_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define DYN_SANITIZED 1
#endif
#endif
#ifndef DYN_SANITIZED
#define DYN_SANITIZED 0
#endif

static bool is_command(const DynOptions *o, const char *s) {
  return strcmp(o->command, s) == 0;
}
static int emit_ir_dump(const DynSources *sources, const char *main_path,
                        const DynOptions *options) {
  DynSource merged = {0};
  int result = dyn_sources_merge(sources, main_path, &merged);
  if (result) return result;
  DynAstProgram ast = {0};
  DynIrProgram ir = {0};
  DynAnalysisResult analyzed = dyn_analyze(&merged, &ast,
      (DynAnalysisOptions){.main_path = main_path, .require_main = !options->shared});
  if (!analyzed.checked) result = 1;
  else if (!dyn_ir_lower_structural(&ast, &merged, &ir)) {
    fprintf(stderr, "error: failed to lower structural Dyn IR\n");
    result = 2;
  }
  dyn_ast_program_free(&ast);
  if (!result && !options->output) {
    result = dyn_ir_dump(stdout, &ir, dyn_context_target(&merged.context));
    if (fflush(stdout) || ferror(stdout)) result = 2;
  } else if (!result) {
    size_t length = strlen(options->output);
    char *temporary = length <= SIZE_MAX - 12 ? malloc(length + 12) : NULL;
    if (!temporary) result = 2;
    else {
      memcpy(temporary, options->output, length);
      memcpy(temporary + length, ".tmp.XXXXXX", 12);
      int descriptor = mkstemp(temporary);
      if (descriptor < 0) result = 2;
      else {
        FILE *stream = fdopen(descriptor, "wb");
        if (!stream) { close(descriptor); result = 2; }
        else {
          result = dyn_ir_dump(stream, &ir, dyn_context_target(&merged.context));
          if (fflush(stream) || ferror(stream)) result = 2;
          if (fclose(stream)) result = 2;
        }
        if (!result && rename(temporary, options->output)) result = 2;
        if (result) remove(temporary);
      }
      free(temporary);
    }
  }
  if (result == 2) fprintf(stderr, "error: failed to write Dyn IR dump\n");
  dyn_ir_free(&ir);
  dyn_source_free(&merged);
  return result;
}
static int emit_c_output(const DynSources *sources, const char *main_path,
                         const DynOptions *options) {
  DynSource merged = {0};
  int result = dyn_sources_merge(sources, main_path, &merged);
  if (result) return result;
  DynAstProgram ast = {0};
  DynIrProgram ir = {0};
  DynAnalysisResult analyzed = dyn_analyze(&merged, &ast,
      (DynAnalysisOptions){.main_path = main_path, .require_main = !options->shared && !options->emit_header});
  if (!analyzed.checked) result = 1;
  else if (!dyn_ir_lower_structural(&ast, &merged, &ir)) {
    fprintf(stderr, "error: failed to lower Dyn IR for C emission\n");
    result = 2;
  }
  dyn_ast_program_free(&ast);
  if (!result && !options->output) {
    result = options->emit_header ? dyn_emit_header(stdout, &ir) : dyn_emit_c(stdout, &ir);
    if (fflush(stdout) || ferror(stdout)) result = 2;
  } else if (!result) {
    size_t length = strlen(options->output);
    char *temporary = length <= SIZE_MAX - 12 ? malloc(length + 12) : NULL;
    if (!temporary) result = 2;
    else {
      memcpy(temporary, options->output, length);
      memcpy(temporary + length, ".tmp.XXXXXX", 12);
      int descriptor = mkstemp(temporary);
      if (descriptor < 0) result = 2;
      else {
        FILE *stream = fdopen(descriptor, "wb");
        if (!stream) { close(descriptor); result = 2; }
        else {
          result = options->emit_header ? dyn_emit_header(stream, &ir) : dyn_emit_c(stream, &ir);
          if (fflush(stream) || ferror(stream)) result = 2;
          if (fclose(stream)) result = 2;
        }
        if (!result && rename(temporary, options->output)) result = 2;
        if (result) remove(temporary);
      }
      free(temporary);
    }
  }
  if (result == 2) fprintf(stderr, "error: failed to write %s output\n", options->emit_header ? "C header" : "C11");
  dyn_ir_free(&ir);
  dyn_source_free(&merged);
  return result;
}
/* A lone source file is a module of one file: its directory, with only
   that file loaded and standing for main.dyn. For `dyn test path/to/foo_test.dyn`,
   when sibling .dyn files exist in the parent directory, load the whole module
   directory so non-pub helpers resolve, and filter discovered tests to that file. */
static char single_file_directory[4096], single_file_output[4096];
static const char *single_file_name;
static const char *single_test_file_filter;

static bool str_ends_with(const char *s, const char *suffix) {
  size_t sl = strlen(s), sufl = strlen(suffix);
  return sl >= sufl && !strcmp(s + sl - sufl, suffix);
}

static bool dir_has_sibling_dyn(const char *dir, const char *exclude_name) {
  DIR *d = opendir(dir);
  if (!d) return false;
  bool found = false;
  struct dirent *entry;
  while ((entry = readdir(d))) {
    const char *name = entry->d_name;
    if (!str_ends_with(name, ".dyn")) continue;
    if (!strcmp(name, exclude_name) || !strcmp(name, DYN_HARNESS_FILE)) continue;
    found = true;
    break;
  }
  closedir(d);
  return found;
}

static bool single_file_module(DynOptions *options) {
  size_t length = strlen(options->input);
  if (length < 5 || strcmp(options->input + length - 4, ".dyn")) return false;
  FILE *f = fopen(options->input, "rb");
  if (!f) return false;
  fclose(f);
  const char *slash = strrchr(options->input, '/');
#ifdef _WIN32
  const char *back = strrchr(options->input, '\\');
  if (back && (!slash || back > slash)) slash = back;
#endif
  const char *name = slash ? slash + 1 : options->input;
  if (slash) snprintf(single_file_directory, sizeof(single_file_directory), "%.*s", (int)(slash - options->input), options->input);
  else snprintf(single_file_directory, sizeof(single_file_directory), ".");
  if (!single_file_directory[0]) snprintf(single_file_directory, sizeof(single_file_directory), "/");
  bool is_harness = options->command &&
      (!strcmp(options->command, "test") || !strcmp(options->command, "bench") || !strcmp(options->command, "fuzz"));
  if (is_harness && str_ends_with(name, "_test.dyn") && dir_has_sibling_dyn(single_file_directory, name)) {
    single_file_name = NULL;
    single_test_file_filter = name;
    dyn_sources_single_file(NULL, NULL);
    options->input = single_file_directory;
    return true;
  }
  /* `dyn build hello.dyn` writes ./hello, as for a directory named hello. */
  if (!options->output) {
    snprintf(single_file_output, sizeof(single_file_output), "%.*s", (int)(strlen(name) - 4), name);
    options->output = single_file_output;
  }
  single_file_name = name;
  single_test_file_filter = NULL;
  dyn_sources_single_file(single_file_directory, name);
  options->input = single_file_directory;
  return true;
}
static void silent_diagnostic(const char *severity, const char *path, unsigned line, unsigned column,
                              unsigned end_line, unsigned end_column, const char *message, void *data) {
  (void)severity; (void)path; (void)line; (void)column; (void)end_line; (void)end_column; (void)message; (void)data;
}
static unsigned multi_iteration_depth;
static bool create_private_temp_dir(char *buf, size_t cap, const char *root, const char *prefix) {
#ifdef _WIN32
  for (unsigned attempt = 0; attempt < 1000; ++attempt) {
    int n = snprintf(buf, cap, "%s/%s-%ld-%u", root, prefix, (long)GetCurrentProcessId(), attempt);
    if (n <= 0 || (size_t)n >= cap) return false;
    if (!mkdir(buf, 0700)) return true;
  }
  return false;
#else
  int n = snprintf(buf, cap, "%s/%s-XXXXXX", root, prefix);
  if (n <= 0 || (size_t)n >= cap) return false;
  if (!mkdtemp(buf)) return false;
  chmod(buf, 0700);
  return true;
#endif
}
static void cleanup_temp_dir_file(const char *dir, const char *file) {
  if (file && file[0]) remove(file);
  if (dir && dir[0]) rmdir(dir);
}
static char asm_temp_dir[4096];
static char *asm_objects[64];
static bool asm_object_cached[64];
static size_t asm_object_count;
static void cleanup_asm_temp(void) {
  for (size_t i = 0; i < asm_object_count; ++i) {
    if (asm_objects[i]) {
      if (!asm_object_cached[i]) remove(asm_objects[i]);
      free(asm_objects[i]);
      asm_objects[i] = NULL;
      asm_object_cached[i] = false;
    }
  }
  asm_object_count = 0;
  if (asm_temp_dir[0]) {
    rmdir(asm_temp_dir);
    asm_temp_dir[0] = 0;
  }
}
static int execute_command(DynOptions *options, const char *compiler);
/* The script a single-file run names, for its stamp; NULL for a directory. */
static char single_file_path[4200];
static const char *run_input_path(const DynOptions *options) {
  if (!single_file_name) return NULL;
  snprintf(single_file_path, sizeof(single_file_path), "%s/%s", options->input, single_file_name);
  return single_file_path;
}
/* Runs a cached program in place of the compiler, so its exit status and
   signals are the command's own. */
static int run_executable(const char *program, const DynOptions *options) {
  char **arguments = calloc(options->run_argument_count + 2, sizeof(char *));
  if (!arguments) return 2;
  arguments[0] = (char *)program;
  for (size_t k = 0; k < options->run_argument_count; ++k) arguments[k + 1] = options->run_arguments[k];
  fflush(stdout);
#ifdef _WIN32
  int result = dyn_host_spawn(arguments);
#else
  execv(program, arguments);
  int result = dyn_host_spawn(arguments);
#endif
  free(arguments);
  return result;
}

/* `dyn fix`: the certain fixes `dyn check` reports, collected and applied. */
typedef struct FixEdit {
  char *path, *replacement;
  size_t offset, length;
} FixEdit;
typedef struct FixEdits {
  FixEdit *items;
  size_t count, capacity;
  const char *root; /* Only files under this real directory change. */
  bool project;     /* root holds dyn.dcf: its deps/ is left alone. */
  bool failed;
} FixEdits;
/* Adds one edit. A second edit at the same offset is the same one unless
   both insert: then each text goes in once, so two moves that add their own
   `use` line after the last one both land. Any other clash waits for the
   next pass. */
static bool fix_add(FixEdits *edits, const char *real, size_t offset, size_t length, const char *replacement) {
  for (size_t i = 0; i < edits->count; ++i) {
    FixEdit *e = &edits->items[i];
    if (strcmp(e->path, real) || e->offset != offset) continue;
    if (e->length || length || strstr(e->replacement, replacement)) return true;
    size_t have = strlen(e->replacement), add = strlen(replacement);
    char *joined = realloc(e->replacement, have + add + 1);
    if (!joined) return false;
    memcpy(joined + have, replacement, add + 1);
    e->replacement = joined;
    return true;
  }
  if (edits->count == edits->capacity) {
    size_t capacity = edits->capacity ? 2 * edits->capacity : 32;
    FixEdit *grown = realloc(edits->items, capacity * sizeof(*grown));
    if (!grown) return false;
    edits->items = grown;
    edits->capacity = capacity;
  }
  char *path = strdup(real), *text = strdup(replacement);
  if (!path || !text) { free(path); free(text); return false; }
  edits->items[edits->count++] = (FixEdit){path, text, offset, length};
  return true;
}
static void fix_collect(const DynFixReport *fix, void *data) {
  FixEdits *edits = data;
  const char *path = fix->path;
  if (!fix->certain || !path || edits->failed) return;
  char *real = realpath(path, NULL);
  size_t root = strlen(edits->root);
  if (!real || strncmp(real, edits->root, root) || (real[root] != '/' && real[root] != '\\' && real[root])) {
    free(real);
    return;
  }
  /* deps/ under a project holds dependencies dyn get placed and dyn.lock
     pins; they are fixed upstream, not here. */
  if (edits->project && (!strncmp(real + root, "/deps/", 6) || !strncmp(real + root, "\\deps\\", 6))) {
    free(real);
    return;
  }
  /* A fix with a second edit lands whole or waits: its own edit offset is
     taken means another fix got there first this pass. */
  for (size_t i = 0; i < edits->count; ++i)
    if (!strcmp(edits->items[i].path, real) && edits->items[i].offset == fix->offset) {
      free(real);
      return;
    }
  if (!fix_add(edits, real, fix->offset, fix->length, fix->replacement) ||
      (fix->also && !fix_add(edits, real, fix->also_offset, fix->also_length, fix->also)))
    edits->failed = true;
  free(real);
}
static int fix_order(const void *left, const void *right) {
  const FixEdit *a = left, *b = right;
  int path = strcmp(a->path, b->path);
  if (path) return path;
  return a->offset < b->offset ? 1 : a->offset > b->offset ? -1 : 0;
}
/* Applies the edits of one file, last first so earlier offsets hold. An
   edit that overlaps one already applied waits for the next pass. */
static size_t fix_file(const FixEdit *edits, size_t count) {
  FILE *in = fopen(edits[0].path, "rb");
  if (!in) return 0;
#ifndef _WIN32
  struct stat orig_st;
  bool have_stat = fstat(fileno(in), &orig_st) == 0;
#endif
  char *text = NULL;
  size_t length = 0, capacity = 0;
  for (;;) {
    if (length == capacity) {
      capacity = capacity ? 2 * capacity : 65536;
      char *grown = realloc(text, capacity);
      if (!grown) { free(text); fclose(in); return 0; }
      text = grown;
    }
    size_t got = fread(text + length, 1, capacity - length, in);
    length += got;
    if (!got) break;
  }
  bool read_failed = ferror(in) != 0;
  fclose(in);
  if (read_failed) {
    free(text);
    fprintf(stderr, "error: cannot read %s\n", edits[0].path);
    return 0;
  }
  size_t applied = 0, limit = length;
  for (size_t i = 0; i < count; ++i) {
    const FixEdit *e = &edits[i];
    if (e->offset > length || e->length > length - e->offset || e->offset + e->length > limit) continue;
    size_t extra = strlen(e->replacement);
    char *next = malloc(length - e->length + extra + 1);
    if (!next) break;
    memcpy(next, text, e->offset);
    memcpy(next + e->offset, e->replacement, extra);
    memcpy(next + e->offset + extra, text + e->offset + e->length, length - e->offset - e->length);
    length = length - e->length + extra;
    free(text);
    text = next;
    limit = e->offset;
    ++applied;
  }
  if (applied) {
    size_t path_length = strlen(edits[0].path);
    char *temporary = malloc(path_length + 24);
    FILE *out = NULL;
#ifndef _WIN32
    if (temporary) {
      snprintf(temporary, path_length + 24, "%s.dyn-fix-XXXXXX", edits[0].path);
      int fd = mkstemp(temporary);
      if (fd >= 0) {
        if (have_stat) (void)fchmod(fd, orig_st.st_mode & 07777);
        out = fdopen(fd, "wb");
        if (!out) { close(fd); unlink(temporary); }
      }
    }
#else
    out = temporary ? (snprintf(temporary, path_length + 24, "%s.dyn-fix", edits[0].path), fopen(temporary, "wb")) : NULL;
#endif
    bool written = out && fwrite(text, 1, length, out) == length;
    if (out && fclose(out)) written = false;
#ifdef _WIN32
    /* rename does not replace an existing file on Windows. */
    if (written) remove(edits[0].path);
#endif
    if (!written || rename(temporary, edits[0].path)) {
      if (temporary) remove(temporary);
      fprintf(stderr, "error: cannot write %s\n", edits[0].path);
      applied = 0;
    }
    free(temporary);
  }
  free(text);
  return applied;
}
/* The targets of --targets a,b,... or --all-targets, in table order for
   --all-targets. Returns how many were stored, or SIZE_MAX after reporting
   an unknown name. */
enum { FIX_TARGETS_MAX = 64 };
static size_t selected_targets(const DynOptions *options, const char **names) {
  size_t count = 0;
  if (options->all_targets) {
    for (const DynTarget *target; count < FIX_TARGETS_MAX && (target = dyn_target_at(count));) names[count++] = target->name;
    return count;
  }
  for (const char *at = options->targets; *at && count < FIX_TARGETS_MAX;) {
    const char *end = strchr(at, ',');
    size_t length = end ? (size_t)(end - at) : strlen(at);
    const DynTarget *found = NULL;
    for (size_t i = 0; dyn_target_at(i) && !found; ++i)
      if (strlen(dyn_target_at(i)->name) == length && !strncmp(dyn_target_at(i)->name, at, length)) found = dyn_target_at(i);
    if (!found) {
      fprintf(stderr, "error: unknown target '%.*s' in --targets\n", (int)length, at);
      return SIZE_MAX;
    }
    names[count++] = found->name;
    at += length + (end != NULL);
  }
  return count;
}
/* `dyn check --targets`/`--all-targets`: one check per target, each with
   its own #target files. Diagnostics follow a `check TARGET` line; the
   last line counts the targets that passed. */
static int check_targets(const DynOptions *options, const char *compiler) {
  const char *names[FIX_TARGETS_MAX];
  size_t count = selected_targets(options, names);
  if (count == SIZE_MAX) return 2;
  size_t failed = 0;
  int status = 0;
  ++multi_iteration_depth;
  for (size_t i = 0; i < count; ++i) {
    DynOptions one = *options;
    one.command = options->fix_vet ? "vet" : "check";
    one.target = names[i];
    one.target_set = true;
    one.targets = NULL;
    one.all_targets = false;
    one.quiet = true;
    if (!options->quiet) {
      printf("%s %s\n", one.command, names[i]);
      fflush(stdout);
    }
    int result = execute_command(&one, compiler);
    if (result) {
      ++failed;
      if (result > status) status = result;
    }
  }
  --multi_iteration_depth;
  if (!options->quiet) {
    printf("%zu of %zu targets ok\n", count - failed, count);
    fflush(stdout);
  }
  return status;
}
static int fix_command(DynOptions *options, const char *compiler) {
  if (!options->input || (!dyn_path_is_directory(options->input) && !single_file_module(options))) {
    fprintf(stderr, "error: fix requires a module directory or a .dyn file\n");
    return 2;
  }
  char *root = realpath(options->input, NULL);
  if (!root) { fprintf(stderr, "error: cannot resolve %s\n", options->input); return 2; }
  /* --targets/--all-targets: every pass checks each target, so files kept
     only for another target (#target(os: windows)) are fixed too. */
  const char *names[FIX_TARGETS_MAX];
  size_t target_count = 1;
  if (options->targets || options->all_targets) {
    target_count = selected_targets(options, names);
    if (target_count == SIZE_MAX) { free(root); return 2; }
  }
  size_t total = 0;
  char *manifest = dyn_path_is_directory(root) ? dyn_path_join(root, "dyn.dcf") : NULL;
  bool project = manifest && access(manifest, F_OK) == 0;
  free(manifest);
  ++multi_iteration_depth;
  for (unsigned pass = 0; pass < 16; ++pass) {
    FixEdits edits = {.root = root, .project = project};
    dyn_diagnostic_fix_sink(fix_collect, &edits);
    for (size_t t = 0; t < target_count && !edits.failed; ++t) {
      DynOptions check = *options;
      check.command = options->fix_vet ? "vet" : "check";
      check.fix_pass = true;
      check.no_cache = true;
      if (options->targets || options->all_targets) {
        check.target = names[t];
        check.target_set = true;
        check.targets = NULL;
        check.all_targets = false;
      }
      (void)execute_command(&check, compiler);
    }
    dyn_diagnostic_fix_sink(NULL, NULL);
    size_t applied = 0;
    if (!edits.failed && edits.count) {
      qsort(edits.items, edits.count, sizeof(*edits.items), fix_order);
      for (size_t first = 0; first < edits.count;) {
        size_t last = first + 1;
        while (last < edits.count && !strcmp(edits.items[last].path, edits.items[first].path)) ++last;
        if (options->fix_dry_run) {
          size_t count = last - first;
          if (!options->quiet) printf("would fix %zu in %s\n", count, edits.items[first].path);
          applied += count;
        } else {
          size_t done = fix_file(edits.items + first, last - first);
          if (done && !options->quiet) printf("fixed %zu in %s\n", done, edits.items[first].path);
          applied += done;
        }
        first = last;
      }
    }
    for (size_t i = 0; i < edits.count; ++i) { free(edits.items[i].path); free(edits.items[i].replacement); }
    free(edits.items);
    total += applied;
    if (!applied || options->fix_dry_run) break;
  }
  --multi_iteration_depth;
  free(root);
  if (options->fix_dry_run) {
    if (!options->quiet) printf("%zu fixes would be applied (dry run)\n", total);
    return total ? 1 : 0;
  }
  if (!options->quiet) printf("%zu fixes applied\n", total);
  /* What is left needs a person: report it as check (or vet) would. */
  if (options->targets || options->all_targets) return check_targets(options, compiler);
  DynOptions check = *options;
  check.command = options->fix_vet ? "vet" : "check";
  return execute_command(&check, compiler);
}
static bool strbuf_append(char **buf, size_t *len, size_t *cap, const char *text) {
  size_t add = strlen(text);
  if (*len + add + 1 > *cap) {
    size_t next = *cap ? *cap * 2 : 1024;
    while (next < *len + add + 1) next *= 2;
    char *grown = realloc(*buf, next);
    if (!grown) return false;
    *buf = grown;
    *cap = next;
  }
  memcpy(*buf + *len, text, add);
  *len += add;
  (*buf)[*len] = 0;
  return true;
}

typedef struct {
  char name[256];
  bool is_fallible;
  bool has_error_type;
} HarnessTarget;

/* Adds DYN_HARNESS_FILE to sources: a main that runs the function the
   environment variable DYN_HARNESS_INDEX numbers (0 when unset) and returns
   0 when it passed; the program's arguments stay the test's own. The
   functions, in order, go to *found (owned by the caller). dyn runs the
   program once per function, so a panic ends only its own test. */
static bool harness_discover_and_append(const DynContext *context, DynSources *sources,
                                        const DynOptions *options, const char *input_dir,
                                        bool is_test, bool is_bench, bool is_fuzz,
                                        HarnessTarget **found, size_t *found_count) {
  const char *prefix = is_test ? "test_" : is_bench ? "bench_" : "fuzz_";
  size_t prefix_len = strlen(prefix);
  HarnessTarget *targets = NULL;
  size_t target_count = 0, target_cap = 0;
  for (size_t i = 0; i < sources->count; ++i) {
    DynSource *src = &sources->items[i];
    if (dyn_source_target_enabled(src) == 0) continue;
    bool collect_from_file = true;
    if (single_test_file_filter && src->path) {
      const char *base = strrchr(src->path, '/');
#ifdef _WIN32
      const char *back = strrchr(src->path, '\\');
      if (back && (!base || back > base)) base = back;
#endif
      base = base ? base + 1 : src->path;
      collect_from_file = strcmp(base, single_test_file_filter) == 0;
    }
    const ExpSnapshotTree *tree = dyn_compact_tree(src);
    if (!tree || tree->root == UINT32_MAX) continue;
    bool renamed_main = false;
    uint32_t main_start = 0;
    for (uint32_t d = tree->nodes[tree->root].first; d != UINT32_MAX; d = tree->nodes[d].next) {
      if (tree->nodes[d].kind != SRC_DECLARATION) continue;
      uint32_t fn = tree->nodes[d].first;
      if (fn == UINT32_MAX || tree->nodes[fn].kind != SRC_FN) continue;
      uint32_t name_node = tree->nodes[fn].first;
      if (name_node == UINT32_MAX || tree->nodes[name_node].kind != EXP_NAME) continue;
      uint32_t ns = tree->nodes[name_node].start, ne = tree->nodes[name_node].end;
      size_t nlen = ne - ns;
      if (nlen == 4 && !memcmp(src->text + ns, "main", 4)) {
        renamed_main = true;
        main_start = ns;
        continue;
      }
      if (!collect_from_file) continue;
      if (nlen <= prefix_len || nlen >= 255 || memcmp(src->text + ns, prefix, prefix_len) != 0)
        continue;
      uint32_t param_count = 0;
      bool is_generic = false, is_fallible = false, has_error_type = false, has_nonvoid_ret = false;
      for (uint32_t c = tree->nodes[name_node].next; c != UINT32_MAX; c = tree->nodes[c].next) {
        uint16_t ck = tree->nodes[c].kind;
        if (ck == EXP_TYPE_PARAMETER) is_generic = true;
        else if (ck == SRC_FN_PARAM || ck == SRC_VARIADIC_PARAM) ++param_count;
        else if (ck == EXP_FALLIBLE_TYPE) {
          if (tree->nodes[c].flags & EXP_FALLIBLE_VOID) {
            is_fallible = true;
            has_error_type = tree->nodes[c].first != UINT32_MAX;
          } else has_nonvoid_ret = true;
        } else if (ck == EXP_TYPE) {
          uint32_t inner = tree->nodes[c].first;
          if (inner != UINT32_MAX && tree->nodes[inner].kind == EXP_FALLIBLE_TYPE &&
              (tree->nodes[inner].flags & EXP_FALLIBLE_VOID)) {
            is_fallible = true;
            has_error_type = tree->nodes[inner].first != UINT32_MAX;
          } else
            has_nonvoid_ret = true;
        }
      }
      /* A prefixed function the harness cannot call is not run: say so, or
         a misdeclared test would look like a passing one. */
      const char *shape = is_test ? "fn test_NAME() or fn test_NAME() !E" :
                          is_bench ? "fn bench_NAME()" : "fn fuzz_NAME(input: []const u8)";
      if (is_generic || has_nonvoid_ret || ((is_test || is_bench) && param_count != 0) ||
          (is_fuzz && param_count != 1) || ((is_bench || is_fuzz) && is_fallible)) {
        char message[512];
        snprintf(message, sizeof(message), "dyn %s does not run '%.*s': it runs %s", options->command, (int)nlen,
                 src->text + ns, shape);
        dyn_diagnostic_source("warning", src, ns, ne, message);
        continue;
      }
      char fname[256];
      memcpy(fname, src->text + ns, nlen);
      fname[nlen] = 0;
      if (options->filter && !strstr(fname, options->filter)) continue;
      if (target_count == target_cap) {
        size_t nc = target_cap ? target_cap * 2 : 16;
        HarnessTarget *grown = realloc(targets, nc * sizeof(*grown));
        if (!grown) { free(targets); return false; }
        targets = grown;
        target_cap = nc;
      }
      strcpy(targets[target_count].name, fname);
      targets[target_count].is_fallible = is_fallible;
      targets[target_count].has_error_type = has_error_type;
      ++target_count;
    }
    if (renamed_main) {
      memcpy(src->text + main_start, "_m_n", 4);
      dyn_source_prepare(src);
    }
  }
  *found_count = target_count;
  if (!target_count) {
    free(targets);
    return true;
  }
  char *code = NULL;
  size_t len = 0, cap = 0;
  bool ok = strbuf_append(&code, &len, &cap,
                          "use __dyn_console \"std/console\"\n"
                          "use __dyn_process \"std/process\"\n"
                          "use __dyn_fmt \"core/fmt\"\n");
  if (is_bench) {
    ok = ok && strbuf_append(&code, &len, &cap, "use __dyn_time \"std/time\"\n");
    if (options->budget_path)
      ok = ok && strbuf_append(&code, &len, &cap, "use __dyn_fs \"std/fs\"\n");
  }
  if (is_fuzz) {
    ok = ok && strbuf_append(&code, &len, &cap,
                             "thread_local __dyn_fuzz_cov_cur: [4096]u8\n"
                             "thread_local __dyn_fuzz_cov_seen: [4096]u8\n"
                             "thread_local __dyn_fuzz_cov_prev: u32 = 0\n"
                             "fn __dyn_fuzz_cov_hit(edge: u32) {\n"
                             "  idx := #cast(usize, (__dyn_fuzz_cov_prev ^ edge) & 4095)\n"
                             "  if __dyn_fuzz_cov_cur[idx] < 255 { __dyn_fuzz_cov_cur[idx] += 1 }\n"
                             "  __dyn_fuzz_cov_prev = edge >> 1\n"
                             "}\n"
                             "fn __dyn_fuzz_cov_reset() {\n"
                             "  for i in 0..4096 { __dyn_fuzz_cov_cur[i] = 0 }\n"
                             "  __dyn_fuzz_cov_prev = 0\n"
                             "}\n"
                             "fn __dyn_fuzz_cov_merge() u32 {\n"
                             "  added: u32 = 0\n"
                             "  for i in 0..4096 {\n"
                             "    c := __dyn_fuzz_cov_cur[i]\n"
                             "    if c != 0 {\n"
                             "      b: u8 = 1\n"
                             "      if c >= 128 { b = 128 }\n"
                             "      else if c >= 32 { b = 64 }\n"
                             "      else if c >= 16 { b = 32 }\n"
                             "      else if c >= 8 { b = 16 }\n"
                             "      else if c >= 4 { b = 8 }\n"
                             "      else if c == 3 { b = 4 }\n"
                             "      else if c == 2 { b = 2 }\n"
                             "      if (__dyn_fuzz_cov_seen[i] & b) == 0 {\n"
                             "        __dyn_fuzz_cov_seen[i] |= b\n"
                             "        added += 1\n"
                             "      }\n"
                             "    }\n"
                             "  }\n"
                             "  return added\n"
                             "}\n"
                             "fn __dyn_fuzz_next(seed: *u64) u64 {\n"
                             "  s := seed.*\n"
                             "  s ^= #wrapping(s << 13)\n"
                             "  s ^= s >> 7\n"
                             "  s ^= #wrapping(s << 17)\n"
                             "  seed.* = s\n"
                             "  return s\n"
                             "}\n");
  }
  ok = ok && strbuf_append(&code, &len, &cap,
                           "fn main() i32 {\n"
                           "  __dyn_buf: [1024]u8\n"
                           "  __dyn_index_buf: [1024]u8\n"
                           "  __dyn_index: usize = 0\n"
                           "  region __dyn_index_buf[..] {\n"
                           "    for __dyn_digit in __dyn_process.environment_or(\"" DYN_HARNESS_INDEX "\", \"0\") {\n"
                           "      __dyn_index = __dyn_index * 10 + #cast(usize, __dyn_digit) - 48\n"
                           "    }\n"
                           "  }\n");
  if (is_bench) {
    unsigned long long iters = options->iterations ? (unsigned long long)options->iterations : 1000ULL;
    char hdr[256];
    snprintf(hdr, sizeof(hdr), "  __dyn_iters: u64 = %llu\n  __dyn_samples: [11]i64\n", iters);
    ok = ok && strbuf_append(&code, &len, &cap, hdr);
  } else if (is_fuzz) {
    unsigned long long iters = options->iterations ? (unsigned long long)options->iterations : 1000ULL;
    unsigned long long fseed = (options->has_seed && options->seed != 0)
                                 ? (unsigned long long)options->seed
                                 : 0x9e3779b97f4a7c15ULL;
    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "  __dyn_iters: u64 = %llu\n"
             "  __dyn_seed: u64 = %llu\n"
             "  __dyn_fbuf: [256]u8\n",
             iters, fseed);
    ok = ok && strbuf_append(&code, &len, &cap, hdr);
  }
  for (size_t i = 0; ok && i < target_count; ++i) {
    char blk[4096];
    snprintf(blk, sizeof(blk), "  if __dyn_index == %zu {\n", i);
    ok = strbuf_append(&code, &len, &cap, blk);
    if (is_test) {
      if (targets[i].is_fallible && targets[i].has_error_type)
        snprintf(blk, sizeof(blk),
                 "    %s() catch __dyn_err {\n"
                 "      __dyn_console.println(\"error: {}\", __dyn_err)\n"
                 "      return 1\n"
                 "    }\n",
                 targets[i].name);
      else if (targets[i].is_fallible)
        snprintf(blk, sizeof(blk), "    %s() catch { return 1 }\n", targets[i].name);
      else
        snprintf(blk, sizeof(blk), "    %s()\n", targets[i].name);
    } else if (is_bench) {
      snprintf(blk, sizeof(blk),
               "    for __dyn_w in 0..10 { %s() }\n"
               "    for __dyn_s in 0..11 {\n"
               "      __dyn_t0 := __dyn_time.monotonic_now()\n"
               "      __dyn_k: u64 = 0\n"
               "      for __dyn_k < __dyn_iters { %s()\n __dyn_k += 1 }\n"
               "      __dyn_t1 := __dyn_time.monotonic_now()\n"
               "      __dyn_dt := __dyn_time.elapsed(__dyn_t0, __dyn_t1)\n"
               "      if __dyn_dt < 0 { __dyn_dt = 0 }\n"
               "      __dyn_samples[__dyn_s] = __dyn_dt / #cast(i64, __dyn_iters)\n"
               "    }\n"
               "    for __dyn_a in 0..11 {\n"
               "      for __dyn_b in __dyn_a + 1..11 {\n"
               "        if __dyn_samples[__dyn_b] < __dyn_samples[__dyn_a] {\n"
               "          __dyn_tmp := __dyn_samples[__dyn_a]\n"
               "          __dyn_samples[__dyn_a] = __dyn_samples[__dyn_b]\n"
               "          __dyn_samples[__dyn_b] = __dyn_tmp\n"
               "        }\n"
               "      }\n"
               "    }\n"
               "    dyn_region_set_stats(1)\n"
               "    __dyn_a0 := dyn_region_total_allocs()\n"
               "    __dyn_b0 := dyn_region_total_bytes()\n"
               "    %s()\n"
               "    __dyn_allocs := dyn_region_total_allocs() - __dyn_a0\n"
               "    __dyn_bytes := dyn_region_total_bytes() - __dyn_b0\n"
               "    dyn_region_set_stats(0)\n"
               "    __dyn_out := __dyn_fmt.buffer(__dyn_buf[..])\n"
               "    __dyn_fmt.write(&__dyn_out, \"BENCH %s: iters=\")\n"
               "    __dyn_fmt.write_u64(&__dyn_out, __dyn_iters)\n"
               "    __dyn_fmt.write(&__dyn_out, \" median=\")\n"
               "    __dyn_fmt.write_i64(&__dyn_out, __dyn_samples[5])\n"
               "    __dyn_fmt.write(&__dyn_out, \" ns/op max=\")\n"
               "    __dyn_fmt.write_i64(&__dyn_out, __dyn_samples[10])\n"
               "    __dyn_fmt.write(&__dyn_out, \" ns/op allocs=\")\n"
               "    __dyn_fmt.write_u64(&__dyn_out, __dyn_allocs)\n"
               "    __dyn_fmt.write(&__dyn_out, \"/op bytes=\")\n"
               "    __dyn_fmt.write_u64(&__dyn_out, __dyn_bytes)\n"
               "    __dyn_fmt.write(&__dyn_out, \"/op\")\n"
               "    __dyn_console.println(__dyn_fmt.text(&__dyn_out))\n",
               targets[i].name, targets[i].name, targets[i].name, targets[i].name);
      if (options->budget_path) {
        ok = ok && strbuf_append(&code, &len, &cap, blk);
        snprintf(blk, sizeof(blk),
                 "    region __dyn_index_buf[..] {\n"
                 "      __dyn_mpath := __dyn_process.environment_or(\"DYN_BENCH_METRICS\", \"\")\n"
                 "      if __dyn_mpath.len > 0 {\n"
                 "        __dyn_mbuf: [128]u8\n"
                 "        __dyn_mout := __dyn_fmt.buffer(__dyn_mbuf[..])\n"
                 "        __dyn_fmt.write_u64(&__dyn_mout, __dyn_allocs)\n"
                 "        __dyn_fmt.write(&__dyn_mout, \" \")\n"
                 "        __dyn_fmt.write_u64(&__dyn_mout, __dyn_bytes)\n"
                 "        __dyn_fmt.write(&__dyn_mout, \"\\n\")\n"
                 "        __dyn_fs.write_all(__dyn_mpath, __dyn_fmt.bytes(&__dyn_mout)) catch {}\n"
                 "      }\n"
                 "    }\n");
      }
    } else {
      snprintf(blk, sizeof(blk),
               "    __dyn_corpus: [128][256]u8\n"
               "    __dyn_clens: [128]usize\n"
               "    __dyn_ccount: usize = 0\n"
               "    __dyn_k: u64 = 0\n"
               "    for __dyn_k < __dyn_iters {\n"
               "      __dyn_flen: usize = 0\n"
               "      if __dyn_k == 0 {\n"
               "        __dyn_flen = 0\n"
               "      } else if __dyn_k == 1 {\n"
               "        __dyn_flen = 1\n"
               "        __dyn_fbuf[0] = 0\n"
               "      } else if __dyn_k == 2 {\n"
               "        __dyn_flen = 1\n"
               "        __dyn_fbuf[0] = 255\n"
               "      } else if __dyn_ccount > 0 && (__dyn_fuzz_next(&__dyn_seed) & 15) != 0 {\n"
               "        __dyn_pick := __dyn_ccount - 1\n"
               "        if (__dyn_fuzz_next(&__dyn_seed) & 1) == 0 {\n"
               "          __dyn_pick = #cast(usize, __dyn_fuzz_next(&__dyn_seed) %% #cast(u64, __dyn_ccount))\n"
               "        }\n"
               "        __dyn_flen = __dyn_clens[__dyn_pick]\n"
               "        for __dyn_j in 0..__dyn_flen { __dyn_fbuf[__dyn_j] = __dyn_corpus[__dyn_pick][__dyn_j] }\n"
               "        __dyn_rounds: usize = 1\n"
               "        if (__dyn_fuzz_next(&__dyn_seed) & 3) == 0 {\n"
               "          __dyn_rounds = 2 + #cast(usize, __dyn_fuzz_next(&__dyn_seed) & 1)\n"
               "        }\n"
               "        for __dyn_r in 0..__dyn_rounds {\n"
               "          __dyn_op := __dyn_fuzz_next(&__dyn_seed) %% 6\n"
               "          if __dyn_op == 0 && __dyn_flen > 0 {\n"
               "            __dyn_at := #cast(usize, __dyn_fuzz_next(&__dyn_seed) %% #cast(u64, __dyn_flen))\n"
               "            __dyn_fbuf[__dyn_at] ^= #cast(u8, 1) << #cast(u8, __dyn_fuzz_next(&__dyn_seed) & 7)\n"
               "          } else if (__dyn_op == 1 || __dyn_op == 5) && __dyn_flen > 0 {\n"
               "            __dyn_at := #cast(usize, __dyn_fuzz_next(&__dyn_seed) %% #cast(u64, __dyn_flen))\n"
               "            __dyn_fbuf[__dyn_at] = #cast(u8, __dyn_fuzz_next(&__dyn_seed) & 255)\n"
               "          } else if __dyn_op == 2 && __dyn_flen < 256 {\n"
               "            __dyn_at := #cast(usize, __dyn_fuzz_next(&__dyn_seed) %% #cast(u64, __dyn_flen + 1))\n"
               "            __dyn_sh := __dyn_flen\n"
               "            for __dyn_sh > __dyn_at {\n"
               "              __dyn_fbuf[__dyn_sh] = __dyn_fbuf[__dyn_sh - 1]\n"
               "              __dyn_sh -= 1\n"
               "            }\n"
               "            __dyn_fbuf[__dyn_at] = #cast(u8, __dyn_fuzz_next(&__dyn_seed) & 255)\n"
               "            __dyn_flen += 1\n"
               "          } else if __dyn_op == 3 && __dyn_flen > 0 {\n"
               "            __dyn_at := #cast(usize, __dyn_fuzz_next(&__dyn_seed) %% #cast(u64, __dyn_flen))\n"
               "            for __dyn_sh in __dyn_at..__dyn_flen - 1 { __dyn_fbuf[__dyn_sh] = __dyn_fbuf[__dyn_sh + 1] }\n"
               "            __dyn_flen -= 1\n"
               "          } else if __dyn_flen < 256 {\n"
               "            __dyn_fbuf[__dyn_flen] = #cast(u8, __dyn_fuzz_next(&__dyn_seed) & 255)\n"
               "            __dyn_flen += 1\n"
               "          }\n"
               "        }\n"
               "      } else {\n"
               "        __dyn_mask: u64 = 15\n"
               "        if (__dyn_fuzz_next(&__dyn_seed) & 1) == 0 { __dyn_mask = 63 }\n"
               "        __dyn_flen = #cast(usize, __dyn_fuzz_next(&__dyn_seed) & __dyn_mask)\n"
               "        for __dyn_j in 0..__dyn_flen {\n"
               "          __dyn_fbuf[__dyn_j] = #cast(u8, __dyn_fuzz_next(&__dyn_seed) & 255)\n"
               "        }\n"
               "      }\n"
               "      __dyn_fuzz_cov_reset()\n"
               "      %s(__dyn_fbuf[..__dyn_flen])\n"
               "      if __dyn_fuzz_cov_merge() > 0 && __dyn_ccount < 128 {\n"
               "        __dyn_clens[__dyn_ccount] = __dyn_flen\n"
               "        for __dyn_j in 0..__dyn_flen { __dyn_corpus[__dyn_ccount][__dyn_j] = __dyn_fbuf[__dyn_j] }\n"
               "        __dyn_ccount += 1\n"
               "      }\n"
               "      __dyn_k += 1\n"
               "    }\n"
               "    __dyn_out := __dyn_fmt.buffer(__dyn_buf[..])\n"
               "    __dyn_fmt.write(&__dyn_out, \"FUZZ %s: OK (\")\n"
               "    __dyn_fmt.write_u64(&__dyn_out, __dyn_iters)\n"
               "    __dyn_fmt.write(&__dyn_out, \" iterations)\")\n"
               "    __dyn_console.println(__dyn_fmt.text(&__dyn_out))\n",
               targets[i].name, targets[i].name);
    }
    ok = ok && strbuf_append(&code, &len, &cap, blk);
    ok = ok && strbuf_append(&code, &len, &cap, "    return 0\n  }\n");
  }
  ok = ok && strbuf_append(&code, &len, &cap, "  return 2\n");
  ok = ok && strbuf_append(&code, &len, &cap, "}\n");
  if (!ok) { free(targets); free(code); *found_count = 0; return false; }
  char *hpath = dyn_path_join(input_dir, DYN_HARNESS_FILE);
  if (!hpath) { free(targets); free(code); *found_count = 0; return false; }
  DynSource *grown = realloc(sources->items, (sources->count + 1) * sizeof(*grown));
  if (!grown) { free(targets); free(hpath); free(code); *found_count = 0; return false; }
  sources->items = grown;
  DynSource hs = {0};
  hs.path = hpath;
  hs.text = code;
  hs.length = len;
  hs.context = *context;
  dyn_source_target_record(&hs);
  if (!dyn_source_prepare(&hs)) {
    dyn_source_free(&hs);
    free(targets);
    *found_count = 0;
    return false;
  }
  *found = targets;
  sources->items[sources->count++] = hs;
  return true;
}

/* The functions the harness of this process's test, bench or fuzz command
   runs, kept until exit. */
static HarnessTarget *harness_targets;
static size_t harness_count;
static uint64_t *harness_closure_hashes;
static bool *harness_cache_hits;

static void clear_harness_test_cache(void) {
  free(harness_closure_hashes);
  free(harness_cache_hits);
  harness_closure_hashes = NULL;
  harness_cache_hits = NULL;
}

static bool test_cache_active(const DynOptions *options, bool user_no_cache) {
  if (!options || user_no_cache || options->update_snapshots ||
      options->nocapture || options->verbose)
    return false;
  if (options->test_cached) return true;
  const char *env = getenv("DYN_TEST_CACHE");
  return env && *env && strcmp(env, "0") != 0;
}

static char *overlay_read_source(const char *path, size_t *out_len) {
  *out_len = 0;
  FILE *f = !strcmp(path, "-") ? stdin : fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "error: cannot open overlay source '%s': %s\n", path, strerror(errno));
    return NULL;
  }
  size_t cap = 4096, len = 0;
  char *buf = malloc(cap);
  if (!buf) {
    if (f != stdin) fclose(f);
    return NULL;
  }
  for (;;) {
    if (len + 4096 + 1 > cap) {
      cap *= 2;
      char *g = realloc(buf, cap);
      if (!g) { free(buf); if (f != stdin) fclose(f); return NULL; }
      buf = g;
    }
    size_t n = fread(buf + len, 1, 4096, f);
    len += n;
    if (n < 4096) {
      if (ferror(f)) { free(buf); if (f != stdin) fclose(f); return NULL; }
      break;
    }
  }
  if (f != stdin) fclose(f);
  buf[len] = '\0';
  *out_len = len;
  return buf;
}

/* Resolve `<abs_root>/<rel>` (or absolute `<target>`) so its parent directory is canonicalized
   via realpath(), matching `module.c`'s `apply_overrides` directory comparison. */
static char *overlay_resolve_target(const char *abs_root, const char *target) {
  char joined[4096];
  if (target[0] == '/') {
    if (snprintf(joined, sizeof(joined), "%s", target) >= (int)sizeof(joined)) return NULL;
  } else {
    while (target[0] == '.' && target[1] == '/') target += 2;
    if (snprintf(joined, sizeof(joined), "%s/%s", abs_root, target) >= (int)sizeof(joined)) return NULL;
  }
  char *rp = realpath(joined, NULL);
  if (rp) return rp;
  const char *slash = strrchr(joined, '/');
  if (!slash) return strdup(joined);
  char parent[4096];
  size_t plen = (size_t)(slash - joined);
  if (plen == 0) { parent[0] = '/'; parent[1] = '\0'; }
  else if (plen < sizeof(parent)) { memcpy(parent, joined, plen); parent[plen] = '\0'; }
  else return NULL;
  char *rp_parent = realpath(parent, NULL);
  if (!rp_parent) return strdup(joined);
  char full[4096];
  int n = snprintf(full, sizeof(full), "%s/%s", rp_parent, slash + 1);
  free(rp_parent);
  return (n > 0 && (size_t)n < sizeof(full)) ? strdup(full) : NULL;
}

static bool overlay_append(DynSources *out, const DynContext *context,
                           const char *virtual_path, const char *src_path) {
  size_t len = 0;
  char *text = overlay_read_source(src_path, &len);
  if (!text) return false;
  char *vpath = strdup(virtual_path);
  if (!vpath) { free(text); return false; }
  DynSource *grown = realloc(out->items, (out->count + 1) * sizeof(*grown));
  if (!grown) { free(vpath); free(text); return false; }
  out->items = grown;
  DynSource s = {0};
  s.path = vpath;
  s.text = text;
  s.length = len;
  s.context = *context;
  out->items[out->count++] = s;
  return true;
}

static bool overlay_walk_dir(DynSources *out, const DynContext *context,
                             const char *abs_root, const char *ov_root,
                             const char *rel_prefix, unsigned depth) {
  if (depth > 32) return true;
  char cur_dir[4096];
  if (rel_prefix && *rel_prefix) {
    if (snprintf(cur_dir, sizeof(cur_dir), "%s/%s", ov_root, rel_prefix) >= (int)sizeof(cur_dir)) return false;
  } else {
    if (snprintf(cur_dir, sizeof(cur_dir), "%s", ov_root) >= (int)sizeof(cur_dir)) return false;
  }
  DIR *d = opendir(cur_dir);
  if (!d) {
    fprintf(stderr, "error: cannot open --overlay-dir '%s': %s\n", cur_dir, strerror(errno));
    return false;
  }
  struct dirent *e;
  bool ok = true;
  while (ok && (e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    char child_rel[4096], child_src[4096];
    if (rel_prefix && *rel_prefix) {
      if (snprintf(child_rel, sizeof(child_rel), "%s/%s", rel_prefix, e->d_name) >= (int)sizeof(child_rel)) continue;
    } else {
      if (snprintf(child_rel, sizeof(child_rel), "%s", e->d_name) >= (int)sizeof(child_rel)) continue;
    }
    if (snprintf(child_src, sizeof(child_src), "%s/%s", ov_root, child_rel) >= (int)sizeof(child_src)) continue;
    struct stat st;
    if (stat(child_src, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      ok = overlay_walk_dir(out, context, abs_root, ov_root, child_rel, depth + 1);
    } else {
      size_t nlen = strlen(e->d_name);
      if (nlen > 4 && !strcmp(e->d_name + nlen - 4, ".dyn")) {
        char *target = overlay_resolve_target(abs_root, child_rel);
        if (!target || !overlay_append(out, context, target, child_src)) ok = false;
        free(target);
      }
    }
  }
  closedir(d);
  return ok;
}

static bool load_cli_overlays(const DynContext *context, const DynOptions *options,
                              const char *project_root, DynSources *out) {
  memset(out, 0, sizeof(*out));
  if (!options->overlay_count && !options->overlay_dir) return true;
  char *abs_root = realpath(project_root, NULL);
  if (!abs_root) {
    fprintf(stderr, "error: cannot resolve project root '%s': %s\n", project_root, strerror(errno));
    return false;
  }
  bool ok = true;
  if (options->overlay_dir) {
    ok = overlay_walk_dir(out, context, abs_root, options->overlay_dir, "", 0);
  }
  for (size_t i = 0; ok && i < options->overlay_count; ++i) {
    const char *spec = options->overlays[i];
    const char *eq = strchr(spec, '=');
    if (!eq || eq == spec || !eq[1]) {
      fprintf(stderr, "error: --overlay expects '<target.dyn>=<replacement.dyn>' (got '%s')\n", spec);
      ok = false;
      break;
    }
    char target_rel[4096];
    size_t tlen = (size_t)(eq - spec);
    if (tlen >= sizeof(target_rel)) { ok = false; break; }
    memcpy(target_rel, spec, tlen);
    target_rel[tlen] = '\0';
    char *target = overlay_resolve_target(abs_root, target_rel);
    if (!target || !overlay_append(out, context, target, eq + 1)) ok = false;
    free(target);
  }
  free(abs_root);
  if (!ok) dyn_sources_free(out);
  return ok;
}

/* Apply root-directory overrides into `root_sources` before harness discovery so overlaid
   or newly added root `*_test.dyn` files are discovered by `dyn test --overlay`. */
static bool apply_root_overlays(const DynContext *context, const char *project_root,
                                DynSources *root_sources, const DynSources *overrides) {
  if (!overrides || !overrides->count) return true;
  char *abs_root = realpath(project_root, NULL);
  if (!abs_root) return true;
  size_t rlen = strlen(abs_root);
  bool ok = true;
  for (size_t j = 0; ok && j < overrides->count; ++j) {
    const DynSource *ov = &overrides->items[j];
    const char *slash = strrchr(ov->path, '/');
    if (!slash || (size_t)(slash - ov->path) != rlen || memcmp(ov->path, abs_root, rlen) != 0)
      continue;
    /* Match against existing root_sources entry by canonical path. */
    size_t match = root_sources->count;
    for (size_t i = 0; i < root_sources->count; ++i) {
      char *rp = realpath(root_sources->items[i].path, NULL);
      bool same = rp ? (strcmp(rp, ov->path) == 0) : (strcmp(root_sources->items[i].path, ov->path) == 0);
      free(rp);
      if (same) { match = i; break; }
    }
    if (match < root_sources->count) {
      char *copy = malloc(ov->length + 1);
      if (!copy) { ok = false; break; }
      memcpy(copy, ov->text, ov->length + 1);
      dyn_source_discard_syntax(&root_sources->items[match]);
      free(root_sources->items[match].text);
      root_sources->items[match].text = copy;
      root_sources->items[match].length = ov->length;
      ExpSnapshotError serr = {0};
      root_sources->items[match].compact = exp_snapshot_create(copy, ov->length, NULL, &serr);
    } else {
      DynSource *grown = realloc(root_sources->items, (root_sources->count + 1) * sizeof(*grown));
      if (!grown) { ok = false; break; }
      root_sources->items = grown;
      char *p = strdup(ov->path);
      char *t = malloc(ov->length + 1);
      if (!p || !t) { free(p); free(t); ok = false; break; }
      memcpy(t, ov->text, ov->length + 1);
      DynSource added = {0};
      added.path = p;
      added.text = t;
      added.length = ov->length;
      added.context = *context;
      ExpSnapshotError serr = {0};
      added.compact = exp_snapshot_create(t, ov->length, NULL, &serr);
      root_sources->items[root_sources->count++] = added;
    }
  }
  free(abs_root);
  return ok;
}
/* Runs program once per target with DYN_HARNESS_INDEX set to its index, so
   a panic ends only its own target, and reports each. command is "test",
   "bench" or "fuzz". A test prints PASS or FAIL after the program's own
   output and the run ends with the failures and a "test result:" line; a
   benchmark or fuzz target that fails prints "FUZZ NAME: FAILED". Returns 1
   when any failed. */
typedef struct {
  char name[256];
  unsigned long long allocs;
  unsigned long long bytes;
} BenchBudgetEntry;

static bool bench_budget_load(const char *path, BenchBudgetEntry **out_entries, size_t *out_count, bool allow_missing) {
  *out_entries = NULL;
  *out_count = 0;
  FILE *f = fopen(path, "r");
  if (!f) {
    if (allow_missing && errno == ENOENT) return true;
    fprintf(stderr, "error: cannot open budget file '%s': %s (create it with 'dyn bench --budget %s --update')\n",
            path, strerror(errno), path);
    return false;
  }
  size_t cap = 0;
  char line[512];
  unsigned lineno = 0;
  while (fgets(line, sizeof(line), f)) {
    ++lineno;
    char *p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0' || *p == '\n' || *p == '\r' || *p == '#') continue;
    char name[256];
    unsigned long long allocs = 0, bytes = 0;
    if (sscanf(p, "%255s allocs=%llu bytes=%llu", name, &allocs, &bytes) != 3) {
      fprintf(stderr, "error: invalid budget entry at %s:%u (expected '<name>\\tallocs=<N>\\tbytes=<M>')\n",
              path, lineno);
      fclose(f);
      free(*out_entries);
      *out_entries = NULL;
      *out_count = 0;
      return false;
    }
    if (*out_count == cap) {
      size_t ncap = cap ? cap * 2 : 16;
      BenchBudgetEntry *grown = realloc(*out_entries, ncap * sizeof(*grown));
      if (!grown) {
        fclose(f);
        free(*out_entries);
        *out_entries = NULL;
        *out_count = 0;
        return false;
      }
      *out_entries = grown;
      cap = ncap;
    }
    BenchBudgetEntry *e = &(*out_entries)[(*out_count)++];
    snprintf(e->name, sizeof(e->name), "%s", name);
    e->allocs = allocs;
    e->bytes = bytes;
  }
  fclose(f);
  return true;
}

static bool bench_budget_save(const char *path, const BenchBudgetEntry *entries, size_t count) {
  FILE *f = fopen(path, "w");
  if (!f) {
    fprintf(stderr, "error: cannot write budget file '%s': %s\n", path, strerror(errno));
    return false;
  }
  fprintf(f, "# Dyn allocation regression budget (updated by dyn bench --budget %s --update)\n", path);
  for (size_t i = 0; i < count; ++i)
    fprintf(f, "%s\tallocs=%llu\tbytes=%llu\n", entries[i].name, entries[i].allocs, entries[i].bytes);
  if (fclose(f) != 0) {
    fprintf(stderr, "error: failed writing budget file '%s': %s\n", path, strerror(errno));
    return false;
  }
  return true;
}

typedef struct {
  bool active;
  size_t modules_ran, modules_failed, passed, failed;
  bool header_printed;
} RecursiveTestTotals;
static RecursiveTestTotals *recursive_test_totals;

static void print_test_module_header(const char *dir) {
  if (!recursive_test_totals || !recursive_test_totals->active || recursive_test_totals->header_printed) return;
  recursive_test_totals->header_printed = true;
  if (dyn_use_color(stdout))
    printf("\x1b[1;36m=== %s ===\x1b[0m\n", dir);
  else
    printf("=== %s ===\n", dir);
  fflush(stdout);
}

#ifndef _WIN32
static int test_make_anon_temp_fd(void) {
  const char *root = getenv("TMPDIR");
  if (!root || !*root) root = "/tmp";
  char path[4096];
  int n = snprintf(path, sizeof(path), "%s/dyn-test-XXXXXX", root);
  if (n <= 0 || (size_t)n >= sizeof(path)) return -1;
  int fd = mkstemp(path);
  if (fd < 0) return -1;
  unlink(path);
  int flags = fcntl(fd, F_GETFD);
  if (flags >= 0) (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  return fd;
}

static char *test_slurp_and_close(int fd, size_t *out_len) {
  *out_len = 0;
  if (fd < 0) return NULL;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    close(fd);
    return NULL;
  }
  size_t sz = (size_t)st.st_size;
  if (lseek(fd, 0, SEEK_SET) < 0) {
    close(fd);
    return NULL;
  }
  char *buf = malloc(sz + 1);
  if (!buf) {
    close(fd);
    return NULL;
  }
  size_t got = 0;
  while (got < sz) {
    ssize_t n = read(fd, buf + got, sz - got);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    got += (size_t)n;
  }
  close(fd);
  buf[got] = 0;
  *out_len = got;
  return buf;
}

typedef struct {
  pid_t pid;
  int out_fd, err_fd;
  struct timespec started;
  unsigned long long ms;
  int status;
  bool done, cached;
  char *out_buf, *err_buf;
  size_t out_len, err_len;
} ParallelTestRun;
#endif

static void test_print_json_str(FILE *out, const char *s, size_t n) {
  fputc('"', out);
  for (size_t i = 0; s && i < n; ++i) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"') fputs("\\\"", out);
    else if (c == '\\') fputs("\\\\", out);
    else if (c == '\n') fputs("\\n", out);
    else if (c == '\r') fputs("\\r", out);
    else if (c == '\t') fputs("\\t", out);
    else if (c < 0x20) fprintf(out, "\\u%04x", c);
    else fputc(c, out);
  }
  fputc('"', out);
}

static void print_one_test_line_ex(const char *name, int status, unsigned long long ms, bool color, bool cached) {
  if (cached && status == 0) {
    if (color)
      printf("\x1b[1;32mPASS\x1b[0m %s \x1b[2m(cached)\x1b[0m\n", name);
    else
      printf("PASS %s (cached)\n", name);
    return;
  }
  char detail[64] = "";
  if (status != 0 && status != 1 && status != 101)
    snprintf(detail, sizeof(detail), " (exit status %d)", status);
  if (color) {
    printf("%s%s\x1b[0m %s%s \x1b[2m(%llums)\x1b[0m\n",
           status ? "\x1b[1;31m" : "\x1b[1;32m",
           status ? "FAIL" : "PASS", name, detail, ms);
  } else {
    printf("%s %s%s (%llums)\n", status ? "FAIL" : "PASS", name, detail, ms);
  }
}

static int run_test_harness(const char *program, const HarnessTarget *targets, size_t count,
                            const DynOptions *options) {
  if (options->has_seed) {
    char sbuf[32];
    snprintf(sbuf, sizeof(sbuf), "%llu", (unsigned long long)options->seed);
    setenv("DYN_SEED", sbuf, 1);
  }
  bool json_out = options->docs_json;
  bool color = !json_out && dyn_use_color(stdout);
  bool show_all_output = options->verbose || options->nocapture;
  size_t passed = 0, failed = 0, cached_count = 0;
  bool *failures = calloc(count ? count : 1, sizeof(bool));
  if (!failures) return 2;
  struct timespec suite_start = timer_start();
  if (json_out) fputs("{\"tests\":[", stdout);

#ifndef _WIN32
  unsigned max_jobs = options->jobs;
  if (!max_jobs) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) cpus = 1;
    if (cpus > 8) cpus = 8;
    max_jobs = (unsigned)cpus;
  }
  if (count > 0 && max_jobs > count) max_jobs = (unsigned)count;
  if (max_jobs < 1) max_jobs = 1;

  ParallelTestRun *runs = calloc(count ? count : 1, sizeof(*runs));
  if (!runs) {
    free(failures);
    return 2;
  }
  for (size_t i = 0; i < count; ++i) {
    runs[i].pid = -1;
    runs[i].out_fd = -1;
    runs[i].err_fd = -1;
  }
  size_t launched = 0, active = 0, next_to_print = 0;
  bool launch_fatal = false;
  bool runner_error = false;
  char runner_err_msg[512] = "";
  fflush(stdout);
  fflush(stderr);
  while (next_to_print < count) {
    while (!launch_fatal && launched < count && active < max_jobs) {
      if (harness_cache_hits && harness_cache_hits[launched]) {
        runs[launched].done = true;
        runs[launched].cached = true;
        runs[launched].status = 0;
        ++launched;
        continue;
      }
      int out_fd = test_make_anon_temp_fd();
      int err_fd = test_make_anon_temp_fd();
      if (out_fd < 0 || err_fd < 0) {
        if (out_fd >= 0) close(out_fd);
        if (err_fd >= 0) close(err_fd);
        snprintf(runner_err_msg, sizeof(runner_err_msg),
                 "cannot create temporary capture files for test '%s'", targets[launched].name);
        runner_error = true;
        launch_fatal = true;
        break;
      }
      char idx_env[32];
      snprintf(idx_env, sizeof(idx_env), "%zu", launched);
      if (setenv(DYN_HARNESS_INDEX, idx_env, 1) != 0) {
        close(out_fd);
        close(err_fd);
        snprintf(runner_err_msg, sizeof(runner_err_msg),
                 "cannot set %s for test '%s'", DYN_HARNESS_INDEX, targets[launched].name);
        runner_error = true;
        launch_fatal = true;
        break;
      }
      runs[launched].started = timer_start();
      pid_t pid = fork();
      if (pid < 0) {
        close(out_fd);
        close(err_fd);
        snprintf(runner_err_msg, sizeof(runner_err_msg),
                 "cannot fork test process for '%s'", targets[launched].name);
        runner_error = true;
        launch_fatal = true;
        break;
      }
      if (pid == 0) {
        if (err_fd == STDOUT_FILENO) {
          int moved = dup(err_fd);
          if (moved < 0) _exit(127);
          err_fd = moved;
        }
        if (out_fd == STDOUT_FILENO) (void)fcntl(STDOUT_FILENO, F_SETFD, 0);
        else if (dup2(out_fd, STDOUT_FILENO) < 0) _exit(127);
        if (err_fd == STDERR_FILENO) (void)fcntl(STDERR_FILENO, F_SETFD, 0);
        else if (dup2(err_fd, STDERR_FILENO) < 0) _exit(127);
        char *child_argv[] = {(char *)program, NULL};
        execv(program, child_argv);
        _exit(127);
      }
      runs[launched].pid = pid;
      runs[launched].out_fd = out_fd;
      runs[launched].err_fd = err_fd;
      ++active;
      ++launched;
    }
    if (active > 0) {
      int wstatus = 0;
      pid_t done_pid;
      do done_pid = waitpid(-1, &wstatus, 0); while (done_pid < 0 && errno == EINTR);
      if (done_pid < 0) {
        snprintf(runner_err_msg, sizeof(runner_err_msg),
                 "waitpid failed while running tests (%s)", strerror(errno));
        runner_error = true;
        launch_fatal = true;
        active = 0;
        break;
      }
      size_t idx = count;
      for (size_t j = next_to_print; j < launched; ++j) {
        if (runs[j].pid == done_pid) {
          idx = j;
          break;
        }
      }
      if (idx < count) {
        runs[idx].ms = (unsigned long long)(elapsed_ms(runs[idx].started) + 0.5);
        runs[idx].status = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : 128 + WTERMSIG(wstatus);
        runs[idx].pid = -1;
        runs[idx].done = true;
        if (runs[idx].status != 0 || show_all_output || json_out) {
          runs[idx].out_buf = test_slurp_and_close(runs[idx].out_fd, &runs[idx].out_len);
          runs[idx].err_buf = test_slurp_and_close(runs[idx].err_fd, &runs[idx].err_len);
        } else {
          if (runs[idx].out_fd >= 0) close(runs[idx].out_fd);
          if (runs[idx].err_fd >= 0) close(runs[idx].err_fd);
        }
        runs[idx].out_fd = -1;
        runs[idx].err_fd = -1;
        --active;
        if (idx == 0 && runs[0].status == 127) launch_fatal = true;
      }
    }
    while (next_to_print < launched && runs[next_to_print].done) {
      ParallelTestRun *r = &runs[next_to_print];
      if (next_to_print == 0 && r->status == 127) {
        while (active > 0) {
          int wst = 0;
          pid_t dp;
          do dp = waitpid(-1, &wst, 0); while (dp < 0 && errno == EINTR);
          if (dp < 0) break;
          --active;
        }
        for (size_t k = 0; k < count; ++k) {
          if (runs[k].out_fd >= 0) close(runs[k].out_fd);
          if (runs[k].err_fd >= 0) close(runs[k].err_fd);
          free(runs[k].out_buf);
          free(runs[k].err_buf);
        }
        unsetenv(DYN_HARNESS_INDEX);
        free(runs);
        free(failures);
        fprintf(stderr, "error: cannot run the test program %s\n", program);
        return 2;
      }
      if (!json_out && (r->status != 0 || show_all_output)) {
        if (r->out_buf && r->out_len) fwrite(r->out_buf, 1, r->out_len, stdout);
        if (r->err_buf && r->err_len) fwrite(r->err_buf, 1, r->err_len, stderr);
      }
      if (r->status) {
        failures[next_to_print] = true;
        ++failed;
      } else {
        ++passed;
        if (r->cached) ++cached_count;
        if (!r->cached && harness_closure_hashes && harness_closure_hashes[next_to_print])
          dyn_test_cache_record_pass(harness_closure_hashes[next_to_print]);
      }
      if (json_out) {
        if (next_to_print > 0) fputc(',', stdout);
        fputs("{\"name\":", stdout);
        test_print_json_str(stdout, targets[next_to_print].name, strlen(targets[next_to_print].name));
        fprintf(stdout, ",\"status\":\"%s\",\"cached\":%s,\"ms\":%llu,\"exit_code\":%d,\"stdout\":",
                r->status ? "fail" : (r->cached ? "cached" : "pass"),
                r->cached ? "true" : "false", r->ms, r->status);
        test_print_json_str(stdout, r->out_buf, r->out_len);
        fputs(",\"stderr\":", stdout);
        test_print_json_str(stdout, r->err_buf, r->err_len);
        fputc('}', stdout);
      } else {
        print_one_test_line_ex(targets[next_to_print].name, r->status, r->ms, color, r->cached);
        fflush(stdout);
        fflush(stderr);
      }
      free(r->out_buf);
      free(r->err_buf);
      r->out_buf = NULL;
      r->err_buf = NULL;
      ++next_to_print;
    }
    if (launch_fatal && active == 0 && next_to_print < count) break;
  }
  while (active > 0) {
    int wst = 0;
    pid_t dp;
    do dp = waitpid(-1, &wst, 0); while (dp < 0 && errno == EINTR);
    if (dp < 0) break;
    --active;
  }
  unsetenv(DYN_HARNESS_INDEX);
  for (size_t k = 0; k < count; ++k) {
    if (runs[k].out_fd >= 0) close(runs[k].out_fd);
    if (runs[k].err_fd >= 0) close(runs[k].err_fd);
    free(runs[k].out_buf);
    free(runs[k].err_buf);
  }
  free(runs);
  if (runner_error) {
    fprintf(stderr, "error: %s\n", runner_err_msg[0] ? runner_err_msg : "test runner aborted");
    free(failures);
    return 2;
  }
#else
  (void)show_all_output;
  for (size_t i = 0; i < count; ++i) {
    if (harness_cache_hits && harness_cache_hits[i]) {
      ++passed;
      ++cached_count;
      if (json_out) {
        if (i > 0) fputc(',', stdout);
        fputs("{\"name\":", stdout);
        test_print_json_str(stdout, targets[i].name, strlen(targets[i].name));
        fputs(",\"status\":\"cached\",\"cached\":true,\"ms\":0,\"exit_code\":0,\"stdout\":\"\",\"stderr\":\"\"}", stdout);
      } else {
        print_one_test_line_ex(targets[i].name, 0, 0, color, true);
        fflush(stdout);
      }
      continue;
    }
    char index[32];
    snprintf(index, sizeof(index), "%zu", i);
    char *arguments[] = {(char *)program, NULL};
    if (setenv(DYN_HARNESS_INDEX, index, 1)) {
      free(failures);
      return 2;
    }
    fflush(stdout);
    fflush(stderr);
    struct timespec t0 = timer_start();
    int status = dyn_host_spawn(arguments);
    unsigned long long ms = (unsigned long long)(elapsed_ms(t0) + 0.5);
    if (status == 127 && i == 0) {
      fprintf(stderr, "error: cannot run the test program %s\n", program);
      free(failures);
      return 2;
    }
    if (status) {
      failures[i] = true;
      ++failed;
    } else {
      ++passed;
      if (harness_closure_hashes && harness_closure_hashes[i])
        dyn_test_cache_record_pass(harness_closure_hashes[i]);
    }
    if (json_out) {
      if (i > 0) fputc(',', stdout);
      fputs("{\"name\":", stdout);
      test_print_json_str(stdout, targets[i].name, strlen(targets[i].name));
      fprintf(stdout, ",\"status\":\"%s\",\"cached\":false,\"ms\":%llu,\"exit_code\":%d,\"stdout\":\"\",\"stderr\":\"\"}",
              status ? "fail" : "pass", ms, status);
    } else {
      print_one_test_line_ex(targets[i].name, status, ms, color, false);
      fflush(stdout);
    }
  }
#endif

  unsigned long long suite_ms = (unsigned long long)(elapsed_ms(suite_start) + 0.5);
  if (json_out) {
    fprintf(stdout, "],\"passed\":%zu,\"failed\":%zu,\"cached\":%zu,\"ms\":%llu,\"ok\":%s}\n",
            passed, failed, cached_count, suite_ms, failed ? "false" : "true");
    fflush(stdout);
  } else {
    if (failed) {
      printf("\nfailures:\n");
      for (size_t i = 0; i < count; ++i)
        if (failures[i]) printf("  %s\n", targets[i].name);
    }
    if (color) {
      printf("test result: %s%s\x1b[0m. %zu passed; %zu failed \x1b[2m(%llums)\x1b[0m\n",
             failed ? "\x1b[1;31m" : "\x1b[1;32m",
             failed ? "FAILED" : "ok", passed, failed, suite_ms);
    } else {
      printf("test result: %s. %zu passed; %zu failed (%llums)\n",
             failed ? "FAILED" : "ok", passed, failed, suite_ms);
    }
    fflush(stdout);
  }
  if (recursive_test_totals && recursive_test_totals->active) {
    recursive_test_totals->passed += passed;
    recursive_test_totals->failed += failed;
  }
  free(failures);
  clear_harness_test_cache();
  return failed ? 1 : 0;
}

static int run_harness(const char *program, const HarnessTarget *targets, size_t count,
                       const DynOptions *options) {
  const char *command = options->command;
  if (!strcmp(command, "test"))
    return run_test_harness(program, targets, count, options);
  const char *budget_path = options->budget_path;
  bool update_budget = options->update_snapshots;
  bool has_seed = options->has_seed;
  uint64_t seed = options->seed;
  bool test = false;
  bool bench = !strcmp(command, "bench");
  const char *kind = bench ? "BENCH" : "FUZZ";
  if (has_seed) {
    char sbuf[32];
    snprintf(sbuf, sizeof(sbuf), "%llu", (unsigned long long)seed);
    setenv("DYN_SEED", sbuf, 1);
  }
  size_t passed = 0, failed = 0;
  bool *failures = calloc(count ? count : 1, sizeof(bool));
  if (!failures) return 2;
  BenchBudgetEntry *budget = NULL;
  size_t budget_count = 0;
  char metrics_path[4096] = "";
  if (bench && budget_path) {
    if (!bench_budget_load(budget_path, &budget, &budget_count, update_budget)) {
      free(failures);
      return 2;
    }
    snprintf(metrics_path, sizeof(metrics_path), "%s.metrics", program);
    if (setenv("DYN_BENCH_METRICS", metrics_path, 1)) {
      free(budget);
      free(failures);
      return 2;
    }
  }
  size_t budget_checked = 0, budget_regressions = 0;
  for (size_t i = 0; i < count; ++i) {
    char index[32];
    snprintf(index, sizeof(index), "%zu", i);
    char *arguments[] = {(char *)program, NULL};
    if (setenv(DYN_HARNESS_INDEX, index, 1)) {
      free(budget);
      free(failures);
      return 2;
    }
    if (metrics_path[0]) remove(metrics_path);
    fflush(stdout);
    fflush(stderr);
    int status = dyn_host_spawn(arguments);
    /* 127: the program could not start, as for another target's. */
    if (status == 127 && i == 0) {
      fprintf(stderr, "error: cannot run the %s program %s\n", command, program);
      if (metrics_path[0]) remove(metrics_path);
      free(budget);
      free(failures);
      return 2;
    }
    /* 101 is a panic and 1 a test's failure, both already reported. */
    char detail[64] = "";
    if (status != 0 && status != 1 && status != 101) snprintf(detail, sizeof(detail), " (exit status %d)", status);
    if (status) {
      failures[i] = true;
      ++failed;
    } else ++passed;
    if (test) printf("%s %s%s\n", status ? "FAIL" : "PASS", targets[i].name, detail);
    else if (status) printf("%s %s: FAILED%s\n", kind, targets[i].name, detail);
    if (bench && budget_path && status == 0) {
      unsigned long long actual_allocs = 0, actual_bytes = 0;
      bool have_metrics = false;
      FILE *mf = fopen(metrics_path, "r");
      if (mf) {
        have_metrics = fscanf(mf, "%llu %llu", &actual_allocs, &actual_bytes) == 2;
        fclose(mf);
      }
      remove(metrics_path);
      if (!have_metrics) {
        fprintf(stderr, "error: missing allocation metrics for %s\n", targets[i].name);
        ++failed;
      } else if (update_budget) {
        size_t found_idx = budget_count;
        for (size_t bi = 0; bi < budget_count; ++bi)
          if (!strcmp(budget[bi].name, targets[i].name)) { found_idx = bi; break; }
        if (found_idx == budget_count) {
          BenchBudgetEntry *grown = realloc(budget, (budget_count + 1) * sizeof(*grown));
          if (!grown) { free(budget); free(failures); return 2; }
          budget = grown;
          snprintf(budget[budget_count].name, sizeof(budget[budget_count].name), "%s", targets[i].name);
          ++budget_count;
        }
        budget[found_idx].allocs = actual_allocs;
        budget[found_idx].bytes = actual_bytes;
      } else {
        for (size_t bi = 0; bi < budget_count; ++bi) {
          if (!strcmp(budget[bi].name, targets[i].name)) {
            ++budget_checked;
            if (actual_allocs > budget[bi].allocs || actual_bytes > budget[bi].bytes) {
              printf("BUDGET REGRESSION %s: allocs=%llu/op (budget %llu/op), bytes=%llu/op (budget %llu/op)\n",
                     targets[i].name, actual_allocs, budget[bi].allocs, actual_bytes, budget[bi].bytes);
              ++budget_regressions;
            }
            break;
          }
        }
      }
    } else if (metrics_path[0]) {
      remove(metrics_path);
    }
  }
  if (test) {
    if (failed) {
      printf("\nfailures:\n");
      for (size_t i = 0; i < count; ++i)
        if (failures[i]) printf("  %s\n", targets[i].name);
    }
    printf("test result: %s. %zu passed; %zu failed\n", failed ? "FAILED" : "ok", passed, failed);
  } else if (bench && budget_path) {
    if (update_budget) {
      if (!failed) {
        if (!bench_budget_save(budget_path, budget, budget_count)) failed = 1;
        else printf("budget updated: %s (%zu entries)\n", budget_path, budget_count);
      }
    } else {
      printf("budget result: %s. %zu checked; %zu regressions\n",
             budget_regressions ? "FAILED" : "ok", budget_checked, budget_regressions);
      if (budget_regressions) failed += budget_regressions;
    }
  }
  fflush(stdout);
  free(budget);
  free(failures);
  clear_harness_test_cache();
  return failed ? 1 : 0;
}

/* Bare metal: the --board file, or the target's built-in board, with
   --runtime applied. A board names the target when --target is absent and
   must agree with it otherwise; float = "none" means --no-float. */
static int select_board(DynOptions *options, DynBoard *board) {
  dyn_board_free(board);
  if (options->board_path) {
    if (!dyn_board_load(options->board_path, board)) return 2;
    if (!options->target_set) options->target = board->target;
    else if (strcmp(options->target, board->target)) {
      fprintf(stderr, "%s: error: the board is for %s, not --target %s\n", options->board_path, board->target,
              options->target);
      dyn_board_free(board);
      return 2;
    }
  } else {
    const DynTarget *target = dyn_target_find(options->target);
    /* x86_64-none never uses FP or SIMD registers: its runtime saves none.
       It has no built-in board: an image needs --board. */
    if (target && !strcmp(target->name, "x86_64-none")) {
      options->optimization.no_float = true;
      if ((!strcmp(options->command, "build") || !strcmp(options->command, "run")) && !options->emit_object) {
        fprintf(stderr, "error: x86_64-none has no built-in board: give one with --board\n");
        return 2;
      }
    }
    if (!target || strcmp(target->kernel, "none") || !dyn_board_default_name(target->name)) {
      if (options->runtime_mode && target && !strcmp(target->name, "x86_64-none")) {
        fprintf(stderr, "error: x86_64-none has no built-in board: give one with --board\n");
        return 2;
      }
      if ((options->runtime_mode || options->linker_script) && (!target || strcmp(target->kernel, "none"))) {
        fprintf(stderr, "error: %s applies to bare-metal targets only\n", options->runtime_mode ? "--runtime" : "--linker-script");
        return 2;
      }
      options->optimization.linker_script = options->linker_script;
      return 0;
    }
    if (!dyn_board_default(target->name, board)) return 2;
  }
  if (options->runtime_mode) {
    board->runtime_none = !strcmp(options->runtime_mode, "none");
    if (!board->runtime_none && strcmp(board->entry, "_start")) {
      fprintf(stderr, "%s: error: --runtime dyn starts at the runtime's _start, not the board's entry %s\n",
              board->path, board->entry);
      dyn_board_free(board);
      return 2;
    }
    if (!board->runtime_none && !strcmp(board->target, "x86_64-none") && !board->efi_image) {
      fprintf(stderr, "error: x86_64-none's Dyn start runtime is UEFI's (image.format = \"efi\"): use --runtime none\n");
      dyn_board_free(board);
      return 2;
    }
  }
  if (!strcmp(board->target, "x86_64-none") && !board->no_float) {
    fprintf(stderr, "%s: error: x86_64-none builds without floating point: set float = \"none\"\n", board->path);
    dyn_board_free(board);
    return 2;
  }
  if (board->no_float) options->optimization.no_float = true;
  options->optimization.board = board;
  options->optimization.linker_script = options->linker_script;
  return 0;
}

/* --link FILE.S (or .s): the built-in assembler writes an object, which
   replaces the input. Its name in the temporary directory is the hash of
   its bytes, so caches keyed on link inputs see .incbin'd files too. */
static int assemble_link_inputs(DynOptions *options, const DynTarget *target) {
  for (size_t i = 0; i < options->explicit_link_input_count; ++i) {
    const char *input = options->link_inputs[i];
    size_t length = strlen(input);
    if (length < 3 || input[length - 2] != '.' || (input[length - 1] != 'S' && input[length - 1] != 's')) continue;
    AsmArch arch = target ? asm_arch_for(target->arch) : ASM_ARCH_COUNT;
    if (arch == ASM_ARCH_COUNT) {
      fprintf(stderr, "%s: error: the built-in assembler has no %s instructions\n", input, target ? target->arch : "target");
      return 2;
    }
    FILE *in = fopen(input, "rb");
    if (!in) {
      fprintf(stderr, "error: cannot read '%s'\n", input);
      return 2;
    }
    char *text = NULL;
    size_t size = 0, capacity = 0;
    bool read_oom = false, read_err = false;
    for (;;) {
      if (size == capacity) {
        size_t next_capacity = capacity ? capacity * 2 : 65536;
        char *grown = next_capacity > capacity ? realloc(text, next_capacity) : NULL;
        if (!grown) {
          read_oom = true;
          break;
        }
        text = grown;
        capacity = next_capacity;
      }
      size_t got = fread(text + size, 1, capacity - size, in);
      if (ferror(in)) {
        read_err = true;
        break;
      }
      if (!got) break;
      size += got;
    }
    fclose(in);
    if (read_oom || read_err) {
      free(text);
      if (read_oom) fprintf(stderr, "error: out of memory\n");
      else fprintf(stderr, "error: cannot read '%s'\n", input);
      return 2;
    }
    /* e_flags the linker checks: RISC-V's float ABI, Arm EABI 5. */
    bool soft = !strcmp(target->abi, "ilp32");
    uint32_t flags = arch == ASM_RISCV64 || arch == ASM_RISCV32 ? (soft && arch == ASM_RISCV32 ? 0u : 4u)
                     : arch == ASM_THUMB ? 0x05000000u : 0u;
    unsigned char *object = NULL;
    size_t object_size = 0;
    char error[1024] = "";
    bool ok = asm_assemble_file(arch, flags, input, text, size, &object, &object_size, error, sizeof(error));
    free(text);
    if (!ok) {
      fprintf(stderr, "%s\n", error[0] ? error : "error: out of memory");
      return 2;
    }
    uint64_t hash = 1469598103934665603ull;
    for (size_t k = 0; k < object_size; ++k) hash = (hash ^ object[k]) * 1099511628211ull;
    char path[4200];
    bool cached_path = false;
    if (!options->no_cache) {
      char cache_root[4096], cache_dir[4120];
      if (dyn_cache_directory(cache_root, sizeof(cache_root)) &&
          snprintf(cache_dir, sizeof(cache_dir), "%s/asm", cache_root) < (int)sizeof(cache_dir) &&
          (!mkdir(cache_dir, 0777) || errno == EEXIST) &&
          snprintf(path, sizeof(path), "%s/dyn-asm-%016llx.o", cache_dir, (unsigned long long)hash) < (int)sizeof(path)) {
        cached_path = true;
      }
    }
    if (!cached_path) {
      if (!asm_temp_dir[0]) {
        const char *root = getenv("TMPDIR");
#ifdef _WIN32
        if (!root) root = getenv("TEMP");
#endif
        if (!root || !*root) root = "/tmp";
        if (!create_private_temp_dir(asm_temp_dir, sizeof(asm_temp_dir), root, "dyn-asm")) {
          asm_temp_dir[0] = 0;
          free(object);
          fprintf(stderr, "error: cannot create temporary directory for '%s'\n", input);
          return 2;
        }
      }
      if (snprintf(path, sizeof(path), "%s/dyn-asm-%016llx.o", asm_temp_dir, (unsigned long long)hash) >= (int)sizeof(path)) {
        free(object);
        fprintf(stderr, "error: object path too long for '%s'\n", input);
        return 2;
      }
    }
    if (cached_path && !access(path, R_OK)) {
      ok = true;
    } else if (cached_path) {
      char tmp[4224];
      int tn = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
      int fd = (tn > 0 && (size_t)tn < sizeof(tmp)) ? mkstemp(tmp) : -1;
      FILE *out = fd >= 0 ? fdopen(fd, "wb") : NULL;
      if (!out && fd >= 0) close(fd);
      ok = out && fwrite(object, 1, object_size, out) == object_size;
      if (out && fclose(out)) ok = false;
      if (ok && rename(tmp, path) != 0) ok = !access(path, R_OK);
      if (!ok && fd >= 0) remove(tmp);
    } else {
      FILE *out = fopen(path, "wb");
      ok = out && fwrite(object, 1, object_size, out) == object_size;
      if (out && fclose(out)) ok = false;
      if (!ok) remove(path);
    }
    free(object);
    if (!ok || asm_object_count == sizeof(asm_objects) / sizeof(*asm_objects)) {
      if (!cached_path) remove(path);
      fprintf(stderr, "error: cannot write the object for '%s'\n", input);
      return 2;
    }
    asm_objects[asm_object_count] = strdup(path);
    if (!asm_objects[asm_object_count]) {
      if (!cached_path) remove(path);
      return 2;
    }
    asm_object_cached[asm_object_count] = cached_path;
    options->link_inputs[i] = asm_objects[asm_object_count++];
    if (options->verbose) fprintf(stderr, "+ (built-in) assemble %s -o %s\n", input, path);
  }
  return 0;
}

static bool strip_recursive_pattern(const char *input, char *out, size_t cap) {
  if (!input) return false;
  if (!strcmp(input, "...")) {
    snprintf(out, cap, ".");
    return true;
  }
  size_t len = strlen(input);
  if ((len >= 4 && !strcmp(input + len - 4, "/..."))
#ifdef _WIN32
      || (len >= 4 && !strcmp(input + len - 4, "\\..."))
#endif
  ) {
    size_t base_len = len - 4;
    if (base_len == 0) snprintf(out, cap, "/");
    else if (base_len < cap) snprintf(out, cap, "%.*s", (int)base_len, input);
    else return false;
    return true;
  }
  return false;
}

static bool tree_skip_dir_name(const char *name) {
  return name[0] == '.' || !strcmp(name, "deps") || !strcmp(name, "build") ||
         !strcmp(name, "node_modules") || !strcmp(name, "target");
}

static bool file_contains_test_fn(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  char line[1024];
  bool found = false;
  while (fgets(line, sizeof(line), f)) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (!strncmp(p, "pub ", 4)) {
      p += 4;
      while (*p == ' ' || *p == '\t') ++p;
    }
    if (!strncmp(p, "fn ", 3)) {
      p += 3;
      while (*p == ' ' || *p == '\t') ++p;
      if (!strncmp(p, "test_", 5) && p[5] && p[5] != '(' && p[5] != ' ') {
        found = true;
        break;
      }
    }
  }
  fclose(f);
  return found;
}

static bool dir_has_tests(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) return false;
  bool found = false;
  struct dirent *entry;
  while ((entry = readdir(d))) {
    const char *name = entry->d_name;
    if (!str_ends_with(name, ".dyn") || !strcmp(name, DYN_HARNESS_FILE)) continue;
    if (str_ends_with(name, "_test.dyn")) {
      found = true;
      break;
    }
    char *child = dyn_path_join(dir, name);
    if (child) {
      bool has = file_contains_test_fn(child);
      free(child);
      if (has) {
        found = true;
        break;
      }
    }
  }
  closedir(d);
  return found;
}

typedef struct {
  char **items;
  size_t count, capacity;
  bool oom;
} TestDirList;

static int test_dir_cmp(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void test_dir_push(TestDirList *list, const char *path) {
  if (list->oom) return;
  if (list->count == list->capacity) {
    size_t nc = list->capacity ? list->capacity * 2 : 16;
    char **grown = realloc(list->items, nc * sizeof(*grown));
    if (!grown) { list->oom = true; return; }
    list->items = grown;
    list->capacity = nc;
  }
  char *copy = strdup(path);
  if (!copy) { list->oom = true; return; }
  list->items[list->count++] = copy;
}

static void collect_test_dirs(const char *dir, TestDirList *list, unsigned depth) {
  if (depth > 32 || list->oom) return;
  if (dir_has_tests(dir)) test_dir_push(list, dir);
  DIR *d = opendir(dir);
  if (!d) return;
  char **subs = NULL;
  size_t sub_count = 0, sub_cap = 0;
  struct dirent *entry;
  while ((entry = readdir(d))) {
    const char *name = entry->d_name;
    if (tree_skip_dir_name(name)) continue;
    char *child = dyn_path_join(dir, name);
    if (!child) { list->oom = true; break; }
    struct stat st;
    if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
      if (sub_count == sub_cap) {
        size_t nc = sub_cap ? sub_cap * 2 : 8;
        char **grown = realloc(subs, nc * sizeof(*grown));
        if (!grown) { free(child); list->oom = true; break; }
        subs = grown;
        sub_cap = nc;
      }
      subs[sub_count++] = child;
    } else {
      free(child);
    }
  }
  closedir(d);
  if (sub_count > 1) qsort(subs, sub_count, sizeof(*subs), test_dir_cmp);
  for (size_t i = 0; i < sub_count; ++i) {
    collect_test_dirs(subs[i], list, depth + 1);
    free(subs[i]);
  }
  free(subs);
}

static bool dir_has_subdir_tests(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) return false;
  bool found = false;
  struct dirent *entry;
  while ((entry = readdir(d)) && !found) {
    const char *name = entry->d_name;
    if (tree_skip_dir_name(name)) continue;
    char *child = dyn_path_join(dir, name);
    if (!child) break;
    struct stat st;
    if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
      TestDirList sub = {0};
      collect_test_dirs(child, &sub, 1);
      found = sub.count > 0;
      for (size_t i = 0; i < sub.count; ++i) free(sub.items[i]);
      free(sub.items);
    }
    free(child);
  }
  closedir(d);
  return found;
}

static int run_test_recursive(const DynOptions *options, const char *base_dir, const char *compiler) {
  if (!dyn_path_is_directory(base_dir)) {
    fprintf(stderr, "error: input must be a directory: '%s'\n", base_dir);
    return 2;
  }
  TestDirList dirs = {0};
  collect_test_dirs(base_dir, &dirs, 0);
  if (dirs.oom) {
    for (size_t i = 0; i < dirs.count; ++i) free(dirs.items[i]);
    free(dirs.items);
    fprintf(stderr, "error: out of memory scanning '%s'\n", base_dir);
    return 2;
  }
  if (!dirs.count) {
    free(dirs.items);
    fprintf(stderr, "error: no test modules found under '%s'\n", base_dir);
    return 1;
  }
  if (dirs.count > 1) qsort(dirs.items, dirs.count, sizeof(*dirs.items), test_dir_cmp);
  struct timespec total_t0 = timer_start();
  RecursiveTestTotals totals = {.active = true};
  recursive_test_totals = &totals;
  ++multi_iteration_depth;
  for (size_t i = 0; i < dirs.count; ++i) {
    DynOptions one = *options;
    one.input = dirs.items[i];
    one.recursive = false;
    single_file_name = NULL;
    single_test_file_filter = NULL;
    dyn_sources_single_file(NULL, NULL);
    totals.header_printed = false;
    size_t prev_p = totals.passed, prev_f = totals.failed;
    if (!options->filter) print_test_module_header(dirs.items[i]);
    int rc = execute_command(&one, compiler);
    clear_harness_test_cache();
    free(harness_targets);
    harness_targets = NULL;
    harness_count = 0;
    if (rc != 0) {
      ++totals.modules_ran;
      ++totals.modules_failed;
    } else if (totals.passed > prev_p || totals.failed > prev_f || !options->filter) {
      ++totals.modules_ran;
    }
  }
  --multi_iteration_depth;
  recursive_test_totals = NULL;
  for (size_t i = 0; i < dirs.count; ++i) free(dirs.items[i]);
  free(dirs.items);

  if (options->filter && totals.passed + totals.failed == 0 && totals.modules_failed == 0) {
    fprintf(stderr, "error: no test functions matched --filter '%s'\n", options->filter);
    return 1;
  }
  unsigned long long total_ms = (unsigned long long)(elapsed_ms(total_t0) + 0.5);
  bool failed = totals.modules_failed > 0 || totals.failed > 0;
  size_t mod_passed = totals.modules_ran >= totals.modules_failed ? totals.modules_ran - totals.modules_failed : 0;
  if (dyn_use_color(stdout)) {
    printf("\ntest summary: %s%s\x1b[0m. %zu modules (%zu passed, %zu failed); %zu passed; %zu failed \x1b[2m(%llums)\x1b[0m\n",
           failed ? "\x1b[1;31m" : "\x1b[1;32m",
           failed ? "FAILED" : "ok",
           totals.modules_ran, mod_passed, totals.modules_failed,
           totals.passed, totals.failed, total_ms);
  } else {
    printf("\ntest summary: %s. %zu modules (%zu passed, %zu failed); %zu passed; %zu failed (%llums)\n",
           failed ? "FAILED" : "ok",
           totals.modules_ran, mod_passed, totals.modules_failed,
           totals.passed, totals.failed, total_ms);
  }
  fflush(stdout);
  return failed ? 1 : 0;
}

static int execute_command(DynOptions *options, const char *compiler) {
  DynWork work = {.remaining = options->max_work};
  unsigned vet_findings = 0;
  /* check --strict runs vet's checks too. */
  bool vet = is_command(options, "vet") || (is_command(options, "check") && options->strict);
  DynVetCasts vet_casts = {0};
  /* --no-float selects #target(float: none) files, such as the scalar
     search routines instead of the SSE ones. */
  static DynTarget no_float_target;
  static DynBoard board;
  int board_status = select_board(options, &board);
  if (board_status) return board_status;
  const DynTarget *selected_target = dyn_target_find(options->target);
  int assembled = assemble_link_inputs(options, selected_target);
  if (assembled) return assembled;
  /* Wasm has no FP register state to keep untouched: there --no-float
     would be accepted and mean nothing. */
  if (selected_target && options->optimization.no_float && !strcmp(selected_target->arch, "wasm32")) {
    fprintf(stderr, "error: --no-float applies to native targets; %s has no FP register state to avoid\n",
            selected_target->name);
    return 2;
  }
  if (selected_target && (options->optimization.no_float || (options->optimization.board && board.supervisor) ||
                          options->optimization.race)) {
    no_float_target = *selected_target;
    no_float_target.no_float = options->optimization.no_float;
    no_float_target.supervisor = options->optimization.board && board.supervisor;
    no_float_target.race = options->optimization.race;
    selected_target = &no_float_target;
  }
  if (is_command(options, "fuzz"))
    options->optimization.fuzz_cov = true;
  DynContext context = {.diagnostic = options->fix_pass ? silent_diagnostic : NULL, .work = options->max_work ? &work : NULL, .target = selected_target, .optimization = &options->optimization, .runtime_support = options->runtime_support, .json_diagnostics = options->json_diagnostics, .vet = vet, .vet_raw = options->vet_raw, .vet_findings = &vet_findings, .vet_casts = vet ? &vet_casts : NULL, .timings = options->timings, .strip = options->strip, .strict_syntax = true, .fix_pass = options->fix_pass};
  if (is_command(options, "help")) {
    dyn_cli_help(options->input);
    return 0;
  }
  if (is_command(options, "version")) {
    puts("dyn " DYN_VERSION);
    return 0;
  }
  if (is_command(options, "lsp")) {
    if (!context.target) { fprintf(stderr, "error: unknown LSP target '%s'\n", options->target); return 2; }
    return dyn_lsp(context.target);
  }
  if (is_command(options, "cache")) return dyn_cache_command(options->input);
  if (is_command(options, "guide")) return dyn_guide(options->input, options->guide_brief);
  if (is_command(options, "docs") && (!options->input || options->docs_search)) {
    return dyn_docs_list(options->docs_search);
  }
  if (is_command(options, "fmt") || is_command(options, "docs")) {
    if (is_command(options, "fmt") && options->input && !strcmp(options->input, "-"))
      return dyn_format_stdin(options->format_check, options->format_diff);
    char fmt_base[4096];
    if (is_command(options, "fmt") && strip_recursive_pattern(options->input, fmt_base, sizeof(fmt_base))) {
      options->input = fmt_base;
      options->recursive = true;
    }
    char *sdk_path = NULL;
    bool is_single = false;
    bool available = false;
    if (options->input) {
      if (dyn_path_is_directory(options->input)) available = true;
      else if (single_file_module(options)) { available = true; is_single = true; }
    }
    if (!available && is_command(options, "docs")) {
      sdk_path = dyn_module_resolve_sdk(options->input);
      if (sdk_path) {
        options->input = sdk_path;
        available = dyn_path_is_directory(options->input) || single_file_module(options);
      } else {
        char gone[2048];
        if (dyn_module_gone(options->input, gone, sizeof(gone))) {
          fprintf(stderr, "error: module '%s' %s\n", options->input, gone);
          return 2;
        }
        DynModuleSuggestions sug;
        if (dyn_sdk_suggest_modules(options->input, NULL, &sug) == 1) {
          sdk_path = dyn_module_resolve_sdk(sug.paths[0]);
          if (sdk_path) {
            options->input = sdk_path;
            available = dyn_path_is_directory(options->input) || single_file_module(options);
          }
        } else if (sug.count > 1) {
          fprintf(stderr, "error: module '%s' matches multiple SDK modules:", options->input);
          for (size_t i = 0; i < sug.count; ++i)
            fprintf(stderr, "%s %s", i ? "," : "", sug.paths[i]);
          fputc('\n', stderr);
          return 2;
        }
      }
    }
    if (!available) {
      fprintf(stderr, "error: %s requires a module directory or a .dyn file\n", options->command);
      free(sdk_path);
      return 2;
    }
    int result = is_command(options, "fmt")
                     ? (is_single
                            ? dyn_format_directory_ex(options->input, options->format_check, options->format_diff)
                            : dyn_format_tree(options->input, options->format_check, options->format_diff))
                     : dyn_docs_directory(options->input, options->docs_json);
    free(sdk_path);
    return result;
  }
  bool test_cmd = is_command(options, "test");
  bool bench_cmd = is_command(options, "bench");
  bool fuzz_cmd = is_command(options, "fuzz");
  bool harness_cmd = test_cmd || bench_cmd || fuzz_cmd;
  bool run = is_command(options, "run") || harness_cmd;
  if (options->update_snapshots && is_command(options, "test")) {
    setenv("DYN_UPDATE_SNAPSHOTS", "1", 1);
  }
  if (test_cmd) {
    char test_base[4096];
    bool pattern_rec = strip_recursive_pattern(options->input, test_base, sizeof(test_base));
    if (pattern_rec || options->recursive) {
      return run_test_recursive(options, pattern_rec ? test_base : (options->input ? options->input : "."), compiler);
    }
  }
  bool user_no_cache = options->no_cache;
  if (harness_cmd) {
    if (!options->input) options->input = ".";
    if (bench_cmd && !options->release) {
      options->release = true;
      if (!options->debug_info_set) options->debug_info = false;
    }
    context.include_tests = true;
    options->no_cache = true;
    if (!options->verbose) options->quiet = true;
  }
  /* `dyn check`, `dyn fix` and `dyn vet` include the module's *_test.dyn
     files too: a test that no longer compiles fails check, not only test. */
  if (options->fix_pass || vet || is_command(options, "check")) context.include_tests = true;
  if (!is_command(options, "check") && !vet && !is_command(options, "build") && !is_command(options, "query") && !run) {
    /* A misspelled command names the closest one. */
    static const char *const commands[] = {"check", "fix", "vet", "build", "run", "test", "bench", "fuzz", "fmt",
                                           "docs", "doc", "guide", "query", "lsp", "cache", "init", "new", "get",
                                           "add", "remove", "rm", "doctor", "completions", "bind", "sandbox", "merge-driver", "rename", "help",
                                           "version"};
    const char *closest = NULL;
    unsigned best = 3;
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
      unsigned distance = dyn_edit_distance(options->command, commands[i]);
      if (distance < best && distance < strlen(commands[i])) {
        best = distance;
        closest = commands[i];
      }
    }
    if (closest)
      fprintf(stderr, "error: unknown command '%s'; did you mean '%s'?\n", options->command, closest);
    else
      fprintf(stderr, "error: unknown command '%s'; dyn help lists the commands\n", options->command);
    return 2;
  }
  if (!options->input) {
    fprintf(stderr, "error: %s requires a module directory\n", options->command);
    return 2;
  }
  if (run && options->no_link) {
    fprintf(stderr, "error: run cannot be combined with --no-link\n");
    return 2;
  }
  if (run && options->shared) {
    fprintf(stderr, "error: run cannot be combined with --shared\n");
    return 2;
  }
  if (options->shared && options->no_link && !options->emit_object) {
    fprintf(stderr, "error: --shared --no-link requires --emit-object\n");
    return 2;
  }
  if (!dyn_path_is_directory(options->input) && !single_file_module(options)) {
    fprintf(stderr, "error: input must be a module directory or a .dyn file: '%s'\n", options->input);
    return 2;
  }
  if (!context.target) {
    fprintf(stderr, "error: target '%s' is not implemented; supported targets: ", options->target);
    for (size_t ti = 0; dyn_target_at(ti); ++ti)
      fprintf(stderr, "%s%s", ti ? ", " : "", dyn_target_at(ti)->name);
    fputc('\n', stderr);
    return 2;
  }
  bool text_emit = options->emit_ir || options->emit_c || options->emit_header;
  if (!text_emit && !strcmp(context.target->kernel, "none") && (run || (options->shared && !options->no_link))) {
    fprintf(stderr, "error: bare-metal targets build static images only; run them under an emulator or on the board\n");
    return 2;
  }
  if (!text_emit && !strcmp(context.target->arch, "wasm32") &&
      (run || (is_command(options, "build") &&
       (!strcmp(context.target->kernel, "wasi") && options->shared)))) {
    fprintf(stderr, "error: Wasm requires an external host: run a browser app from its index.html or a WASI command "
                    "under a WASI runtime; WASI commands forbid --shared\n");
    return 2;
  }
  bool native = (is_command(options, "build") || run) && !text_emit;
  if (options->runtime_support && (!native || !options->release || !options->shared || !options->emit_object || !options->no_link || options->emit_asm)) {
    fprintf(stderr, "error: --runtime-support requires native --release --shared --emit-object --no-link\n"); return 2;
  }
  options->native_backend = native;
  struct timespec phase = timer_start();
  if (options->optimization.native_cpu) {
    if (strcmp(options->target, DYN_HOST_TARGET)) {
      fprintf(stderr, "error: --cpu native requires the host target\n");
      return 2;
    }
    if (native) {
      options->optimization.cpu = strdup("native");
      options->optimization.features = strdup(dyn_native_host_features());
      if (!options->optimization.cpu || !options->optimization.features) return 2;
    }
  }
  if (options->optimization.level && !options->release) {
    fprintf(stderr, "error: --opt-level requires --release\n");
    return 2;
  }
  if (options->optimization.level == 1 && !native) {
    fprintf(stderr, "error: --opt-level 1 currently requires the independent backend\n");
    return 2;
  }
  if (options->optimization.sample_profile && native && (!options->release || access(options->optimization.sample_profile, R_OK))) {
    fprintf(stderr, "error: independent --sample-profile requires --release and a readable text profile\n");
    return 2;
  }
  if (options->optimization.sample_profile && !native) {
    fprintf(stderr, "error: --sample-profile requires build/run\n");
    return 2;
  }
  if ((options->optimization.profile_generate || options->optimization.profile_use) && (!native || !options->release)) {
    fprintf(stderr, "error: --profile-generate and --profile-use require build/run --release\n");
    return 2;
  }
  if (options->optimization.profile_generate && options->optimization.profile_use) {
    fprintf(stderr, "error: --profile-generate and --profile-use build different programs; pass one\n");
    return 2;
  }
  if (options->optimization.profile_generate && (options->runtime_support || options->shared ||
      (strcmp(options->target, "x86_64-linux") && strcmp(options->target, "aarch64-linux") &&
       strcmp(options->target, "riscv64-linux")))) {
    fprintf(stderr, "error: --profile-generate builds Linux executables (x86_64, aarch64 or riscv64)\n");
    return 2;
  }
  if (options->optimization.profile_generate && options->optimization.profile_generate[0] != '/') {
    /* The program writes the profile wherever it runs: keep the path the
       build was given. */
    char directory[4096];
    const char *relative = options->optimization.profile_generate;
    size_t size = strlen(relative) + sizeof(directory) + 2;
    char *absolute = getcwd(directory, sizeof(directory)) ? malloc(size) : NULL;
    if (!absolute) {
      fprintf(stderr, "error: cannot resolve --profile-generate %s\n", relative); return 2;
    }
    snprintf(absolute, size, "%s/%s", directory, relative);
    options->optimization.profile_generate = absolute;
  }
  if (options->optimization.profile_use) {
    options->optimization.profile_use_hash = dyn_cache_file_hash(options->optimization.profile_use);
    if (!options->optimization.profile_use_hash) {
      fprintf(stderr, "error: cannot read profile %s\n", options->optimization.profile_use); return 2;
    }
  }
  if (options->optimization.sample_profile) {
    options->optimization.profile_hash = dyn_cache_file_hash(options->optimization.sample_profile);
    if (!options->optimization.profile_hash) {
      fprintf(stderr, "error: failed to read sample profile\n"); return 2;
    }
  }
  /* Diagnostics must be regenerated even when all artifacts were cached. */
  if (options->optimization.remarks) {
    options->no_cache = true;
    options->jobs = 1; /* Keep optimization diagnostics ordered. */
  }
  context.no_cache = options->no_cache;
  if (!options->no_cache && !options->compiler_hash)
    options->compiler_hash = dyn_cache_file_hash(compiler);
  context.compiler_hash = options->compiler_hash;
  /* Script mode: a run whose files are unchanged since the last one
     executes the program it built then, without loading a source. */
  char run_directory[4096] = {0};
  char run_program[4200] = {0};
  bool run_cached = false;
  bool has_overlays = options->overlay_count > 0 || options->overlay_dir != NULL;
  if (run && !harness_cmd && !options->no_cache && !has_overlays && strcmp(context.target->arch, "wasm32") && !options->shared) {
    char run_input[4096];
    int n = single_file_name ? snprintf(run_input, sizeof(run_input), "%s/%s", options->input, single_file_name)
                             : snprintf(run_input, sizeof(run_input), "%s", options->input);
    run_cached = n > 0 && (size_t)n < sizeof(run_input) &&
                 dyn_run_cache_directory(options, compiler, run_input, run_directory, sizeof(run_directory));
#ifdef _WIN32
    if (run_cached) snprintf(run_program, sizeof(run_program), "%s/program.exe", run_directory);
#else
    if (run_cached) snprintf(run_program, sizeof(run_program), "%s/program", run_directory);
#endif
    if (run_cached && !access(run_program, X_OK) && dyn_run_stamp_valid(run_directory)) {
      if (options->verbose) fprintf(stderr, "cached %s\n", run_program);
      if (options->timings) fprintf(stderr, "timing cached run %.3f ms\n", elapsed_ms(phase));
      cleanup_asm_temp();
      return run_executable(run_program, options);
    }
  }
  DynSources sources;
  int result = dyn_sources_load(&context, options->input, &sources);
  if (result) return result;
  DynSources cli_overlays = {0};
  if (has_overlays) {
    if (!load_cli_overlays(&context, options, options->input, &cli_overlays) ||
        !apply_root_overlays(&context, options->input, &sources, &cli_overlays)) {
      dyn_sources_free(&cli_overlays);
      dyn_sources_free(&sources);
      return 2;
    }
  }
  if (harness_cmd) {
    if (sources.count == 0) {
      dyn_sources_free(&cli_overlays);
      dyn_sources_free(&sources);
      if (test_cmd && dir_has_subdir_tests(options->input)) {
        fprintf(stderr, "error: no .dyn files in '%s' (subdirectories contain tests; run 'dyn test ./...' or 'dyn test -r %s')\n",
                options->input, options->input);
      } else {
        fprintf(stderr, "error: no .dyn files found in '%s'\n", options->input);
      }
      return 1;
    }
    if (!harness_discover_and_append(&context, &sources, options, options->input,
                                     test_cmd, bench_cmd, fuzz_cmd, &harness_targets, &harness_count)) {
      fprintf(stderr, "error: failed to construct %s harness\n", options->command);
      dyn_sources_free(&cli_overlays);
      dyn_sources_free(&sources);
      return 2;
    }
    if (!harness_count) {
      dyn_sources_free(&cli_overlays);
      dyn_sources_free(&sources);
      if (options->filter) {
        if (recursive_test_totals && recursive_test_totals->active) return 0;
        fprintf(stderr, "error: no %s functions matched --filter '%s'\n", options->command, options->filter);
        return 1;
      }
      if (test_cmd && !(recursive_test_totals && recursive_test_totals->active) &&
          dir_has_subdir_tests(options->input)) {
        fprintf(stderr, "hint: subdirectories contain tests; run 'dyn test ./...' to run them\n");
      }
      if (options->docs_json) {
        puts("{\"tests\":[],\"passed\":0,\"failed\":0,\"cached\":0,\"ms\":0,\"ok\":true}");
        return 0;
      }
      printf("no matching %s functions found\n", options->command);
      return 0;
    }
    if (test_cmd && !options->docs_json && recursive_test_totals && recursive_test_totals->active)
      print_test_module_header(options->input);
  }
  DynSources project_sources = {0};
  result = has_overlays
               ? dyn_module_load_project_overlay(options->input, &sources, &cli_overlays, &project_sources)
               : dyn_module_load_project(options->input, &sources, &project_sources);
  dyn_sources_free(&cli_overlays);
  if (result) {
    dyn_sources_free(&sources);
    return result;
  }
  dyn_sources_free(&sources);
  sources = project_sources;
  if (options->timings) fprintf(stderr, "timing load %.3f ms\n", elapsed_ms(phase));
  char *main_path = dyn_path_join(options->input, harness_cmd ? DYN_HARNESS_FILE : (single_file_name ? single_file_name : "main.dyn"));
  if (options->emit_ir) {
    result = main_path ? emit_ir_dump(&sources, main_path, options) : 2;
    dyn_sources_free(&sources);
    free(main_path);
    return result;
  }
  if (options->emit_c || options->emit_header) {
    result = main_path ? emit_c_output(&sources, main_path, options) : 2;
    dyn_sources_free(&sources);
    free(main_path);
    return result;
  }
  bool build = is_command(options, "build") || run;
  if (build && !options->no_link) {
    result = add_source_native_links(&context, &sources, options);
    if (result) {
      dyn_sources_free(&sources);
      free(main_path);
      return result;
    }
  }
  if (check_dependency_capabilities(&sources, options->input, vet && options->vet_caps && !options->fix_pass)) {
    dyn_sources_free(&sources);
    free(main_path);
    return 1;
  }
  if (build && !options->no_link && !context.target->executable_link) {
    fprintf(stderr, "error: target '%s' supports object/assembly generation only; use " "--no-link\n", context.target->name);
    dyn_sources_free(&sources);
    free(main_path);
    return 1;
  }
  phase = timer_start();
  if (is_command(options, "query")) {
    result = dyn_query_sources(&sources, main_path, options);
    dyn_sources_free(&sources); free(main_path); return result;
  }
  clear_harness_test_cache();
  if (test_cmd && harness_count && test_cache_active(options, user_no_cache)) {
    const char **tnames = malloc(harness_count * sizeof(*tnames));
    harness_closure_hashes = calloc(harness_count, sizeof(uint64_t));
    harness_cache_hits = calloc(harness_count, sizeof(bool));
    if (tnames && harness_closure_hashes && harness_cache_hits) {
      for (size_t i = 0; i < harness_count; ++i) tnames[i] = harness_targets[i].name;
      if (dyn_test_cache_prepare(&sources, main_path, options, compiler, tnames, harness_count,
                                 harness_closure_hashes, harness_cache_hits)) {
        size_t cached_count = 0;
        for (size_t i = 0; i < harness_count; ++i)
          if (harness_cache_hits[i]) ++cached_count;
        if (cached_count == harness_count) {
          if (options->docs_json) {
            fputs("{\"tests\":[", stdout);
            for (size_t i = 0; i < harness_count; ++i) {
              if (i > 0) fputc(',', stdout);
              fputs("{\"name\":", stdout);
              test_print_json_str(stdout, harness_targets[i].name, strlen(harness_targets[i].name));
              fputs(",\"status\":\"cached\",\"cached\":true,\"ms\":0,\"exit_code\":0,\"stdout\":\"\",\"stderr\":\"\"}", stdout);
            }
            fprintf(stdout, "],\"passed\":%zu,\"failed\":0,\"cached\":%zu,\"ms\":0,\"ok\":true}\n",
                    harness_count, cached_count);
          } else {
            bool color = dyn_use_color(stdout);
            for (size_t i = 0; i < harness_count; ++i)
              print_one_test_line_ex(harness_targets[i].name, 0, 0, color, true);
            if (color) {
              printf("test result: \x1b[1;32mok\x1b[0m. %zu passed; 0 failed \x1b[2m(0ms, %zu cached)\x1b[0m\n",
                     harness_count, cached_count);
            } else {
              printf("test result: ok. %zu passed; 0 failed (0ms, %zu cached)\n",
                     harness_count, cached_count);
            }
          }
          fflush(stdout);
          if (recursive_test_totals && recursive_test_totals->active)
            recursive_test_totals->passed += harness_count;
          free(tnames);
          clear_harness_test_cache();
          dyn_sources_free(&sources);
          free(main_path);
          return 0;
        }
      } else {
        clear_harness_test_cache();
      }
    } else {
      clear_harness_test_cache();
    }
    free(tnames);
  }
  DynCheckResult checked = {0};
  if (vet) checked = dyn_vet_sources(&sources, main_path, options->input);
  else if (!build) checked = multi_iteration_depth ? dyn_check_sources(&sources, main_path, false)
                                                   : dyn_check_sources_owned(&sources, main_path, false);
  if (checked.errors || vet_findings) {
    dyn_sources_free(&sources);
    free(main_path);
    return 1;
  }
  if (options->timings && !build) fprintf(stderr, "timing check %.3f ms\n", elapsed_ms(phase));
  if (!build) {
    if (!options->quiet && !options->fix_pass) puts("ok");
    /* The process exits next on single checks; free on sanitizer builds and multi-iteration loops. */
#if !DYN_SANITIZED
    if (multi_iteration_depth)
#endif
    {
      dyn_sources_free(&sources);
      free(main_path);
    }
    return 0;
  }
  char *base = dyn_path_basename(options->input);
  char run_temp_dir[4096] = {0};
  char run_output[4120] = {0};
  const char *temporary_root = getenv("TMPDIR");
#ifdef _WIN32
  if (!temporary_root) temporary_root = getenv("TEMP");
#endif
  if (!temporary_root || !*temporary_root) temporary_root = "/tmp";
  if (run) {
    if (!create_private_temp_dir(run_temp_dir, sizeof(run_temp_dir),
                                 run_cached ? run_directory : temporary_root,
                                 run_cached ? "program" : "dyn-run")) {
      perror("error: create run directory");
      dyn_sources_free(&sources);
      free(main_path);
      free(base);
      return 2;
    }
#ifdef _WIN32
    snprintf(run_output, sizeof(run_output), "%s/program.exe", run_temp_dir);
#else
    snprintf(run_output, sizeof(run_output), "%s/program", run_temp_dir);
#endif
  }
  const char *output = run ? run_output : options->output ? options->output : base;
  /* `dyn build hello` beside the module directory hello: the default name
     is the directory itself, so the executable goes inside it, as
     hello/hello ("built hello/hello" says where). */
  char inside_output[4096];
  if (!run && !options->output && !options->no_link && dyn_path_is_directory(output)) {
    size_t directory_length = strlen(options->input);
    while (directory_length > 1 && options->input[directory_length - 1] == '/') --directory_length;
    const char *suffix = !strcmp(context.target->kernel, "windows") ? ".exe" : "";
    int n = snprintf(inside_output, sizeof(inside_output), "%.*s/%s%s", (int)directory_length, options->input, base, suffix);
    if (n > 0 && (size_t)n < sizeof(inside_output)) output = inside_output;
  }
  /* Writing a file over a directory fails late with "rename output"; say
     so first. */
  if (!run && !options->no_link && dyn_path_is_directory(output)) {
    fprintf(stderr, "error: output '%s' is a directory; name the output file with --output\n", output);
    dyn_sources_free(&sources); free(main_path); free(base); return 2;
  }
  // Run reuses native objects, but never persists its temporary executable.
  bool cacheable = strcmp(context.target->arch, "wasm32") && !options->shared && !options->no_link && !options->emit_object && !options->emit_asm;
  if (cacheable && !options->no_cache) {
    if (!options->compiler_hash) options->compiler_hash = dyn_cache_file_hash(compiler);
    if (!run) options->build_cache_key = dyn_cache_build_key(&sources, options, compiler);
  }
  if (!run && cacheable && dyn_cache_hit(&sources, options, compiler, output)) {
    if (!options->quiet) printf("cached %s\n", output);
#if DYN_SANITIZED
    dyn_sources_free(&sources);
    free(main_path);
    free(base);
#endif
    return 0;
  }
  char object[4120], assembly[4096];
  char obj_temp_dir[4096] = {0};
  /* A native object is private unless requested: "<output>.o" may name a --link input. On macOS it is kept beside the output when DWARF is emitted, because the executable's debug map refers to the object's DWARF. */
  bool private_object = native && !options->emit_object && !options->no_link;
  bool kept_object = private_object && options->debug_info && !strcmp(context.target->kernel, "darwin");
  if (kept_object) {
    private_object = false;
    if (snprintf(object, sizeof(object), "%s.dynnative.o", output) >= (int)sizeof(object)) {
      fprintf(stderr, "error: output path too long\n");
      cleanup_temp_dir_file(run_temp_dir, run_output);
      dyn_sources_free(&sources); free(main_path); free(base); return 2;
    }
  }
  if (private_object) {
    if (!create_private_temp_dir(obj_temp_dir, sizeof(obj_temp_dir), temporary_root, "dyn-object")) {
      perror("error: create native object directory");
      cleanup_temp_dir_file(run_temp_dir, run_output);
      dyn_sources_free(&sources); free(main_path); free(base); return 2;
    }
    /* External linkers such as zig cc require an .o suffix on object inputs. */
    snprintf(object, sizeof(object), "%s/object.o", obj_temp_dir);
  }
  /* An object that is itself the output (--emit-object --no-link) keeps a
     name that already ends in .o or .obj; otherwise it is "<output>.o". */
  size_t output_length = strlen(output);
  bool named_object = options->emit_object && options->no_link &&
      ((output_length > 2 && !strcmp(output + output_length - 2, ".o")) ||
       (output_length > 4 && !strcmp(output + output_length - 4, ".obj")));
  if ((!private_object && !kept_object && snprintf(object, sizeof(object), named_object ? "%s" : "%s.o", output) >= (int)sizeof(object)) || snprintf(assembly, sizeof(assembly), "%s.s", output) >= (int)sizeof(assembly)) {
    fprintf(stderr, "error: output path too long\n");
    cleanup_temp_dir_file(obj_temp_dir, private_object ? object : NULL);
    cleanup_temp_dir_file(run_temp_dir, run_output);
    dyn_sources_free(&sources); free(main_path); free(base); return 2;
  }
  phase = timer_start();
  /* A Dyn function a --link object references (assembly calling
     drivers.uart.init) is kept and global even when Dyn code never calls it
     and it is not pub; the object then depends on those names. */
  if (options->explicit_link_input_count && !options->optimization.linked_symbols) {
    char **defined = NULL, **used = NULL;
    size_t defined_count = 0, used_count = 0;
    if (dyn_link_elf_symbols(options->link_inputs, options->explicit_link_input_count, &defined, &defined_count,
                             &used, &used_count)) {
      options->optimization.linked_symbols = used;
      options->optimization.linked_symbol_count = used_count;
      if (used_count) options->build_cache_key = 0;
      used = NULL;
      used_count = 0;
    }
    dyn_link_elf_names_free(defined, defined_count);
    dyn_link_elf_names_free(used, used_count);
  }
  /* Native objects depend on source and code-generation options, not link inputs or output names. Reuse them when relinking or running again. */
  if (cacheable && !options->no_cache) {
    if (!run && !options->build_cache_key)
      options->build_cache_key = dyn_cache_build_key(&sources, options, compiler);
    options->codegen_cache_key = dyn_cache_codegen_key(&sources, options, compiler);
  }
  bool restored = cacheable && dyn_object_cache_restore(&sources, options, compiler, output, object);
  if (restored && options->verbose) fprintf(stderr, "cached native object\n");
  if (!restored) {
    DynSource module_source = {0};
    bool move_sources = !(run && run_cached) &&
                        (!cacheable || options->no_cache ||
                         (options->codegen_cache_key != 0 && (run || options->build_cache_key != 0)));
    result = move_sources ? dyn_sources_merge_owned(&sources, main_path, &module_source)
                          : dyn_sources_merge(&sources, main_path, &module_source);
    if (!result && move_sources)
      dyn_sources_free(&sources);
    /* The merged source holds its own references to the syntax trees, and
       the caches read only paths and text: the trees go with the merged
       source's once its IR is lowered. */
    for (size_t i = 0; i < sources.count; ++i) dyn_source_discard_syntax(&sources.items[i]);
    module_source.context = context;
    module_source.context.lazy_library =
        native && !options->shared && !options->emit_object && !options->emit_asm &&
        !options->no_link && !options->explicit_link_input_count && !options->runtime_support;
    DynIrProgram prepared;
    bool have_ir = false;
    if (!result) {
      result = dyn_codegen_prepare_owned(&module_source, options->shared, NULL, &prepared);
      have_ir = !result;
    }
    /* Explicit objects, libraries and --link inputs preserve public ABI roots.
       Libraries discovered from #link are C providers that reach Dyn code only
       through function values, so they do not keep public functions alive. */
    /* --no-float keeps only what main, export fn and initializers reach, so
       an unused public float function of a library cannot keep FP code in
       an object either. */
    if (!result && native && !options->shared &&
        ((!options->emit_object && !options->emit_asm && !options->no_link && !options->explicit_link_input_count) ||
         options->optimization.no_float) &&
        !options->runtime_support) {
      struct timespec pruning = timer_start();
      if (!dyn_ir_fold_build_flags(&prepared, options->optimization.check_memory)) result = 2;
      bool wasm = !strcmp(context.target->arch, "wasm32");
      bool need_early_prune = options->release || wasm || options->optimization.profile_generate ||
                              options->optimization.profile_use;
      if (!result && need_early_prune && !dyn_ir_prune_functions_imports(&prepared, wasm)) {
        fprintf(stderr, "error: failed to compute executable reachability\n");
        result = 2;
      } else if (!result && !need_early_prune) {
        prepared.live.prune_executable = true;
      }
      if (options->timings) fprintf(stderr, "timing detail reachability %.3f ms\n", elapsed_ms(pruning));
    }
    if (!result && options->release && !options->debug_info && !options->optimization.sample_profile &&
        !options->optimization.profile_use && !options->optimization.profile_generate &&
        !options->optimization.remarks && strcmp(context.target->arch, "wasm32")) {
      /* Release builds without debug info or profiles never read source text, maps, or line tables during codegen. */
      free(module_source.text); module_source.text = NULL; module_source.length = 0;
      dyn_location_free(&prepared.locations);
    }
    if (!result) result = emit_native(&module_source, &prepared, object, options->emit_asm ? assembly : NULL, options);
    if (have_ir) dyn_codegen_release(&prepared);
    dyn_source_free(&module_source);
    if (!result && cacheable) dyn_object_cache_store(&sources, options, compiler, output, object);
  }
  if (options->timings) fprintf(stderr, "timing codegen %.3f ms\n", elapsed_ms(phase));
  phase = timer_start();
  if (!result && !options->no_link)
    result = options->shared ? dyn_link_shared(&context, object, output, options->link_inputs, options->link_input_count, options->verbose) : dyn_link_executable(&context, object, output, options->link_inputs, options->link_input_count, options->release && !options->debug_info, options->no_pie, options->verbose);
  /* A browser app (no --shared): its JavaScript glue and page beside it. */
  if (!result && !options->no_link && !options->shared && !strcmp(context.target->kernel, "browser")) {
    char directory[4096];
    snprintf(directory, sizeof(directory), "%s", options->input);
    if (!dyn_path_is_directory(directory)) {
      char *slash = strrchr(directory, '/');
      if (slash) *slash = 0;
      else snprintf(directory, sizeof(directory), ".");
    }
    result = dyn_browser_glue(directory, output, options->verbose);
  }
  if (!result && !run && cacheable) dyn_cache_store(&sources, options, compiler, output);
  if (options->timings && !options->no_link) fprintf(stderr, "timing link %.3f ms\n", elapsed_ms(phase));
  if (!options->emit_object && !options->no_link) {
    if (!kept_object || run) remove(object);
    if (!strcmp(context.target->arch, "wasm32")) {
      char *imports = malloc(strlen(object) + 9);
      if (imports) {
        sprintf(imports, "%s.imports", object);
        remove(imports);
        free(imports);
      }
    }
  }
  if (obj_temp_dir[0]) rmdir(obj_temp_dir);
  /* A run prints only what the program prints. */
  if (!result && !options->quiet && (!run || options->verbose))
    fprintf(run ? stderr : stdout, "built %s\n", options->no_link ? object : output);
  /* Keep the program for the next run, with the stamp that says when it
     is still current. A stamp that cannot be written only costs a build. */
  if (!result && run && run_cached) {
    if (!rename(output, run_program)) {
      if (!dyn_run_stamp_write(run_directory, &sources, options, compiler, run_input_path(options))) {
        char stamp[4200];
        snprintf(stamp, sizeof(stamp), "%s/stamp", run_directory);
        remove(stamp);
      }
      output = run_program;
    } else run_cached = false;
  }
  if (!result && harness_cmd) {
    result = run_harness(output, harness_targets, harness_count, options);
    cleanup_temp_dir_file(run_temp_dir, output);
  } else if (!result && run) {
    char **arguments = calloc(options->run_argument_count + 2, sizeof(char *));
    if (!arguments) result = 2;
    else {
      fflush(stdout);
      arguments[0] = (char *)output;
      for (size_t k = 0; k < options->run_argument_count; ++k) arguments[k + 1] = options->run_arguments[k];
      result = dyn_host_spawn(arguments);
      free(arguments);
    }
    cleanup_temp_dir_file(run_temp_dir, run_cached ? NULL : output);
  } else if (run) {
    cleanup_temp_dir_file(run_temp_dir, run_output);
  }
  dyn_sources_free(&sources);
  free(main_path);
  free(base);
  return result;
}

/* Installed SDK linkers are private: do not require a global LLVM installation. */
static bool configure_sdk_linkers(void) {
  char executable[4096], directory[4096];
  ssize_t n = dyn_host_executable(executable, sizeof(executable) - 1);
  if (n < 0 || n == (ssize_t)sizeof(executable) - 1) return true;
  executable[n] = 0;
  char *slash = strrchr(executable, '/');
  if (!slash) return true;
  *slash = 0;
  if (snprintf(directory, sizeof(directory), "%s/../lib/dyn/tools", executable) >= (int)sizeof(directory) || access(directory, X_OK)) return true;
  const char *previous = getenv("PATH");
  size_t size = strlen(directory) + strlen(executable) + (previous ? strlen(previous) : 0) + 3;
  char *path = malloc(size);
  if (!path) return false;
#ifdef _WIN32
  /* DLLs live beside dyn.exe; private linker processes must find them too. */
  snprintf(path, size, "%s;%s;%s", directory, executable, previous ? previous : "");
#else
  snprintf(path, size, "%s%s%s", directory, previous ? (DYN_PATH_SEPARATOR == ';' ? ";" : ":") : "", previous ? previous : "");
#endif
  int result = setenv("PATH", path, 1);
  free(path);
  return result == 0;
}

/* A batch command allocates its working set, uses it and exits. glibc maps
   blocks over 128 KiB separately at first, so growing arrays are mapped,
   faulted and unmapped again and again: 5 to 7% of a large check or build.
   Blocks up to 4 MiB stay in the heap. Larger thresholds, or keeping freed
   memory, saved no more time and raised peak memory by up to half on
   mid-sized projects (tests/compile-budget.py). The editor server stays on
   the defaults because it runs for hours. */
static void batch_allocator(void) {
#if defined(__GLIBC__)
  mallopt(M_MMAP_THRESHOLD, 4 << 20);
#endif
}
static void watch_hash_bytes(uint64_t *h, const void *data, size_t len) {
  const unsigned char *p = (const unsigned char *)data;
  for (size_t i = 0; i < len; ++i) {
    *h ^= (uint64_t)p[i];
    *h *= UINT64_C(1099511628211);
  }
}

static bool watch_interesting_file(const char *name) {
  size_t len = strlen(name);
  return (len > 4 && !strcmp(name + len - 4, ".dyn")) ||
         (len > 4 && !strcmp(name + len - 4, ".dcf"));
}

static void watch_scan(const char *path, uint64_t *hash, unsigned depth) {
  if (depth > 16) return;
  struct stat st;
  if (stat(path, &st) != 0) return;
  if (!S_ISDIR(st.st_mode)) {
#if defined(__APPLE__)
    uint64_t sec = (uint64_t)st.st_mtimespec.tv_sec;
    uint64_t nsec = (uint64_t)st.st_mtimespec.tv_nsec;
#else
    uint64_t sec = (uint64_t)st.st_mtim.tv_sec;
    uint64_t nsec = (uint64_t)st.st_mtim.tv_nsec;
#endif
    uint64_t sz = (uint64_t)st.st_size;
    watch_hash_bytes(hash, path, strlen(path));
    watch_hash_bytes(hash, &sec, sizeof(sec));
    watch_hash_bytes(hash, &nsec, sizeof(nsec));
    watch_hash_bytes(hash, &sz, sizeof(sz));
    return;
  }
  DIR *dir = opendir(path);
  if (!dir) return;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    const char *name = entry->d_name;
    if (name[0] == '.' || !strcmp(name, "deps") || !strcmp(name, "build")) continue;
    char child[4096];
    if (snprintf(child, sizeof(child), "%s/%s", path, name) >= (int)sizeof(child)) continue;
    struct stat cst;
    if (stat(child, &cst) != 0) continue;
    if (S_ISDIR(cst.st_mode)) watch_scan(child, hash, depth + 1);
    else if (watch_interesting_file(name)) watch_scan(child, hash, depth + 1);
  }
  closedir(dir);
}

static uint64_t watch_fingerprint(const char *target) {
  uint64_t h = UINT64_C(14695981039346656037);
  watch_scan(target && *target ? target : ".", &h, 0);
  return h;
}

static void watch_sleep_ms(unsigned ms) {
#ifdef _WIN32
  Sleep(ms);
#else
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
#endif
}

static int watch_command(const DynOptions *o, const char *compiler, int argc, char **argv) {
  char **child_argv = malloc(((size_t)argc + 1) * sizeof(*child_argv));
  if (!child_argv) return 2;
  bool async_run = is_command(o, "run");
  bool stop_stripping = false;
  size_t n = 0;
  child_argv[n++] = (char *)compiler;
  for (int i = 1; i < argc; ++i) {
    if (async_run && !stop_stripping &&
        ((o->run_arguments && &argv[i] >= o->run_arguments) ||
         (o->input && argv[i] == o->input) ||
         !strcmp(argv[i], "--")))
      stop_stripping = true;
    if (!stop_stripping && !strcmp(argv[i], "--watch")) continue;
    child_argv[n++] = argv[i];
  }
  child_argv[n] = NULL;
  const char *target = o->input ? o->input : ".";
  char watch_buf[4096];
  const char *watch_path = target;
  if (strip_recursive_pattern(target, watch_buf, sizeof(watch_buf))) {
    watch_path = watch_buf;
  } else if ((is_command(o, "test") || is_command(o, "bench") || is_command(o, "fuzz")) &&
             str_ends_with(target, "_test.dyn")) {
    const char *slash = strrchr(target, '/');
#ifdef _WIN32
    const char *back = strrchr(target, '\\');
    if (back && (!slash || back > slash)) slash = back;
#endif
    const char *base = slash ? slash + 1 : target;
    if (slash) snprintf(watch_buf, sizeof(watch_buf), "%.*s", (int)(slash - target), target);
    else snprintf(watch_buf, sizeof(watch_buf), ".");
    if (!watch_buf[0]) snprintf(watch_buf, sizeof(watch_buf), "/");
    if (dir_has_sibling_dyn(watch_buf, base)) watch_path = watch_buf;
  }
#ifndef _WIN32
  pid_t running = -1;
#endif
  uint64_t last = watch_fingerprint(watch_path);
  for (;;) {
    if (!o->quiet) {
      fprintf(stderr, "[watch] running %s on %s...\n", o->command, target);
      fflush(stderr);
    }
#ifndef _WIN32
    if (async_run) {
      if (running > 0) {
        kill(-running, SIGTERM);
        int status = 0;
        for (int tries = 0; tries < 10; ++tries) {
          if (waitpid(running, &status, WNOHANG) != 0) { running = -1; break; }
          watch_sleep_ms(50);
        }
        if (running > 0) {
          kill(-running, SIGKILL);
          waitpid(running, &status, 0);
          running = -1;
        }
      }
      pid_t pid = fork();
      if (pid == 0) {
        setpgid(0, 0);
        execv(compiler, child_argv);
        _exit(127);
      }
      if (pid > 0) setpgid(pid, pid);
      running = pid;
    } else
#endif
    {
      (void)async_run;
      fflush(stdout);
      fflush(stderr);
      (void)dyn_host_spawn(child_argv);
      fflush(stdout);
      fflush(stderr);
    }
    if (!o->quiet) {
      fprintf(stderr, "[watch] watching %s (Ctrl-C to stop)\n", watch_path);
      fflush(stderr);
    }
    for (;;) {
      watch_sleep_ms(150);
#ifndef _WIN32
      if (running > 0) {
        int status = 0;
        if (waitpid(running, &status, WNOHANG) != 0) running = -1;
      }
#endif
      uint64_t now = watch_fingerprint(watch_path);
      if (now != last) {
        last = now;
        break;
      }
    }
  }
  free(child_argv);
  return 0;
}

int main(int argc, char **argv) {
#ifdef _WIN32
  _setmode(STDIN_FILENO, _O_BINARY);
  _setmode(STDOUT_FILENO, _O_BINARY);
#endif
  if (!configure_sdk_linkers()) {
    perror("error: configure SDK linkers");
    return 2;
  }
  if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
    dyn_cli_help(NULL);
    return 0;
  }
  if (argc == 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
    puts("dyn " DYN_VERSION);
    return 0;
  }
  /* dyn get [DIR] [-u [NAME]] [--offline] [--check]: package.c. */
  if (argc >= 2 && !strcmp(argv[1], "get")) return dyn_get_command(argc, argv);
  /* dyn add <git-url|archive> [name] [--as|--name N] [--rev R] [--dir D] [--no-get]: package.c. */
  if (argc >= 2 && !strcmp(argv[1], "add")) return dyn_add_command(argc, argv);
  /* dyn remove|rm <name>: package.c. */
  if (argc >= 2 && (!strcmp(argv[1], "remove") || !strcmp(argv[1], "rm"))) return dyn_remove_command(argc, argv);
  /* dyn init|new [--lib | --web] [DIR]: package.c. */
  if (argc >= 2 && (!strcmp(argv[1], "init") || !strcmp(argv[1], "new"))) return dyn_init_command(argc, argv);
  /* dyn doctor [--json]: cli.c. */
  if (argc >= 2 && !strcmp(argv[1], "doctor")) return dyn_doctor_command(argc, argv);
  /* dyn completions <bash|zsh|fish>: cli.c. */
  if (argc >= 2 && !strcmp(argv[1], "completions")) return dyn_completions_command(argc, argv);
  /* dyn bind [options] <header.h>: bind.c. */
  if (argc >= 2 && !strcmp(argv[1], "bind")) return dyn_bind_command(argc, argv);
  /* dyn sandbox [options] <file.dyn>: sandbox.c. */
  if (argc >= 2 && !strcmp(argv[1], "sandbox")) return dyn_sandbox_command(argc, argv);
  /* dyn merge-driver <base> <ours> <theirs> [-o <out>]: merge_driver.c. */
  if (argc >= 2 && !strcmp(argv[1], "merge-driver")) return dyn_merge_driver_command(argc, argv);
  /* dyn rename <old> <new> [dir|file]: rename.c. */
  if (argc >= 2 && !strcmp(argv[1], "rename")) return dyn_rename_command(argc, argv);
  DynOptions o;
  int cli = dyn_cli_parse(argc, argv, &o);
  if (cli) {
    if (argc < 2) dyn_cli_usage_short();
    return cli;
  }
  if (!is_command(&o, "lsp")) batch_allocator();
  /* CLI link inputs borrow argv; discovered libraries are owned suffix entries. Keep cleanup outside execution so every early return follows this path. */
  size_t borrowed_links = o.link_input_count;
  const char *borrowed_profile_generate = o.optimization.profile_generate;
  o.explicit_link_input_count = o.link_input_count;
  /* argv[0] is commonly just "dyn" when launched through PATH. Hash the running executable, not a nonexistent file in the project directory. */
  char executable[4096];
  ssize_t executable_length = dyn_host_executable(executable, sizeof(executable) - 1);
  const char *compiler = argv[0];
  if (executable_length > 0 && executable_length < (ssize_t)sizeof(executable) - 1) {
    executable[executable_length] = 0;
    compiler = executable;
  }
  int result = o.watch ? watch_command(&o, compiler, argc, argv) :
               is_command(&o, "fix") ? fix_command(&o, compiler) :
               (o.targets || o.all_targets) ? check_targets(&o, compiler) : execute_command(&o, compiler);
  {
    free(o.optimization.cpu);
    free(o.optimization.features);
    if (o.optimization.profile_generate != borrowed_profile_generate)
      free((void *)o.optimization.profile_generate);
    dyn_link_elf_names_free(o.optimization.linked_symbols, o.optimization.linked_symbol_count);
    clear_harness_test_cache();
    free(harness_targets);
    harness_targets = NULL;
    harness_count = 0;
  }
  for (size_t i = borrowed_links; i < o.link_input_count; ++i) free((void *)o.link_inputs[i]);
  cleanup_asm_temp();
  return result;
}
