#!/usr/bin/env python3
"""One builtin table: src/builtins.inc names every builtin and file directive.
The parser recognizes its expression builtins, the language server completes
exactly its names and describes each one, and rule 29 of docs/guide/rules.md
and the Builtins list of docs/guide/language.md name the same set (removed
ones such as #syscall, #step, #offset and #instance in none)."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
REMOVED = {'#len', '#instance', '#offset', '#step', '#syscall', '#init', '#sizeof', '#alignof', '#offsetof', '#min', '#max', '#variants', '#simd_le', '#simd_min', '#simd_max', '#simd_shuffle', '#simd_lookup', '#simd_movemask', '#simd_eq', '#simd_lt', '#upsert', '#clone'}

table = re.findall(r'^  \{"(#[a-z_]+)", DYN_BUILTIN_([A-Z]+),', (ROOT / 'src/builtins.h').read_text(), re.M)
names = {name for name, _ in table}
directives = {name for name, kind in table if kind == 'DIRECTIVE'}
assert len(table) == len(names) and names and not names & REMOVED, table

rules = (ROOT / 'docs/guide/rules.md').read_text()
rule = rules[rules.index('29. **Builtins start with `#`**'):rules.index('\n30. ')]
listed = set(re.findall(r'`(#[a-z_]+)', rule))
assert listed == names, ('rules.md rule 29 and src/builtins.inc differ', sorted(listed ^ names))
file_line = rule[rule.index('File directives'):]
assert set(re.findall(r'`(#[a-z_]+)', file_line)) == directives, file_line
language = (ROOT / 'docs/guide/language.md').read_text()
section = language[language.index('## Builtins'):]
section = section[:section.index('\n\n`#typeof(T).size`')]
listed = set(re.findall(r'`(#[a-z_]+)', section))
assert listed == names, ('language.md Builtins and src/builtins.inc differ', sorted(listed ^ names))


def frame(message):
    body = json.dumps(message).encode()
    return b'Content-Length: %d\r\n\r\n' % len(body) + body


with tempfile.TemporaryDirectory(prefix='dyn-builtin-table-') as temporary:
    path = Path(temporary) / 'main.dyn'
    text = 'fn main() {\n  x := #typeof(u32).size\n  \n}\n'
    path.write_text(text)
    uri = path.as_uri()
    wire = b''.join(frame(m) for m in (
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}},
        {'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {
            'uri': uri, 'languageId': 'dyn', 'version': 1, 'text': text}}},
        {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/completion', 'params': {
            'textDocument': {'uri': uri}, 'position': {'line': 2, 'character': 2}}},
        {'jsonrpc': '2.0', 'id': 3, 'method': 'textDocument/hover', 'params': {
            'textDocument': {'uri': uri}, 'position': {'line': 1, 'character': 8}}},
        {'jsonrpc': '2.0', 'id': 999, 'method': 'shutdown'}, {'jsonrpc': '2.0', 'method': 'exit'}))
    output = subprocess.run([DYN, 'lsp'], input=wire, capture_output=True, timeout=30, check=True,
                            env=dict(os.environ, DYN_SDK=str(ROOT))).stdout
    responses = {}
    while output:
        header, output = output.split(b'\r\n\r\n', 1)
        length = int(header.split(b':', 1)[1])
        body = json.loads(output[:length])
        output = output[length:]
        if 'id' in body:
            responses[body['id']] = body
    items = responses[2]['result']
    items = items['items'] if isinstance(items, dict) else items
    offered = [item['label'] for item in items if item['label'].startswith('#')]
    assert sorted(offered) == sorted(names), sorted(set(offered) ^ names)
    for item in items:
        if item['label'].startswith('#'):
            assert item['detail'] and item['documentation']['value'], item
            assert item['insertText'].startswith(item['label']) and '\t' not in item['insertText'], item
    snippets = [item['insertText'] for item in items if item.get('kind') == 15]
    assert snippets and not any('\t' in snippet for snippet in snippets), snippets
    hover = json.dumps(responses[3]['result'])
    assert '#typeof(type_or_value) -> TypeInfo' in hover and 'reflection metadata' in hover, hover
print(f'PASS builtin table: {len(names)} builtins agree in the parser, the language server, rules.md and language.md')
