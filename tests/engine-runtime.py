#!/usr/bin/env python3
"""Tests for std/thread/pool parallel_for, std/profile multi-thread + Chrome Trace JSON,
and std/sync CancelToken with parent chaining and monotonic deadlines."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = r'''#file(raw)
use "std/thread/pool"
use "std/profile"
use "std/sync"
use "std/time"
use "core/sync/atomic"
use "core/encoding/json"
use "core/fmt"
use "core/io"
use "core/panic"
use "std/console"

struct WorkCtx {
  src: []const i64,
  dst: []i64,
  tr: *profile.Trace,
  chunks_run: atomic.AtomicU64,
}

fn square_chunk(ctx: *WorkCtx, start: usize, end: usize) {
  tid := #cast(u32, atomic.fetch_add_u64(&ctx.chunks_run, 1, atomic.Relaxed)) + 1
  sp := profile.begin_cat("square\"chunk", "physics")
  for i in start..end {
    v := ctx.src[i]
    ctx.dst[i] = v * v + 1
  }
  profile.finish_sync(ctx.tr, sp, tid)
}

struct ScaleCtx {
  factor: atomic.AtomicU64,
}

fn scale_slice(ctx: *const ScaleCtx, items: []i64) {
  f := #cast(i64, atomic.load_u64(&ctx.factor, atomic.Relaxed))
  for i in 0..items.len {
    items[i] *= f
  }
}

struct CancelWorkerCtx {
  tok: *const sync.CancelToken,
  cancel_now: *const sync.CancelToken,
  done: atomic.AtomicU32,
}

fn cancel_watcher(ctx: *const CancelWorkerCtx) {
  for !sync.is_cancelled(ctx.tok) {
    time.sleep(500_000)
  }
  atomic.store_u32(&ctx.done, 1, atomic.Release)
}

fn main() {
  region r {
    // 1. Thread pool + zero-alloc parallel_for + parallel_for_slice + multi-thread Trace
    p := pool.open(pool.Options{ workers: 4, capacity: 32 }) catch { #panic("pool.open") }
    defer { pool.stop(p) catch {} }

    n: usize = 65536
    src := #alloc_many(i64, n)
    dst := #alloc_many(i64, n)
    for i in 0..n {
      src[i] = #cast(i64, i)
    }

    ev_buf: [256]profile.Event
    tr := profile.trace(ev_buf[..])

    wctx := WorkCtx{
      src: src,
      dst: dst,
      tr: &tr,
      chunks_run: atomic.atomic_u64(0),
    }
    frame_sp := profile.begin_cat("frame", "engine")
    pool.parallel_for_raw(p, n, 4096, &wctx, #cast(fn(rawptr, usize, usize), square_chunk))
    profile.counter(&tr, "entities", #cast(i64, n))
    profile.finish(&tr, frame_sp)

    // Verify every single element computed across all chunks
    for i in 0..n {
      v := #cast(i64, i)
      panic.assert(dst[i] == v * v + 1, "parallel_for result mismatch")
    }
    panic.assert(atomic.load_u64(&wctx.chunks_run, atomic.Acquire) == 16, "expected 16 chunks")

    // Test parallel_for_slice + nil pool fallback
    sctx := ScaleCtx{ factor: atomic.atomic_u64(3) }
    pool.parallel_for_slice(p, dst[0..1024], 128, &sctx, scale_slice)
    panic.assert(dst[10] == (10 * 10 + 1) * 3, "parallel_for_slice")
    sctx2 := ScaleCtx{ factor: atomic.atomic_u64(2) }
    pool.parallel_for_slice(nil, dst[0..16], 4, &sctx2, scale_slice)
    panic.assert(dst[10] == (10 * 10 + 1) * 6, "nil pool fallback")

    // Test trace merge
    ev_sub: [8]profile.Event
    sub_tr := profile.trace(ev_sub[..])
    sub_sp := profile.begin("audio_mix")
    profile.finish(&sub_tr, sub_sp)
    profile.merge(&tr, &sub_tr, 99, true)
    panic.assert(tr.count == 19, "16 chunks + 1 counter + 1 frame + 1 merged")

    // 2. Chrome Trace / Perfetto JSON export — parse back with core/encoding/json
    out_bytes: [16384]u8
    buf := fmt.buffer(out_bytes[..])
    w := io.buffer_writer(&buf)
    profile.write_chrome_trace(&tr, w) catch { #panic("write_chrome_trace") }
    panic.assert(!fmt.overflowed(&buf), "chrome trace buffer overflow")
    json_text := fmt.text(&buf)

    parsed := json.parse(json_text) catch { #panic("invalid chrome trace json") }
    events_val := json.object_get(parsed, "traceEvents")
    panic.assert(json.kind(events_val) == .Array && json.count(events_val) == 19, "traceEvents length")
    ev0 := json.at(events_val, 0)
    ev0_ph := json.get<str>(ev0, "ph") catch { #panic("ph") }
    ev0_name := json.get<str>(ev0, "name") catch { #panic("name") }
    ev0_cat := json.get<str>(ev0, "cat") catch { #panic("cat") }
    panic.assert(ev0_ph == "X", "complete event ph")
    panic.assert(ev0_name == "square\"chunk", "escaped quote in name")
    panic.assert(ev0_cat == "physics", "category")
    ev16 := json.at(events_val, 16)
    ev16_ph := json.get<str>(ev16, "ph") catch { #panic("counter ph") }
    ev16_args := json.object_get(ev16, "args")
    ev16_val := json.get<i64>(ev16_args, "value") catch { #panic("counter value") }
    panic.assert(ev16_ph == "C" && ev16_val == 65536, "counter event")
    ev18 := json.at(events_val, 18)
    ev18_tid := json.get<i64>(ev18, "tid") catch { #panic("merged tid") }
    panic.assert(ev18_tid == 99, "merged tid override")

    // 3. CancelToken: parent->child atomic propagation + monotonic deadline
    root_tok: sync.CancelToken
    child_tok := sync.cancel_token_child(&root_tok)
    panic.assert(!sync.is_cancelled(&root_tok) && !sync.is_cancelled(&child_tok), "fresh token active")
    panic.assert(sync.cancel_remaining_ns(&child_tok) == -1, "no deadline -> -1")

    cctx := CancelWorkerCtx{ tok: &child_tok, cancel_now: &root_tok, done: atomic.atomic_u32(0) }
    panic.assert(pool.submit(p, cancel_watcher, &cctx), "submit watcher")
    time.sleep(2_000_000)
    panic.assert(atomic.load_u32(&cctx.done, atomic.Acquire) == 0, "still running before cancel")
    sync.cancel(&root_tok)
    panic.assert(sync.is_cancelled(&child_tok), "child observes parent cancel")
    panic.assert(sync.cancel_remaining_ns(&child_tok) == 0, "cancelled -> 0 remaining")
    pool.wait(p)
    panic.assert(atomic.load_u32(&cctx.done, atomic.Acquire) == 1, "worker observed cancel")

    // Tighter child deadline vs longer parent deadline
    long_tok := sync.cancel_token_with_timeout(5_000_000_000) // 5s
    short_child := sync.cancel_token_child_with_timeout(&long_tok, 5_000_000) // 5ms
    rem := sync.cancel_remaining_ns(&short_child)
    panic.assert(rem > 0 && rem <= 5_000_000, "child picks tighter deadline")
    time.sleep(8_000_000)
    panic.assert(sync.is_cancelled(&short_child), "short child expired")
    panic.assert(!sync.is_cancelled(&long_tok), "parent still active")
  }
  console.println("OK engine runtime")
}
'''

def main():
    with tempfile.TemporaryDirectory(prefix='dyn-engine-rt-') as tmp:
        tmp_path = pathlib.Path(tmp)
        proj = tmp_path / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        for mode in ('--debug', '--release'):
            out = tmp_path / f'prog{mode}'
            subprocess.run(
                [DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                env=ENV, check=True,
            )
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'OK engine runtime' in res.stdout, res.stdout
    print('PASS engine runtime (parallel_for, Chrome Trace profiler, CancelToken, debug/release)')

if __name__ == '__main__':
    main()
