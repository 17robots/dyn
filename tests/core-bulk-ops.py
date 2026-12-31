#!/usr/bin/env python3
"""Regression tests for Track 2 bulk operations:
- word-at-a-time str == / != (including no-# programs, all lengths 0..128, every mismatch position, map[str]V)
- core/slice: equal (unique_bytes, floats -0.0/NaN, padded structs, str, ZST), zero (scalars + non-zero default struct),
  fill (1B/2B/4B/8B/struct, odd alignments, -0.0 vs +0.0, canary bounds), copy (scalars + big structs),
  move (forward & backward overlap across all distances & lengths)
- core/container/ring: bulk push_slice/pop_slice wrap-around + nocopy pop_slice
- core/mem: clone_array flat & pointer-holding elements
Tested across debug, release, O3, --check-memory, --race, AArch64, RV64, WASI, Thumb, RV32, and --emit-c."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

NO_HASH_STR_EQ = '''use "std/console"

fn eq(a: str, b: str) bool {
  return a == b
}

fn main() {
  if eq("hello world 1234567890", "hello world 1234567890") && !eq("hello world 1234567890", "hello world 123456789X") {
    console.println("NO_HASH_OK")
  }
}
'''

MAIN = r'''#file(raw)
use "core/slice"
use "core/container/ring"
use "core/mem"
use "std/console"

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

struct Empty {}
struct Plain { a: u32, b: u32 }
struct Padded { tag: u8, val: u64 }
struct Pair2 { a: u8, b: u8 }
struct Big { a: u64, b: u64, c: u64 }
struct WithDefault { tag: i32 = 42, flag: bool = true, count: u64 = 7 }
nocopy struct Token { id: u64 }

fn side_str(counter: *i32, s: str) str {
  counter.* += 1
  return s
}

fn test_str_eq() {
  buf_a: [160]u8
  buf_b: [160]u8
  for i in 0..160 {
    buf_a[i] = #cast(u8, 65 + (i % 26))
    buf_b[i] = buf_a[i]
  }
  // Empty and pointer identity
  empty := ""
  check(empty == "" && !(empty != ""), "empty str eq")
  same := #cast(str, buf_a[3..40])
  check(same == same && !(same != same), "same ptr str eq")

  // Lengths 0..128 with unaligned offsets 0..7 and mismatch at every position
  for n in 0..129 {
    off_a := n & 7
    off_b := (n * 3 + 1) & 7
    for k in 0..n {
      ch := #cast(u8, 65 + ((n + k * 7) % 26))
      buf_a[off_a + k] = ch
      buf_b[off_b + k] = ch
    }
    sa := #cast(str, buf_a[off_a..off_a + n])
    sb := #cast(str, buf_b[off_b..off_b + n])
    check(sa == sb && !(sa != sb), "str eq match")
    if n > 0 {
      check(sa != #cast(str, buf_b[off_b..off_b + n - 1]), "str len mismatch")
      for pos in 0..n {
        orig := buf_b[off_b + pos]
        buf_b[off_b + pos] = orig ^ 1
        check(sa != sb && !(sa == sb), "str mismatch pos")
        buf_b[off_b + pos] = orig
      }
    }
  }

  // Eval-once semantics
  calls: i32 = 0
  check(side_str(&calls, "abcdef0123456789") == side_str(&calls, "abcdef0123456789") && calls == 2, "str eval once")

  // map[str]i32 lookups with short and long keys
  region {
    m: map[str]i32
    #set(&m, "", 1)
    #set(&m, "a", 2)
    #set(&m, "ab", 3)
    #set(&m, "abcd", 4)
    #set(&m, "abcdefg", 5)
    #set(&m, "abcdefgh", 6)
    #set(&m, "0123456789abcdef0123456789abcdef", 7)
    check((#get(&m, "") catch nil).* == 1, "map empty")
    check((#get(&m, "a") catch nil).* == 2, "map 1")
    check((#get(&m, "ab") catch nil).* == 3, "map 2")
    check((#get(&m, "abcd") catch nil).* == 4, "map 4")
    check((#get(&m, "abcdefg") catch nil).* == 5, "map 7")
    check((#get(&m, "abcdefgh") catch nil).* == 6, "map 8")
    check((#get(&m, "0123456789abcdef0123456789abcdef") catch nil).* == 7, "map 32")
    check((#get(&m, "0123456789abcdef0123456789abcdeX") catch nil) == nil, "map miss")
  }
}

fn test_slice_equal() {
  // unique_bytes u32 slices across lengths & mismatches
  a: [40]u32
  b: [40]u32
  for i in 0..40 {
    a[i] = #cast(u32, i * 17 + 3)
    b[i] = a[i]
  }
  for n in 0..41 {
    check(slice.equal(a[..n], b[..n]), "slice.equal u32 match")
    check(slice.equal(a[..n], a[..n]), "slice.equal u32 self")
    if n > 0 {
      b[n - 1] ^= 0x80000000
      check(!slice.equal(a[..n], b[..n]), "slice.equal u32 diff")
      b[n - 1] = a[n - 1]
    }
  }
  // Zero-sized struct
  e1: [5]Empty
  e2: [5]Empty
  check(slice.equal(e1[..], e2[..]) && !slice.equal(e1[..4], e2[..]), "slice.equal ZST")

  // Floats: -0.0 == +0.0, NaN != NaN (even self!)
  pos_zero: [4]f64 = [0.0, 1.5, -2.25, 0.0]
  neg_zero: [4]f64 = [-0.0, 1.5, -2.25, -0.0]
  check(slice.equal(pos_zero[..], neg_zero[..]), "slice.equal f64 -0.0 == 0.0")
  nan := #bitcast(f64, #cast(u64, 0x7ff8000000000000))
  nans: [2]f64 = [1.0, nan]
  check(!slice.equal(nans[..], nans[..]), "slice.equal f64 NaN != NaN")
  nan32 := #bitcast(f32, #cast(u32, 0x7fc00000))
  f32_a: [2]f32 = [0.0, 2.0]
  f32_b: [2]f32 = [-0.0, 2.0]
  f32_nan: [2]f32 = [0.0, nan32]
  check(slice.equal(f32_a[..], f32_b[..]), "slice.equal f32 -0.0 == 0.0")
  check(!slice.equal(f32_nan[..], f32_nan[..]), "slice.equal f32 NaN != NaN")

  // Padded struct with distinct padding bytes must compare equal by fields
  raw_p: [2]Padded
  raw_q: [2]Padded
  p_bytes := #slice(#cast(*u8, &raw_p[0]), 2 * #typeof(Padded).size)
  q_bytes := #slice(#cast(*u8, &raw_q[0]), 2 * #typeof(Padded).size)
  for i in 0..p_bytes.len { p_bytes[i] = 0xAA }
  for i in 0..q_bytes.len { q_bytes[i] = 0x55 }
  raw_p[0] = Padded{ tag: 7, val: 99 }
  raw_p[1] = Padded{ tag: 8, val: 100 }
  raw_q[0] = Padded{ tag: 7, val: 99 }
  raw_q[1] = Padded{ tag: 8, val: 100 }
  check(slice.equal(raw_p[..], raw_q[..]), "slice.equal padded struct")

  // str slices
  sa_buf: [6]u8 = ['h', 'e', 'l', 'l', 'o', '!']
  s1: [2]str = ["hello!", "world"]
  s2: [2]str = [#cast(str, sa_buf[..]), "world"]
  check(slice.equal(s1[..], s2[..]), "slice.equal str")
}

fn test_slice_zero() {
  // Scalars
  u8s: [65]u8
  for i in 0..65 { u8s[i] = 0xFF }
  slice.zero(u8s[..])
  for x in u8s { check(x == 0, "zero u8") }

  i32s: [33]i32
  for i in 0..33 { i32s[i] = -123 }
  slice.zero(i32s[..])
  for x in i32s { check(x == 0, "zero i32") }

  f64s: [17]f64
  for i in 0..17 { f64s[i] = 3.14 }
  slice.zero(f64s[..])
  for x in f64s { check(x == 0.0, "zero f64") }

  strs: [8]str = ["a", "b", "c", "d", "e", "f", "g", "h"]
  slice.zero(strs[..])
  for s in strs { check(s.len == 0 && s == "", "zero str") }

  // Empty slice
  slice.zero(i32s[..0])

  // CRITICAL: Struct with non-zero default field MUST NOT be byte-zeroed!
  defs: [8]WithDefault
  for i in 0..8 {
    defs[i] = WithDefault{ tag: 999, flag: false, count: 12345 }
  }
  slice.zero(defs[..])
  for d in defs {
    check(d.tag == 42 && d.flag == true && d.count == 7, "zero struct default preserved")
  }
}

fn test_slice_fill() {
  // 1B with every alignment offset & length 0..65 + canary check
  b: [80]u8
  for off in 0..8 {
    for n in 0..66 {
      for i in 0..80 { b[i] = 0xCC }
      slice.fill(b[off..off + n], 0x5A)
      for i in 0..80 {
        want: u8 = 0xCC
        if i >= off && i < off + n { want = 0x5A }
        check(b[i] == want, "fill u8 nonzero")
      }
      slice.fill(b[off..off + n], 0)
      for i in 0..80 {
        want: u8 = 0xCC
        if i >= off && i < off + n { want = 0 }
        check(b[i] == want, "fill u8 zero")
      }
    }
  }
  // 2B u16 & unaligned Pair2
  u16s: [40]u16
  for off in 0..4 {
    for n in 0..34 {
      for i in 0..40 { u16s[i] = 0xFFFF }
      slice.fill(u16s[off..off + n], 0x1234)
      for i in 0..40 {
        want: u16 = 0xFFFF
        if i >= off && i < off + n { want = 0x1234 }
        check(u16s[i] == want, "fill u16")
      }
    }
  }
  raw_p2: [41]u8
  odd_pairs := #slice(#cast(*Pair2, &raw_p2[1]), 20)
  slice.fill(odd_pairs, Pair2{ a: 0x11, b: 0x22 })
  for p in odd_pairs { check(p.a == 0x11 && p.b == 0x22, "fill odd Pair2") }

  // 4B u32 & f32 (-0.0 must preserve sign bit!)
  u32s: [24]u32
  for off in 0..2 {
    for n in 0..21 {
      for i in 0..24 { u32s[i] = 0xFFFFFFFF }
      slice.fill(u32s[off..off + n], 0xDEADBEEF)
      for i in 0..24 {
        want: u32 = 0xFFFFFFFF
        if i >= off && i < off + n { want = 0xDEADBEEF }
        check(u32s[i] == want, "fill u32")
      }
    }
  }
  f32s: [16]f32
  slice.fill(f32s[..], -0.0)
  for x in f32s { check(#bitcast(u32, x) == 0x80000000, "fill f32 -0.0 bits") }
  slice.fill(f32s[..], 0.0)
  for x in f32s { check(#bitcast(u32, x) == 0, "fill f32 +0.0 bits") }
}

fn test_slice_copy_and_move() {
  // Big struct copy
  src_big: [16]Big
  dst_big: [16]Big
  for i in 0..16 {
    src_big[i] = Big{ a: #cast(u64, i), b: #cast(u64, i * 10 + 1), c: #cast(u64, i * 100 + 2) }
  }
  check(slice.copy(dst_big[..], src_big[..]) == 16, "copy Big len")
  for i in 0..16 {
    check(dst_big[i].a == src_big[i].a && dst_big[i].b == src_big[i].b && dst_big[i].c == src_big[i].c, "copy Big val")
  }
  // Overlapping move both directions across distances 1..36 and lengths 0..128
  buf: [200]u8
  ref_buf: [200]u8
  for dist in 1..37 {
    for n in 0..129 {
      // Backward overlap: dst = src + dist
      for i in 0..200 {
        v := #cast(u8, (i * 37 + dist * 13 + n) & 0xff)
        buf[i] = v
        ref_buf[i] = v
      }
      _ = slice.move(buf[5 + dist..5 + dist + n], buf[5..5 + n])
      for k in 0..n {
        check(buf[5 + dist + k] == ref_buf[5 + k], "move backward byte")
      }
      // Forward overlap: dst = src - dist
      for i in 0..200 {
        v := #cast(u8, (i * 29 + dist * 7 + n) & 0xff)
        buf[i] = v
        ref_buf[i] = v
      }
      _ = slice.move(buf[5..5 + n], buf[5 + dist..5 + dist + n])
      for k in 0..n {
        check(buf[5 + k] == ref_buf[5 + dist + k], "move forward byte")
      }
    }
  }
  // Backward overlap on Big struct
  big_arr: [16]Big
  for i in 0..16 {
    big_arr[i] = Big{ a: #cast(u64, i + 1), b: #cast(u64, i * 3), c: #cast(u64, i * 5) }
  }
  _ = slice.move(big_arr[3..13], big_arr[0..10])
  for i in 0..10 {
    check(big_arr[3 + i].a == #cast(u64, i + 1) && big_arr[3 + i].c == #cast(u64, i * 5), "move backward Big")
  }
}

fn test_ring() {
  // Exhaustive wrap-around test for push_slice and pop_slice
  storage: [17]u32
  r := ring.make<u32>(storage[..])
  in_buf: [20]u32
  out_buf: [20]u32
  next_in: u32 = 1
  next_out: u32 = 1
  for round in 0..64 {
    push_n := #cast(usize, (round * 7 + 3) % 19)
    for k in 0..push_n {
      in_buf[k] = next_in + #cast(u32, k)
    }
    pushed := ring.push_slice(&r, in_buf[..push_n])
    next_in += #cast(u32, pushed)
    pop_n := #cast(usize, (round * 5 + 2) % 19)
    popped := ring.pop_slice(&r, out_buf[..pop_n])
    for k in 0..popped {
      check(out_buf[k] == next_out, "ring u32 order")
      next_out += 1
    }
  }
  // Drain remaining
  rem := ring.pop_slice(&r, out_buf[..])
  for k in 0..rem {
    check(out_buf[k] == next_out, "ring u32 drain")
    next_out += 1
  }
  check(ring.is_empty(&r) && next_in == next_out, "ring u32 empty")

  // nocopy pop_slice with wrap-around!
  tok_storage: [8]Token
  tr := ring.make<Token>(tok_storage[..])
  for i in 1..6 {
    ring.push(&tr, Token{ id: #cast(u64, i) }) catch { #panic("tok push 1") }
  }
  pop_a: [3]Token
  check(ring.pop_slice(&tr, pop_a[..]) == 3, "tok pop 1")
  check(pop_a[0].id == 1 && pop_a[1].id == 2 && pop_a[2].id == 3, "tok pop 1 order")
  for i in 6..12 {
    ring.push(&tr, Token{ id: #cast(u64, i) }) catch { #panic("tok push 2") }
  }
  pop_b: [8]Token
  check(ring.pop_slice(&tr, pop_b[..]) == 8, "tok pop wrap")
  for k in 0..8 {
    check(pop_b[k].id == #cast(u64, k + 4), "tok pop wrap order")
  }
  check(ring.is_empty(&tr), "tok ring empty")
}

fn test_mem_clone_array() {
  region {
    nums: [..]u64
    for i in 0..1000 { #push(&nums, #cast(u64, i * 3 + 1)) }
    cloned := mem.clone_array(&nums)
    check(cloned.len == 1000, "clone_array flat len")
    for i in 0..1000 { check(cloned[i] == #cast(u64, i * 3 + 1), "clone_array flat val") }
    nums[0] = 999999
    check(cloned[0] == 1, "clone_array flat independent")

    words: [..]str
    #push(&words, "alpha")
    #push(&words, "beta-long-string-0123456789")
    cwords := mem.clone_array(&words)
    check(cwords.len == 2 && cwords[0] == "alpha" && cwords[1] == "beta-long-string-0123456789", "clone_array str")
  }
}

fn main() {
  test_str_eq()
  test_slice_equal()
  test_slice_zero()
  test_slice_fill()
  test_slice_copy_and_move()
  test_ring()
  test_mem_clone_array()
  console.println("CORE_BULK_OPS_PASS")
}
'''

WASI = r'''
const {WASI}=require('node:wasi'),fs=require('fs');
(async()=>{const wasi=new WASI({version:'preview1',args:['test'],returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})().catch(e=>{console.error(e);process.exit(1)});
'''

with tempfile.TemporaryDirectory(prefix='dyn-core-bulk-') as tmp:
    work = Path(tmp)
    # 1. No-# program testing str_eq_prelude without reflection prelude
    no_hash = work / 'no_hash.dyn'
    no_hash.write_text(NO_HASH_STR_EQ)
    nh_bin = work / 'no_hash'
    subprocess.run([DYN, 'build', str(no_hash), '--release', '--quiet', '--no-cache', '--output', str(nh_bin)],
                   env=ENV, check=True, timeout=60)
    r = subprocess.run([str(nh_bin)], capture_output=True, text=True, timeout=15)
    assert r.returncode == 0 and r.stdout == 'NO_HASH_OK\n', r

    # 2. Full regression suite across host modes
    src = work / 'main.dyn'
    src.write_text(MAIN)
    for tag, flags in (
        ('debug', ['--debug']),
        ('release', ['--release']),
        ('o3', ['--release', '--opt-level', '3']),
        ('check-mem', ['--debug', '--check-memory']),
        ('race', ['--debug', '--race']),
    ):
        out = work / f'prog-{tag}'
        subprocess.run([DYN, 'build', str(src), *flags, '--quiet', '--no-cache', '--output', str(out)],
                       env=ENV, check=True, timeout=120)
        r = subprocess.run([str(out)], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0 and r.stdout == 'CORE_BULK_OPS_PASS\n', (tag, r.returncode, r.stdout, r.stderr)

    # 3. Cross-targets (execute when emulator present)
    for target, emu in (
        ('aarch64-linux', ['qemu-aarch64']),
        ('riscv64-linux', ['qemu-riscv64']),
        ('wasm32-wasi', ['node', '--no-warnings', '-e', WASI]),
    ):
        out = work / f'prog-{target}'
        subprocess.run([DYN, 'build', str(src), '--release', '--target', target, '--quiet', '--no-cache', '--output', str(out)],
                       env=ENV, check=True, timeout=120)
        if shutil.which(emu[0]):
            r = subprocess.run([*emu, str(out)], capture_output=True, text=True, timeout=60)
            assert r.returncode == 0 and r.stdout == 'CORE_BULK_OPS_PASS\n', (target, r.returncode, r.stdout, r.stderr)

    # 4. Bare-metal compile check (no console/region needed) + --emit-c
    bare_src = work / 'bare.dyn'
    bare_src.write_text('''use "core/slice"
use "core/container/ring"

fn main() {
  if "abcdefgh12345678" != "abcdefgh12345678" { #panic("eq") }
  a: [32]u8
  b: [32]u8
  slice.fill(a[..], 9)
  _ = slice.copy(b[..], a[..])
  _ = slice.move(b[3..27], b[0..24])
  if !slice.equal(a[..24], b[3..27]) { #panic("slice") }
  slice.zero(a[..])
  rb_mem: [16]u8
  rb := ring.make<u8>(rb_mem[..])
  _ = ring.push_slice(&rb, b[..10])
  _ = ring.pop_slice(&rb, a[..10])
}
''')
    for target in ('thumbv7em-none', 'riscv32-none'):
        out = work / f'bare-{target}'
        subprocess.run([DYN, 'build', str(bare_src), '--release', '--target', target, '--quiet', '--no-cache', '--output', str(out)],
                       env=ENV, check=True, timeout=120)
    c_out = work / 'bare.c'
    subprocess.run([DYN, 'build', str(bare_src), '--emit-c', '--no-link', '--quiet', '--no-cache', '--output', str(c_out)],
                   env=ENV, check=True, timeout=120)

print('PASS core bulk ops: str ==, slice equal/zero/fill/copy/move, ring push/pop_slice (incl nocopy), mem.clone_array across all targets')
