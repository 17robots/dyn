#!/usr/bin/env python3
"""Editor regressions for library modules, import failures and constants."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

DYN = str(Path(os.environ.get('DYN', './build/dyn')).resolve())


def request(method, params, ident=None):
    result = {'jsonrpc': '2.0', 'method': method, 'params': params}
    if ident is not None:
        result['id'] = ident
    return result


def opened(path, text):
    return request('textDocument/didOpen', {'textDocument': {
        'uri': path.as_uri(), 'languageId': 'dyn', 'version': 1, 'text': text}})


def run_lsp(messages, initialize=None, target=None):
    messages = [request('initialize', initialize or {}, 1), *messages,
                request('shutdown', None, 999), request('exit', None)]
    wire = bytearray()
    for message in messages:
        body = message if isinstance(message, bytes) else json.dumps(message).encode()
        wire.extend(b'Content-Length: %d\r\n\r\n' % len(body) + body)
    env = dict(os.environ, DYN_SDK=str(Path(__file__).resolve().parents[1]))
    process = subprocess.run([DYN, 'lsp', *(['--target', target] if target else [])], input=wire, capture_output=True,
                             env=env, timeout=20, check=True)
    output = process.stdout
    responses = []
    while output:
        header, output = output.split(b'\r\n\r\n', 1)
        length = int(header.split(b':', 1)[1])
        responses.append(json.loads(output[:length]))
        output = output[length:]
    return responses, process.stderr.decode()


def diagnostics(responses, path):
    return [r['params']['diagnostics'] for r in responses
            if r.get('method') == 'textDocument/publishDiagnostics'
            and r['params']['uri'] == path.as_uri()][-1]


class Contracts(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='dyn-lsp-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def file(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def test_dangling_top_level_name_has_visible_range(self):
        text = 'fn main() {}\n\nffefefefefefe\n'
        path = self.file('main.dyn', text)
        responses, _ = run_lsp([opened(path, text)])
        errors = diagnostics(responses, path)
        self.assertTrue(errors)
        self.assertEqual(errors[0]['range'], {
            'start': {'line': 2, 'character': 0},
            'end': {'line': 2, 'character': 13}})

    def test_completion_precedes_queued_change_diagnostics(self):
        path = self.file('main.dyn', 'fn main() {}\n')
        text = 'fn main() { _ = unknown }\n'
        responses, _ = run_lsp([opened(path, 'fn main() {}\n'),
            request('textDocument/didChange', {'textDocument': {
                'uri': path.as_uri(), 'version': 2}, 'contentChanges': [{'text': text}]}),
            request('textDocument/completion', {'textDocument': {'uri': path.as_uri()},
                'position': {'line': 0, 'character': 22}}, 2),
            request('textDocument/completion', {'textDocument': {'uri': path.as_uri()},
                'position': {'line': 0, 'character': 22}}, 3)])
        completion = next(i for i, item in enumerate(responses) if item.get('id') == 2)
        updated = [i for i, item in enumerate(responses)
                   if item.get('method') == 'textDocument/publishDiagnostics'
                   and item['params']['diagnostics']]
        self.assertTrue(updated, responses)
        self.assertLess(completion, min(updated), responses)
        following = next(i for i, item in enumerate(responses) if item.get("id") == 3)
        self.assertLess(max(updated), following, responses)

    def test_queued_completion_uses_updated_syntax_context(self):
        path = self.file('main.dyn', 'fn main() {}\n')
        text = 'enum Choice { One, Two }\nfn pick() Choice {\n return O\n}\n'
        responses, _ = run_lsp([opened(path, 'fn main() {}\n'),
            request('textDocument/didChange', {'textDocument': {
                'uri': path.as_uri(), 'version': 2}, 'contentChanges': [{'text': text}]}),
            request('textDocument/completion', {'textDocument': {'uri': path.as_uri()},
                'position': {'line': 2, 'character': 9}}, 2)])
        items = next(r['result'] for r in responses if r.get('id') == 2)
        self.assertIn('One', {item['label'] for item in items})

    def test_top_level_completion_skips_local_semantic_rebuild(self):
        from unittest.mock import patch
        import re
        text = 'fn main() {}\n\n'
        path = self.file('main.dyn', text)
        with patch.dict(os.environ, {'DYN_LSP_ANALYSIS_STATS': '1'}):
            _, baseline = run_lsp([opened(path, text)])
            responses, completed = run_lsp([opened(path, text),
                request('textDocument/completion', {'textDocument': {'uri': path.as_uri()},
                    'position': {'line': 1, 'character': 0}}, 2)])
        misses = lambda report: int(re.search(r'syntax-misses=(\d+)', report)[1])
        self.assertEqual(misses(completed), misses(baseline), completed)
        items = next(r['result'] for r in responses if r.get('id') == 2)
        self.assertIn('fn', [item['label'] for item in items])

    def test_diagnostics_and_hover_reuse_one_analysis(self):
        from unittest.mock import patch
        import re
        text = 'fn main() { value: i32 = true\n_ = value }\n'
        path = self.file('main.dyn', text)
        with patch.dict(os.environ, {'DYN_LSP_ANALYSIS_STATS': '1'}):
            responses, stderr = run_lsp([opened(path, text),
                request('workspace/didChangeWatchedFiles', {'changes': [{'uri': path.as_uri(), 'type': 2}]}),
                request('textDocument/hover', {'textDocument': {'uri': path.as_uri()},
                    'position': {'line': 1, 'character': 5}}, 2)])
        self.assertTrue(any('initializer type mismatch' in item['message'] for item in diagnostics(responses, path)))
        counts = re.search(r'hits=(\d+) misses=(\d+)', stderr)
        self.assertIsNotNone(counts, stderr)
        self.assertEqual(int(counts[2]), 1, stderr)
        self.assertGreaterEqual(int(counts[1]), 2, stderr)

    def complete(self, marked, extra_messages=()):
        before, after = marked.split('|')
        text = before + after
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), *extra_messages,
            request('textDocument/completion', {'textDocument': {'uri': path.as_uri()},
                'position': {'line': before.count('\n'), 'character': len(before.rsplit('\n', 1)[-1])}}, 2)])
        self.assertEqual(stderr, '')
        return next(r['result'] for r in responses if r.get('id') == 2)

    def test_fill_fields_uses_imported_types_and_multiline_syntax(self):
        self.file('types/module.dyn', 'pub struct Record { name: []const u8, flag: bool, values: []i32, pointer: *i32 }\n')
        text = ('use t "./types"\nfn main() {\n value := t.Record{\n'
                '  name: "} flag: fake", // values: not a member\n'
                ' }\n _ = value\n}\n')
        path = self.file('main.dyn', text)
        point = {'line': 3, 'character': 4}
        responses, stderr = run_lsp([opened(path, text), request('textDocument/codeAction', {
            'textDocument': {'uri': path.as_uri()}, 'range': {'start': point, 'end': point},
            'context': {'diagnostics': []}}, 2)])
        self.assertEqual(stderr, '')
        actions = next(r['result'] for r in responses if r.get('id') == 2)
        action = next(a for a in actions if a['title'] == 'Fill missing struct fields')
        edit = action['edit']['changes'][path.as_uri()][0]
        self.assertEqual(edit['range']['start'], {'line': 4, 'character': 1})
        self.assertEqual(edit['newText'], 'flag: false, values: ([#cast(i32, 0)])[..0], pointer: nil')
        lines = text.splitlines(keepends=True)
        offset = sum(map(len, lines[:4])) + 1
        path.write_text(text[:offset] + edit['newText'] + text[offset:])
        result = subprocess.run([DYN, 'check', str(self.root), '--quiet'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_enum_context_and_snippets_skip_comments(self):
        definitions = ('enum Choice { One, Two }\n'
                       'fn /* comment */ take(first, second: Choice) {}\n'
                       'fn /* return */ pick() Choice {\n return O|\n}\n')
        self.assertIn('One', {i['label'] for i in self.complete(definitions)})
        items = self.complete('fn take(first, /* misleading: comma, */ second: i32) {}\nfn main() { ta| }\n')
        take = next(i for i in items if i['label'] == 'take')
        self.assertEqual(take['insertText'], 'take(${1:first}, ${2:second})')

    def test_cached_import_analysis_tracks_open_change_and_close(self):
        imported = self.file('types/module.dyn', 'pub fn answer() i32 { return 1 }\n')
        text = 'use "./types"\nfn main() { value := types.answer()\n _ = value\n}\n'
        path = self.file('main.dyn', text)
        def hover(ident):
            return request('textDocument/hover', {'textDocument': {'uri': path.as_uri()},
                           'position': {'line': 2, 'character': 6}}, ident)
        responses, stderr = run_lsp([opened(path, text), hover(2), hover(3),
            opened(imported, 'pub fn answer() bool { return true }\n'), hover(4),
            request('textDocument/didClose', {'textDocument': {'uri': imported.as_uri()}}), hover(5)])
        self.assertEqual(stderr, '')
        for ident, expected in [(2, 'i32'), (3, 'i32'), (4, 'bool'), (5, 'i32')]:
            result = next(r['result'] for r in responses if r.get('id') == ident)
            self.assertIn(expected, result['contents']['value'])

    def test_auto_import_uses_public_syntax_declarations(self):
        self.file('library/exports.dyn',
                  '/*\npub fn ZebraPhantom() {}\n*/\n'
                  'pub /* visibility */ fn\nZebraReal() {}\n')
        result = self.complete('fn main() { Zebra| }')
        items = result['items'] if isinstance(result, dict) else result
        labels = {item['label'] for item in items}
        self.assertIn('ZebraReal', labels)
        self.assertNotIn('ZebraPhantom', labels)

    def test_symbols_share_syntax_declarations(self):
        text = ('/*\nfn phantom() {}\n*/\n'
                'pub /* visibility */ fn\nreal() {}\n'
                'const /* name */ answer: i32 = 42\n'
                'counter: i32 = 0\n')
        path = self.file('symbols.dyn', text)
        responses, stderr = run_lsp([opened(path, text),
            request('textDocument/documentSymbol',
                    {'textDocument': {'uri': path.as_uri()}}, 2),
            request('workspace/symbol', {'query': ''}, 3)])
        self.assertEqual(stderr, '')
        for ident in (2, 3):
            symbols = next(r['result'] for r in responses if r.get('id') == ident)
            self.assertEqual({s['name']: s['kind'] for s in symbols},
                             {'real': 12, 'answer': 14, 'counter': 13})
            real = next(s for s in symbols if s['name'] == 'real')
            span = real['selectionRange'] if ident == 2 else real['location']['range']
            self.assertEqual(span['start'], {'line': 4, 'character': 0})

    def test_partial_import_semantic_tokens_keep_server_alive(self):
        path = self.file('main.dyn', '')
        messages = [opened(path, '')]
        for index, text in enumerate(['use "', 'use "c', 'use "cor', 'use "core', 'use "core/'], 2):
            messages.append(request('textDocument/didChange', {
                'textDocument': {'uri': path.as_uri(), 'version': index},
                'contentChanges': [{'text': text}]}))
            messages.append(request('textDocument/semanticTokens/full', {'textDocument': {'uri': path.as_uri()}}, index))
        messages.append(request('textDocument/completion', {
            'textDocument': {'uri': path.as_uri()}, 'position': {'line': 0, 'character': 10}}, 20))
        responses, stderr = run_lsp(messages)
        self.assertEqual(stderr, '')
        for index in range(2, 7):
            self.assertIn('result', next(r for r in responses if r.get('id') == index))
        result = next(r['result'] for r in responses if r.get('id') == 20)
        items = result.get('items', []) if isinstance(result, dict) else result
        self.assertTrue({'bytes', 'strings', 'path'} <= {item['label'] for item in items}, items)

    def test_completion_nested_import_paths_after_edits(self):
        path = self.file('main.dyn', 'use ""')
        messages = [opened(path, 'use ""')]
        cases = [('core/', {'bytes', 'parse', 'math', 'io', 'fmt', 'strings', 'path'}),
                 ('std/', {'console', 'fs', 'process'}),
                 ('core/bytes/', {'search'}),
                 ('std/net/', {'http', 'tls', 'dns'}),
                 ('std/net/http/', {'evented'}),
                 ('core/encoding/', {'json', 'base64'})]
        previous = ''
        for ident, (typed, expected) in enumerate(cases, 2):
            messages.append(request('textDocument/didChange', {
                'textDocument': {'uri': path.as_uri(), 'version': ident},
                'contentChanges': [{'range': {'start': {'line': 0, 'character': 5},
                                             'end': {'line': 0, 'character': 5 + len(previous)}}, 'text': typed}]}))
            messages.append(request('textDocument/completion', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 0, 'character': 5 + len(typed)},
                'context': {'triggerKind': 2, 'triggerCharacter': '/'}}, ident))
            previous = typed
        responses, stderr = run_lsp(messages)
        self.assertEqual(stderr, '')
        for ident, (typed, expected) in enumerate(cases, 2):
            items = next(r['result'] for r in responses if r.get('id') == ident)
            self.assertTrue(expected <= {item['label'] for item in items}, (typed, items))

    def test_completion_after_typing_open_import_quote(self):
        for suffix in ['', '"']:
            with self.subTest(suffix=suffix):
                path = self.file('main.dyn', '')
                messages = [opened(path, '')]
                for version, (column, inserted) in enumerate([(0, 'u'), (1, 's'), (2, 'e'), (3, ' '), (4, '"' + suffix)], 2):
                    messages.append(request('textDocument/didChange', {
                        'textDocument': {'uri': path.as_uri(), 'version': version},
                        'contentChanges': [{'range': {'start': {'line': 0, 'character': column},
                                                     'end': {'line': 0, 'character': column}}, 'text': inserted}]}))
                messages.append(request('textDocument/completion', {
                    'textDocument': {'uri': path.as_uri()},
                    'position': {'line': 0, 'character': 5},
                    'context': {'triggerKind': 2, 'triggerCharacter': '"'}}, 2))
                responses, stderr = run_lsp(messages)
                self.assertEqual(stderr, '')
                capabilities = next(r['result']['capabilities'] for r in responses if r.get('id') == 1)
                self.assertIn('"', capabilities['completionProvider']['triggerCharacters'])
                items = next(r['result'] for r in responses if r.get('id') == 2)
                self.assertTrue({'core', 'std', 'vendor'} <= {item['label'] for item in items}, items)
                self.assertEqual(next(item['insertText'] for item in items if item['label'] == 'std'), 'std')

    def test_completion_declarations_follow_syntax(self):
        text = ('use stream "core/io"\n'
                'value: i32 = 42\nfn one() {} fn two() {}\n'
                'pub /* comment */ fn commented() {}\n'
                '/* fn fake() {} */\nfn main() { | }')
        labels = {i['label'] for i in self.complete(text)}
        self.assertTrue({'stream', 'value', 'one', 'two', 'commented'} <= labels, labels)
        self.assertNotIn('fake', labels)

    def test_completion_detail_quotes_are_escaped_once(self):
        text = 'extern fn poll "SDL_PollEvent"(event: rawptr) bool\nfn main() { po| }'
        local = next(i for i in self.complete(text) if i['label'] == 'poll' and i.get('kind') == 3)
        self.assertEqual(local['detail'], 'extern fn poll "SDL_PollEvent"(event: rawptr) bool')

    def test_completion_import_uses_unsaved_module(self):
        helper = self.file('helper/helper.dyn', 'pub fn disk() {}\n')
        items = self.complete('use "./helper"\nfn main() { helper.| }',
                              [opened(helper, 'pub fn unsaved() {}\nfn private_item() {}\n')])
        labels = {i['label'] for i in items}
        self.assertIn('unsaved', labels)
        self.assertNotIn('disk', labels)
        self.assertNotIn('private_item', labels)

    def test_completion_unopened_sibling_stays_in_module(self):
        self.file('sibling.dyn', 'fn sibling() {}\n')
        foreign = self.file('child/helper.dyn', 'pub fn foreign() {}\n')
        labels = {i['label'] for i in self.complete('fn main() { sib| }', [opened(foreign, foreign.read_text())])}
        self.assertIn('sibling', labels)
        self.assertNotIn('foreign', labels)

    def test_completion_import_path_whitespace(self):
        for prefix in ['use\t', 'use  ', 'use /* comment */ ']:
            with self.subTest(prefix=prefix):
                labels = {i['label'] for i in self.complete(prefix + '"core/|"\nfn main() {}')}
                self.assertTrue({'bytes', 'strings', 'path'} <= labels, labels)

    def test_completion_nested_fields_in_incomplete_statements(self):
        definitions = 'struct Inner { value: i32 }\nstruct Outer { inner: Inner }\n' + 'fn make() Inner { return Inner{ value: 1 } }\n'
        for body in ['fn main() {\n if make().|\n}',
                     'fn main() { item := Outer{ inner: Inner{ value: 1 } }\nitem.inner.| }',
                     'fn main() {\n item := Outer{ inner: Inner{ value: 1 } }\n if item.inner.|\n}',
                     'fn main() {\n item := Outer{ inner: Inner{ value: 1 } }\n for item.inner.|\n}']:
            with self.subTest(body=body):
                labels = {i['label'] for i in self.complete(definitions + body)}
                self.assertIn('value', labels)

    def test_remove_unused_import_preserves_adjacent_code(self):
        self.file('helper/helper.dyn', 'pub fn answer() i32 { return 42 }\n')
        for text in ['use h "./helper" fn main() {}\n', 'use\th\n"./helper"\nfn main() {}\n']:
            with self.subTest(text=text):
                path = self.file('main.dyn', text)
                end_line = 1 if '\n"./helper"\n' in text else 0
                end_column = len('"./helper"') if end_line else len('use h "./helper"')
                params = {'textDocument': {'uri': path.as_uri()},
                          'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': end_line, 'character': end_column}},
                          'context': {'diagnostics': [{'code': 'unused-use', 'message': 'unused import'}]}}
                responses, stderr = run_lsp([opened(path, text), request('textDocument/codeAction', params, 2)])
                self.assertEqual(stderr, '')
                actions = next(r['result'] for r in responses if r.get('id') == 2)
                action = next((a for a in actions if a['title'] == 'Remove unused use'), None)
                self.assertIsNotNone(action, actions)
                edit = action['edit']['changes'][path.as_uri()][0]
                lines = text.splitlines(keepends=True)
                def offset(position):
                    return sum(map(len, lines[:position['line']])) + position['character']
                updated = text[:offset(edit['range']['start'])] + edit['newText'] + text[offset(edit['range']['end']):]
                self.assertEqual(updated.strip(), 'fn main() {}')

    def test_import_comments_keep_path_and_alias(self):
        self.file('helper/helper.dyn', 'pub fn answer() i32 { return 42 }\n')
        for use in ['use /* alias */ h "./helper"', 'use h /* path */ "./helper"', 'use h\n"./helper"']:
            with self.subTest(use=use):
                text = use + '\nfn main() { _ = h.answer() }\n'
                path = self.file('main.dyn', text)
                responses, stderr = run_lsp([opened(path, text)])
                self.assertEqual(stderr, '')
                self.assertEqual(diagnostics(responses, path), [])

    def test_long_default_import_alias(self):
        name = 'a' * 200
        self.file(name + '/helper.dyn', 'pub fn answer() i32 { return 42 }\n')
        text = 'use "./' + name + '"\nfn main() {}\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        warnings = diagnostics(responses, path)
        self.assertTrue(any(d.get('code') == 'unused-use' and name in d['message'] for d in warnings), warnings)

    def test_import_followed_by_global_keeps_declaration(self):
        self.file('helper/helper.dyn', 'pub fn answer() i32 { return 42 }\n')
        for alias in ['', 'h ']:
            for declaration in ['value := 42', 'value: i32 = 42', 'const value := 42']:
                with self.subTest(alias=alias, declaration=declaration):
                    qualifier = 'h' if alias else 'helper'
                    text = ('use ' + alias + '"./helper"\n' + declaration + '\n'
                            'fn main() { _ = value\n_ = ' + qualifier + '.answer() }\n')
                    path = self.file('main.dyn', text)
                    responses, stderr = run_lsp([opened(path, text)])
                    self.assertEqual(stderr, '')
                    self.assertEqual(diagnostics(responses, path), [])

    def test_unused_bindings_ignore_other_functions_and_fields(self):
        text = ('fn unused(value: i32) {}\n'
                'fn used(value: i32) { _ = value }\n'
                'struct Item { lonely: i32 }\n'
                'fn main() { lonely := 1\nitem := Item{ lonely: 2 }\n_ = item.lonely\nused(3) }\n')
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        warnings = diagnostics(responses, path)
        self.assertTrue(any(d.get('code') == 'unused-parameter' and d['range']['start']['line'] == 0 for d in warnings), warnings)
        self.assertTrue(any(d.get('code') == 'unused-variable' and "'lonely'" in d['message'] for d in warnings), warnings)
        self.assertFalse(any(d.get('code') == 'unused-parameter' and d['range']['start']['line'] == 1 for d in warnings), warnings)

    def test_unused_bindings_after_error_lowering_and_preview41_hover(self):
        text = (
            'enum MyErr { Bad, Empty }\n'
            'fn check(a: i32, b: i32) i32!MyErr {\n'
            '  if a == 0 { fail .Empty }\n'
            '  return a + b\n'
            '}\n'
            'fn caller(x: i32, y: i32, unused_param: i32) i32!MyErr {\n'
            '  saved := x\n'
            '  errdefer { _ = saved }\n'
            '  res := try check(x, y)\n'
            '  fallback := check(res, y) catch 0\n'
            '  unused_local := 1\n'
            '  return fallback\n'
            '}\n'
            'fn main() {\n'
            '  _ = caller(1, 2, 3) catch {}\n'
            '}\n'
        )
        path = self.file('main.dyn', text)
        hover_variant = request('textDocument/hover', {
            'textDocument': {'uri': path.as_uri()},
            'position': {'line': 2, 'character': 20},
        }, 10)
        complete = request('textDocument/completion', {
            'textDocument': {'uri': path.as_uri()},
            'position': {'line': 14, 'character': 2},
        }, 11)
        responses, stderr = run_lsp([opened(path, text), hover_variant, complete])
        self.assertEqual(stderr, '')
        warnings = diagnostics(responses, path)
        unused_names = {d['message'] for d in warnings if str(d.get('code', '')).startswith('unused-')}
        self.assertIn("unused parameter 'unused_param'", unused_names, warnings)
        self.assertIn("unused variable 'unused_local'", unused_names, warnings)
        for used in ('a', 'b', 'x', 'y', 'saved', 'res', 'fallback'):
            self.assertFalse(any(f"'{used}'" in m for m in unused_names), (used, warnings))
        hover_res = next(r['result'] for r in responses if r.get('id') == 10)
        self.assertIsNotNone(hover_res)
        self.assertIn('variant Empty: MyErr', hover_res['contents']['value'])
        comp_res = next(r['result'] for r in responses if r.get('id') == 11)
        items = comp_res['items'] if isinstance(comp_res, dict) else comp_res
        labels = {item['label'] for item in items}
        for kw in ('try', 'catch', 'fail', 'errdefer', 'nocopy', '#take', '#slice'):
            self.assertIn(kw, labels)

    def test_enum_shorthand_completion_follows_checked_context(self):
        base = 'enum Color { Red, Green }\nenum MyErr { Bad, Empty }\n'
        cases = {
            'fail': (base + 'fn f(a: i32) i32!MyErr {\n  if a == 0 { fail .E$ }\n  return a\n}\n'
                     'fn main() { _ = f(1) catch {} }\n', {'Bad': 'Bad', 'Empty': 'Empty'}),
            'case': (base + 'fn main() {\n  c := Color.Red\n  case c {\n    .$ => {}\n  }\n}\n',
                     {'Red': 'Red', 'Green': 'Green'}),
            'compare': (base + 'fn main() {\n  c := Color.Red\n  if c == .$ { }\n}\n',
                        {'Red': 'Red', 'Green': 'Green'}),
            'argument': (base + 'fn g(c: Color) {}\nfn main() {\n  g(.$)\n}\n',
                         {'Red': 'Red', 'Green': 'Green'}),
            'declaration': (base + 'fn main() {\n  c: Color = R$\n  _ = c\n}\n',
                            {'Red': '.Red', 'Green': '.Green'}),
        }
        for name, (marked, expected) in cases.items():
            with self.subTest(name):
                rows = marked.split('\n')
                line = next(i for i, row in enumerate(rows) if '$' in row)
                character = rows[line].index('$')
                text = marked.replace('$', '')
                path = self.file('main.dyn', text)
                responses, stderr = run_lsp([opened(path, text), request('textDocument/completion', {
                    'textDocument': {'uri': path.as_uri()},
                    'position': {'line': line, 'character': character}}, 2)])
                self.assertEqual(stderr, '')
                result = next(r['result'] for r in responses if r.get('id') == 2)
                items = result['items'] if isinstance(result, dict) else result
                variants = {item['label']: item['insertText'] for item in items if item.get('kind') == 20}
                self.assertEqual(variants, expected)

    def test_fill_fields_spells_struct_literals_and_hover_spells_str(self):
        self.file('types/module.dyn', 'pub struct Inner { n: i32 }\npub struct Record { inner: Inner, flag: bool }\n')
        text = ('use t "./types"\nstruct Local { x: i32 }\n'
                'struct Outer { local: Local, record: t.Record, name: []const u8 }\n'
                'fn greet(name: []const u8, parts: [][]const u8) []const u8 { return name }\n'
                'fn main() {\n value := Outer{\n }\n _ = value\n _ = greet\n}\n')
        path = self.file('main.dyn', text)
        point = {'line': 6, 'character': 1}
        responses, stderr = run_lsp([opened(path, text), request('textDocument/codeAction', {
            'textDocument': {'uri': path.as_uri()}, 'range': {'start': point, 'end': point},
            'context': {'diagnostics': []}}, 2), request('textDocument/hover', {
            'textDocument': {'uri': path.as_uri()}, 'position': {'line': 3, 'character': 4}}, 3)])
        self.assertEqual(stderr, '')
        actions = next(r['result'] for r in responses if r.get('id') == 2)
        action = next(a for a in actions if a['title'] == 'Fill missing struct fields')
        edit = action['edit']['changes'][path.as_uri()][0]
        self.assertEqual(edit['newText'], 'local: Local{}, record: t.Record{}, name: ""')
        lines = text.splitlines(keepends=True)
        offset = sum(map(len, lines[:6])) + 1
        path.write_text(text[:offset] + edit['newText'] + text[offset:])
        result = subprocess.run([DYN, 'check', str(self.root), '--quiet'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        hover = next(r['result'] for r in responses if r.get('id') == 3)
        self.assertIn('fn greet(name: []const u8, parts: [][]const u8) []const u8', hover['contents']['value'])

    def test_default_utf16_positions_and_edits(self):
        text = 'fn main() { /* 😀 */ missing() }\n'
        path = self.file('main.dyn', text)
        start = len(text[:text.index('missing')].encode('utf-16-le')) // 2
        responses, stderr = run_lsp([opened(path, text), request('textDocument/didChange', {
            'textDocument': {'uri': path.as_uri(), 'version': 2},
            'contentChanges': [{'range': {'start': {'line': 0, 'character': start},
                                         'end': {'line': 0, 'character': start + 9}}, 'text': ''}]
        })])
        self.assertEqual(stderr, '')
        initial = [r['params']['diagnostics'] for r in responses if r.get('method') == 'textDocument/publishDiagnostics' and r['params']['diagnostics']][0]
        self.assertEqual(initial[0]['range']['start']['character'], start, initial)
        self.assertFalse(any(d.get('severity') == 1 for d in diagnostics(responses, path)), diagnostics(responses, path))
        capabilities = next(r['result']['capabilities'] for r in responses if r.get('id') == 1)
        self.assertEqual(capabilities['positionEncoding'], 'utf-16')

    def test_utf8_negotiation_and_string_request_id(self):
        text = 'fn main() { /* 😀 */ missing() }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('unknown/method', {}, 'request-42')],
            {'capabilities': {'general': {'positionEncodings': ['utf-8', 'utf-16']}}})
        self.assertEqual(stderr, '')
        capabilities = next(r['result']['capabilities'] for r in responses if r.get('id') == 1)
        self.assertEqual(capabilities['positionEncoding'], 'utf-8')
        self.assertEqual(diagnostics(responses, path)[0]['range']['start']['character'], len(text[:text.index('missing')].encode()))
        self.assertTrue(any(r.get('id') == 'request-42' and r.get('error', {}).get('code') == -32601 for r in responses))

    def test_malformed_json_does_not_poison_next_request(self):
        responses, stderr = run_lsp([b'{"method":"textDocument/didOpen","params":',
            request('textDocument/didChange', {'textDocument': {'uri': self.root.as_uri() + '/unopened.dyn'}, 'contentChanges': [{'text': 'fn main() {}'}]}),
            b'{"jsonrpc":"2.0","id":4,"method":"\xff"}',
            request('unknown/method', {}, 42)])
        self.assertEqual(stderr, '')
        self.assertTrue(any(r.get('error', {}).get('code') == -32700 for r in responses))
        self.assertTrue(any(r.get('id') == 42 and r.get('error', {}).get('code') == -32601 for r in responses))

    def test_oversized_completion_returns_error_without_crashing(self):
        text = ''.join('pub fn function_' + str(i) + '_' + 'x' * 180 + '() {}\n' for i in range(1800))
        text += 'fn main() {}\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('textDocument/completion', {
            'textDocument': {'uri': path.as_uri()}, 'position': {'line': 1800, 'character': 12}}, 42)])
        self.assertEqual(stderr, '')
        response = next(r for r in responses if r.get('id') == 42)
        self.assertEqual(response.get('error', {}).get('code'), -32603, response.keys())
        self.assertTrue(any(r.get('id') == 999 for r in responses))

    def test_selection_range_returns_every_requested_position(self):
        text = 'fn main() {\n  _ = "😀"\n}\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('textDocument/selectionRange', {
            'textDocument': {'uri': path.as_uri()}, 'positions': [{'line': 0, 'character': 4}, {'line': 1, 'character': 8}]}, 42)])
        self.assertEqual(stderr, '')
        result = next(r['result'] for r in responses if r.get('id') == 42)
        self.assertEqual(len(result), 2)

    def test_rename_uses_each_documents_utf16_columns(self):
        declaration = self.file('helper.dyn', 'fn target() {}\n')
        text = 'fn main() { /* 😀 */ target() }\n'
        main = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(declaration, declaration.read_text()), opened(main, text),
            request('textDocument/rename', {'textDocument': {'uri': declaration.as_uri()},
                'position': {'line': 0, 'character': 4}, 'newName': 'renamed'}, 42)])
        self.assertEqual(stderr, '')
        edits = next(r['result']['changes'] for r in responses if r.get('id') == 42)
        expected = len(text[:text.index('target')].encode('utf-16-le')) // 2
        self.assertEqual(edits[main.as_uri()][0]['range']['start']['character'], expected)

    def test_escaped_keys_and_negative_ids(self):
        responses, stderr = run_lsp([br'{"jsonrpc":"2.0","id":-42,"\u006dethod":"unknown/method","params":{}}'])
        self.assertEqual(stderr, '')
        self.assertTrue(any(r.get('id') == -42 and r.get('error', {}).get('code') == -32601 for r in responses))

    def test_semantic_tokens_use_utf16_after_non_bmp_text(self):
        text = 'fn main() { /* 😀 */ _ = Thing + Thing }\nconst Thing: i32 = 42\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('textDocument/semanticTokens/full', {'textDocument': {'uri': path.as_uri()}}, 42)])
        self.assertEqual(stderr, '')
        data = next(r['result']['data'] for r in responses if r.get('id') == 42)
        row = column = 0
        found = []
        for i in range(0, len(data), 5):
            delta, offset, length, kind, modifiers = data[i:i+5]
            row += delta
            column = offset if delta else column + offset
            if row == 0 and length == 5 and modifiers & 1:
                found.append(column)
        line = text.splitlines()[0]
        expected = [len(line[:offset].encode('utf-16-le')) // 2 for offset in (line.index('Thing'), line.rindex('Thing'))]
        self.assertEqual(found, expected)

    def test_highlights_follow_local_bindings(self):
        text = 'fn first(value: i32) { _ = value }\nfn second(value: i32) { _ = value }\nfn main() { first(1)\nsecond(2) }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('textDocument/documentHighlight', {
            'textDocument': {'uri': path.as_uri()}, 'position': {'line': 0, 'character': 10}}, 42)])
        self.assertEqual(stderr, '')
        highlights = next(r['result'] for r in responses if r.get('id') == 42)
        self.assertEqual(len(highlights), 2, highlights)
        self.assertTrue(all(h['range']['start']['line'] == 0 for h in highlights), highlights)

    def test_imported_rename_uses_original_identifier_ranges(self):
        helper = self.file('helper/helper.dyn', 'pub fn target() {}\n')
        text = 'use h "./helper"\nfn main() { h.target() }\n'
        main = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(main, text), request('textDocument/rename', {
            'textDocument': {'uri': main.as_uri()}, 'position': {'line': 1, 'character': 16}, 'newName': 'renamed'}, 42)])
        self.assertEqual(stderr, '')
        edits = next(r['result']['changes'] for r in responses if r.get('id') == 42)
        self.assertEqual(set(edits), {main.as_uri(), helper.as_uri()})
        for path in [main, helper]:
            source = path.read_text().splitlines(keepends=True)
            for edit in edits[path.as_uri()]:
                start, end = edit['range']['start'], edit['range']['end']
                self.assertEqual(start['line'], end['line'])
                self.assertEqual(source[start['line']][start['character']:end['character']], 'target')
                self.assertEqual(end['character'] - start['character'], 6)

    def test_imported_type_definition_has_original_range(self):
        helper = self.file('helper/helper.dyn', 'pub struct Item { value: i32 }\n')
        text = 'use h "./helper"\nfn main() { item := h.Item{ value: 42 }\n_ = item }\n'
        main = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(main, text), request('textDocument/typeDefinition', {
            'textDocument': {'uri': main.as_uri()}, 'position': {'line': 1, 'character': text.splitlines()[1].rindex('item')}}, 42)])
        self.assertEqual(stderr, '')
        result = next(r['result'] for r in responses if r.get('id') == 42)
        self.assertEqual(result['uri'], helper.as_uri())
        self.assertEqual(result['range']['end']['character'] - result['range']['start']['character'], 4)

    def test_folding_columns_use_utf16(self):
        text = 'fn main() { /* 😀 */ if true {\n _ = 1\n}\n}\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('textDocument/foldingRange', {'textDocument': {'uri': path.as_uri()}}, 42)])
        self.assertEqual(stderr, '')
        folds = next(r['result'] for r in responses if r.get('id') == 42)
        first = text.splitlines()[0]
        expected = len(first[:first.rindex('{')].encode('utf-16-le')) // 2
        self.assertEqual(max(f['startCharacter'] for f in folds if f['startLine'] == 0), expected)

    def test_reordered_range_fields(self):
        path = self.file('main.dyn', 'fn main() { missing() }\n')
        responses, stderr = run_lsp([opened(path, path.read_text()), request('textDocument/didChange', {
            'textDocument': {'uri': path.as_uri(), 'version': 2},
            'contentChanges': [{'text': '', 'range': {'end': {'character': 21, 'line': 0}, 'start': {'character': 12, 'line': 0}}}]
        })])
        self.assertEqual(stderr, '')
        self.assertFalse(any(d.get('severity') == 1 for d in diagnostics(responses, path)), diagnostics(responses, path))

    def test_percent_encoded_uri(self):
        path = self.file('space dir/main.dyn', 'fn main() { sibling() }\n')
        self.file('space dir/helper.dyn', 'fn sibling() {}\n')
        responses, stderr = run_lsp([opened(path, path.read_text())])
        self.assertEqual(stderr, '')
        self.assertFalse(any(d.get('severity') == 1 for d in diagnostics(responses, path)), diagnostics(responses, path))

    def test_local_name_does_not_count_as_import_use(self):
        text = 'use "core/io"\nfn main() { io := 42\n_ = io }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        self.assertTrue(any(d.get('code') == 'unused-use' for d in diagnostics(responses, path)), diagnostics(responses, path))

    def test_global_cycle_is_a_mapped_diagnostic(self):
        text = 'first: i32 = second\nsecond: i32 = first\nfn main() { _ = first }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        self.assertTrue(any('global initialization cycle' in d['message'] and d['range']['start']['line'] < 2 for d in diagnostics(responses, path)), diagnostics(responses, path))

    def test_sibling_update_preserves_syntax_error(self):
        broken = 'fn broken() {\n'
        path = self.file('broken.dyn', broken)
        good = 'pub fn helper() {}\n'
        sibling = self.file('helper.dyn', good)
        responses, stderr = run_lsp([opened(path, broken), opened(sibling, good)])
        self.assertEqual(stderr, '')
        self.assertTrue(any(d.get('code') == 'syntax' for d in diagnostics(responses, path)),
                        diagnostics(responses, path))

    def test_unclosed_block_is_one_diagnostic_at_its_brace(self):
        text = 'fn helper(x: i32) i32 {\n  if x > 0 {\n    return 1\n  return 0\n}\n\nfn main() {\n  _ = helper(2)\n}\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        found = diagnostics(responses, path)
        self.assertEqual([(d['message'], d['range']['start']) for d in found],
                         [("unclosed '{': no '}' closes this block", {'line': 1, 'character': 11})], found)

    def test_library_import_diagnostics(self):
        text = 'use "core/io"\npub struct Sink { writer: io.Writer }\n'
        path = self.file('library.dyn', text)
        checked = subprocess.run([DYN, 'check', str(self.root), '--quiet'], capture_output=True)
        self.assertEqual(checked.returncode, 0, checked.stderr.decode())
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        self.assertEqual(diagnostics(responses, path), [])

    def test_unopened_sibling_usage(self):
        text = 'const Answer: i32 = 42\nfn helper() i32 { return Answer }\n'
        path = self.file('values.dyn', text)
        self.file('main.dyn', 'fn main() { _ = helper() }\n')
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        self.assertEqual(diagnostics(responses, path), [])

    def test_speculative_import_errors_stay_in_protocol(self):
        text = 'use "./missing"\nfn main() {\n  item := missing.Value{}\n  item.\n}\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('textDocument/completion', {
            'textDocument': {'uri': path.as_uri()}, 'position': {'line': 3, 'character': 7}}, 2)])
        self.assertEqual(stderr, '')
        self.assertTrue(any(d.get('severity') == 1 for d in diagnostics(responses, path)))

    def test_request_for_unopened_document(self):
        path = self.root / 'missing.dyn'
        responses, stderr = run_lsp([request('textDocument/references', {
            'textDocument': {'uri': path.as_uri()}, 'position': {'line': 0, 'character': 0}}, 2)])
        self.assertEqual(stderr, '')
        self.assertIsNone(next(r['result'] for r in responses if r.get('id') == 2))

    def test_hover_isolated_from_other_projects(self):
        first = 'struct Item { first: i32 }\nfn main() { item := Item{}\n_ = item }\n'
        second = 'struct Item { second: bool }\nfn main() { item := Item{}\n_ = item }\n'
        one = self.file('one/main.dyn', first)
        two = self.file('two/main.dyn', second)
        responses, stderr = run_lsp([opened(one, first), opened(two, second), request('textDocument/hover', {
            'textDocument': {'uri': two.as_uri()}, 'position': {'line': 0, 'character': 8}}, 2)])
        self.assertEqual(stderr, '')
        hover = next(r['result']['contents']['value'] for r in responses if r.get('id') == 2)
        self.assertIn('second: bool', hover)
        self.assertNotIn('first: i32', hover)

    def test_batched_incremental_changes(self):
        text = 'const Count: i32 = 1\nfn main() { _ = Count }\n'
        path = self.file('main.dyn', text)
        changes = [
            {'range': {'start': {'line': 0, 'character': 6}, 'end': {'line': 0, 'character': 11}}, 'text': 'Value'},
            {'range': {'start': {'line': 1, 'character': 16}, 'end': {'line': 1, 'character': 21}}, 'text': 'Value'},
        ]
        responses, stderr = run_lsp([opened(path, text), request('textDocument/didChange', {
            'textDocument': {'uri': path.as_uri(), 'version': 2}, 'contentChanges': changes})])
        self.assertEqual(stderr, '')
        self.assertEqual(diagnostics(responses, path), [])

    def test_import_used_by_unopened_sibling(self):
        text = 'use "core/io"\n'
        path = self.file('imports.dyn', text)
        self.file('types.dyn', 'pub struct Sink { writer: io.Writer }\n')
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        self.assertEqual(diagnostics(responses, path), [])

    def test_unsaved_sibling_declaration(self):
        text = 'fn main() { _ = answer() }\n'
        path = self.file('main.dyn', text)
        sibling = self.root / 'unsaved.dyn'
        responses, stderr = run_lsp([opened(path, text), opened(sibling, 'fn answer() i32 { return 42 }\n')])
        self.assertEqual(stderr, '')
        self.assertEqual(diagnostics(responses, path), [])
        self.assertEqual(diagnostics(responses, sibling), [])

    def test_close_removes_unsaved_declarations(self):
        text = 'fn main() { _ = answer() }\n'
        path = self.file('main.dyn', text)
        sibling = self.root / 'unsaved.dyn'
        responses, stderr = run_lsp([opened(path, text), opened(sibling, 'fn answer() i32 { return 42 }\n'),
            request('textDocument/didClose', {'textDocument': {'uri': sibling.as_uri()}})])
        self.assertEqual(stderr, '')
        self.assertTrue(any(d['message'] == "unknown function 'answer'" for d in diagnostics(responses, path)))
        self.assertEqual(diagnostics(responses, sibling), [])

    def test_unicode_json_source(self):
        text = 'const Message: []const u8 = "π😀"\nfn main() { _ = Message }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        self.assertEqual(diagnostics(responses, path), [])

    def test_many_unused_declarations(self):
        text = ''.join(f'const Value{i}: i32 = {i}\n' for i in range(400))
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text)])
        self.assertEqual(stderr, '')
        self.assertTrue(diagnostics(responses, path))

    def test_const_tokens_preserve_bindings_and_unicode_columns(self):
        self.file('values/module.dyn', 'pub const Value: i32 = 7\n')
        text = ('use values "./values"\nconst Global: i32 = 42\n'
                'fn main() { /* 😀 */ const Local: i32 = Global\n'
                ' mutable: i32 = Local\n _ = values.Value\n _ = mutable\n}\n')
        path = self.file('main.dyn', text)
        for encoding in ('utf-8', 'utf-16'):
            responses, stderr = run_lsp([opened(path, text), request('textDocument/semanticTokens/full', {
                'textDocument': {'uri': path.as_uri()}}, 2)],
                initialize={'capabilities': {'general': {'positionEncodings': [encoding]}}})
            self.assertEqual(stderr, '')
            data = next(r['result']['data'] for r in responses if r.get('id') == 2)
            line = column = 0
            readonly = []
            for index in range(0, len(data), 5):
                dl, dc, length, kind, modifiers = data[index:index + 5]
                line += dl
                column = dc if dl else column + dc
                codec, width = ('utf-8', 1) if encoding == 'utf-8' else ('utf-16-le', 2)
                row = text.splitlines()[line].encode(codec)
                name = row[column * width:(column + length) * width].decode(codec)
                if name in ('Global', 'Local', 'Value'):
                    self.assertTrue(modifiers & 1, (encoding, name, modifiers))
                    readonly.append(name)
                elif name in ('values', 'mutable'):
                    self.assertFalse(modifiers & 1, (encoding, name, modifiers))
            self.assertCountEqual(readonly, ['Global', 'Global', 'Local', 'Local', 'Value'])

    def test_const_declaration_tokens(self):
        text = 'const Answer: i32 = 42\nfn main() { _ = Answer }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([opened(path, text), request('textDocument/semanticTokens/full', {
            'textDocument': {'uri': path.as_uri()}}, 2)])
        self.assertEqual(stderr, '')
        legend = next(r['result']['capabilities']['semanticTokensProvider']['legend']
                      for r in responses if r.get('id') == 1)
        self.assertIn('readonly', legend['tokenModifiers'])
        data = next(r['result']['data'] for r in responses if r.get('id') == 2)
        line = column = 0
        readonly_answers = 0
        for index in range(0, len(data), 5):
            dl, dc, length, kind, modifiers = data[index:index + 5]
            line += dl
            column = dc if dl else column + dc
            if text.splitlines()[line][column:column + length] == 'Answer':
                self.assertEqual(length, 6)
                self.assertTrue(modifiers & (1 << legend['tokenModifiers'].index('readonly')))
                readonly_answers += 1
        self.assertEqual(readonly_answers, 2)


    def test_import_edit_uses_identifier_start_and_one_wire_conversion(self):
        text = 'fn main() { /* 😀 */ _ = Validation{} }\n'
        path = self.file('main.dyn', text)
        before = text[:text.index('Validation')]
        for encoding in ['utf-16', 'utf-8']:
            start = len(before.encode('utf-16-le')) // 2 if encoding == 'utf-16' else len(before.encode())
            for inside in [0, 3]:
                point = {'line': 0, 'character': start + inside}
                responses, stderr = run_lsp([opened(path, text), request('textDocument/codeAction', {
                    'textDocument': {'uri': path.as_uri()}, 'range': {'start': point, 'end': point},
                    'context': {'diagnostics': [{'message': 'unknown name'}]}}, 2)],
                    {'capabilities': {'general': {'positionEncodings': [encoding]}}})
                self.assertEqual(stderr, '')
                actions = next(r['result'] for r in responses if r.get('id') == 2)
                action = next(a for a in actions if a['title'] == 'Import Validation from core/crypto/x509')
                edit = next(e for e in action['edit']['changes'][path.as_uri()] if e['newText'] == 'x509.Validation')
                self.assertEqual(edit['range'], {'start': {'line': 0, 'character': start},
                                                'end': {'line': 0, 'character': start + len('Validation')}})

    def test_identical_edits_reuse_analysis_and_real_edits_reuse_disk_syntax(self):
        from unittest.mock import patch
        import re
        self.file('library/module.dyn', 'pub fn answer() i32 { return 42 }\n')
        text = 'use lib "./library"\nfn main() { _ = lib.answer() }\n'
        path = self.file('main.dyn', text)
        def change(value, version):
            return request('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': version},
                           'contentChanges': [{'text': value}]})
        with patch.dict(os.environ, {'DYN_LSP_ANALYSIS_STATS': '1'}):
            responses, stderr = run_lsp([opened(path, text), change(text, 2),
                                        change(text, 3), change(text+'// actual edit\n', 4)])
        counts = re.search(r'analysis-cache hits=(\d+) misses=(\d+) syntax-hits=(\d+) syntax-misses=(\d+)', stderr)
        self.assertIsNotNone(counts, stderr)
        self.assertEqual(int(counts[2]), 0, stderr)
        modules = re.search(r'module-analysis hits=(\d+) misses=(\d+)', stderr)
        self.assertIsNotNone(modules, stderr)
        # Only the open module (main.dyn) is analyzed on open + real edit;
        # closed dependency modules (library/) only contribute their interface.
        self.assertEqual(int(modules[2]), 2, stderr)
        interfaces = re.search(r'interface-cache hits=(\d+) misses=(\d+)', stderr)
        self.assertIsNotNone(interfaces, stderr)
        self.assertEqual(int(interfaces[2]), 1, stderr)
        self.assertGreaterEqual(int(interfaces[1]), 1, stderr)
        self.assertGreaterEqual(int(counts[3]), 2, stderr)
        self.assertEqual(diagnostics(responses, path), [])

    def test_module_semantics_retain_unaffected_results(self):
        from unittest.mock import patch
        import re
        library = self.file('library/module.dyn', 'pub fn answer() i32 { return 41 }\n')
        self.file('other/module.dyn', 'pub fn zero() i32 { return 0 }\n')
        text = 'use lib "./library"\nuse o "./other"\nfn main() { _ = lib.answer()\n_ = o.zero() }\n'
        path = self.file('main.dyn', text)
        def change(value, version):
            return request('textDocument/didChange', {'textDocument': {'uri': library.as_uri(), 'version': version},
                           'contentChanges': [{'text': value}]})
        def barrier(ident):
            return request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}}, ident)
        with patch.dict(os.environ, {'DYN_LSP_ANALYSIS_STATS': '1'}):
            messages, stderr = run_lsp([opened(path, text), opened(library, library.read_text()), barrier(10),
                change('pub fn answer() i32 { return 42 }\n', 2), barrier(11),
                change('pub fn answer() i64 { return 42 }\n', 3), barrier(12)])
        counts = re.search(r'module-analysis hits=(\d+) misses=(\d+)', stderr)
        self.assertIsNotNone(counts, stderr)
        # Open modules only (main + library): open(main)=1 miss, open(library)=1 hit + 1 miss,
        # body-only edit(library)=1 miss + 1 hit (main reused), signature edit(library)=2 misses.
        self.assertEqual(int(counts[2]), 5, stderr)
        self.assertGreaterEqual(int(counts[1]), 2, stderr)
        self.assertEqual(diagnostics(messages, path), [])


    def test_diagnostic_fixes_become_quick_fixes(self):
        # A removed std function (semantic) and let (syntax): each diagnostic
        # carries its fix, and code actions turn it into an edit.
        cases = (
            ('use "core/slice"\nfn main() {\n  a: [2]u8\n  _ = slice.eql(a[..], a[..])\n}\n',
             'was removed', 'equal', {'start': {'line': 3, 'character': 12}, 'end': {'line': 3, 'character': 15}},
             True),
            ('fn main() {\n  let x = 1\n  _ = x\n}\n', 'no let or var', 'x :=',
             {'start': {'line': 1, 'character': 2}, 'end': {'line': 1, 'character': 9}}, True),
            ('use "core/slice"\nfn main() {\n  a: [2]u8\n  _ = slice.equel(a[..], a[..])\n}\n',
             'did you mean', 'equal', {'start': {'line': 3, 'character': 12}, 'end': {'line': 3, 'character': 17}},
             False),
        )
        for index, (text, message, replacement, fix_range, certain) in enumerate(cases):
            path = self.file(f'case{index}/main.dyn', text)
            responses, stderr = run_lsp([opened(path, text)])
            found = [item for item in diagnostics(responses, path) if message in item['message']]
            self.assertEqual(len(found), 1, (diagnostics(responses, path), stderr))
            fix = found[0]['data']['fix']
            self.assertEqual((fix['newText'], fix['range'], fix['certain']), (replacement, fix_range, certain))
            responses, stderr = run_lsp([opened(path, text), request('textDocument/codeAction', {
                'textDocument': {'uri': path.as_uri()}, 'range': found[0]['range'],
                'context': {'diagnostics': found}}, 2)])
            actions = next(r for r in responses if r.get('id') == 2)['result']
            self.assertEqual(len(actions), 1, actions)
            edit = actions[0]['edit']['changes'][path.as_uri()][0]
            self.assertEqual((edit['newText'], edit['range'], actions[0]['isPreferred']), (replacement, fix_range, certain))

    def test_no_blank_diagnostic_flicker_and_version_echoed(self):
        text = 'fn main() { x: i32 = "bad" _ = x }\n'
        edited = 'fn main() { x: i32 = "still_bad" _ = x }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([
            opened(path, text),
            request('textDocument/didChange', {
                'textDocument': {'uri': path.as_uri(), 'version': 2},
                'contentChanges': [{'text': edited}],
            }),
        ])
        self.assertEqual(stderr, '')
        pubs = [r['params'] for r in responses
                if r.get('method') == 'textDocument/publishDiagnostics' and r['params']['uri'] == path.as_uri()]
        # One publish for didOpen (v1) and one for didChange (v2) — no blank [] flicker in between.
        self.assertEqual(len(pubs), 2, pubs)
        self.assertEqual([p.get('version') for p in pubs], [1, 2], pubs)
        self.assertTrue(all(len(p['diagnostics']) > 0 for p in pubs), pubs)

    def test_semantic_tokens_preserve_calls_structs_and_namespaces(self):
        self.file('lib/lib.dyn', 'pub fn answer() i32 { return 42 }\n')
        text = ('use lib "./lib"\nstruct Point { x: i32 }\n'
                'fn helper() Point { return Point{ x: lib.answer() } }\n'
                'fn main() { _ = helper() }\n')
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([
            opened(path, text),
            request('textDocument/semanticTokens/full', {'textDocument': {'uri': path.as_uri()}}, 2),
        ])
        self.assertEqual(stderr, '')
        legend = next(r['result']['capabilities']['semanticTokensProvider']['legend']
                      for r in responses if r.get('id') == 1)
        types = legend['tokenTypes']
        data = next(r['result']['data'] for r in responses if r.get('id') == 2)
        lines = text.splitlines()
        tokens = []
        row = col = 0
        for i in range(0, len(data), 5):
            dl, dc, length, kind, mods = data[i:i + 5]
            row += dl
            col = dc if dl else col + dc
            tokens.append((row, lines[row][col:col + length], types[kind]))
        self.assertIn((0, 'lib', 'namespace'), tokens)
        self.assertIn((2, 'Point', 'struct'), tokens)
        self.assertIn((2, 'x', 'property'), tokens)
        self.assertIn((2, 'lib', 'namespace'), tokens)
        self.assertIn((2, 'answer', 'function'), tokens)
        self.assertIn((3, 'helper', 'function'), tokens)

    def test_closing_quote_returns_no_completions_and_aliased_import_completes(self):
        text = 'use "std/console"\nuse arch "core/arch/\nfn main() { s := "hi" _ = s }\n'
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([
            opened(path, text),
            # Right after closing quote of `use "std/console"`
            request('textDocument/completion', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 0, 'character': 17},
            }, 2),
            # Inside aliased import `use arch "core/arch/`
            request('textDocument/completion', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 1, 'character': 20},
            }, 3),
            # Right after closing quote of normal string `"hi"`
            request('textDocument/completion', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 2, 'character': 21},
            }, 4),
            # Inside normal string `"hi"`
            request('textDocument/completion', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 2, 'character': 19},
            }, 5),
        ])
        self.assertEqual(stderr, '')
        after_import = next(r['result'] for r in responses if r.get('id') == 2)
        aliased = [item['label'] for item in next(r['result'] for r in responses if r.get('id') == 3)]
        after_str = next(r['result'] for r in responses if r.get('id') == 4)
        inside_str = next(r['result'] for r in responses if r.get('id') == 5)
        self.assertEqual(after_import, [], after_import)
        self.assertIn('riscv64', aliased)
        self.assertEqual(after_str, [], after_str)
        self.assertEqual(inside_str, [], inside_str)

    def test_len_completion_on_slices_arrays_strings_and_incomplete_lines(self):
        text = (
            'fn inspect(s: str, buf: []u8, arr: [4]u8, v: f32x4) {\n'
            '  a := s.\n'
            '  b := buf.\n'
            '  c := arr.\n'
            '  d := v.\n'
            '  if s.\n'
            '  for i in 0..arr.\n'
            '}\n'
        )
        path = self.file('main.dyn', text)
        positions = [(1, 9), (2, 11), (3, 11), (4, 9), (5, 7), (6, 18)]
        reqs = [opened(path, text)]
        for idx, (ln, ch) in enumerate(positions, start=2):
            reqs.append(request('textDocument/completion', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': ln, 'character': ch},
            }, idx))
        responses, stderr = run_lsp(reqs)
        self.assertEqual(stderr, '')
        for idx, pos in enumerate(positions, start=2):
            labels = [item['label'] for item in next(r['result'] for r in responses if r.get('id') == idx)]
            self.assertIn('len', labels, (pos, labels))

    def test_shorthand_enum_completion_in_incomplete_contexts(self):
        cases = [
            ('incomplete case arm', 'enum Mode { Fast, Safe }\nfn f(m: Mode) {\n  case m {\n    .\n  }\n}\n', 3, 5),
            ('unclosed case block', 'enum Mode { Fast, Safe }\nfn f(m: Mode) {\n  case m {\n    .\n}\n', 3, 5),
            ('unclosed case 2nd arm', 'enum Mode { Fast, Safe }\nfn f(m: Mode) i32 {\n  case m {\n    .Fast => return 1\n    .\n}\n', 4, 5),
            ('case arm with empty arrow', 'enum Mode { Fast, Safe }\nfn f(m: Mode) {\n  case m {\n    . =>\n  }\n}\n', 3, 5),
            ('incomplete if eq', 'enum Mode { Fast, Safe }\nfn f(m: Mode) {\n  if m == .\n}\n', 2, 11),
            ('unclosed call', 'enum Mode { Fast, Safe }\nfn use_mode(m: Mode) { _ = m }\nfn f() {\n  use_mode(.\n}\n', 3, 12),
            ('unclosed struct literal', 'enum Mode { Fast, Safe }\nstruct Opt { mode: Mode }\nfn f() {\n  _ = Opt{ mode: .\n}\n', 3, 18),
        ]
        for label, text, ln, ch in cases:
            path = self.file('main.dyn', text)
            responses, stderr = run_lsp([
                opened(path, text),
                request('textDocument/completion', {
                    'textDocument': {'uri': path.as_uri()},
                    'position': {'line': ln, 'character': ch},
                }, 2),
            ])
            self.assertEqual(stderr, '')
            labels = [item['label'] for item in next(r['result'] for r in responses if r.get('id') == 2)]
            self.assertIn('Fast', labels, (label, labels))
            self.assertIn('Safe', labels, (label, labels))

    def test_inlay_hint_signature_params_doc_hover_rename_guard_and_links(self):
        self.file('helper/helper.dyn', '// Adds two integers.\npub fn add(a: i32, b: i32) i32 {\n  return a + b\n}\n')
        text = (
            'use "./helper"\n'
            '/// Greets a caller.\n'
            'fn greet(who: []const u8, times: i32) i32 {\n'
            '  return times\n'
            '}\n'
            'fn main() i32 {\n'
            '  total := helper.add(1, 2)\n'
            '  _ = greet("hi", total)\n'
            '  return 0\n'
            '}\n'
        )
        path = self.file('main.dyn', text)
        responses, stderr = run_lsp([
            opened(path, text),
            request('textDocument/inlayHint', {
                'textDocument': {'uri': 'file:///nonexistent.dyn'},
                'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': 10, 'character': 0}},
            }, 2),
            request('textDocument/inlayHint', {
                'textDocument': {'uri': path.as_uri()},
                'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': 10, 'character': 0}},
            }, 3),
            request('textDocument/signatureHelp', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 7, 'character': 18},
            }, 4),
            request('textDocument/prepareRename', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 8, 'character': 3},
            }, 5),
            request('textDocument/hover', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 7, 'character': 8},
            }, 6),
            request('textDocument/documentLink', {
                'textDocument': {'uri': path.as_uri()},
            }, 7),
            request('textDocument/hover', {
                'textDocument': {'uri': path.as_uri()},
                'position': {'line': 6, 'character': 19},
            }, 8),
        ])
        self.assertEqual(stderr, '')
        by_id = {r['id']: r['result'] for r in responses if 'id' in r}
        self.assertEqual(by_id[2], [])
        self.assertTrue(any('i32' in h['label'] for h in by_id[3]), by_id[3])
        params_meta = by_id[4]['signatures'][0].get('parameters', [])
        self.assertEqual(len(params_meta), 2, by_id[4])
        self.assertIn('who', params_meta[0]['label'])
        self.assertIsNone(by_id[5])
        self.assertIn('Greets a caller.', by_id[6]['contents']['value'])
        self.assertEqual(len(by_id[7]), 1, by_id[7])
        self.assertTrue(by_id[7][0]['target'].endswith('helper.dyn'), by_id[7])
        self.assertIn('Adds two integers.', by_id[8]['contents']['value'])

    def test_dyn_dcf_and_lock_live_validation(self):
        valid_manifest = (
            'dependencies {\n'
            '  json {\n'
            '    git = "https://example.com/dynjson.git"\n'
            '    rev = "v1.0.0"\n'
            '    \n'
            '  }\n'
            '}\n'
        )
        invalid_manifest = (
            'dependencies {\n'
            '  BadName {\n'
            '    git = "https://example.com/a.git"\n'
            '    archive = "https://example.com/a.tar.gz"\n'
            '    dir = "../escape"\n'
            '  }\n'
            '}\n'
            'unknown_root_key = 42\n'
        )
        invalid_lock = 'version = 99\n'
        manifest_path = self.file('dyn.dcf', valid_manifest)
        lock_path = self.file('dyn.lock', invalid_lock)
        responses, stderr = run_lsp([
            opened(manifest_path, valid_manifest),
            opened(lock_path, invalid_lock),
            request('textDocument/hover', {
                'textDocument': {'uri': manifest_path.as_uri()},
                'position': {'line': 2, 'character': 5},
            }, 2),
            request('textDocument/completion', {
                'textDocument': {'uri': manifest_path.as_uri()},
                'position': {'line': 4, 'character': 4},
            }, 3),
            request('textDocument/completion', {
                'textDocument': {'uri': manifest_path.as_uri()},
                'position': {'line': 0, 'character': 0},
            }, 4),
            request('textDocument/didChange', {
                'textDocument': {'uri': manifest_path.as_uri(), 'version': 2},
                'contentChanges': [{'text': invalid_manifest}],
            }),
        ])
        self.assertEqual(stderr, '')
        by_id = {r['id']: r['result'] for r in responses if 'id' in r}
        self.assertIn('git repository', by_id[2]['contents']['value'])
        dep_labels = {item['label'] for item in by_id[3]}
        self.assertTrue({'git', 'rev', 'archive', 'sha256', 'dir'} <= dep_labels, dep_labels)
        root_labels = {item['label'] for item in by_id[4]}
        self.assertIn('dependencies', root_labels)
        manifest_diags = [r['params']['diagnostics'] for r in responses
                          if r.get('method') == 'textDocument/publishDiagnostics'
                          and r['params']['uri'] == manifest_path.as_uri()]
        self.assertEqual(manifest_diags[0], [], manifest_diags)
        latest = manifest_diags[-1]
        msgs = '\n'.join(d['message'] for d in latest)
        self.assertIn('unknown_root_key', msgs)
        self.assertIn('BadName', msgs)
        self.assertIn('git or archive', msgs)
        self.assertIn('relative path', msgs)
        lock_diags = diagnostics(responses, lock_path)
        self.assertTrue(lock_diags, lock_diags)
        self.assertEqual(lock_diags[0]['source'], 'dyn-dcf')

    def test_workspace_manifest_above_src_hover_definition_and_completion(self):
        self.file('dyn.dcf', '// workspace manifest\n')
        ffi_path = self.file('src/ffi.dyn', '#file(raw)\nextern fn handoff_run "dna_handoff_run"()\n')
        main_text = (
            'struct Boxed { value: i32 }\n'
            'fn main() i32 {\n'
            '  handoff_run()\n'
            '  b := Boxed{ value: 7 }\n'
            '  return b.value\n'
            '}\n'
        )
        main_path = self.file('src/main.dyn', main_text)
        shared_path = self.file('shared/shared.dyn', 'pub fn answer() i32 { return 42 }\n')
        driver_text = 'use shared "../shared"\nuse ""\npub fn run() i32 { return shared.answer() }\n'
        driver_path = self.file('driver/driver.dyn', driver_text)
        responses, stderr = run_lsp([
            opened(main_path, main_text),
            request('textDocument/hover', {
                'textDocument': {'uri': main_path.as_uri()},
                'position': {'line': 2, 'character': 4},
            }, 2),
            request('textDocument/definition', {
                'textDocument': {'uri': main_path.as_uri()},
                'position': {'line': 2, 'character': 4},
            }, 3),
            request('textDocument/completion', {
                'textDocument': {'uri': main_path.as_uri()},
                'position': {'line': 4, 'character': 11},
            }, 4),
            opened(driver_path, driver_text),
            request('textDocument/definition', {
                'textDocument': {'uri': driver_path.as_uri()},
                'position': {'line': 2, 'character': 34},
            }, 5),
            request('textDocument/completion', {
                'textDocument': {'uri': driver_path.as_uri()},
                'position': {'line': 1, 'character': 5},
            }, 6),
        ])
        self.assertEqual(stderr, '')
        by_id = {r['id']: r['result'] for r in responses if 'id' in r}
        self.assertIsNotNone(by_id[2])
        self.assertIn('extern fn handoff_run()', by_id[2]['contents']['value'])
        self.assertEqual(by_id[3]['uri'], ffi_path.as_uri())
        self.assertEqual(by_id[3]['range']['start']['line'], 1)
        field_labels = {item['label'] for item in by_id[4]}
        self.assertIn('value', field_labels, field_labels)
        self.assertEqual(by_id[5]['uri'], shared_path.as_uri())
        import_labels = {item['label'] for item in by_id[6]}
        self.assertIn('..', import_labels, import_labels)


if __name__ == '__main__':
    unittest.main()
