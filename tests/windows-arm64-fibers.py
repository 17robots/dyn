#!/usr/bin/env python3
"""std/fiber on Windows ARM64, run: the switch, the boot and the overflow.

No ARM64 Windows or Wine runs here, so tests/windows-arm64-fibers/loader, an
aarch64-linux program run under qemu-aarch64, loads the aarch64-windows
executables (see its comment): KERNEL32 imports bound to its own functions,
a fake TEB in x18, Windows's guard page stack growth and exception dispatch.
The executables are the ones a Windows ARM64 machine runs, unchanged.

1. tests/phase5-fiber (switches between fibers, nested resumes, floats and
   callee-saved registers across yields, deep recursion, isolated panics),
   debug and release: `fiber ok`, and at exit the TEB's stack fields are the
   main thread's again, so every switch restored them.
2. A fiber that recurses until its stack runs out: its guard page faults
   inside the TEB's stack range, which only holds the fiber's bounds when
   dyn_fiber_switch stored them, so the thread gets STATUS_STACK_OVERFLOW.
   Debug prints `memory fault: stack overflow` and a trace through
   std.fiber.fiber_main (entered through dyn_fiber_boot) and exits with 101;
   release ends with the exception code's low byte, 0xFD.
3. The same debug program with the switch's StackBase and
   DeallocationStack stores patched to nops reports an invalid address
   instead: the loader checks what the switch writes.

Skips when qemu-aarch64 is not installed (QEMU_USER_AARCH64 names another)."""
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
QEMU = shlex.split(os.environ.get('QEMU_USER_AARCH64', '')) or (
    [shutil.which('qemu-aarch64')] if shutil.which('qemu-aarch64') else [])
env = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

OVERFLOW = '''use "std/console"
use mem "heap/mem"
use fiber "std/fiber"

// Recurses until the fiber's stack runs out.
fn deep(depth: u64) u64 {
  buffer: [512]u8
  buffer[depth % 512] = 1
  return deep(depth + 1) + buffer[3]
}

struct Job { value: u64 }

fn work(job: *Job) {
  job.value = deep(0)
}

fn main() {
  arena := mem.arena_alloc(1 << 20)
  console.println("fiber start")
  job := Job{}
  f := fiber.alloc(arena, 1 << 20, work, &job) catch { return }
  _ = fiber.resume(f)
  console.println("fiber returned {}", job.value)
}
'''

# str x2, [x18, #8] (StackBase) and str x2, [x18, #0x1478] (DeallocationStack).
TEB_STORES = (0xf9000642, 0xf90a3e42)


def build(source, output, target, *mode):
    subprocess.run([DYN, 'build', str(source), '--target', target, '--no-cache', '--quiet', '--output', str(output),
                    *mode], check=True, timeout=300, env=env)


def run(loader, program):
    return subprocess.run([*QEMU, str(loader), str(program)], capture_output=True, text=True, timeout=120)


if not QEMU:
    print('SKIP Windows ARM64 fibers: qemu-aarch64 is not installed')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='dyn-windows-arm64-fibers-') as scratch:
    work = Path(scratch)
    loader = work / 'loader'
    build(ROOT / 'tests/windows-arm64-fibers/loader', loader, 'aarch64-linux', '--release')
    for mode in ([], ['--release']):
        label = 'release' if mode else 'debug'
        program = work / f'fiber-{label}.exe'
        build(ROOT / 'tests/phase5-fiber', program, 'aarch64-windows', *mode)
        ran = run(loader, program)
        assert ran.returncode == 0 and 'fiber ok' in ran.stdout, (label, ran.returncode, ran.stdout, ran.stderr)
    (work / 'overflow').mkdir()
    (work / 'overflow/main.dyn').write_text(OVERFLOW)
    for mode in ([], ['--release']):
        label = 'release' if mode else 'debug'
        program = work / f'overflow-{label}.exe'
        build(work / 'overflow', program, 'aarch64-windows', *mode)
        ran = run(loader, program)
        assert 'fiber start' in ran.stdout and 'fiber returned' not in ran.stdout, (label, ran.stdout, ran.stderr[-2000:])
        if mode:
            assert ran.returncode == 0xFD, (label, ran.returncode, ran.stderr[-2000:])
            continue
        assert ran.returncode == 101, (label, ran.returncode, ran.stderr[-2000:])
        assert 'memory fault: stack overflow' in ran.stderr and 'at deep (' in ran.stderr, ran.stderr[-2000:]
        assert 'at std.fiber.fiber_main (' in ran.stderr, ran.stderr[-2000:]
        data = bytearray(program.read_bytes())
        patched = 0
        for store in TEB_STORES:
            needle = struct.pack('<I', store)
            at = data.find(needle)
            while at >= 0:
                if at % 4 == 0:
                    data[at:at + 4] = struct.pack('<I', 0xd503201f)
                    patched += 1
                at = data.find(needle, at + 4)
        assert patched == 2, patched
        broken = work / 'overflow-broken.exe'
        broken.write_bytes(bytes(data))
        ran = run(loader, broken)
        assert 'memory fault: invalid address' in ran.stderr and 'stack overflow' not in ran.stderr, ran.stderr[-2000:]
print('PASS Windows ARM64 fibers under a PE loader on qemu-aarch64: switch and boot (debug/release, TEB restored), '
      'stack overflow inside a fiber (101 with trace, 0xFD), and a switch without its TEB stores is caught')
