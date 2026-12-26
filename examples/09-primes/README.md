# 09 · primes

Count the primes below a limit, on as many threads as you like.

```sh
dyn run examples/09-primes --release -- 10000000 8
```

Each worker reports its share on standard error; the total goes to standard
output.

## What it teaches

- **Safe threads with `Send` / `Sync`.** `thread.scope_spawn(&scope, work, job, thread.SpawnOptions{})` starts `work` on a new thread with its own stack, moving the `Send` `WorkerJob` by value and sharing only the `Sync` `Shared` struct (atomic block counter + result channel).
- **Who owns what.** Each worker owns its own sieve scratch buffer and local counts, and sends one `WorkerResult` over `sync.Channel<WorkerResult>` when done. `thread.scope_join(&scope)` joins every worker before `main` exits.
- **Atomics.** The one shared value is `Shared.next_block`.
  `atomic.fetch_add_u64` (from `core/sync/atomic`) takes the next block in
  one indivisible step, so no two workers ever count the same numbers, and a
  fast worker simply takes more blocks. Every atomic operation names its
  memory ordering. `atomic.Relaxed` is enough here: the counter only hands
  out numbers, and `thread.join` already makes each worker's counts visible
  to `main`. Use `atomic.SeqCst` when unsure.
- **Sizing a pool.** `thread.cpu_count()` is the number of CPUs this process
  may run on. The default uses all of them.
- **Release builds.** Compare `dyn run examples/09-primes -- 10000000` with
  the same command and `--release`. Debug builds check every addition and
  multiplication for overflow; release builds do not, and optimize.

## Exercises

1. Make each worker also find the longest gap between consecutive primes in
   its blocks. How do you combine gaps that span two blocks?
2. Replace trial division with a segmented sieve: each block marks the
   multiples of small primes in a `[BlockSize]bool` on the worker's stack.
3. Print progress while the workers run by having main read an atomic
   counter of finished blocks with `atomic.load_u64`.
