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
        '  u := helper(User{ id: 1 }) catch { return 0 }\n'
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

    # 6. `-V` version alias, concise unknown option errors with suggestions, completions, and doctor.
    v_short = subprocess.run([DYN, '-V'], capture_output=True, text=True, check=True, timeout=10)
    v_long = subprocess.run([DYN, '--version'], capture_output=True, text=True, check=True, timeout=10)
    assert v_short.stdout == v_long.stdout and v_short.stdout.startswith('dyn '), (v_short.stdout, v_long.stdout)

    unk = subprocess.run([DYN, '--unknown-flag'], capture_output=True, text=True, timeout=10)
    assert unk.returncode == 2
    assert "unknown option '--unknown-flag'" in unk.stderr, unk.stderr
    assert "Run 'dyn help' for usage." in unk.stderr, unk.stderr
    assert 'Core Commands:' not in unk.stdout and 'Core Commands:' not in unk.stderr

    typo_top = subprocess.run([DYN, '--versoin'], capture_output=True, text=True, timeout=10)
    assert typo_top.returncode == 2
    assert "did you mean '--version'?" in typo_top.stderr, typo_top.stderr

    typo_cmd = subprocess.run([DYN, 'build', '--relase', str(proj)], capture_output=True, text=True, timeout=10)
    assert typo_cmd.returncode == 2
    assert "did you mean '--release'?" in typo_cmd.stderr, typo_cmd.stderr
    assert "Run 'dyn help build' for usage." in typo_cmd.stderr, typo_cmd.stderr
    assert 'Core Commands:' not in typo_cmd.stdout and 'Core Commands:' not in typo_cmd.stderr

    for sh, marker in (('bash', '_dyn_completions'), ('zsh', '#compdef dyn'), ('fish', 'complete -c dyn')):
        comp = subprocess.run([DYN, 'completions', sh], capture_output=True, text=True, check=True, timeout=10)
        assert marker in comp.stdout and 'doctor' in comp.stdout and 'completions' in comp.stdout, (sh, comp.stdout[:200])

    doc = subprocess.run([DYN, 'doctor', '--json'], capture_output=True, text=True, timeout=15)
    assert doc.returncode == 0, (doc.returncode, doc.stdout, doc.stderr)
    doc_data = json.loads(doc.stdout)
    assert doc_data['ok'] is True, doc_data
    check_names = {c['name'] for c in doc_data['checks']}
    assert {'dyn', 'sdk', 'cc', 'dcf', 'git'}.issubset(check_names), check_names

    bad_env = dict(os.environ, PATH='')
    bad_env.pop('CC', None)
    doc_bad = subprocess.run([DYN, 'doctor', '--json'], env=bad_env, capture_output=True, text=True, timeout=15)
    assert doc_bad.returncode == 1, (doc_bad.returncode, doc_bad.stdout)
    bad_data = json.loads(doc_bad.stdout)
    assert bad_data['ok'] is False
    by_name = {c['name']: c for c in bad_data['checks']}
    assert by_name['cc']['status'] == 'warn', by_name['cc']
    assert by_name['git']['status'] == 'error', by_name['git']

print('PASS CLI ergonomics: -o, -V, unknown-option hints, completions, doctor, init --web, query type_references/filters, test --update snapshots, --watch')
