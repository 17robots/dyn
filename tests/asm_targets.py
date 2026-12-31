"""Builds a Dyn program for each #asm architecture and runs it: x86-64
natively, AArch64 and RISC-V64 Linux under qemu-user, RISC-V32 and Thumb
bare metal under qemu-system. A target whose emulator is missing is
skipped. Shared by the #asm operand tests."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import private_display  # Wine never sees the desktop display; see tests/private_display.py

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

# arch: (target, emulator command, register bits)
TARGETS = {
    'x86_64': ('x86_64-linux', [], 64),
    'aarch64': ('aarch64-linux', ['qemu-aarch64'], 64),
    'riscv64': ('riscv64-linux', ['qemu-riscv64'], 64),
    'riscv32': ('riscv32-none', ['qemu-system-riscv32', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
                32),
    'thumb': ('thumbv7em-none', ['qemu-system-arm', '-machine', 'mps2-an500', '-nographic', '-semihosting', '-kernel'],
              32),
    'windows': ('x86_64-windows', ['wine'], 64),
}


def available(arch):
    target, emulator, _ = TARGETS[arch]
    if arch in ('x86_64', 'windows') and (platform.machine() not in ('x86_64', 'AMD64') or
                                          not sys.platform.startswith('linux')):
        return False
    return not emulator or shutil.which(emulator[0]) is not None


def build(arch, source, mode, directory, extra=()):
    """Builds source for arch in mode (--debug or --release); returns the
    executable's path."""
    target = TARGETS[arch][0]
    work = Path(directory) / f'{arch}{mode}'
    work.mkdir(parents=True, exist_ok=True)
    (work / 'main.dyn').write_text(source if source.lstrip().startswith('#file(raw)') else '#file(raw)\n' + source)
    output = work / ('program.exe' if arch == 'windows' else 'program')
    built = subprocess.run([DYN, 'build', mode, '--no-cache', '--quiet', '--target', target, *extra, '--output',
                            str(output), str(work)], capture_output=True, text=True, env=ENV, timeout=300)
    if built.returncode:
        raise SystemExit(f'{arch} {mode}: build failed\n{built.stdout}{built.stderr}')
    return output


def run(arch, program, timeout=120):
    emulator = TARGETS[arch][1]
    env = dict(ENV, WINEDEBUG='-all') if arch == 'windows' else ENV
    ran = subprocess.run([*emulator, str(program)], capture_output=True, text=True, env=env, timeout=timeout)
    return ran.returncode, ran.stdout.replace('\r\n', '\n'), ran.stderr


def build_and_run(arch, source, mode, extra=()):
    with tempfile.TemporaryDirectory(prefix=f'dyn-asm-{arch}-') as directory:
        return run(arch, build(arch, source, mode, directory, extra))
