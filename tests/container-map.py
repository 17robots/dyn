#!/usr/bin/env python3
"""heap/container/map behaves the same in debug, release and on AArch64."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
with tempfile.TemporaryDirectory(prefix='dyn-container-map-') as temporary:
    for name, flags, emulator in (('debug', ['--debug'], []), ('release', ['--release', '--opt-level', '3'], []),
                                  ('arm', ['--target', 'aarch64-linux', '--release'], ['qemu-aarch64'])):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(ROOT / 'tests/container-map'), *flags, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=120)
        if not emulator or shutil.which(emulator[0]):
            subprocess.run([*emulator, str(program)], check=True, timeout=60)
    # insert on a map no make function set up names the fix.
    unset = Path(temporary) / 'unset'
    unset.mkdir()
    (unset / 'main.dyn').write_text('use "heap/container/map"\n'
        'fn main() {\n  m: map.Map<u64, i32>\n  map.insert(&m, 1, 2)\n}\n')
    subprocess.run([DYN, 'build', str(unset), '--quiet', '--no-cache', '--output', str(unset / 'program')],
                   check=True, timeout=120)
    result = subprocess.run([str(unset / 'program')], capture_output=True, text=True, timeout=30)
    assert result.returncode != 0 and 'make the map with map.make' in result.stderr, result
    # Compile errors: pointer keys or values without make_borrowing, and copies of a map.
    for label, body, message in (
            ('pointer-key', '  m := map.make<*u8, i32>()\n  map.release(&m)\n',
             'the key type holds pointers the map would not own; use map.make_borrowing'),
            ('pointer-value', '  m := map.make_in<u64, []i32>(nil)\n  map.release(&m)\n',
             'the value type holds pointers the map would not own; use map.make_borrowing'),
            ('copy', '  m := map.make<u64, i32>()\n  n := m\n  map.release(&n)\n', 'nocopy')):
        case = Path(temporary) / label
        case.mkdir()
        (case / 'main.dyn').write_text('use "heap/container/map"\nfn main() {\n' + body + '}\n')
        result = subprocess.run([DYN, 'check', str(case)], capture_output=True, text=True, timeout=120)
        assert result.returncode != 0 and message in result.stderr + result.stdout, (label, result)
print('PASS container map')
