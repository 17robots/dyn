#!/usr/bin/env python3
"""Verify 128-bit SIMD scalar broadcast and plain-struct core/math Vec2/Vec3/Vec4/Vec2i,
and confirm removed scalar pseudo-vectors and SIMD .x/swizzle magic are rejected."""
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
  pos: math.Vec3,
  uv: math.Vec2,
  color: [4]u8,
}

fn main() {
  // Plain-struct math vector layout (GPU / C vertex buffer layout).
  check(#typeof(math.Vec2).size == 8 && #typeof(math.Vec2).alignment == 4, "Vec2 layout")
  check(#typeof(math.Vec3).size == 12 && #typeof(math.Vec3).alignment == 4, "Vec3 layout")
  check(#typeof(math.Vec4).size == 16 && #typeof(math.Vec4).alignment == 4, "Vec4 layout")
  check(#typeof(math.Vec2i).size == 8 && #typeof(math.Vec2i).alignment == 4, "Vec2i layout")
  check(#typeof(f32x4).size == 16 && #typeof(f32x4).alignment == 16, "f32x4 layout")
  check(#typeof(Vertex).size == 24, "Vertex packed layout")

  // Plain-struct core/math operations
  a := math.Vec3{ x: 1.0, y: 2.0, z: 3.0 }
  b := math.Vec3{ x: 4.0, y: 5.0, z: 6.0 }
  sum := math.vec3_add(a, b)
  check(sum.x == 5.0 && sum.y == 7.0 && sum.z == 9.0, "vec3_add")
  check(math.vec3_dot(sum, math.Vec3{ x: 1.0, y: 0.0, z: 0.0 }) == 5.0, "vec3_dot")
  v2 := math.Vec2{ x: sum.x, y: sum.y }
  check(v2.x == 5.0 && v2.y == 7.0, "Vec2 fields")
  v4 := math.vec4_scale(math.Vec4{ x: 1.0, y: 2.0, z: 3.0, w: 4.0 }, 2.0)
  check(v4.w == 8.0 && v4.x == 2.0 && v4.y == 4.0 && v4.z == 6.0, "vec4_scale")
  vi := math.Vec2i{ x: 3, y: 4 }
  check(math.vec2i_dot(vi, vi) == 25, "vec2i_dot")

  // 128-bit SIMD vector arithmetic and scalar broadcast
  va: f32x4 = [1.0, 2.0, 3.0, 4.0]
  vb: f32x4 = [4.0, 5.0, 6.0, 7.0]
  dt: f32 = 0.5
  scaled := vb * dt
  check(scaled == [2.0, 2.5, 3.0, 3.5], "v * s")
  scaled2 := dt * vb
  check(scaled == scaled2, "s * v")
  lit_scaled := va * 2.0 + 1.0
  check(lit_scaled == [3.0, 5.0, 7.0, 9.0], "v * lit + lit")
  rev_sub := 10.0 - va
  check(rev_sub == [9.0, 8.0, 7.0, 6.0], "lit - v")
  div := vb / 2.0
  check(div == [2.0, 2.5, 3.0, 3.5], "v / lit")

  // Compound assignment with scalar broadcast and vector
  pos: f32x4 = [1.0, 2.0, 3.0, 4.0]
  pos += va * dt
  check(pos == [1.5, 3.0, 4.5, 6.0], "v += vec")
  pos *= 2.0
  check(pos == [3.0, 6.0, 9.0, 12.0], "v *= scalar")
  pos[1] = 12.0
  pos[2] += 1.0
  check(pos[0] == 3.0 && pos[1] == 12.0 && pos[2] == 10.0, "lane lvalue")

  // Integer and f64 128-bit vectors
  iv: i32x4 = [2, -3, 4, 5]
  iv2 := iv * 3 + 1
  check(iv2 == [7, -8, 13, 16], "i32x4 broadcast")
  uv: u32x4 = [10, 20, 30, 40] + 5
  check(uv == [15, 25, 35, 45], "u32x4 broadcast")
  dv: f64x2 = [1.5, 2.5] * 2.0
  check(dv == [3.0, 5.0], "f64x2 broadcast")

  console.println("PASS vector math")
}
'''

ERRORS = [
    ("removed f32x3", "fn main() {\n  v: f32x3 = [1.0, 2.0, 3.0]\n  _ = v\n}\n", "unknown or invalid local type"),
    ("removed f32x8", "fn main() {\n  v: f32x8\n  _ = v\n}\n", "unknown or invalid local type"),
    ("no component field", "fn main() {\n  v: f32x4 = [1.0, 2.0, 3.0, 4.0]\n  _ = v.x\n}\n", "field access requires struct"),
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
