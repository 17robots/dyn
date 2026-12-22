#define _POSIX_C_SOURCE 200809L
#include "dyn_pool.h"

#ifdef _WIN32
unsigned dyn_pool_online(void) { return 1; }
void dyn_pool_run(DynPoolFn fn, void *arg, unsigned workers) {
  (void)workers;
  if (fn) fn(arg, 0, 1);
}
#else
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define DYN_POOL_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define DYN_POOL_SANITIZED 1
#endif
#endif
#ifndef DYN_POOL_SANITIZED
#define DYN_POOL_SANITIZED 0
#endif

enum { DYN_POOL_MAX_WORKERS = 17 };

typedef struct {
  unsigned id;
} PoolSlot;

static struct {
  pthread_mutex_t lock;
  pthread_cond_t wake;
  pthread_cond_t done;
  pthread_t threads[DYN_POOL_MAX_WORKERS];
  PoolSlot slots[DYN_POOL_MAX_WORKERS];
  unsigned spawned;
  bool initialized;
  bool shutting_down;
  uint64_t generation;
  DynPoolFn fn;
  void *arg;
  unsigned active_workers; /* total workers including caller (0) */
  atomic_uint remaining;
  atomic_flag busy;
} pool = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .wake = PTHREAD_COND_INITIALIZER,
    .done = PTHREAD_COND_INITIALIZER,
    .busy = ATOMIC_FLAG_INIT,
};

unsigned dyn_pool_online(void) {
  static _Atomic unsigned cached = 0;
  unsigned v = atomic_load_explicit(&cached, memory_order_relaxed);
  if (v) return v;
  long online = sysconf(_SC_NPROCESSORS_ONLN);
  v = online > 1 ? (unsigned)online : 1;
  if (v > 12) v = 12;
  atomic_store_explicit(&cached, v, memory_order_relaxed);
  return v;
}

#if DYN_POOL_SANITIZED
static void pool_shutdown(void) {
  pthread_mutex_lock(&pool.lock);
  if (pool.shutting_down || !pool.spawned) {
    pthread_mutex_unlock(&pool.lock);
    return;
  }
  pool.shutting_down = true;
  ++pool.generation;
  unsigned count = pool.spawned;
  pthread_cond_broadcast(&pool.wake);
  pthread_mutex_unlock(&pool.lock);
  for (unsigned i = 0; i < count; ++i)
    pthread_join(pool.threads[i], NULL);
  pool.spawned = 0;
}
#endif

static void pool_after_fork(void) {
  pthread_mutex_init(&pool.lock, NULL);
  pthread_cond_init(&pool.wake, NULL);
  pthread_cond_init(&pool.done, NULL);
  pool.spawned = 0;
  pool.shutting_down = false;
  pool.generation = 0;
  pool.fn = NULL;
  pool.arg = NULL;
  pool.active_workers = 0;
  atomic_init(&pool.remaining, 0);
  atomic_flag_clear(&pool.busy);
}

static void *pool_worker(void *raw) {
  const PoolSlot *slot = raw;
  unsigned id = slot->id; /* 1 .. DYN_POOL_MAX_WORKERS - 1 */
  uint64_t seen = 0;
  for (;;) {
    pthread_mutex_lock(&pool.lock);
    while (!pool.shutting_down && pool.generation == seen)
      pthread_cond_wait(&pool.wake, &pool.lock);
    if (pool.shutting_down) {
      pthread_mutex_unlock(&pool.lock);
      return NULL;
    }
    seen = pool.generation;
    DynPoolFn fn = pool.fn;
    void *arg = pool.arg;
    unsigned total = pool.active_workers;
    pthread_mutex_unlock(&pool.lock);
    if (id < total) {
      fn(arg, id, total);
      if (atomic_fetch_sub_explicit(&pool.remaining, 1, memory_order_acq_rel) == 1) {
        pthread_mutex_lock(&pool.lock);
        pthread_cond_signal(&pool.done);
        pthread_mutex_unlock(&pool.lock);
      }
    }
  }
}

void dyn_pool_run(DynPoolFn fn, void *arg, unsigned workers) {
  if (!fn) return;
  if (workers <= 1) {
    fn(arg, 0, 1);
    return;
  }
  if (workers > DYN_POOL_MAX_WORKERS) workers = DYN_POOL_MAX_WORKERS;
  if (atomic_flag_test_and_set_explicit(&pool.busy, memory_order_acquire)) {
    fn(arg, 0, 1);
    return;
  }
  unsigned need_bg = workers - 1;
  pthread_mutex_lock(&pool.lock);
  if (!pool.initialized) {
    pool.initialized = true;
    pthread_atfork(NULL, NULL, pool_after_fork);
#if DYN_POOL_SANITIZED
    atexit(pool_shutdown);
#endif
  }
  if (pool.shutting_down) {
    pthread_mutex_unlock(&pool.lock);
    atomic_flag_clear_explicit(&pool.busy, memory_order_release);
    fn(arg, 0, 1);
    return;
  }
  while (pool.spawned < need_bg) {
    unsigned idx = pool.spawned;
    pool.slots[idx].id = idx + 1;
    if (pthread_create(&pool.threads[idx], NULL, pool_worker, &pool.slots[idx]))
      break;
    ++pool.spawned;
  }
  unsigned bg = need_bg <= pool.spawned ? need_bg : pool.spawned;
  unsigned total = bg + 1;
  if (!bg) {
    pthread_mutex_unlock(&pool.lock);
    atomic_flag_clear_explicit(&pool.busy, memory_order_release);
    fn(arg, 0, 1);
    return;
  }
  pool.fn = fn;
  pool.arg = arg;
  pool.active_workers = total;
  atomic_store_explicit(&pool.remaining, bg, memory_order_release);
  ++pool.generation;
  pthread_cond_broadcast(&pool.wake);
  pthread_mutex_unlock(&pool.lock);

  fn(arg, 0, total);

  if (atomic_load_explicit(&pool.remaining, memory_order_acquire) != 0) {
    pthread_mutex_lock(&pool.lock);
    while (atomic_load_explicit(&pool.remaining, memory_order_acquire) != 0)
      pthread_cond_wait(&pool.done, &pool.lock);
    pthread_mutex_unlock(&pool.lock);
  }
  atomic_flag_clear_explicit(&pool.busy, memory_order_release);
}
#endif
