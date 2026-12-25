#!/usr/bin/env python3
"""End-to-end tests for embedded firmware, robotics, and safety-critical core modules."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())

HOST_PROGRAM = r'''use fixed "core/math/fixed"
use control "core/control"
use hash "core/hash"
use cobs "core/encoding/cobs"
use can "core/embedded/can"
use mmio "core/embedded/mmio"
use uart "core/embedded/uart"
use timer "core/embedded/timer"
use ring "core/container/ring"
use bitset "core/container/bitset"
use pool "core/container/pool"
use spsc "core/sync/spsc"
use seqlock "core/sync/seqlock"
use math "core/math"

struct ImuSample { ax: i32, ay: i32, az: i32, tick: u32 }

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

fn near_f32(a, b, tol: f32) bool {
  d := a - b
  if d < 0.0 { d = -d }
  return d <= tol
}

fn near_f64(a, b, tol: f64) bool {
  d := a - b
  if d < 0.0 { d = -d }
  return d <= tol
}

fn q16_to_f64(v: fixed.Q16) f64 {
  return #cast(f64, v.raw) / 65536.0
}

fn test_fixed() {
  // Basic Q16 conversions and saturation.
  a := fixed.q16_from_int(3)
  b := fixed.q16_from_ratio(1, 2)
  check(a.raw == 3 * 65536, "q16_from_int")
  check(b.raw == 32768, "q16_from_ratio 1/2")
  check(fixed.q16_to_int(fixed.q16_add_sat(a, b)) == 3, "q16_to_int pos")
  check(fixed.q16_to_int(fixed.q16_from_ratio(-3, 2)) == -1, "q16_to_int neg trunc")
  check(fixed.q16_from_int(40000).raw == fixed.Q16_MAX.raw, "q16_from_int sat hi")
  check(fixed.q16_from_int(-40000).raw == fixed.Q16_MIN.raw, "q16_from_int sat lo")
  check(fixed.q16_from_ratio(1, 0).raw == fixed.Q16_MAX.raw, "q16_from_ratio div0+")
  check(fixed.q16_from_ratio(-1, 0).raw == fixed.Q16_MIN.raw, "q16_from_ratio div0-")
  check(fixed.q16_from_ratio(0, 0).raw == 0, "q16_from_ratio div0 0")

  // Saturating add/sub/mul/div/abs/clamp/lerp.
  check(fixed.q16_add_sat(fixed.Q16_MAX, fixed.Q16_ONE).raw == fixed.Q16_MAX.raw, "q16_add_sat hi")
  check(fixed.q16_sub_sat(fixed.Q16_MIN, fixed.Q16_ONE).raw == fixed.Q16_MIN.raw, "q16_sub_sat lo")
  check(fixed.q16_mul(a, b).raw == 98304, "q16_mul 3 * 0.5 = 1.5")
  check(fixed.q16_mul_sat(fixed.q16_from_int(1000), fixed.q16_from_int(1000)).raw == fixed.Q16_MAX.raw, "q16_mul_sat hi")
  check(fixed.q16_mul_sat(fixed.q16_from_int(-1000), fixed.q16_from_int(1000)).raw == fixed.Q16_MIN.raw, "q16_mul_sat lo")
  check(fixed.q16_div(fixed.q16_from_int(7), fixed.q16_from_int(2)).raw == 229376, "q16_div 7/2")
  check(fixed.q16_div(fixed.Q16_ONE, fixed.Q16_ZERO).raw == fixed.Q16_MAX.raw, "q16_div zero")
  check(fixed.q16_abs_sat(fixed.Q16_MIN).raw == fixed.Q16_MAX.raw, "q16_abs_sat min")
  check(fixed.q16_abs_sat(fixed.q16_from_int(-5)).raw == 5 * 65536, "q16_abs_sat -5")
  check(fixed.q16_clamp(fixed.q16_from_int(10), fixed.Q16_ZERO, fixed.q16_from_int(5)).raw == 5 * 65536, "q16_clamp hi")
  check(fixed.q16_lerp(fixed.q16_from_int(10), fixed.q16_from_int(20), fixed.q16_from_ratio(1, 4)).raw == 819200, "q16_lerp 12.5")

  // Integer Newton-Raphson sqrt.
  check(fixed.q16_sqrt(fixed.Q16_ZERO).raw == 0, "q16_sqrt 0")
  check(fixed.q16_sqrt(fixed.q16_from_int(-4)).raw == 0, "q16_sqrt neg")
  check(fixed.q16_sqrt(fixed.q16_from_int(9)).raw == 3 * 65536, "q16_sqrt 9")
  check(fixed.q16_sqrt(fixed.q16_from_ratio(1, 4)).raw == 32768, "q16_sqrt 0.25")
  check(near_f64(q16_to_f64(fixed.q16_sqrt(fixed.q16_from_int(2))), math.Sqrt2, 0.0001), "q16_sqrt 2")

  // CORDIC sin/cos/atan2 across all quadrants and wrapped angles.
  angles: [10]f64 = [0.0, 0.5235987756, 0.7853981634, 1.0471975512, 1.5707963268, 2.3561944902, 3.1415926536, -1.5707963268, -2.5, 10.0]
  for ang in angles {
    q_ang := fixed.Q16{ raw: #cast(i32, math.round(ang * 65536.0)) }
    s := q16_to_f64(fixed.q16_sin(q_ang))
    c := q16_to_f64(fixed.q16_cos(q_ang))
    check(near_f64(s, math.sin(ang), 0.0005), "q16_sin accuracy")
    check(near_f64(c, math.cos(ang), 0.0005), "q16_cos accuracy")
  }

  // Four-quadrant atan2 tests.
  check(near_f64(q16_to_f64(fixed.q16_atan2(fixed.Q16_ONE, fixed.Q16_ONE)), math.Pi / 4.0, 0.0005), "atan2 Q1")
  check(near_f64(q16_to_f64(fixed.q16_atan2(fixed.Q16_ONE, fixed.q16_from_int(-1))), 3.0 * math.Pi / 4.0, 0.0005), "atan2 Q2")
  check(near_f64(q16_to_f64(fixed.q16_atan2(fixed.q16_from_int(-1), fixed.q16_from_int(-1))), -3.0 * math.Pi / 4.0, 0.0005), "atan2 Q3")
  check(near_f64(q16_to_f64(fixed.q16_atan2(fixed.q16_from_int(-1), fixed.Q16_ONE)), -math.Pi / 4.0, 0.0005), "atan2 Q4")
  check(near_f64(q16_to_f64(fixed.q16_atan2(fixed.Q16_ONE, fixed.Q16_ZERO)), math.Pi / 2.0, 0.0005), "atan2 +Y")
  check(near_f64(q16_to_f64(fixed.q16_atan2(fixed.q16_from_int(-1), fixed.Q16_ZERO)), -math.Pi / 2.0, 0.0005), "atan2 -Y")
  check(fixed.q16_atan2(fixed.Q16_ZERO, fixed.Q16_ZERO).raw == 0, "atan2 0,0")

  // Q15 and Q31 saturating arithmetic.
  check(fixed.q15_add_sat(fixed.Q15_MAX, fixed.Q15{ raw: 10 }).raw == fixed.Q15_MAX.raw, "q15_add_sat")
  check(fixed.q15_sub_sat(fixed.Q15_MIN, fixed.Q15{ raw: 10 }).raw == fixed.Q15_MIN.raw, "q15_sub_sat")
  check(fixed.q15_mul_sat(fixed.Q15_HALF, fixed.Q15_HALF).raw == 8192, "q15_mul_sat 0.25")
  check(fixed.q15_mul_sat(fixed.Q15_MIN, fixed.Q15_MIN).raw == fixed.Q15_MAX.raw, "q15_mul_sat -1*-1 sat")

  check(fixed.q31_add_sat(fixed.Q31_MAX, fixed.Q31{ raw: 10 }).raw == fixed.Q31_MAX.raw, "q31_add_sat")
  check(fixed.q31_sub_sat(fixed.Q31_MIN, fixed.Q31{ raw: 10 }).raw == fixed.Q31_MIN.raw, "q31_sub_sat")
  check(fixed.q31_mul_sat(fixed.Q31_HALF, fixed.Q31_HALF).raw == 536870912, "q31_mul_sat 0.25")
  check(fixed.q31_mul_sat(fixed.Q31_MIN, fixed.Q31_MIN).raw == fixed.Q31_MAX.raw, "q31_mul_sat -1*-1 sat")
}

fn test_control() {
  // f32 PID closed-loop convergence & anti-windup.
  pid := control.pid_make(2.0, 1.5, 0.05, -5.0, 5.0, 0.5)
  state: f32 = 0.0
  for _ in 0..300 {
    u := control.pid_update(&pid, 10.0, state, 0.02)
    check(u >= -5.0 && u <= 5.0, "pid clamped")
    state += (u - 0.1 * state) * 0.05
  }
  check(near_f32(state, 10.0, 0.1), "pid converged")
  control.pid_reset(&pid)
  check(pid.integral == 0.0 && !pid.initialized, "pid_reset")

  // Q16 PID closed-loop convergence.
  pq := control.pid_q16_make(
    fixed.q16_from_int(2),
    fixed.q16_from_ratio(3, 2),
    fixed.q16_from_ratio(1, 20),
    fixed.q16_from_int(-5),
    fixed.q16_from_int(5),
  )
  q_state := fixed.Q16_ZERO
  q_sp := fixed.q16_from_int(10)
  q_dt := fixed.q16_from_ratio(1, 50)
  for _ in 0..300 {
    qu := control.pid_q16_update(&pq, q_sp, q_state, q_dt)
    check(qu.raw >= -5 * 65536 && qu.raw <= 5 * 65536, "pid_q16 clamped")
    decay := fixed.q16_mul_sat(q_state, fixed.q16_from_ratio(1, 10))
    step := fixed.q16_mul_sat(fixed.q16_sub_sat(qu, decay), fixed.q16_from_ratio(1, 20))
    q_state = fixed.q16_add_sat(q_state, step)
  }
  check(near_f64(q16_to_f64(q_state), 10.0, 0.15), "pid_q16 converged")
  control.pid_q16_reset(&pq)
  check(pq.integral.raw == 0 && !pq.initialized, "pid_q16_reset")

  // EMA & SlewLimiter.
  ema := control.ema_make(0.25)
  check(near_f32(control.ema_update(&ema, 10.0), 10.0, 1e-5), "ema first sample")
  check(near_f32(control.ema_update(&ema, 20.0), 12.5, 1e-5), "ema second sample")
  control.ema_reset(&ema)
  check(!ema.initialized, "ema_reset")

  slew := control.slew_make(10.0, 0.0)
  check(near_f32(control.slew_update(&slew, 100.0, 0.1), 1.0, 1e-5), "slew up")
  check(near_f32(control.slew_update(&slew, 1.5, 0.1), 1.5, 1e-5), "slew exact")
  check(near_f32(control.slew_update(&slew, -10.0, 0.1), 0.5, 1e-5), "slew down")
  control.slew_reset(&slew, 3.0)
  check(near_f32(slew.value, 3.0, 1e-5), "slew_reset")

  // Biquad filters: lowpass, highpass, bandpass, notch.
  lp := control.biquad_lowpass(1000.0, 50.0, 0.7071)
  y_dc: f32 = 0.0
  for _ in 0..200 { y_dc = control.biquad_step(&lp, 1.0) }
  check(near_f32(y_dc, 1.0, 0.01), "biquad_lowpass passes DC")
  control.biquad_reset(&lp)
  y_nyq: f32 = 0.0
  for i in 0..200 {
    x: f32 = 1.0
    if (i & 1) != 0 { x = -1.0 }
    y_nyq = control.biquad_step(&lp, x)
  }
  check(math.abs(y_nyq) < 0.01, "biquad_lowpass rejects Nyquist")

  hp := control.biquad_highpass(1000.0, 50.0, 0.7071)
  hp_dc: f32 = 0.0
  for _ in 0..200 { hp_dc = control.biquad_step(&hp, 1.0) }
  check(math.abs(hp_dc) < 0.01, "biquad_highpass blocks DC")

  bp := control.biquad_bandpass(1000.0, 100.0, 2.0)
  bp_dc: f32 = 0.0
  for _ in 0..200 { bp_dc = control.biquad_step(&bp, 1.0) }
  check(math.abs(bp_dc) < 0.01, "biquad_bandpass blocks DC")

  notch := control.biquad_notch(1000.0, 250.0, 2.0)
  n_dc: f32 = 0.0
  for _ in 0..200 { n_dc = control.biquad_step(&notch, 1.0) }
  check(near_f32(n_dc, 1.0, 0.01), "biquad_notch passes DC")
  control.biquad_reset(&notch)
  // 250 Hz at 1000 Hz sample rate is [1, 0, -1, 0, ...].
  peak_notch: f32 = 0.0
  for i in 0..400 {
    m := i & 3
    x: f32 = 0.0
    if m == 0 { x = 1.0 } else if m == 2 { x = -1.0 }
    y := control.biquad_step(&notch, x)
    if i >= 350 && math.abs(y) > peak_notch { peak_notch = math.abs(y) }
  }
  check(peak_notch < 0.02, "biquad_notch rejects center freq")

  // 1D Kalman filter.
  kf := control.kalman1d_make(0.0, 1.0, 0.001, 0.25)
  for i in 0..100 {
    meas: f64 = 5.0
    if (i & 1) == 0 { meas += 0.4 } else { meas -= 0.4 }
    _ = control.kalman1d_update(&kf, meas)
  }
  check(near_f64(kf.x, 5.0, 0.1), "kalman1d converged")
  check(kf.p < 0.05, "kalman1d covariance shrank")

  // Madgwick 6-DOF AHRS IMU filter.
  ahrs := control.madgwick_make(0.2)
  q := math.quat_identity()
  for _ in 0..200 {
    q = control.madgwick_update_imu(&ahrs, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.01)
  }
  norm := math.sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w)
  check(near_f32(norm, 1.0, 1e-4), "madgwick unit norm upright")
  check(near_f32(q.w, 1.0, 1e-3), "madgwick upright identity")
  // Tilt gravity onto +Y axis and verify AHRS rotates toward it.
  for _ in 0..500 {
    q = control.madgwick_update_imu(&ahrs, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.01)
  }
  norm2 := math.sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w)
  check(near_f32(norm2, 1.0, 1e-4), "madgwick unit norm tilted")
  // Rotating sensor gravity (0,1,0) into earth frame should point along +Z.
  earth_g := math.quat_rotate_vec3(q, math.Vec3{ x: 0.0, y: 1.0, z: 0.0 })
  check(near_f32(earth_g.z, 1.0, 0.05), "madgwick tilted gravity aligned to +Z")
}

fn test_crcs() {
  vec := "123456789"
  check(hash.crc8_smbus(vec) == 0xf4, "crc8_smbus 123456789")
  check(hash.crc8_maxim(vec) == 0xa1, "crc8_maxim 123456789")
  check(hash.crc16_ccitt(vec) == 0x29b1, "crc16_ccitt 123456789")
  check(hash.crc16_modbus(vec) == 0x4b37, "crc16_modbus 123456789")
  check(hash.crc32c(vec) == 0xe3069283, "crc32c 123456789")
  part := hash.crc32c("1234")
  check(hash.crc32c_update(part, "56789") == 0xe3069283, "crc32c_update split")
  check(hash.crc8_smbus("") == 0x00, "crc8_smbus empty")
  check(hash.crc16_ccitt("") == 0xffff, "crc16_ccitt empty")
  check(hash.crc32c("") == 0x00000000, "crc32c empty")
}

fn test_cobs() {
  check(cobs.max_encoded_len(0) == 1, "cobs max len 0")
  check(cobs.max_encoded_len(254) == 255, "cobs max len 254")
  check(cobs.max_encoded_len(255) == 257, "cobs max len 255")

  enc: [300]u8
  dec: [300]u8

  // Vector 1: empty -> [0x01]
  n := cobs.encode_to(enc[..], "") catch { #panic("cobs enc empty") }
  check(n == 1 && enc[0] == 1, "cobs empty encode")
  dn := cobs.decode_to(dec[..], enc[..n]) catch { #panic("cobs dec empty") }
  check(dn == 0, "cobs empty decode")

  // Vector 2: [0x11, 0x22, 0x00, 0x33] -> [0x03, 0x11, 0x22, 0x02, 0x33]
  v2: [4]u8 = [0x11, 0x22, 0x00, 0x33]
  n = cobs.encode_to(enc[..], v2[..]) catch { #panic("cobs enc v2") }
  check(n == 5 && enc[0] == 3 && enc[1] == 0x11 && enc[2] == 0x22 && enc[3] == 2 && enc[4] == 0x33, "cobs v2 enc")
  dn = cobs.decode_to(dec[..], enc[..n]) catch { #panic("cobs dec v2") }
  check(dn == 4 && dec[0] == 0x11 && dec[1] == 0x22 && dec[2] == 0x00 && dec[3] == 0x33, "cobs v2 dec")

  // Vector 3: 254 non-zero bytes -> 255 bytes [0xff, 1..254]
  v254: [254]u8
  for i in 0..254 { v254[i] = #cast(u8, i + 1) }
  n = cobs.encode_to(enc[..], v254[..]) catch { #panic("cobs enc 254") }
  check(n == 255 && enc[0] == 0xff && enc[254] == 254, "cobs 254 enc")
  dn = cobs.decode_to(dec[..], enc[..n]) catch { #panic("cobs dec 254") }
  check(dn == 254 && dec[0] == 1 && dec[253] == 254, "cobs 254 dec")

  // Vector 4: 255 non-zero bytes -> 257 bytes
  v255: [255]u8
  for i in 0..255 { v255[i] = #cast(u8, (i % 254) + 1) }
  n = cobs.encode_to(enc[..], v255[..]) catch { #panic("cobs enc 255") }
  check(n == 257 && enc[0] == 0xff && enc[255] == 2, "cobs 255 enc")
  dn = cobs.decode_to(dec[..], enc[..n]) catch { #panic("cobs dec 255") }
  check(dn == 255 && dec[254] == v255[254], "cobs 255 dec")

  // Streaming FrameDecoder with leading 0x00, two frames, and overflow recovery.
  scratch: [16]u8
  fd := cobs.frame_decoder(scratch[..])
  check(!cobs.feed_byte(&fd, 0), "leading sync 0 ignored")
  f1: [3]u8 = [0xaa, 0x00, 0xbb]
  n1 := cobs.encode_to(enc[..], f1[..]) catch { #panic("cobs enc f1") }
  for i in 0..n1 { check(!cobs.feed_byte(&fd, enc[i]), "feed f1 byte") }
  check(cobs.feed_byte(&fd, 0), "f1 delimiter ready")
  got := cobs.take_frame_to(&fd, dec[..]) catch { #panic("take f1") }
  check(got == 3 && dec[0] == 0xaa && dec[1] == 0x00 && dec[2] == 0xbb, "f1 decoded")

  // Overflow frame must fail with TooLarge and leave decoder clean.
  for _ in 0..20 { _ = cobs.feed_byte(&fd, 0x42) }
  check(cobs.feed_byte(&fd, 0), "overflow delimiter")
  overflow_ok := false
  _ = cobs.take_frame_to(&fd, dec[..]) catch err {
    case err {
      .TooLarge(_) => { overflow_ok = true }
      _ => {}
    }
    return
  }
  check(overflow_ok, "overflow error")
}

fn test_cobs_overflow_recovery() {
  scratch: [8]u8
  dec: [16]u8
  fd := cobs.frame_decoder(scratch[..])
  for _ in 0..12 { _ = cobs.feed_byte(&fd, 0x55) }
  check(cobs.feed_byte(&fd, 0), "overflow delim")
  got_too_large := false
  _ = cobs.take_frame_to(&fd, dec[..]) catch err {
    case err {
      .TooLarge(_) => { got_too_large = true }
      _ => {}
    }
    // Check recovery in helper below.
    if !got_too_large { #panic("expected TooLarge") }
    // Decoder is already reset; feed a valid frame [0x02, 0x77, 0x00].
    check(!cobs.feed_byte(&fd, 0x02), "recovery b0")
    check(!cobs.feed_byte(&fd, 0x77), "recovery b1")
    check(cobs.feed_byte(&fd, 0x00), "recovery delim")
    n := cobs.take_frame_to(&fd, dec[..]) catch { #panic("recovery decode") }
    check(n == 1 && dec[0] == 0x77, "recovery payload")
    return
  }
  #panic("overflow should have failed")
}

fn test_can() {
  // Full CAN-FD DLC table.
  lens: [16]u8 = [0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64]
  for dlc in 0..16 {
    d := #cast(u8, dlc)
    check(can.dlc_to_len(d) == lens[dlc], "dlc_to_len")
    check(can.len_to_dlc(lens[dlc]) == d, "len_to_dlc exact")
  }
  check(can.len_to_dlc(9) == 9, "len_to_dlc round up 9->12")
  check(can.len_to_dlc(33) == 14, "len_to_dlc round up 33->48")

  // DBC Intel LE unsigned & signed signals without clobbering neighbors.
  frame := can.Frame{ id: 0x123, len: 8 }
  can.pack_u64_le(frame.data[..], 0, 12, 0xabc)
  can.pack_i64_le(frame.data[..], 12, 12, -123)
  can.pack_u64_le(frame.data[..], 24, 20, 0x54321)
  check(can.unpack_u64_le(frame.data[..], 0, 12) == 0xabc, "dbc u64 le 12b")
  check(can.unpack_i64_le(frame.data[..], 12, 12) == -123, "dbc i64 le -123")
  check(can.unpack_u64_le(frame.data[..], 24, 20) == 0x54321, "dbc u64 le 20b")

  // DBC Motorola BE signals.
  fd_frame := can.FdFrame{ id: 0x18fef100, extended: true, brs: true, len: 16 }
  can.pack_u64_be(fd_frame.data[..], 7, 16, 0x1234)
  check(fd_frame.data[0] == 0x12 && fd_frame.data[1] == 0x34, "dbc be bytes 0..1")
  check(can.unpack_u64_be(fd_frame.data[..], 7, 16) == 0x1234, "dbc be unpack 16b")

  // 12-bit Motorola signal starting at byte 2 bit 3 (start_bit = 19) spanning byte 2 [3:0] and byte 3 [7:0].
  can.pack_u64_be(fd_frame.data[..], 19, 12, 0xabc)
  check((fd_frame.data[2] & 0x0f) == 0x0a && fd_frame.data[3] == 0xbc, "dbc be 12b layout")
  check(can.unpack_u64_be(fd_frame.data[..], 19, 12) == 0xabc, "dbc be 12b unpack")
}

fn test_mmio_uart_timer() {
  reg32: u32 = 0x12345678
  a32 := #cast(usize, &reg32)
  mmio.modify_u32(a32, 0x0000ff00, 0x0000ab00)
  check(reg32 == 0x1234ab78, "modify_u32")
  mmio.set_bits_u32(a32, 0x00000001)
  check(reg32 == 0x1234ab79, "set_bits_u32")
  mmio.clear_bits_u32(a32, 0x00000009)
  check(reg32 == 0x1234ab70, "clear_bits_u32")
  check(mmio.read_field_u32(a32, 8, 8) == 0xab, "read_field_u32")
  mmio.write_field_u32(a32, 16, 12, 0xdef)
  check(reg32 == 0x1defab70, "write_field_u32")

  reg16: u16 = 0x1234
  mmio.modify_u16(#cast(usize, &reg16), 0x00f0, 0x00a0)
  check(reg16 == 0x12a4, "modify_u16")
  reg8: u8 = 0x5a
  mmio.modify_u8(#cast(usize, &reg8), 0x0f, 0x03)
  check(reg8 == 0x53, "modify_u8")

  // UART RX for NS16550, CMSDK, and PL011 layouts.
  ns_regs: [8]u8
  u_ns := uart.ns16550(#cast(usize, &ns_regs[0]))
  check(!uart.rx_ready(&u_ns), "ns16550 rx not ready")
  ns_regs[0] = 'K'
  ns_regs[5] = 0x01
  check(uart.rx_ready(&u_ns), "ns16550 rx ready")
  b_ns := uart.try_read_byte(&u_ns) catch { #panic("ns try_read") }
  check(b_ns == 'K' && uart.read_byte(&u_ns) == 'K', "ns16550 read_byte")

  cmsdk_regs: [4]u32
  u_cm := uart.cmsdk(#cast(usize, &cmsdk_regs[0]))
  check(!uart.rx_ready(&u_cm), "cmsdk rx not ready")
  cmsdk_regs[0] = 'M'
  cmsdk_regs[1] = 0x02
  check(uart.rx_ready(&u_cm) && uart.read_byte(&u_cm) == 'M', "cmsdk read_byte")

  pl_regs: [8]u32
  u_pl := uart.pl011(#cast(usize, &pl_regs[0]))
  pl_regs[6] = 0x10 // RXFE set -> empty
  check(!uart.rx_ready(&u_pl), "pl011 rx empty")
  pl_regs[0] = 'P'
  pl_regs[6] = 0x00 // RXFE clear -> ready
  check(uart.rx_ready(&u_pl) && uart.read_byte(&u_pl) == 'P', "pl011 read_byte")

  // Wrap-safe timer helpers.
  check(timer.elapsed_u32(0xfffffff0, 0x00000010) == 32, "elapsed_u32 wrap")
  check(timer.elapsed_u64(0xfffffffffffffff0, 0x0000000000000010) == 32, "elapsed_u64 wrap")
  check(!timer.deadline_reached_u32(0xffffffff, 5), "deadline_u32 before wrap")
  check(timer.deadline_reached_u32(5, 5), "deadline_u32 exact")
  check(timer.deadline_reached_u32(8, 5), "deadline_u32 after")
  check(!timer.deadline_reached_u64(0xffffffffffffffff, 10), "deadline_u64 before wrap")
  check(timer.deadline_reached_u64(10, 10), "deadline_u64 exact")
}

fn test_containers_and_sync() {
  // Ring upgrades: push_overwrite, peek_at, push_slice, pop_slice.
  rbuf: [4]u32
  r := ring.make<u32>(rbuf[..])
  src: [3]u32 = [10, 20, 30]
  check(ring.push_slice(&r, src[..]) == 3, "ring push_slice 3")
  ring.push_overwrite(&r, 40)
  ring.push_overwrite(&r, 50) // overwrites 10
  check(ring.len(&r) == 4, "ring len after overwrite")
  p0 := ring.peek_at(&r, 0) catch { #panic("peek_at 0") }
  p3 := ring.peek_at(&r, 3) catch { #panic("peek_at 3") }
  check(p0 == 20 && p3 == 50, "ring peek_at wrapped")
  dst: [4]u32
  check(ring.pop_slice(&r, dst[..]) == 4, "ring pop_slice 4")
  check(dst[0] == 20 && dst[1] == 30 && dst[2] == 40 && dst[3] == 50 && ring.is_empty(&r), "ring pop_slice values")

  // BitSet first_clear & next_clear across word boundaries and non-multiple-of-64 bit counts.
  bwords: [2]u64
  bs := bitset.make_bits(bwords[..], 70)
  check(bitset.first_clear(&bs) == 0, "first_clear 0")
  for i in 0..64 { bitset.set(&bs, i) }
  check(bitset.first_clear(&bs) == 64, "first_clear across word 0")
  bitset.set(&bs, 64)
  bitset.set(&bs, 66)
  check(bitset.first_clear(&bs) == 65, "first_clear 65")
  check(bitset.next_clear(&bs, 66) == 67, "next_clear 66->67")
  for i in 64..70 { bitset.set(&bs, i) }
  check(bitset.first_clear(&bs) == 70, "first_clear full returns capacity")

  // Pool zero-heap make_in (no region!).
  p_items: [3]u32
  p_gens: [3]u32 = [9, 9, 9]
  p_links: [3]u32
  pl := pool.make_in<u32>(p_items[..], p_gens[..], p_links[..]) catch { #panic("pool make_in") }
  check(pool.capacity(&pl) == 3 && pool.is_empty(&pl), "pool make_in init")
  h0 := pool.add(&pl, 111) catch { #panic("pool add h0") }
  h1 := pool.add(&pl, 222) catch { #panic("pool add h1") }
  check((pool.get(&pl, h0) catch { #panic("pool get h0") }) == 111, "pool get h0")
  pool.remove(&pl, h0)
  check(!pool.is_live(&pl, h0) && pool.is_live(&pl, h1), "pool remove h0")
  h2 := pool.add(&pl, 333) catch { #panic("pool add h2") }
  check((pool.get(&pl, h2) catch { #panic("pool get h2") }) == 333, "pool get h2")

  // SPSC lock-free ring buffer (power-of-two AND non-power-of-two capacities).
  sbuf8: [8]u32
  q8 := spsc.make<u32>(sbuf8[..])
  check(spsc.capacity(&q8) == 8 && spsc.is_empty(&q8) && !spsc.is_full(&q8), "spsc8 init")
  for round in 0..5 {
    for i in 0..8 {
      check(spsc.try_push(&q8, #cast(u32, round * 100 + i)), "spsc8 push")
    }
    check(spsc.is_full(&q8) && spsc.len(&q8) == 8, "spsc8 full")
    check(!spsc.try_push(&q8, 999), "spsc8 reject when full")
    for i in 0..8 {
      v := spsc.try_pop(&q8) catch { #panic("spsc8 pop") }
      check(v == #cast(u32, round * 100 + i), "spsc8 fifo order")
    }
    check(spsc.is_empty(&q8) && spsc.len(&q8) == 0, "spsc8 empty")
  }

  sbuf5: [5]u32
  q5 := spsc.make<u32>(sbuf5[..])
  for i in 0..25 {
    check(spsc.try_push(&q5, #cast(u32, i)), "spsc5 push")
    v := spsc.try_pop(&q5) catch { #panic("spsc5 pop") }
    check(v == #cast(u32, i), "spsc5 wrap")
  }

  // SeqLock wait-free single-writer / multi-reader snapshot.
  sl := seqlock.make<ImuSample>(ImuSample{ ax: 1, ay: 2, az: 3, tick: 0 })
  s0 := seqlock.read(&sl)
  check(s0.ax == 1 && s0.ay == 2 && s0.az == 3 && s0.tick == 0, "seqlock initial")
  for t in 1..20 {
    seqlock.write(&sl, ImuSample{ ax: #cast(i32, t * 10), ay: #cast(i32, t * 20), az: #cast(i32, t * 30), tick: #cast(u32, t) })
    snap := seqlock.read(&sl)
    check(snap.tick == #cast(u32, t) && snap.ax == #cast(i32, t * 10) && snap.az == #cast(i32, t * 30), "seqlock snapshot")
  }
}

fn main() {
  test_fixed()
  test_control()
  test_crcs()
  test_cobs()
  test_cobs_overflow_recovery()
  test_can()
  test_mmio_uart_timer()
  test_containers_and_sync()
}
'''

BARE_CORE_CHECK = r'''use fixed "core/math/fixed"
use control "core/control"
use hash "core/hash"
use cobs "core/encoding/cobs"
use can "core/embedded/can"
use mmio "core/embedded/mmio"
use uart "core/embedded/uart"
use timer "core/embedded/timer"
use ring "core/container/ring"
use bitset "core/container/bitset"
use pool "core/container/pool"
use spsc "core/sync/spsc"
use seqlock "core/sync/seqlock"

fn main() {
  a := fixed.q16_from_int(2)
  b := fixed.q16_from_ratio(1, 4)
  _ = fixed.q16_sin(fixed.q16_add_sat(a, b))
  _ = fixed.q16_cos(a)
  _ = fixed.q16_atan2(a, b)
  _ = fixed.q16_sqrt(a)
  _ = fixed.q15_mul_sat(fixed.Q15_HALF, fixed.Q15_HALF)
  _ = fixed.q31_mul_sat(fixed.Q31_HALF, fixed.Q31_HALF)

  pid := control.pid_make(1.0, 0.1, 0.01, -10.0, 10.0, 0.5)
  _ = control.pid_update(&pid, 1.0, 0.0, 0.01)
  pq := control.pid_q16_make(a, b, fixed.Q16_ZERO, fixed.q16_from_int(-10), fixed.q16_from_int(10))
  _ = control.pid_q16_update(&pq, a, b, fixed.q16_from_ratio(1, 100))
  bq := control.biquad_lowpass(1000.0, 100.0, 0.707)
  _ = control.biquad_step(&bq, 1.0)
  kf := control.kalman1d_make(0.0, 1.0, 0.01, 0.1)
  _ = control.kalman1d_update(&kf, 1.0)
  ahrs := control.madgwick_make(0.1)
  _ = control.madgwick_update_imu(&ahrs, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.01)

  _ = hash.crc8_smbus("123456789")
  _ = hash.crc8_maxim("123456789")
  _ = hash.crc16_ccitt("123456789")
  _ = hash.crc16_modbus("123456789")
  _ = hash.crc32c("123456789")

  buf: [32]u8
  n := cobs.encode_to(buf[..], "hi") catch { return }
  _ = cobs.decode_to(buf[16..], buf[..n]) catch { return }

  can_data: [8]u8
  can.pack_u64_le(can_data[..], 0, 12, 42)
  _ = can.unpack_i64_le(can_data[..], 0, 12)
  can.pack_u64_be(can_data[..], 7, 16, 0x1234)
  _ = can.unpack_u64_be(can_data[..], 7, 16)

  reg: u32 = 0
  addr := #cast(usize, &reg)
  mmio.modify_u32(addr, 0xff, 0x12)
  u := uart.ns16550(addr)
  _ = uart.rx_ready(&u)
  _ = timer.elapsed_u32(10, 20)
  _ = timer.deadline_reached_u64(20, 10)

  rb: [4]u32
  r := ring.make<u32>(rb[..])
  ring.push_overwrite(&r, 1)
  _ = ring.peek_at(&r, 0) catch { return }

  bw: [2]u64
  bs := bitset.make(bw[..])
  _ = bitset.first_clear(&bs)

  pi: [4]u32
  pg: [4]u32
  pl: [4]u32
  p := pool.make_in<u32>(pi[..], pg[..], pl[..]) catch { return }
  _ = pool.add(&p, 7) catch { return }

  sb: [4]u32
  q := spsc.make<u32>(sb[..])
  _ = spsc.try_push(&q, 1)
  _ = spsc.try_pop(&q) catch { return }

  sl := seqlock.make<u32>(0)
  seqlock.write(&sl, 9)
  _ = seqlock.read(&sl)
}
'''

FIXED_NO_FLOAT = r'''use fixed "core/math/fixed"

fn main() {
  a := fixed.q16_from_int(3)
  b := fixed.q16_from_ratio(1, 2)
  c := fixed.q16_add_sat(a, b)
  d := fixed.q16_sub_sat(c, b)
  e := fixed.q16_mul_sat(d, b)
  f := fixed.q16_div(e, b)
  g := fixed.q16_sqrt(f)
  _ = fixed.q16_sin(g)
  _ = fixed.q16_cos(g)
  _ = fixed.q16_atan2(g, b)
  _ = fixed.q15_mul_sat(fixed.Q15_HALF, fixed.Q15_HALF)
  _ = fixed.q31_mul_sat(fixed.Q31_HALF, fixed.Q31_HALF)
}
'''

ARCH_THUMBV7EM = r'''use arch "core/arch/thumbv7em"

fn main() {
  arch.dsb()
  arch.dmb()
  arch.isb()
  arch.wfi()
  arch.wfe()
  arch.sev()
  arch.nop()
  pm := arch.read_primask()
  arch.write_primask(pm)
  bp := arch.read_basepri()
  arch.write_basepri(bp)
  arch.dwt_enable()
  _ = arch.dwt_cycles()
}
'''

ARCH_RISCV32 = r'''use arch "core/arch/riscv32"

fn main() {
  arch.wfi()
  arch.fence()
  arch.fence_i()
  ms := arch.read_mstatus()
  arch.write_mstatus(ms)
  ie := arch.read_mie()
  arch.write_mie(ie)
  _ = arch.read_mcause()
  _ = arch.read_mepc()
  _ = arch.read_mcycle()
  _ = arch.read_mcycleh()
  _ = arch.read_mcycle64()
}
'''


class EmbeddedRoboticsTests(unittest.TestCase):
    def test_host_debug_and_release(self):
        with tempfile.TemporaryDirectory(prefix='dyn-emb-rob-') as td:
            root = Path(td)
            src = root / 'main.dyn'
            src.write_text(HOST_PROGRAM, encoding='utf-8')
            for mode in ('--debug', '--release'):
                out = root / f'prog-{mode.lstrip("-")}'
                build = subprocess.run(
                    [DYN, 'build', '--no-cache', mode, str(src), '-o', str(out)],
                    capture_output=True, text=True, timeout=120,
                )
                self.assertEqual(build.returncode, 0, f'{mode} build failed:\n{build.stdout}\n{build.stderr}')
                run = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, 0, f'{mode} run failed:\n{run.stdout}\n{run.stderr}')

    def test_bare_metal_targets_check(self):
        with tempfile.TemporaryDirectory(prefix='dyn-emb-bare-') as td:
            src = Path(td) / 'main.dyn'
            src.write_text(BARE_CORE_CHECK, encoding='utf-8')
            for target in ('riscv64-none', 'riscv32-none', 'thumbv7em-none'):
                res = subprocess.run(
                    [DYN, 'check', '--no-cache', '--target', target, str(src)],
                    capture_output=True, text=True, timeout=60,
                )
                self.assertEqual(res.returncode, 0, f'target {target} check failed:\n{res.stderr}')

    def test_fixed_no_float_soft_targets(self):
        with tempfile.TemporaryDirectory(prefix='dyn-emb-nofp-') as td:
            root = Path(td)
            src = root / 'main.dyn'
            src.write_text(FIXED_NO_FLOAT, encoding='utf-8')
            for target in ('thumbv7em-none-soft', 'riscv32-none-soft'):
                chk = subprocess.run(
                    [DYN, 'check', '--no-cache', '--no-float', '--target', target, str(src)],
                    capture_output=True, text=True, timeout=60,
                )
                self.assertEqual(chk.returncode, 0, f'--no-float check {target} failed:\n{chk.stderr}')
                bld = subprocess.run(
                    [DYN, 'build', '--no-cache', '--no-float', '--target', target, str(src), '-o', str(root / target)],
                    capture_output=True, text=True, timeout=120,
                )
                self.assertEqual(bld.returncode, 0, f'--no-float build {target} failed:\n{bld.stderr}')

    def test_arch_thumbv7em_and_riscv32_build(self):
        with tempfile.TemporaryDirectory(prefix='dyn-emb-arch-') as td:
            root = Path(td)
            for name, target, source in (
                ('thumbv7em', 'thumbv7em-none', ARCH_THUMBV7EM),
                ('riscv32', 'riscv32-none', ARCH_RISCV32),
            ):
                src = root / f'{name}.dyn'
                src.write_text(source, encoding='utf-8')
                for mode in ('--debug', '--release'):
                    out = root / f'{name}-{mode.lstrip("-")}.elf'
                    bld = subprocess.run(
                        [DYN, 'build', '--no-cache', '--target', target, mode, str(src), '-o', str(out)],
                        capture_output=True, text=True, timeout=120,
                    )
                    self.assertEqual(bld.returncode, 0, f'{name} {mode} build failed:\n{bld.stderr}')

    def test_std_lint(self):
        res = subprocess.run(
            [sys.executable, str(ROOT / 'tools/std-lint.py')],
            capture_output=True, text=True, timeout=30,
        )
        self.assertEqual(res.returncode, 0, f'std-lint failed:\n{res.stdout}\n{res.stderr}')


if __name__ == '__main__':
    unittest.main()
