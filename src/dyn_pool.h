#ifndef DYN_POOL_H
#define DYN_POOL_H

#include <stddef.h>

/* Runs fn(arg, worker_id, worker_count) across up to `workers` threads:
   worker_id 0 runs on the calling thread; 1..worker_count-1 run on persistent
   pooled worker threads. When the pool is already busy (reentrant or
   concurrent call), or on Windows, runs fn(arg, 0, 1) on the calling thread. */
typedef void (*DynPoolFn)(void *arg, unsigned worker_id, unsigned worker_count);

unsigned dyn_pool_online(void);
void dyn_pool_run(DynPoolFn fn, void *arg, unsigned workers);

#endif
