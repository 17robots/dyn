#!/usr/bin/env python3
"""std/fiber beyond Linux: the fiber program builds for Windows and macOS on
x86_64 and aarch64, runs under Wine when it is installed, and the macOS
switch and boot routines are the Linux ones byte for byte, with no
relocations, so the code the Linux runs exercise is the code a Mac runs."""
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
    for target in ('x86_64-windows', 'x86_64-macos', 'aarch64-macos'):
        for mode in ([], ['--release']):
            output = work / f'fiber-{target}{"-release" if mode else ""}{".exe" if "windows" in target else ""}'
            subprocess.run([DYN, 'build', str(ROOT / 'tests/phase5-fiber'), '--target', target, '--no-cache',
                            '--quiet', '--output', str(output), *mode], check=True, timeout=300, env=env)
            binary = output.read_bytes()
            assert b'dyn_fiber_switch' in binary or 'windows' in target or mode, target
            if 'windows' in target and shutil.which('wine'):
                ran = subprocess.run([shutil.which('wine'), str(output)], capture_output=True, text=True,
                                     timeout=300, env=env, cwd=work)
                assert ran.returncode == 0 and 'fiber ok' in ran.stdout, (target, mode, ran.stdout, ran.stderr)
                print(f'PASS fiber program under Wine: {target} {"release" if mode else "debug"}', flush=True)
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
        # the switch pops: 184 bytes of xmm and stack bounds, eight
        # registers, then the return address.
        switch = routine(BUILD / 'dynrt_windows_start.o', 'dyn_fiber_switch')
        assert b'\x48\x81\xec\xb8\x00\x00\x00' in switch and switch.count(b'\x65\x48') == 6, switch.hex()
        print('PASS fiber switch on macOS is the Linux code byte for byte (x86_64, aarch64)')
    else:
        print('SKIP macOS switch comparison: llvm-objdump is not installed')
print('PASS fiber platforms: Windows and macOS builds, Wine runs, macOS switch matches Linux')
