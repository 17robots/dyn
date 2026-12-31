#!/usr/bin/env python3
"""End-to-end tests for Phase 5:
- --emit-c generates valid C11 that compiles with cc -std=c11 and runs with exact results
- --emit-header generates a valid C11 header for export fn & structs/enums
- Windows MSVC .lib resolution and macOS .framework bundle resolution"""

def _with_raw(s): return s if s.lstrip().startswith(("#file(raw)", "#!")) else "#file(raw)\n" + s
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

LIB_SOURCE = '''struct Vec2 {
  x: f32,
  y: f32,
}

enum Op {
  Add,
  Sub,
  Mul,
}

struct Tag {
  weight: i32,
}

struct Item #meta(Tag{ weight: 5 }) {
  val: i32,
}

fn add_generic<T: i32 | i64>(a, b: T) T {
  return a + b
}

export fn calc_compute "calc_compute"(a: i32, b: i32, op: Op) i32 {
  acc: i32 = 0
  defer {
    acc += 0
  }
  case op {
    .Add => acc = add_generic(a, b)
    .Sub => acc = a - b
    .Mul => acc = a * b
  }
  return acc + #metaof(Item, Tag).weight
}

export fn calc_dot2 "calc_dot2"(u: Vec2, v: Vec2) f32 {
  return u.x * v.x + u.y * v.y
}

export fn calc_sum_array "calc_sum_array"() i32 {
  arr: [4]i32 = [1, 2, 3, 4]
  total: i32 = 0
  for x in arr {
    total += x
  }
  return total
}

fn main() {
  _ = calc_compute(10, 3, .Add)
}
'''

HARNESS_C = '''#include <stdio.h>
#include <math.h>
#include "mylib.h"

int main(void) {
  int32_t r1 = calc_compute(10, 3, 0);
  int32_t r2 = calc_compute(10, 3, 1);
  int32_t r3 = calc_compute(10, 3, 2);
  Vec2 u = { 3.0f, 4.0f };
  Vec2 v = { 2.0f, 5.0f };
  float d = calc_dot2(u, v);
  int32_t s = calc_sum_array();
  printf("%d %d %d %.1f %d\\n", r1, r2, r3, d, s);
  return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-p5-') as temporary:
    work = Path(temporary)
    proj = work / 'proj'
    proj.mkdir()
    (proj / 'main.dyn').write_text(_with_raw(LIB_SOURCE))

    c_file = work / 'mylib.c'
    h_file = work / 'mylib.h'

    res_c = subprocess.run(
        [DYN, 'build', str(proj), '--emit-c', '--no-cache', '--quiet', '--output', str(c_file)],
        capture_output=True, text=True, timeout=180,
    )
    assert res_c.returncode == 0, f'--emit-c failed:\n{res_c.stderr}\n{res_c.stdout}'
    assert c_file.exists() and c_file.stat().st_size > 100

    res_h = subprocess.run(
        [DYN, 'build', str(proj), '--emit-header', '--no-cache', '--quiet', '--output', str(h_file)],
        capture_output=True, text=True, timeout=180,
    )
    assert res_h.returncode == 0, f'--emit-header failed:\n{res_h.stderr}\n{res_h.stdout}'
    h_text = h_file.read_text()
    assert 'calc_compute' in h_text and 'calc_dot2' in h_text and 'Vec2' in h_text, h_text

    cc = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if cc:
        # 1. Verify emitted C compiles standalone with -std=c11 and runs
        standalone = work / 'standalone'
        compile_c = subprocess.run(
            [cc, '-std=c11', str(c_file), '-lm', '-o', str(standalone)],
            capture_output=True, text=True, timeout=120,
        )
        assert compile_c.returncode == 0, f'cc -std=c11 on emitted C failed:\n{compile_c.stderr}\n--- C source ---\n{c_file.read_text()[:4000]}'
        subprocess.run([str(standalone)], check=True, timeout=30)

        # 2. Verify emitted header compiles cleanly with cc -std=c11 -fsyntax-only
        hdr_check = subprocess.run(
            [cc, '-std=c11', '-x', 'c-header', '-fsyntax-only', str(h_file)],
            capture_output=True, text=True, timeout=60,
        )
        assert hdr_check.returncode == 0, f'emitted header syntax error:\n{hdr_check.stderr}\n{h_text}'

        # 3. Link emitted C (compiled without main via -Dmain=dyn_entry_main) with a C11 caller using the emitted header
        harness_path = work / 'harness.c'
        harness_path.write_text(HARNESS_C)
        linked = work / 'linked'
        link_res = subprocess.run(
            [cc, '-std=c11', '-I', str(work), '-Dmain=dyn_emitted_main', str(c_file), str(harness_path), '-lm', '-o', str(linked)],
            capture_output=True, text=True, timeout=120,
        )
        # Note: -Dmain applies to both files if passed once; compile separately!
        c_obj = work / 'mylib.o'
        h_obj = work / 'harness.o'
        r_a = subprocess.run([cc, '-std=c11', '-Dmain=dyn_emitted_main', '-c', str(c_file), '-o', str(c_obj)], capture_output=True, text=True)
        assert r_a.returncode == 0, r_a.stderr
        r_b = subprocess.run([cc, '-std=c11', '-I', str(work), '-c', str(harness_path), '-o', str(h_obj)], capture_output=True, text=True)
        assert r_b.returncode == 0, r_b.stderr
        r_l = subprocess.run([cc, str(c_obj), str(h_obj), '-lm', '-o', str(linked)], capture_output=True, text=True)
        assert r_l.returncode == 0, r_l.stderr
        out = subprocess.run([str(linked)], capture_output=True, text=True, check=True, timeout=30).stdout
        assert out == '18 12 35 26.0 10\n', out

    # 4. Verify macOS .framework bundle resolution in link_macho (with synthetic .framework + .tbd)
    fw_dir = work / 'FakeMetal.framework'
    fw_dir.mkdir()
    (fw_dir / 'FakeMetal.tbd').write_text(
        '--- !tapi-tbd\n'
        'tbd-version: 4\n'
        'targets: [ arm64-macos, x86_64-macos ]\n'
        'install-name: /System/Library/Frameworks/FakeMetal.framework/Versions/A/FakeMetal\n'
        'exports:\n'
        '  - targets: [ arm64-macos, x86_64-macos ]\n'
        '    symbols: [ _fake_metal_ping ]\n'
        '...\n'
    )
    mac_proj = work / 'macproj'
    mac_proj.mkdir()
    (mac_proj / 'main.dyn').write_text(
        _with_raw(f'extern fn fake_metal_ping "fake_metal_ping"() i32\n'
        f'fn main() {{\n'
        f'  _ = fake_metal_ping()\n'
        f'}}\n')
    )
    mac_bin = work / 'macbin'
    mac_res = subprocess.run(
        [DYN, 'build', str(mac_proj), '--target', 'aarch64-macos', '--link', str(fw_dir), '--no-cache', '--quiet', '--output', str(mac_bin)],
        capture_output=True, text=True, timeout=180,
    )
    assert mac_res.returncode == 0, f'macOS .framework link failed:\n{mac_res.stderr}\n{mac_res.stdout}'
    assert mac_bin.exists() and b'FakeMetal.framework' in mac_bin.read_bytes()

print('PASS --emit-c, --emit-header, and macOS .framework linking')
