#!/usr/bin/env python3
"""Regression tests for LSP navigation, rename, completion, actions, and protocol."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

DYN = str(Path(os.environ.get('DYN', 'build/dyn-release' + ('.exe' if os.name == 'nt' else ''))).resolve())


def run_raw(messages, expect_rc=0):
    wire = b''
    for m in messages:
        body = json.dumps(m).encode()
        wire += b'Content-Length: %d\r\n\r\n' % len(body) + body
    proc = subprocess.run([DYN, 'lsp'], input=wire, capture_output=True, timeout=30)
    if proc.returncode != expect_rc:
        raise AssertionError(
            f'{DYN} lsp exited {proc.returncode} (expected {expect_rc}): '
            f'{proc.stderr.decode(errors="replace")}'
        )
    out = proc.stdout
    responses = []
    while out:
        header, out = out.split(b'\r\n\r\n', 1)
        size = int(header.split(b':', 1)[1])
        responses.append(json.loads(out[:size]))
        out = out[size:]
    return responses


def run(messages, root, use_workspace_folders=False):
    init_params = {'capabilities': {'general': {'positionEncodings': ['utf-16']}}}
    if use_workspace_folders:
        init_params['workspaceFolders'] = [{'uri': root.as_uri(), 'name': 'root'}]
    else:
        init_params['rootUri'] = root.as_uri()
    full = [
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': init_params},
        {'jsonrpc': '2.0', 'method': 'initialized', 'params': {}},
        *messages,
        {'jsonrpc': '2.0', 'id': 999, 'method': 'shutdown', 'params': None},
        {'jsonrpc': '2.0', 'method': 'exit', 'params': None},
    ]
    return run_raw(full, expect_rc=0)


def msg(method, params, ident=None):
    res = {'jsonrpc': '2.0', 'method': method, 'params': params}
    if ident is not None:
        res['id'] = ident
    return res


class LspRegressions(unittest.TestCase):
    def test_local_not_hijacked_by_top_level_symbol(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            main = root / 'main.dyn'
            src = (
                'fn item() i32 { return 7 }\n'
                'fn main() {\n'
                '  item: bool = true\n'
                '  if item { _ = 1 }\n'
                '}\n'
            )
            main.write_text(src)
            doc = {'uri': main.as_uri()}
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                msg('textDocument/hover', {'textDocument': doc, 'position': {'line': 3, 'character': 6}}, 2),
                msg('textDocument/definition', {'textDocument': doc, 'position': {'line': 3, 'character': 6}}, 3),
            ], root)
            by_id = {r['id']: r for r in responses if 'id' in r}
            hover = by_id[2]['result']['contents']['value']
            self.assertIn('bool', hover)
            self.assertNotIn('fn item()', hover)
            self.assertEqual(by_id[3]['result']['range']['start']['line'], 2)

    def test_rename_struct_enum_and_struct_literal_field(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            main = root / 'main.dyn'
            src = (
                'struct Point {\n'
                '  x: i32,\n'
                '  y: i32,\n'
                '}\n'
                'enum Color {\n'
                '  Red,\n'
                '  Blue,\n'
                '}\n'
                'fn make(p: Point, c: Color) i32 {\n'
                '  q := Point{ x: p.x, y: p.y }\n'
                '  if c == Color.Red { return q.x }\n'
                '  return q.y\n'
                '}\n'
            )
            main.write_text(src)
            doc = {'uri': main.as_uri()}
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                # Rename struct Point
                msg('textDocument/rename', {'textDocument': doc, 'position': {'line': 0, 'character': 8}, 'newName': 'Vec2'}, 2),
                # Rename field x
                msg('textDocument/rename', {'textDocument': doc, 'position': {'line': 1, 'character': 2}, 'newName': 'px'}, 3),
                # Rename enum Color
                msg('textDocument/rename', {'textDocument': doc, 'position': {'line': 4, 'character': 6}, 'newName': 'Hue'}, 4),
                # Reject keyword rename
                msg('textDocument/rename', {'textDocument': doc, 'position': {'line': 0, 'character': 8}, 'newName': 'fn'}, 5),
                # Reject missing newName (must not fall through to references)
                msg('textDocument/rename', {'textDocument': doc, 'position': {'line': 0, 'character': 8}}, 6),
                # Reject prepareRename on numeric literal
                msg('textDocument/prepareRename', {'textDocument': doc, 'position': {'line': 9, 'character': 1}}, 7),
            ], root)
            by_id = {r['id']: r for r in responses if 'id' in r}
            point_edits = by_id[2]['result']['changes'][main.as_uri()]
            point_lines = sorted(e['range']['start']['line'] for e in point_edits)
            self.assertEqual(point_lines, [0, 8, 9], point_edits)

            field_edits = by_id[3]['result']['changes'][main.as_uri()]
            field_lines = sorted(e['range']['start']['line'] for e in field_edits)
            # decl line 1, struct literal x: (line 9), p.x (line 9), q.x (line 10)
            self.assertEqual(field_lines, [1, 9, 9, 10], field_edits)

            color_edits = by_id[4]['result']['changes'][main.as_uri()]
            color_lines = sorted(e['range']['start']['line'] for e in color_edits)
            self.assertEqual(color_lines, [4, 8, 10], color_edits)

            self.assertIn('error', by_id[5])
            self.assertEqual(by_id[5]['error']['code'], -32602)
            self.assertIn('error', by_id[6])
            self.assertEqual(by_id[6]['error']['code'], -32602)

    def test_prepare_rename_rejects_numbers_and_manifest(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            main = root / 'main.dyn'
            dcf = root / 'dyn.dcf'
            src = 'fn main() {\n  n := 42\n  _ = n\n}\n'
            dcf_src = 'package = "demo"\n'
            main.write_text(src)
            dcf.write_text(dcf_src)
            doc = {'uri': main.as_uri()}
            dcf_doc = {'uri': dcf.as_uri()}
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                msg('textDocument/didOpen', {'textDocument': dict(dcf_doc, languageId='dyn', version=1, text=dcf_src)}),
                msg('textDocument/prepareRename', {'textDocument': doc, 'position': {'line': 1, 'character': 8}}, 2),
                msg('textDocument/prepareRename', {'textDocument': dcf_doc, 'position': {'line': 0, 'character': 2}}, 3),
            ], root)
            by_id = {r['id']: r for r in responses if 'id' in r}
            self.assertIsNone(by_id[2]['result'])
            self.assertIsNone(by_id[3]['result'])

    def test_test_file_semantic_hover_and_definition(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            lib = root / 'lib.dyn'
            test_file = root / 'lib_test.dyn'
            lib.write_text('fn double(v: i32) i32 { return v * 2 }\n')
            tsrc = 'fn test_double() {\n  ans := double(21)\n  if ans != 42 { #panic("bad") }\n}\n'
            test_file.write_text(tsrc)
            doc = {'uri': test_file.as_uri()}
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=tsrc)}),
                msg('textDocument/hover', {'textDocument': doc, 'position': {'line': 1, 'character': 11}}, 2),
                msg('textDocument/definition', {'textDocument': doc, 'position': {'line': 1, 'character': 11}}, 3),
            ], root)
            by_id = {r['id']: r for r in responses if 'id' in r}
            self.assertIn('fn double', by_id[2]['result']['contents']['value'])
            self.assertEqual(by_id[3]['result']['uri'], lib.as_uri())

    def test_hash_builtin_completion_uses_text_edit(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            main = root / 'main.dyn'
            src = 'fn main() {\n  #\n}\n'
            main.write_text(src)
            doc = {'uri': main.as_uri()}
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                msg('textDocument/completion', {'textDocument': doc, 'position': {'line': 1, 'character': 3}}, 2),
            ], root)
            by_id = {r['id']: r for r in responses if 'id' in r}
            items = by_id[2]['result']
            self.assertTrue(items)
            self.assertTrue(all(i['label'].startswith('#') for i in items), items[:5])
            cast_item = next(i for i in items if i['label'] == '#cast')
            self.assertIn('textEdit', cast_item)
            self.assertEqual(cast_item['textEdit']['range']['start']['character'], 2)
            self.assertEqual(cast_item['textEdit']['range']['end']['character'], 3)
            self.assertTrue(cast_item['textEdit']['newText'].startswith('#cast'))

    def test_imported_signature_help_and_qualified_struct_no_unused_use(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            geom = root / 'geom'
            geom.mkdir()
            (geom / 'geom.dyn').write_text(
                'pub struct Point { pub x: i32, pub y: i32 }\n'
                'pub fn combine(a: i32, f: fn(i32, i32) i32, b: i32) i32 {\n'
                '  return f(a, b)\n'
                '}\n'
            )
            main = root / 'main.dyn'
            src = (
                'use "./geom"\n'
                'fn add2(a: i32, b: i32) i32 { return a + b }\n'
                'fn main() {\n'
                '  p := geom.Point{ x: 1, y: 2 }\n'
                '  _ = geom.combine(p.x, add2, p.y)\n'
                '}\n'
            )
            main.write_text(src)
            doc = {'uri': main.as_uri()}
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                msg('textDocument/signatureHelp', {'textDocument': doc, 'position': {'line': 4, 'character': 25}}, 2),
            ], root)
            by_id = {r['id']: r for r in responses if 'id' in r}
            sig = by_id[2]['result']['signatures'][0]
            self.assertIn('combine', sig['label'])
            # Must split all 3 params cleanly even with nested fn(i32, i32) i32
            self.assertEqual(len(sig['parameters']), 3, sig)
            # No false unused-use warning for geom.Point{...}
            diags = [
                d for r in responses if r.get('method') == 'textDocument/publishDiagnostics'
                for d in r['params']['diagnostics']
            ]
            self.assertFalse(any(d.get('code') == 'unused-use' for d in diags), diags)

    def test_code_action_alphabetical_keys_and_did_change_null_range(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            main = root / 'main.dyn'
            other = root / 'other.dyn'
            src = 'use "std/console"\nfn main() {}\n'
            other_src = 'fn helper() {}\n'
            main.write_text(src)
            other.write_text(other_src)
            doc = {'uri': main.as_uri()}
            # Put context (with another URI in relatedInformation) BEFORE textDocument!
            action_params = {
                'context': {'diagnostics': [{'code': 'unused-use', 'message': 'unused import', 'relatedInformation': [{'location': {'uri': other.as_uri()}}]}]},
                'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': 0, 'character': 17}},
                'textDocument': doc,
            }
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                msg('textDocument/codeAction', action_params, 2),
                msg('textDocument/didChange', {'textDocument': dict(doc, version=2), 'contentChanges': [{'range': None, 'text': 'fn main() {}\n'}]}),
                msg('textDocument/formatting', {'textDocument': doc, 'options': {'tabSize': 2, 'insertSpaces': True}}, 3),
            ], root)
            by_id = {r['id']: r for r in responses if 'id' in r}
            actions = by_id[2]['result']
            self.assertTrue(actions, actions)
            self.assertIn(main.as_uri(), actions[0]['edit']['changes'])
            self.assertNotIn(other.as_uri(), actions[0]['edit']['changes'])
            self.assertIsInstance(by_id[3]['result'], list)

    def test_call_hierarchy_valid_json_with_closures_and_shutdown_lifecycle(self):
        with tempfile.TemporaryDirectory(prefix='dyn-lsp-reg-') as td:
            root = Path(td).resolve()
            main = root / 'main.dyn'
            src = (
                'fn leaf(x: i32) i32 { return x + 1 }\n'
                'fn main() {\n'
                '  f := fn(a: i32) i32 { return leaf(a) }\n'
                '  _ = f(leaf(1))\n'
                '}\n'
            )
            main.write_text(src)
            doc = {'uri': main.as_uri()}
            responses = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                msg('textDocument/prepareCallHierarchy', {'textDocument': doc, 'position': {'line': 0, 'character': 4}}, 2),
            ], root, use_workspace_folders=True)
            by_id = {r['id']: r for r in responses if 'id' in r}
            item = by_id[2]['result'][0]
            # Verify incomingCalls produces valid JSON (no malformed {"from":,...})
            responses2 = run([
                msg('textDocument/didOpen', {'textDocument': dict(doc, languageId='dyn', version=1, text=src)}),
                msg('callHierarchy/incomingCalls', {'item': item}, 3),
            ], root)
            by_id2 = {r['id']: r for r in responses2 if 'id' in r}
            self.assertIsInstance(by_id2[3]['result'], list)
            self.assertTrue(all('from' in c for c in by_id2[3]['result']))

            # Request after shutdown must return -32600
            shutdown_res = run_raw([
                {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {'rootUri': root.as_uri(), 'capabilities': {}}},
                {'jsonrpc': '2.0', 'id': 2, 'method': 'shutdown', 'params': None},
                {'jsonrpc': '2.0', 'id': 3, 'method': 'workspace/symbol', 'params': {'query': ''}},
                {'jsonrpc': '2.0', 'method': 'exit', 'params': None},
            ], expect_rc=0)
            s_by_id = {r['id']: r for r in shutdown_res if 'id' in r}
            self.assertEqual(s_by_id[3]['error']['code'], -32600)

            # Exit without shutdown must return exit code 1
            run_raw([
                {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {'rootUri': root.as_uri(), 'capabilities': {}}},
                {'jsonrpc': '2.0', 'method': 'exit', 'params': None},
            ], expect_rc=1)


if __name__ == '__main__':
    unittest.main()
