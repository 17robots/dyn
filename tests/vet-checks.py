#!/usr/bin/env python3
"""dyn vet reports unused locals and imports and casts a slot makes implicit;
--unsafe lists unsafe operations."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
module = str(ROOT / 'tests/vet-checks')
plain = subprocess.run([DYN, 'vet', module], capture_output=True, text=True, timeout=60)
assert plain.returncode == 1 and 'local is never used' in plain.stderr and 'unsafe:' not in plain.stderr, plain
full = subprocess.run([DYN, 'vet', '--unsafe', module], capture_output=True, text=True, timeout=60)
for message in ('unsafe: #slice', 'unsafe: pointer cast', 'unsafe: size multiplication'):
    assert message in full.stderr, (message, full.stderr)
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    (root/'main.dyn').write_text('use "heap/mem"\nuse f "core/fmt"\nfn main() {\n  helper()\n}\n')
    (root/'other.dyn').write_text('fn helper() {\n  arena := mem.arena_alloc(4096)\n  mem.arena_release(arena)\n}\n')
    imports = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    assert imports.returncode == 1 and imports.stderr.count('import is never used') == 1, imports
    assert 'main.dyn:2:' in imports.stderr, imports
    (root/'other.dyn').unlink()
    (root/'main.dyn').write_text("""struct P { n: u64 }
fn take(n: u64) u64 {
  return #cast(u64, n)
}
fn keep(n: u32) u64 {
  wide := #cast(u64, n)
  return wide * #cast(u64, n)
}
fn main() {
  a: u32 = 3
  b: u64 = #cast(u64, a)
  d: [4]u8
  e := d[#cast(usize, a)]
  p := P{ n: #cast(u64, a) }
  _ = take(#cast(u64, e)) + keep(a) + b + p.n
}
""")
    casts = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    found = sorted(int(line.split(':')[1]) for line in casts.stderr.splitlines() if 'cast is implicit here' in line)
    # Untyped locals keep their casts: those set the type. The operand cast
    # on line 7 goes, since the operator widens n to wide's u64.
    assert found == [3, 7, 11, 13, 14, 15], casts.stderr
    # Beside a literal or another cast, an operand cast sets the arithmetic.
    (root/'main.dyn').write_text('''fn mix(a: u32, b: u64, c: i64) u64 {
  x := #cast(u64, a) + b
  y := #cast(u64, a) * 2
  z := #cast(u64, a) * #cast(u64, a)
  if #cast(i64, a) < c {
    return x
  }
  b += #cast(u64, a)
  return y + z + b
}
fn main() {
  _ = mix(1, 2, 3)
}
''')
    operands = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    found = sorted(int(line.split(':')[1]) for line in operands.stderr.splitlines() if 'cast is implicit here' in line)
    assert found == [2, 5, 8], operands.stderr
    # Beside an operand whose range fits the cast's source type (s >> 64 is
    # at most a u64), the cast sets the arithmetic: without it the add would
    # work in u64. Beside a plain u128 it is still implicit.
    (root/'main.dyn').write_text('''fn carry(t: u64, s: u128, big: u128) u64 {
  e := #cast(u64, #cast(u128, t) + (s >> 64))
  k: u128 = #cast(u128, t) + big
  return e + #cast(u64, k >> 64)
}
fn main() {
  _ = carry(1, 2, 3)
}
''')
    ranged = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    found = sorted(int(line.split(':')[1]) for line in ranged.stderr.splitlines() if 'cast is implicit here' in line)
    assert found == [3], ranged.stderr
    # A cast through a per-target alias is reported only when no target
    # needs it: c.char is u8 on AArch64 Linux, socket.Descriptor is isize on
    # Windows, c.long is i32 or i64 and widens to i64 everywhere.
    (root/'main.dyn').write_text('''use c "heap/c"
use "std/net/socket"
fn narrow(value: i8) i8 { return value }
fn descriptor(value: i32) i32 { return value }
fn wide(value: i64) i64 { return value }
fn main() {
  ch: c.char = 5
  d: socket.Descriptor = 3
  n: c.long = 4
  _ = narrow(#cast(i8, ch))
  _ = descriptor(#cast(i32, d))
  _ = wide(#cast(i64, n))
}
''')
    aliases = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    found = sorted(int(line.split(':')[1]) for line in aliases.stderr.splitlines() if 'warning' in line)
    assert found == [12], aliases.stderr
    # `catch err { }` drops the error without saying so: write `catch {}`.
    # `catch {}`, `catch _ {}` and a block that uses err are fine.
    (root/'main.dyn').write_text('use "std/fs"\nfn main() {\n  fs.remove("a") catch err { }\n'
                                 '  fs.remove("b") catch {}\n  fs.remove("c") catch _ {}\n'
                                 '  fs.remove("d") catch err {\n    _ = err\n  }\n}\n')
    dropped = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    warnings = [line for line in dropped.stderr.splitlines() if 'warning' in line]
    assert len(warnings) == 1 and warnings[0].endswith("main.dyn:3:24: warning: the error 'err' is dropped by an empty "
                                                       "block; write `catch {}` to ignore the failure on purpose, or "
                                                       "handle 'err'"), dropped.stderr
    assert " fix: replace 'err { }' with '{}'" in dropped.stderr, dropped.stderr
    # Redundant cast quick-fix must keep the full receiver expression (e.g. resp.status,
    # not just `status`), and must not emit an unparenthesized binary replacement in an operator.
    (root/'main.dyn').write_text('''struct Resp { status: u16 }
fn take64(x: u64) u64 { return x }
fn main() {
  resp := Resp{ status: 200 }
  a: u32 = 3
  b: u32 = 4
  c: u64 = 5
  _ = take64(#cast(u64, resp.status))
  _ = c * #cast(u64, a + b)
}
''')
    cast_fix = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    assert "fix: replace '#cast(u64, resp.status)' with 'resp.status'" in cast_fix.stderr, cast_fix.stderr
    assert "with 'a + b'" not in cast_fix.stderr, cast_fix.stderr
    # In a module the fix names what the source says, not the mangled names.
    for name in list(root.iterdir()):
        if name.is_file():
            name.unlink()
    (root/'game').mkdir()
    (root/'game'/'game.dyn').write_text('''pub const Columns: usize = 8
pub fn cell(cells: []bool, row, column: usize) bool {
  return cells[#cast(usize, row * Columns + column)]
}
''')
    (root/'main.dyn').write_text('''use "game"
fn main() {
  cells: [16]bool
  _ = game.cell(cells[..], 1, 2)
}
''')
    module_fix = subprocess.run([DYN, 'vet', str(root)], capture_output=True, text=True, timeout=60)
    assert "with 'row * Columns + column'" in module_fix.stderr, module_fix.stderr
    assert 'dyn_m' not in module_fix.stderr, module_fix.stderr
print('PASS vet: unused locals, implicit casts, the unsafe report and errors dropped by an empty catch')
