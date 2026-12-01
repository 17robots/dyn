#!/usr/bin/env python3
"""core/arch/riscv64/sbi's error enum is SbiErr (errors are <Noun>Err). The
old name SbiError says so, and `dyn fix --target riscv64-none` renames it
in types and values (and writes the compared variant as .AlreadyStarted,
rule 5); a second run applies nothing."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
OLD = '''use "std/console"
use sbi "core/arch/riscv64/sbi"

fn started(hart: usize) !sbi.SbiError {
  sbi.hart_start(hart, 0, 0) catch err {
    if err == sbi.SbiError.AlreadyStarted { return }
    fail err
  }
}

fn main() {
  started(1) catch { console.println("no") }
}
'''


def run(*arguments):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=120)


with tempfile.TemporaryDirectory() as directory:
    project = Path(directory)
    (project / 'main.dyn').write_text(OLD)
    checked = run('check', str(project), '--target', 'riscv64-none')
    assert checked.returncode and "'sbi.SbiError' was removed: use sbi.SbiErr, the same enum" in checked.stderr, checked
    fixed = run('fix', str(project), '--target', 'riscv64-none')
    assert fixed.returncode == 0 and '3 fixes applied' in fixed.stdout, fixed
    assert (project / 'main.dyn').read_text() == OLD.replace('SbiError', 'SbiErr').replace('sbi.SbiErr.AlreadyStarted', '.AlreadyStarted')
    again = run('fix', str(project), '--target', 'riscv64-none')
    assert '0 fixes applied' in again.stdout, again
print('PASS sbi.SbiErr: the old name explains itself and dyn fix renames it')
