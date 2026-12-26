#!/usr/bin/env python3
"""Tests expanded core/math: Vulkan/WebGPU [0,1] & reverse-Z projections,
SIMD Mat4, Quat slerp/rotate, Transform/Aabb/Ray/Plane/Frustum, IEEE-754 f16,
core/math/complex + radix-2 FFT/IFFT, and core/math/decimal exact finance math."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = r'''
use "core/math"
use "core/math/complex"
use "core/math/decimal"
use "core/panic"
use "std/console"

fn approx32(a, b, eps: f32) bool {
  return math.abs(a - b) <= eps
}

fn approx64(a, b, eps: f64) bool {
  return math.abs(a - b) <= eps
}

fn main() {
  // 1. Vulkan/WebGPU [0, 1] perspective & infinite reverse-Z
  proj_zo := math.mat4_perspective_zo(math.Pi * 0.5, 1.0, 1.0, 100.0)
  p_near := math.mat4_mul_vec4(proj_zo, math.Vec4{ x: 0.0, y: 0.0, z: -1.0, w: 1.0 })
  p_far := math.mat4_mul_vec4(proj_zo, math.Vec4{ x: 0.0, y: 0.0, z: -100.0, w: 1.0 })
  panic.assert(approx32(p_near.z / p_near.w, 0.0, 1.0e-5), "zo near -> 0")
  panic.assert(approx32(p_far.z / p_far.w, 1.0, 1.0e-5), "zo far -> 1")

  proj_rev := math.mat4_perspective_infinite_reverse_z(math.Pi * 0.5, 1.0, 0.5)
  rn := math.mat4_mul_vec4(proj_rev, math.Vec4{ x: 0.0, y: 0.0, z: -0.5, w: 1.0 })
  rf := math.mat4_mul_vec4(proj_rev, math.Vec4{ x: 0.0, y: 0.0, z: -10000.0, w: 1.0 })
  panic.assert(approx32(rn.z / rn.w, 1.0, 1.0e-5), "rev-z near -> 1")
  panic.assert(rf.z / rf.w > 0.0 && rf.z / rf.w < 0.001, "rev-z far -> ~0")

  ortho_zo := math.mat4_orthographic_zo(-10.0, 10.0, -10.0, 10.0, 1.0, 11.0)
  on := math.mat4_mul_vec4(ortho_zo, math.Vec4{ z: -1.0, w: 1.0 })
  of := math.mat4_mul_vec4(ortho_zo, math.Vec4{ z: -11.0, w: 1.0 })
  panic.assert(approx32(on.z, 0.0, 1.0e-5) && approx32(of.z, 1.0, 1.0e-5), "ortho_zo")

  // 2. Quaternions: rotate, slerp, nlerp, to_mat4
  q90 := math.quat_from_rotation_vector(math.Vec3{ z: math.Pi * 0.5 })
  vrot := math.quat_rotate_vec3(q90, math.Vec3{ x: 1.0 })
  panic.assert(approx32(vrot.x, 0.0, 1.0e-5) && approx32(vrot.y, 1.0, 1.0e-5), "quat_rotate_vec3")
  q45 := math.quat_slerp(math.quat_identity(), q90, 0.5)
  v45 := math.quat_rotate_vec3(q45, math.Vec3{ x: 1.0 })
  panic.assert(approx32(v45.x, 0.7071067, 1.0e-4) && approx32(v45.y, 0.7071067, 1.0e-4), "quat_slerp")
  m4 := math.quat_to_mat4(q90)
  mv := math.mat4_mul_vec4(m4, math.Vec4{ x: 1.0, w: 1.0 })
  panic.assert(approx32(mv.x, 0.0, 1.0e-5) && approx32(mv.y, 1.0, 1.0e-5), "quat_to_mat4")

  // 3. Transform, Aabb, Ray, Plane, Frustum
  tr := math.Transform{
    position: math.Vec3{ x: 10.0, y: 0.0, z: 0.0 },
    rotation: q90,
    scale: math.Vec3{ x: 2.0, y: 2.0, z: 2.0 },
  }
  tp := math.transform_point(tr, math.Vec3{ x: 1.0 })
  panic.assert(approx32(tp.x, 10.0, 1.0e-5) && approx32(tp.y, 2.0, 1.0e-5), "transform_point")

  box := math.Aabb{ min: math.Vec3{ x: -1.0, y: -1.0, z: -6.0 }, max: math.Vec3{ x: 1.0, y: 1.0, z: -4.0 } }
  ray := math.Ray{ origin: math.Vec3{}, direction: math.Vec3{ z: -1.0 } }
  hit_box := math.ray_intersects_aabb(ray, box)
  panic.assert(approx32(hit_box, 4.0, 1.0e-5), "ray_intersects_aabb")
  hit_sph := math.ray_intersects_sphere(ray, math.Vec3{ z: -5.0 }, 1.0)
  panic.assert(approx32(hit_sph, 4.0, 1.0e-5), "ray_intersects_sphere")
  miss_ray := math.Ray{ origin: math.Vec3{ x: 5.0 }, direction: math.Vec3{ z: -1.0 } }
  panic.assert(math.ray_intersects_aabb(miss_ray, box) < 0.0, "ray_intersects_aabb miss")

  view := math.mat4_look_at(math.Vec3{}, math.Vec3{ z: -1.0 }, math.Vec3{ y: 1.0 })
  vp_zo := math.mat4_mul(proj_zo, view)
  fr := math.frustum_from_view_proj_zo(vp_zo)
  panic.assert(math.frustum_intersects_aabb(fr, box), "frustum in-view")
  behind := math.Aabb{ min: math.Vec3{ x: -1.0, y: -1.0, z: 5.0 }, max: math.Vec3{ x: 1.0, y: 1.0, z: 7.0 } }
  panic.assert(!math.frustum_intersects_aabb(fr, behind), "frustum behind")

  // 4. IEEE-754 f16 pack/unpack
  panic.assert(math.f16_from_f32(1.0) == 0x3c00, "f16 1.0")
  panic.assert(math.f16_from_f32(-2.0) == 0xc000, "f16 -2.0")
  panic.assert(math.f16_from_f32(65504.0) == 0x7bff, "f16 max normal")
  panic.assert(math.f16_from_f32(100000.0) == 0x7c00, "f16 overflow -> +inf")
  panic.assert(math.f16_to_f32(0x3c00) == 1.0, "f16->f32 1.0")
  panic.assert(math.f16_to_f32(0x0001) == 5.960464477539063e-08, "f16 smallest subnormal")
  panic.assert(math.f16_from_f32(5.960464477539063e-08) == 0x0001, "f32->f16 smallest subnormal")
  panic.assert(math.is_nan(math.f16_to_f32(0x7e00)), "f16 NaN")

  // 5. Complex64 + FFT/IFFT round-trip
  sig: [8]complex.Complex64 = [
    complex.c64(1.0, 0.0), complex.c64(2.0, -1.0), complex.c64(0.0, 3.0), complex.c64(-1.0, 2.0),
    complex.c64(4.0, 0.0), complex.c64(-2.0, -2.0), complex.c64(1.5, 0.5), complex.c64(0.25, -0.75),
  ]
  orig := sig
  complex.fft(sig[..])
  complex.ifft(sig[..])
  for i in 0..8 {
    panic.assert(approx64(sig[i].re, orig[i].re, 1.0e-12) && approx64(sig[i].im, orig[i].im, 1.0e-12), "fft roundtrip")
  }

  // 6. Exact Decimal arithmetic (finance)
  d01 := decimal.parse("0.1") catch { #panic("parse 0.1") }
  d02 := decimal.parse("0.2") catch { #panic("parse 0.2") }
  d03 := decimal.parse("0.3") catch { #panic("parse 0.3") }
  sum := decimal.add(d01, d02) catch { #panic("dec add") }
  panic.assert(decimal.equal(sum, d03), "0.1 + 0.2 == 0.3 exact")

  price := decimal.parse("19.99") catch { #panic("price") }
  tax_rate := decimal.parse("0.0825") catch { #panic("tax") }
  raw_tax := decimal.mul(price, tax_rate) catch { #panic("mul") }
  tax := decimal.rescale(raw_tax, 2, .HalfEven) catch { #panic("rescale") }
  buf: [64]u8
  tax_str := decimal.format(tax, buf[..]) catch { #panic("fmt") }
  panic.assert(tax_str == "1.65", "tax formatting")

  // Banker's rounding (HalfEven): 2.5 -> 2, 3.5 -> 4
  d25 := decimal.parse("2.5") catch { #panic("2.5") }
  d35 := decimal.parse("3.5") catch { #panic("3.5") }
  r25 := decimal.rescale(d25, 0, .HalfEven) catch { #panic("r25") }
  r35 := decimal.rescale(d35, 0, .HalfEven) catch { #panic("r35") }
  panic.assert(decimal.equal(r25, decimal.from_int(2)), "half-even 2.5 -> 2")
  panic.assert(decimal.equal(r35, decimal.from_int(4)), "half-even 3.5 -> 4")

  one := decimal.from_int(1)
  three := decimal.from_int(3)
  third := decimal.div_round(one, three, 4, .HalfEven) catch { #panic("div") }
  third_str := decimal.format(third, buf[..]) catch { #panic("fmt third") }
  panic.assert(third_str == "0.3333", "1/3 to 4dp")

  console.println("math domains ok")
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-math-domains-') as d:
        proj = pathlib.Path(d) / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        for mode in ('--debug', '--release'):
            out = pathlib.Path(d) / f'prog{mode}'
            subprocess.run(
                [DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                env=ENV, check=True,
            )
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'math domains ok' in res.stdout, res.stdout
    print('PASS expanded core/math (3D, f16, complex/FFT, exact decimal) (debug/release)')


if __name__ == '__main__':
    main()
