#!/usr/bin/env python3
"""One list of # builtins: the language server's completion offers exactly
the names of src/builtins.inc, its hover describes each, and rule 29 of
docs/guide/rules.md and the Builtins list of docs/guide/language.md name the
same set (removed ones such as #syscall, #offset and #instance in none)."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

table = re.findall(r'^  \{"(#\w+)",', (ROOT / 'src/builtins.inc').read_text(), re.M)
rules = (ROOT / 'docs/guide/rules.md').read_text()
rule = rules[rules.index('29. **Builtins start with `#`**'):rules.index('30. **')]
language = (ROOT / 'docs/guide/language.md').read_text()
section = language[language.index('## Builtins'):]
section = section[:section.index('\n\n`#sizeof(T)`')]
assert set(re.findall(r'`(#\w+)', rule)) == set(table), (sorted(set(re.findall(r'`(#\w+)', rule)) ^ set(table)))
assert set(re.findall(r'`(#\w+)', section)) == set(table), (sorted(set(re.findall(r'`(#\w+)', section)) ^ set(table)))
assert not {'#syscall', '#offset', '#instance', '#len'} & set(table)


def message(body):
    data = json.dumps(body).encode()
    return b'Content-Length: %d\r\n\r\n' % len(data) + data


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / 'main.dyn'
    text = 'fn main() {\n  x := #sizeof(u32)\n  \n}\n'
    path.write_text(text)
    uri = path.as_uri()
    wire = b''.join(message(m) for m in [
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}},
        {'jsonrpc': '2.0', 'method': 'textDocument/didOpen',
         'params': {'textDocument': {'uri': uri, 'languageId': 'dyn', 'version': 1, 'text': text}}},
        {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/completion',
         'params': {'textDocument': {'uri': uri}, 'position': {'line': 2, 'character': 2}}},
        {'jsonrpc': '2.0', 'id': 3, 'method': 'textDocument/hover',
         'params': {'textDocument': {'uri': uri}, 'position': {'line': 1, 'character': 8}}},
        {'jsonrpc': '2.0', 'id': 999, 'method': 'shutdown'},
        {'jsonrpc': '2.0', 'method': 'exit'}])
    out = subprocess.run([DYN, 'lsp'], input=wire, capture_output=True, timeout=30,
                         env=dict(os.environ, DYN_SDK=str(ROOT))).stdout
    responses = {}
    while out:
        header, out = out.split(b'\r\n\r\n', 1)
        length = int(header.split(b':', 1)[1])
        body = json.loads(out[:length])
        out = out[length:]
        if 'id' in body:
            responses[body['id']] = body
    items = responses[2]['result']
    items = items['items'] if isinstance(items, dict) else items
    offered = [item['label'] for item in items if item['label'].startswith('#')]
    assert sorted(offered) == sorted(table), sorted(set(offered) ^ set(table))
    for item in items:
        if item['label'].startswith('#'):
            assert item['detail'] and item['documentation']['value'] and item['insertText'].startswith(item['label'])
    hover = json.dumps(responses[3]['result'])
    assert '#sizeof(type_or_value) -> usize' in hover and 'size in bytes' in hover, hover
print(f'PASS builtin table: {len(table)} builtins in completion, hover, rules.md and language.md')
