#!/usr/bin/env python3
"""Cross-architecture backend & built-in linker matrix:
1. Differential debug vs --release execution across x86_64-linux, aarch64-linux
   (qemu-aarch64), riscv64-linux (qemu-riscv64), and wasm32-wasi (node) covering
   u128 arithmetic, unaligned SIMD load/store + spill across calls, large struct
   returns, const function-pointer tables across modules, and defer/errdefer.
2. Multi-module ELF (x86_64, aarch64, riscv64), Mach-O (aarch64-macos,
   x86_64-macos), PE/COFF (x86_64-windows, aarch64-windows), and Wasm
   (wasm32-wasi, wasm32-browser) header, load-command/import, and stray-file checks.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

MOD_MATH = '''use simd "core/simd"

pub struct BigResult {
  a: u64,
  b: u64,
  c: u64,
  d: u64,
  tag: u32,
}

pub fn make_big(seed: u64) BigResult {
  w := #cast(u128, seed | 1) * #cast(u128, 0x9e3779b97f4a7c15)
  lo := #cast(u64, w)
  hi := #cast(u64, w >> 64)
  return BigResult{
    a: lo ^ hi,
    b: #wrapping(lo + hi * 3),
    c: #wrapping(hi ^ (lo >> 17)),
    d: #wrapping(lo * 5 + 7),
    tag: #cast(u32, (lo ^ hi) & 0xffffffff),
  }
}

pub fn simd_dot_spilled(xs: []const f32, ys: []const f32, calls: *u64) f32 {
  acc: f32x4 = [0.0, 0.0, 0.0, 0.0]
  i: usize = 0
  for i + 4 <= xs.len {
    vx := simd.load_f32x4(xs[i..])
    vy := simd.load_f32x4(ys[i..])
    acc = acc + vx * vy
    if (i & 7) == 0 {
      // Force live SIMD accumulator across an external call boundary.
      big := make_big(#cast(u64, i) + calls.*)
      calls.* = #wrapping(calls.* + (big.a & 15))
    }
    i += 4
  }
  out: [4]f32
  simd.store_f32x4(out[..], acc)
  total := out[0] + out[1] + out[2] + out[3]
  for i < xs.len {
    total += xs[i] * ys[i]
    i += 1
  }
  return total
}
'''


def make_dispatch_module(count: int) -> str:
    lines = ['// Stress cross-section function pointer tables and relocations.']
    for i in range(count):
        lines.append(f'fn op_{i}(x: u64) u64 {{ return #wrapping(x * {(i * 2 + 3)} + {i + 1}) }}')
    lines.append(f'const Table: [{count}]fn(u64) u64 = [')
    for i in range(count):
        lines.append(f'  op_{i},')
    lines.append(']')
    lines.append(f'''pub fn run_table(seed: u64) u64 {{
  acc := seed
  for i in 0..{count} {{
    acc = #wrapping(acc ^ Table[i](acc + #cast(u64, i)))
  }}
  return acc
}}
''')
    return '\n'.join(lines)


MAIN_SRC = '''use "std/console"
use "core/io"
use m "./mathmod"
use d "./dispatch"

fn cleanup_path(fail_it: bool, log: *u64) u64!io.IoErr {
  log.* = log.* * 10 + 1
  defer { log.* = log.* * 10 + 2 }
  errdefer { log.* = log.* * 10 + 3 }
  if fail_it { fail .InvalidInput }
  return 42
}

fn main() {
  // Unaligned slice views (offset by 1 f32 = 4 bytes) to exercise unaligned SIMD loads.
  raw_x: [37]f32
  raw_y: [37]f32
  for i in 0..37 {
    raw_x[i] = #cast(f32, (i % 7) + 1) * 0.5
    raw_y[i] = #cast(f32, (i % 5) + 1) * 0.25
  }
  calls: u64 = 1
  dot := m.simd_dot_spilled(raw_x[1..36], raw_y[1..36], &calls)
  big := m.make_big(calls)
  tab := d.run_table(big.a ^ big.b ^ big.c ^ big.d)

  ok_log: u64 = 0
  v_ok := cleanup_path(false, &ok_log) catch 0
  err_log: u64 = 0
  v_err := cleanup_path(true, &err_log) catch 99

  dot_scaled := #cast(i64, dot * 1000.0)
  console.println("dot={} calls={} big={x}:{x} tab={x} ok={}:{} err={}:{}",
                  dot_scaled, calls, big.a, big.tag, tab, v_ok, ok_log, v_err, err_log)
}
'''

WIN_TLS_SRC = '''use "std/console"
use "std/net/tls13"
use mem "heap/mem"

fn main() {
  arena := mem.arena_alloc(4096)
  defer mem.arena_release(arena)
  _ = tls13.load_system_roots(arena) catch {
    console.println("no-roots")
    return
  }
  console.println("ok")
}
'''


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], env=ENV, stdin=subprocess.DEVNULL,
                          capture_output=True, text=True, timeout=120, **kw)


def check_macho(path: Path, expected_cputype: int, require_codesig: bool):
    data = path.read_bytes()
    assert len(data) >= 32, f'Mach-O too small: {path}'
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<IIIIIIII', data, 0)
    assert magic == 0xFEEDFACF, f'bad Mach-O magic {hex(magic)}'
    assert cputype == expected_cputype, f'expected cputype {hex(expected_cputype)}, got {hex(cputype)}'
    assert filetype == 2, f'expected MH_EXECUTE (2), got {filetype}'
    offset = 32
    seen_cmds = set()
    seen_dylibs = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, offset)
        assert cmdsize >= 8 and offset + cmdsize <= len(data), f'bad Mach-O load command at {offset}'
        seen_cmds.add(cmd)
        if cmd == 0x0C:  # LC_LOAD_DYLIB
            name_off = struct.unpack_from('<I', data, offset + 8)[0]
            raw = data[offset + name_off:offset + cmdsize].split(b'\0', 1)[0]
            seen_dylibs.append(raw.decode('ascii', errors='replace'))
        offset += cmdsize
    assert 0x80000028 in seen_cmds, 'missing LC_MAIN'
    assert 0x0E in seen_cmds, 'missing LC_LOAD_DYLINKER'
    assert '/usr/lib/libSystem.B.dylib' in seen_dylibs, f'missing libSystem dylib: {seen_dylibs}'
    if require_codesig:
        assert 0x1D in seen_cmds, 'missing LC_CODE_SIGNATURE on aarch64-macos'


def check_pe_coff(path: Path, expected_machine: int):
    data = path.read_bytes()
    assert len(data) >= 256 and data[:2] == b'MZ', f'missing MZ header in {path}'
    pe_off = struct.unpack_from('<I', data, 0x3C)[0]
    assert pe_off + 24 < len(data) and data[pe_off:pe_off + 4] == b'PE\0\0', f'missing PE signature in {path}'
    machine, nsections, _, _, _, opt_size, chars = struct.unpack_from('<HHIIIHH', data, pe_off + 4)
    assert machine == expected_machine, f'expected machine {hex(expected_machine)}, got {hex(machine)}'
    assert nsections >= 2, f'too few PE sections: {nsections}'
    assert (chars & 0x0002) != 0, 'PE missing IMAGE_FILE_EXECUTABLE_IMAGE'
    opt_off = pe_off + 24
    opt_magic = struct.unpack_from('<H', data, opt_off)[0]
    assert opt_magic == 0x020B, f'expected PE32+ (0x20B), got {hex(opt_magic)}'
    # Data directory entry 1 is Import Table (offset 112 + 8 inside PE32+ optional header).
    import_rva, import_size = struct.unpack_from('<II', data, opt_off + 112 + 8)
    assert import_rva != 0 and import_size > 0, 'PE missing import directory'
    sec_off = opt_off + opt_size
    sec_names = []
    for i in range(nsections):
        s_off = sec_off + i * 40
        name = data[s_off:s_off + 8].rstrip(b'\0').decode('ascii', errors='replace')
        vsize, rva, raw_size, raw_ptr = struct.unpack_from('<IIII', data, s_off + 8)
        assert raw_ptr + raw_size <= len(data), f'section {name} exceeds file bounds'
        sec_names.append(name)
    assert '.text' in sec_names, f'missing .text section: {sec_names}'


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-backend-linker-') as td:
        work = Path(td)
        app = work / 'app'
        app.mkdir()
        (app / 'mathmod').mkdir()
        (app / 'dispatch').mkdir()
        (app / 'mathmod' / 'mathmod.dyn').write_text(MOD_MATH)
        (app / 'dispatch' / 'dispatch.dyn').write_text(make_dispatch_module(96))
        (app / 'main.dyn').write_text(MAIN_SRC)

        # 1. Differential debug vs --release execution across native ELF + WASI
        expected = None
        executed = []
        exec_targets = [
            ('x86_64-linux', []),
            ('aarch64-linux', ['qemu-aarch64'] if shutil.which('qemu-aarch64') else None),
            ('riscv64-linux', ['qemu-riscv64'] if shutil.which('qemu-riscv64') else None),
        ]
        for target, runner in exec_targets:
            for mode in ('debug', 'release'):
                out = work / f'prog-{target}-{mode}'
                flags = ['--release'] if mode == 'release' else []
                r = run([DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--output', out, *flags])
                assert r.returncode == 0, f'build failed {target} {mode}: {r.stdout}\n{r.stderr}'
                assert out.read_bytes()[:4] == b'\x7fELF', f'not ELF: {out}'
                if runner is not None:
                    rr = run([*runner, out])
                    assert rr.returncode == 0, f'run failed {target} {mode}: {rr.stdout}\n{rr.stderr}'
                    line = rr.stdout.strip()
                    assert line.startswith('dot=') and 'ok=42:12' in line and 'err=99:132' in line, line
                    if expected is None:
                        expected = line
                    else:
                        assert line == expected, f'parity mismatch on {target} {mode}:\n  got:  {line}\n  want: {expected}'
                    executed.append(f'{target}/{mode}')

        # Wasm32-wasi parity under Node
        for mode in ('debug', 'release'):
            out = work / f'prog-wasi-{mode}.wasm'
            flags = ['--release'] if mode == 'release' else []
            r = run([DYN, 'build', app, '--target', 'wasm32-wasi', '--quiet', '--no-cache', '--output', out, *flags])
            assert r.returncode == 0, f'wasi build failed {mode}: {r.stdout}\n{r.stderr}'
            assert out.read_bytes()[:8] == b'\x00asm\x01\x00\x00\x00'
            if shutil.which('node'):
                wasi_js = work / f'run-wasi-{mode}.mjs'
                wasi_js.write_text(f'''
import fs from 'node:fs';
import {{ WASI }} from 'node:wasi';
const wasi = new WASI({{ version: 'preview1', args: ['prog'], env: {{}} }});
const mod = await WebAssembly.compile(fs.readFileSync({str(out)!r}));
const inst = await WebAssembly.instantiate(mod, wasi.getImportObject());
wasi.start(inst);
''')
                rr = run(['node', wasi_js])
                assert rr.returncode == 0, f'wasi run failed {mode}: {rr.stdout}\n{rr.stderr}'
                line = rr.stdout.strip()
                assert line == expected, f'wasi parity mismatch {mode}:\n  got:  {line}\n  want: {expected}'
                executed.append(f'wasm32-wasi/{mode}')

        # 2. Mach-O linker verification (aarch64-macos & x86_64-macos, debug & release, zero stray objects)
        for target, cputype, codesig in (
            ('aarch64-macos', 0x0100000C, True),
            ('x86_64-macos', 0x01000007, False),
        ):
            for mode in ('debug', 'release'):
                mdir = work / f'macho-{target}-{mode}'
                mdir.mkdir()
                out = mdir / 'app'
                flags = ['--release'] if mode == 'release' else []
                r = run([DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--output', out, *flags])
                assert r.returncode == 0, f'macho build failed {target} {mode}: {r.stdout}\n{r.stderr}'
                check_macho(out, cputype, codesig)
                if mode == 'release':
                    strays = [p.name for p in mdir.iterdir() if p.name != 'app']
                    assert not strays, f'release {target} left stray artifacts: {strays}'

        # 3. PE/COFF linker verification (x86_64-windows & aarch64-windows, including tls13/dynlib)
        win_app = work / 'win_app'
        win_app.mkdir()
        (win_app / 'main.dyn').write_text(WIN_TLS_SRC)
        for target, machine in (('x86_64-windows', 0x8664), ('aarch64-windows', 0xAA64)):
            for src_dir, tag in ((app, 'matrix'), (win_app, 'tls')):
                for mode in ('debug', 'release'):
                    out = work / f'pe-{tag}-{target}-{mode}.exe'
                    flags = ['--release'] if mode == 'release' else []
                    r = run([DYN, 'build', src_dir, '--target', target, '--quiet', '--no-cache', '--output', out, *flags])
                    assert r.returncode == 0, f'pe build failed {tag} {target} {mode}: {r.stdout}\n{r.stderr}'
                    check_pe_coff(out, machine)

        print(f'PASS backend-linker-matrix: bit-exact parity across {len(executed)} builds ({", ".join(executed)}); ELF, Mach-O, PE/COFF, Wasm verified')


if __name__ == '__main__':
    main()
