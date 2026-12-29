#!/usr/bin/env python3
"""Generic symbols distinguish equal diagnostic names from different packages."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
with tempfile.TemporaryDirectory(prefix='dyn-generic-identity-') as directory:
    work = Path(directory)
    shared = work / 'alloc'
    shared.mkdir()
    (shared / 'main.dyn').write_text('''pub fn two<T>() []T in region {
  return #alloc_many(T, 2)
}
''')
    for name, size in (('left', 1), ('right', 7)):
        package = work / name
        package.mkdir()
        (package / 'main.dyn').write_text('''use "alloc"
pub struct Event { bytes: [''' + str(size) + ''']u64 }
pub enum Mode { A, B }
pub struct Id { raw: u64 }
type Transform = fn(Event) Event
pub fn exercise() usize {
  region {
    events := alloc.two<Event>()
    pointers := alloc.two<*Event>()
    arrays := alloc.two<[2]Event>()
    slices := alloc.two<[]const Event>()
    functions := alloc.two<Transform>()
    modes := alloc.two<Mode>()
    ids := alloc.two<Id>()
    return #typeof(Event).size + events.len + pointers.len + arrays.len + slices.len + functions.len + modes.len + ids.len
  }
}
''')
    (work / 'main.dyn').write_text('''use "left"
use "right"
fn main() {
  if left.exercise() != 22 || right.exercise() != 70 { #panic("generic nominal identity") }
}
''')
    for mode in ('--debug', '--release'):
        for cached in (False, True):
            command = [DYN, 'build', str(work), mode, '--quiet', '--output', str(work / 'program')]
            if not cached:
                command += ['--no-cache']
            subprocess.run(command, check=True, timeout=300)
            subprocess.run([str(work / 'program')], check=True, timeout=30)
print('PASS generic identity: structs, enums, distincts, nested pointers/arrays/slices/functions, debug/release/cache')
