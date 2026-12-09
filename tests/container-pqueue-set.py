#!/usr/bin/env python3
"""heap/container/pqueue and heap/container/set: ordering, text copies,
borrowing, walks and a Dijkstra search, in debug, release and on AArch64,
and the compile errors that name the fix."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
with tempfile.TemporaryDirectory(prefix='dyn-container-pqueue-set-') as temporary:
    for name, flags, emulator in (('debug', ['--debug', '--check-memory'], []),
                                  ('release', ['--release', '--opt-level', '3'], []),
                                  ('arm', ['--target', 'aarch64-linux', '--release'], ['qemu-aarch64'])):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(ROOT / 'tests/container-pqueue-set'), *flags, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=120)
        if not emulator or shutil.which(emulator[0]):
            subprocess.run([*emulator, str(program)], check=True, timeout=60)
    for label, body, message in (
            ('queue-pointers', '  q := pqueue.make<Job>(first)\n  pqueue.release(&q)\n',
             'pqueue.make: the value type holds pointers the queue would not own; use pqueue.make_borrowing'),
            ('queue-copy', '  q := pqueue.make<u64>(smaller)\n  r := q\n  pqueue.release(&r)\n', 'nocopy'),
            ('set-padded', '  s := set.make<Gap>()\n  set.release(&s)\n', 'give a padded struct an explicit pad field'),
            ('set-copy', '  s := set.make<u64>()\n  t := s\n  set.release(&t)\n', 'nocopy')):
        case = Path(temporary) / label
        case.mkdir()
        (case / 'main.dyn').write_text(
            'use "heap/container/pqueue"\nuse "heap/container/set"\n'
            'struct Job { name: []const u8 }\nstruct Gap { a: u8, b: u32 }\n'
            'fn first(a: Job, b: Job) bool {\n  return a.name.len < b.name.len\n}\n'
            'fn smaller(a: u64, b: u64) bool {\n  return a < b\n}\n'
            'fn main() {\n' + body + '}\n')
        result = subprocess.run([DYN, 'check', str(case)], capture_output=True, text=True, timeout=120)
        assert result.returncode != 0 and message in result.stderr + result.stdout, (label, result)
print('PASS pqueue and set: order, copies, walks, Dijkstra; debug, release, arm; errors name the fix')
