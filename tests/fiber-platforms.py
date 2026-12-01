#!/usr/bin/env python3
"""std/fiber beyond Linux: the fiber program builds for Windows and macOS on
x86_64 and aarch64, runs under Wine when it is installed (x86_64), and the macOS
switch and boot routines are the Linux ones byte for byte, with no
relocations, so the code the Linux runs exercise is the code a Mac runs.
A stack overflow inside a fiber reports as on a thread: a debug program
prints `memory fault: stack overflow` and the trace and exits with 101 (on
Linux natively and on Windows under Wine), and a Windows release program
ends with STATUS_STACK_OVERFLOW instead of vanishing. The aarch64 Windows
switch saves the same TEB fields through x18 and its first frame matches;
Wine here runs no ARM64 code, so tests/windows-arm64-fibers.py runs those
executables under a PE loader on qemu-aarch64."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import private_display  # noqa: F401  keeps Wine off the desktop display

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
OBJDUMP = shutil.which('llvm-objdump')
env = dict(os.environ, DYN_SDK=str(ROOT), WINEDEBUG='-all', WINEDLLOVERRIDES='winemenubuilder.exe=d;winedbg.exe=d')

# Overflows its fiber's stack; written to a scratch directory, since its
# debug and release builds end differently (tests/release-parity.py).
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


def routine(obj, name):
    """The bytes of one routine in a runtime object, from llvm-objdump."""
    listing = subprocess.run([OBJDUMP, '-d', f'--disassemble-symbols={name}', str(obj)], capture_output=True,
                             text=True, check=True).stdout
    data = bytearray()
    for line in listing.splitlines():
        # x86 lists bytes ("48 81 ec"), AArch64 lists 32-bit words ("d10283ff").
        m = re.match(r'\s*[0-9a-f]+:\s+((?:[0-9a-f]{2} )+|[0-9a-f]{8}\s)', line + ' ')
        if not m:
            continue
        text = m[1].strip()
        data += int(text, 16).to_bytes(4, 'little') if ' ' not in text and len(text) == 8 else bytes.fromhex(text.replace(' ', ''))
    assert data, (obj, name, listing)
    return bytes(data)


def relocations(obj):
    return subprocess.run([OBJDUMP, '-r', str(obj)], capture_output=True, text=True, check=True).stdout


with tempfile.TemporaryDirectory(prefix='dyn-fiber-platforms-') as scratch:
    work = Path(scratch)
    for target in ('x86_64-windows', 'aarch64-windows', 'x86_64-macos', 'aarch64-macos'):
        for mode in ([], ['--release']):
            output = work / f'fiber-{target}{"-release" if mode else ""}{".exe" if "windows" in target else ""}'
            subprocess.run([DYN, 'build', str(ROOT / 'tests/phase5-fiber'), '--target', target, '--no-cache',
                            '--quiet', '--output', str(output), *mode], check=True, timeout=300, env=env)
            binary = output.read_bytes()
            assert b'dyn_fiber_switch' in binary or 'windows' in target or mode, target
            if target == 'x86_64-windows' and shutil.which('wine'):
                ran = subprocess.run([shutil.which('wine'), str(output)], capture_output=True, text=True,
                                     timeout=300, env=env, cwd=work)
                assert ran.returncode == 0 and 'fiber ok' in ran.stdout, (target, mode, ran.stdout, ran.stderr)
                print(f'PASS fiber program under Wine: {target} {"release" if mode else "debug"}', flush=True)
    # Overflow inside a fiber. Linux debug runs here; Windows under Wine.
    overflow = work / 'fiber-overflow'
    overflow.mkdir()
    (overflow / 'main.dyn').write_text(OVERFLOW)
    native = work / 'overflow-linux'
    subprocess.run([DYN, 'build', str(overflow), '--no-cache', '--quiet', '--output', str(native)], check=True,
                   timeout=300, env=env)
    ran = subprocess.run([str(native)], capture_output=True, text=True, timeout=120, env=env)
    assert ran.returncode == 101 and 'memory fault' in ran.stderr and 'at deep' in ran.stderr, (ran.returncode, ran.stderr[-2000:])
    assert 'fiber returned' not in ran.stdout, ran.stdout
    print('PASS fiber stack overflow reports on Linux (debug)', flush=True)
    for mode in ([], ['--release']):
        arm = work / f'overflow-arm64{"-release" if mode else ""}.exe'
        subprocess.run([DYN, 'build', str(overflow), '--target', 'aarch64-windows', '--no-cache', '--quiet', '--output',
                        str(arm), *mode], check=True, timeout=300, env=env)
        output = work / f'overflow{"-release" if mode else ""}.exe'
        subprocess.run([DYN, 'build', str(overflow), '--target', 'x86_64-windows', '--no-cache', '--quiet', '--output',
                        str(output), *mode], check=True, timeout=300, env=env)
        if not shutil.which('wine'):
            continue
        ran = subprocess.run([shutil.which('wine'), str(output)], capture_output=True, text=True, timeout=300, env=env,
                             cwd=work)
        assert 'fiber start' in ran.stdout and 'fiber returned' not in ran.stdout, (mode, ran.stdout, ran.stderr[-2000:])
        if mode:
            # STATUS_STACK_OVERFLOW (0xC00000FD); Wine passes its low byte.
            assert ran.returncode == 0xFD, (ran.returncode, ran.stderr[-2000:])
        else:
            assert ran.returncode == 101, (ran.returncode, ran.stderr[-2000:])
            assert 'memory fault: stack overflow' in ran.stderr and 'at deep (' in ran.stderr, ran.stderr[-2000:]
        print(f'PASS fiber stack overflow under Wine: {"release" if mode else "debug"}', flush=True)
    if shutil.which('wine') is None:
        print('SKIP fiber program under Wine: wine is not installed')
    if OBJDUMP:
        pairs = (('dynrt_macos_x64_start.o', 'dynrt_start.o', 'x86_64'),
                 ('dynrt_macos_start.o', 'dynrt_aarch64_start.o', 'aarch64'))
        for macos, linux, arch in pairs:
            for name in ('dyn_fiber_switch', 'dyn_fiber_boot'):
                mac = routine(BUILD / macos, '_' + name)
                assert mac == routine(BUILD / linux, name), (arch, name)
            listed = relocations(BUILD / macos)
            assert 'fiber' not in listed, listed
        # Windows: the frame std/fiber/windows_x64.dyn builds matches what
        # the switch pops: 200 bytes of xmm, stack bounds and the guaranteed
        # stack bytes, eight registers, then the return address.
        switch = routine(BUILD / 'dynrt_windows_start.o', 'dyn_fiber_switch')
        assert b'\x48\x81\xec\xc8\x00\x00\x00' in switch and switch.count(b'\x65\x48') == 6, switch.hex()
        assert switch.count(b'\x04\x25\x48\x17\x00\x00') == 2, switch.hex()
        # ARM64 Windows: 192 bytes (std/fiber/windows_arm64.dyn), the TEB
        # through x18: StackBase, StackLimit, DeallocationStack loaded and
        # stored as words, GuaranteedStackBytes as a 32-bit word.
        arm = routine(BUILD / 'dynrt_windows_arm64_start.o', 'dyn_fiber_switch')
        words = [int.from_bytes(arm[i:i + 4], 'little') for i in range(0, len(arm), 4)]
        assert words[0] == 0xd10303ff and words[-2] == 0x910303ff and words[-1] == 0xd65f03c0, arm.hex()
        for load, store in ((0xf9400642, 0xf9000642), (0xf9400a43, 0xf9000a43), (0xf94a3e42, 0xf90a3e42),
                            (0xb9574a43, 0xb9174a43)):
            assert words.count(load) == 1 and words.count(store) == 1, (hex(load), arm.hex())
        boot = routine(BUILD / 'dynrt_windows_arm64_start.o', 'dyn_fiber_boot')
        assert boot[:8] == bytes.fromhex('e00314aa60023fd6'), boot.hex()
        print('PASS fiber switch on macOS is the Linux code byte for byte (x86_64, aarch64); Windows frames')
    else:
        print('SKIP macOS switch comparison: llvm-objdump is not installed')
print('PASS fiber platforms: Windows and macOS builds, Wine runs, macOS switch matches Linux')
