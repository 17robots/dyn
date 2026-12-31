#!/usr/bin/env python3
"""End-to-end multi-domain stress test combining:
- dyn bind (anonymous nested structs/unions + float #define constants)
- Explicit parallel arrays + SIMD f32x4 + core/math (reverse-Z, Quat slerp, Frustum, f16, FFT, Decimal)
- Caller-slice stack containers (BitSet with #popcnt/#ctz, Ring<u64>, slice.swap_remove)
- std/thread/pool parallel_for + std/profile Chrome Trace JSON + std/sync CancelToken
- std/dynlib/reload recursive abi_hash + core/encoding/json #meta(Skip/Name/OmitEmpty)
"""

def _with_raw(s): return s if s.lstrip().startswith(("#file(raw)", "#!")) else "#file(raw)\n" + s
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

HEADER = r'''
#include <stdint.h>

#define ENGINE_PI 3.141592653589793
#define ENGINE_HALF 0.5f
#define ENGINE_NEG_EPS (-1e-4f)
#define ENGINE_FLAG_ALL ((1u << 0) | (1u << 2))

typedef struct EngineEvent {
  uint32_t kind;
  struct {
    float x;
    float y;
  } pos;
  union {
    uint32_t code;
    float scalar;
  };
} EngineEvent;
'''

MAIN_SRC = r'''#file(raw)
use "core/math"
use "core/math/complex"
use "core/math/decimal"
use "core/container/bitset"
use "core/container/ring"
use "core/slice"
use "core/encoding/json"
use "core/fmt"
use "core/io"
use "core/panic"
use "std/thread/pool"
use "std/profile"
use "std/sync"
use "std/dynlib/reload"
use "std/console"
use cbind "./cbind"

struct Entities {
  px: [..]f32,
  py: [..]f32,
  pz: [..]f32,
  vx: [..]f32,
  vy: [..]f32,
  vz: [..]f32,
  hp: [..]u16,
}

struct Entity {
  px: f32,
  py: f32,
  pz: f32,
  vx: f32,
  vy: f32,
  vz: f32,
  hp: f16_packed,
}

type f16_packed = u16

struct SimCtx {
  px: []f32,
  py: []f32,
  pz: []f32,
  vx: []const f32,
  vy: []const f32,
  vz: []const f32,
  dt: f32,
  tok: *const sync.CancelToken,
  tr: *profile.Trace,
}

fn integrate_chunk(ctx: *SimCtx, start: usize, end: usize) {
  sp := profile.begin_cat("integrate", "sim")
  dt := ctx.dt
  i := start
  dt4: f32x4 = [dt, dt, dt, dt]
  for i + 4 <= end {
    if sync.is_cancelled(ctx.tok) { break }
    px4: f32x4 = [ctx.px[i], ctx.px[i + 1], ctx.px[i + 2], ctx.px[i + 3]]
    vx4: f32x4 = [ctx.vx[i], ctx.vx[i + 1], ctx.vx[i + 2], ctx.vx[i + 3]]
    nx4 := #fma(vx4, dt4, px4)
    ctx.px[i] = nx4[0]
    ctx.px[i + 1] = nx4[1]
    ctx.px[i + 2] = nx4[2]
    ctx.px[i + 3] = nx4[3]
    for k in 0..4 {
      ctx.py[i + k] += ctx.vy[i + k] * dt
      ctx.pz[i + k] += ctx.vz[i + k] * dt
    }
    i += 4
  }
  for i < end {
    ctx.px[i] += ctx.vx[i] * dt
    ctx.py[i] += ctx.vy[i] * dt
    ctx.pz[i] += ctx.vz[i] * dt
    i += 1
  }
  profile.finish_sync(ctx.tr, sp, 1)
}

enum SavePayload {
  Empty,
  Score(i64),
}

struct FrameSummary {
  frame_id: u64 #meta(json.Name{ text: "frame" }),
  culled: usize,
  note: str #meta(json.OmitEmpty{}),
  internal_ptr: usize #meta(json.Skip{}),
  payload: SavePayload,
}

fn main() {
  // 1. Verify dyn bind generated anonymous nested struct/union + float #defines
  panic.assert(cbind.ENGINE_PI > 3.14159 && cbind.ENGINE_PI < 3.1416, "bind f64 macro")
  panic.assert(cbind.ENGINE_HALF == 0.5, "bind f32 macro")
  panic.assert(cbind.ENGINE_NEG_EPS < 0.0 && cbind.ENGINE_NEG_EPS > -0.001, "bind neg f32 macro")
  panic.assert(cbind.ENGINE_FLAG_ALL == 5, "bind expr macro")
  ev := cbind.EngineEvent{ kind: 7 }
  ev.pos.x = 3.0
  ev.pos.y = 4.0
  ev.anon_1.code = 42
  panic.assert(ev.kind == 7 && ev.pos.x == 3.0 && ev.anon_1.code == 42, "bind anon nested struct+union")
  panic.assert(#typeof(cbind.EngineEvent).size == 16, "bind EngineEvent C ABI size")

  region r {
    // 2. Explicit parallel arrays + parallel_for + SIMD + Frustum culling + f16 + BitSet + Ring
    p := pool.open(pool.Options{ workers: 4, capacity: 32 }) catch { #panic("pool.open") }
    defer { pool.stop(p) catch {} }

    count: usize = 10000
    ents: Entities
    #reserve(&ents.px, count)
    #reserve(&ents.py, count)
    #reserve(&ents.pz, count)
    #reserve(&ents.vx, count)
    #reserve(&ents.vy, count)
    #reserve(&ents.vz, count)
    #reserve(&ents.hp, count)
    for i in 0..count {
      f := #cast(f32, i % 100) * 0.1
      #push(&ents.px, f)
      #push(&ents.py, 0.0)
      #push(&ents.pz, -5.0 - f * 0.2)
      #push(&ents.vx, 2.0)
      #push(&ents.vy, 1.0)
      #push(&ents.vz, -0.5)
      #push(&ents.hp, math.f16_from_f32(100.0))
    }
    panic.assert(math.f16_to_f32(ents.hp[0]) == 100.0, "f16 roundtrip")

    ev_buf: [64]profile.Event
    tr := profile.trace(ev_buf[..])
    tok: sync.CancelToken
    sctx := SimCtx{
      px: ents.px[..], py: ents.py[..], pz: ents.pz[..],
      vx: ents.vx[..], vy: ents.vy[..], vz: ents.vz[..],
      dt: 0.5, tok: &tok, tr: &tr,
    }
    pool.parallel_for_raw(p, count, 2000, &sctx, #cast(fn(rawptr, usize, usize), integrate_chunk))
    panic.assert(math.abs(ents.px[0] - 1.0) < 0.0001, "simd parallel integrate")
    panic.assert(math.abs(ents.py[9999] - 0.5) < 0.0001, "parallel integrate tail")

    // Reverse-Z projection + Frustum culling
    proj := math.mat4_perspective_infinite_reverse_z(1.0472, 16.0 / 9.0, 0.1)
    fr := math.frustum_from_view_proj(proj)
    visible: usize = 0
    for i in 0..256 {
      box := math.Aabb{
        min: math.Vec3{ x: ents.px[i] - 0.5, y: ents.py[i] - 0.5, z: ents.pz[i] - 0.5 },
        max: math.Vec3{ x: ents.px[i] + 0.5, y: ents.py[i] + 0.5, z: ents.pz[i] + 0.5 },
      }
      if math.frustum_intersects_aabb(fr, box) { visible += 1 }
    }
    panic.assert(visible > 0, "frustum culling")

    // Caller-slice zero-alloc stack containers: BitSet (256 bits) + Ring<u64> + slice.swap_remove
    arch_words: [4]u64
    arch := bitset.make(arch_words[..])
    bitset.set(&arch, 1)
    bitset.set(&arch, 65)
    bitset.set(&arch, 255)
    panic.assert(bitset.count(&arch) == 3, "bitset popcnt")
    panic.assert((bitset.first_set(&arch) catch { #panic("first_set") }) == 1, "bitset ctz")
    panic.assert((bitset.next_set(&arch, 2) catch { #panic("next_set") }) == 65, "bitset next_set")
    neighbors: [..]u32
    #push(&neighbors, 11)
    #push(&neighbors, 22)
    #push(&neighbors, 33)
    removed_n := slice.swap_remove(&neighbors, 0)
    panic.assert(removed_n == 11 && neighbors.len == 2 && neighbors[0] == 33, "slice.swap_remove")
    ring_buf: [64]u64
    q := ring.make<u64>(ring_buf[..])
    ring.push(&q, 9001) catch { #panic("ring push") }
    panic.assert((ring.pop(&q) catch { #panic("ring pop") }) == 9001, "ring pop")

    // 3. Scientific/DSP: 64-point FFT -> IFFT roundtrip
    sig: [64]complex.Complex64
    for i in 0..64 {
      sig[i] = complex.Complex64{ re: math.sin(#cast(f64, i) * 0.25), im: 0.0 }
    }
    orig0 := sig[7].re
    complex.fft(sig[..])
    complex.ifft(sig[..])
    panic.assert(math.abs(sig[7].re - orig0) < 1e-12, "fft roundtrip")

    // 4. Finance: exact base-10 Decimal
    price := decimal.parse("19.99") catch { #panic("dec parse") }
    tax := decimal.parse("1.0825") catch { #panic("dec parse") }
    total := decimal.mul(price, tax) catch { #panic("dec mul") }
    rounded := decimal.rescale(total, 2, .HalfEven) catch { #panic("dec rescale") }
    d_buf: [64]u8
    db := fmt.buffer(d_buf[..])
    decimal.write(&db, rounded)
    panic.assert(fmt.text(&db) == "21.64", "decimal HalfEven finance")

    // 5. Hot-reload ABI hash + comptime JSON + Chrome Trace export
    h1 := reload.abi_hash<FrameSummary>()
    h2 := reload.abi_hash<Entity>()
    panic.assert(h1 != 0 && h1 != h2, "reload abi_hash distinct")

    summary := FrameSummary{
      frame_id: 120,
      culled: count - visible,
      note: "",
      internal_ptr: 0xdeadbeef,
      payload: .Score(4200),
    }
    js := json.marshal(summary) catch { #panic("marshal") }
    parsed := json.parse(js) catch { #panic("parse summary") }
    panic.assert((json.get<i64>(parsed, "frame") catch { #panic("frame") }) == 120, "json Name")
    panic.assert(json.is_missing(json.object_get(parsed, "note")), "json OmitEmpty")
    panic.assert(json.is_missing(json.object_get(parsed, "internal_ptr")), "json Skip")

    profile.counter(&tr, "visible", #cast(i64, visible))
    ct_buf: [8192]u8
    cb := fmt.buffer(ct_buf[..])
    profile.write_chrome_trace(&tr, io.buffer_writer(&cb)) catch { #panic("chrome trace") }
    ct_parsed := json.parse(fmt.text(&cb)) catch { #panic("parse chrome trace") }
    panic.assert(json.count(json.object_get(ct_parsed, "traceEvents")) >= 6, "chrome trace events")
  }
  console.println("OK all domains stress")
}
'''

def main():
    with tempfile.TemporaryDirectory(prefix='dyn-all-domains-') as tmp:
        tmp_path = pathlib.Path(tmp)
        hdr = tmp_path / 'engine.h'
        hdr.write_text(HEADER)
        proj = tmp_path / 'app'
        proj.mkdir()
        cbind_dir = proj / 'cbind'
        cbind_dir.mkdir()
        bound_dyn = cbind_dir / 'cbind.dyn'

        # Run dyn bind to generate bindings for engine.h
        subprocess.run(
            [DYN, 'bind', str(hdr), '--output', str(bound_dyn)],
            env=ENV, check=True,
        )
        bound_text = bound_dyn.read_text()
        assert 'ENGINE_PI: f64' in bound_text, bound_text
        assert 'ENGINE_HALF: f32' in bound_text, bound_text
        assert 'pub struct EngineEvent' in bound_text, bound_text
        assert 'unsupported' not in bound_text.lower(), bound_text

        (proj / 'main.dyn').write_text(_with_raw(MAIN_SRC))
        for mode in ('--debug', '--release'):
            out = tmp_path / f'stress{mode}'
            subprocess.run(
                [DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                env=ENV, check=True,
            )
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'OK all domains stress' in res.stdout, res.stdout
    print('PASS all-domains stress test (bind + parallel arrays + SIMD + BitSet/Ring + parallel_for + profiler + FFT + Decimal + JSON + reload)')

if __name__ == '__main__':
    main()
