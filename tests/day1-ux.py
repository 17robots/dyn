#!/usr/bin/env python3
"""Verify Day-1 UX, bugfix, and ergonomics improvements:
1. Default '.' across commands + dyn new + dyn doc + -V + dyn init next steps
2. Clean CLI error handling (concise bare dyn, fuzzy --flag & command typos)
3. Recursive dyn fmt & dyn test ./... / -r + non-zero empty dir hints
4. dyn add <git|archive> [name] [--as|--rev|--dir|--no-get] & dyn remove/rm
5. Polished dyn test runner (ANSI color, per-test timing, parallel --jobs,
   output capture on pass / --nocapture, and single *_test.dyn module loading)
"""
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())
BASE_ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
BASE_ENV.pop('CLICOLOR_FORCE', None)
BASE_ENV.pop('NO_COLOR', None)


def dyn(*args, cwd=None, env=None, status=None):
    p = subprocess.run([DYN, *args], cwd=cwd, env=env or BASE_ENV,
                       capture_output=True, text=True, timeout=120)
    if status is not None:
        assert p.returncode == status, (args, p.returncode, p.stdout, p.stderr)
    return p


with tempfile.TemporaryDirectory(prefix='dyn-day1-ux-') as tmp:
    work = Path(tmp)
    env = dict(BASE_ENV, DYN_CACHE_DIR=str(work / 'cache'),
               GIT_CONFIG_NOSYSTEM='1', HOME=str(work), GIT_TERMINAL_PROMPT='0')

    # --- 1. Default '.', dyn new, dyn doc, -V, init next steps ---
    # `dyn new` requires a directory and never suggests `vet`.
    no_dir = dyn('new', cwd=work, env=env, status=2)
    assert 'new requires a directory path' in no_dir.stderr, no_dir.stderr
    assert 'vet' not in no_dir.stderr, no_dir.stderr

    # `dyn new <dir>` scaffolds executable + prints Next steps with cd, dyn run, dyn test.
    app_dir = work / 'hello_app'
    r_new = dyn('new', str(app_dir), cwd=work, env=env, status=0)
    assert 'Next steps:' in r_new.stdout, r_new.stdout
    assert f'cd {app_dir}' in r_new.stdout, r_new.stdout
    assert 'dyn run' in r_new.stdout and 'dyn test' in r_new.stdout, r_new.stdout

    # `dyn new --lib <dir>` prints Next steps without `dyn run`.
    lib_dir = work / 'hello_lib'
    r_lib = dyn('new', '--lib', str(lib_dir), cwd=work, env=env, status=0)
    assert 'Next steps:' in r_lib.stdout and 'dyn test' in r_lib.stdout, r_lib.stdout
    assert 'dyn run' not in r_lib.stdout, r_lib.stdout

    # `dyn init` in current directory omits `cd .`.
    cwd_proj = work / 'in_place'
    cwd_proj.mkdir()
    r_init = dyn('init', cwd=cwd_proj, env=env, status=0)
    assert 'Next steps:' in r_init.stdout and 'dyn run' in r_init.stdout, r_init.stdout
    assert 'cd .' not in r_init.stdout, r_init.stdout

    # Default '.' across check, vet, fmt, fix, build, run, query, test.
    dyn('check', cwd=app_dir, env=env, status=0)
    dyn('vet', cwd=app_dir, env=env, status=0)
    dyn('fmt', '--check', cwd=app_dir, env=env, status=0)
    dyn('fmt', cwd=app_dir, env=env, status=0)
    dyn('fix', '--dry-run', cwd=app_dir, env=env, status=0)
    r_run = dyn('run', '--no-cache', cwd=app_dir, env=env, status=0)
    assert r_run.stdout.strip() == 'hello, dyn', r_run.stdout
    # `dyn run -- --flag` defaults input to '.' and passes flags to the program.
    args_dir = work / 'args_app'
    args_dir.mkdir()
    (args_dir / 'main.dyn').write_text(
        'use "std/console"\nuse "std/process"\nfn main() {\n'
        '  program := process.start()\n'
        '  if program.args.len > 1 { console.println(program.args[1]) }\n'
        '}\n'
    )
    r_args = dyn('run', '--no-cache', '--', '--port', '8080', cwd=args_dir, env=env, status=0)
    assert r_args.stdout.strip() == '--port', r_args.stdout
    # Unknown option never suggests itself (`--no-get` on `build` should not say `did you mean '--no-get'?`).
    no_self = dyn('build', '--no-get', cwd=app_dir, env=env, status=2)
    assert "did you mean '--no-get'" not in no_self.stderr, no_self.stderr
    # `dyn --help build` prints build help; `dyn -V --bogus` rejects unexpected arg.
    help_flag = dyn('--help', 'build', env=env, status=0)
    assert 'Usage: dyn build' in help_flag.stdout, help_flag.stdout
    dyn('-V', '--bogus', env=env, status=2)
    dyn('build', '--no-cache', '--quiet', cwd=app_dir, env=env, status=0)
    assert (app_dir / 'hello_app').is_file()
    r_query = dyn('query', cwd=app_dir, env=env, status=0)
    qdata = json.loads(r_query.stdout)
    assert any(s['name'] == 'greet' for s in qdata['symbols']), qdata
    r_test = dyn('test', cwd=app_dir, env=env, status=0)
    assert 'PASS test_greet' in r_test.stdout and 'test result: ok.' in r_test.stdout, r_test.stdout

    # `dyn doc` alias -> `dyn docs` and `-V` -> `--version`.
    d_long = dyn('docs', env=env, status=0)
    d_short = dyn('doc', env=env, status=0)
    assert d_short.stdout == d_long.stdout and 'std/fs' in d_short.stdout
    d_mod = dyn('doc', 'std/fs', env=env, status=0)
    assert 'fs' in d_mod.stdout
    d_help = dyn('help', 'doc', env=env, status=0)
    assert 'dyn docs' in d_help.stdout
    v1 = dyn('-V', env=env, status=0)
    v2 = dyn('--version', env=env, status=0)
    assert v1.stdout == v2.stdout and v1.stdout.startswith('dyn ')

    # --- 2. Clean CLI error handling & fuzzy suggestions ---
    bare = dyn(env=env, status=2)
    assert 'Run \'dyn help\' for all commands and flags' in bare.stdout, bare.stdout
    assert 'Advanced & Target Flags:' not in bare.stdout, bare.stdout
    assert len(bare.stdout.splitlines()) < 30, bare.stdout

    for cmd, bad_flag, want in (
        ('build', '--relase', '--release'),
        ('test', '--nocaptre', '--nocapture'),
        ('fmt', '--recursve', '--recursive'),
    ):
        err = dyn(cmd, bad_flag, env=env, status=2)
        assert f"did you mean '{want}'?" in err.stderr, (cmd, bad_flag, err.stderr)
        assert f"Run 'dyn help {cmd}' for usage." in err.stderr, err.stderr
        assert 'Core Commands:' not in err.stdout and 'Core Commands:' not in err.stderr

    for typo, want in (('nw', 'new'), ('remve', 'remove'), ('bnd', 'bind'), ('sandbx', 'sandbox')):
        err = dyn(typo, env=env, status=2)
        assert f"did you mean '{want}'?" in err.stderr, (typo, err.stderr)

    # --- 3. Recursive dyn fmt & dyn test ./... / -r & empty dir hints ---
    tree = work / 'workspace'
    (tree / 'pkg' / 'alpha').mkdir(parents=True)
    (tree / 'pkg' / 'beta').mkdir(parents=True)
    for ignored in ('.git', 'deps/ext', 'build', 'node_modules', 'target'):
        (tree / ignored).mkdir(parents=True)
        # Put deliberately messy / broken files in ignored dirs to prove they are skipped.
        (tree / ignored / 'skip_test.dyn').write_text('fn main(){x:=1}\n')
    (tree / 'pkg' / 'alpha' / 'alpha.dyn').write_text('fn add(a: i32, b: i32) i32 {\n    return a+b\n}\n')
    (tree / 'pkg' / 'alpha' / 'alpha_test.dyn').write_text(
        'use "std/testing"\n\nfn test_alpha() {\n  testing.expect_equal(add(1, 2), 3, "1+2")\n}\n'
    )
    (tree / 'pkg' / 'beta' / 'beta.dyn').write_text('fn mul(a: i32, b: i32) i32 {\n    return a*b\n}\n')
    (tree / 'pkg' / 'beta' / 'beta_test.dyn').write_text(
        'use "std/testing"\n\nfn test_beta() {\n  testing.expect_equal(mul(3, 4), 12, "3*4")\n}\n'
    )

    # Recursive fmt checks and formats nested dirs while skipping ignored dirs.
    assert dyn('fmt', '--check', str(tree), env=env, status=1).stderr.count('needs formatting') == 2
    dyn('fmt', './...', cwd=tree, env=env, status=0)
    dyn('fmt', '-r', '--check', str(tree), env=env, status=0)
    assert (tree / 'deps/ext/skip_test.dyn').read_text() == 'fn main(){x:=1}\n'
    assert (tree / '.git/skip_test.dyn').read_text() == 'fn main(){x:=1}\n'
    assert (tree / 'build/skip_test.dyn').read_text() == 'fn main(){x:=1}\n'
    assert (tree / 'node_modules/skip_test.dyn').read_text() == 'fn main(){x:=1}\n'
    assert (tree / 'target/skip_test.dyn').read_text() == 'fn main(){x:=1}\n'

    # Non-recursive `dyn test` at root with no .dyn files but subdir tests fails with hint.
    empty_hint = dyn('test', cwd=tree, env=env, status=1)
    assert 'dyn test ./...' in empty_hint.stderr, empty_hint.stderr

    # Completely empty dir fails cleanly.
    truly_empty = work / 'empty_dir'
    truly_empty.mkdir()
    empty_err = dyn('test', str(truly_empty), env=env, status=1)
    assert 'no .dyn files found' in empty_err.stderr, empty_err.stderr

    # `dyn test ./...` discovers & runs both alpha and beta, ignores deps/build/.git, prints summary.
    rec_ok = dyn('test', './...', cwd=tree, env=env, status=0)
    assert '=== ./pkg/alpha ===' in rec_ok.stdout, rec_ok.stdout
    assert '=== ./pkg/beta ===' in rec_ok.stdout, rec_ok.stdout
    assert 'PASS test_alpha' in rec_ok.stdout and 'PASS test_beta' in rec_ok.stdout, rec_ok.stdout
    assert 'test summary: ok. 2 modules (2 passed, 0 failed); 2 passed; 0 failed' in rec_ok.stdout, rec_ok.stdout

    # `dyn test -r <dir> --filter beta` runs only matching module/test cleanly.
    rec_filt = dyn('test', '-r', str(tree), '--filter', 'beta', env=env, status=0)
    assert 'PASS test_beta' in rec_filt.stdout and 'test_alpha' not in rec_filt.stdout, rec_filt.stdout
    assert 'test summary: ok. 1 modules (1 passed, 0 failed); 1 passed; 0 failed' in rec_filt.stdout, rec_filt.stdout

    # --- 4. dyn add <git|archive> & dyn remove / rm ---
    if shutil.which('git') and shutil.which('tar'):
        def git(repo, *gargs):
            subprocess.run(['git', '-C', str(repo), '-c', 'user.name=t', '-c', 'user.email=t@example.com',
                            '-c', 'init.defaultBranch=main', *gargs], check=True, env=env, capture_output=True)

        repo = work / 'cool-lib.git'
        repo.mkdir()
        git(repo, 'init', '-q')
        (repo / 'cool.dyn').write_text('pub fn answer() i32 {\n  return 42\n}\n')
        git(repo, 'add', '.')
        git(repo, 'commit', '-qm', 'v1')
        git(repo, 'tag', 'v1')

        arch = work / 'mini-1.0.tar.gz'
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode='w') as tar:
            payload = b'pub fn tag() str {\n  return "arch"\n}\n'
            info = tarfile.TarInfo('mini-1.0/mini.dyn')
            info.size = len(payload)
            tar.addfile(info, io.BytesIO(payload))
        arch.write_bytes(gzip.compress(buf.getvalue(), mtime=0))

        dep_app = work / 'dep_app'
        dyn('new', str(dep_app), cwd=work, env=env, status=0)

        # Default derived name strips `.git` and normalizes `-` -> `_`, runs dyn get, prints import hint.
        a1 = dyn('add', str(repo), cwd=dep_app, env=env, status=0)
        assert 'import with: use "deps/cool_lib"' in a1.stdout, a1.stdout
        assert (dep_app / 'deps/cool_lib/cool.dyn').is_file()
        assert (dep_app / 'dyn.lock').is_file()

        # Positional name + --rev.
        a2 = dyn('add', str(repo), 'pinned', '--rev', 'v1', cwd=dep_app, env=env, status=0)
        assert 'import with: use "deps/pinned"' in a2.stdout, a2.stdout
        assert (dep_app / 'deps/pinned/cool.dyn').is_file()

        # Archive auto-detection + positional name + sha256:UPPERCASE normalization.
        arch_digest = hashlib.sha256(arch.read_bytes()).hexdigest().upper()
        a3 = dyn('add', f'file://{arch}', 'mini', '--sha256', f'sha256:{arch_digest}', cwd=dep_app, env=env, status=0)
        assert 'import with: use "deps/mini"' in a3.stdout, a3.stdout
        assert (dep_app / 'deps/mini/mini.dyn').is_file()
        assert 'archive = ' in (dep_app / 'dyn.dcf').read_text()

        # Transitive dep cleanup on `dyn remove`: parent -> child; removing parent prunes child too.
        parent_repo = work / 'parent-lib.git'
        parent_repo.mkdir()
        git(parent_repo, 'init', '-q')
        (parent_repo / 'dyn.dcf').write_text(f'dependencies {{\n  cool_child {{ git = "{repo}" }}\n}}\n')
        (parent_repo / 'parent.dyn').write_text('pub fn p() i32 {\n  return 7\n}\n')
        git(parent_repo, 'add', '.')
        git(parent_repo, 'commit', '-qm', 'v1')
        dyn('add', str(parent_repo), 'parent_lib', cwd=dep_app, env=env, status=0)
        assert (dep_app / 'deps/parent_lib/parent.dyn').is_file()
        assert (dep_app / 'deps/cool_child/cool.dyn').is_file()
        dyn('remove', 'parent_lib', cwd=dep_app, env=env, status=0)
        assert not (dep_app / 'deps/parent_lib').exists()
        assert not (dep_app / 'deps/cool_child').exists()
        dyn('get', '--check', cwd=dep_app, env=env, status=0)

        # --as + --no-get writes dyn.dcf without fetching deps/.
        a4 = dyn('add', str(repo), '--as', 'lazy_dep', '--no-get', cwd=dep_app, env=env, status=0)
        assert 'import with: use "deps/lazy_dep"' in a4.stdout, a4.stdout
        assert not (dep_app / 'deps/lazy_dep').exists()
        assert 'lazy_dep {' in (dep_app / 'dyn.dcf').read_text()
        dyn('rm', 'lazy_dep', cwd=dep_app, env=env, status=0)
        assert 'lazy_dep' not in (dep_app / 'dyn.dcf').read_text()

        # Failed add rolls back dyn.dcf cleanly.
        before = (dep_app / 'dyn.dcf').read_text()
        dyn('add', str(repo), 'broken', '--rev', 'no-such-tag-xyz', cwd=dep_app, env=env, status=1)
        assert (dep_app / 'dyn.dcf').read_text() == before

        # `dyn rm` removes entry, deletes deps/<name>, updates dyn.lock.
        rm1 = dyn('rm', 'pinned', cwd=dep_app, env=env, status=0)
        assert 'removed pinned' in rm1.stdout, rm1.stdout
        assert not (dep_app / 'deps/pinned').exists()
        assert 'pinned' not in (dep_app / 'dyn.dcf').read_text()
        dyn('get', '--check', cwd=dep_app, env=env, status=0)

        dyn('remove', 'mini', cwd=dep_app, env=env, status=0)
        assert not (dep_app / 'deps/mini').exists()
        dyn('get', '--check', cwd=dep_app, env=env, status=0)

    # --- 5. Polished dyn test runner: color, timing, --jobs, capture, single *_test.dyn ---
    tproj = work / 'tproj'
    tproj.mkdir()
    (tproj / 'helper.dyn').write_text(
        'fn private_secret() i32 {\n  return 99\n}\n\nfn main() {}\n'
    )
    (tproj / 'foo_test.dyn').write_text(
        'use "std/console"\n'
        'use "std/testing"\n\n'
        'fn test_private_helper() {\n'
        '  console.println("NOISY_PASS_OUTPUT")\n'
        '  testing.expect_equal(private_secret(), 99, "non-pub sibling helper resolves")\n'
        '}\n'
    )
    (tproj / 'bar_test.dyn').write_text(
        'use "std/console"\n'
        'use "std/testing"\n\n'
        'fn test_bar_pass() {\n'
        '  console.println("BAR_PASS_OUTPUT")\n'
        '  testing.expect(true, "ok")\n'
        '}\n\n'
        'fn test_bar_fail() {\n'
        '  console.println("BAR_FAIL_STDOUT")\n'
        '  testing.expect_equal(1, 2, "intentional failure")\n'
        '}\n'
    )

    # Single `*_test.dyn` loads sibling module files (private_secret resolves!) and runs ONLY foo_test.dyn tests.
    single_t = dyn('test', str(tproj / 'foo_test.dyn'), env=env, status=0)
    assert re.search(r'PASS test_private_helper \(\d+ms\)', single_t.stdout), single_t.stdout
    assert re.search(r'test result: ok\. 1 passed; 0 failed \(\d+ms\)', single_t.stdout), single_t.stdout
    assert 'test_bar_pass' not in single_t.stdout and 'test_bar_fail' not in single_t.stdout
    # Output of passing test is captured (suppressed by default) on POSIX!
    if sys.platform != 'win32':
        assert 'NOISY_PASS_OUTPUT' not in single_t.stdout, single_t.stdout
    # No ANSI escape codes on non-TTY by default.
    assert '\x1b[' not in single_t.stdout, repr(single_t.stdout)

    # `--nocapture` and `--verbose` show captured output of passing tests.
    nocap = dyn('test', str(tproj / 'foo_test.dyn'), '--nocapture', env=env, status=0)
    assert 'NOISY_PASS_OUTPUT' in nocap.stdout, nocap.stdout
    verb = dyn('test', str(tproj / 'foo_test.dyn'), '--verbose', env=env, status=0)
    assert 'NOISY_PASS_OUTPUT' in verb.stdout, verb.stdout

    # Failing test ALWAYS prints its captured stdout & stderr while passing sibling output stays suppressed.
    mixed = dyn('test', str(tproj), env=env, status=1)
    if sys.platform != 'win32':
        assert 'NOISY_PASS_OUTPUT' not in mixed.stdout and 'BAR_PASS_OUTPUT' not in mixed.stdout, mixed.stdout
    assert 'BAR_FAIL_STDOUT' in mixed.stdout, mixed.stdout
    assert 'intentional failure' in mixed.stderr, mixed.stderr

    # ANSI color: ON with CLICOLOR_FORCE=1, OFF with NO_COLOR=1.
    env_color = dict(env, CLICOLOR_FORCE='1')
    colored = dyn('test', str(tproj), env=env_color, status=1)
    assert '\x1b[1;32mPASS\x1b[0m' in colored.stdout, repr(colored.stdout)
    assert '\x1b[1;31mFAIL\x1b[0m' in colored.stdout, repr(colored.stdout)
    assert '\x1b[1;31mFAILED\x1b[0m' in colored.stdout, repr(colored.stdout)

    env_nocolor = dict(env, NO_COLOR='1')
    uncolored = dyn('test', str(tproj / 'foo_test.dyn'), env=env_nocolor, status=0)
    assert '\x1b[' not in uncolored.stdout, repr(uncolored.stdout)

    # Parallel `--jobs`: 4 tests sleeping 150ms each run concurrently with `--jobs 4` and stay ordered.
    par = work / 'parallel_tests'
    par.mkdir()
    (par / 'par_test.dyn').write_text(
        'use "std/time"\n'
        'fn test_p1() { time.sleep(150_000_000) }\n'
        'fn test_p2() { time.sleep(150_000_000) }\n'
        'fn test_p3() { time.sleep(150_000_000) }\n'
        'fn test_p4() { time.sleep(150_000_000) }\n'
    )
    t0 = time.monotonic()
    r_par = dyn('test', str(par), '--jobs', '4', env=env, status=0)
    dt_par = time.monotonic() - t0
    t1 = time.monotonic()
    r_ser = dyn('test', str(par), '--jobs', '1', env=env, status=0)
    dt_ser = time.monotonic() - t1
    par_names = [line.split()[1] for line in r_par.stdout.splitlines() if line.startswith('PASS ')]
    assert par_names == ['test_p1', 'test_p2', 'test_p3', 'test_p4'], r_par.stdout
    if sys.platform != 'win32':
        assert dt_ser > dt_par, (dt_par, dt_ser)

print('PASS Day-1 UX: default ".", new/doc/rm/-V, clean CLI errors, recursive fmt & test ./..., dyn add/remove, polished parallel/colored/captured dyn test + single *_test.dyn')
