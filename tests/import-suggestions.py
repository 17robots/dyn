#!/usr/bin/env python3
"""Ergonomic import discovery: wrong-layer and short-name `use` suggestions,
missing-import auto-fixes on qualified calls/types, `dyn docs <short-name>`,
and LSP `use "..."` SDK module completion + quick fixes."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())


def run(*args):
    return subprocess.run([DYN, *args], capture_output=True, text=True, timeout=60)


def lsp_exchange(requests):
    payload = b''
    for req in requests:
        body = json.dumps(req).encode('utf-8')
        payload += f'Content-Length: {len(body)}\r\n\r\n'.encode('ascii') + body
    proc = subprocess.run([DYN, 'lsp'], input=payload, capture_output=True, timeout=30)
    assert proc.returncode == 0, proc.stderr.decode(errors='replace')
    out = proc.stdout
    messages = []
    pos = 0
    while pos < len(out):
        header_end = out.find(b'\r\n\r\n', pos)
        if header_end < 0:
            break
        headers = out[pos:header_end].decode('ascii')
        length = 0
        for line in headers.split('\r\n'):
            if line.lower().startswith('content-length:'):
                length = int(line.split(':', 1)[1].strip())
        body_start = header_end + 4
        body = out[body_start:body_start + length]
        messages.append(json.loads(body.decode('utf-8')))
        pos = body_start + length
    return messages


with tempfile.TemporaryDirectory(prefix='dyn-import-suggestions-') as temporary:
    base = Path(temporary)

    # 1. Wrong-layer & short-name `use` imports get exact auto-fixes.
    for idx, (bad, good) in enumerate((
        ('std/json', 'heap/encoding/json'),
        ('core/crypto/pem', 'heap/crypto/pem'),
        ('array', 'heap/container/array'),
    )):
        one = base / f'wrong_{idx}'
        one.mkdir()
        (one / 'main.dyn').write_text(f'use "{bad}"\nfn main() {{}}\n')
        chk = run('check', str(one))
        assert chk.returncode != 0
        assert f"did you mean '{good}'?" in chk.stderr, (bad, chk.stderr)
        assert f"fix: replace '{bad}' with '{good}'" in chk.stderr, (bad, chk.stderr)
    wrong = base / 'wrong'
    wrong.mkdir()
    (wrong / 'main.dyn').write_text(
        'use "std/json"\n'
        'use "core/crypto/pem"\n'
        'use "array"\n'
        'fn main() {\n'
        '  _ = json.is_missing\n'
        '  _ = pem.decode\n'
        '  _ = array.make<i32>\n'
        '}\n'
    )
    fx = run('fix', str(wrong))
    assert fx.returncode == 0, fx.stdout + fx.stderr
    fixed_wrong = (wrong / 'main.dyn').read_text()
    assert 'use "heap/encoding/json"\n' in fixed_wrong, fixed_wrong
    assert 'use "heap/crypto/pem"\n' in fixed_wrong, fixed_wrong
    assert 'use "heap/container/array"\n' in fixed_wrong, fixed_wrong

    # 2. Fuzzy typos show suggestion (not auto-applied by `dyn fix`).
    for idx, (bad, good) in enumerate((
        ('heap/mme', 'heap/mem'),
        ('std/jsno', 'heap/encoding/json'),
    )):
        typo = base / f'typo_{idx}'
        typo.mkdir()
        (typo / 'main.dyn').write_text(f'use "{bad}"\nfn main() {{}}\n')
        chk_typo = run('check', str(typo))
        assert f"did you mean '{good}'?" in chk_typo.stderr, (bad, chk_typo.stderr)
        assert f"suggestion: replace '{bad}' with '{good}'" in chk_typo.stderr, (bad, chk_typo.stderr)
        fx_typo = run('fix', str(typo))
        assert '0 fixes applied' in fx_typo.stdout, (bad, fx_typo.stdout)

    # 3. Missing imports on qualified calls and types (preserving #target on line 1).
    missing = base / 'missing'
    missing.mkdir()
    (missing / 'main.dyn').write_text(
        '#target(os: linux)\n'
        'fn greet(a: *mem.Arena) {\n'
        '  _ = a\n'
        '  console.println("hi")\n'
        '}\n'
        'fn main() {\n'
        '  a := mem.arena_alloc(0)\n'
        '  defer mem.arena_release(a)\n'
        '  greet(a)\n'
        '}\n'
    )
    chk_missing = run('check', str(missing))
    assert 'unknown type \'mem.Arena\'; add use "heap/mem"' in chk_missing.stderr, chk_missing.stderr
    assert 'unknown name \'console\'; add use "std/console"' in chk_missing.stderr, chk_missing.stderr
    assert 'fix: insert \'use "heap/mem"\' at 2:1' in chk_missing.stderr, chk_missing.stderr
    fx_missing = run('fix', str(missing))
    assert fx_missing.returncode == 0, fx_missing.stdout + fx_missing.stderr
    fixed_missing = (missing / 'main.dyn').read_text()
    assert fixed_missing.startswith('#target(os: linux)\n'), fixed_missing
    assert 'use "heap/mem"\n' in fixed_missing and 'use "std/console"\n' in fixed_missing, fixed_missing
    assert run('check', str(missing)).returncode == 0

    # 4. Member-based disambiguation (heap/font vs heap/ui/font) and no false positives.
    disambig = base / 'disambig'
    disambig.mkdir()
    (disambig / 'main.dyn').write_text('fn main() {\n  _ = font.open("")\n}\n')
    chk_dis = run('check', str(disambig))
    assert 'unknown name \'font\'; add use "heap/font"' in chk_dis.stderr, chk_dis.stderr

    false_pos = base / 'false_pos'
    false_pos.mkdir()
    (false_pos / 'main.dyn').write_text('fn main() {\n  _ = map.not_a_real_pub_fn()\n}\n')
    chk_fp = run('check', str(false_pos))
    assert "unknown name 'map'" in chk_fp.stderr, chk_fp.stderr
    assert 'add use' not in chk_fp.stderr, chk_fp.stderr

    local_err = base / 'local_err'
    local_err.mkdir()
    (local_err / 'main.dyn').write_text('use "my_missing_pkg"\nfn main() {}\n')
    chk_loc = run('check', str(local_err))
    assert "import 'my_missing_pkg' does not resolve inside project root" in chk_loc.stderr, chk_loc.stderr

    # 5. `dyn docs` short names and ambiguous names.
    for short, expected_frag in (('json', 'heap/encoding/json'), ('mem', 'heap/mem'), ('std/json', 'heap/encoding/json')):
        rd = run('docs', short)
        assert rd.returncode == 0, (short, rd.stdout, rd.stderr)
        assert expected_frag in rd.stdout, (short, rd.stdout[:300])
    rd_amb = run('docs', 'sys')
    assert rd_amb.returncode != 0
    assert 'matches multiple SDK modules:' in rd_amb.stderr, rd_amb.stderr
    assert 'std/os/linux/sys' in rd_amb.stderr and 'std/os/macos/sys' in rd_amb.stderr, rd_amb.stderr

    # 6. LSP `use "..."` short-name SDK module completion & quick fix title.
    lsp_dir = base / 'lsp'
    lsp_dir.mkdir()
    comp_file = lsp_dir / 'main.dyn'
    comp_text = 'use "js"\nfn main() {\n  console.println("hi")\n}\n'
    comp_file.write_text(comp_text)
    uri = comp_file.as_uri()
    msgs = lsp_exchange([
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {'rootUri': lsp_dir.as_uri(), 'capabilities': {}}},
        {'jsonrpc': '2.0', 'method': 'initialized', 'params': {}},
        {'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {
            'textDocument': {'uri': uri, 'languageId': 'dyn', 'version': 1, 'text': comp_text}
        }},
        {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/completion', 'params': {
            'textDocument': {'uri': uri}, 'position': {'line': 0, 'character': 7}
        }},
        {'jsonrpc': '2.0', 'id': 3, 'method': 'shutdown', 'params': None},
        {'jsonrpc': '2.0', 'method': 'exit', 'params': None},
    ])
    comp_resp = next(m for m in msgs if m.get('id') == 2)
    labels = [item['label'] for item in comp_resp['result']]
    assert 'heap/encoding/json' in labels, labels

print('PASS import suggestions: wrong-layer/short-name/typo use, missing-import fixes, dyn docs short names, LSP completion')
