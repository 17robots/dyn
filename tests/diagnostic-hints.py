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
    ('use "core/strings"\n\nfn main() {\n  _ = strings.formatt\n}\n', "'strings' has no pub member 'formatt'; did you mean 'strings.format'?"),
    ('use "core/fmt"\n\nfn main() {\n  _ = fmt.Bufer{}\n}\n', "did you mean 'fmt.Buffer'?"),
    ('use "core/fmt"\n\nfn main() {\n  _ = fmt.zzzzzzzz\n}\n', "'fmt' has no pub member 'zzzzzzzz'\n"),
    ('use "core/fmt"\n\nfn main() {\n  _ = fmt.put_f64\n}\n', "'fmt.put_f64' is not pub"),
    ('import io\n\nfn main() {\n}\n', 'Dyn imports a module with use, as in use "std/console"'),
    ('fn main() {\n  sizes := [3]usize{ 1, 2, 3 }\n  _ = sizes\n}\n', 'write an array literal as [a, b, c] and give the type to the name'),
    ('use "std/fs"\n\nfn main() {\n  region {\n'
     '    _ = fs.list_entries(".")\n  }\n}\n', "'fs' has no pub member 'list_entries'; related: fs.list"),
    ('use "std/fs"\n\nfn main() {\n  fs.create_dir_all("x") catch {}\n}\n',
     "'fs' has no pub member 'create_dir_all': Dyn calls it fs.make_directory_all(path)"),
    ('use "core/strings"\n\nfn main() {\n  _ = strings.equal("a", "b")\n}\n',
     "'strings.equal' moved to core/bytes: write bytes.equal\n"
     " 4 |   _ = strings.equal(\"a\", \"b\")\n   |       ^~~~~~~~~~~~~\n"
     " fix: replace 'strings.equal' with 'bytes.equal', and insert 'use \"core/bytes\"' at 2:1"),
    # Neighboring arguments that each fit the other's place are reported as
    # swapped, with the swap as a suggestion; a plain mismatch is not.
    ('struct Context { id: i32 }\nstruct Status { failed: bool }\nfn load(ctx: *Context, status: *Status, text: []const u8) {\n  _ = ctx\n  _ = status\n  _ = text\n}\n\n'
     'fn main() {\n  ctx: Context\n  status: Status\n  load(&status, &ctx, "x")\n}\n',
     "function arguments 1 and 2 look swapped (expected *Context, *Status; found *Status, *Context)\n"
     " 12 |   load(&status, &ctx, \"x\")\n    |" + " " * 8 + "^~~~~~~~~~~~~\n"
     " suggestion: replace '&status, &ctx' with '&ctx, &status'"),
    ('fn pair(n: i32, name: []const u8) {\n  _ = n\n  _ = name\n}\n\nfn main() {\n  name: []const u8 = "x"\n  pair(name, name)\n}\n',
     "function argument type mismatch (expected i32, found []const u8)"),
    # A struct where exactly one of its fields fits names that field, with a
    # fix that adds it; a struct with two fitting fields gets the plain error.
    ('use "std/fs"\n\nfn main() {\n  entry: fs.DirectoryEntry\n'
     '  fs.remove(entry) catch {}\n}\n',
     "function argument type mismatch (expected str, found DirectoryEntry): did you mean entry.name?\n"
     " 5 |   fs.remove(entry) catch {}\n   |             ^~~~~\n fix: insert '.name' at 5:18"),
    ('struct Pair { a: []const u8, b: []const u8 }\nfn take(text: []const u8) {\n  _ = text\n}\n\nfn main() {\n'
     '  pair: Pair\n  take(pair)\n}\n',
     "function argument type mismatch (expected []const u8, found Pair)\n"),
    # Other languages' syntax gets Dyn's spelling, with a fix where the
    # rewrite is mechanical.
    ('fn main() {\n  big: i64 = 300\n  small := big as u8\n  _ = small\n}\n',
     "Dyn has no 'as' casts: write #cast(u8, big)\n 3 |   small := big as u8\n   |                ^~\n"
     " fix: replace 'big as u8' with '#cast(u8, big)'"),
    ('fn f(x: i64) u8 {\n  return x + 1 as u8\n}\n\nfn main() {}\n', "Dyn has no 'as' casts: write #cast(u8, 1)\n"
     " 2 |   return x + 1 as u8\n   |                ^~\n"),
    ('fn main() {\n  x := 3\n  if x > 5 {\n    x = 1\n  } elif x > 2 {\n    x = 2\n  }\n}\n',
     "Dyn writes 'else if', not 'elif'\n 5 |   } elif x > 2 {\n   |     ^~~~\n fix: replace 'elif' with 'else if'"),
    ('fn main() {\n  for i := 0; i < 3; i++ {\n    _ = i\n  }\n}\n',
     "Dyn has no C-style for loop: write 'for i in 0..3 {'\n 2 |   for i := 0; i < 3; i++ {\n   |         ^~\n"
     " fix: replace 'for i := 0; i < 3; i++ {' with 'for i in 0..3 {'\n"),
    ('fn main() {\n  for i := 0; i < 9; i += 2 {\n    _ = i\n  }\n}\n',
     "Dyn has no C-style for loop: write 'for i in first..last {', or a condition loop 'for i < last {'\n"
     " 2 |   for i := 0; i < 9; i += 2 {\n   |         ^~\n"),
    ('fn main() {\n  bias := 1\n  add := fn(x: i32) i32 { return x + bias }\n  _ = add\n}\n',
     "function literal cannot capture enclosing local 'bias'"),
    ('fn main() {\n  add := |x| x + 1\n  _ = add\n}\n', "Dyn has no closures: use a non-capturing fn(params) R { ... } literal"),
    ('struct HitCounter {\n  value: i32,\n  fn bump(self) {\n    self.value += 1\n  }\n}\n\nfn main() {}\n',
     "structs hold only fields: declare 'fn bump(hit_counter: *HitCounter)' at module level"),
    ('func main() {\n}\n', "write 'fn', not 'func'\n 1 | func main() {\n   |      ^~~~\n fix: replace 'func' with 'fn'"),
    ('def main() {\n}\n', "write 'fn', not 'def'"),
    ('fn main() {\n  const limit = 10\n  _ = limit\n}\n',
     "a constant takes ':=': write 'const limit := 10'\n 2 |   const limit = 10\n   |               ^\n"
     " fix: replace '=' with ':='"),
    # Dyn has no methods: a call on a struct value names the module function
    # that takes it, by pointer or by value as its first parameter says.
    ('struct Counter { value: i32 }\nfn bump(counter: *Counter) {\n  counter.value += 1\n}\n\nfn main() {\n'
     '  c := Counter{value: 0}\n  c.bump()\n}\n',
     "Dyn has no methods: call bump(&c)\n 8 |   c.bump()\n   |     ^~~~\n fix: replace 'c.bump(' with 'bump(&c'"),
    ('struct Circle { r: f64 }\nfn area(circle: Circle, scale: f64) f64 {\n  return circle.r * scale\n}\n\n'
     'fn main() {\n  c := Circle{r: 1.0}\n  _ = c.area(2.0)\n}\n',
     "Dyn has no methods: call area(c, ...)\n 8 |   _ = c.area(2.0)\n   |         ^~~~\n"
     " fix: replace 'c.area(' with 'area(c, '"),
    ('fn main() {\n  name := "dyn"\n  _ = name.len()\n}\n',
     "'len' is a field, not a method: write name.len\n 3 |   _ = name.len()\n   |            ^~~\n fix: delete '()'"),
    # Another language's type is a guess; True, None and a primitive in the
    # wrong case have one Dyn spelling.
    ('fn main() {\n  x: int = 3\n  _ = x\n}\n', " suggestion: replace 'int' with 'i32'"),
    ('fn main() {\n  x: U8 = 3\n  _ = x\n}\n', " fix: replace 'U8' with 'u8'"),
    ('fn main() {\n  done := True\n  _ = done\n}\n', " fix: replace 'True' with 'true'"),
    ('fn main() {\n  p: rawptr = NULL\n  _ = p\n}\n', " fix: replace 'NULL' with 'nil'"),
    ('fn main() {\n  a := true\n  b := false\n  if a and not b {\n  }\n}\n',
     "Dyn has no 'and', 'or' or 'not': write &&, || and !\n 4 |   if a and not b {\n   |        ^~~\n"
     " fix: replace 'and not ' with '&& !'"),
    # Newcomer container method-to-builtin hints on [..]T and map[K]V.
    ('fn main() {\n  region {\n    items: [..]i32\n    items.push(1)\n  }\n}\n',
     "dynamic array '[..]T' has no method 'push'; help: use '#push(&items, value)'\n"
     " 4 |     items.push(1)\n   |           ^~~~\n"
     " fix: replace 'items.push(' with '#push(&items, '"),
    ('fn main() {\n  region {\n    items: [..]i32\n    items.append(1)\n  }\n}\n',
     "dynamic array '[..]T' has no method 'append'; help: use '#push(&items, value)'\n"
     " 4 |     items.append(1)\n   |           ^~~~~~\n"
     " fix: replace 'items.append(' with '#push(&items, '"),
    ('fn main() {\n  region {\n    items: [..]i32\n    _ = items.pop()\n  }\n}\n',
     "dynamic array '[..]T' has no method 'pop'; help: use '#pop(&items)'\n"
     " 4 |     _ = items.pop()\n   |               ^~~\n"
     " fix: replace 'items.pop(' with '#pop(&items'"),
    ('fn main() {\n  region {\n    items: [..]i32\n    items.clear()\n  }\n}\n',
     "dynamic array '[..]T' has no method 'clear'; help: use '#clear(&items)'\n"
     " 4 |     items.clear()\n   |           ^~~~~\n"
     " fix: replace 'items.clear(' with '#clear(&items'"),
    ('fn main() {\n  region {\n    items: [..]i32\n    items.reserve(8)\n  }\n}\n',
     "dynamic array '[..]T' has no method 'reserve'; help: use '#reserve(&items, cap)'\n"
     " 4 |     items.reserve(8)\n   |           ^~~~~~~\n"
     " fix: replace 'items.reserve(' with '#reserve(&items, '"),
    ('fn main() {\n  region {\n    m: map[str]i32\n    _ = m.get("a")\n  }\n}\n',
     "map 'map[K]V' has no method 'get'; help: index with 'm[key]' (or 'm[key] catch default')"),
    ('fn main() {\n  region {\n    m: map[str]i32\n    m.insert("a", 1)\n  }\n}\n',
     "map 'map[K]V' has no method 'insert'; help: assign with 'm[key] = value' (or '#upsert(&m, key, default)')"),
    ('fn main() {\n  region {\n    m: map[str]i32\n    _ = m.remove("a")\n  }\n}\n',
     "map 'map[K]V' has no method 'remove'; help: use '#delete(&m, key)'\n"
     " 4 |     _ = m.remove(\"a\")\n   |           ^~~~~~\n"
     " fix: replace 'm.remove(' with '#delete(&m, '"),
    ('fn main() {\n  region {\n    m: map[str]i32\n    _ = m.contains("a")\n  }\n}\n',
     "map 'map[K]V' has no method 'contains'; help: check membership with 'key in m'"),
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
    # A missing main names the module or file, with no source line: nothing
    # of the compiler's own prelude shows.
    project = Path(temporary) / 'library'
    project.mkdir()
    (project / 'lib.dyn').write_text('pub fn helper() i32 {\n  return 1\n}\n')
    built = subprocess.run([DYN, 'build', str(project), '--no-cache', '--output', str(project / 'out')],
                           capture_output=True, text=True, timeout=60)
    assert built.returncode == 1 and built.stderr == (f"error: no 'fn main()' found in module {project}; an executable "
                                                      "needs one (dyn check accepts a library)\n"), built.stderr
    single = project / 'single.dyn'
    single.write_text('fn helper() {}\n')
    built = subprocess.run([DYN, 'build', str(single), '--no-cache', '--output', str(project / 'out')],
                           capture_output=True, text=True, timeout=60)
    assert built.returncode == 1 and built.stderr == (f"error: no 'fn main()' found in {single}; an executable "
                                                      "needs one (dyn check accepts a library)\n"), built.stderr
    # A misspelled command names the closest one.
    typo = subprocess.run([DYN, 'chek', str(project)], capture_output=True, text=True, timeout=60)
    assert typo.returncode == 2 and typo.stderr == "error: unknown command 'chek'; did you mean 'check'?\n", typo.stderr
    # An unclosed block is reported at its '{', with where the parser noticed.
    project = Path(temporary) / 'unclosed'
    project.mkdir()
    (project / 'main.dyn').write_text('fn helper(x: i32) i32 {\n  if x > 0 {\n    return 1\n  return 0\n}\n\n'
                                      'fn main() {\n  _ = helper(2)\n}\n')
    checked = subprocess.run([DYN, 'check', str(project)], capture_output=True, text=True, timeout=60)
    assert checked.stderr.count('error:') == 1, checked.stderr
    assert "main.dyn:2:12: error: unclosed '{': no '}' closes this block\n 2 |   if x > 0 {\n" in checked.stderr, checked.stderr
    assert "main.dyn:7:1: note: this declaration is still inside that block" in checked.stderr, checked.stderr
    # ANSI colors: off on non-TTY by default, on with CLICOLOR_FORCE=1, never in JSON diagnostics.
    cproj = Path(temporary) / 'color'
    cproj.mkdir()
    (cproj / 'main.dyn').write_text('fn main() {\n  region {\n    items: [..]i32\n    items.push(1)\n  }\n}\n')
    env_plain = dict(os.environ)
    env_plain.pop('CLICOLOR_FORCE', None)
    env_plain.pop('NO_COLOR', None)
    plain = subprocess.run([DYN, 'check', str(cproj)], capture_output=True, text=True, env=env_plain, timeout=60)
    assert plain.returncode != 0 and '\x1b[' not in plain.stderr, repr(plain.stderr)
    env_force = dict(env_plain, CLICOLOR_FORCE='1')
    forced = subprocess.run([DYN, 'check', str(cproj)], capture_output=True, text=True, env=env_force, timeout=60)
    assert forced.returncode != 0
    assert '\x1b[1;31merror:\x1b[0m' in forced.stderr, repr(forced.stderr)
    assert '\x1b[1;36mhelp:\x1b[0m' in forced.stderr, repr(forced.stderr)
    assert '\x1b[1;34m4 |\x1b[0m' in forced.stderr, repr(forced.stderr)
    assert '\x1b[1;32mfix:\x1b[0m' in forced.stderr, repr(forced.stderr)
    forced_json = subprocess.run([DYN, 'check', '--diagnostics', 'json', str(cproj)],
                                 capture_output=True, text=True, env=env_force, timeout=60)
    assert forced_json.returncode != 0 and '\x1b[' not in forced_json.stderr, repr(forced_json.stderr)
    # Top-level --help organizes commands and flags into scannable sections.
    helped = subprocess.run([DYN, '--help'], capture_output=True, text=True, timeout=30)
    assert helped.returncode == 0
    for section in ('Core Commands:', 'Testing & Quality:', 'Docs & Tooling:',
                    'Common Build & Global Flags:', 'Advanced & Target Flags:'):
        assert section in helped.stdout, helped.stdout
print('PASS diagnostic hints: member suggestions, related members, moved functions, private members, use instead of import, array literals, swapped arguments, a struct for its field, a wrong argument count alone, other languages\' syntax, container method-to-builtin hints, ANSI color gating, organized --help, unclosed blocks, a missing main, a misspelled command')
