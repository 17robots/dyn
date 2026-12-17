#!/usr/bin/env python3
import json
import os
from pathlib import Path
import subprocess, tempfile, time

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())

with tempfile.TemporaryDirectory(prefix='dyn-cli-ergo-') as tmp:
    base = Path(tmp)

    # 1. `dyn build -o <path>` short alias for --output.
    proj = base / 'short_o'
    proj.mkdir()
    (proj / 'main.dyn').write_text('use "std/console"\nfn main() {\n  console.println("hi-o")\n}\n')
    out_bin = proj / 'custom_bin'
    subprocess.run([DYN, 'build', str(proj), '-o', str(out_bin), '--no-cache', '--quiet'],
                   cwd=ROOT, check=True, timeout=60)
    res = subprocess.run([str(out_bin)], capture_output=True, text=True, check=True, timeout=10)
    assert res.stdout.strip() == 'hi-o', res.stdout

    # 2. `dyn init --web <dir>` produces a formatted, checking, test-passing starter app.
    web_dir = base / 'my_web'
    subprocess.run([DYN, 'init', '--web', str(web_dir)], cwd=ROOT, check=True, timeout=30)
    assert (web_dir / 'dyn.dcf').exists()
    assert (web_dir / 'main.dyn').exists()
    assert (web_dir / 'main_test.dyn').exists()
    subprocess.run([DYN, 'fmt', '--check', str(web_dir)], cwd=ROOT, check=True, timeout=30)
    subprocess.run([DYN, 'check', str(web_dir)], cwd=ROOT, check=True, timeout=60)
    res_wt = subprocess.run([DYN, 'test', str(web_dir)], cwd=ROOT, capture_output=True, text=True, check=True, timeout=120)
    assert 'test result: ok.' in res_wt.stdout, res_wt.stdout

    # Reject `--lib --web` together cleanly.
    bad_init = subprocess.run([DYN, 'init', '--lib', '--web', str(base / 'bad')],
                              cwd=ROOT, capture_output=True, text=True, timeout=10)
    assert bad_init.returncode == 2, bad_init.stderr

    # 3. `dyn query` type_references + --symbol / --callers / --file filters.
    qdir = base / 'qproj'
    qdir.mkdir()
    (qdir / 'types.dyn').write_text(
        'pub struct User { id: i64 }\n'
        'pub enum MyErr { Missing }\n'
        'pub struct Envelope { owner: User }\n'
    )
    (qdir / 'main.dyn').write_text(
        'fn helper(u: User) User!MyErr {\n'
        '  if u.id < 0 { fail .Missing }\n'
        '  return u\n'
        '}\n'
        'fn caller_a() i64 {\n'
        '  u := helper(User{ id: 1 }) catch { break User{ id: 0 } }\n'
        '  return u.id\n'
        '}\n'
        'fn main() {\n'
        '  _ = caller_a()\n'
        '}\n'
    )
    q_all = json.loads(subprocess.check_output([DYN, 'query', str(qdir)], cwd=ROOT, text=True, timeout=60))
    assert 'type_references' in q_all and len(q_all['type_references']) >= 3, q_all.get('type_references')
    contexts = {r['context'] for r in q_all['type_references']}
    assert {'param', 'return', 'field'}.issubset(contexts), contexts

    q_sym = json.loads(subprocess.check_output([DYN, 'query', '--symbol', 'User', str(qdir)], cwd=ROOT, text=True, timeout=60))
    assert all(s['name'] == 'User' for s in q_sym['symbols']), q_sym['symbols']
    assert len(q_sym['symbols']) == 1
    assert len(q_sym['type_references']) >= 3, q_sym['type_references']

    q_callers = json.loads(subprocess.check_output([DYN, 'query', '--callers', 'helper', str(qdir)], cwd=ROOT, text=True, timeout=60))
    assert len(q_callers['calls']) == 1, q_callers['calls']
    fn_names = {s['name'] for s in q_callers['symbols']}
    assert {'helper', 'caller_a'}.issubset(fn_names), fn_names

    q_file = json.loads(subprocess.check_output([DYN, 'query', '--file', 'types.dyn', str(qdir)], cwd=ROOT, text=True, timeout=60))
    assert all('types.dyn' in s['path'] for s in q_file['symbols']), q_file['symbols']
    assert any(s['name'] == 'User' for s in q_file['symbols'])
    assert not any(s['name'] == 'caller_a' for s in q_file['symbols'])

    # 4. Snapshot testing: `testing.expect_snapshot` / `expect_snapshot_named` + `dyn test --update`.
    sdir = base / 'snaps'
    sdir.mkdir()
    (sdir / 'main_test.dyn').write_text(
        'use "std/testing"\n'
        'fn test_snap() {\n'
        '  testing.expect_snapshot_named("greet", "hello v1\\n")\n'
        '}\n'
    )
    # Missing snapshot must fail and suggest `dyn test --update`.
    r_miss = subprocess.run([DYN, 'test', str(sdir)], cwd=str(sdir), capture_output=True, text=True, timeout=120)
    assert r_miss.returncode != 0
    assert 'dyn test --update' in (r_miss.stderr + r_miss.stdout), r_miss.stderr + r_miss.stdout

    # `--update` creates snapshots/greet.snap and passes.
    r_upd = subprocess.run([DYN, 'test', '--update', str(sdir)], cwd=str(sdir), capture_output=True, text=True, check=True, timeout=120)
    assert 'test result: ok.' in r_upd.stdout, r_upd.stdout
    snap_file = sdir / 'snapshots' / 'greet.snap'
    assert snap_file.exists() and snap_file.read_text() == 'hello v1\n'

    # Normal `dyn test` now passes.
    r_ok = subprocess.run([DYN, 'test', str(sdir)], cwd=str(sdir), capture_output=True, text=True, check=True, timeout=120)
    assert 'test result: ok.' in r_ok.stdout, r_ok.stdout

    # Drift fails cleanly.
    (sdir / 'main_test.dyn').write_text(
        'use "std/testing"\n'
        'fn test_snap() {\n'
        '  testing.expect_snapshot_named("greet", "hello v2\\n")\n'
        '}\n'
    )
    r_drift = subprocess.run([DYN, 'test', str(sdir)], cwd=str(sdir), capture_output=True, text=True, timeout=120)
    assert r_drift.returncode != 0
    assert 'snapshot mismatch' in (r_drift.stderr + r_drift.stdout), r_drift.stderr + r_drift.stdout

    # `--update` accepts v2.
    subprocess.run([DYN, 'test', '--update', str(sdir)], cwd=str(sdir), capture_output=True, text=True, check=True, timeout=120)
    assert snap_file.read_text() == 'hello v2\n'

    # 5. `--watch` mode re-runs on file edits.
    wdir = base / 'watch_proj'
    wdir.mkdir()
    wfile = wdir / 'main.dyn'
    wfile.write_text('fn main() {\n  x: i64 = 1\n  _ = x\n}\n')
    proc = subprocess.Popen(
        [DYN, 'check', '--watch', str(wdir)],
        cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1,
    )
    try:
        lines = []
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            line = proc.stdout.readline()
            if not line:
                break
            lines.append(line.strip())
            if 'watching ' in line:
                break
        assert any(l == 'ok' for l in lines), f'initial watch output: {lines}'

        # Modify file to trigger a re-run with an intentional type error.
        time.sleep(0.2)
        wfile.write_text('fn main() {\n  x: i64 = "bad"\n  _ = x\n}\n')
        second = []
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            line = proc.stdout.readline()
            if not line:
                break
            second.append(line.strip())
            if 'watching ' in line:
                break
        assert any('error:' in l for l in second), f'expected error on edit: {second}'
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

print('PASS CLI ergonomics: -o, init --web, query type_references/filters, test --update snapshots, --watch')
