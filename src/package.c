/* dyn get: a project's dependencies, pinned by content.

   dyn.dcf names each dependency and where it comes from: a git repository
   at a revision, or a tar archive. dyn get resolves each one once, writes
   dyn.lock with the exact commit and the SHA-256 of the files, keeps the
   files in the cache under that hash, and copies them to deps/NAME, where
   the project imports them (`use json "deps/dynjson"`). Later runs, and
   builds on other machines, take the same bytes from the lock; a fetched
   tree whose hash differs from the lock is an error. There are no version
   ranges: dyn get -u moves the pins forward, and transitive dyn.dcf
   dependencies are resolved automatically with root overrides taking
   precedence on conflicts.

   Fetching runs git, curl (for http and https archives only) and tar.
   Nothing else touches the network. */
#include "dyn.h"
#include "../vendor/dcf/dcf.h"
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef _WIN32
extern char *realpath(const char *, char *);
#endif

static const char manifest_schema[] =
    "// The schema of dyn.dcf, a project's dependencies. `dyn get --schema` prints it.\n"
    "/// Each member names a dependency; dyn get places its files in deps/NAME.\n"
    "dependencies?: map { {\n"
    "  /// A git repository: a URL or a path. Give git or archive, not both.\n"
    "  git?: string\n"
    "  /// With git: the commit, tag or branch to pin. Default: the repository's\n"
    "  /// HEAD.\n"
    "  rev?: string\n"
    "  /// A .tar, .tar.gz or .tgz archive: a path, or a file, http or https URL.\n"
    "  archive?: string\n"
    "  /// With archive: the archive's SHA-256 in hex, checked when it is fetched.\n"
    "  sha256?: string\n"
    "  /// The subdirectory of the repository or archive that is the package.\n"
    "  /// Default: all of it.\n"
    "  dir?: string\n"
    "  /// Optional capability allowlist: fs, net, process, env, ffi, raw, check,\n"
    "  /// or namespaced custom capabilities (\"ns:cap\") read by pluggable checkers.\n"
    "  /// Omit to leave unrestricted; [] enforces pure compute only.\n"
    "  allow?: [string]\n"
    "} }\n"
    "/// Optional project-wide pluggable checkers (module directories or SDK checker paths)\n"
    "/// that run automatically even on files without #meta(...) annotations.\n"
    "checkers?: [string]\n"
    "/// Optional per-module capability allowlists (e.g. \"services/billing\") read by checkers.\n"
    "modules?: map { {\n"
    "  allow?: [string]\n"
    "} }\n";

static const char lock_schema[] =
    "// The schema of dyn.lock, which dyn get writes.\n"
    "version: int min 1 max 1\n"
    "packages?: map { {\n"
    "  git?: string\n"
    "  rev?: string\n"
    "  archive?: string\n"
    "  sha256?: string\n"
    "  dir?: string\n"
    "  /// With git: the commit rev named when the lock was written.\n"
    "  commit?: string\n"
    "  /// sha256: and the hash of the package's files (see dyn get).\n"
    "  hash: string\n"
    "} }\n";

/* ---- SHA-256, streaming ------------------------------------------------ */

typedef struct {
  uint32_t state[8];
  uint64_t length;
  unsigned char block[64];
  size_t used;
} Sha256;

static uint32_t rotate_right(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(Sha256 *sha, const unsigned char *p) {
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t w[64], s[8];
  for (int i = 0; i < 16; ++i)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; ++i) {
    uint32_t s0 = rotate_right(w[i - 15], 7) ^ rotate_right(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotate_right(w[i - 2], 17) ^ rotate_right(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  memcpy(s, sha->state, sizeof(s));
  for (int i = 0; i < 64; ++i) {
    uint32_t t1 = s[7] + (rotate_right(s[4], 6) ^ rotate_right(s[4], 11) ^ rotate_right(s[4], 25)) +
                  ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
    uint32_t t2 = (rotate_right(s[0], 2) ^ rotate_right(s[0], 13) ^ rotate_right(s[0], 22)) +
                  ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
    memmove(s + 1, s, 7 * sizeof(uint32_t));
    s[4] += t1;
    s[0] = t1 + t2;
  }
  for (int i = 0; i < 8; ++i) sha->state[i] += s[i];
}

static void sha256_init(Sha256 *sha) {
  static const uint32_t start[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memset(sha, 0, sizeof(*sha));
  memcpy(sha->state, start, sizeof(start));
}

static void sha256_update(Sha256 *sha, const void *data, size_t size) {
  const unsigned char *p = data;
  sha->length += size;
  while (size) {
    size_t take = 64 - sha->used < size ? 64 - sha->used : size;
    memcpy(sha->block + sha->used, p, take);
    sha->used += take;
    p += take;
    size -= take;
    if (sha->used == 64) {
      sha256_block(sha, sha->block);
      sha->used = 0;
    }
  }
}

static void sha256_hex(Sha256 *sha, char out[65]) {
  uint64_t bits = sha->length * 8;
  unsigned char pad = 0x80, zero = 0;
  sha256_update(sha, &pad, 1);
  while (sha->used != 56) sha256_update(sha, &zero, 1);
  unsigned char length[8];
  for (int i = 0; i < 8; ++i) length[i] = (unsigned char)(bits >> (56 - 8 * i));
  sha256_update(sha, length, 8);
  for (int i = 0; i < 8; ++i) snprintf(out + 8 * i, 9, "%08x", sha->state[i]);
}

/* ---- Files ------------------------------------------------------------- */

static bool report(const char *format, ...) {
  va_list arguments;
  va_start(arguments, format);
  fputs("error: ", stderr);
  vfprintf(stderr, format, arguments);
  fputc('\n', stderr);
  va_end(arguments);
  return false;
}

static char *joined(const char *a, const char *b) {
  size_t n = strlen(a) + strlen(b) + 2;
  char *out = malloc(n);
  if (out) snprintf(out, n, "%s/%s", a, b);
  return out;
}

static bool is_directory(const char *path) {
  struct stat status;
  return !stat(path, &status) && S_ISDIR(status.st_mode);
}

static bool is_real_directory(const char *path) {
  struct stat status;
  return !lstat(path, &status) && S_ISDIR(status.st_mode);
}

static bool path_within(const char *base, const char *path) {
  size_t n = strlen(base);
  if (n == 1 && base[0] == '/') return path[0] == '/';
  return !strncmp(base, path, n) && (path[n] == 0 || path[n] == '/');
}

static bool make_path(const char *path) {
  char copy[4096];
  if (snprintf(copy, sizeof(copy), "%s", path) >= (int)sizeof(copy)) return false;
  for (char *p = copy + 1; *p; ++p)
    if (*p == '/') {
      *p = 0;
      if (mkdir(copy, 0777) && errno != EEXIST) return false;
      *p = '/';
    }
  return !mkdir(copy, 0777) || errno == EEXIST;
}

/* The entries of a directory, sorted by name, without . and .. */
static int compare_names(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}
static void free_names(char **names, size_t count) {
  for (size_t i = 0; i < count; ++i) free(names[i]);
  free(names);
}
static char **list_directory(const char *path, size_t *count) {
  *count = 0;
  DIR *directory = opendir(path);
  if (!directory) return NULL;
  size_t capacity = 16;
  char **names = malloc(capacity * sizeof(char *));
  if (!names) {
    closedir(directory);
    return NULL;
  }
  struct dirent *entry;
  bool oom = false;
  while ((entry = readdir(directory))) {
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
    if (*count == capacity) {
      size_t next_capacity = capacity * 2;
      char **more = next_capacity > capacity ? realloc(names, next_capacity * sizeof(char *)) : NULL;
      if (!more) { oom = true; break; }
      names = more;
      capacity = next_capacity;
    }
    char *copy = strdup(entry->d_name);
    if (!copy) { oom = true; break; }
    names[(*count)++] = copy;
  }
  closedir(directory);
  if (oom) {
    free_names(names, *count);
    *count = 0;
    return NULL;
  }
  if (*count > 1) qsort(names, *count, sizeof(char *), compare_names);
  return names;
}

static bool remove_tree_depth(const char *path, unsigned depth) {
  if (depth > 128) return false;
  struct stat status;
  if (lstat(path, &status)) return errno == ENOENT;
  if (!S_ISDIR(status.st_mode)) return !remove(path);
  size_t count = 0;
  char **names = list_directory(path, &count);
  bool ok = names != NULL;
  for (size_t i = 0; ok && i < count; ++i) {
    char *child = joined(path, names[i]);
    ok = child && remove_tree_depth(child, depth + 1);
    free(child);
  }
  free_names(names, count);
  return ok && !rmdir(path);
}

static bool remove_tree(const char *path) {
  return remove_tree_depth(path, 0);
}

/* The hash of a package's files: SHA-256 over every directory and regular
   file under root in byte order of their paths, each as "D path\0" or
   "F path\0size\0bytes". A .git directory at the root is left out; a
   symbolic link or any other kind of file is an error, so a package can
   only be plain files. With copy_to set, the files are copied there too. */
static bool walk(Sha256 *sha, const char *root, const char *relative, const char *copy_to, unsigned depth) {
  if (depth > 64) return report("%s: directories nest too deep", root);
  char *here = relative[0] ? joined(root, relative) : strdup(root);
  size_t count = 0;
  char **names = here ? list_directory(here, &count) : NULL;
  bool ok = names != NULL;
  if (!ok) report("cannot read directory %s", here ? here : root);
  for (size_t i = 0; ok && i < count; ++i) {
    if (!relative[0] && !strcmp(names[i], ".git")) continue;
    char *child_relative = relative[0] ? joined(relative, names[i]) : strdup(names[i]);
    char *child = child_relative ? joined(root, child_relative) : NULL;
    char *target = copy_to && child_relative ? joined(copy_to, child_relative) : NULL;
    struct stat status;
    if (!child || (copy_to && !target)) ok = report("out of memory");
    else if (lstat(child, &status)) ok = report("cannot read %s", child);
    else if (S_ISDIR(status.st_mode)) {
      sha256_update(sha, "D", 1);
      sha256_update(sha, child_relative, strlen(child_relative) + 1);
      if (target && mkdir(target, 0777) && errno != EEXIST) ok = report("cannot create %s", target);
      if (ok) ok = walk(sha, root, child_relative, copy_to, depth + 1);
    } else if (S_ISREG(status.st_mode)) {
      FILE *in = fopen(child, "rb");
      FILE *out = target ? fopen(target, "wb") : NULL;
      if (!in || (target && !out)) ok = report("cannot copy %s", child);
      char size[32];
      snprintf(size, sizeof(size), "%llu", (unsigned long long)status.st_size);
      sha256_update(sha, "F", 1);
      sha256_update(sha, child_relative, strlen(child_relative) + 1);
      sha256_update(sha, size, strlen(size) + 1);
      unsigned char buffer[65536];
      size_t got;
      while (ok && (got = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        sha256_update(sha, buffer, got);
        if (out && fwrite(buffer, 1, got, out) != got) ok = report("cannot write %s", target);
      }
      if (in && ferror(in)) ok = report("cannot read %s", child);
      if (in) fclose(in);
      if (out && fclose(out)) ok = report("cannot write %s", target);
#ifndef _WIN32
      if (ok && target && (status.st_mode & 0111)) {
        struct stat dst_st;
        mode_t mode = stat(target, &dst_st) == 0 ? (dst_st.st_mode & 0777) : 0644;
        if (status.st_mode & S_IXUSR) mode |= S_IXUSR;
        if ((status.st_mode & S_IXGRP) && (mode & S_IRGRP)) mode |= S_IXGRP;
        if ((status.st_mode & S_IXOTH) && (mode & S_IROTH)) mode |= S_IXOTH;
        if (chmod(target, mode) != 0) ok = report("cannot set permissions on %s", target);
      }
#endif
    } else {
      ok = report("%s is not a plain file or directory; packages hold only those", child);
    }
    free(child_relative);
    free(child);
    free(target);
  }
  free_names(names, count);
  free(here);
  return ok;
}

static bool tree_hash(const char *root, const char *copy_to, char out[72]) {
  Sha256 sha;
  sha256_init(&sha);
  if (copy_to && !make_path(copy_to)) return report("cannot create %s", copy_to);
  if (!walk(&sha, root, "", copy_to, 0)) return false;
  char hex[65];
  sha256_hex(&sha, hex);
  snprintf(out, 72, "sha256:%s", hex);
  return true;
}

static bool file_sha256(const char *path, char out[65]) {
  FILE *in = fopen(path, "rb");
  if (!in) return false;
  Sha256 sha;
  sha256_init(&sha);
  unsigned char buffer[65536];
  size_t got;
  while ((got = fread(buffer, 1, sizeof(buffer), in)) > 0) sha256_update(&sha, buffer, got);
  bool ok = !ferror(in);
  fclose(in);
  if (ok) sha256_hex(&sha, out);
  return ok;
}

static char *read_text(const char *path, size_t *length) {
  FILE *in = fopen(path, "rb");
  if (!in) return NULL;
  size_t capacity = 4096, used = 0;
  char *text = malloc(capacity);
  size_t got;
  while (text && (got = fread(text + used, 1, capacity - used, in)) > 0) {
    used += got;
    if (used == capacity) {
      char *more = realloc(text, capacity *= 2);
      if (!more) { free(text); text = NULL; }
      else text = more;
    }
  }
  fclose(in);
  if (text) {
    text[used] = 0;
    *length = used;
  }
  return text;
}

/* ---- Running git, curl and tar ------------------------------------------ */

#ifdef _WIN32
#define NULL_DEVICE "NUL"
#else
#define NULL_DEVICE "/dev/null"
#endif

/* Runs a program with descriptor (1 or 2) sent to path for the call. */
static int run_redirected(const char *const *arguments, int descriptor, const char *path) {
  fflush(descriptor == 1 ? stdout : stderr);
  int saved = dup(descriptor);
  FILE *target = fopen(path, "w");
  if (target) dup2(fileno(target), descriptor);
  int status = target ? dyn_host_spawn((char *const *)arguments) : 127;
  if (saved >= 0) {
    dup2(saved, descriptor);
    close(saved);
  }
  if (target) fclose(target);
  return status;
}

/* git and tar talk on stderr while they work; with quiet set, their errors
   come back through the exit status and our own message instead. */
static bool run(const char *const *arguments, bool quiet) {
  if (quiet) return run_redirected(arguments, 2, NULL_DEVICE) == 0;
  return dyn_host_spawn((char *const *)arguments) == 0;
}

/* A fresh directory under the cache for one fetch. */
static char *scratch_directory(const char *cache, const char *name) {
  char tmp_root[4096];
  int rn = snprintf(tmp_root, sizeof(tmp_root), "%s/tmp", cache);
  if (rn <= 0 || (size_t)rn >= sizeof(tmp_root) || !make_path(tmp_root)) return NULL;
  char path[4300];
#ifdef _WIN32
  for (unsigned attempt = 0; attempt < 1000; ++attempt) {
    int n = snprintf(path, sizeof(path), "%s/%s-%ld-%u", tmp_root, name, (long)getpid(), attempt);
    if (n <= 0 || (size_t)n >= sizeof(path)) return NULL;
    if (!mkdir(path, 0700)) return strdup(path);
  }
  return NULL;
#else
  int n = snprintf(path, sizeof(path), "%s/%s-XXXXXX", tmp_root, name);
  if (n <= 0 || (size_t)n >= sizeof(path)) return NULL;
  if (!mkdtemp(path)) return NULL;
  chmod(path, 0700);
  return strdup(path);
#endif
}

/* A local path for a file: URL or path; NULL for http and https. */
static const char *local_path(const char *source) {
  if (!strncmp(source, "file://", 7)) return source + 7;
  if (!strncmp(source, "http://", 7) || !strncmp(source, "https://", 8)) return NULL;
  return source;
}

static bool valid_hex(const char *s, size_t min_len, size_t max_len) {
  if (!s) return false;
  size_t n = strlen(s);
  if (n < min_len || n > max_len) return false;
  for (size_t i = 0; i < n; ++i) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

static bool valid_hash(const char *hash) {
  return hash && !strncmp(hash, "sha256:", 7) && valid_hex(hash + 7, 64, 64);
}

static bool valid_commit(const char *commit) {
  return valid_hex(commit, 40, 64);
}

static bool valid_rev(const char *rev) {
  if (!rev || !*rev || rev[0] == '-') return false;
  for (const char *p = rev; *p; ++p)
    if ((unsigned char)*p <= 0x20 || (unsigned char)*p == 0x7f) return false;
  return true;
}

/* Whether a git source URL is remote (safe for transitive dependencies). */
static bool remote_git_source(const char *git) {
  if (!git || !*git) return false;
  if (!strncmp(git, "https://", 8) || !strncmp(git, "http://", 7) ||
      !strncmp(git, "ssh://", 6) || !strncmp(git, "git://", 6))
    return true;
  if (strstr(git, "://") || !strncmp(git, "file:", 5) || !strncmp(git, "ext:", 4))
    return false;
  /* SCP-style remote syntax: user@host:path (never local path or leading -/./). */
  if (git[0] == '/' || git[0] == '.' || git[0] == '-') return false;
  const char *colon = strchr(git, ':');
  const char *slash = strchr(git, '/');
  return colon && colon > git && colon[1] && colon[1] != ':' && (!slash || colon < slash);
}

/* Reads .git/HEAD of a detached checkout: the commit. */
static bool head_commit(const char *checkout, char out[80]) {
  char *head = joined(checkout, ".git/HEAD");
  size_t length = 0;
  char *text = head ? read_text(head, &length) : NULL;
  free(head);
  if (!text) return false;
  while (length && (text[length - 1] == '\n' || text[length - 1] == '\r')) text[--length] = 0;
  bool ok = valid_commit(text);
  if (ok) memcpy(out, text, length + 1);
  free(text);
  return ok;
}

static bool normalize_sha256(const char *raw, char out[65]) {
  if (!raw) return false;
  if (strlen(raw) > 7 &&
      (raw[0] == 's' || raw[0] == 'S') && (raw[1] == 'h' || raw[1] == 'H') &&
      (raw[2] == 'a' || raw[2] == 'A') && raw[3] == '2' && raw[4] == '5' &&
      raw[5] == '6' && raw[6] == ':')
    raw += 7;
  if (strlen(raw) != 64) return false;
  for (size_t i = 0; i < 64; ++i) {
    char c = raw[i];
    if (c >= '0' && c <= '9') out[i] = c;
    else if (c >= 'a' && c <= 'f') out[i] = c;
    else if (c >= 'A' && c <= 'F') out[i] = (char)(c - 'A' + 'a');
    else return false;
  }
  out[64] = 0;
  return true;
}

static bool copy_file_to(const char *from, const char *to) {
  FILE *in = fopen(from, "rb");
  if (!in) return false;
  FILE *out = fopen(to, "wb");
  if (!out) {
    fclose(in);
    return false;
  }
  unsigned char buffer[65536];
  size_t got;
  bool ok = true;
  while (ok && (got = fread(buffer, 1, sizeof(buffer), in)) > 0) {
    if (fwrite(buffer, 1, got, out) != got) ok = false;
  }
  if (ferror(in)) ok = false;
  fclose(in);
  if (fclose(out) != 0) ok = false;
  if (!ok) remove(to);
  return ok;
}

/* Clones git into work/checkout at rev; the checkout, and the commit in
   commit. */
static char *fetch_git(const char *work, const char *name, const char *git, const char *rev, char commit[80]) {
  const char *wanted = rev && *rev ? rev : "HEAD";
  if (!valid_rev(wanted)) {
    report("%s: invalid git revision '%s'", name, wanted);
    return NULL;
  }
  char *checkout = joined(work, "checkout");
  if (!checkout) return NULL;
  const char *clone[] = {"git", "-c", "protocol.ext.allow=never", "-c", "core.fsmonitor=false",
                         "clone", "--quiet", "--no-checkout", "--", git, checkout, NULL};
  if (!run(clone, false)) {
    report("%s: git clone %s failed", name, git);
    free(checkout);
    return NULL;
  }
  const char *detach[] = {"git", "-C", checkout, "-c", "protocol.ext.allow=never",
                          "-c", "core.fsmonitor=false", "-c", "advice.detachedHead=false",
                          "checkout", "--quiet", "--detach", wanted, "--", NULL};
  bool ok = run(detach, true);
  char remote[512];
  if (!ok && rev && *rev) {
    /* A branch other than the default one is only a remote branch. */
    if (snprintf(remote, sizeof(remote), "origin/%s", rev) < (int)sizeof(remote)) {
      const char *detach_remote[] = {"git", "-C", checkout, "-c", "protocol.ext.allow=never",
                                     "-c", "core.fsmonitor=false", "-c", "advice.detachedHead=false",
                                     "checkout", "--quiet", "--detach", remote, "--", NULL};
      ok = run(detach_remote, true);
    }
  }
  if (!ok || !head_commit(checkout, commit)) {
    report("%s: %s has no revision %s", name, git, wanted);
    free(checkout);
    return NULL;
  }
  return checkout;
}

static bool safe_member(const char *member) {
  if (!member || !*member || member[0] == '/' || strstr(member, "\\") || strchr(member, ':'))
    return false;
  for (const char *c = member; *c; ++c)
    if ((unsigned char)*c < 0x20 || (unsigned char)*c == 0x7f) return false;
  for (const char *at = member; *at;) {
    const char *end = strchr(at, '/');
    size_t length = end ? (size_t)(end - at) : strlen(at);
    if (length == 2 && at[0] == '.' && at[1] == '.') return false;
    at += length + (end ? 1 : 0);
  }
  return true;
}

static bool safe_tar_path(const char *path) {
  if (!path || !*path || path[0] == '-') return false;
#ifdef _WIN32
  const char *colon = strchr(path, ':');
  if (colon && !(colon == path + 1 &&
                 ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
                 !strchr(colon + 1, ':')))
    return false;
#else
  if (strchr(path, ':')) return false;
#endif
  return true;
}

/* Downloads (http, https) or reads the archive, checks its SHA-256 when
   one is given, lists it to refuse members outside the package or non-plain
   entries (symlinks, hardlinks, special files), and unpacks it into a scratch
   directory. */
static char *fetch_archive(const char *work, const char *name, const char *archive, const char *expected) {
  char *file = joined(work, "archive");
  char *tree = joined(work, "tree");
  char *listing = joined(work, "listing");
  char *verbose_listing = joined(work, "vlisting");
  bool ok = file && tree && listing && verbose_listing && make_path(tree);
  const char *path = local_path(archive);
  if (ok && !path) {
    const char *curl[] = {"curl", "--fail", "--silent", "--show-error", "--location",
                          "--proto", "=http,https", "--proto-redir", "=http,https",
                          "--output", file, "--", archive, NULL};
    ok = run(curl, false);
    if (!ok) report("%s: cannot download %s", name, archive);
    path = file;
  } else if (ok) {
    /* Snapshot local archives into the private scratch file before hashing,
       inspecting and extracting so concurrent modifications cannot race. */
    if (!copy_file_to(path, file))
      ok = report("%s: cannot read archive %s", name, archive);
    path = file;
  }
  if (ok && !safe_tar_path(path))
    ok = report("%s: unsafe archive path %s", name, archive);
  char digest[65];
  if (ok && !file_sha256(path, digest)) ok = report("%s: cannot read archive %s", name, archive);
  if (ok && expected && *expected) {
    char expected_norm[65];
    if (!normalize_sha256(expected, expected_norm) || strcmp(expected_norm, digest))
      ok = report("%s: %s has SHA-256 %s, not the %s that dyn.dcf names", name, archive, digest, expected);
  }
  if (ok) {
    /* tar -t lists member names one per line; tar -tv lists entry types so
       symlinks, hardlinks and special entries are rejected before extraction. */
    const char *list[] = {"tar", "-tf", path, NULL};
    const char *vlist[] = {"tar", "-tvf", path, NULL};
    ok = run_redirected(list, 1, listing) == 0 && run_redirected(vlist, 1, verbose_listing) == 0;
    size_t length = 0, vlength = 0;
    char *names = ok ? read_text(listing, &length) : NULL;
    char *vnames = ok ? read_text(verbose_listing, &vlength) : NULL;
    if (!names || !vnames) ok = report("%s: %s is not a tar archive", name, archive);
    size_t tf_count = 0, tvf_count = 0;
    for (char *line = names; ok && line && *line;) {
      char *end = strchr(line, '\n');
      if (end) *end = 0;
      size_t line_len = strlen(line);
      if (line_len && line[line_len - 1] == '\r') line[--line_len] = 0;
      if (*line) {
        ++tf_count;
        if (!safe_member(line))
          ok = report("%s: archive member %s points outside the package", name, line);
      }
      line = end ? end + 1 : NULL;
    }
    for (char *line = vnames; ok && line && *line;) {
      char *end = strchr(line, '\n');
      if (end) *end = 0;
      if (*line) {
        ++tvf_count;
        if (line[0] != '-' && line[0] != 'd')
          ok = report("%s: archive contains non-plain entry (symlinks, hardlinks, and special files are not allowed)",
                      name);
      }
      line = end ? end + 1 : NULL;
    }
    if (ok && tf_count != tvf_count)
      ok = report("%s: archive listing mismatch for %s", name, archive);
    free(names);
    free(vnames);
  }
  if (ok) {
    const char *extract[] = {"tar", "-xf", path, "--no-same-owner", "--no-same-permissions", "-C", tree, NULL};
    ok = run(extract, true);
    if (!ok) report("%s: cannot unpack %s", name, archive);
  }
  if (ok) {
    /* One top-level directory, as in name-1.0/, is the package. */
    size_t count = 0;
    char **entries = list_directory(tree, &count);
    char *inner = entries && count == 1 ? joined(tree, entries[0]) : NULL;
    if (inner && is_real_directory(inner)) {
      free(tree);
      tree = inner;
      inner = NULL;
    }
    free(inner);
    free_names(entries, count);
  }
  free(file);
  free(listing);
  free(verbose_listing);
  if (!ok) {
    free(tree);
    tree = NULL;
  }
  return tree;
}

/* ---- Manifest and lock --------------------------------------------------- */

typedef struct {
  char *name, *git, *rev, *archive, *sha256, *dir;
  char *commit, *hash; /* from the lock */
  char *requested_by;  /* parent package name for transitive dependencies, or NULL for root */
  bool locked, update, transitive, from_remote;
} Package;

typedef struct {
  Package *items;
  size_t count;
} Packages;

static char *field(const dcf_value *table, const char *key) {
  const dcf_value *value = dcf_get(table, key);
  return value && value->kind == DCF_STRING ? strdup(dcf_string(value, NULL)) : NULL;
}

static bool text_same(const char *a, const char *b) {
  return (!a || !*a) ? (!b || !*b) : (b && !strcmp(a, b));
}

static bool valid_name(const char *name) {
  if (!*name) return false;
  for (const char *p = name; *p; ++p)
    if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) return false;
  return true;
}

static void free_package(Package *p) {
  free(p->name); free(p->git); free(p->rev); free(p->archive); free(p->sha256); free(p->dir);
  free(p->commit); free(p->hash); free(p->requested_by);
}

static void free_packages(Packages *packages) {
  for (size_t i = 0; i < packages->count; ++i)
    free_package(&packages->items[i]);
  free(packages->items);
  packages->items = NULL;
  packages->count = 0;
}

static bool parse_cap_name(const char *s, size_t len, uint32_t *bit) {
  if (len == 2 && !memcmp(s, "fs", 2)) { *bit = DYN_CAP_FS; return true; }
  if (len == 3 && !memcmp(s, "net", 3)) { *bit = DYN_CAP_NET; return true; }
  if (len == 7 && !memcmp(s, "process", 7)) { *bit = DYN_CAP_PROCESS; return true; }
  if (len == 3 && !memcmp(s, "env", 3)) { *bit = DYN_CAP_ENV; return true; }
  if (len == 3 && !memcmp(s, "ffi", 3)) { *bit = DYN_CAP_FFI; return true; }
  if (len == 3 && !memcmp(s, "raw", 3)) { *bit = DYN_CAP_RAW; return true; }
  if (len == 5 && !memcmp(s, "check", 5)) { *bit = DYN_CAP_CHECK; return true; }
  return false;
}

static bool is_custom_cap_name(const char *s, size_t len) {
  const char *colon = memchr(s, ':', len);
  if (!colon) return false;
  size_t left = (size_t)(colon - s);
  size_t right = len - left - 1;
  if (left == 0 || right == 0) return false;
  for (size_t i = 0; i < len; ++i) {
    char c = s[i];
    if (c == ':' && i == left) continue;
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
      return false;
  }
  return true;
}

static bool parse_allow_list(const char *path, const char *dep_name, const dcf_value *member,
                             bool *has_allow, uint32_t *allow_mask,
                             char ***custom_out, size_t *custom_count_out) {
  *has_allow = false;
  *allow_mask = 0;
  if (custom_out) *custom_out = NULL;
  if (custom_count_out) *custom_count_out = 0;
  const dcf_value *al = dcf_get(member, "allow");
  if (!al) return true;
  *has_allow = true;
  size_t custom_cap = 0;
  for (const dcf_value *item = al->first; item; item = item->next) {
    size_t slen = 0;
    const char *stext = item->kind == DCF_STRING ? dcf_string(item, &slen) : NULL;
    uint32_t bit = 0;
    if (stext && parse_cap_name(stext, slen, &bit)) {
      *allow_mask |= bit;
      continue;
    }
    if (stext && is_custom_cap_name(stext, slen)) {
      if (custom_out && custom_count_out) {
        if (*custom_count_out == custom_cap) {
          size_t nc = custom_cap ? custom_cap * 2 : 4;
          char **grown = realloc(*custom_out, nc * sizeof(char *));
          if (!grown) return report("out of memory");
          *custom_out = grown;
          custom_cap = nc;
        }
        char *copy = strndup(stext, slen);
        if (!copy) return report("out of memory");
        (*custom_out)[(*custom_count_out)++] = copy;
      }
      continue;
    }
    return report("%s:%u: %s: unknown capability '%.*s' in allow (expected fs, net, process, env, ffi, raw, check, or a namespaced \"ns:cap\")",
                  path, item->line, dep_name, (int)slen, stext ? stext : "");
  }
  return true;
}

static bool file_looks_binary_blob(const char *path, const char *name) {
  size_t nlen = strlen(name);
  static const char *const exts[] = {".o", ".a", ".so", ".dll", ".dylib", ".exe", ".lib", ".obj"};
  for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
    size_t el = strlen(exts[i]);
    if (nlen > el && !strcmp(name + nlen - el, exts[i])) return true;
  }
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  unsigned char hdr[4] = {0};
  size_t got = fread(hdr, 1, 4, f);
  fclose(f);
  if (got >= 4) {
    if (hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F') return true;
    if ((hdr[0] == 0xcf && hdr[1] == 0xfa && hdr[2] == 0xed && hdr[3] == 0xfe) ||
        (hdr[0] == 0xfe && hdr[1] == 0xed && hdr[2] == 0xfa && hdr[3] == 0xcf) ||
        (hdr[0] == 0xca && hdr[1] == 0xfe && hdr[2] == 0xba && hdr[3] == 0xbe)) return true;
  }
  if (got >= 2 && hdr[0] == 'M' && hdr[1] == 'Z') return true;
  return false;
}

static bool scan_binary_blob_depth(const char *root, const char *rel, char *found, size_t cap, unsigned depth) {
  if (depth > 32) return false;
  char *here = rel[0] ? joined(root, rel) : strdup(root);
  if (!here) return false;
  size_t count = 0;
  char **names = list_directory(here, &count);
  bool hit = false;
  for (size_t i = 0; !hit && names && i < count; ++i) {
    if (!rel[0] && !strcmp(names[i], ".git")) continue;
    char *child_rel = rel[0] ? joined(rel, names[i]) : strdup(names[i]);
    char *child = child_rel ? joined(root, child_rel) : NULL;
    struct stat st;
    if (child && lstat(child, &st) == 0) {
      if (S_ISDIR(st.st_mode))
        hit = scan_binary_blob_depth(root, child_rel, found, cap, depth + 1);
      else if (S_ISREG(st.st_mode) && file_looks_binary_blob(child, names[i])) {
        if (found && cap) snprintf(found, cap, "%s", child_rel);
        hit = true;
      }
    }
    free(child_rel);
    free(child);
  }
  free_names(names, count);
  free(here);
  return hit;
}

bool dyn_package_find_binary_blob(const char *dir, char *found_rel, size_t cap) {
  if (!dir || !*dir) return false;
  if (found_rel && cap) found_rel[0] = 0;
  return scan_binary_blob_depth(dir, "", found_rel, cap, 0);
}

void dyn_package_free_allows(DynDepAllow *items, size_t count) {
  if (!items) return;
  for (size_t i = 0; i < count; ++i) {
    free(items[i].name);
    for (size_t j = 0; j < items[i].custom_allow_count; ++j)
      free(items[i].custom_allows[j]);
    free(items[i].custom_allows);
  }
  free(items);
}

void dyn_package_free_policy(DynManifestPolicy *policy) {
  if (!policy) return;
  dyn_package_free_allows(policy->deps, policy->dep_count);
  dyn_package_free_allows(policy->modules, policy->module_count);
  for (size_t i = 0; i < policy->checker_count; ++i)
    free(policy->checkers[i]);
  free(policy->checkers);
  memset(policy, 0, sizeof(*policy));
}

static bool read_allow_table(const char *manifest, const dcf_value *members,
                             DynDepAllow **out, size_t *out_count) {
  *out = NULL;
  *out_count = 0;
  size_t count = members ? dcf_length(members) : 0;
  if (!count) return true;
  *out = calloc(count, sizeof(DynDepAllow));
  if (!*out) return report("out of memory");
  for (const dcf_value *m = members->first; m; m = m->next) {
    DynDepAllow *a = &(*out)[(*out_count)++];
    a->name = strndup(m->key, m->key_length);
    if (!a->name) return report("out of memory");
    if (!parse_allow_list(manifest, a->name, m, &a->has_allow, &a->allow_mask,
                          &a->custom_allows, &a->custom_allow_count))
      return false;
  }
  return true;
}

bool dyn_package_read_policy(const char *project_dir, DynManifestPolicy *out) {
  memset(out, 0, sizeof(*out));
  if (!project_dir || !*project_dir) return true;
  char *manifest = joined(project_dir, "dyn.dcf");
  if (!manifest) return false;
  size_t length = 0;
  char *text = read_text(manifest, &length);
  if (!text) { free(manifest); return true; }
  dcf_problem problem;
  dcf_schema *schema = NULL;
  dcf_document *doc = NULL;
  bool ok = true;
  if (dcf_schema_parse(manifest_schema, strlen(manifest_schema), &schema, &problem) != DCF_OK)
    ok = report("<schema>:%u:%u: %s", problem.line, problem.column, problem.message);
  else if (dcf_parse(text, length, &doc, &problem) != DCF_OK)
    ok = report("%s:%u:%u: %s", manifest, problem.line, problem.column, problem.message);
  else if (dcf_resolve(doc, schema, &problem) != DCF_OK)
    ok = report("%s:%u:%u: %s%s%s", manifest, problem.line, problem.column, problem.path,
                problem.path[0] ? ": " : "", problem.message);
  if (ok) {
    const dcf_value *root = dcf_root(doc);
    ok = read_allow_table(manifest, dcf_get(root, "dependencies"), &out->deps, &out->dep_count);
    if (ok)
      ok = read_allow_table(manifest, dcf_get(root, "modules"), &out->modules, &out->module_count);
    const dcf_value *chks = ok ? dcf_get(root, "checkers") : NULL;
    size_t ccnt = chks ? dcf_length(chks) : 0;
    if (ok && ccnt) {
      out->checkers = calloc(ccnt, sizeof(char *));
      if (!out->checkers) ok = report("out of memory");
      for (const dcf_value *it = chks->first; it && ok; it = it->next) {
        size_t slen = 0;
        const char *stext = it->kind == DCF_STRING ? dcf_string(it, &slen) : NULL;
        if (!stext || !slen) continue;
        out->checkers[out->checker_count] = strndup(stext, slen);
        if (!out->checkers[out->checker_count]) { ok = report("out of memory"); break; }
        out->checker_count++;
      }
    }
  }
  dcf_free(doc);
  dcf_schema_free(schema);
  free(text);
  free(manifest);
  if (!ok) dyn_package_free_policy(out);
  return ok;
}

bool dyn_package_read_allows(const char *project_dir, DynDepAllow **out, size_t *out_count) {
  *out = NULL;
  *out_count = 0;
  DynManifestPolicy pol;
  if (!dyn_package_read_policy(project_dir, &pol)) return false;
  *out = pol.deps;
  *out_count = pol.dep_count;
  pol.deps = NULL;
  pol.dep_count = 0;
  dyn_package_free_policy(&pol);
  return true;
}

/* Reads a DCF file against a schema into packages: the members of the
   table named section. A missing file is an empty list when optional. */
static bool read_packages(const char *path, const char *schema_text, const char *section, bool optional,
                          bool lock, Packages *out) {
  memset(out, 0, sizeof(*out));
  size_t length = 0;
  char *text = read_text(path, &length);
  if (!text) return optional ? true : report("%s: cannot read it", path);
  dcf_problem problem;
  dcf_schema *schema = NULL;
  dcf_document *document = NULL;
  bool ok = true;
  if (dcf_schema_parse(schema_text, strlen(schema_text), &schema, &problem) != DCF_OK)
    ok = report("<schema>:%u:%u: %s", problem.line, problem.column, problem.message);
  else if (dcf_parse(text, length, &document, &problem) != DCF_OK)
    ok = report("%s:%u:%u: %s", path, problem.line, problem.column, problem.message);
  else if (dcf_resolve(document, schema, &problem) != DCF_OK)
    ok = report("%s:%u:%u: %s%s%s", path, problem.line, problem.column, problem.path,
                problem.path[0] ? ": " : "", problem.message);
  const dcf_value *members = ok ? dcf_get(dcf_root(document), section) : NULL;
  size_t count = members ? dcf_length(members) : 0;
  if (ok && count) {
    out->items = calloc(count, sizeof(Package));
    if (!out->items) ok = report("out of memory");
  }
  for (const dcf_value *m = members && ok ? members->first : NULL; m && ok; m = m->next) {
    Package *p = &out->items[out->count++];
    p->name = strndup(m->key, m->key_length);
    p->git = field(m, "git");
    p->rev = field(m, "rev");
    p->archive = field(m, "archive");
    p->sha256 = field(m, "sha256");
    p->dir = field(m, "dir");
    if (lock) {
      p->commit = field(m, "commit");
      p->hash = field(m, "hash");
    }
    if (!p->name || !valid_name(p->name))
      ok = report("%s:%u: dependency name %s must be lowercase letters, digits and _", path, m->line,
                  p->name ? p->name : "");
    else if (!p->git == !p->archive)
      ok = report("%s:%u: %s needs git or archive, and not both", path, m->line, p->name);
    else if (p->git && p->sha256)
      ok = report("%s:%u: %s: sha256 is for archives; a git dependency is pinned by the lock", path, m->line, p->name);
    else if (p->archive && p->rev)
      ok = report("%s:%u: %s: rev is for git", path, m->line, p->name);
    else if (p->rev && !valid_rev(p->rev))
      ok = report("%s:%u: %s: invalid git rev", path, m->line, p->name);
    else if (p->dir && (!*p->dir || !safe_member(p->dir)))
      ok = report("%s:%u: %s: dir must be a relative path inside the package", path, m->line, p->name);
    else if (lock && !valid_hash(p->hash))
      ok = report("%s:%u: %s: hash must be sha256:<64 lowercase hex>", path, m->line, p->name);
    else if (lock && p->commit && !valid_commit(p->commit))
      ok = report("%s:%u: %s: commit must be 40-64 lowercase hex characters", path, m->line, p->name);
    else if (!lock) {
      bool has_al = false;
      uint32_t al_mask = 0;
      ok = parse_allow_list(path, p->name, m, &has_al, &al_mask, NULL, NULL);
    }
  }
  dcf_free(document);
  dcf_schema_free(schema);
  free(text);
  if (!ok) free_packages(out);
  return ok;
}

/* DCF quoted string: escapes quote, backslash, and control characters. */
static void put_string(FILE *out, const char *key, const char *value) {
  if (!value || !*value) return;
  fprintf(out, "    %s = \"", key);
  for (const char *p = value; *p; ++p) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      fputc('\\', out);
      fputc(c, out);
    } else if (c == '\n') {
      fputs("\\n", out);
    } else if (c == '\r') {
      fputs("\\r", out);
    } else if (c == '\t') {
      fputs("\\t", out);
    } else if (c < 0x20 || c == 0x7f) {
      fprintf(out, "\\u{%02x}", (unsigned)c);
    } else {
      fputc(c, out);
    }
  }
  fputs("\"\n", out);
}

static bool write_lock(const char *path, const Packages *packages) {
  char temporary[4200];
  int tn = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
  if (tn <= 0 || (size_t)tn >= sizeof(temporary)) return report("lock path too long: %s", path);
  int fd = mkstemp(temporary);
  if (fd < 0) return report("cannot write %s", temporary);
#ifndef _WIN32
  struct stat existing;
  mode_t mode = stat(path, &existing) == 0 ? (existing.st_mode & 0777) : 0644;
  (void)fchmod(fd, mode);
#endif
  FILE *out = fdopen(fd, "w");
  if (!out) {
    close(fd);
    remove(temporary);
    return report("cannot write %s", temporary);
  }
  fputs("// Written by dyn get from dyn.dcf: the exact files of every dependency.\n"
        "// Commit it, and do not edit it; dyn get -u moves the pins.\n"
        "version = 1\n", out);
  if (packages->count) fputs("packages {\n", out);
  for (size_t i = 0; i < packages->count; ++i) {
    const Package *p = &packages->items[i];
    fprintf(out, "  %s {\n", p->name);
    put_string(out, "git", p->git);
    put_string(out, "rev", p->rev);
    put_string(out, "archive", p->archive);
    put_string(out, "sha256", p->sha256);
    put_string(out, "dir", p->dir);
    put_string(out, "commit", p->commit);
    put_string(out, "hash", p->hash);
    fputs("  }\n", out);
  }
  if (packages->count) fputs("}\n", out);
  bool ok = !ferror(out);
  if (fclose(out)) ok = false;
  if (ok) ok = !rename(temporary, path);
  if (!ok) {
    remove(temporary);
    return report("cannot write %s", path);
  }
  return true;
}

/* ---- dyn get ------------------------------------------------------------- */

/* Where the cache keeps the files of hash: packages/sha256-HEX (no colon,
   which Windows paths cannot hold). */
static char *cache_entry(const char *cache, const char *hash) {
  if (!valid_hash(hash)) return NULL;
  char name[80];
  snprintf(name, sizeof(name), "%s", hash);
  for (char *c = name; *c; ++c)
    if (*c == ':') *c = '-';
  char *packages = joined(cache, "packages");
  char *entry = packages ? joined(packages, name) : NULL;
  free(packages);
  return entry;
}

typedef struct {
  const char *project, *cache;
  bool update_all, offline, check;
  const char *only; /* dyn get -u NAME */
} GetOptions;

/* Fetches p from its source into the cache: the files under cache/packages/
   HASH. With p->hash set (from the lock) the fetched files must hash to it;
   otherwise p->hash and, for git, p->commit are filled in. */
static bool fetch(const GetOptions *o, Package *p) {
  if (p->transitive && p->from_remote) {
    if ((p->git && !remote_git_source(p->git)) || (p->archive && local_path(p->archive) != NULL))
      return report("%s: transitive dependency cannot use a local path or file:// URL", p->name);
  }
  char commit[80] = {0};
  char *tree = NULL;
  const char *rev = p->hash && p->commit ? p->commit : p->rev;
  char *work = scratch_directory(o->cache, p->name);
  if (!work) return report("cannot make a directory in the cache");
  if (p->git) {
    char *resolved = NULL;
    const char *git = p->git;
    /* A relative local path is relative to the project. */
    if (!strstr(git, "://") && git[0] != '/' && !strchr(git, ':')) {
      char *candidate = joined(o->project, git);
      if (candidate) resolved = realpath(candidate, NULL);
      if (resolved) git = resolved;
      free(candidate);
    }
    tree = fetch_git(work, p->name, git, rev, commit);
    free(resolved);
  } else {
    char *resolved = NULL;
    const char *archive = p->archive;
    const char *path = local_path(archive);
    if (path && path[0] != '/') {
      char *candidate = joined(o->project, path);
      if (candidate) resolved = realpath(candidate, NULL);
      if (resolved) archive = resolved;
      free(candidate);
    }
    tree = fetch_archive(work, p->name, archive, p->sha256);
    free(resolved);
  }
  if (!tree) {
    remove_tree(work);
    free(work);
    return false;
  }
  char *root = p->dir ? joined(tree, p->dir) : strdup(tree);
  bool ok = root && is_real_directory(root);
  if (!ok) report("%s: no directory %s in the package", p->name, p->dir ? p->dir : ".");
  if (ok) {
    char *real_tree = realpath(tree, NULL);
    char *real_root = realpath(root, NULL);
    if (!real_tree || !real_root || !path_within(real_tree, real_root))
      ok = report("%s: directory %s escapes the package", p->name, p->dir ? p->dir : ".");
    free(real_tree);
    free(real_root);
  }
  char hash[72];
  if (ok) ok = tree_hash(root, NULL, hash);
  if (ok && p->hash && strcmp(p->hash, hash))
    ok = report("%s: the files fetched hash to %s, but dyn.lock pins %s; the source changed under the pin "
                "(run dyn get -u %s to accept the new files)", p->name, hash, p->hash, p->name);
  char *stored = NULL, *staging = NULL;
  if (ok) {
    stored = cache_entry(o->cache, hash);
    staging = stored ? malloc(strlen(stored) + 32) : NULL;
    if (staging) snprintf(staging, strlen(stored) + 32, "%s.%ld", stored, (long)getpid());
    ok = stored && staging;
  }
  if (ok && !is_real_directory(stored)) {
    char copied[72];
    remove_tree(staging);
    ok = tree_hash(root, staging, copied) && !strcmp(copied, hash);
    if (ok && rename(staging, stored) && !is_real_directory(stored)) ok = report("cannot store %s in the cache", p->name);
    remove_tree(staging);
  }
  if (ok && !p->hash) {
    p->hash = strdup(hash);
    if (commit[0]) p->commit = strdup(commit);
  }
  remove_tree(work);
  free(work);
  free(tree);
  free(root);
  free(stored);
  free(staging);
  return ok;
}

/* Copies the cached files of p to deps/NAME unless they are there already. */
static bool place(const GetOptions *o, const Package *p, bool *changed) {
  *changed = false;
  char *deps = joined(o->project, "deps");
  char *target = deps ? joined(deps, p->name) : NULL;
  char *stored = cache_entry(o->cache, p->hash);
  bool ok = deps && target && stored;
  char present[72] = {0};
  if (ok && is_real_directory(target) && !tree_hash(target, NULL, present)) present[0] = 0;
  if (ok && !strcmp(present, p->hash)) goto done;
  if (ok && o->check) {
    ok = report("deps/%s does not hold the files dyn.lock pins; run dyn get", p->name);
    goto done;
  }
  if (ok && !is_real_directory(stored)) {
    ok = report("%s is not in the cache; run dyn get without --check or --offline", p->name);
    goto done;
  }
  if (ok) {
    char staging[4300], backup[4300], copied[72];
    int sn = snprintf(staging, sizeof(staging), "%s.new.%ld", target, (long)getpid());
    int bn = snprintf(backup, sizeof(backup), "%s.bak.%ld", target, (long)getpid());
    if (sn <= 0 || (size_t)sn >= sizeof(staging) || bn <= 0 || (size_t)bn >= sizeof(backup)) {
      ok = report("path too long for deps/%s", p->name);
    } else {
      remove_tree(staging);
      ok = make_path(deps) && tree_hash(stored, staging, copied);
      if (ok && strcmp(copied, p->hash)) ok = report("the cached files of %s are damaged; run dyn cache clean", p->name);
      if (ok) {
        struct stat existing;
        bool had_target = lstat(target, &existing) == 0;
        bool backed_up = false;
        if (had_target) {
          remove_tree(backup);
          if (rename(target, backup) != 0) ok = false;
          else backed_up = true;
        }
        if (ok && rename(staging, target) != 0) {
          ok = false;
          if (backed_up) (void)rename(backup, target);
        } else if (ok && backed_up) {
          remove_tree(backup);
        }
      }
      if (!ok) {
        remove_tree(staging);
        report("cannot place %s in deps/%s", p->name, p->name);
      }
      *changed = ok;
    }
  }
done:
  free(deps);
  free(target);
  free(stored);
  return ok;
}

static bool package_source_same(const Package *a, const Package *b) {
  return text_same(a->git, b->git) && text_same(a->rev, b->rev) &&
         text_same(a->archive, b->archive) && text_same(a->sha256, b->sha256) &&
         text_same(a->dir, b->dir);
}

static void match_lock_entry(Package *p, const Packages *lock, bool *lock_changed) {
  if (p->update) {
    *lock_changed = true;
    return;
  }
  for (size_t j = 0; j < lock->count; ++j) {
    const Package *l = &lock->items[j];
    if (strcmp(l->name, p->name) || !package_source_same(l, p) || !l->hash) continue;
    p->hash = strdup(l->hash);
    p->commit = l->commit ? strdup(l->commit) : NULL;
    p->locked = true;
    return;
  }
  *lock_changed = true;
}

static bool has_ancestor(const Packages *manifest, const char *start_name, const char *target_name) {
  const char *cur = start_name;
  for (size_t hops = 0; cur && hops <= manifest->count; ++hops) {
    if (!strcmp(cur, target_name)) return true;
    const char *next = NULL;
    for (size_t i = 0; i < manifest->count; ++i) {
      if (!strcmp(manifest->items[i].name, cur)) {
        next = manifest->items[i].requested_by;
        break;
      }
    }
    cur = next;
  }
  return false;
}

static bool append_package(Packages *manifest, const Package *src, const char *requester) {
  Package *grown = realloc(manifest->items, (manifest->count + 1) * sizeof(Package));
  if (!grown) return report("out of memory");
  manifest->items = grown;
  Package *dst = &manifest->items[manifest->count++];
  memset(dst, 0, sizeof(*dst));
  dst->name = src->name ? strdup(src->name) : NULL;
  dst->git = src->git ? strdup(src->git) : NULL;
  dst->rev = src->rev ? strdup(src->rev) : NULL;
  dst->archive = src->archive ? strdup(src->archive) : NULL;
  dst->sha256 = src->sha256 ? strdup(src->sha256) : NULL;
  dst->dir = src->dir ? strdup(src->dir) : NULL;
  dst->requested_by = requester ? strdup(requester) : NULL;
  dst->transitive = requester != NULL;
  if (!dst->name || (src->git && !dst->git) || (src->rev && !dst->rev) ||
      (src->archive && !dst->archive) || (src->sha256 && !dst->sha256) ||
      (src->dir && !dst->dir) || (requester && !dst->requested_by))
    return report("out of memory");
  return true;
}

/* The packages of the lock that the manifest (and transitive dyn.dcf files)
   still name with the same source are kept; the rest are resolved and pinned
   by SHA-256 content hash. */
static int get(GetOptions *o) {
  char *manifest_path = joined(o->project, "dyn.dcf");
  char *lock_path = joined(o->project, "dyn.lock");
  Packages manifest = {0}, lock = {0};
  int status = 1;
  if (!manifest_path || !lock_path) goto done;
  if (!read_packages(manifest_path, manifest_schema, "dependencies", false, false, &manifest)) goto done;
  if (!read_packages(lock_path, lock_schema, "packages", true, true, &lock)) goto done;
  bool lock_changed = false;
  for (size_t i = 0; i < manifest.count; ++i) {
    Package *p = &manifest.items[i];
    p->update = o->update_all || (o->only && !strcmp(o->only, p->name));
    match_lock_entry(p, &lock, &lock_changed);
  }
  if (o->only) {
    bool named = false;
    for (size_t i = 0; i < manifest.count; ++i) named |= !strcmp(manifest.items[i].name, o->only);
    if (!named) {
      report("dyn.dcf has no dependency %s", o->only);
      goto done;
    }
  }
  bool ok = true;
  /* Worklist loop: fetch each package (from cache/lock or network/local) and
     recursively discover transitive dependencies from its dyn.dcf. */
  for (size_t i = 0; i < manifest.count && ok; ++i) {
    Package *p = &manifest.items[i];
    char *stored = p->hash ? cache_entry(o->cache, p->hash) : NULL;
    bool cached = stored && is_real_directory(stored);
    free(stored);
    if (!(p->locked && (cached || o->check))) {
      if (o->offline) {
        ok = report("%s is not %s, and --offline stops dyn get from fetching it", p->name,
                    p->locked ? "in the cache" : "in dyn.lock");
        break;
      }
      if (!fetch(o, p)) {
        if (p->requested_by)
          report("%s needs %s; add an override to dyn.dcf or fix its source", p->requested_by, p->name);
        ok = false;
        break;
      }
      if (!p->locked) {
        printf("locked %s %s\n", p->name, p->hash);
      }
    }
    /* Inspect the package's own dyn.dcf for transitive dependencies. */
    char *pkg_dir = p->hash ? cache_entry(o->cache, p->hash) : NULL;
    if (pkg_dir && !is_real_directory(pkg_dir)) {
      free(pkg_dir);
      char *deps_dir = joined(o->project, "deps");
      pkg_dir = deps_dir ? joined(deps_dir, p->name) : NULL;
      free(deps_dir);
    }
    char *inner = pkg_dir ? joined(pkg_dir, "dyn.dcf") : NULL;
    Packages nested = {0};
    if (inner && !access(inner, R_OK)) {
      if (!read_packages(inner, manifest_schema, "dependencies", false, false, &nested)) {
        ok = false;
      } else {
        for (size_t k = 0; k < nested.count && ok; ++k) {
          const Package *dep = &nested.items[k];
          if (has_ancestor(&manifest, p->name, dep->name)) {
            ok = report("dependency cycle involving %s and %s", p->name, dep->name);
            break;
          }
          Package *existing = NULL;
          for (size_t j = 0; j < manifest.count; ++j) {
            if (!strcmp(manifest.items[j].name, dep->name)) {
              existing = &manifest.items[j];
              break;
            }
          }
          if (existing) {
            /* Root dyn.dcf pins override transitive specs; two conflicting
               transitive specs without a root pin are an error. */
            if (existing->transitive && !package_source_same(existing, dep)) {
              ok = report("dependency conflict for %s: %s and %s disagree on source; pin %s in dyn.dcf",
                          dep->name, existing->requested_by ? existing->requested_by : "dyn.dcf", p->name, dep->name);
              break;
            }
            continue;
          }
          bool parent_remote = p->from_remote || (p->git && remote_git_source(p->git)) ||
                               (p->archive && local_path(p->archive) == NULL);
          if (parent_remote && ((dep->git && !remote_git_source(dep->git)) ||
                                (dep->archive && local_path(dep->archive) != NULL))) {
            ok = report("%s: transitive dependency %s cannot use a local path or file:// URL; override it in dyn.dcf",
                        p->name, dep->name);
            break;
          }
          if (!append_package(&manifest, dep, p->name)) {
            ok = false;
            break;
          }
          /* Re-fetch pointer after possible realloc. */
          p = &manifest.items[i];
          Package *added = &manifest.items[manifest.count - 1];
          added->from_remote = parent_remote;
          added->update = o->update_all || (o->only && !strcmp(o->only, added->name));
          match_lock_entry(added, &lock, &lock_changed);
        }
      }
    }
    free_packages(&nested);
    free(pkg_dir);
    free(inner);
  }
  lock_changed |= lock.count != manifest.count;
  if (ok && o->check && lock_changed) {
    report("dyn.lock does not match dyn.dcf; run dyn get");
    goto done;
  }
  if (ok && lock_changed && !write_lock(lock_path, &manifest)) ok = false;
  for (size_t i = 0; i < manifest.count && ok; ++i) {
    bool changed = false;
    ok = place(o, &manifest.items[i], &changed);
    if (ok && changed) printf("placed deps/%s\n", manifest.items[i].name);
  }
  if (ok) status = 0;
done:
  free_packages(&manifest);
  free_packages(&lock);
  free(manifest_path);
  free(lock_path);
  return status;
}

int dyn_get_command(int argc, char **argv) {
  GetOptions o = {0};
  const char *project = ".";
  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help("get");
      return 0;
    } else if (!strcmp(a, "-u") || !strcmp(a, "--update")) {
      if (i + 1 < argc && argv[i + 1][0] != '-' && !is_directory(argv[i + 1])) o.only = argv[++i];
      else o.update_all = true;
    } else if (!strcmp(a, "--offline")) o.offline = true;
    else if (!strcmp(a, "--check")) o.check = true;
    else if (!strcmp(a, "--schema")) {
      fputs(manifest_schema, stdout);
      return 0;
    } else if (!strcmp(a, "--lock-schema")) {
      fputs(lock_schema, stdout);
      return 0;
    } else if (a[0] == '-') {
      static const char *const get_opts[] = {"-u", "--update", "--offline", "--check", "--schema", "--lock-schema", "-h", "--help"};
      dyn_cli_unknown_option("get", a, get_opts, sizeof(get_opts) / sizeof(get_opts[0]));
      return 2;
    } else project = a;
  }
  if ((o.update_all || o.only) && (o.offline || o.check)) {
    fprintf(stderr, "error: -u fetches; it cannot be combined with --offline or --check\n");
    return 2;
  }
  if (o.check) o.offline = true;
  char cache[4096];
  if (!dyn_cache_directory(cache, sizeof(cache))) {
    fprintf(stderr, "error: no cache directory\n");
    return 2;
  }
  char *resolved = realpath(project, NULL);
  if (!resolved || !is_directory(resolved)) {
    free(resolved);
    fprintf(stderr, "error: %s is not a project directory\n", project);
    return 2;
  }
  o.project = resolved;
  o.cache = cache;
  int status = get(&o);
  free(resolved);
  return status;
}

/* ---- dyn add / dyn remove ------------------------------------------------ */

typedef struct {
  char *name, *git, *rev, *archive, *sha256, *dir;
  bool has_allow;
  uint32_t allow_mask;
} ManifestEntry;

static void free_manifest_entries(ManifestEntry *entries, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    free(entries[i].name);
    free(entries[i].git);
    free(entries[i].rev);
    free(entries[i].archive);
    free(entries[i].sha256);
    free(entries[i].dir);
  }
  free(entries);
}

static char *extract_leading_comments(const char *text) {
  const char *p = text;
  const char *end = text;
  while (*p) {
    const char *line = p;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\n' || *p == '\r') {
      if (*p == '\r' && p[1] == '\n') ++p;
      ++p;
      end = p;
      continue;
    }
    if (p[0] == '/' && p[1] == '/') {
      while (*p && *p != '\n') ++p;
      if (*p == '\n') ++p;
      end = p;
      continue;
    }
    (void)line;
    break;
  }
  size_t len = (size_t)(end - text);
  if (!len) return NULL;
  char *out = malloc(len + 2);
  if (!out) return NULL;
  memcpy(out, text, len);
  if (out[len - 1] != '\n') out[len++] = '\n';
  out[len] = 0;
  return out;
}

static bool read_manifest_entries(const char *path, bool optional,
                                  ManifestEntry **out_entries, size_t *out_count,
                                  char **out_header) {
  *out_entries = NULL;
  *out_count = 0;
  *out_header = NULL;
  size_t length = 0;
  char *text = read_text(path, &length);
  if (!text) {
    if (optional) return true;
    return report("%s: cannot read it", path);
  }
  *out_header = extract_leading_comments(text);
  dcf_problem problem;
  dcf_schema *schema = NULL;
  dcf_document *document = NULL;
  bool ok = true;
  if (dcf_schema_parse(manifest_schema, strlen(manifest_schema), &schema, &problem) != DCF_OK)
    ok = report("<schema>:%u:%u: %s", problem.line, problem.column, problem.message);
  else if (dcf_parse(text, length, &document, &problem) != DCF_OK)
    ok = report("%s:%u:%u: %s", path, problem.line, problem.column, problem.message);
  else if (dcf_resolve(document, schema, &problem) != DCF_OK)
    ok = report("%s:%u:%u: %s%s%s", path, problem.line, problem.column, problem.path,
                problem.path[0] ? ": " : "", problem.message);
  const dcf_value *members = ok ? dcf_get(dcf_root(document), "dependencies") : NULL;
  size_t count = members ? dcf_length(members) : 0;
  if (ok && count) {
    *out_entries = calloc(count, sizeof(ManifestEntry));
    if (!*out_entries) ok = report("out of memory");
  }
  for (const dcf_value *m = members && ok ? members->first : NULL; m && ok; m = m->next) {
    ManifestEntry *e = &(*out_entries)[(*out_count)++];
    e->name = strndup(m->key, m->key_length);
    e->git = field(m, "git");
    e->rev = field(m, "rev");
    e->archive = field(m, "archive");
    e->sha256 = field(m, "sha256");
    e->dir = field(m, "dir");
    if (!e->name || !valid_name(e->name))
      ok = report("%s:%u: dependency name %s must be lowercase letters, digits and _", path, m->line,
                  e->name ? e->name : "");
    else
      ok = parse_allow_list(path, e->name, m, &e->has_allow, &e->allow_mask, NULL, NULL);
  }
  dcf_free(document);
  dcf_schema_free(schema);
  free(text);
  if (!ok) {
    free_manifest_entries(*out_entries, *out_count);
    *out_entries = NULL;
    *out_count = 0;
    free(*out_header);
    *out_header = NULL;
  }
  return ok;
}

static void put_allow_list(FILE *out, bool has_allow, uint32_t mask) {
  if (!has_allow) return;
  static const struct { uint32_t bit; const char *name; } caps[] = {
      {DYN_CAP_FS, "fs"}, {DYN_CAP_NET, "net"}, {DYN_CAP_PROCESS, "process"},
      {DYN_CAP_ENV, "env"}, {DYN_CAP_FFI, "ffi"}, {DYN_CAP_RAW, "raw"}, {DYN_CAP_CHECK, "check"},
  };
  fputs("    allow = [", out);
  bool first = true;
  for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i) {
    if (mask & caps[i].bit) {
      if (!first) fputs(", ", out);
      fprintf(out, "\"%s\"", caps[i].name);
      first = false;
    }
  }
  fputs("]\n", out);
}

static bool write_manifest_entries(const char *path, const char *header,
                                   const ManifestEntry *entries, size_t count) {
  char temporary[4200];
  int tn = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
  if (tn <= 0 || (size_t)tn >= sizeof(temporary)) return report("manifest path too long: %s", path);
  int fd = mkstemp(temporary);
  if (fd < 0) return report("cannot write %s", temporary);
#ifndef _WIN32
  struct stat existing;
  mode_t mode = stat(path, &existing) == 0 ? (existing.st_mode & 0777) : 0644;
  (void)fchmod(fd, mode);
#endif
  FILE *out = fdopen(fd, "w");
  if (!out) {
    close(fd);
    remove(temporary);
    return report("cannot write %s", temporary);
  }
  if (header && *header) {
    fputs(header, out);
  } else {
    fputs("//@schema $dyn/manifest\n"
          "// Project dependencies. Run `dyn get` to fetch and pin them in dyn.lock.\n",
          out);
  }
  if (!count) {
    fputs("dependencies {}\n", out);
  } else {
    fputs("dependencies {\n", out);
    for (size_t i = 0; i < count; ++i) {
      const ManifestEntry *e = &entries[i];
      fprintf(out, "  %s {\n", e->name);
      put_string(out, "git", e->git);
      put_string(out, "rev", e->rev);
      put_string(out, "archive", e->archive);
      put_string(out, "sha256", e->sha256);
      put_string(out, "dir", e->dir);
      put_allow_list(out, e->has_allow, e->allow_mask);
      fputs("  }\n", out);
    }
    fputs("}\n", out);
  }
  bool ok = !ferror(out);
  if (fclose(out)) ok = false;
  if (ok) ok = !rename(temporary, path);
  if (!ok) {
    remove(temporary);
    return report("cannot write %s", path);
  }
  return true;
}

static bool ends_with_ci(const char *s, size_t len, const char *suffix) {
  size_t slen = strlen(suffix);
  if (len < slen) return false;
  for (size_t i = 0; i < slen; ++i) {
    unsigned char a = (unsigned char)s[len - slen + i];
    unsigned char b = (unsigned char)suffix[i];
    if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

static size_t source_path_len(const char *url) {
  size_t len = strlen(url);
  for (size_t i = 0; i < len; ++i) {
    if (url[i] == '?' || url[i] == '#') {
      len = i;
      break;
    }
  }
  while (len > 0 && (url[len - 1] == '/' || url[len - 1] == '\\')) --len;
  return len;
}

static bool is_archive_source(const char *url) {
  size_t len = source_path_len(url);
  return ends_with_ci(url, len, ".tar.gz") || ends_with_ci(url, len, ".tgz") ||
         ends_with_ci(url, len, ".tar.xz") || ends_with_ci(url, len, ".tar.bz2") ||
         ends_with_ci(url, len, ".tar");
}

static bool derive_dep_name(const char *url, char *out, size_t cap) {
  if (!url || !*url || cap < 2) return false;
  size_t len = source_path_len(url);
  if (!len) return false;
  size_t start = len;
  while (start > 0 && url[start - 1] != '/' && url[start - 1] != '\\' && url[start - 1] != ':')
    --start;
  size_t seg_len = len - start;
  const char *seg = url + start;
  if (ends_with_ci(seg, seg_len, ".git")) seg_len -= 4;
  else if (ends_with_ci(seg, seg_len, ".tar.gz")) seg_len -= 7;
  else if (ends_with_ci(seg, seg_len, ".tar.xz")) seg_len -= 7;
  else if (ends_with_ci(seg, seg_len, ".tar.bz2")) seg_len -= 8;
  else if (ends_with_ci(seg, seg_len, ".tgz")) seg_len -= 4;
  else if (ends_with_ci(seg, seg_len, ".tar")) seg_len -= 4;
  size_t out_len = 0;
  for (size_t i = 0; i < seg_len && out_len + 1 < cap; ++i) {
    unsigned char c = (unsigned char)seg[i];
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
      out[out_len++] = (char)c;
    } else if (c == '-' || c == '.') {
      if (out_len > 0 && out[out_len - 1] != '_') out[out_len++] = '_';
    }
  }
  while (out_len > 0 && out[out_len - 1] == '_') --out_len;
  out[out_len] = 0;
  return out_len > 0 && valid_name(out);
}

static bool restore_file_bytes(const char *path, const char *data, size_t len, bool existed) {
  if (!existed) {
    remove(path);
    return true;
  }
  char temporary[4200];
  int tn = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
  if (tn <= 0 || (size_t)tn >= sizeof(temporary)) return false;
  int fd = mkstemp(temporary);
  if (fd < 0) return false;
#ifndef _WIN32
  struct stat existing;
  mode_t mode = stat(path, &existing) == 0 ? (existing.st_mode & 0777) : 0644;
  (void)fchmod(fd, mode);
#endif
  FILE *f = fdopen(fd, "wb");
  if (!f) {
    close(fd);
    remove(temporary);
    return false;
  }
  bool ok = !len || fwrite(data, 1, len, f) == len;
  if (fclose(f) != 0) ok = false;
  if (ok) ok = !rename(temporary, path);
  if (!ok) remove(temporary);
  return ok;
}

static bool dep_name_in_list(char **names, size_t count, const char *name) {
  for (size_t i = 0; i < count; ++i)
    if (!strcmp(names[i], name)) return true;
  return false;
}

static bool push_dep_name(char ***names, size_t *count, size_t *cap, const char *name) {
  if (dep_name_in_list(*names, *count, name)) return true;
  if (*count == *cap) {
    size_t nc = *cap ? *cap * 2 : 8;
    char **grown = realloc(*names, nc * sizeof(*grown));
    if (!grown) return false;
    *names = grown;
    *cap = nc;
  }
  char *copy = strdup(name);
  if (!copy) return false;
  (*names)[(*count)++] = copy;
  return true;
}

/* Compute the transitive closure of dependency names reachable from direct
   manifest entries by inspecting deps/<name>/dyn.dcf when present. */
static bool collect_reachable_deps(const ManifestEntry *entries, size_t count,
                                   char ***out_names, size_t *out_count) {
  char **names = NULL;
  size_t n = 0, cap = 0;
  for (size_t i = 0; i < count; ++i) {
    if (!push_dep_name(&names, &n, &cap, entries[i].name)) goto oom;
  }
  for (size_t i = 0; i < n; ++i) {
    char inner[512];
    if (!valid_name(names[i]) ||
        snprintf(inner, sizeof(inner), "deps/%s/dyn.dcf", names[i]) >= (int)sizeof(inner))
      continue;
    if (access(inner, R_OK) != 0) continue;
    Packages nested = {0};
    if (read_packages(inner, manifest_schema, "dependencies", false, false, &nested)) {
      for (size_t k = 0; k < nested.count; ++k) {
        if (!push_dep_name(&names, &n, &cap, nested.items[k].name)) {
          free_packages(&nested);
          goto oom;
        }
      }
      free_packages(&nested);
    }
  }
  *out_names = names;
  *out_count = n;
  return true;
oom:
  for (size_t i = 0; i < n; ++i) free(names[i]);
  free(names);
  *out_names = NULL;
  *out_count = 0;
  return false;
}

int dyn_add_command(int argc, char **argv) {
  const char *source = NULL;
  const char *pos_name = NULL;
  const char *name_opt = NULL;
  const char *rev_opt = NULL;
  const char *dir_opt = NULL;
  const char *sha256_opt = NULL;
  bool no_get = false;
  static const char *const add_opts[] = {
      "--as", "--name", "--rev", "--dir", "--sha256", "--no-get", "-h", "--help"};
  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help("add");
      return 0;
    } else if (!strcmp(a, "--no-get")) {
      no_get = true;
    } else if (!strcmp(a, "--as") || !strcmp(a, "--name") || !strcmp(a, "--rev") ||
               !strcmp(a, "--dir") || !strcmp(a, "--sha256")) {
      if (++i >= argc) {
        fprintf(stderr, "error: %s requires a value\n", a);
        fprintf(stderr, "Run 'dyn help add' for usage.\n");
        return 2;
      }
      if (!strcmp(a, "--as") || !strcmp(a, "--name")) name_opt = argv[i];
      else if (!strcmp(a, "--rev")) rev_opt = argv[i];
      else if (!strcmp(a, "--dir")) dir_opt = argv[i];
      else sha256_opt = argv[i];
    } else if (a[0] == '-') {
      dyn_cli_unknown_option("add", a, add_opts, sizeof(add_opts) / sizeof(add_opts[0]));
      return 2;
    } else if (!source) {
      source = a;
    } else if (!pos_name) {
      pos_name = a;
    } else {
      fprintf(stderr, "error: unexpected argument '%s' for add\n", a);
      fprintf(stderr, "Run 'dyn help add' for usage.\n");
      return 2;
    }
  }
  if (!source || !*source) {
    fprintf(stderr, "error: add requires a git URL, path, or archive\n");
    fprintf(stderr, "Run 'dyn help add' for usage.\n");
    return 2;
  }
  if (pos_name && name_opt) {
    fprintf(stderr, "error: specify the dependency name either positionally or with --as/--name, not both\n");
    return 2;
  }
  bool archive = is_archive_source(source);
  if (archive && rev_opt) {
    fprintf(stderr, "error: --rev is only valid for git dependencies (not archives)\n");
    return 2;
  }
  if (!archive && sha256_opt) {
    fprintf(stderr, "error: --sha256 is only valid for archive dependencies\n");
    return 2;
  }
  char sha256_norm[65] = {0};
  if (sha256_opt) {
    if (!normalize_sha256(sha256_opt, sha256_norm)) {
      fprintf(stderr, "error: --sha256 must be 64 hex characters (optionally prefixed with sha256:)\n");
      return 2;
    }
    sha256_opt = sha256_norm;
  }
  char derived[128] = {0};
  const char *name = name_opt ? name_opt : pos_name;
  if (!name) {
    if (!derive_dep_name(source, derived, sizeof(derived))) {
      fprintf(stderr, "error: cannot derive a valid dependency name from '%s'; pass [name] or --as <name>\n", source);
      return 2;
    }
    name = derived;
  }
  if (!valid_name(name)) {
    fprintf(stderr, "error: dependency name '%s' must be lowercase letters, digits and _\n", name);
    return 2;
  }
  if (rev_opt && !valid_rev(rev_opt)) {
    fprintf(stderr, "error: invalid git rev '%s'\n", rev_opt);
    return 2;
  }
  if (dir_opt && (!*dir_opt || !safe_member(dir_opt))) {
    fprintf(stderr, "error: --dir must be a relative path inside the package\n");
    return 2;
  }

  size_t prev_len = 0;
  char *prev_text = read_text("dyn.dcf", &prev_len);
  bool prev_existed = prev_text != NULL;

  ManifestEntry *entries = NULL;
  size_t count = 0;
  char *header = NULL;
  if (!read_manifest_entries("dyn.dcf", true, &entries, &count, &header)) {
    free(prev_text);
    return 1;
  }

  bool updated = false;
  bool alloc_ok = true;
  for (size_t i = 0; i < count; ++i) {
    if (!strcmp(entries[i].name, name)) {
      free(entries[i].git);
      free(entries[i].rev);
      free(entries[i].archive);
      free(entries[i].sha256);
      free(entries[i].dir);
      entries[i].git = archive ? NULL : strdup(source);
      entries[i].rev = (!archive && rev_opt) ? strdup(rev_opt) : NULL;
      entries[i].archive = archive ? strdup(source) : NULL;
      entries[i].sha256 = (archive && sha256_opt) ? strdup(sha256_opt) : NULL;
      entries[i].dir = dir_opt ? strdup(dir_opt) : NULL;
      if ((!archive && !entries[i].git) || (!archive && rev_opt && !entries[i].rev) ||
          (archive && !entries[i].archive) || (archive && sha256_opt && !entries[i].sha256) ||
          (dir_opt && !entries[i].dir))
        alloc_ok = false;
      updated = true;
      break;
    }
  }
  if (!updated) {
    ManifestEntry *grown = realloc(entries, (count + 1) * sizeof(ManifestEntry));
    if (!grown) {
      free_manifest_entries(entries, count);
      free(header);
      free(prev_text);
      report("out of memory");
      return 1;
    }
    entries = grown;
    ManifestEntry *e = &entries[count++];
    memset(e, 0, sizeof(*e));
    e->name = strdup(name);
    e->git = archive ? NULL : strdup(source);
    e->rev = (!archive && rev_opt) ? strdup(rev_opt) : NULL;
    e->archive = archive ? strdup(source) : NULL;
    e->sha256 = (archive && sha256_opt) ? strdup(sha256_opt) : NULL;
    e->dir = dir_opt ? strdup(dir_opt) : NULL;
    if (!e->name || (!archive && !e->git) || (!archive && rev_opt && !e->rev) ||
        (archive && !e->archive) || (archive && sha256_opt && !e->sha256) ||
        (dir_opt && !e->dir))
      alloc_ok = false;
  }
  if (!alloc_ok) {
    free_manifest_entries(entries, count);
    free(header);
    free(prev_text);
    report("out of memory");
    return 1;
  }

  bool ok = write_manifest_entries("dyn.dcf", header, entries, count);
  free_manifest_entries(entries, count);
  free(header);
  if (!ok) {
    free(prev_text);
    return 1;
  }

  if (!no_get) {
    char cache[4096];
    char *resolved = realpath(".", NULL);
    if (!dyn_cache_directory(cache, sizeof(cache)) || !resolved) {
      free(resolved);
      (void)restore_file_bytes("dyn.dcf", prev_text, prev_len, prev_existed);
      free(prev_text);
      fprintf(stderr, "error: cannot resolve project or cache directory for dyn get\n");
      return 2;
    }
    GetOptions go = {0};
    go.project = resolved;
    go.cache = cache;
    int get_rc = get(&go);
    free(resolved);
    if (get_rc != 0) {
      (void)restore_file_bytes("dyn.dcf", prev_text, prev_len, prev_existed);
      free(prev_text);
      return get_rc;
    }
  }
  free(prev_text);
  printf("%s %s %s dyn.dcf\n", updated ? "updated" : "added", name, updated ? "in" : "to");
  printf("import with: use \"deps/%s\"\n", name);
  if (no_get) printf("run 'dyn get' to fetch and lock\n");
  return 0;
}

int dyn_remove_command(int argc, char **argv) {
  const char *cmd = (argc >= 2 && !strcmp(argv[1], "rm")) ? "rm" : "remove";
  const char *name = NULL;
  static const char *const remove_opts[] = {"-h", "--help"};
  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help(cmd);
      return 0;
    } else if (a[0] == '-') {
      dyn_cli_unknown_option(cmd, a, remove_opts, sizeof(remove_opts) / sizeof(remove_opts[0]));
      return 2;
    } else if (!name) {
      name = a;
    } else {
      fprintf(stderr, "error: unexpected argument '%s' for %s\n", a, cmd);
      fprintf(stderr, "Run 'dyn help %s' for usage.\n", cmd);
      return 2;
    }
  }
  if (!name || !*name) {
    fprintf(stderr, "error: %s requires a dependency name\n", cmd);
    fprintf(stderr, "Run 'dyn help %s' for usage.\n", cmd);
    return 2;
  }

  ManifestEntry *entries = NULL;
  size_t count = 0;
  char *header = NULL;
  if (!read_manifest_entries("dyn.dcf", false, &entries, &count, &header)) return 1;

  size_t found = count;
  for (size_t i = 0; i < count; ++i) {
    if (!strcmp(entries[i].name, name)) {
      found = i;
      break;
    }
  }
  if (found == count) {
    report("dyn.dcf has no dependency '%s'", name);
    free_manifest_entries(entries, count);
    free(header);
    return 1;
  }
  free(entries[found].name);
  free(entries[found].git);
  free(entries[found].rev);
  free(entries[found].archive);
  free(entries[found].sha256);
  free(entries[found].dir);
  for (size_t i = found + 1; i < count; ++i) entries[i - 1] = entries[i];
  --count;

  bool ok = write_manifest_entries("dyn.dcf", header, entries, count);
  char **reachable = NULL;
  size_t reachable_count = 0;
  bool have_reachable = ok && collect_reachable_deps(entries, count, &reachable, &reachable_count);
  free_manifest_entries(entries, count);
  free(header);
  if (!ok) return 1;

  bool still_transitive = have_reachable && dep_name_in_list(reachable, reachable_count, name);
  bool removed_dep_dir = false;
  if (!still_transitive) {
    char dep_dir[512];
    if (valid_name(name) && snprintf(dep_dir, sizeof(dep_dir), "deps/%s", name) < (int)sizeof(dep_dir)) {
      struct stat st;
      if (lstat(dep_dir, &st) == 0) {
        if (remove_tree(dep_dir)) removed_dep_dir = true;
      }
    }
  }

  /* Keep dyn.lock and orphaned transitive deps in sync when present. */
  struct stat lock_st;
  if (stat("dyn.lock", &lock_st) == 0) {
    Packages lock = {0};
    if (read_packages("dyn.lock", lock_schema, "packages", true, true, &lock)) {
      size_t out_n = 0;
      bool changed = false;
      for (size_t i = 0; i < lock.count; ++i) {
        bool drop = have_reachable
                        ? !dep_name_in_list(reachable, reachable_count, lock.items[i].name)
                        : !strcmp(lock.items[i].name, name);
        if (drop) {
          if (strcmp(lock.items[i].name, name) != 0 && valid_name(lock.items[i].name)) {
            char orphan_dir[512];
            if (snprintf(orphan_dir, sizeof(orphan_dir), "deps/%s", lock.items[i].name) < (int)sizeof(orphan_dir)) {
              struct stat ost;
              if (lstat(orphan_dir, &ost) == 0) (void)remove_tree(orphan_dir);
            }
          }
          free_package(&lock.items[i]);
          changed = true;
        } else {
          if (out_n != i) lock.items[out_n] = lock.items[i];
          ++out_n;
        }
      }
      lock.count = out_n;
      if (changed) (void)write_lock("dyn.lock", &lock);
      free_packages(&lock);
    }
  }
  for (size_t i = 0; i < reachable_count; ++i) free(reachable[i]);
  free(reachable);

  if (still_transitive)
    printf("removed %s from dyn.dcf (kept deps/%s because another dependency still requires it)\n", name, name);
  else if (removed_dep_dir)
    printf("removed %s from dyn.dcf and deps/%s\n", name, name);
  else
    printf("removed %s from dyn.dcf\n", name);
  return 0;
}

static bool path_exists(const char *path) {
  struct stat status;
  return !stat(path, &status);
}

static bool write_text_file(const char *path, const char *content) {
  FILE *f = fopen(path, "wb");
  if (!f) return report("cannot create %s", path);
  size_t len = strlen(content);
  bool ok = fwrite(content, 1, len, f) == len;
  if (fclose(f) != 0) ok = false;
  if (!ok) return report("cannot write %s", path);
  return true;
}

int dyn_init_command(int argc, char **argv) {
  bool is_new = argc >= 2 && !strcmp(argv[1], "new");
  const char *cmd = is_new ? "new" : "init";
  bool lib = false;
  bool web = false;
  const char *dir = ".";
  bool have_dir = false;
  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "--lib")) {
      lib = true;
    } else if (!strcmp(a, "--web")) {
      web = true;
    } else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help(cmd);
      return 0;
    } else if (a[0] == '-') {
      static const char *const init_opts[] = {"--lib", "--web", "-h", "--help"};
      dyn_cli_unknown_option(cmd, a, init_opts, sizeof(init_opts) / sizeof(init_opts[0]));
      return 2;
    } else if (!have_dir) {
      dir = a;
      have_dir = true;
    } else {
      fprintf(stderr, "error: unexpected argument '%s' for %s\n", a, cmd);
      return 2;
    }
  }
  if (is_new && !have_dir) {
    fprintf(stderr, "error: new requires a directory path\n");
    fprintf(stderr, "Run 'dyn help new' for usage.\n");
    return 2;
  }
  if (lib && web) {
    fprintf(stderr, "error: %s accepts either --lib or --web, not both\n", cmd);
    return 2;
  }
  if (!*dir) {
    fprintf(stderr, "error: directory path cannot be empty\n");
    return 2;
  }
  if (path_exists(dir) && !is_directory(dir)) {
    fprintf(stderr, "error: %s exists and is not a directory\n", dir);
    return 1;
  }
  const char *src_name = lib ? "lib.dyn" : "main.dyn";
  const char *test_name = lib ? "lib_test.dyn" : "main_test.dyn";
  char *manifest_path = joined(dir, "dyn.dcf");
  char *src_path = joined(dir, src_name);
  char *test_path = joined(dir, test_name);
  char *ignore_path = joined(dir, ".gitignore");
  char *attrs_path = joined(dir, ".gitattributes");
  if (!manifest_path || !src_path || !test_path || !ignore_path || !attrs_path) {
    free(manifest_path); free(src_path); free(test_path); free(ignore_path); free(attrs_path);
    fprintf(stderr, "error: out of memory\n");
    return 2;
  }
  int status = 1;
  if (path_exists(manifest_path)) {
    report("%s already exists", manifest_path);
    goto done;
  }
  if (path_exists(src_path)) {
    report("%s already exists", src_path);
    goto done;
  }
  if (path_exists(test_path)) {
    report("%s already exists", test_path);
    goto done;
  }
  if (!is_directory(dir) && !make_path(dir)) {
    report("cannot create directory %s", dir);
    goto done;
  }
  static const char dcf_content[] =
      "//@schema $dyn/manifest\n"
      "// Project dependencies. Run `dyn get` to fetch and pin them in dyn.lock.\n"
      "dependencies {}\n";
  static const char main_content[] =
      "use \"std/console\"\n"
      "\n"
      "fn greet(name: str) str {\n"
      "  if name.len == 0 { return \"world\" }\n"
      "  return name\n"
      "}\n"
      "\n"
      "fn main() {\n"
      "  console.println(\"hello, {}\", greet(\"dyn\"))\n"
      "}\n";
  static const char main_test_content[] =
      "use \"std/testing\"\n"
      "\n"
      "fn test_greet() {\n"
      "  testing.expect_equal(greet(\"\"), \"world\", \"empty name falls back to world\")\n"
      "  testing.expect_equal(greet(\"dyn\"), \"dyn\", \"keeps provided name\")\n"
      "}\n";
  static const char lib_content[] =
      "pub fn add(a, b: i64) i64 {\n"
      "  return a + b\n"
      "}\n";
  static const char lib_test_content[] =
      "use \"std/testing\"\n"
      "\n"
      "fn test_add() {\n"
      "  testing.expect_equal(add(2, 3), 5, \"2 + 3 == 5\")\n"
      "}\n";
  static const char web_main_content[] =
      "use \"core/io\"\n"
      "use \"core/strings\"\n"
      "use \"std/console\"\n"
      "use \"std/net/http\"\n"
      "use \"std/net/http/evented\"\n"
      "\n"
      "fn format_greeting(name: str) str in region {\n"
      "  if name.len == 0 { return \"hello, world\" }\n"
      "  return strings.format(\"hello, {}\", name)\n"
      "}\n"
      "\n"
      "fn handle_index(res: *http.Response, req: *const http.Request, _state: *http.Empty) !io.IoErr {\n"
      "  _ = req\n"
      "  try http.text(res, 200, \"hello from dyn\")\n"
      "}\n"
      "\n"
      "fn handle_hello(res: *http.Response, req: *const http.Request, _state: *http.Empty) !io.IoErr {\n"
      "  name := http.param(req, \"name\") catch \"\"\n"
      "  region {\n"
      "    try http.text(res, 200, format_greeting(name))\n"
      "  }\n"
      "}\n"
      "\n"
      "fn main() {\n"
      "  routes: [2]http.Route = [\n"
      "    http.get(\"/\", handle_index),\n"
      "    http.get(\"/hello/:name\", handle_hello),\n"
      "  ]\n"
      "  router := http.router(routes[..], nil)\n"
      "  console.println(\"listening on http://127.0.0.1:8080\")\n"
      "  evented.listen_router(\"127.0.0.1:8080\", &router, evented.ListenOptions{}) catch err {\n"
      "    console.println(\"server error: {}\", err)\n"
      "  }\n"
      "}\n";
  static const char web_test_content[] =
      "use \"std/testing\"\n"
      "\n"
      "fn test_format_greeting() {\n"
      "  region {\n"
      "    testing.expect_equal(format_greeting(\"\"), \"hello, world\", \"default greeting\")\n"
      "    testing.expect_equal(format_greeting(\"dyn\"), \"hello, dyn\", \"named greeting\")\n"
      "  }\n"
      "}\n";
  static const char gitignore_content[] =
      "/deps/\n"
      "/build/\n";
  static const char gitattributes_content[] =
      "*.dyn merge=dyn\n";
  const char *selected_src = lib ? lib_content : (web ? web_main_content : main_content);
  const char *selected_test = lib ? lib_test_content : (web ? web_test_content : main_test_content);
  if (!write_text_file(manifest_path, dcf_content) ||
      !write_text_file(src_path, selected_src) ||
      !write_text_file(test_path, selected_test))
    goto done;
  bool wrote_ignore = false;
  if (!path_exists(ignore_path)) {
    if (!write_text_file(ignore_path, gitignore_content)) goto done;
    wrote_ignore = true;
  }
  bool wrote_attrs = false;
  if (!path_exists(attrs_path)) {
    if (!write_text_file(attrs_path, gitattributes_content)) goto done;
    wrote_attrs = true;
  }
  printf("initialized %s module in %s:\n", lib ? "library" : "executable", dir);
  printf("  %s\n  %s\n  %s\n", manifest_path, src_path, test_path);
  if (wrote_ignore) printf("  %s\n", ignore_path);
  if (wrote_attrs) printf("  %s\n", attrs_path);
  puts("\nNext steps:");
  if (strcmp(dir, ".") != 0) printf("  cd %s\n", dir);
  if (!lib) puts("  dyn run");
  puts("  dyn test");
  status = 0;
done:
  free(manifest_path);
  free(attrs_path);
  free(src_path);
  free(test_path);
  free(ignore_path);
  return status;
}

typedef struct {
  const char *path;
  DynDiagnosticSink sink;
  void *data;
} ManifestDiagCtx;

static void manifest_dcf_cb(const dcf_problem *problem, void *data) {
  ManifestDiagCtx *ctx = data;
  char msg[640];
  if (problem->path[0])
    snprintf(msg, sizeof(msg), "%s: %s", problem->path, problem->message);
  else
    snprintf(msg, sizeof(msg), "%s", problem->message);
  unsigned line = problem->line ? problem->line : 1;
  unsigned col = problem->column ? problem->column : 1;
  ctx->sink(ctx->path, "error", line, col, line, col + 1, msg, ctx->data);
}

void dyn_validate_manifest_text(const char *path, const char *text,
                                size_t length, bool is_lock,
                                DynDiagnosticSink sink, void *data) {
  if (!path || !text || !sink) return;
  const char *schema_text = is_lock ? lock_schema : manifest_schema;
  const char *section = is_lock ? "packages" : "dependencies";
  dcf_problem problem;
  dcf_schema *schema = NULL;
  dcf_document *document = NULL;
  if (dcf_schema_parse(schema_text, strlen(schema_text), &schema, &problem) != DCF_OK)
    return;
  if (dcf_parse(text, length, &document, &problem) != DCF_OK) {
    unsigned line = problem.line ? problem.line : 1;
    unsigned col = problem.column ? problem.column : 1;
    sink(path, "error", line, col, line, col + 1, problem.message, data);
    dcf_schema_free(schema);
    return;
  }
  ManifestDiagCtx ctx = {.path = path, .sink = sink, .data = data};
  (void)dcf_check_all(dcf_root(document), schema, manifest_dcf_cb, &ctx);
  const dcf_value *members = dcf_get(dcf_root(document), section);
  if (members && members->kind == DCF_TABLE) {
    for (const dcf_value *m = members->first; m; m = m->next) {
      if (m->kind != DCF_TABLE) continue;
      char *name = strndup(m->key, m->key_length);
      char *git = field(m, "git");
      char *rev = field(m, "rev");
      char *archive = field(m, "archive");
      char *sha256 = field(m, "sha256");
      char *dir = field(m, "dir");
      unsigned line = m->line ? m->line : 1;
      unsigned col = m->column ? m->column : 1;
      char msg[512];
      if (!name || !valid_name(name)) {
        snprintf(msg, sizeof(msg),
                 "dependency name '%s' must be lowercase letters, digits and _",
                 name ? name : "");
        sink(path, "error", line, col, line, col + (unsigned)(m->key_length ? m->key_length : 1), msg, data);
      }
      if (!git == !archive) {
        snprintf(msg, sizeof(msg), "%s needs git or archive, and not both",
                 name ? name : "");
        sink(path, "error", line, col, line, col + (unsigned)(m->key_length ? m->key_length : 1), msg, data);
      }
      if (git && sha256) {
        snprintf(msg, sizeof(msg),
                 "%s: sha256 is for archives; a git dependency is pinned by the lock",
                 name ? name : "");
        sink(path, "error", line, col, line, col + (unsigned)(m->key_length ? m->key_length : 1), msg, data);
      }
      if (archive && rev) {
        snprintf(msg, sizeof(msg), "%s: rev is for git", name ? name : "");
        sink(path, "error", line, col, line, col + (unsigned)(m->key_length ? m->key_length : 1), msg, data);
      }
      if (dir && (!*dir || !safe_member(dir))) {
        snprintf(msg, sizeof(msg),
                 "%s: dir must be a relative path inside the package",
                 name ? name : "");
        sink(path, "error", line, col, line, col + (unsigned)(m->key_length ? m->key_length : 1), msg, data);
      }
      free(name); free(git); free(rev); free(archive); free(sha256); free(dir);
    }
  }
  dcf_free(document);
  dcf_schema_free(schema);
}
