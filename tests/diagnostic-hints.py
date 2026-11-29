#!/usr/bin/env python3
"""Errors that point at the fix: a misspelled or private module member, an
import written as in other languages, and a typed array literal."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
CASES = (
    ('use "heap/strings"\n\nfn main() {\n  _ = strings.formatt\n}\n', "'strings' has no pub member 'formatt'; did you mean 'strings.format'?"),
    ('use "heap/fmt"\n\nfn main() {\n  _ = fmt.Bufer{}\n}\n', "did you mean 'fmt.Buffer'?"),
    ('use "heap/fmt"\n\nfn main() {\n  _ = fmt.zzzzzzzz\n}\n', "'fmt' has no pub member 'zzzzzzzz'\n"),
    ('use "heap/fmt"\n\nfn main() {\n  _ = fmt.f64_decimal_into\n}\n', "'fmt.f64_decimal_into' is not pub"),
    ('import io\n\nfn main() {\n}\n', 'Dyn imports a module with use, as in use "heap/io"'),
    ('fn main() {\n  sizes := [3]usize{ 1, 2, 3 }\n  _ = sizes\n}\n', 'write an array literal as [a, b, c] and give the type to the name'),
    ('use "std/fs"\nuse "heap/mem"\n\nfn main() {\n  a := mem.arena_alloc(0)\n'
     '  _ = fs.list_entries(a, ".")\n}\n', "'fs' has no pub member 'list_entries'; related: fs.list"),
    ('use "std/fs"\n\nfn main() {\n  fs.create_dir_all("x") catch {}\n}\n',
     "'fs' has no pub member 'create_dir_all': Dyn calls it fs.make_directory(path)"),
    ('use "heap/strings"\n\nfn main() {\n  _ = strings.equal("a", "b")\n}\n',
     "'strings.equal' moved to core/bytes: write bytes.equal\n"
     " 4 |   _ = strings.equal(\"a\", \"b\")\n   |       ^~~~~~~~~~~~~\n"
     " fix: replace 'strings.equal' with 'bytes.equal', and insert 'use \"core/bytes\"' at 2:1"),
    # Neighboring arguments that each fit the other's place are reported as
    # swapped, with the swap as a suggestion; a plain mismatch is not.
    ('use "heap/mem"\n\nstruct Status { failed: bool }\nfn load(arena: *mem.Arena, status: *Status, text: []const u8) {\n  _ = arena\n  _ = status\n  _ = text\n}\n\n'
     'fn main() {\n  a := mem.arena_alloc(0)\n  status: Status\n  load(&status, a, "x")\n}\n',
     "function arguments 1 and 2 look swapped (expected *Arena, *Status; found *Status, *Arena)\n"
     " 13 |   load(&status, a, \"x\")\n    |" + " " * 8 + "^~~~~~~~~~\n"
     " suggestion: replace '&status, a' with 'a, &status'"),
    ('fn pair(n: i32, name: []const u8) {\n  _ = n\n  _ = name\n}\n\nfn main() {\n  name: []const u8 = "x"\n  pair(name, name)\n}\n',
     "function argument type mismatch (expected i32, found []const u8)"),
    # A struct where exactly one of its fields fits names that field, with a
    # fix that adds it; a struct with two fitting fields gets the plain error.
    ('use "std/fs"\n\nfn main() {\n  entry: fs.DirectoryEntry\n'
     '  fs.remove(entry) catch {}\n}\n',
     "function argument type mismatch (expected []const u8, found DirectoryEntry): did you mean entry.name?\n"
     " 5 |   fs.remove(entry) catch {}\n   |             ^~~~~\n fix: insert '.name' at 5:18"),
    ('struct Pair { a: []const u8, b: []const u8 }\nfn take(text: []const u8) {\n  _ = text\n}\n\nfn main() {\n'
     '  pair: Pair\n  take(pair)\n}\n',
     "function argument type mismatch (expected []const u8, found Pair)\n"),
)
with tempfile.TemporaryDirectory(prefix='dyn-diagnostic-hints-') as temporary:
    for index, (source, message) in enumerate(CASES):
        project = Path(temporary) / f'case{index}'
        project.mkdir()
        (project / 'main.dyn').write_text(source)
        checked = subprocess.run([DYN, 'check', str(project)], capture_output=True, text=True, timeout=60)
        assert checked.returncode != 0 and message in checked.stderr, (source, checked.stderr)
    # With the wrong argument count the count error stands alone: arguments
    # do not line up with parameters, so no mismatch, hint or fix follows.
    project = Path(temporary) / 'count'
    project.mkdir()
    (project / 'main.dyn').write_text('struct Response { status: u16 }\nfn text(response: *Response, code: u16, body: []const u8) {\n'
                                      '  _ = response\n  _ = code\n  _ = body\n}\n\nfn main() {\n  status: i32 = 0\n'
                                      '  response: Response\n  text(status, &response, 200, "x")\n}\n')
    checked = subprocess.run([DYN, 'check', str(project)], capture_output=True, text=True, timeout=60)
    assert 'text takes 3 arguments (response: *Response, code: u16, body: []const u8), got 4' in checked.stderr, checked.stderr
    assert 'mismatch' not in checked.stderr and 'did you mean' not in checked.stderr and 'fix:' not in checked.stderr, checked.stderr
    # A variable named import is still a variable.
    project = Path(temporary) / 'variable'
    project.mkdir()
    (project / 'main.dyn').write_text('import: i32 = 5\n\nfn main() {\n  _ = import\n}\n')
    checked = subprocess.run([DYN, 'check', str(project)], capture_output=True, text=True, timeout=60)
    assert checked.returncode == 0, checked.stderr
print('PASS diagnostic hints: member suggestions, related members, moved functions, private members, use instead of import, array literals, swapped arguments, a struct for its field, a wrong argument count alone')
