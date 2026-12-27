#define _XOPEN_SOURCE 700
#include "bind_internal.h"
#include "dyn.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- Compact SHA-256 ---- */

static inline uint32_t sb_rotr(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32 - n));
}

static void sb_sha256_hex(const uint8_t *data, size_t len, char out[65]) {
  static const uint32_t K[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
  };
  uint32_t h[8] = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };
  size_t full_blocks = len / 64;
  size_t total_blocks = (len + 9 + 63) / 64;
  uint8_t tail[128];
  memset(tail, 0, sizeof(tail));
  size_t rem = len - full_blocks * 64;
  if (rem) memcpy(tail, data + full_blocks * 64, rem);
  tail[rem] = 0x80u;
  size_t tail_blocks = total_blocks - full_blocks;
  uint64_t bit_len = (uint64_t)len * 8u;
  for (int i = 0; i < 8; ++i)
    tail[tail_blocks * 64 - 1 - (size_t)i] = (uint8_t)(bit_len >> (i * 8));

  for (size_t blk = 0; blk < total_blocks; ++blk) {
    const uint8_t *p = blk < full_blocks ? data + blk * 64 : tail + (blk - full_blocks) * 64;
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
             ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = sb_rotr(w[i - 15], 7) ^ sb_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = sb_rotr(w[i - 2], 17) ^ sb_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = sb_rotr(e, 6) ^ sb_rotr(e, 11) ^ sb_rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + S1 + ch + K[i] + w[i];
      uint32_t S0 = sb_rotr(a, 2) ^ sb_rotr(a, 13) ^ sb_rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      hh = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  static const char hex[] = "0123456789abcdef";
  for (int i = 0; i < 8; ++i) {
    for (int j = 0; j < 8; ++j)
      out[i * 8 + j] = hex[(h[i] >> ((7 - j) * 4)) & 0xfu];
  }
  out[64] = '\0';
}

/* ---- Helpers ---- */

static char *sb_find_in_path(const char *prog) {
  if (strchr(prog, '/'))
    return access(prog, X_OK) == 0 ? bind_strdup(prog) : NULL;
  const char *path = getenv("PATH");
  if (!path) path = "/usr/bin:/bin";
  const char *p = path;
  while (*p) {
    const char *colon = strchr(p, ':');
    size_t len = colon ? (size_t)(colon - p) : strlen(p);
    if (len > 0) {
      BindBuf cand;
      bind_buf_init(&cand);
      bind_buf_append(&cand, p, len);
      bind_buf_push(&cand, '/');
      bind_buf_puts(&cand, prog);
      if (access(cand.data, X_OK) == 0) return bind_buf_take(&cand);
      bind_buf_free(&cand);
    }
    if (!colon) break;
    p = colon + 1;
  }
  return NULL;
}

static bool sb_is_dir(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void sb_remove_tree(const char *path) {
  DIR *d = opendir(path);
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      BindBuf child;
      bind_buf_init(&child);
      bind_buf_printf(&child, "%s/%s", path, e->d_name);
      struct stat st;
      if (lstat(child.data, &st) == 0 && S_ISDIR(st.st_mode))
        sb_remove_tree(child.data);
      else
        unlink(child.data);
      bind_buf_free(&child);
    }
    closedir(d);
    rmdir(path);
  } else {
    unlink(path);
  }
}

/* ---- libseccomp BPF policy export (via dlopen, fail-closed) ---- */

typedef void *(*sc_init_fn)(uint32_t);
typedef void (*sc_release_fn)(void *);
typedef int (*sc_resolve_fn)(const char *);
typedef int (*sc_add_array_fn)(void *, uint32_t, int, unsigned, const void *);
typedef int (*sc_export_bpf_fn)(void *, int);

static int sb_export_seccomp(bool compiling, bool allow_net, bool allow_run, char **err_out) {
  void *lib = dlopen("libseccomp.so.2", RTLD_LAZY);
  if (!lib) lib = dlopen("libseccomp.so", RTLD_LAZY);
  if (!lib) {
    *err_out = bind_strdup("libseccomp required; refusing unsandboxed execution");
    return -1;
  }
  sc_init_fn sc_init;
  sc_release_fn sc_release;
  sc_resolve_fn sc_resolve;
  sc_add_array_fn sc_add_array;
  sc_export_bpf_fn sc_export_bpf;
  *(void **)&sc_init = dlsym(lib, "seccomp_init");
  *(void **)&sc_release = dlsym(lib, "seccomp_release");
  *(void **)&sc_resolve = dlsym(lib, "seccomp_syscall_resolve_name");
  *(void **)&sc_add_array = dlsym(lib, "seccomp_rule_add_array");
  *(void **)&sc_export_bpf = dlsym(lib, "seccomp_export_bpf");
  if (!sc_init || !sc_release || !sc_resolve || !sc_add_array || !sc_export_bpf) {
    dlclose(lib);
    *err_out = bind_strdup("incomplete libseccomp symbols; refusing unsandboxed execution");
    return -1;
  }

  void *ctx = sc_init(0x7fff0000u); /* SCMP_ACT_ALLOW */
  if (!ctx) {
    dlclose(lib);
    *err_out = bind_strdup("cannot create seccomp policy");
    return -1;
  }

  static const char *const base_denied[] = {
      "socket", "socketpair", "ptrace", "process_vm_readv", "process_vm_writev",
      "mount", "umount2", "pivot_root", "unshare", "setns", "bpf",
      "keyctl", "add_key", "request_key", "perf_event_open", "userfaultfd",
      "io_uring_setup", "io_uring_enter", "io_uring_register", "reboot",
      "kexec_load", "kexec_file_load", "init_module", "finit_module",
      "delete_module", "open_by_handle_at", "personality", "memfd_create",
      "kcmp", "open_tree", "move_mount", "fsopen", "fsconfig", "fsmount",
      "fspick", "mount_setattr",
  };
  static const char *const run_denied[] = {"clone", "fork", "vfork"};

  int fd = -1;
  bool ok = true;
  for (size_t i = 0; i < sizeof(base_denied) / sizeof(*base_denied); ++i) {
    if (allow_net && (!strcmp(base_denied[i], "socket") || !strcmp(base_denied[i], "socketpair")))
      continue;
    int nr = sc_resolve(base_denied[i]);
    if (nr < 0) continue;
    if (sc_add_array(ctx, 0x00050000u | (uint32_t)EPERM, nr, 0, NULL) != 0) {
      ok = false;
      *err_out = bind_strdup("cannot restrict syscall");
      break;
    }
  }
  if (ok && !compiling && !allow_run) {
    for (size_t i = 0; i < sizeof(run_denied) / sizeof(*run_denied); ++i) {
      int nr = sc_resolve(run_denied[i]);
      if (nr < 0) continue;
      if (sc_add_array(ctx, 0x00050000u | (uint32_t)EPERM, nr, 0, NULL) != 0) {
        ok = false;
        *err_out = bind_strdup("cannot restrict process creation syscall");
        break;
      }
    }
  }
  if (ok) {
    int nr = sc_resolve("clone3");
    if (nr >= 0 && sc_add_array(ctx, 0x00050000u | (uint32_t)ENOSYS, nr, 0, NULL) != 0) {
      ok = false;
      *err_out = bind_strdup("cannot restrict clone3");
    }
  }
  if (ok) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    BindBuf tmpl;
    bind_buf_init(&tmpl);
    bind_buf_printf(&tmpl, "%s/dyn-seccomp-XXXXXX", tmp);
    fd = mkstemp(tmpl.data);
    if (fd >= 0) unlink(tmpl.data);
    bind_buf_free(&tmpl);
    if (fd < 0 || sc_export_bpf(ctx, fd) != 0 || lseek(fd, 0, SEEK_SET) != 0) {
      if (fd >= 0) close(fd);
      fd = -1;
      *err_out = bind_strdup("cannot export seccomp policy");
    }
  }
  sc_release(ctx);
  dlclose(lib);
  return fd;
}

static uint64_t sb_count_uid_tasks(void) {
  uid_t me = getuid();
  uint64_t existing = 0;
  DIR *proc = opendir("/proc");
  if (!proc) return 0;
  struct dirent *e;
  while ((e = readdir(proc)) != NULL) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    char ppath[300];
    snprintf(ppath, sizeof(ppath), "/proc/%s", e->d_name);
    struct stat st;
    if (stat(ppath, &st) != 0 || st.st_uid != me) continue;
    char tpath[300];
    snprintf(tpath, sizeof(tpath), "/proc/%s/task", e->d_name);
    DIR *td = opendir(tpath);
    if (!td) continue;
    struct dirent *te;
    while ((te = readdir(td)) != NULL) {
      if (te->d_name[0] >= '0' && te->d_name[0] <= '9') existing++;
    }
    closedir(td);
  }
  closedir(proc);
  return existing;
}

typedef struct {
  int exit_code;
  char *limit; /* NULL, "timeout", or "output-limit" */
  char *out;
  char *err;
} SbRunResult;

static void sb_run_result_free(SbRunResult *r) {
  free(r->limit);
  free(r->out);
  free(r->err);
  memset(r, 0, sizeof(*r));
}

static double sb_mono_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool sb_bounded(const BindStrList *base_cmd, const BindStrList *tail_cmd,
                       bool compiling, bool allow_net, bool allow_run,
                       int timeout_sec, uint64_t mem_mb, size_t output_limit,
                       SbRunResult *res, char **err_out) {
  memset(res, 0, sizeof(*res));
  int policy_fd = sb_export_seccomp(compiling, allow_net, allow_run, err_out);
  if (policy_fd < 0) return false;

  int out_pipe[2], err_pipe[2];
  if (pipe(out_pipe) != 0) {
    close(policy_fd);
    *err_out = bind_strdup("pipe failed");
    return false;
  }
  if (pipe(err_pipe) != 0) {
    close(out_pipe[0]); close(out_pipe[1]);
    close(policy_fd);
    *err_out = bind_strdup("pipe failed");
    return false;
  }

  /* Build argv: base_cmd + ["--seccomp", "<fd>", "--"] + tail_cmd */
  char fd_str[32];
  snprintf(fd_str, sizeof(fd_str), "%d", policy_fd);
  size_t argc = base_cmd->count + 3 + tail_cmd->count;
  char **argv = calloc(argc + 1, sizeof(*argv));
  size_t k = 0;
  for (size_t i = 0; i < base_cmd->count; ++i) argv[k++] = base_cmd->items[i];
  argv[k++] = "--seccomp";
  argv[k++] = fd_str;
  argv[k++] = "--";
  for (size_t i = 0; i < tail_cmd->count; ++i) argv[k++] = tail_cmd->items[i];

  uint64_t nproc_limit = sb_count_uid_tasks() + 64u;
  uint64_t eff_mb = mem_mb ? mem_mb : (uint64_t)(compiling ? 2048 : 256);
  uint64_t mem_bytes = eff_mb * 1024u * 1024u;
  uint64_t cpu_secs = (uint64_t)(timeout_sec > 0 ? timeout_sec : 1);

  pid_t pid = fork();
  if (pid < 0) {
    free(argv);
    close(out_pipe[0]); close(out_pipe[1]);
    close(err_pipe[0]); close(err_pipe[1]);
    close(policy_fd);
    *err_out = bind_strdup("fork failed");
    return false;
  }
  if (pid == 0) {
    setsid();
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[0]); close(out_pipe[1]);
    close(err_pipe[0]); close(err_pipe[1]);
    struct rlimit rl;
    rl.rlim_cur = rl.rlim_max = (rlim_t)mem_bytes; setrlimit(RLIMIT_AS, &rl);
    rl.rlim_cur = rl.rlim_max = (rlim_t)cpu_secs; setrlimit(RLIMIT_CPU, &rl);
    rl.rlim_cur = rl.rlim_max = (rlim_t)(32u * 1024u * 1024u); setrlimit(RLIMIT_FSIZE, &rl);
    rl.rlim_cur = rl.rlim_max = 128; setrlimit(RLIMIT_NOFILE, &rl);
    rl.rlim_cur = rl.rlim_max = 0; setrlimit(RLIMIT_CORE, &rl);
    rl.rlim_cur = rl.rlim_max = (rlim_t)nproc_limit; setrlimit(RLIMIT_NPROC, &rl);
    execvp(argv[0], argv);
    _exit(127);
  }

  free(argv);
  close(policy_fd);
  close(out_pipe[1]);
  close(err_pipe[1]);

  BindBuf cap_out, cap_err;
  bind_buf_init(&cap_out);
  bind_buf_init(&cap_err);
  double deadline = sb_mono_sec() + (double)timeout_sec;
  bool out_open = true, err_open = true;
  const char *reason = NULL;

  while (out_open || err_open) {
    double rem_sec = deadline - sb_mono_sec();
    if (rem_sec <= 0.0) {
      reason = "timeout";
      break;
    }
    struct pollfd pfds[2];
    nfds_t nfds = 0;
    int out_idx = -1, err_idx = -1;
    if (out_open) { out_idx = (int)nfds; pfds[nfds++] = (struct pollfd){out_pipe[0], POLLIN, 0}; }
    if (err_open) { err_idx = (int)nfds; pfds[nfds++] = (struct pollfd){err_pipe[0], POLLIN, 0}; }
    int ms = (int)(rem_sec * 1000.0);
    if (ms > 100) ms = 100;
    if (ms < 1) ms = 1;
    int pr = poll(pfds, nfds, ms);
    if (pr < 0 && errno == EINTR) continue;
    if (pr <= 0) continue;

    for (int which = 0; which < 2; ++which) {
      int idx = which == 0 ? out_idx : err_idx;
      if (idx < 0 || !(pfds[idx].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      int fd = which == 0 ? out_pipe[0] : err_pipe[0];
      char buf[8192];
      ssize_t n = read(fd, buf, sizeof(buf));
      if (n <= 0) {
        if (which == 0) out_open = false;
        else err_open = false;
        continue;
      }
      size_t used = cap_out.len + cap_err.len;
      size_t avail = used < output_limit ? output_limit - used : 0;
      size_t take = (size_t)n < avail ? (size_t)n : avail;
      if (take > 0) bind_buf_append(which == 0 ? &cap_out : &cap_err, buf, take);
      if ((size_t)n > avail) {
        reason = "output-limit";
        break;
      }
    }
    if (reason) break;
  }

  int status = 0;
  if (reason || waitpid(pid, &status, WNOHANG) == 0) {
    kill(-pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  }
  close(out_pipe[0]);
  close(err_pipe[0]);

  res->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
  res->limit = reason ? bind_strdup(reason) : NULL;
  res->out = bind_buf_take(&cap_out);
  res->err = bind_buf_take(&cap_err);
  return true;
}

static bool sb_build_base(BindStrList *cmd, const char *bwrap, const char *work,
                          const BindStrList *reads, const BindStrList *writes,
                          const BindStrList *envs, const BindStrList *runs,
                          bool allow_net, bool mount_work, char **err_out) {
  static const char *const prefix[] = {
      "--unshare-all", "--die-with-parent", "--new-session", "--cap-drop", "ALL",
      "--clearenv", "--setenv", "PATH", "/cap/bin:/usr/bin:/bin", "--setenv", "HOME", "/tmp",
      "--ro-bind", "/usr", "/usr", "--proc", "/proc", "--dev", "/dev",
      "--size", "67108864", "--tmpfs", "/tmp",
  };
  bind_strlist_push(cmd, bwrap);
  for (size_t i = 0; i < sizeof(prefix) / sizeof(*prefix); ++i)
    bind_strlist_push(cmd, prefix[i]);
  if (allow_net) {
    bind_strlist_push(cmd, "--share-net");
    if (access("/etc/resolv.conf", R_OK) == 0) {
      bind_strlist_push(cmd, "--ro-bind");
      bind_strlist_push(cmd, "/etc/resolv.conf");
      bind_strlist_push(cmd, "/etc/resolv.conf");
    }
  }
  if (envs) {
    for (size_t i = 0; i < envs->count; ++i) {
      const char *val = getenv(envs->items[i]);
      if (val) {
        bind_strlist_push(cmd, "--setenv");
        bind_strlist_push(cmd, envs->items[i]);
        bind_strlist_push(cmd, val);
      }
    }
  }
  if (runs) {
    for (size_t i = 0; i < runs->count; ++i) {
      char *bin = sb_find_in_path(runs->items[i]);
      if (!bin) {
        *err_out = bind_strdup("allowed --run binary not found in PATH");
        return false;
      }
      const char *base = strrchr(bin, '/');
      base = base ? base + 1 : bin;
      BindBuf dst;
      bind_buf_init(&dst);
      bind_buf_printf(&dst, "/cap/bin/%s", base);
      bind_strlist_push(cmd, "--ro-bind");
      bind_strlist_push_owned(cmd, bin);
      bind_strlist_push_owned(cmd, bind_buf_take(&dst));
    }
  }
  if (mount_work) {
    bind_strlist_push(cmd, "--bind");
    bind_strlist_push(cmd, work);
    bind_strlist_push(cmd, "/work");
  } else {
    bind_strlist_push(cmd, "--size");
    bind_strlist_push(cmd, "67108864");
    bind_strlist_push(cmd, "--tmpfs");
    bind_strlist_push(cmd, "/work");
  }
  bind_strlist_push(cmd, "--chdir");
  bind_strlist_push(cmd, "/work");

  static const char *const sysdirs[] = {"/bin", "/lib", "/lib64"};
  for (size_t i = 0; i < sizeof(sysdirs) / sizeof(*sysdirs); ++i) {
    struct stat lst;
    if (lstat(sysdirs[i], &lst) != 0) continue;
    if (S_ISLNK(lst.st_mode)) {
      char target[4096];
      ssize_t n = readlink(sysdirs[i], target, sizeof(target) - 1);
      if (n > 0) {
        target[n] = '\0';
        bind_strlist_push(cmd, "--symlink");
        bind_strlist_push(cmd, target);
        bind_strlist_push(cmd, sysdirs[i]);
      }
    } else {
      bind_strlist_push(cmd, "--ro-bind");
      bind_strlist_push(cmd, sysdirs[i]);
      bind_strlist_push(cmd, sysdirs[i]);
    }
  }
  if (access("/etc/ld.so.cache", F_OK) == 0) {
    bind_strlist_push(cmd, "--ro-bind");
    bind_strlist_push(cmd, "/etc/ld.so.cache");
    bind_strlist_push(cmd, "/etc/ld.so.cache");
  }
  for (int rw = 0; rw < 2; ++rw) {
    const BindStrList *list = rw == 0 ? reads : writes;
    const char *flag = rw == 0 ? "--ro-bind" : "--bind";
    const char *kind = rw == 0 ? "read" : "write";
    for (size_t i = 0; i < list->count; ++i) {
      char *res = realpath(list->items[i], NULL);
      if (!res || !sb_is_dir(res)) {
        free(res);
        *err_out = bind_strdup("capability mount must be a directory");
        return false;
      }
      BindBuf dest;
      bind_buf_init(&dest);
      bind_buf_printf(&dest, "/cap/%s/%zu", kind, i);
      bind_strlist_push(cmd, flag);
      bind_strlist_push_owned(cmd, res);
      bind_strlist_push_owned(cmd, bind_buf_take(&dest));
    }
  }
  return true;
}

static void sb_append_result_json(BindBuf *b, const SbRunResult *r) {
  bind_buf_printf(b, "{\n    \"exit_code\": %d,\n    \"limit\": ", r->exit_code);
  if (r->limit) bind_json_escape(b, r->limit);
  else bind_buf_puts(b, "null");
  bind_buf_puts(b, ",\n    \"stdout\": ");
  bind_json_escape(b, r->out ? r->out : "");
  bind_buf_puts(b, ",\n    \"stderr\": ");
  bind_json_escape(b, r->err ? r->err : "");
  bind_buf_puts(b, "\n  }");
}

int dyn_sandbox_command(int argc, char **argv) {
  const char *source_path = NULL;
  const char *dyn_arg = NULL;
  const char *sdk_arg = NULL;
  const char *runtimes_arg = NULL;
  BindStrList reads = {0}, writes = {0}, envs = {0}, runs = {0};
  bool allow_net = false;
  bool check_only = false;
  bool fmt_only = false;
  uint64_t max_mem_mb = 256;
  int max_time_sec = 3;
  int exit_code = 2;

  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help("sandbox");
      exit_code = 0;
      goto done;
    }
    if (!strcmp(a, "--dyn")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --dyn requires a value\n"); goto done; }
      dyn_arg = argv[i];
    } else if (!strcmp(a, "--sdk")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --sdk requires a value\n"); goto done; }
      sdk_arg = argv[i];
    } else if (!strcmp(a, "--runtimes")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --runtimes requires a value\n"); goto done; }
      runtimes_arg = argv[i];
    } else if (!strcmp(a, "--read")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --read requires a directory\n"); goto done; }
      bind_strlist_push(&reads, argv[i]);
    } else if (!strcmp(a, "--write")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --write requires a directory\n"); goto done; }
      bind_strlist_push(&writes, argv[i]);
    } else if (!strcmp(a, "--net")) {
      allow_net = true;
    } else if (!strcmp(a, "--check")) {
      check_only = true;
    } else if (!strcmp(a, "--fmt")) {
      fmt_only = true;
    } else if (!strcmp(a, "--env")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --env requires a variable name\n"); goto done; }
      bind_strlist_push(&envs, argv[i]);
    } else if (!strcmp(a, "--run")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --run requires a binary name or path\n"); goto done; }
      bind_strlist_push(&runs, argv[i]);
    } else if (!strcmp(a, "--max-mem")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --max-mem requires megabytes\n"); goto done; }
      unsigned long long v = strtoull(argv[i], NULL, 10);
      if (v < 16 || v > 65536) { fprintf(stderr, "dyn sandbox: --max-mem must be 16..65536 MB\n"); goto done; }
      max_mem_mb = (uint64_t)v;
    } else if (!strcmp(a, "--max-time")) {
      if (++i >= argc) { fprintf(stderr, "dyn sandbox: --max-time requires seconds\n"); goto done; }
      long v = strtol(argv[i], NULL, 10);
      if (v < 1 || v > 3600) { fprintf(stderr, "dyn sandbox: --max-time must be 1..3600 seconds\n"); goto done; }
      max_time_sec = (int)v;
    } else if (a[0] == '-') {
      fprintf(stderr, "dyn sandbox: unknown option '%s'\n", a);
      goto done;
    } else if (!source_path) {
      source_path = a;
    } else {
      fprintf(stderr, "dyn sandbox: unexpected argument '%s'\n", a);
      goto done;
    }
  }
  if (!source_path) {
    fprintf(stderr, "dyn sandbox: missing source file\n");
    dyn_cli_help("sandbox");
    goto done;
  }
  if (check_only && fmt_only) {
    fprintf(stderr, "dyn sandbox: --check and --fmt cannot be combined\n");
    goto done;
  }

  char *bwrap = sb_find_in_path("bwrap");
  if (!bwrap) {
    fprintf(stderr, "error: bubblewrap required; refusing unsandboxed execution\n");
    goto done;
  }

  size_t src_len = 0;
  char *source = bind_read_file(source_path, &src_len);
  if (!source) {
    fprintf(stderr, "error: cannot read '%s': %s\n", source_path, strerror(errno));
    free(bwrap);
    goto done;
  }

  /* Resolve compiler executable, SDK, and runtimes directory. */
  char self_exe[4096];
  const char *dyn_path = dyn_arg;
  if (!dyn_path) {
    const char *env_dyn = getenv("DYN");
    if (env_dyn && *env_dyn) dyn_path = env_dyn;
    else {
      ssize_t n = dyn_host_executable(self_exe, sizeof(self_exe) - 1);
      if (n > 0 && n < (ssize_t)sizeof(self_exe) - 1) {
        self_exe[n] = '\0';
        dyn_path = self_exe;
      } else {
        dyn_path = argv[0];
      }
    }
  }
  char *dyn_resolved = realpath(dyn_path, NULL);
  if (!dyn_resolved) {
    fprintf(stderr, "error: cannot resolve compiler '%s'\n", dyn_path);
    free(source);
    free(bwrap);
    goto done;
  }

  char *dyn_dir = bind_strdup(dyn_resolved);
  char *slash = strrchr(dyn_dir, '/');
  if (slash) *slash = '\0';

  char *sdk_resolved = NULL;
  if (sdk_arg) {
    sdk_resolved = realpath(sdk_arg, NULL);
  } else {
    const char *env_sdk = getenv("DYN_SDK");
    if (env_sdk && *env_sdk) sdk_resolved = realpath(env_sdk, NULL);
    if (!sdk_resolved) {
      BindBuf c1, c2;
      bind_buf_init(&c1); bind_buf_printf(&c1, "%s/../share/dyn", dyn_dir);
      bind_buf_init(&c2); bind_buf_printf(&c2, "%s/..", dyn_dir);
      if (sb_is_dir(c1.data)) sdk_resolved = realpath(c1.data, NULL);
      else if (sb_is_dir(c2.data)) sdk_resolved = realpath(c2.data, NULL);
      bind_buf_free(&c1); bind_buf_free(&c2);
    }
  }
  char *rt_resolved = NULL;
  if (runtimes_arg) {
    rt_resolved = realpath(runtimes_arg, NULL);
  } else {
    BindBuf c1;
    bind_buf_init(&c1); bind_buf_printf(&c1, "%s/../lib/dyn", dyn_dir);
    if (sb_is_dir(c1.data)) rt_resolved = realpath(c1.data, NULL);
    else rt_resolved = bind_strdup(dyn_dir);
    bind_buf_free(&c1);
  }
  free(dyn_dir);

  if (!sdk_resolved || !rt_resolved) {
    fprintf(stderr, "error: cannot resolve SDK or runtime directory\n");
    free(sdk_resolved); free(rt_resolved);
    free(dyn_resolved); free(source); free(bwrap);
    goto done;
  }

  size_t dyn_bytes_len = 0;
  char *dyn_bytes = bind_read_file(dyn_resolved, &dyn_bytes_len);
  char src_sha[65], cmp_sha[65];
  sb_sha256_hex((const uint8_t *)source, src_len, src_sha);
  if (dyn_bytes) {
    sb_sha256_hex((const uint8_t *)dyn_bytes, dyn_bytes_len, cmp_sha);
    free(dyn_bytes);
  } else {
    memset(cmp_sha, '0', 64);
    cmp_sha[64] = '\0';
  }

  const char *tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  BindBuf work_tmpl;
  bind_buf_init(&work_tmpl);
  bind_buf_printf(&work_tmpl, "%s/dyn-isolated-XXXXXX", tmp);
  char *work = mkdtemp(work_tmpl.data);
  if (!work) {
    fprintf(stderr, "error: cannot create temporary sandbox directory\n");
    bind_buf_free(&work_tmpl);
    free(sdk_resolved); free(rt_resolved); free(dyn_resolved); free(source); free(bwrap);
    goto done;
  }

  BindBuf in_dir, in_main, out_prog;
  bind_buf_init(&in_dir); bind_buf_printf(&in_dir, "%s/input", work);
  bind_buf_init(&in_main); bind_buf_printf(&in_main, "%s/input/main.dyn", work);
  bind_buf_init(&out_prog); bind_buf_printf(&out_prog, "%s/program", work);
  if (mkdir(in_dir.data, 0700) != 0 || !bind_write_file(in_main.data, source, src_len)) {
    fprintf(stderr, "error: failed to write sandbox input\n");
    sb_remove_tree(work);
    bind_buf_free(&work_tmpl); bind_buf_free(&in_dir); bind_buf_free(&in_main); bind_buf_free(&out_prog);
    free(sdk_resolved); free(rt_resolved); free(dyn_resolved); free(source); free(bwrap);
    goto done;
  }
  free(source);

  char *err_msg = NULL;
  BindStrList empty = {0};
  BindStrList comp_base = {0}, comp_tail = {0};
  if (!sb_build_base(&comp_base, bwrap, work, &empty, &empty, NULL, NULL, false, true, &err_msg)) {
    fprintf(stderr, "error: %s\n", err_msg ? err_msg : "sandbox setup failed");
    free(err_msg);
    goto cleanup_work;
  }

  /* Mount dynrt_*.o read-only under /tool/ */
  {
    DIR *d = opendir(rt_resolved);
    if (d) {
      struct dirent *e;
      while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n > 8 && !strncmp(e->d_name, "dynrt_", 6) && !strcmp(e->d_name + n - 2, ".o")) {
          BindBuf srcp, dstp;
          bind_buf_init(&srcp); bind_buf_printf(&srcp, "%s/%s", rt_resolved, e->d_name);
          bind_buf_init(&dstp); bind_buf_printf(&dstp, "/tool/%s", e->d_name);
          bind_strlist_push(&comp_base, "--ro-bind");
          bind_strlist_push_owned(&comp_base, bind_buf_take(&srcp));
          bind_strlist_push_owned(&comp_base, bind_buf_take(&dstp));
        }
      }
      closedir(d);
    }
  }

  /* Mount SDK layers read-only under /sdk */
  {
    BindBuf std_sub;
    bind_buf_init(&std_sub); bind_buf_printf(&std_sub, "%s/std", sdk_resolved);
    if (sb_is_dir(std_sub.data)) {
      static const char *const layers[] = {"core", "std", "vendor"};
      for (size_t i = 0; i < 3; ++i) {
        BindBuf lsrc, ldst;
        bind_buf_init(&lsrc); bind_buf_printf(&lsrc, "%s/%s", sdk_resolved, layers[i]);
        bind_buf_init(&ldst); bind_buf_printf(&ldst, "/sdk/%s", layers[i]);
        if (sb_is_dir(lsrc.data)) {
          bind_strlist_push(&comp_base, "--ro-bind");
          bind_strlist_push_owned(&comp_base, bind_buf_take(&lsrc));
          bind_strlist_push_owned(&comp_base, bind_buf_take(&ldst));
        } else {
          bind_buf_free(&lsrc); bind_buf_free(&ldst);
        }
      }
    } else {
      bind_strlist_push(&comp_base, "--ro-bind");
      bind_strlist_push(&comp_base, sdk_resolved);
      bind_strlist_push(&comp_base, "/sdk/std");
    }
    bind_buf_free(&std_sub);
  }

  bind_strlist_push(&comp_base, "--ro-bind");
  bind_strlist_push(&comp_base, dyn_resolved);
  bind_strlist_push(&comp_base, "/tool/dyn");
  bind_strlist_push(&comp_base, "--setenv"); bind_strlist_push(&comp_base, "DYN_SDK"); bind_strlist_push(&comp_base, "/sdk");
  bind_strlist_push(&comp_base, "--setenv"); bind_strlist_push(&comp_base, "DYN_CACHE_DIR"); bind_strlist_push(&comp_base, "/tmp/cache");

  if (fmt_only) {
    static const char *const fmt_args[] = {
        "/tool/dyn", "fmt", "/work/input/main.dyn",
    };
    for (size_t i = 0; i < sizeof(fmt_args) / sizeof(*fmt_args); ++i)
      bind_strlist_push(&comp_tail, fmt_args[i]);
  } else if (check_only) {
    static const char *const check_args[] = {
        "/tool/dyn", "check", "/work/input", "--jobs", "1", "--no-cache",
        "--quiet", "--diagnostics", "json",
    };
    for (size_t i = 0; i < sizeof(check_args) / sizeof(*check_args); ++i)
      bind_strlist_push(&comp_tail, check_args[i]);
  } else {
    static const char *const build_args[] = {
        "/tool/dyn", "build", "/work/input", "--jobs", "1", "--no-cache",
        "--quiet", "--diagnostics", "json", "--output", "/work/program",
    };
    for (size_t i = 0; i < sizeof(build_args) / sizeof(*build_args); ++i)
      bind_strlist_push(&comp_tail, build_args[i]);
  }

  SbRunResult comp_res = {0}, run_res = {0};
  bool has_run = false;
  if (!sb_bounded(&comp_base, &comp_tail, true, false, false, 20, 2048, 65536, &comp_res, &err_msg)) {
    fprintf(stderr, "error: %s\n", err_msg ? err_msg : "sandbox compile failed");
    free(err_msg);
    goto cleanup_work;
  }

  char *formatted_text = NULL;
  if (fmt_only && comp_res.exit_code == 0 && !comp_res.limit) {
    size_t fmt_len = 0;
    formatted_text = bind_read_file(in_main.data, &fmt_len);
  }

  if (!check_only && !fmt_only && comp_res.exit_code == 0 && !comp_res.limit) {
    BindStrList run_base = {0}, run_tail = {0};
    if (!sb_build_base(&run_base, bwrap, work, &reads, &writes, &envs, &runs, allow_net, false, &err_msg)) {
      fprintf(stderr, "error: %s\n", err_msg ? err_msg : "sandbox run setup failed");
      free(err_msg);
      bind_strlist_free(&run_base);
      sb_run_result_free(&comp_res);
      goto cleanup_work;
    }
    bind_strlist_push(&run_base, "--ro-bind");
    bind_strlist_push(&run_base, out_prog.data);
    bind_strlist_push(&run_base, "/work/program");
    bind_strlist_push(&run_tail, "/work/program");
    if (!sb_bounded(&run_base, &run_tail, false, allow_net, runs.count > 0,
                    max_time_sec, max_mem_mb, 65536, &run_res, &err_msg)) {
      fprintf(stderr, "error: %s\n", err_msg ? err_msg : "sandbox run failed");
      free(err_msg);
      bind_strlist_free(&run_base);
      bind_strlist_free(&run_tail);
      sb_run_result_free(&comp_res);
      goto cleanup_work;
    }
    has_run = true;
    bind_strlist_free(&run_base);
    bind_strlist_free(&run_tail);
  }

  BindBuf report;
  bind_buf_init(&report);
  bind_buf_printf(&report, "{\n  \"schema\": 1,\n  \"source_sha256\": \"%s\",\n  \"compiler_sha256\": \"%s\",\n  \"compile\": ",
                  src_sha, cmp_sha);
  sb_append_result_json(&report, &comp_res);
  bind_buf_puts(&report, ",\n  \"run\": ");
  if (has_run) sb_append_result_json(&report, &run_res);
  else bind_buf_puts(&report, "null");
  if (fmt_only) {
    bind_buf_puts(&report, ",\n  \"formatted\": ");
    if (formatted_text) bind_json_escape(&report, formatted_text);
    else bind_buf_puts(&report, "null");
  }
  bind_buf_puts(&report, "\n}\n");
  fwrite(report.data, 1, report.len, stdout);
  bind_buf_free(&report);
  free(formatted_text);

  if (check_only || fmt_only)
    exit_code = (comp_res.exit_code == 0 && !comp_res.limit) ? 0 : 1;
  else
    exit_code = (has_run && run_res.exit_code == 0 && !run_res.limit) ? 0 : 1;
  sb_run_result_free(&comp_res);
  sb_run_result_free(&run_res);

cleanup_work:
  bind_strlist_free(&comp_base);
  bind_strlist_free(&comp_tail);
  sb_remove_tree(work);
  bind_buf_free(&work_tmpl);
  bind_buf_free(&in_dir);
  bind_buf_free(&in_main);
  bind_buf_free(&out_prog);
  free(sdk_resolved);
  free(rt_resolved);
  free(dyn_resolved);
  free(bwrap);
done:
  bind_strlist_free(&reads);
  bind_strlist_free(&writes);
  bind_strlist_free(&envs);
  bind_strlist_free(&runs);
  return exit_code;
}

#else

int dyn_sandbox_command(int argc, char **argv) {
  for (int i = 2; i < argc; ++i) {
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      dyn_cli_help("sandbox");
      return 0;
    }
  }
  fprintf(stderr, "error: dyn sandbox requires Linux with bubblewrap and libseccomp; refusing unsandboxed execution\n");
  return 2;
}

#endif
