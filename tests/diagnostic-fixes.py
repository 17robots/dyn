#!/usr/bin/env python3
"""Fixes on diagnostics, and `dyn fix` over the corpus in tests/fix-corpus.

Each corpus case is a module with mistakes an agent or a person moving code
from another language or an older Dyn makes. `dyn fix` must turn every X.dyn
into X.dyn.expected, apply nothing on a second run, and leave exactly the
diagnostics listed in remaining.txt (none means the module checks clean).
Only certain fixes are applied; a suggestion stays for a person to judge."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
CORPUS = ROOT / 'tests/fix-corpus'

def run(*arguments):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=120)

cases = sorted(path for path in CORPUS.iterdir() if path.is_dir())
solved = 0
with tempfile.TemporaryDirectory(prefix='dyn-fix-corpus-') as temporary:
    for case in cases:
        project = Path(temporary) / case.name
        shutil.copytree(case, project)
        fixed = run('fix', str(project))
        for expected in sorted(case.glob('*.dyn.expected')):
            actual = (project / expected.name.removesuffix('.expected')).read_text()
            assert actual == expected.read_text(), (case.name, expected.name, actual)
        remaining = [line for line in (case / 'remaining.txt').read_text().splitlines() if line]
        for line in remaining:
            assert line in fixed.stderr, (case.name, line, fixed.stderr)
        assert (fixed.returncode == 0) == (not remaining), (case.name, fixed.returncode, fixed.stderr)
        again = run('fix', str(project))
        assert '0 fixes applied' in again.stdout, (case.name, again.stdout)
        solved += not remaining
    # JSON carries the fix with its byte offset, and whether dyn fix applies it.
    project = Path(temporary) / 'json'
    project.mkdir()
    (project / 'main.dyn').write_text('use "core/bytes"\nfn main() {\n'
                                      '  _ = bytes.ascii_to_lower(\'A\')\n  _ = bytes.equel("a", "b")\n}\n')
    reports = [json.loads(line) for line in run('check', str(project), '--diagnostics', 'json').stderr.splitlines()]
    renamed, guessed = reports
    source = (project / 'main.dyn').read_text().encode()
    fix = renamed['fix']
    assert fix['certain'] and fix['replacement'] == 'ascii_lower', renamed
    assert source[fix['offset']:fix['offset'] + fix['length']] == b'ascii_to_lower', fix
    assert fix['range']['start'] == {'line': 3, 'column': 13}, fix
    assert not guessed['fix']['certain'] and guessed['fix']['replacement'] == 'equal', guessed
    # Text output shows the fix under the snippet.
    text = run('check', str(project)).stderr
    assert " fix: replace 'ascii_to_lower' with 'ascii_lower'" in text, text
    assert " suggestion: replace 'equel' with 'equal'" in text, text
# A cast suggestion in an imported module names what the source says, not
# the module's mangled name for it.
with tempfile.TemporaryDirectory(prefix='dyn-fix-module-names-') as temporary:
    project = Path(temporary)
    (project / 'game').mkdir()
    (project / 'game/game.dyn').write_text('pub const Count: i32 = 4\n\n'
                                           'fn reserve_bytes(n: usize) []u8 in region { return #alloc([]u8, n) }\n\n'
                                           'pub fn take() []u8 in region {\n'
                                           '  return reserve_bytes(Count)\n}\n')
    (project / 'main.dyn').write_text('use "game"\n\nfn main() {\n'
                                      '  region {\n    _ = game.take()\n  }\n}\n')
    text = run('check', str(project)).stderr
    assert "write #cast(usize, Count)" in text and "replace 'Count' with '#cast(usize, Count)'" in text, text
    assert 'dyn_m' not in text, text
# A cast suggestion on a call or an index covers the whole expression, its
# arguments and closing bracket included, not only the function's name.
with tempfile.TemporaryDirectory(prefix='dyn-fix-call-span-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text('use "core/math"\n\nfn width<T>() i64 { return 1 }\n\nfn main() {\n'
                                      '  total: u64 = 0\n  values: [3]i64\n  total += math.abs(values[0])\n'
                                      '  total += values[1]\n  total += width<u8>()\n}\n')
    text = run('check', str(project)).stderr
    assert "replace 'math.abs(values[0])' with '#cast(u64, math.abs(values[0]))'" in text, text
    assert "replace 'values[1]' with '#cast(u64, values[1])'" in text, text
    assert "replace 'width<u8>()' with '#cast(u64, width<u8>())'" in text, text
# A struct field of the wrong type names both types, and a number field
# suggests the cast like an assignment does.
with tempfile.TemporaryDirectory(prefix='dyn-fix-struct-field-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text('struct Point { x: i32, y: i32 }\nstruct Named { name: []const u8 }\n\n'
                                      'fn main() {\n  column: usize = 1\n  point := Point{ x: column, y: 0 }\n'
                                      '  named := Named{ name: 4 }\n  _ = point\n  _ = named\n}\n')
    text = run('check', str(project)).stderr
    assert "struct field initializer type mismatch (expected i32, found usize): write #cast(i32, column)" in text, text
    assert "replace 'column' with '#cast(i32, column)'" in text, text
    assert "struct field initializer type mismatch (expected []const u8, found i32)" in text, text
# total := 0 is an i32; adding a usize to it suggests declaring total as a
# usize, not narrowing the value into an i32.
with tempfile.TemporaryDirectory(prefix='dyn-fix-literal-local-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text('fn main() {\n  total := 0\n  for i in 0..10 {\n    total += i * i\n  }\n}\n')
    text = run('check', str(project)).stderr
    assert "total := 0 gave total type i32; declare it total: usize = 0" in text, text
    assert "replace ' := ' with ': usize = '" in text, text
    assert "#cast(i32" not in text, text
# An omitted nested struct field with defaults must not make `dyn fix` strip the
# outer struct literal's type name on an inferred `:=` initializer, while an
# explicitly typed local still normalizes to `.{ ... }`.
with tempfile.TemporaryDirectory(prefix='dyn-fix-nested-defaults-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(
        'struct Inner { value: i32 = 7 }\n'
        'struct Outer { count: i32, inner: Inner }\n\n'
        'fn main() {\n'
        '  a := Outer{ count: 1 }\n'
        '  b: Outer = Outer{ count: 2 }\n'
        '  _ = a\n'
        '  _ = b\n'
        '}\n'
    )
    fixed = run('fix', str(project))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    actual = (project / 'main.dyn').read_text()
    assert 'a := Outer{ count: 1 }' in actual, actual
    assert 'b: Outer = .{ count: 2 }' in actual, actual
    again = run('fix', str(project))
    assert again.returncode == 0 and '0 fixes applied' in again.stdout, (again.stdout, again.stderr)
print(f'PASS diagnostic fixes: JSON and text fixes; dyn fix solves {solved} of {len(cases)} corpus modules '
      'and leaves the expected diagnostics in the rest')
