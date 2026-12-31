#!/usr/bin/env python3
"""End-to-end tests (debug + --release) for:
- std/sync: wakeable CancelToken, WaitGroup, RwLock, Barrier, semaphore_acquire_timeout,
  Channel send_timeout/receive_timeout/send_cancel/receive_cancel
- std/event: sleep_cancel, wait_io_cancel, fiber_read, fiber_write
- core/net/grpc: Status codes, framing, timeout/status/method-path helpers
- core/observe: atomic Counter/Gauge/Histogram, Prometheus exposition, W3C traceparent, Span JSON
- core/log: structured JSON and logfmt logging with escaping
Plus bare-metal target checks (riscv64-none, riscv32-none, thumbv7em-none) and std-lint.py.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())
if not Path(DYN).exists():
    DYN = str(Path(ROOT / 'build/dyn-release').resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

MAIN_SRC = r'''#file(raw)
use atomic "core/sync/atomic"
use fmt "core/fmt"
use io "core/io"
use log "core/log"
use observe "core/observe"
use grpc "core/net/grpc"
use sync "std/sync"
use thread "std/thread"
use time "std/time"
use event "std/event"
use net "std/net"
use socket "std/net/socket"
use console "std/console"
use fs "std/fs"
use parse "core/parse"

fn check(cond: bool, msg: str) {
  if !cond {
    #panic(msg)
  }
}

fn str_eq(a: str, b: str) bool {
  if a.len != b.len { return false }
  for i in 0..a.len {
    if a[i] != b[i] { return false }
  }
  return true
}

fn str_contains(hay: str, needle: str) bool {
  if needle.len == 0 { return true }
  if needle.len > hay.len { return false }
  for i in 0..(hay.len - needle.len + 1) {
    matched := true
    for j in 0..needle.len {
      if hay[i + j] != needle[j] {
        matched = false
        break
      }
    }
    if matched { return true }
  }
  return false
}

// ===========================================================================
// 1. std/sync tests
// ===========================================================================

struct CancelWakeCtx {
  tok: *sync.CancelToken,
  delay_ns: i64,
}

fn cancel_after_delay(ctx: *CancelWakeCtx) {
  time.sleep(ctx.delay_ns)
  sync.cancel(ctx.tok)
}

struct WgWorkerCtx {
  wg: *sync.WaitGroup,
  counter: *observe.Counter,
}

fn wg_worker(ctx: *WgWorkerCtx) {
  time.sleep(5 * time.Millisecond)
  _ = observe.counter_add(ctx.counter, 10)
  sync.wg_done(ctx.wg)
}

struct RwCtx {
  rw: *sync.RwLock,
  shared_a: *i64,
  shared_b: *i64,
  errors: *atomic.AtomicU64,
  writer: bool,
}

fn rw_worker(ctx: *RwCtx) {
  if ctx.writer {
    for i in 0..50 {
      sync.wlock(ctx.rw)
      ctx.shared_a.* += 1
      ctx.shared_b.* += 1
      sync.wunlock(ctx.rw)
    }
  } else {
    for i in 0..100 {
      sync.rlock(ctx.rw)
      a := ctx.shared_a.*
      b := ctx.shared_b.*
      if a != b {
        _ = atomic.fetch_add_u64(ctx.errors, 1, atomic.Relaxed)
      }
      sync.runlock(ctx.rw)
    }
  }
}

struct BarrierCtx {
  b: *sync.Barrier,
  leaders: *atomic.AtomicU64,
  phase_counts: *atomic.AtomicU64,
}

fn barrier_worker(ctx: *BarrierCtx) {
  for p in 0..3 {
    _ = atomic.fetch_add_u64(ctx.phase_counts, 1, atomic.AcqRel)
    if sync.barrier_wait(ctx.b) {
      _ = atomic.fetch_add_u64(ctx.leaders, 1, atomic.AcqRel)
    }
    // After barrier, at least 4 * (p + 1) increments must be visible.
    seen := atomic.load_u64(ctx.phase_counts, atomic.Acquire)
    check(seen >= #cast(u64, (p + 1) * 4), "barrier visibility failed")
    _ = sync.barrier_wait(ctx.b)
  }
}

struct SemPostCtx {
  sem: *sync.Semaphore,
  delay_ns: i64,
}

fn sem_poster(ctx: *SemPostCtx) {
  time.sleep(ctx.delay_ns)
  sync.semaphore_post(ctx.sem)
}

fn recv_timeout_is_wouldblock(ch: *const sync.Channel<i64>, ns: u64) bool {
  _ = sync.receive_timeout(ch, ns) catch err {
    case err {
      .WouldBlock => { return true }
      _ => { return false }
    }
  }
  return false
}

fn recv_cancel_is_interrupted(ch: *const sync.Channel<i64>, tok: *const sync.CancelToken) bool {
  _ = sync.receive_cancel(ch, tok) catch err {
    case err {
      .Interrupted => { return true }
      _ => { return false }
    }
  }
  return false
}

fn decode_frame_fails(data: []const u8) bool {
  _ = grpc.decode_frame(data) catch { return true }
  return false
}

fn parse_timeout_fails(s: str) bool {
  _ = grpc.parse_timeout_ns(s) catch { return true }
  return false
}

fn parse_status_fails(s: str) bool {
  _ = grpc.parse_status_header(s) catch { return true }
  return false
}

fn parse_tp_fails(s: str) bool {
  _ = observe.parse_traceparent(s) catch { return true }
  return false
}

fn test_sync() {
  region r {
    // --- Wakeable CancelToken ---
    tok := sync.cancel_token()
    check(!sync.is_cancelled(&tok), "fresh token should not be cancelled")
    check(!sync.wait_cancel_timeout(&tok, 10 * #cast(u64, time.Millisecond)), "wait_cancel_timeout should time out")

    // Child token inherits parent cancellation.
    child := sync.cancel_token_child(&tok)
    ctx := CancelWakeCtx{ tok: &tok, delay_ns: 15 * time.Millisecond }
    t0 := time.monotonic_now()
    th := thread.spawn_raw(#cast(fn(rawptr), cancel_after_delay), &ctx, thread.SpawnOptions{}) catch { #panic("spawn failed") }
    sync.wait_cancel(&tok)
    elapsed := time.elapsed(t0, time.monotonic_now())
    thread.join(th) catch { #panic("join failed") }
    check(sync.is_cancelled(&tok), "token should be cancelled after wake")
    check(sync.is_cancelled(&child), "child should observe parent cancel")
    check(elapsed < 500 * time.Millisecond, "wait_cancel took too long")

    // Reset + wait_cancel_timeout woken early.
    sync.reset_cancel(&tok)
    check(!sync.is_cancelled(&tok), "reset_cancel should clear flag")
    ctx2 := CancelWakeCtx{ tok: &tok, delay_ns: 15 * time.Millisecond }
    t1 := time.monotonic_now()
    th2 := thread.spawn_raw(#cast(fn(rawptr), cancel_after_delay), &ctx2, thread.SpawnOptions{}) catch { #panic("spawn failed") }
    woken := sync.wait_cancel_timeout(&tok, 2 * #cast(u64, time.Second))
    elapsed2 := time.elapsed(t1, time.monotonic_now())
    thread.join(th2) catch { #panic("join failed") }
    check(woken, "wait_cancel_timeout should return true on cancel")
    check(elapsed2 < 500 * time.Millisecond, "wait_cancel_timeout did not wake promptly")

    // Deadline token expires automatically.
    dtok := sync.cancel_token_with_timeout(15 * time.Millisecond)
    check(sync.wait_cancel_timeout(&dtok, #cast(u64, time.Second)), "deadline token should expire")
    check(sync.is_cancelled(&dtok), "deadline token should report cancelled")

    // --- WaitGroup ---
    wg := sync.wait_group()
    cnt := observe.counter()
    sync.wg_add(&wg, 4)
    check(!sync.wg_wait_timeout(&wg, 5 * #cast(u64, time.Millisecond)), "wg_wait_timeout should return false before done")
    wctx := WgWorkerCtx{ wg: &wg, counter: &cnt }
    threads: [4]*thread.Thread
    for i in 0..4 {
      threads[i] = thread.spawn_raw(#cast(fn(rawptr), wg_worker), &wctx, thread.SpawnOptions{}) catch { #panic("spawn wg") }
    }
    sync.wg_wait(&wg)
    for i in 0..4 {
      thread.join(threads[i]) catch { #panic("join wg") }
    }
    check(observe.counter_get(&cnt) == 40, "wg workers count mismatch")
    check(sync.wg_wait_timeout(&wg, 1000), "wg_wait_timeout should return true when 0")

    // --- RwLock ---
    rw := sync.rwlock()
    check(sync.try_rlock(&rw), "try_rlock 1")
    check(sync.try_rlock(&rw), "try_rlock 2 concurrent")
    check(!sync.try_wlock(&rw), "try_wlock must fail with readers")
    sync.runlock(&rw)
    sync.runlock(&rw)
    check(sync.try_wlock(&rw), "try_wlock after readers unlocked")
    check(!sync.try_rlock(&rw), "try_rlock must fail with writer")
    check(!sync.try_wlock(&rw), "try_wlock must fail with writer")
    sync.wunlock(&rw)

    shared_a: i64 = 0
    shared_b: i64 = 0
    rw_errs := atomic.atomic_u64(0)
    w_ctx := RwCtx{ rw: &rw, shared_a: &shared_a, shared_b: &shared_b, errors: &rw_errs, writer: true }
    r_ctx := RwCtx{ rw: &rw, shared_a: &shared_a, shared_b: &shared_b, errors: &rw_errs, writer: false }
    rw_threads: [4]*thread.Thread
    rw_threads[0] = thread.spawn_raw(#cast(fn(rawptr), rw_worker), &w_ctx, thread.SpawnOptions{}) catch { #panic("rw w0") }
    rw_threads[1] = thread.spawn_raw(#cast(fn(rawptr), rw_worker), &w_ctx, thread.SpawnOptions{}) catch { #panic("rw w1") }
    rw_threads[2] = thread.spawn_raw(#cast(fn(rawptr), rw_worker), &r_ctx, thread.SpawnOptions{}) catch { #panic("rw r0") }
    rw_threads[3] = thread.spawn_raw(#cast(fn(rawptr), rw_worker), &r_ctx, thread.SpawnOptions{}) catch { #panic("rw r1") }
    for i in 0..4 {
      thread.join(rw_threads[i]) catch { #panic("rw join") }
    }
    check(shared_a == 100 && shared_b == 100, "rwlock final writer total")
    check(atomic.load_u64(&rw_errs, atomic.Acquire) == 0, "rwlock torn read detected")

    // --- Barrier ---
    bar := sync.barrier(4)
    leaders := atomic.atomic_u64(0)
    phase_counts := atomic.atomic_u64(0)
    bctx := BarrierCtx{ b: &bar, leaders: &leaders, phase_counts: &phase_counts }
    b_threads: [4]*thread.Thread
    for i in 0..4 {
      b_threads[i] = thread.spawn_raw(#cast(fn(rawptr), barrier_worker), &bctx, thread.SpawnOptions{}) catch { #panic("bar spawn") }
    }
    for i in 0..4 {
      thread.join(b_threads[i]) catch { #panic("bar join") }
    }
    check(atomic.load_u64(&leaders, atomic.Acquire) == 3, "expected exactly 1 leader per generation")
    check(atomic.load_u64(&phase_counts, atomic.Acquire) == 12, "barrier phase count mismatch")

    // --- semaphore_acquire_timeout ---
    sem := sync.semaphore(0)
    check(!sync.semaphore_acquire_timeout(&sem, 10 * #cast(u64, time.Millisecond)), "sem should time out")
    sctx := SemPostCtx{ sem: &sem, delay_ns: 15 * time.Millisecond }
    sth := thread.spawn_raw(#cast(fn(rawptr), sem_poster), &sctx, thread.SpawnOptions{}) catch { #panic("sem spawn") }
    check(sync.semaphore_acquire_timeout(&sem, #cast(u64, time.Second)), "sem should acquire after post")
    thread.join(sth) catch { #panic("sem join") }

    // --- Channel timeout & cancel ---
    ch := sync.channel<i64>(1)
    sync.send_timeout(ch, 42, 10 * #cast(u64, time.Millisecond)) catch { #panic("send_timeout 1 failed") }
    send_timed_out := false
    sync.send_timeout(ch, 99, 10 * #cast(u64, time.Millisecond)) catch err {
      case err {
        .WouldBlock => { send_timed_out = true }
        _ => {}
      }
    }
    check(send_timed_out, "full channel send_timeout should fail WouldBlock")

    v := sync.receive_timeout(ch, 10 * #cast(u64, time.Millisecond)) catch { #panic("receive_timeout 1 failed") }
    check(v == 42, "receive_timeout value mismatch")
    check(recv_timeout_is_wouldblock(ch, 10 * #cast(u64, time.Millisecond)), "empty channel receive_timeout should fail WouldBlock")

    // receive_cancel wakes on cancellation.
    ctok := sync.cancel_token()
    cctx := CancelWakeCtx{ tok: &ctok, delay_ns: 15 * time.Millisecond }
    cth := thread.spawn_raw(#cast(fn(rawptr), cancel_after_delay), &cctx, thread.SpawnOptions{}) catch { #panic("ch cancel spawn") }
    recv_cancelled := recv_cancel_is_interrupted(ch, &ctok)
    thread.join(cth) catch { #panic("ch cancel join") }
    check(recv_cancelled, "receive_cancel should fail Interrupted")

    // send_cancel wakes on cancellation when channel is full.
    sync.send_timeout(ch, 7, 10 * #cast(u64, time.Millisecond)) catch { #panic("refill") }
    stok := sync.cancel_token()
    sctx2 := CancelWakeCtx{ tok: &stok, delay_ns: 15 * time.Millisecond }
    sth2 := thread.spawn_raw(#cast(fn(rawptr), cancel_after_delay), &sctx2, thread.SpawnOptions{}) catch { #panic("ch send cancel spawn") }
    send_cancelled := false
    sync.send_cancel(ch, 8, &stok) catch err {
      case err {
        .Interrupted => { send_cancelled = true }
        _ => {}
      }
    }
    thread.join(sth2) catch { #panic("ch send cancel join") }
    check(send_cancelled, "send_cancel should fail Interrupted")
  }
}

// ===========================================================================
// 2. std/event fiber_net tests
// ===========================================================================

struct SleepCancelState {
  tok: sync.CancelToken,
  sleeper_interrupted: bool,
  sleeper_elapsed_ns: i64,
  normal_ok: bool,
}

fn fiber_sleeper(st: *SleepCancelState) {
  t0 := time.monotonic_now()
  event.sleep_cancel(2 * #cast(u64, time.Second), &st.tok) catch err {
    case err {
      .Interrupted => { st.sleeper_interrupted = true }
      _ => {}
    }
  }
  st.sleeper_elapsed_ns = time.elapsed(t0, time.monotonic_now())
}

fn fiber_canceller(st: *SleepCancelState) {
  utok := sync.cancel_token()
  event.sleep_cancel(15 * #cast(u64, time.Millisecond), &utok) catch { return }
  st.normal_ok = true
  sync.cancel(&st.tok)
}

struct FiberNetState {
  server: net.Connection,
  client: net.Connection,
  cancel_tok: sync.CancelToken,
  echo_ok: bool,
  read_cancelled: bool,
}

fn fiber_echo_server(st: *FiberNetState) {
  buf: [64]u8
  utok := sync.cancel_token()
  n := event.fiber_read(&st.server, buf[..], &utok) catch { return }
  if n == 0 { return }
  written := event.fiber_write(&st.server, buf[..n], &utok) catch { return }
  check(written == n, "fiber_write server count mismatch")
  // Now wait on idle socket until cancel_tok is cancelled.
  _ = event.fiber_read(&st.server, buf[..], &st.cancel_tok) catch err {
    case err {
      .Interrupted => {
        st.read_cancelled = true
        return
      }
      _ => { return }
    }
  }
}

fn fiber_echo_client(st: *FiberNetState) {
  utok := sync.cancel_token()
  // Yield briefly so server hits WouldBlock and registers in scheduler first!
  event.sleep_ns(5 * time.Millisecond)
  msg := "hello-fiber-net"
  n := event.fiber_write(&st.client, #cast([]const u8, msg), &utok) catch { return }
  check(n == msg.len, "fiber_write client count mismatch")
  buf: [64]u8
  got := event.fiber_read(&st.client, buf[..], &utok) catch { return }
  if got == msg.len && str_eq(#cast(str, buf[..got]), msg) {
    st.echo_ok = true
  }
  // Cancel the server's second fiber_read after a short delay.
  event.sleep_ns(15 * time.Millisecond)
  sync.cancel(&st.cancel_tok)
}

fn test_event_fiber() {
  region r {
    sched := event.scheduler_open(32) catch { #panic("scheduler_open") }
    defer event.scheduler_close(&sched)

    st := SleepCancelState{}
    event.scheduler_spawn(&sched, 64 * 1024, fiber_sleeper, &st) catch { #panic("spawn sleeper") }
    event.scheduler_spawn(&sched, 64 * 1024, fiber_canceller, &st) catch { #panic("spawn canceller") }
    event.scheduler_run(&sched) catch { #panic("scheduler_run 1") }
    check(st.normal_ok, "sleep_cancel normal sleep failed")
    check(st.sleeper_interrupted, "sleep_cancel should fail Interrupted")
    check(st.sleeper_elapsed_ns < 500 * time.Millisecond, "sleep_cancel took too long to wake")

    // Nonblocking loopback TCP fiber_read / fiber_write + wait_io_cancel test.
    listener := net.listen_tcp("127.0.0.1:0", 8) catch { #panic("listen_tcp") }
    defer net.listener_close(&listener)
    addr := socket.Address{}
    socket.local_address(listener.descriptor, &addr) catch { #panic("local_address") }
    port_hi := #cast(u16, addr.bytes[2])
    port_lo := #cast(u16, addr.bytes[3])
    port := (port_hi << 8) | port_lo
    ipv4 := socket.ipv4(127, 0, 0, 1, port)
    client := net.connect_tcp_ipv4(&ipv4) catch { #panic("connect_tcp") }
    server := net.listener_accept(&listener) catch { #panic("accept") }
    socket.nonblocking(client.descriptor, true) catch { #panic("nonblocking client") }
    socket.nonblocking(server.descriptor, true) catch { #panic("nonblocking server") }

    nst := FiberNetState{
      server: #take(&server),
      client: #take(&client),
    }
    defer net.connection_close(&nst.server)
    defer net.connection_close(&nst.client)

    event.scheduler_spawn(&sched, 64 * 1024, fiber_echo_server, &nst) catch { #panic("spawn echo server") }
    event.scheduler_spawn(&sched, 64 * 1024, fiber_echo_client, &nst) catch { #panic("spawn echo client") }
    event.scheduler_run(&sched) catch { #panic("scheduler_run 2") }
    check(nst.echo_ok, "fiber_read/fiber_write echo failed")
    check(nst.read_cancelled, "fiber_read cancel via wait_io_cancel failed")
  }
}

// ===========================================================================
// 2b. std/event fiber stack pooling + zero-idle-CPU cancel hook tests
// ===========================================================================

struct PoolReuseCtx {
  count: usize,
  last_sp: usize,
  reused: usize,
  mixed_sp: [8]usize,
  mixed_idx: usize,
  panicked_ran: bool,
  sibling_ran: bool,
}

fn pool_reuse_fiber(ctx: *PoolReuseCtx) {
  local_slot: u64 = 0x12345678
  addr := #cast(usize, &local_slot)
  if ctx.count > 0 && addr == ctx.last_sp {
    ctx.reused += 1
  }
  ctx.last_sp = addr
  ctx.count += 1
}

fn pool_mixed_fiber(ctx: *PoolReuseCtx) {
  local_slot: u64 = 0xabcdef01
  if ctx.mixed_idx < 8 {
    ctx.mixed_sp[ctx.mixed_idx] = #cast(usize, &local_slot)
    ctx.mixed_idx += 1
  }
}

fn pool_panic_fiber(ctx: *PoolReuseCtx) {
  ctx.panicked_ran = true
  #panic("isolated fiber panic test")
}

fn pool_sibling_fiber(ctx: *PoolReuseCtx) {
  ctx.sibling_ran = true
}

fn test_event_fiber_pool() {
  region outer {
    sched := event.scheduler_open(32) catch { #panic("pool scheduler_open") }
    defer event.scheduler_close(&sched)

    // 1. 500 sequential fiber spawns with stack reuse.
    ctx := PoolReuseCtx{}
    for _ in 0..500 {
      event.scheduler_spawn(&sched, 64 * 1024, pool_reuse_fiber, &ctx) catch { #panic("pool spawn 500") }
      event.scheduler_run(&sched) catch { #panic("pool run 500") }
    }
    check(ctx.count == 500, "expected 500 sequential fiber runs")
    check(ctx.reused >= 495, "expected pooled stack reuse across 500 sequential spawns")

    // 2. Mixed stack sizes (16K, 64K, 128K, 512K > MaxPooledStackBytes).
    mctx := PoolReuseCtx{}
    sched2 := event.scheduler_open(16) catch { #panic("pool scheduler_open 2") }
    defer event.scheduler_close(&sched2)
    // Pool a 16K stack, a 64K stack, a 128K stack, and run a 512K stack (not pooled).
    event.scheduler_spawn(&sched2, 16 * 1024, pool_mixed_fiber, &mctx) catch { #panic("spawn 16k") }
    event.scheduler_run(&sched2) catch { #panic("run 16k") }
    event.scheduler_spawn(&sched2, 64 * 1024, pool_mixed_fiber, &mctx) catch { #panic("spawn 64k") }
    event.scheduler_run(&sched2) catch { #panic("run 64k") }
    event.scheduler_spawn(&sched2, 128 * 1024, pool_mixed_fiber, &mctx) catch { #panic("spawn 128k") }
    event.scheduler_run(&sched2) catch { #panic("run 128k") }
    event.scheduler_spawn(&sched2, 512 * 1024, pool_mixed_fiber, &mctx) catch { #panic("spawn 512k") }
    event.scheduler_run(&sched2) catch { #panic("run 512k") }
    // Request 48K: should reuse the 64K stack (48K <= 64K <= 96K).
    event.scheduler_spawn(&sched2, 48 * 1024, pool_mixed_fiber, &mctx) catch { #panic("spawn 48k") }
    event.scheduler_run(&sched2) catch { #panic("run 48k") }
    // Request 16K: should reuse the 16K stack.
    event.scheduler_spawn(&sched2, 16 * 1024, pool_mixed_fiber, &mctx) catch { #panic("spawn 16k reuse") }
    event.scheduler_run(&sched2) catch { #panic("run 16k reuse") }
    // Request 32K: must NOT reuse the 128K stack (128K > 32K * 2).
    event.scheduler_spawn(&sched2, 32 * 1024, pool_mixed_fiber, &mctx) catch { #panic("spawn 32k") }
    event.scheduler_run(&sched2) catch { #panic("run 32k") }
    check(mctx.mixed_idx == 7, "mixed size fiber count mismatch")
    check(mctx.mixed_sp[4] == mctx.mixed_sp[1], "48K spawn should reuse pooled 64K stack")
    check(mctx.mixed_sp[5] == mctx.mixed_sp[0], "16K spawn should reuse pooled 16K stack")
    check(mctx.mixed_sp[6] != mctx.mixed_sp[2], "32K spawn must not reuse 128K stack")

    // 3. Isolated .Panicked fiber must not abort process or corrupt scheduler.
    pctx := PoolReuseCtx{}
    event.scheduler_spawn_isolated(&sched2, 64 * 1024, pool_panic_fiber, &pctx) catch { #panic("spawn isolated") }
    event.scheduler_spawn(&sched2, 64 * 1024, pool_sibling_fiber, &pctx) catch { #panic("spawn sibling") }
    event.scheduler_run(&sched2) catch { #panic("run isolated") }
    check(pctx.panicked_ran && pctx.sibling_ran, "isolated panic + sibling failed")
    // Subsequent spawn after isolated panic works cleanly.
    pctx.sibling_ran = false
    event.scheduler_spawn(&sched2, 64 * 1024, pool_sibling_fiber, &pctx) catch { #panic("spawn post-panic") }
    event.scheduler_run(&sched2) catch { #panic("run post-panic") }
    check(pctx.sibling_ran, "post-panic spawn failed")

    // 4. Inner-region spawn: Fiber lives in scheduler's region, not inner region.
    ictx := PoolReuseCtx{}
    region inner {
      _ = #alloc_many(u8, 8192)
      event.scheduler_spawn(&sched2, 64 * 1024, pool_sibling_fiber, &ictx) catch { #panic("inner spawn") }
    }
    event.scheduler_run(&sched2) catch { #panic("inner run") }
    check(ictx.sibling_ran, "inner-region spawn failed after inner exit")

    // 5. Idempotent double-close (plus defer makes 3x).
    event.scheduler_close(&sched2)
    event.scheduler_close(&sched2)
  }
}

fn read_voluntary_ctxt_switches() u64 {
  region {
    text := fs.read_all("/proc/self/status", 8192) catch { return 0 }
    needle := "voluntary_ctxt_switches:"
    nb := #cast([]const u8, needle)
    if text.len < nb.len { return 0 }
    for i in 0..(text.len - nb.len) {
      matched := true
      for j in 0..nb.len {
        if text[i + j] != nb[j] {
          matched = false
          break
        }
      }
      if matched {
        p := i + nb.len
        for p < text.len && (text[p] == ' ' || text[p] == '\t') { p += 1 }
        e := p
        for e < text.len && text[e] >= '0' && text[e] <= '9' { e += 1 }
        return parse.value_bytes<u64>(text[p..e]) catch 0
      }
    }
    return 0
  }
}

struct CancelHookWaitCtx {
  fd: i32,
  tok: *const sync.CancelToken,
  cancel_ts: i64,
  wake_ts: i64,
  interrupted: bool,
  delay_ns: i64,
  cancel_target: *const sync.CancelToken,
}

fn wait_io_cancel_fiber(ctx: *CancelHookWaitCtx) {
  _ = event.wait_io_cancel(ctx.fd, event.Readable, ctx.tok) catch err {
    case err {
      .Interrupted => {
        ctx.wake_ts = time.monotonic_ns()
        ctx.interrupted = true
        return
      }
      _ => { return }
    }
  }
}

fn sleep_cancel_fiber(ctx: *CancelHookWaitCtx) {
  event.sleep_cancel(5 * #cast(u64, time.Second), ctx.tok) catch err {
    case err {
      .Interrupted => {
        ctx.wake_ts = time.monotonic_ns()
        ctx.interrupted = true
        return
      }
      _ => { return }
    }
  }
}

fn cross_thread_canceller(raw: rawptr) {
  ctx := #cast(*CancelHookWaitCtx, raw)
  time.sleep(ctx.delay_ns)
  ctx.cancel_ts = time.monotonic_ns()
  sync.cancel(ctx.cancel_target)
}

fn poison_queue_fiber(_ctx: *CancelHookWaitCtx) {
  _ = event.wait_io(2147483647, event.Readable, 0) catch {}
}

fn test_event_cancel_hooks() {
  region {
    sched := event.scheduler_open(16) catch { #panic("cancel scheduler_open") }
    defer event.scheduler_close(&sched)

    fd := socket.open(socket.AddressFamilyIpv4, socket.SocketDatagram, 0) catch { #panic("cancel sock") }
    defer socket.close(fd)
    addr := socket.ipv4(127, 0, 0, 1, 0)
    socket.bind_ipv4(fd, &addr) catch { #panic("cancel bind") }
    socket.nonblocking(fd, true) catch { #panic("cancel nb") }

    // 1. wait_io_cancel: zero idle polling + cross-thread instant cancel.
    tok1 := sync.cancel_token()
    ctx1 := CancelHookWaitCtx{
      fd: #cast(i32, fd),
      tok: &tok1,
      delay_ns: 100 * time.Millisecond,
      cancel_target: &tok1,
    }
    region {
      event.scheduler_spawn(&sched, 64 * 1024, wait_io_cancel_fiber, &ctx1) catch { #panic("spawn io cancel") }
      sw0 := read_voluntary_ctxt_switches()
      th := thread.spawn_raw(cross_thread_canceller, &ctx1, thread.SpawnOptions{}) catch { #panic("thread io cancel") }
      event.scheduler_run(&sched) catch { #panic("run io cancel") }
      _ = thread.join(th) catch { #panic("join io cancel") }
      sw1 := read_voluntary_ctxt_switches()
      check(ctx1.interrupted, "wait_io_cancel cross-thread did not fail Interrupted")
      check(ctx1.wake_ts - ctx1.cancel_ts < 50 * time.Millisecond, "wait_io_cancel cross-thread cancel too slow")
      if sw0 > 0 {
        check(sw1 - sw0 < 10, "wait_io_cancel idle polling detected (too many context switches)")
      }
    }

    // 2. sleep_cancel: zero idle polling + cross-thread instant cancel.
    tok2 := sync.cancel_token()
    ctx2 := CancelHookWaitCtx{
      fd: #cast(i32, fd),
      tok: &tok2,
      delay_ns: 100 * time.Millisecond,
      cancel_target: &tok2,
    }
    region {
      event.scheduler_spawn(&sched, 64 * 1024, sleep_cancel_fiber, &ctx2) catch { #panic("spawn sleep cancel") }
      sw0 := read_voluntary_ctxt_switches()
      th := thread.spawn_raw(cross_thread_canceller, &ctx2, thread.SpawnOptions{}) catch { #panic("thread sleep cancel") }
      event.scheduler_run(&sched) catch { #panic("run sleep cancel") }
      _ = thread.join(th) catch { #panic("join sleep cancel") }
      sw1 := read_voluntary_ctxt_switches()
      check(ctx2.interrupted, "sleep_cancel cross-thread did not fail Interrupted")
      check(ctx2.wake_ts - ctx2.cancel_ts < 50 * time.Millisecond, "sleep_cancel cross-thread cancel too slow")
      if sw0 > 0 {
        check(sw1 - sw0 < 10, "sleep_cancel idle polling detected (too many context switches)")
      }
    }

    // 3. Parent-token instant cancel (grandparent -> parent -> child) on both wait_io_cancel & sleep_cancel.
    gp := sync.cancel_token()
    parent := sync.cancel_token_child(&gp)
    child := sync.cancel_token_child(&parent)
    pctx_io := CancelHookWaitCtx{
      fd: #cast(i32, fd),
      tok: &child,
      delay_ns: 30 * time.Millisecond,
      cancel_target: &gp,
    }
    pctx_sleep := CancelHookWaitCtx{
      fd: #cast(i32, fd),
      tok: &child,
    }
    region {
      event.scheduler_spawn(&sched, 64 * 1024, wait_io_cancel_fiber, &pctx_io) catch { #panic("spawn parent io") }
      event.scheduler_spawn(&sched, 64 * 1024, sleep_cancel_fiber, &pctx_sleep) catch { #panic("spawn parent sleep") }
      th := thread.spawn_raw(cross_thread_canceller, &pctx_io, thread.SpawnOptions{}) catch { #panic("thread parent") }
      event.scheduler_run(&sched) catch { #panic("run parent") }
      _ = thread.join(th) catch { #panic("join parent") }
      check(pctx_io.interrupted && pctx_sleep.interrupted, "parent cancel did not wake both fibers")
      check(pctx_io.wake_ts - pctx_io.cancel_ts < 50 * time.Millisecond, "parent io cancel too slow")
      check(pctx_sleep.wake_ts - pctx_io.cancel_ts < 50 * time.Millisecond, "parent sleep cancel too slow")
    }

    // 4. Deep parent chain (> MaxCancelHookDepth=8) fallback wake.
    d0 := sync.cancel_token()
    d1 := sync.cancel_token_child(&d0)
    d2 := sync.cancel_token_child(&d1)
    d3 := sync.cancel_token_child(&d2)
    d4 := sync.cancel_token_child(&d3)
    d5 := sync.cancel_token_child(&d4)
    d6 := sync.cancel_token_child(&d5)
    d7 := sync.cancel_token_child(&d6)
    d8 := sync.cancel_token_child(&d7)
    d9 := sync.cancel_token_child(&d8)
    dctx := CancelHookWaitCtx{
      fd: #cast(i32, fd),
      tok: &d9,
      delay_ns: 20 * time.Millisecond,
      cancel_target: &d0,
    }
    region {
      event.scheduler_spawn(&sched, 64 * 1024, sleep_cancel_fiber, &dctx) catch { #panic("spawn deep") }
      th := thread.spawn_raw(cross_thread_canceller, &dctx, thread.SpawnOptions{}) catch { #panic("thread deep") }
      event.scheduler_run(&sched) catch { #panic("run deep") }
      _ = thread.join(th) catch { #panic("join deep") }
      check(dctx.interrupted, "deep parent chain cancel did not wake")
      check(dctx.wake_ts - dctx.cancel_ts < 300 * time.Millisecond, "deep parent chain fallback too slow")
    }

    // 5. scheduler_close while fiber is armed with CancelHook, followed by sync.cancel(&tok).
    close_tok := sync.cancel_token()
    close_ctx := CancelHookWaitCtx{
      fd: #cast(i32, fd),
      tok: &close_tok,
    }
    region sched_r {
      sched_c := event.scheduler_open(8) catch { #panic("close sched open") }
      event.scheduler_spawn(&sched_c, 64 * 1024, wait_io_cancel_fiber, &close_ctx) catch { #panic("close spawn waiter") }
      event.scheduler_spawn(&sched_c, 64 * 1024, poison_queue_fiber, &close_ctx) catch { #panic("close spawn poison") }
      _ = event.scheduler_run(&sched_c) catch {}
      event.scheduler_close(&sched_c)
      event.scheduler_close(&sched_c)
    }
    // sched_r and sched_c are now closed and freed; sync.cancel must safely invoke no dangling hooks.
    sync.cancel(&close_tok)
    check(sync.is_cancelled(&close_tok), "close_tok should be cancelled")
  }
}

// ===========================================================================
// 3. core/net/grpc tests
// ===========================================================================

fn test_grpc() {
  region r {
    check(str_eq(grpc.ContentType, "application/grpc"), "ContentType mismatch")
    check(str_eq(grpc.status_name(.Ok), "OK"), "status Ok")
    check(str_eq(grpc.status_name(.DeadlineExceeded), "DEADLINE_EXCEEDED"), "status DeadlineExceeded")
    check(str_eq(grpc.status_name(.Unauthenticated), "UNAUTHENTICATED"), "status Unauthenticated")
    for code in 0..17 {
      s := grpc.status_from_code(#cast(u32, code))
      check(grpc.status_code(s) == #cast(u32, code), "status roundtrip")
    }
    check(grpc.status_from_code(99) == .Unknown, "out of range status -> Unknown")

    // Frame encode / decode round-trip.
    payload := "grpc-payload-bytes"
    encoded := grpc.encode_frame(true, #cast([]const u8, payload)) catch { #panic("encode_frame") }
    check(encoded.len == 5 + payload.len, "encoded len")
    check(encoded[0] == 1, "compressed byte")
    tlen := grpc.frame_total_len(encoded) catch { #panic("frame_total_len") }
    check(tlen == encoded.len, "frame_total_len")
    dec := grpc.decode_frame(encoded) catch { #panic("decode_frame") }
    check(dec.compressed, "decoded compressed")
    check(str_eq(#cast(str, dec.payload), payload), "decoded payload")

    // encode_frame_to + empty payload.
    buf: [16]u8
    n := grpc.encode_frame_to(buf[..], false, #cast([]const u8, "")) catch { #panic("encode_frame_to empty") }
    check(n == 5, "empty frame len 5")
    dec0 := grpc.decode_frame(buf[..n]) catch { #panic("decode empty") }
    check(!dec0.compressed && dec0.payload.len == 0, "empty frame decode")

    // Reject invalid compressed flag & truncated frame.
    bad_flag: [5]u8 = [2, 0, 0, 0, 0]
    check(decode_frame_fails(bad_flag[..]), "compressed flag 2 must fail")
    check(decode_frame_fails(encoded[..encoded.len - 1]), "truncated frame must fail")

    // Timeout formatting & parsing (all 6 units).
    t_str := grpc.format_timeout_ms(1500) catch { #panic("format_timeout_ms") }
    check(str_eq(t_str, "1500m"), "format_timeout_ms 1500")
    t_big := grpc.format_timeout_ms(200000000) catch { #panic("format_timeout_ms big") }
    check(str_eq(t_big, "200000S"), "format_timeout_ms big")

    check((grpc.parse_timeout_ns("2H") catch { #panic("H") }) == 7200000000000, "parse H")
    check((grpc.parse_timeout_ns("3M") catch { #panic("M") }) == 180000000000, "parse M")
    check((grpc.parse_timeout_ns("4S") catch { #panic("S") }) == 4000000000, "parse S")
    check((grpc.parse_timeout_ns("250m") catch { #panic("m") }) == 250000000, "parse m")
    check((grpc.parse_timeout_ns("50u") catch { #panic("u") }) == 50000, "parse u")
    check((grpc.parse_timeout_ns("99n") catch { #panic("n") }) == 99, "parse n")

    check(parse_timeout_fails("100x"), "invalid timeout unit must fail")
    check(parse_timeout_fails("123456789m"), ">8 digits timeout must fail")

    // Status header parsing.
    check((grpc.parse_status_header("0") catch { #panic("st 0") }) == .Ok, "parse status 0")
    check((grpc.parse_status_header("4") catch { #panic("st 4") }) == .DeadlineExceeded, "parse status 4")
    check((grpc.parse_status_header("16") catch { #panic("st 16") }) == .Unauthenticated, "parse status 16")
    check(parse_status_fails("17"), "status 17 must fail")

    // Method path formatting.
    path := grpc.format_method_path("helloworld.Greeter", "SayHello") catch { #panic("method path") }
    check(str_eq(path, "/helloworld.Greeter/SayHello"), "method path mismatch")
  }
}

// ===========================================================================
// 4. core/observe & core/log tests
// ===========================================================================

fn test_observe_and_log() {
  region r {
    // Counter
    c := observe.counter()
    check(observe.counter_inc(&c) == 1, "counter_inc")
    check(observe.counter_add(&c, 9) == 10, "counter_add")
    check(observe.counter_get(&c) == 10, "counter_get")
    observe.counter_reset(&c)
    check(observe.counter_get(&c) == 0, "counter_reset")
    _ = observe.counter_add(&c, 42)

    // Gauge (including negative values)
    g := observe.gauge()
    observe.gauge_set(&g, 10)
    check(observe.gauge_sub(&g, 25) == -15, "gauge negative")
    check(observe.gauge_add(&g, 5) == -10, "gauge add from negative")
    check(observe.gauge_get(&g) == -10, "gauge get")

    // Histogram
    bounds: [3]f64 = [0.1, 0.5, 1.0]
    counts: [3]atomic.AtomicU64
    h := observe.histogram_make(bounds[..], counts[..])
    observe.histogram_observe(&h, 0.05)
    observe.histogram_observe(&h, 0.25)
    observe.histogram_observe(&h, 2.5)
    check(observe.histogram_count(&h) == 3, "hist count")
    check(observe.histogram_bucket_count(&h, 0) == 1, "hist b0")
    check(observe.histogram_bucket_count(&h, 1) == 2, "hist b1")
    check(observe.histogram_bucket_count(&h, 2) == 2, "hist b2")
    check(observe.histogram_bucket_count(&h, 3) == 3, "hist +Inf")
    hsum := observe.histogram_sum(&h)
    check(hsum > 2.79 && hsum < 2.81, "hist sum")

    // Prometheus exposition
    pbuf_mem: [2048]u8
    pbuf := fmt.buffer(pbuf_mem[..])
    pw := io.buffer_writer(&pbuf)
    observe.write_prometheus_counter(pw, "rpc_requests_total", "Total RPC requests", &c) catch { #panic("prom c") }
    observe.write_prometheus_gauge(pw, "inflight_delta", "Signed delta", &g) catch { #panic("prom g") }
    observe.write_prometheus_histogram(pw, "rpc_latency_seconds", "RPC latency", &h) catch { #panic("prom h") }
    prom_text := fmt.text(&pbuf)
    check(str_contains(prom_text, "# TYPE rpc_requests_total counter\nrpc_requests_total 42\n"), "prom counter text")
    check(str_contains(prom_text, "# TYPE inflight_delta gauge\ninflight_delta -10\n"), "prom gauge text")
    check(str_contains(prom_text, "rpc_latency_seconds_bucket{le=\"0.1\"} 1\n"), "prom hist b0")
    check(str_contains(prom_text, "rpc_latency_seconds_bucket{le=\"0.5\"} 2\n"), "prom hist b1")
    check(str_contains(prom_text, "rpc_latency_seconds_bucket{le=\"+Inf\"} 3\n"), "prom hist inf")
    check(str_contains(prom_text, "rpc_latency_seconds_count 3\n"), "prom hist count")

    // W3C traceparent round-trip
    raw_tp := "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"
    tp := observe.parse_traceparent(raw_tp) catch { #panic("parse_traceparent") }
    check(tp.version == 0, "tp version")
    check(observe.is_sampled(tp), "tp sampled")
    formatted := observe.format_traceparent(tp) catch { #panic("format_traceparent") }
    check(str_eq(formatted, raw_tp), "traceparent roundtrip")

    // Reject invalid traceparent headers
    check(parse_tp_fails("ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"), "version ff must fail")
    check(parse_tp_fails("00-00000000000000000000000000000000-00f067aa0ba902b7-01"), "zero trace_id must fail")
    check(parse_tp_fails("00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01"), "zero parent_id must fail")

    // Span JSON output (printed with marker so Python validates via json.loads)
    span := observe.SpanRecord{
      trace_id: tp.trace_id,
      span_id: observe.SpanId{ id: 0x0102030405060708 },
      parent_id: tp.parent_id,
      name: "rpc \"Call\\1\"\nline2",
      start_ns: 1000,
      end_ns: 2500,
      status: .Ok,
    }
    sbuf_mem: [1024]u8
    sbuf := fmt.buffer(sbuf_mem[..])
    observe.write_span_json(io.buffer_writer(&sbuf), span) catch { #panic("write_span_json") }
    console.println("SPAN_JSON:{}", fmt.text(&sbuf))

    // Structured logging: JSON and logfmt
    jbuf_mem: [1024]u8
    jbuf := fmt.buffer(jbuf_mem[..])
    jlogger := log.logger(io.buffer_writer(&jbuf), .Info)
    attrs: [5]log.Attr = [
      log.attr_str("path", "/api/\"v1\"\\test\nok"),
      log.attr_int("delta", -42),
      log.attr_uint("bytes", 1024),
      log.attr_float("latency", 1.25),
      log.attr_bool("ok", true),
    ]
    // Debug must be filtered out when minimum is Info.
    log.write_json(&jlogger, .Debug, 123, "filtered", attrs[..]) catch { #panic("json debug") }
    check(fmt.bytes(&jbuf).len == 0, "debug line should be filtered")
    log.write_json(&jlogger, .Warning, 987654321, "req \"slow\"\tcheck", attrs[..]) catch { #panic("json warn") }
    console.print("LOG_JSON:{}", fmt.text(&jbuf))

    lbuf_mem: [1024]u8
    lbuf := fmt.buffer(lbuf_mem[..])
    llogger := log.logger(io.buffer_writer(&lbuf), .Info)
    lattrs: [5]log.Attr = [
      log.attr_str("service", "api"),
      log.attr_str("note", "has space & \"quote\"\nline"),
      log.attr_int("code", -7),
      log.attr_uint("seq", 99),
      log.attr_bool("tls", false),
    ]
    log.write_logfmt(&llogger, .Error, "rpc failed", lattrs[..]) catch { #panic("logfmt") }
    ltext := fmt.text(&lbuf)
    check(str_contains(ltext, "level=error msg=\"rpc failed\" service=api "), "logfmt prefix")
    check(str_contains(ltext, "note=\"has space & \\\"quote\\\"\\nline\" code=-7 seq=99 tls=false\n"), "logfmt escaping")
  }
}

fn main() {
  test_sync()
  test_event_fiber()
  test_event_fiber_pool()
  test_event_cancel_hooks()
  test_grpc()
  test_observe_and_log()
  console.println("ALL_OK")
}
'''


def run_build_and_exec(tmpdir: Path, release: bool):
    tag = 'release' if release else 'debug'
    src = tmpdir / 'main.dyn'
    src.write_text(MAIN_SRC)
    exe = tmpdir / f'test_{tag}'
    cmd = [DYN, 'build', str(src), '-o', str(exe)]
    if release:
        cmd.append('--release')
    res = subprocess.run(cmd, env=ENV, capture_output=True, text=True, timeout=180)
    assert res.returncode == 0, f'build ({tag}) failed:\n{res.stdout}\n{res.stderr}'
    run = subprocess.run([str(exe)], env=ENV, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, f'run ({tag}) failed (code {run.returncode}):\n{run.stdout}\n{run.stderr}'
    lines = run.stdout.splitlines()
    assert any(line == 'ALL_OK' for line in lines), f'missing ALL_OK ({tag}):\n{run.stdout}'

    # Validate emitted JSON lines with Python's strict JSON parser.
    span_lines = [l[len('SPAN_JSON:'):] for l in lines if l.startswith('SPAN_JSON:')]
    assert len(span_lines) == 1, f'missing SPAN_JSON ({tag})'
    span_obj = json.loads(span_lines[0])
    assert span_obj['trace_id'] == '4bf92f3577b34da6a3ce929d0e0e4736'
    assert span_obj['span_id'] == '0102030405060708'
    assert span_obj['parent_id'] == '00f067aa0ba902b7'
    assert span_obj['name'] == 'rpc "Call\\1"\nline2'
    assert span_obj['start_ns'] == 1000
    assert span_obj['end_ns'] == 2500
    assert span_obj['duration_ns'] == 1500
    assert span_obj['status'] == 'ok'

    log_lines = [l[len('LOG_JSON:'):] for l in lines if l.startswith('LOG_JSON:')]
    assert len(log_lines) == 1, f'missing LOG_JSON ({tag})'
    log_obj = json.loads(log_lines[0])
    assert log_obj['ts'] == 987654321
    assert log_obj['level'] == 'warning'
    assert log_obj['msg'] == 'req "slow"\tcheck'
    assert log_obj['path'] == '/api/"v1"\\test\nok'
    assert log_obj['delta'] == -42
    assert log_obj['bytes'] == 1024
    assert log_obj['latency'] == 1.25
    assert log_obj['ok'] is True


def check_bare_metal():
    targets = ('riscv64-none', 'riscv32-none', 'thumbv7em-none')
    modules = ('core/net/grpc', 'core/observe', 'core/log')
    for mod in modules:
        for target in targets:
            res = subprocess.run(
                [DYN, 'check', str(ROOT / mod), '--target', target],
                env=ENV,
                capture_output=True,
                text=True,
                timeout=120,
            )
            assert res.returncode == 0, f'{mod} on {target} failed:\n{res.stdout}\n{res.stderr}'


def check_std_lint():
    res = subprocess.run(
        [sys.executable, str(ROOT / 'tools/std-lint.py')],
        env=ENV,
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert res.returncode == 0, f'std-lint.py failed:\n{res.stdout}\n{res.stderr}'


def main():
    with tempfile.TemporaryDirectory() as td:
        tmpdir = Path(td)
        run_build_and_exec(tmpdir, release=False)
        run_build_and_exec(tmpdir, release=True)
    check_bare_metal()
    check_std_lint()
    print('PASS cloud-runtime-observe: debug + release + bare-metal + std-lint')


if __name__ == '__main__':
    main()
