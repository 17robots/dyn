#!/usr/bin/env python3
"""dyn vet findings (duplicate imports), silent check and build, and explicit
ownership transfer of a region-owning struct."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
with tempfile.TemporaryDirectory(prefix='dyn-owner-warnings-') as temporary:
    project = Path(temporary)
    source = project / 'main.dyn'
    source.write_text('''struct Holder {
  mem: region,
}
fn main() {
  original: Holder
  duplicate := original
  _ = duplicate
}
''')
    command = [DYN, 'check', str(project), '--no-cache', '--diagnostics', 'json']
    normal = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert normal.returncode == 1 and 'cannot copy nocopy type' in normal.stderr, normal.stderr
    source.write_text('''struct Holder {
  mem: region,
}
fn main() {
  original: Holder
  _ = &original
}
''')
    ok_check = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert ok_check.returncode == 0, ok_check.stderr
    for removed in ('--warnings-as-errors', '--no-warnings'):
        rejected = subprocess.run([*command, removed], capture_output=True, text=True, timeout=30)
        assert rejected.returncode == 2, (removed, rejected.stderr)
    (project / 'other.dyn').write_text('use raw "core/bytes"\n')
    aliases = subprocess.run([DYN, 'vet', str(project), '--no-cache'], capture_output=True, text=True, timeout=30)
    assert 'imported more than once' not in aliases.stderr, aliases.stderr
    (project / 'other.dyn').write_text('use raw "core/bytes"\nuse another "core/bytes"\n')
    aliases = subprocess.run([DYN, 'vet', str(project), '--no-cache'], capture_output=True, text=True, timeout=30)
    assert aliases.returncode == 1 and 'imported more than once' in aliases.stderr, aliases.stderr
    assert 'imported more than once' not in subprocess.run(command, capture_output=True, text=True, timeout=30).stderr
    (project / 'other.dyn').unlink()
    source.write_text('''struct Holder {
  pointer: *u8,
  mem: region,
}
fn main() {
  created: Holder
  in created.mem {
    created.pointer = #alloc(u8)
    created.pointer.* = 42
  }
  moved := #take(&created)
  if created.pointer != nil || moved.pointer.* != 42 { #panic("transfer") }
  #clear(&created.mem)
  if moved.pointer.* != 42 { #panic("old owner") }
  #clear(&moved.mem)
}
''')
    vet_taken = subprocess.run([DYN, 'vet', str(project), '--no-cache'], capture_output=True, text=True, timeout=30)
    assert vet_taken.returncode == 1 and "after '#take(&created)'" in vet_taken.stderr and 'moved and zeroed here' in vet_taken.stderr, vet_taken.stderr
    for release in (False, True):
        output = project / 'program'
        subprocess.run([DYN, 'build', str(project), '--no-cache',
                        '--output', str(output), *(['--release'] if release else [])], check=True, timeout=120)
        subprocess.run([str(output)], check=True, timeout=10)
    # Clean vet when moved-from variable is not read after #take
    source.write_text('''struct Holder {
  pointer: *u8,
  mem: region,
}
fn main() {
  created: Holder
  in created.mem {
    created.pointer = #alloc(u8)
    created.pointer.* = 42
  }
  moved := #take(&created)
  if moved.pointer.* != 42 { #panic("transfer") }
  #clear(&moved.mem)
}
''')
    subprocess.run([DYN, 'vet', str(project), '--no-cache', '--quiet'], check=True, timeout=30)
print('PASS dyn vet findings, silent check/build and explicit ownership transfer')
