#!/usr/bin/env python3
"""The executable cache key covers the runtime objects a board links.

A bare-metal board picks its start runtime: the UEFI runtime (and its
firmware calls) for an EFI image, the hooks runtime for runtime "none",
the SBI runtime for a supervisor board, the target's own otherwise. The
key used to hash the target's default objects whatever the board chose
(x86_64-none even hashed the Linux start object), so a changed UEFI or
hooks runtime reused the stale image. A private compiler layout (the
compiler and copies of its runtime objects) builds each board, then each
object the link takes is changed in turn: the build must link again, not
report "cached"."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve()

PROGRAM = 'fn main() {}\n'
ENTRY = '#file(raw)\nexport fn entry "board_entry"() {\n  for {\n  }\n}\n'
# (label, board, program, the release objects the link takes)
CASES = [
    ('uefi x86_64', 'uefi-x86_64', PROGRAM,
     ['dynrt_x86_64_uefi_release.o', 'dynrt_x86_64_none_support.o', 'dynrt_x86_64_uefi_support.o']),
    ('uefi aarch64', 'uefi-aarch64', PROGRAM,
     ['dynrt_aarch64_uefi_release.o', 'dynrt_aarch64_none_support.o', 'dynrt_aarch64_uefi_support.o']),
    ('aarch64 virt', 'qemu-virt-aarch64', PROGRAM, ['dynrt_aarch64_none_release.o', 'dynrt_aarch64_none_support.o']),
    ('riscv64 sbi', 'qemu-virt-riscv64-sbi', PROGRAM,
     ['dynrt_riscv64_none_sbi_release.o', 'dynrt_riscv64_none_support.o']),
    ('riscv64 hooks', 'HOOKS', ENTRY, ['dynrt_riscv64_none_hooks_release.o', 'dynrt_riscv64_none_support.o']),
    ('thumb soft', 'qemu-mps2-an500', PROGRAM, ['dynrt_thumbv7em_none_release.o', 'dynrt_thumbv7em_none_support.o']),
]

with tempfile.TemporaryDirectory(prefix='dyn-board-runtime-cache-') as directory:
    work = Path(directory)
    private = work / 'bin'
    private.mkdir()
    shutil.copy2(DYN, private / 'dyn')
    for runtime in list(DYN.parent.glob('dynrt_*.o')) + list((DYN.parent / '../lib/dyn').glob('dynrt_*.o')):
        shutil.copy2(runtime, private / runtime.name)
    hooks = work / 'riscv64-hooks.dcf'
    hooks.write_text((ROOT / 'boards/qemu-virt-riscv64.dcf').read_text() + 'runtime = none\nentry = board_entry\n')
    env = dict(os.environ, DYN_CACHE_DIR=str(work / 'cache'), DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
    for label, board, program, objects in CASES:
        source = work / label.replace(' ', '-')
        source.mkdir()
        (source / 'main.dyn').write_text(program)
        output = work / f'{source.name}.image'

        def build():
            result = subprocess.run([private / 'dyn', 'build', source, '--board', hooks if board == 'HOOKS' else board,
                                     '--release', '--output', output], env=env, capture_output=True, text=True,
                                    timeout=120)
            assert result.returncode == 0, (label, result.stderr)
            return 'cached ' in result.stdout

        build()
        assert build(), (label, 'second build is not cached')
        for name in objects:
            assert (private / name).exists(), (label, name)
            with (private / name).open('ab') as changed:
                changed.write(b'board-runtime-cache')
            assert not build(), (label, f'{name} changed, yet the image came from the cache')
            assert build(), (label, 'not cached again')
print('PASS board runtime cache: the UEFI, hooks, SBI, EL1 and Thumb runtimes and the UEFI firmware calls key the image')
