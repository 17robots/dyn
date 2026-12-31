#!/usr/bin/env python3
"""End-to-end battle-testing with 3 real, non-trivial multi-domain Dyn apps:
1. 3D Game/ECS simulation (parallel arrays + SIMD + reverse-Z frustum culling +
   Transform hierarchy + BitSet/Ring + parallel_for_indexed + per-worker Profile
   traces + reload.abi_hash payload enum check + tagged-enum JSON round-trip).
2. Full-stack SQLite + HTTP + JSON REST API service (loopback evented server +
   vendor/sqlite comptime query_all/query_one + nullable *T columns + tagged-enum
   JSON responses + client_post_json/get_json/put_json/delete_json CRUD).
3. Audio DSP FFT32 spectrum filter + Exact-Decimal financial invoice/loan CLI.
"""
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())


GAME_SIM_APP = r'''#file(raw)
use "core/container/bitset"
use "core/container/ring"
use "core/encoding/json"
use "core/fmt"
use "core/io"
use "core/math"
use "core/simd"
use "std/console"
use "std/dynlib/reload"
use "std/profile"
use "std/thread/pool"

const EntityCount: usize = 512
const ActiveWords: usize = 9 // 512 bits with non-multiple-of-64 bit_count test
const MaxWorkers: usize = 5

struct SpawnInfo {
  entity_id: i32,
  hp: i32,
  tag: str,
}

enum SimEvent {
  Spawn(SpawnInfo),
  Damage(i32),
  Clear,
}

struct Checkpoint {
  tick: i64,
  visible: usize,
  last_event: SimEvent,
  events: []SimEvent,
}

// Payload enum ABI hash discrimination check
enum AbiA { Val(i32), Empty }
enum AbiB { Val(f32), Empty }

struct WorkerScratch {
  trace: profile.Trace,
  events_buf: [64]profile.Event,
  visible_count: usize,
}

struct SimCtx {
  px: []f32,
  py: []f32,
  pz: []f32,
  vx: []f32,
  vy: []f32,
  vz: []f32,
  dt: f32,
  frustum: math.Frustum,
  scratches: []WorkerScratch,
}

fn integrate_and_cull(ctx: *SimCtx, worker_id: usize, start: usize, end: usize) {
  w := worker_id
  if w >= ctx.scratches.len { w = 0 }
  zone := profile.begin_cat("integrate_cull", "sim")
  dt4: f32x4 = [ctx.dt, ctx.dt, ctx.dt, ctx.dt]
  i := start
  for i + 4 <= end {
    px4 := simd.load_f32x4(ctx.px[i..i + 4])
    py4 := simd.load_f32x4(ctx.py[i..i + 4])
    pz4 := simd.load_f32x4(ctx.pz[i..i + 4])
    vx4 := simd.load_f32x4(ctx.vx[i..i + 4])
    vy4 := simd.load_f32x4(ctx.vy[i..i + 4])
    vz4 := simd.load_f32x4(ctx.vz[i..i + 4])
    simd.store_f32x4(ctx.px[i..i + 4], px4 + vx4 * dt4)
    simd.store_f32x4(ctx.py[i..i + 4], py4 + vy4 * dt4)
    simd.store_f32x4(ctx.pz[i..i + 4], pz4 + vz4 * dt4)
    i += 4
  }
  for i < end {
    ctx.px[i] += ctx.vx[i] * ctx.dt
    ctx.py[i] += ctx.vy[i] * ctx.dt
    ctx.pz[i] += ctx.vz[i] * ctx.dt
    i += 1
  }
  local_vis: usize = 0
  for k in start..end {
    c := math.Vec3{ x: ctx.px[k], y: ctx.py[k], z: ctx.pz[k] }
    if math.frustum_intersects_sphere(ctx.frustum, c, 0.5) {
      local_vis += 1
    }
  }
  ctx.scratches[w].visible_count += local_vis
  profile.finish(&ctx.scratches[w].trace, zone)
}

fn main() ! {
  // 1. Transform hierarchy composition + inverse
  parent := math.Transform{
    position: math.Vec3{ x: 10.0, y: 0.0, z: 0.0 },
    rotation: math.quat_from_rotation_vector(math.Vec3{ x: 0.0, y: math.Pi * 0.5, z: 0.0 }),
    scale: math.Vec3{ x: 2.0, y: 2.0, z: 2.0 },
  }
  child := math.Transform{
    position: math.Vec3{ x: 1.0, y: 2.0, z: 0.0 },
    rotation: math.quat_identity(),
    scale: math.Vec3{ x: 1.0, y: 1.0, z: 1.0 },
  }
  world := math.transform_mul(parent, child)
  inv := math.transform_inverse(world)
  p0 := math.Vec3{ x: 3.0, y: -1.0, z: 2.0 }
  p_rt := math.transform_point(inv, math.transform_point(world, p0))
  if math.abs(p_rt.x - p0.x) > 1.0e-4 || math.abs(p_rt.y - p0.y) > 1.0e-4 || math.abs(p_rt.z - p0.z) > 1.0e-4 {
    #panic("transform inverse round-trip failed")
  }

  // 2. Reverse-Z infinite perspective + reverse-Z frustum culling
  view := math.mat4_look_at(
    math.Vec3{ x: 0.0, y: 0.0, z: 0.0 },
    math.Vec3{ x: 0.0, y: 0.0, z: -1.0 },
    math.Vec3{ x: 0.0, y: 1.0, z: 0.0 },
  )
  proj := math.mat4_perspective_infinite_reverse_z(math.Pi * 0.5, 1.0, 0.5)
  vp := math.mat4_mul(proj, view)
  fr := math.frustum_from_view_proj_reverse_z(vp)
  // Point in front at z=-10 must be visible; point behind camera at z=+5 must be culled!
  if !math.frustum_intersects_sphere(fr, math.Vec3{ x: 0.0, y: 0.0, z: -10.0 }, 0.5) {
    #panic("reverse-Z frustum rejected visible front sphere")
  }
  if math.frustum_intersects_sphere(fr, math.Vec3{ x: 0.0, y: 0.0, z: 5.0 }, 0.5) {
    #panic("reverse-Z frustum accepted sphere behind camera")
  }

  // 3. BitSet non-multiple-of-64 masking & set ops + Ring queue
  w1: [2]u64 = [~#cast(u64, 0), ~#cast(u64, 0)]
  bs1 := bitset.make_bits(w1[..], 70) // 70 valid bits out of 128
  if bitset.count(&bs1) != 70 { #panic("bitset tail masking count failed") }
  w2: [2]u64
  bs2 := bitset.make_bits(w2[..], 70)
  bitset.set(&bs2, 3)
  bitset.set(&bs2, 69)
  if !bitset.intersects(&bs1, &bs2) { #panic("bitset intersects failed") }
  bitset.difference_with(&bs1, &bs2)
  if bitset.count(&bs1) != 68 { #panic("bitset difference failed") }

  rbuf: [8]i32
  rq := ring.make<i32>(rbuf[..])
  ring.push(&rq, 10) catch { #panic("ring push") }
  ring.push(&rq, 20) catch { #panic("ring push") }
  q0 := ring.pop(&rq) catch { #panic("ring pop") }
  if q0 != 10 { #panic("ring fifo failed") }

  // 4. Parallel ECS integration + lock-free per-worker profiling via parallel_for_indexed
  px: [EntityCount]f32
  py: [EntityCount]f32
  pz: [EntityCount]f32
  vx: [EntityCount]f32
  vy: [EntityCount]f32
  vz: [EntityCount]f32
  for i in 0..EntityCount {
    px[i] = 0.0
    py[i] = 0.0
    // Half entities in front (z = -10), half behind camera (z = +10)
    if (i & 1) == 0 {
      pz[i] = -10.0
    } else {
      pz[i] = 10.0
    }
    vx[i] = 0.1
    vy[i] = 0.0
    vz[i] = -1.0
  }
  scratches: [MaxWorkers]WorkerScratch
  for w in 0..MaxWorkers {
    scratches[w].trace = profile.trace(scratches[w].events_buf[..])
  }
  ctx := SimCtx{
    px: px[..], py: py[..], pz: pz[..],
    vx: vx[..], vy: vy[..], vz: vz[..],
    dt: 0.016,
    frustum: fr,
    scratches: scratches[..],
  }
  region {
    wp := pool.open(pool.Options{ workers: 3 }) catch { #panic("pool open") }
    defer { pool.stop(wp) catch {} }
    pool.parallel_for_indexed_raw(wp, EntityCount, 64, &ctx, #cast(fn(rawptr, usize, usize, usize), integrate_and_cull))

    total_vis: usize = 0
    total_zones: usize = 0
    for w in 0..MaxWorkers {
      total_vis += scratches[w].visible_count
      total_zones += scratches[w].trace.count
    }
    if total_vis != EntityCount / 2 { #panic("unexpected visible entity count") }
    if total_zones < 4 { #panic("expected profiler zones recorded") }

    // Verify Chrome Trace JSON output parses cleanly
    tstorage: [4096]u8
    tbuf := fmt.buffer(tstorage[..])
    profile.write_chrome_trace(&scratches[0].trace, io.buffer_writer(&tbuf)) catch { #panic("chrome trace") }
    parsed := json.parse_bytes(fmt.bytes(&tbuf)) catch { #panic("invalid chrome trace json") }
    if parsed.kind != .Object { #panic("chrome trace not object") }
    sstorage: [1024]u8
    sbuf := fmt.buffer(sstorage[..])
    profile.write_summary(&scratches[0].trace, io.buffer_writer(&sbuf)) catch { #panic("profile summary") }
    if fmt.bytes(&sbuf).len == 0 { #panic("empty summary") }

    // 5. Payload-enum ABI hash discrimination
    ha := reload.abi_hash<AbiA>()
    hb := reload.abi_hash<AbiB>()
    if ha == hb { #panic("abi_hash failed to distinguish enum payload types") }

    // 6. Tagged payload enum JSON marshal -> unmarshal round-trip!
    evs: [3]SimEvent = [
      SimEvent.Spawn(SpawnInfo{ entity_id: 42, hp: 100, tag: "boss" }),
      SimEvent.Damage(25),
      SimEvent.Clear,
    ]
    cp := Checkpoint{
      tick: 99,
      visible: total_vis,
      last_event: SimEvent.Spawn(SpawnInfo{ entity_id: 7, hp: 50, tag: "hero" }),
      events: evs[..],
    }
    raw := json.marshal(cp) catch { #panic("json marshal checkpoint") }
    cp2 := json.unmarshal<Checkpoint>(raw) catch { #panic("json unmarshal checkpoint") }
    if cp2.tick != 99 || cp2.visible != total_vis || cp2.events.len != 3 {
      #panic("checkpoint scalar mismatch")
    }
    case cp2.last_event {
      .Spawn(info) => {
        if info.entity_id != 7 || info.hp != 50 || info.tag != "hero" {
          #panic("checkpoint last_event mismatch")
        }
      }
      _ => { #panic("checkpoint last_event wrong variant") }
    }
    case cp2.events[0] {
      .Spawn(info) => {
        if info.entity_id != 42 || info.hp != 100 || info.tag != "boss" {
          #panic("events[0] mismatch")
        }
      }
      _ => { #panic("events[0] wrong variant") }
    }
    case cp2.events[1] {
      .Damage(d) => { if d != 25 { #panic("events[1] damage mismatch") } }
      _ => { #panic("events[1] wrong variant") }
    }
    case cp2.events[2] {
      .Clear => {}
      _ => { #panic("events[2] wrong variant") }
    }
    console.println("GAME_SIM_OK visible={} zones={} abi_diff=1 json_len={}", total_vis, total_zones, raw.len)
  }
}
'''

REST_SQLITE_APP = r'''use "core/encoding/json"
use "core/io"
use "core/strings"
use "std/console"
use "std/net/http"
use "std/net/http/evented"
use "std/net/socket"
use "vendor/sqlite"

struct TaskRow {
  id: i64 #meta(sqlite.Col{ name: "id" }, json.Name{ text: "id" }),
  title: str,
  done: bool,
  note: *str, // nullable SQLite TEXT column -> nil when NULL!
}

struct CreateTaskReq {
  title: str,
  note: *str,
}

struct UpdateTaskReq {
  title: str,
  done: bool,
  note: *str,
}

enum ApiReply {
  Task(TaskRow),
  Tasks([]TaskRow),
  Deleted(i64),
  Err(str),
}

struct AppState {
  router: http.Router<AppState>,
  db: sqlite.Database,
}

fn handle_list(res: *http.Response, _req: *const http.Request, st: *AppState) !io.IoErr {
  region {
    p := sqlite.prepare(st.db, "SELECT id, title, done, note FROM tasks ORDER BY id") catch {
      try http.json_value(res, http.StatusInternalServerError, ApiReply.Err("prepare failed"))
      return
    }
    defer sqlite.finalize(&p.statement)
    rows := sqlite.query_all<TaskRow>(&p.statement) catch {
      try http.json_value(res, http.StatusInternalServerError, ApiReply.Err("query failed"))
      return
    }
    try http.json_value(res, http.StatusOk, ApiReply.Tasks(rows))
  }
}

fn handle_create(res: *http.Response, req: *const http.Request, st: *AppState) !io.IoErr {
  region {
    body := http.read_json<CreateTaskReq>(req) catch {
      try http.json_value(res, http.StatusBadRequest, ApiReply.Err("bad json"))
      return
    }
    if body.note != nil {
      p := try sqlite.prepare(st.db, "INSERT INTO tasks(title, done, note) VALUES(?1, 0, ?2)")
      defer sqlite.finalize(&p.statement)
      _ = try sqlite.run(&p.statement, body.title, body.note.*)
    } else {
      p := try sqlite.prepare(st.db, "INSERT INTO tasks(title, done, note) VALUES(?1, 0, NULL)")
      defer sqlite.finalize(&p.statement)
      _ = try sqlite.run(&p.statement, body.title)
    }
    q := try sqlite.prepare(st.db, "SELECT id, title, done, note FROM tasks WHERE id = last_insert_rowid()")
    defer sqlite.finalize(&q.statement)
    row := try sqlite.query_one<TaskRow>(&q.statement)
    try http.json_value(res, http.StatusCreated, ApiReply.Task(row))
  }
}

fn handle_update(res: *http.Response, req: *const http.Request, st: *AppState) !io.IoErr {
  region {
    id := http.param_as<i64>(req, "id") catch {
      try http.json_value(res, http.StatusBadRequest, ApiReply.Err("bad id"))
      return
    }
    body := http.read_json<UpdateTaskReq>(req) catch {
      try http.json_value(res, http.StatusBadRequest, ApiReply.Err("bad json"))
      return
    }
    done_i: i64 = 0
    if body.done { done_i = 1 }
    if body.note != nil {
      u := try sqlite.prepare(st.db, "UPDATE tasks SET title = ?1, done = ?2, note = ?3 WHERE id = ?4")
      defer sqlite.finalize(&u.statement)
      _ = try sqlite.run(&u.statement, body.title, done_i, body.note.*, id)
    } else {
      u := try sqlite.prepare(st.db, "UPDATE tasks SET title = ?1, done = ?2, note = NULL WHERE id = ?3")
      defer sqlite.finalize(&u.statement)
      _ = try sqlite.run(&u.statement, body.title, done_i, id)
    }
    q := try sqlite.prepare(st.db, "SELECT id, title, done, note FROM tasks WHERE id = ?1")
    defer sqlite.finalize(&q.statement)
    row := sqlite.query_one<TaskRow>(&q.statement, id) catch {
      try http.json_value(res, http.StatusNotFound, ApiReply.Err("not found"))
      return
    }
    try http.json_value(res, http.StatusOk, ApiReply.Task(row))
  }
}

fn handle_delete(res: *http.Response, req: *const http.Request, st: *AppState) !io.IoErr {
  region {
    id := http.param_as<i64>(req, "id") catch {
      try http.json_value(res, http.StatusBadRequest, ApiReply.Err("bad id"))
      return
    }
    d := try sqlite.prepare(st.db, "DELETE FROM tasks WHERE id = ?1")
    defer sqlite.finalize(&d.statement)
    _ = try sqlite.run(&d.statement, id)
    try http.json_value(res, http.StatusOk, ApiReply.Deleted(id))
  }
}

fn dispatch_req(res: *http.Response, req: *const http.Request, st: *AppState) !io.IoErr {
  try http.dispatch(&st.router, res, req)
}

fn main() !io.IoErr {
  routes: [4]http.Route<AppState> = [
    http.get("/tasks", handle_list),
    http.post("/tasks", handle_create),
    http.put("/tasks/:id", handle_update),
    http.delete("/tasks/:id", handle_delete),
  ]
  config := evented.default_config()
  region {
    state := #alloc(AppState)
    state.db = try sqlite.open(":memory:")
    defer sqlite.close(&state.db)
    try sqlite.execute_str(state.db, "CREATE TABLE tasks (id INTEGER PRIMARY KEY AUTOINCREMENT, title TEXT NOT NULL, done INTEGER NOT NULL, note TEXT)")
    state.router = http.router(routes[..], state)
    if state.router.failed { #panic("bad routes") }

    workers := #alloc_many(evented.Worker, 1)
    try evented.start_shared(workers, socket.ipv4(127, 0, 0, 1, 0), 32, config, dispatch_req, state)
    defer {
      evented.stop(workers)
      evented.join(workers) catch {}
    }
    port := evented.local_port(workers)
    base := strings.format("http://127.0.0.1:{}", port)

    // 1. POST task 1 with NULL note
    r1 := try http.client_post_json<ApiReply>(strings.format("{}/tasks", base), CreateTaskReq{ title: "ship v1", note: nil })
    id1: i64 = 0
    case r1 {
      .Task(t) => {
        if t.title != "ship v1" || t.done || t.note != nil { #panic("task1 mismatch") }
        id1 = t.id
      }
      _ => { #panic("expected Task reply for r1") }
    }

    // 2. POST task 2 with non-NULL note
    n2: str = "high priority"
    r2 := try http.client_post_json<ApiReply>(strings.format("{}/tasks", base), CreateTaskReq{ title: "write tests", note: &n2 })
    id2: i64 = 0
    case r2 {
      .Task(t) => {
        if t.title != "write tests" || t.note == nil || t.note.* != "high priority" { #panic("task2 mismatch") }
        id2 = t.id
      }
      _ => { #panic("expected Task reply for r2") }
    }

    // 3. PUT update task 1 -> done=true + non-NULL note
    n1_upd: str = "completed"
    r3 := try http.client_put_json<ApiReply>(
      strings.format("{}/tasks/{}", base, id1),
      UpdateTaskReq{ title: "ship v1", done: true, note: &n1_upd },
    )
    case r3 {
      .Task(t) => {
        if !t.done || t.note == nil || t.note.* != "completed" { #panic("put update mismatch") }
      }
      _ => { #panic("expected Task reply for PUT") }
    }

    // 4. GET /tasks -> verify 2 rows
    r4 := try http.client_get_json<ApiReply>(strings.format("{}/tasks", base))
    case r4 {
      .Tasks(rows) => {
        if rows.len != 2 || !rows[0].done || rows[1].done { #panic("get list mismatch") }
      }
      _ => { #panic("expected Tasks reply") }
    }

    // 5. DELETE /tasks/:id -> verify deleted id
    r5 := try http.client_delete_json<ApiReply>(strings.format("{}/tasks/{}", base, id2))
    case r5 {
      .Deleted(did) => {
        if did != id2 { #panic("delete id mismatch") }
      }
      _ => { #panic("expected Deleted reply") }
    }

    // 6. GET /tasks -> verify 1 remaining row
    r6 := try http.client_get_json<ApiReply>(strings.format("{}/tasks", base))
    case r6 {
      .Tasks(rows) => {
        if rows.len != 1 || rows[0].id != id1 { #panic("post-delete list mismatch") }
      }
      _ => { #panic("expected Tasks reply after delete") }
    }

    console.println("REST_SQLITE_OK id1={} id2={}", id1, id2)
  }
}
'''

DSP_FINANCE_APP = r'''use "core/fmt"
use "core/math"
use "core/math/complex"
use "core/math/decimal"
use "std/console"

const N: usize = 256

fn main() ! {
  // --- Part 1: Audio DSP f32 FFT32 spectrum analysis + low-pass filter ---
  sig: [N]complex.Complex32
  clean_ref: [N]f32
  for i in 0..N {
    t := #cast(f64, i) / #cast(f64, N)
    clean := #cast(f32, math.cos(math.Tau * 8.0 * t) + 0.5 * math.cos(math.Tau * 32.0 * t))
    noise := #cast(f32, 0.75 * math.cos(math.Tau * 96.0 * t))
    clean_ref[i] = clean
    sig[i] = complex.c32(clean + noise, 0.0)
  }
  complex.fft32(sig[..])
  // Verify expected spectral peaks at bins 8, 32, and 96
  p8 := complex.abs32(sig[8])
  p32 := complex.abs32(sig[32])
  p96 := complex.abs32(sig[96])
  if p8 < 120.0 || p32 < 60.0 || p96 < 90.0 {
    #panic("fft32 spectral peaks missing")
  }
  // Brick-wall low-pass filter: zero frequencies above bin 48 (respecting conjugate symmetry)
  for k in 49..(N - 48) {
    sig[k] = complex.c32(0.0, 0.0)
  }
  complex.ifft32(sig[..])
  max_err: f32 = 0.0
  for i in 0..N {
    err := math.abs(sig[i].re - clean_ref[i])
    if err > max_err { max_err = err }
  }
  if max_err > 1.0e-3 { #panic("ifft32 reconstruction error too large") }

  // Overflow-safe Smith's formula complex.div at 1e200 magnitude
  big_a := complex.c64(3.0e200, 4.0e200)
  big_b := complex.c64(1.0e200, 2.0e200)
  big_q := complex.div(big_a, big_b)
  // (3+4i)/(1+2i) = (11 - 2i)/5 = 2.2 - 0.4i
  if math.abs(big_q.re - 2.2) > 1.0e-9 || math.abs(big_q.im - (-0.4)) > 1.0e-9 {
    #panic("overflow-safe complex.div failed")
  }

  // --- Part 2: Exact-Decimal Invoice & Tax Engine ---
  item1 := decimal.parse("19.99") catch { #panic("parse") }
  qty1 := decimal.from_int(3)
  item2 := decimal.parse("149.50") catch { #panic("parse") }
  tax_rate := decimal.parse("0.07875") catch { #panic("parse") }

  sub1 := decimal.mul(item1, qty1) catch { #panic("mul") }       // 59.97
  subtotal := decimal.add(sub1, item2) catch { #panic("add") }   // 209.47
  raw_tax := decimal.mul(subtotal, tax_rate) catch { #panic("mul") } // 16.4957625
  tax := decimal.rescale(raw_tax, 2, .HalfEven) catch { #panic("rescale") } // 16.50
  total := decimal.add(subtotal, tax) catch { #panic("add") }    // 225.97

  expected_total := decimal.parse("225.9700") catch { #panic("parse") }
  if !decimal.equal(total, expected_total) { #panic("decimal equal across scales failed") }
  norm := decimal.normalize(expected_total)
  if norm.scale != 2 { #panic("decimal normalize failed") }

  // Monthly split: 225.97 / 12 rounded HalfEven to cents = 18.83
  twelve := decimal.from_int(12)
  monthly := decimal.div_round(total, twelve, 2, .HalfEven) catch { #panic("div_round") }
  if !decimal.equal(monthly, decimal.parse("18.83") catch { #panic("p") }) {
    #panic("monthly HalfEven payment mismatch")
  }

  // Edge case: format math.min_value<i128>() without negation overflow
  min_d := decimal.from_parts(math.min_value<i128>(), 2) catch { #panic("from_parts min") }
  mbuf_raw: [64]u8
  buf := fmt.buffer(mbuf_raw[..])
  decimal.write(&buf, min_d)
  min_s := #cast(str, fmt.bytes(&buf))
  if min_s != "-1701411834604692317316873037158841057.28" {
    #panic("min i128 decimal write failed")
  }
  tbuf_raw: [32]u8
  tbuf := fmt.buffer(tbuf_raw[..])
  decimal.write(&tbuf, total)
  console.println("DSP_FINANCE_OK total={} err_ok=1 big_re={}", #cast(str, fmt.bytes(&tbuf)), #cast(i64, big_q.re * 10.0))
}
'''


class RealWorldAppsTests(unittest.TestCase):
    def _build_and_run(self, name: str, source: str, expected_token: str):
        with tempfile.TemporaryDirectory(prefix=f'dyn-app-{name}-') as td:
            p = Path(td) / 'main.dyn'
            p.write_text(source, encoding='utf-8')
            vet = subprocess.run([DYN, 'vet', str(p)], capture_output=True, text=True, timeout=60)
            self.assertEqual(vet.returncode, 0, f'{name} vet failed:\n{vet.stderr}\n{vet.stdout}')
            for mode, flags in [('debug', []), ('release', ['--release'])]:
                out_bin = Path(td) / f'{name}-{mode}'
                b = subprocess.run(
                    [DYN, 'build', '--no-cache', *flags, str(p), '-o', str(out_bin)],
                    capture_output=True, text=True, timeout=90,
                )
                self.assertEqual(b.returncode, 0, f'{name} ({mode}) build failed:\n{b.stderr}\n{b.stdout}')
                r = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, f'{name} ({mode}) run failed:\n{r.stderr}\n{r.stdout}')
                self.assertIn(expected_token, r.stdout, f'{name} ({mode}) output: {r.stdout}')

    def test_game_sim_app(self):
        self._build_and_run('game_sim', GAME_SIM_APP, 'GAME_SIM_OK visible=256')

    def test_rest_sqlite_app(self):
        self._build_and_run('rest_sqlite', REST_SQLITE_APP, 'REST_SQLITE_OK id1=1 id2=2')

    def test_dsp_finance_app(self):
        self._build_and_run('dsp_finance', DSP_FINANCE_APP, 'DSP_FINANCE_OK total=225.97')


if __name__ == '__main__':
    unittest.main()
