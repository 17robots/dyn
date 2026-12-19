#ifndef DYN_CACHE_DIR_H
#define DYN_CACHE_DIR_H

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif

static inline bool dyn_cache_dir_mkdirs(char *path) {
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

static inline bool dyn_cache_dir_secure_tmp(char *base, size_t capacity) {
#ifdef _WIN32
  int n = snprintf(base, capacity, "/tmp/dyn-cache-0");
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

static inline bool dyn_cache_dir_resolve(char *path, size_t capacity) {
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
    if (!dyn_cache_dir_secure_tmp(base, sizeof(base))) return false;
    n = snprintf(path, capacity, "%s/c-frontend-" DYN_FRONTEND_VERSION, base);
    if (n <= 0 || (size_t)n >= capacity) return false;
    return !mkdir(path, 0700) || errno == EEXIST;
  }
  return n > 0 && (size_t)n < capacity && dyn_cache_dir_mkdirs(path);
}

#endif
