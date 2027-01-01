#!/usr/bin/env python3
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())

with tempfile.TemporaryDirectory(prefix='dyn-query-rename-') as td:
    tmp = Path(td)
    cache_dir = tmp / 'cache'
    env = dict(os.environ, DYN_CACHE_DIR=str(cache_dir))

    proj = tmp / 'proj'
    proj.mkdir()
    (proj / 'util.dyn').write_text(
        '// Adds one to x.\n'
        'pub fn compute(x: i64) i64 {\n'
        '  return x + 1\n'
        '}\n\n'
        'pub struct Item {\n'
        '  value: i64\n'
        '}\n'
    )
    (proj / 'main.dyn').write_text(
        'fn main() {\n'
        '  it := Item{ value: compute(41) }\n'
        '  // comment mentioning compute and Item should stay untouched\n'
        '  s := "compute Item"\n'
        '  _ = it.value\n'
        '  _ = s\n'
        '}\n'
    )
    (proj / 'main_test.dyn').write_text(
        'fn test_compute() {\n'
        '  it := Item{ value: compute(10) }\n'
        '  if it.value != 11 { #panic("unexpected") }\n'
        '}\n'
    )

    def run_query(*args):
        r = subprocess.run([DYN, 'query', *args, str(proj)],
                           cwd=ROOT, env=env, capture_output=True, text=True, check=True, timeout=60)
        return json.loads(r.stdout)

    # 1. `dyn query --symbol compute --body` emits source + sig_hash + body_hash.
    q1 = run_query('--symbol', 'compute', '--body')
    syms = [s for s in q1['symbols'] if s['kind'] == 'function' and s['name'] == 'compute']
    assert len(syms) == 1, syms
    s1 = syms[0]
    assert 'sig_hash' in s1 and len(s1['sig_hash']) == 16, s1
    assert 'body_hash' in s1 and len(s1['body_hash']) == 16, s1
    assert '// Adds one to x.' in s1['source'], s1['source']
    assert 'return x + 1' in s1['source'], s1['source']
    assert s1['end_line'] >= s1['line'], s1

    # Persistent index cache populated and reused on second identical query.
    index_files = list((cache_dir / 'index').glob('*.json'))
    assert len(index_files) >= 1, 'expected persistent query cache file in index/'
    q1_cached = run_query('--symbol', 'compute', '--body')
    assert q1_cached == q1

    # 2. Comment + whitespace edit keeps BOTH sig_hash and body_hash unchanged.
    (proj / 'util.dyn').write_text(
        '// Updated doc comment!\n'
        'pub fn compute(x: i64) i64 {\n'
        '  // inline comment\n'
        '  return   x + 1\n'
        '}\n\n'
        'pub struct Item {\n'
        '  value: i64\n'
        '}\n'
    )
    q2 = run_query('--symbol', 'compute', '--body')
    s2 = [s for s in q2['symbols'] if s['kind'] == 'function' and s['name'] == 'compute'][0]
    assert s2['sig_hash'] == s1['sig_hash'], (s2['sig_hash'], s1['sig_hash'])
    assert s2['body_hash'] == s1['body_hash'], (s2['body_hash'], s1['body_hash'])
    assert '// Updated doc comment!' in s2['source']

    # 3. Body-only edit keeps sig_hash identical while changing body_hash.
    (proj / 'util.dyn').write_text(
        '// Updated doc comment!\n'
        'pub fn compute(x: i64) i64 {\n'
        '  return x + 2 - 1\n'
        '}\n\n'
        'pub struct Item {\n'
        '  value: i64\n'
        '}\n'
    )
    q3 = run_query('--symbol', 'compute', '--body')
    s3 = [s for s in q3['symbols'] if s['kind'] == 'function' and s['name'] == 'compute'][0]
    assert s3['sig_hash'] == s1['sig_hash'], 'sig_hash should stay stable on body-only edit'
    assert s3['body_hash'] != s1['body_hash'], 'body_hash should change on body edit'

    # 4. Signature edit changes sig_hash.
    (proj / 'util.dyn').write_text(
        'pub fn compute(val: i64) i64 {\n'
        '  return val + 1\n'
        '}\n\n'
        'pub struct Item {\n'
        '  value: i64\n'
        '}\n'
    )
    q4 = run_query('--symbol', 'compute', '--body')
    s4 = [s for s in q4['symbols'] if s['kind'] == 'function' and s['name'] == 'compute'][0]
    assert s4['sig_hash'] != s1['sig_hash'], 'sig_hash should change when signature changes'

    # 5. `dyn rename --dry-run` does not modify files.
    before_util = (proj / 'util.dyn').read_text()
    dry = subprocess.run([DYN, 'rename', 'compute', 'calculate', str(proj), '--dry-run'],
                         cwd=ROOT, env=env, capture_output=True, text=True, check=True, timeout=60)
    assert 'would rename' in dry.stdout, dry.stdout
    assert (proj / 'util.dyn').read_text() == before_util

    # 6. `dyn rename` renames function across util.dyn, main.dyn, main_test.dyn without touching comments/strings.
    ren = subprocess.run([DYN, 'rename', 'compute', 'calculate', str(proj)],
                         cwd=ROOT, env=env, capture_output=True, text=True, check=True, timeout=60)
    assert 'renamed' in ren.stdout, ren.stdout
    assert 'pub fn calculate(' in (proj / 'util.dyn').read_text()
    main_txt = (proj / 'main.dyn').read_text()
    assert 'calculate(41)' in main_txt
    assert '// comment mentioning compute and Item' in main_txt
    assert '"compute Item"' in main_txt
    assert 'calculate(10)' in (proj / 'main_test.dyn').read_text()
    subprocess.run([DYN, 'check', str(proj)], cwd=ROOT, env=env, check=True, timeout=60)
    subprocess.run([DYN, 'test', str(proj)], cwd=ROOT, env=env, check=True, timeout=60)

    # 7. `dyn rename` renames struct across files cleanly.
    subprocess.run([DYN, 'rename', 'Item', 'Record', str(proj)],
                   cwd=ROOT, env=env, check=True, timeout=60)
    assert 'pub struct Record' in (proj / 'util.dyn').read_text()
    assert 'Record{' in (proj / 'main.dyn').read_text() or 'Record {' in (proj / 'main.dyn').read_text()
    assert 'Record{' in (proj / 'main_test.dyn').read_text() or 'Record {' in (proj / 'main_test.dyn').read_text()
    assert '"compute Item"' in (proj / 'main.dyn').read_text()
    subprocess.run([DYN, 'check', str(proj)], cwd=ROOT, env=env, check=True, timeout=60)
    subprocess.run([DYN, 'test', str(proj)], cwd=ROOT, env=env, check=True, timeout=60)

    # 8. Reject invalid identifier and name collision.
    bad_kw = subprocess.run([DYN, 'rename', 'calculate', 'fn', str(proj)],
                            cwd=ROOT, env=env, capture_output=True, text=True, timeout=30)
    assert bad_kw.returncode == 2, bad_kw.stderr
    bad_col = subprocess.run([DYN, 'rename', 'calculate', 'main', str(proj)],
                             cwd=ROOT, env=env, capture_output=True, text=True, timeout=30)
    assert bad_col.returncode == 1, bad_col.stderr

print('query-and-rename OK')
