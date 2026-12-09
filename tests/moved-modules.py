#!/usr/bin/env python3
"""Moved and removed std modules, and members that moved to another module:
the error names the replacement, `dyn fix` applies what is mechanical, and
the language server offers the same fix as one quick fix.

The shipped tables (src/removed_modules.inc, moved_apis in
src/removed_api.inc) hold only moves that already happened. DYN_TEST_MOVES
adds rows for this test alone, one per line, fields split by '|':

  module|OLD|NEW|HINT                                  NEW empty: removed
  member|MODULE|MEMBER|TO_MODULE|TO_MEMBER|SAME|HINT   SAME 1: dyn fix applies it

The old paths here do not exist, and the new ones are real std modules, so
the fixed programs check clean. Real rows cover the rest: std/errors (a
removed module), strings.equal (moved to core/bytes, same arguments),
mem.append (moved to heap/container/array, arguments differ), the preview 48
core rows (std/cache moved to std/sync/cache, std/os removed while
std/os/linux stays, the members of the removed std/collections, mem.equal
moved to core/slice and testing.expect_equal_u64 renamed) and text rows
(std/unicode/text moved to heap/unicode, the heap/strings scanner and
forwards, and bytes.cursor removed)."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
MOVES = '\n'.join([
    'module|std/old/cache|std/sync/cache|',
    'module|std/textual|core/unicode/utf8|its members keep their names',
    'module|std/oldbytes||use core/bytes or heap/bytes/builder',
    'member|std/oldbytes|same|core/bytes|equal|1|',
    'member|std/oldbytes|grow|heap/bytes/builder|append_grow|0|it takes the arena first',
])
ENV = dict(os.environ, DYN_SDK=str(ROOT), DYN_TEST_MOVES=MOVES)


def run(*arguments, env=ENV):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=120, env=env)


def project(root, name, text):
    directory = Path(root) / name
    directory.mkdir()
    (directory / 'main.dyn').write_text(text)
    return directory


with tempfile.TemporaryDirectory(prefix='dyn-moved-modules-') as temporary:
    # A moved path names the new one. Without the test rows the same use is
    # the plain "not found" error, so nothing ships for these paths.
    moved = project(temporary, 'moved', 'use "std/old/cache"\n\nfn main() {\n  _ = cache.Cache\n}\n')
    checked = run('check', str(moved))
    assert checked.returncode == 1, checked.stderr
    assert "error: module 'std/old/cache' moved to 'std/sync/cache'\n" in checked.stderr, checked.stderr
    assert " fix: replace 'std/old/cache' with 'std/sync/cache'" in checked.stderr, checked.stderr
    plain = run('check', str(moved), env=dict(ENV, DYN_TEST_MOVES=''))
    assert "module 'std/old/cache' not found in the selected Dyn SDK" in plain.stderr, plain.stderr
    # dyn docs on an old path says where the module went.
    docs = run('docs', 'std/old/cache')
    assert docs.returncode == 2 and docs.stderr == "error: module 'std/old/cache' moved to 'std/sync/cache'\n", docs.stderr
    docs = run('docs', 'std/errors')
    assert docs.stderr.startswith("error: module 'std/errors' was removed: its contents live in core/io"), docs.stderr

    # dyn fix rewrites the path. When the last segment changes, the old name
    # stays as an alias so the file's references still mean the module; an
    # alias already written is kept.
    source = ('use "std/textual"\nuse t "std/textual"\nuse "std/old/cache"\n\n'
              'fn main() {\n  _ = textual.valid("x")\n  _ = t.codepoint_count("x")\n}\n')
    renamed = project(temporary, 'renamed', source)
    checked = run('check', str(renamed))
    assert ("module 'std/textual' moved to 'core/unicode/utf8'; write use textual \"core/unicode/utf8\" "
            "to keep the name 'textual'; its members keep their names") in checked.stderr, checked.stderr
    assert " fix: replace '\"std/textual\"' with 'textual \"core/unicode/utf8\"'" in checked.stderr, checked.stderr
    assert "module 'std/textual' moved to 'core/unicode/utf8'; its members keep their names" in checked.stderr
    # Every moved use in the file is reported at once.
    assert checked.stderr.count(': error: module ') == 3, checked.stderr
    fixed = run('fix', str(renamed))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (renamed / 'main.dyn').read_text() == source.replace(
        'use "std/textual"', 'use textual "core/unicode/utf8"').replace(
        'use t "std/textual"', 'use t "core/unicode/utf8"').replace('std/old/cache', 'std/sync/cache'), \
        (renamed / 'main.dyn').read_text()
    assert '0 fixes applied' in run('fix', str(renamed)).stdout

    # A removed module that is still used names its replacement and is left
    # alone; its members without a row add nothing.
    source = 'use "std/errors"\n\nfn main() {\n  _ = errors.Kind.InvalidInput\n}\n'
    removed = project(temporary, 'removed', source)
    fixed = run('fix', str(removed))
    assert fixed.returncode == 1 and '0 fixes applied' in fixed.stdout, (fixed.stdout, fixed.stderr)
    assert ("error: module 'std/errors' was removed: its contents live in core/io (io.IoErr) and core/parse "
            "(parse.ParseErr)\n") in fixed.stderr, fixed.stderr
    assert ' fix:' not in fixed.stderr and fixed.stderr.count('error:') == 1, fixed.stderr
    assert (removed / 'main.dyn').read_text() == source
    # Once nothing names it, the fix deletes the use.
    unused = project(temporary, 'unused', 'use "std/console"\nuse "std/errors"\n\nfn main() {\n  console.print("x")\n}\n')
    assert " fix: delete 'use \"std/errors\"'" in run('check', str(unused)).stderr
    fixed = run('fix', str(unused))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (unused / 'main.dyn').read_text() == 'use "std/console"\n\nfn main() {\n  console.print("x")\n}\n'

    # A member that moved to another module with the same arguments: the
    # reference is rewritten and the use added, in one fix.
    source = ('use "std/console"\nuse "heap/strings"\n\nfn main() {\n'
              '  if strings.equal("a", "b") || strings.starts_with("ab", "a") {\n    console.print("x")\n  }\n'
              '  _ = strings.List{}\n}\n')
    member = project(temporary, 'member', source)
    report = [json.loads(line) for line in run('check', str(member), '--diagnostics', 'json').stderr.splitlines()]
    assert [r['message'] for r in report] == ["'strings.equal' moved to core/bytes: write bytes.equal",
                                              "'strings.starts_with' moved to core/bytes: write bytes.starts_with"], report
    fix = report[0]['fix']
    assert fix['certain'] and fix['replacement'] == 'bytes.equal', fix
    assert source.encode()[fix['offset']:fix['offset'] + fix['length']] == b'strings.equal', fix
    assert fix['also'] == {'replacement': 'use "core/bytes"\n', 'offset': 37, 'length': 0,
                           'range': {'start': {'line': 3, 'column': 1}, 'end': {'line': 3, 'column': 1}}}, fix
    fixed = run('fix', str(member))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (member / 'main.dyn').read_text() == source.replace('use "heap/strings"\n', 'use "heap/strings"\nuse "core/bytes"\n') \
        .replace('strings.equal', 'bytes.equal').replace('strings.starts_with', 'bytes.starts_with')
    # A file that already imports the new module, under any name, gets no
    # second use.
    source = 'use b "core/bytes"\nuse "heap/strings"\n\nfn main() {\n  _ = strings.contains("ab", "b")\n}\n'
    imported = project(temporary, 'imported', source)
    assert run('fix', str(imported)).returncode == 0
    assert (imported / 'main.dyn').read_text() == source.replace('strings.contains', 'b.contains')
    # When the new module's name means something else here, it is a hint.
    source = 'use "heap/strings"\n\nfn main() {\n  bytes := 1\n  _ = bytes\n  _ = strings.equal("a", "b")\n}\n'
    taken = project(temporary, 'taken', source)
    fixed = run('fix', str(taken))
    assert ("'strings.equal' moved to core/bytes: write bytes.equal, importing core/bytes under a name that is "
            "free here") in fixed.stderr, fixed.stderr
    assert (taken / 'main.dyn').read_text() == source

    # A move whose arguments differ only names the new module and member.
    source = 'use "heap/mem"\n\nfn main() {\n  items: []i32\n  mem.append(&items, 1)\n}\n'
    hinted = project(temporary, 'hinted', source)
    fixed = run('fix', str(hinted))
    assert ("'mem.append' moved to heap/container/array as array.push: items := array.make_in<T>(arena), then "
            "array.push(&items, value)\n") in fixed.stderr, fixed.stderr
    assert ' fix:' not in fixed.stderr and (hinted / 'main.dyn').read_text() == source

    # The members of a removed module move one by one; dyn fix applies the
    # same-argument ones, then drops the use once nothing names the module,
    # and leaves the hint for the rest.
    source = ('use "std/console"\nuse "std/oldbytes"\n\nfn main() {\n  if oldbytes.same("a", "b") {\n    console.print("x")\n  }\n'
              '  oldbytes.grow(1)\n}\n')
    split = project(temporary, 'split', source)
    fixed = run('fix', str(split))
    assert fixed.returncode == 1, (fixed.stdout, fixed.stderr)
    assert (split / 'main.dyn').read_text() == source.replace('use "std/oldbytes"\n', 'use "std/oldbytes"\nuse "core/bytes"\n') \
        .replace('oldbytes.same', 'bytes.equal')
    assert ("'oldbytes.grow' moved to heap/bytes/builder as builder.append_grow: it takes the arena first"
            in fixed.stderr), fixed.stderr
    (split / 'main.dyn').write_text((split / 'main.dyn').read_text().replace('  oldbytes.grow(1)\n', ''))
    fixed = run('fix', str(split))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (split / 'main.dyn').read_text() == ('use "std/console"\nuse "core/bytes"\n\nfn main() {\n'
                                                '  if bytes.equal("a", "b") {\n    console.print("x")\n  }\n}\n')

    # Preview 48 core rows, end to end. std/os still holds std/os/linux, so
    # the removed row applies to a directory without sources of its own.
    source = ('use col "std/collections"\nuse "std/cache"\nuse "heap/mem"\nuse "std/testing"\n\nfn main() {\n'
              '  arena := mem.arena_alloc(0)\n  items: col.Array<i32>\n  items.arena = arena\n  col.push(&items, 4)\n'
              '  testing.expect_equal_u64(1, 1, "one")\n  testing.expect(mem.equal(items.items, items.items), "same")\n'
              '  shared: cache.Shared\n  cache.changed(&shared)\n}\n')
    core = project(temporary, 'core', source)
    checked = run('check', str(core), env=dict(os.environ, DYN_SDK=str(ROOT)))
    assert "module 'std/cache' moved to 'std/sync/cache'" in checked.stderr, checked.stderr
    assert "'col.Array' moved to heap/container/array: write array.Array" in checked.stderr, checked.stderr
    assert "'mem.equal' moved to core/slice: write slice.equal" in checked.stderr, checked.stderr
    assert ("'testing.expect_equal_u64' was removed: use testing.expect_equal(left, right, message)"
            in checked.stderr), checked.stderr
    fixed = run('fix', str(core), env=dict(os.environ, DYN_SDK=str(ROOT)))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (core / 'main.dyn').read_text() == ('use "std/sync/cache"\nuse "heap/mem"\nuse "std/testing"\n'
                                               'use "heap/container/array"\nuse "core/slice"\n\nfn main() {\n'
                                               '  arena := mem.arena_alloc(0)\n  items: array.Array<i32>\n'
                                               '  items.arena = arena\n  array.push(&items, 4)\n'
                                               '  testing.expect_equal(1, 1, "one")\n'
                                               '  testing.expect(slice.equal(items.items, items.items), "same")\n'
                                               '  shared: cache.Shared\n  cache.changed(&shared)\n}\n'), \
        (core / 'main.dyn').read_text()
    gone = project(temporary, 'gone', 'use "std/os"\n\nfn main() {}\n')
    checked = run('check', str(gone), env=dict(os.environ, DYN_SDK=str(ROOT)))
    assert "error: module 'std/os' was removed: its constants were Linux-only" in checked.stderr, checked.stderr
    linux = project(temporary, 'linux', 'use "std/os/linux"\n\nfn main() {\n  _ = linux.process_id()\n}\n')
    checked = run('check', str(linux), '--target', 'x86_64-linux', env=dict(os.environ, DYN_SDK=str(ROOT)))
    assert checked.returncode == 0, checked.stderr

    # Real rows from the 0.1.0-preview.48 text cleanup: std/unicode/text is
    # heap/unicode, and heap/strings' scanner and forwards live in
    # core/text/scanner, core/parse and core/bytes. One fix applies them all.
    source = ('use "std/console"\nuse "heap/strings"\nuse "std/unicode/text"\n\nfn main() {\n'
              '  lines := strings.scanner("a\\nb")\n  first := strings.scan_line(&lines)\n'
              '  n := strings.parse<i32>(strings.trim(" 7 "))\n'
              '  console.println("{} {} {}", first, n, text.UnicodeVersion)\n}\n')
    text_rows = project(temporary, 'text_rows', source)
    checked = run('check', str(text_rows), env=dict(ENV, DYN_TEST_MOVES=''))
    assert ("error: module 'std/unicode/text' moved to 'heap/unicode'; write use text \"heap/unicode\" to keep "
            "the name 'text'") in checked.stderr, checked.stderr
    assert "'strings.scan_line' moved to core/text/scanner: write scanner.next_line" in checked.stderr, checked.stderr
    fixed = run('fix', str(text_rows), env=dict(ENV, DYN_TEST_MOVES=''))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (text_rows / 'main.dyn').read_text() == (
        'use "std/console"\nuse "heap/strings"\nuse text "heap/unicode"\nuse "core/text/scanner"\nuse "core/parse"\n'
        'use "core/bytes"\n\nfn main() {\n'
        '  lines := scanner.scanner("a\\nb")\n  first := scanner.next_line(&lines)\n'
        '  n := (parse.value<i32>(bytes.trim(" 7 ")) catch 0)\n'
        '  console.println("{} {} {}", first, n, text.UnicodeVersion)\n}\n'), (text_rows / 'main.dyn').read_text()
    # A removed member names what to write instead and is left alone.
    removed_member = project(temporary, 'removed_member', 'use "core/bytes"\n\nfn main() {\n  _ = bytes.cursor("x")\n}\n')
    checked = run('check', str(removed_member), env=dict(ENV, DYN_TEST_MOVES=''))
    assert "'bytes.cursor' was removed: slice the bytes with an offset" in checked.stderr, checked.stderr

    # A `use` binds its name in every file of the module, and no local or
    # parameter anywhere in it may take a module's name: a local `slice` in
    # another file keeps mem.copy a hint, where a fix adding `use
    # "core/slice"` would break the module.
    real = dict(ENV, DYN_TEST_MOVES='')
    source = 'use "heap/mem"\n\nfn main() {\n  a: [4]u8\n  b: [4]u8\n  _ = mem.copy(a[..], b[..])\n  _ = pick(a[..])\n}\n'
    for other in ('fn pick(items: []u8) u8 {\n  slice := items[0..1]\n  return slice[0]\n}\n',
                  'fn pick(slice: []u8) u8 {\n  return slice[0]\n}\n'):
        shared = Path(temporary) / 'shared'
        shutil.rmtree(shared, ignore_errors=True)
        project(temporary, 'shared', source)
        (shared / 'pick.dyn').write_text(other)
        fixed = run('fix', str(shared), env=real)
        assert ("'mem.copy' moved to core/slice: write slice.copy, importing core/slice under a name that is free "
                "here") in fixed.stderr, fixed.stderr
        assert '0 fixes applied' in fixed.stdout, (fixed.stdout, fixed.stderr)
        assert (shared / 'main.dyn').read_text() == source and (shared / 'pick.dyn').read_text() == other
    # Without the other file's local the same module is fixed.
    (shared / 'pick.dyn').write_text('fn pick(items: []u8) u8 {\n  return items[0]\n}\n')
    fixed = run('fix', str(shared), env=real)
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (shared / 'main.dyn').read_text() == source.replace('use "heap/mem"\n', 'use "heap/mem"\nuse "core/slice"\n') \
        .replace('mem.copy', 'slice.copy')

    # heap/io split into std/console (printing, stdin/stdout/stderr) and
    # core/io (streams, IoErr). Its console members are rewritten first; the
    # rest keep the name io, so then core/io is imported in place of heap/io,
    # in each file that imported it.
    split_io = project(temporary, 'split_io', 'use "heap/io"\n\nfn main() {\n  io.println("x {}", 1)\n  show()\n}\n')
    (split_io / 'show.dyn').write_text('use "heap/io"\n\nfn show() {\n  w: io.Writer = io.stdout()\n'
                                       '  io.write(w, "y") catch {}\n  _ = io.IoErr.NotFound\n  io.eprintln("z")\n}\n')
    checked = run('check', str(split_io), env=real)
    assert " fix: replace 'io.println' with 'console.println', and insert 'use \"std/console\"'" in checked.stderr
    fixed = run('fix', str(split_io), env=real)
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (split_io / 'main.dyn').read_text() == ('use "core/io"\nuse "std/console"\n\nfn main() {\n'
                                                   '  console.println("x {}", 1)\n  show()\n}\n'), \
        (split_io / 'main.dyn').read_text()
    assert (split_io / 'show.dyn').read_text() == ('use "core/io"\nuse "std/console"\n\nfn show() {\n'
                                                   '  w: io.Writer = console.stdout()\n  io.write(w, "y") catch {}\n'
                                                   '  _ = io.IoErr.NotFound\n  console.eprintln("z")\n}\n'), \
        (split_io / 'show.dyn').read_text()
    # Only console members: the use goes once they are rewritten.
    console_only = project(temporary, 'console_only', 'use "heap/io"\n\nfn main() {\n  io.println("x")\n}\n')
    assert run('fix', str(console_only), env=real).returncode == 0
    assert (console_only / 'main.dyn').read_text() == 'use "std/console"\n\nfn main() {\n  console.println("x")\n}\n'
    # A local `console` anywhere in the module keeps io.println a hint, and
    # heap/io stays until it is moved by hand.
    source = 'use "heap/io"\n\nfn main() {\n  io.println("x")\n  w: io.Writer\n  _ = w\n  show()\n}\n'
    blocked = project(temporary, 'blocked', source)
    (blocked / 'show.dyn').write_text('fn show() {\n  console := 1\n  _ = console\n}\n')
    fixed = run('fix', str(blocked), env=real)
    assert ("'io.println' moved to std/console: write console.println, importing std/console under a name that is "
            "free here") in fixed.stderr, fixed.stderr
    assert ("'io.Writer' moved to core/io: write io.Writer, importing core/io in place of heap/io"
            in fixed.stderr), fixed.stderr
    assert '0 fixes applied' in fixed.stdout and (blocked / 'main.dyn').read_text() == source, fixed.stdout

    # The language server publishes both edits in data.fix and its quick fix
    # applies them together.
    lsp = Path(temporary) / 'lsp'
    lsp.mkdir()
    path = lsp / 'main.dyn'
    text = 'use "heap/strings"\n\nfn main() {\n  _ = strings.equal("a", "b")\n}\n'
    path.write_text(text)

    def message(method, params, ident=None):
        body = {'jsonrpc': '2.0', 'method': method, 'params': params, **({'id': ident} if ident else {})}
        data = json.dumps(body).encode()
        return b'Content-Length: %d\r\n\r\n' % len(data) + data

    def lsp_run(*messages):
        wire = message('initialize', {}, 1) + message('textDocument/didOpen', {'textDocument': {
            'uri': path.as_uri(), 'languageId': 'dyn', 'version': 1, 'text': text}})
        wire += b''.join(messages) + message('shutdown', None, 999) + message('exit', None)
        output = subprocess.run([DYN, 'lsp'], input=wire, capture_output=True, env=ENV, timeout=30,
                                check=True).stdout
        responses = []
        while output:
            header, output = output.split(b'\r\n\r\n', 1)
            length = int(header.split(b':', 1)[1])
            responses.append(json.loads(output[:length]))
            output = output[length:]
        return responses

    published = [r['params']['diagnostics'] for r in lsp_run()
                 if r.get('method') == 'textDocument/publishDiagnostics' and r['params']['uri'] == path.as_uri()][-1]
    assert len(published) == 1 and 'moved to core/bytes' in published[0]['message'], published
    fix = published[0]['data']['fix']
    assert fix['newText'] == 'bytes.equal' and fix['certain'], fix
    assert fix['range'] == {'start': {'line': 3, 'character': 6}, 'end': {'line': 3, 'character': 19}}, fix
    assert fix['also'] == {'range': {'start': {'line': 1, 'character': 0}, 'end': {'line': 1, 'character': 0}},
                           'newText': 'use "core/bytes"\n'}, fix
    responses = lsp_run(message('textDocument/codeAction', {
        'textDocument': {'uri': path.as_uri()}, 'range': published[0]['range'],
        'context': {'diagnostics': published}}, 2))
    actions = next(r for r in responses if r.get('id') == 2)['result']
    assert len(actions) == 1 and actions[0]['isPreferred'], actions
    edits = actions[0]['edit']['changes'][path.as_uri()]
    assert edits == [{'range': fix['range'], 'newText': 'bytes.equal'}, fix['also']], edits
print('PASS moved modules: moved and removed use paths, alias kept, cross-module member moves and hints, '
      'module-wide import names, heap/io split, dyn fix and LSP quick fix, preview 48 core rows')
