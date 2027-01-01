#!/usr/bin/env python3
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())

with tempfile.TemporaryDirectory(prefix='dyn-inc-test-cache-') as td:
    tmp = Path(td)
    cache_dir = tmp / 'shared_cache'
    env = dict(os.environ, DYN_CACHE_DIR=str(cache_dir))

    ws1 = tmp / 'agent_ws_1'
    ws1.mkdir()
    (ws1 / 'math.dyn').write_text(
        'pub fn helper_a(x: i64) i64 {\n'
        '  return x + 1\n'
        '}\n\n'
        'pub fn helper_b(x: i64) i64 {\n'
        '  return x * 2\n'
        '}\n'
    )
    (ws1 / 'math_test.dyn').write_text(
        'fn test_a() {\n'
        '  if helper_a(41) != 42 { #panic("a") }\n'
        '}\n\n'
        'fn test_b() {\n'
        '  if helper_b(21) != 42 { #panic("b") }\n'
        '}\n'
    )

    def run_test(proj, *args, extra_env=None, expected_rc=0):
        e = dict(env, **(extra_env or {}))
        r = subprocess.run([DYN, 'test', *args, str(proj)],
                           cwd=ROOT, env=e, capture_output=True, text=True, timeout=120)
        assert r.returncode == expected_rc, f'rc={r.returncode}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}'
        return r

    # 1. Cold run executes both tests and records their closure_hash passes.
    r1 = run_test(ws1, '--cached')
    assert re.search(r'PASS test_a \(\d+ms\)', r1.stdout), r1.stdout
    assert re.search(r'PASS test_b \(\d+ms\)', r1.stdout), r1.stdout

    # 2. Second run hits 100% cache (skips build + execution).
    r2 = run_test(ws1, '--cached')
    assert 'PASS test_a (cached)' in r2.stdout, r2.stdout
    assert 'PASS test_b (cached)' in r2.stdout, r2.stdout
    assert '2 cached' in r2.stdout, r2.stdout

    # 3. Comment + whitespace edit keeps closure hashes identical -> still 100% cached!
    (ws1 / 'math.dyn').write_text(
        '// Comment added by docs pass\n'
        'pub fn helper_a(x: i64) i64 {\n'
        '  return   x + 1\n'
        '}\n\n'
        'pub fn helper_b(x: i64) i64 {\n'
        '  return x * 2\n'
        '}\n'
    )
    r3 = run_test(ws1, '--cached')
    assert 'PASS test_a (cached)' in r3.stdout, r3.stdout
    assert 'PASS test_b (cached)' in r3.stdout, r3.stdout

    # 4. Edit helper_a ONLY -> test_a re-runs while test_b stays cached!
    (ws1 / 'math.dyn').write_text(
        'pub fn helper_a(x: i64) i64 {\n'
        '  return x + 2 - 1\n'
        '}\n\n'
        'pub fn helper_b(x: i64) i64 {\n'
        '  return x * 2\n'
        '}\n'
    )
    r4 = run_test(ws1, '--cached')
    assert re.search(r'PASS test_a \(\d+ms\)', r4.stdout), r4.stdout
    assert 'PASS test_b (cached)' in r4.stdout, r4.stdout

    # 5. Cross-workspace cache sharing: separate checkout dir `ws2` gets 100% cache hit from `ws1`!
    ws2 = tmp / 'agent_ws_2'
    shutil.copytree(ws1, ws2)
    r5 = run_test(ws2, extra_env={'DYN_TEST_CACHE': '1'})
    assert 'PASS test_a (cached)' in r5.stdout, r5.stdout
    assert 'PASS test_b (cached)' in r5.stdout, r5.stdout

    # 6. `--no-cache` bypasses even when DYN_TEST_CACHE=1.
    r6 = run_test(ws2, '--no-cache', extra_env={'DYN_TEST_CACHE': '1'})
    assert re.search(r'PASS test_a \(\d+ms\)', r6.stdout), r6.stdout
    assert re.search(r'PASS test_b \(\d+ms\)', r6.stdout), r6.stdout

    # 7. Failures are never cached.
    (ws2 / 'math.dyn').write_text(
        'pub fn helper_a(x: i64) i64 {\n'
        '  return x + 999\n'
        '}\n\n'
        'pub fn helper_b(x: i64) i64 {\n'
        '  return x * 2\n'
        '}\n'
    )
    rf1 = run_test(ws2, '--cached', expected_rc=1)
    assert 'FAIL test_a' in rf1.stdout and 'PASS test_b (cached)' in rf1.stdout, rf1.stdout
    rf2 = run_test(ws2, '--cached', expected_rc=1)
    assert 'FAIL test_a' in rf2.stdout, rf2.stdout

    # 8. Shared FnCache across separate release workspaces shares the same .dynfn bucket.
    b1 = tmp / 'rel_ws1'
    b2 = tmp / 'rel_ws2'
    b1.mkdir()
    fns = '\n'.join(f'fn f_{i}(x: i64) i64 {{ return x + {i} }}' for i in range(80))
    calls = ' + '.join(f'f_{i}(1)' for i in range(80))
    (b1 / 'main.dyn').write_text(
        'use "std/console"\n'
        f'{fns}\n'
        f'fn main() {{\n  total := {calls}\n  if total < 0 {{ console.println("neg") }}\n}}\n'
    )
    shutil.copytree(b1, b2)
    fn_env = dict(env, DYN_BACKEND_JOBS='2')
    subprocess.run([DYN, 'build', '--release', str(b1), '-o', str(tmp / 'bin1'), '--quiet'],
                   cwd=ROOT, env=fn_env, check=True, timeout=60)
    fn_files_after_1 = list((cache_dir / 'fn').glob('*.dynfn'))
    assert len(fn_files_after_1) == 1, fn_files_after_1
    subprocess.run([DYN, 'build', '--release', str(b2), '-o', str(tmp / 'bin2'), '--quiet'],
                   cwd=ROOT, env=fn_env, check=True, timeout=60)
    fn_files_after_2 = list((cache_dir / 'fn').glob('*.dynfn'))
    assert len(fn_files_after_2) == 1, f'expected shared FnCache bucket across workspaces, got {fn_files_after_2}'

print('incremental-test-cache OK')
