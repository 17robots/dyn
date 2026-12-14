#!/usr/bin/env python3
"""Verify Phase 5 unified <T>x<N> vectors, scalar broadcast, .x/.y/.z/.w, swizzles,
natural alignment, and core/math Vec2/Vec3/Vec4/Vec2i aliases."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

SOURCE = r'''
use math "core/math"
use console "std/console"

fn check(ok: bool, msg: []const u8) {
  if !ok { #panic(msg) }
}

struct Vertex {
  pos: f32x3,
  uv: f32x2,
  color: u8x4,
}

fn make_vec3(calls: *i32) f32x3 {
  calls.* += 1
  return f32x3{ x: 1.0, y: 2.0, z: 3.0 }
}

fn main() {
  // Size and alignment checks (GPU / C vertex buffer layout).
  check(#sizeof(f32x2) == 8 && #alignof(f32x2) == 4, "f32x2 layout")
  check(#sizeof(f32x3) == 12 && #alignof(f32x3) == 4, "f32x3 layout")
  check(#sizeof(f32x4) == 16 && #alignof(f32x4) == 16, "f32x4 layout")
  check(#sizeof(f64x3) == 24 && #alignof(f64x3) == 8, "f64x3 layout")
  check(#sizeof(i32x2) == 8 && #alignof(i32x2) == 4, "i32x2 layout")
  check(#sizeof(i32x3) == 12 && #alignof(i32x3) == 4, "i32x3 layout")
  check(#sizeof(u32x2) == 8 && #alignof(u32x2) == 4, "u32x2 layout")
  check(#sizeof(u32x3) == 12 && #alignof(u32x3) == 4, "u32x3 layout")
  check(#sizeof(u8x4) == 4 && #alignof(u8x4) == 1, "u8x4 layout")
  check(#sizeof(Vertex) == 24, "Vertex packed layout")

  // Construction: array literal, named component literal, target-typed .{...}
  a: f32x3 = [1.0, 2.0, 3.0]
  b := f32x3{ x: 4.0, y: 5.0, z: 6.0 }
  c: f32x3 = .{ x: 10.0, z: 30.0 }
  check(c.x == 10.0 && c.y == 0.0 && c.z == 30.0, "omitted component zero")

  // Vector + vector and scalar broadcast (both orders and literals)
  sum := a + b
  check(sum == f32x3{ x: 5.0, y: 7.0, z: 9.0 }, "f32x3 add")
  dt: f32 = 0.5
  scaled := b * dt
  check(scaled.x == 2.0 && scaled.y == 2.5 && scaled.z == 3.0, "v * s")
  scaled2 := dt * b
  check(scaled == scaled2, "s * v")
  lit_scaled := a * 2.0 + 1.0
  check(lit_scaled.x == 3.0 && lit_scaled.y == 5.0 && lit_scaled.z == 7.0, "v * lit + lit")
  rev_sub := 10.0 - a
  check(rev_sub.x == 9.0 && rev_sub.y == 8.0 && rev_sub.z == 7.0, "lit - v")
  div := b / 2.0
  check(div.x == 2.0 && div.y == 2.5 && div.z == 3.0, "v / lit")

  // Compound assignment with scalar broadcast and vector
  pos := f32x3{ x: 1.0, y: 2.0, z: 3.0 }
  pos += a * dt
  check(pos.x == 1.5 && pos.y == 3.0 && pos.z == 4.5, "v += vec")
  pos *= 2.0
  check(pos.x == 3.0 && pos.y == 6.0 && pos.z == 9.0, "v *= scalar")
  pos.y = 12.0
  pos.z += 1.0
  check(pos.x == 3.0 && pos.y == 12.0 && pos.z == 10.0, "component lvalue")

  // Pointer auto-deref on components and swizzles
  p := &pos
  p.x = 7.0
  check(pos.x == 7.0, "ptr.x lvalue")
  pxy := p.xy
  check(pxy.x == 7.0 && pxy.y == 12.0, "ptr.xy swizzle")

  // Swizzles (2, 3, 4 lanes, reorder, duplicate, evaluate base once!)
  s2 := a.xz
  check(s2 == f32x2{ x: 1.0, y: 3.0 }, "xz swizzle")
  s3 := a.zyx
  check(s3 == f32x3{ x: 3.0, y: 2.0, z: 1.0 }, "zyx swizzle")
  s4 := a.xyxz
  check(s4 == f32x4{ x: 1.0, y: 2.0, z: 1.0, w: 3.0 }, "xyxz swizzle")
  calls: i32 = 0
  once := make_vec3(&calls).zyx
  check(calls == 1 && once.x == 3.0 && once.y == 2.0 && once.z == 1.0, "swizzle eval once")

  // Integer and f64 vectors + u8x4
  iv := i32x3{ x: 2, y: -3, z: 4 }
  iv2 := iv * 3 + 1
  check(iv2.x == 7 && iv2.y == -8 && iv2.z == 13, "i32x3 broadcast")
  uv := u32x2{ x: 10, y: 20 } + 5
  check(uv.x == 15 && uv.y == 25, "u32x2 broadcast")
  dv := f64x3{ x: 1.5, y: 2.5, z: 3.5 } * 2.0
  check(dv.x == 3.0 && dv.y == 5.0 && dv.z == 7.0, "f64x3 broadcast")
  rgba := u8x4{ x: 255, y: 128, z: 64, w: 255 }
  check(rgba.x == 255 && rgba.y == 128 && rgba.z == 64 && rgba.w == 255, "u8x4")

  // core/math Vec2/Vec3/Vec4/Vec2i aliases are unified with <T>x<N>
  mv: math.Vec3 = a + b
  check(math.vec3_dot(mv, f32x3{ x: 1.0, y: 0.0, z: 0.0 }) == 5.0, "math.Vec3 == f32x3")
  v2: math.Vec2 = mv.xy
  check(v2.x == 5.0 && v2.y == 7.0, "math.Vec2 == f32x2")
  v4: math.Vec4 = math.Vec4{ x: 1.0, y: 2.0, z: 3.0, w: 4.0 } * 2.0
  check(v4.w == 8.0 && v4.xyz == f32x3{ x: 2.0, y: 4.0, z: 6.0 }, "math.Vec4 == f32x4")
  vi: math.Vec2i = i32x2{ x: 3, y: 4 }
  check(math.vec2i_dot(vi, vi) == 25, "math.Vec2i == i32x2")

  // Address of vector component works
  px := &pos.x
  px.* = 99.0
  check(pos.x == 99.0, "&pos.x")

  console.println("PASS vector math")
}
'''

ERRORS = [
    ("swizzle lvalue", "fn main() {\n  v := f32x3{ x: 1.0, y: 2.0, z: 3.0 }\n  v.xy = f32x2{ x: 4.0, y: 5.0 }\n}\n", "not assignable"),
    ("out of range component", "fn main() {\n  v := f32x2{ x: 1.0, y: 2.0 }\n  _ = v.z\n}\n", "no component 'z'"),
    ("no rgba alias", "fn main() {\n  v := f32x4{ x: 1.0, y: 2.0, z: 3.0, w: 4.0 }\n  _ = v.r\n}\n", "no component 'r'"),
]

with tempfile.TemporaryDirectory(prefix='dyn-vector-math-') as tmp:
    work = Path(tmp)
    (work / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        out = work / ('prog-' + mode[2:])
        subprocess.run([DYN, 'build', str(work), mode, '--quiet', '--no-cache',
                        '--output', str(out)], cwd=ROOT, env=ENV, check=True, timeout=120)
        res = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
        assert res.returncode == 0, (mode, res.returncode, res.stdout, res.stderr)
        assert 'PASS vector math' in res.stdout, (mode, res.stdout, res.stderr)
    # Also verify wasm32-wasi codegen compiles cleanly.
    subprocess.run([DYN, 'build', str(work), '--target', 'wasm32-wasi', '--no-link',
                    '--quiet', '--no-cache', '--output', str(work / 'wasm.o')],
                   cwd=ROOT, env=ENV, check=True, timeout=120)
    for label, src, expect in ERRORS:
        ep = work / ('err-' + label.replace(' ', '-'))
        ep.mkdir()
        (ep / 'main.dyn').write_text(src)
        r = subprocess.run([DYN, 'check', str(ep)], cwd=ROOT, env=ENV, capture_output=True, text=True)
        assert r.returncode != 0 and expect in (r.stdout + r.stderr), (label, r.returncode, r.stdout, r.stderr)
print('PASS vector math (debug/release/wasm/errors)')
