#!/usr/bin/env python3
"""dyn get: dependencies from local git repositories and tar archives only,
never the network. The lock pins commits and content hashes; builds come
back from the lock offline; a moved tag or a changed archive does not move
a pin; -u does; deps/ is checked; unsafe archives, links and missing
dependencies of dependencies are refused; and docs/guide/dyn.schema.dcf is
the schema dyn get checks dyn.dcf with."""
import gzip
import hashlib
import io
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())


def main():
    if not shutil.which('git') or not shutil.which('tar'):
        print('SKIP package tool: git or tar is missing')
        return
    with tempfile.TemporaryDirectory(prefix='dyn-get-') as temporary:
        work = Path(temporary)
        env = dict(os.environ, DYN_CACHE_DIR=str(work / 'cache'), DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)),
                   GIT_CONFIG_NOSYSTEM='1', HOME=str(work), GIT_TERMINAL_PROMPT='0')

        def git(repository, *arguments):
            subprocess.run(['git', '-C', str(repository), '-c', 'user.name=t', '-c', 'user.email=t@example.com',
                            '-c', 'init.defaultBranch=main', *arguments], check=True, env=env,
                           capture_output=True)

        def dyn(*arguments, status=0, cwd=None):
            result = subprocess.run([DYN, *arguments], cwd=cwd or app, env=env, capture_output=True, text=True,
                                    timeout=120)
            assert result.returncode == status, (arguments, result.returncode, result.stdout, result.stderr)
            return result

        def module(text):
            return f'pub fn hello() []const u8 {{\n  return "{text}"\n}}\n'

        # A git repository with tags v1 and v2.
        greet = work / 'greet'
        greet.mkdir()
        git(greet, 'init', '-q')
        (greet / 'greet.dyn').write_text(module('v1'))
        git(greet, 'add', '.')
        git(greet, 'commit', '-qm', 'v1')
        git(greet, 'tag', 'v1')
        (greet / 'greet.dyn').write_text(module('v2'))
        git(greet, 'commit', '-qam', 'v2')
        git(greet, 'tag', 'v2')

        # A tar archive with one top-level directory, which is the package.
        archive = work / 'shout-1.0.tar.gz'

        def make_archive(text, path=archive, members=None):
            """The same members give the same bytes: no times in tar or gzip."""
            buffer = io.BytesIO()
            with tarfile.open(fileobj=buffer, mode='w') as tar:
                for name, data in (members or {'shout-1.0/shout.dyn': f'pub fn shout() []const u8 {{\n  return "{text}"\n}}\n'}).items():
                    info = tarfile.TarInfo(name)
                    payload = data.encode()
                    info.size = len(payload)
                    tar.addfile(info, io.BytesIO(payload))
            path.write_bytes(gzip.compress(buffer.getvalue(), mtime=0))
            return hashlib.sha256(path.read_bytes()).hexdigest()

        digest = make_archive('LOUD')
        app = work / 'app'
        app.mkdir()
        (app / 'main.dyn').write_text('use "core/io"\nuse "std/console"\nuse greet "deps/greet"\nuse shout "deps/shout"\n\n'
                                      'fn main() {\n  console.println("{} {}", greet.hello(), shout.shout())\n}\n')
        manifest = app / 'dyn.dcf'
        manifest.write_text(f'dependencies {{\n  greet {{ git = "../greet", rev = "v1" }}\n'
                            f'  shout {{ archive = "file://{archive}", sha256 = "{digest}" }}\n}}\n')

        # First get: both resolved, locked and placed; the program builds.
        result = dyn('get')
        assert 'locked greet sha256:' in result.stdout and 'placed deps/shout' in result.stdout, result.stdout
        lock = (app / 'dyn.lock').read_text()
        assert 'commit = "' in lock and lock.count('hash = "sha256:') == 2, lock
        assert dyn('run', '.').stdout == 'v1 LOUD\n'
        # Nothing to do the second time; --check agrees.
        assert dyn('get').stdout == ''
        dyn('get', '--check')
        assert (app / 'dyn.lock').read_text() == lock

        # A moved tag does not move the pin: with the cache and deps/ gone,
        # dyn get fetches the locked commit, not where v1 points now.
        git(greet, 'tag', '-f', 'v1', 'v2')
        shutil.rmtree(app / 'deps')
        shutil.rmtree(work / 'cache')
        dyn('get')
        assert dyn('run', '.').stdout == 'v1 LOUD\n'
        assert (app / 'dyn.lock').read_text() == lock

        # Offline: deps/ comes back from the cache alone, and with the cache
        # gone too, --offline refuses to fetch.
        shutil.rmtree(app / 'deps')
        dyn('get', '--offline')
        assert dyn('run', '.').stdout == 'v1 LOUD\n'
        shutil.rmtree(app / 'deps')
        shutil.rmtree(work / 'cache')
        failed = dyn('get', '--offline', status=1)
        assert '--offline' in failed.stderr, failed.stderr
        dyn('get')

        # --check finds an edited dependency, and dyn get puts it back.
        (app / 'deps/greet/greet.dyn').write_text(module('edited'))
        failed = dyn('get', '--check', status=1)
        assert 'deps/greet' in failed.stderr, failed.stderr
        assert 'placed deps/greet' in dyn('get').stdout
        assert dyn('run', '.').stdout == 'v1 LOUD\n'

        # An archive that changed behind the same URL: the lock's hash stops
        # it. With the manifest's sha256 dropped, only the lock protects.
        manifest.write_text(f'dependencies {{\n  greet {{ git = "../greet", rev = "v1" }}\n'
                            f'  shout {{ archive = "file://{archive}" }}\n}}\n')
        dyn('get')
        pinned = (app / 'dyn.lock').read_text()
        make_archive('TAMPERED')
        shutil.rmtree(work / 'cache')
        shutil.rmtree(app / 'deps')
        failed = dyn('get', status=1)
        assert 'changed under the pin' in failed.stderr, failed.stderr
        assert (app / 'dyn.lock').read_text() == pinned
        # -u accepts the new files and moves the pin.
        dyn('get', '-u', 'shout')
        assert dyn('run', '.').stdout == 'v1 TAMPERED\n'
        assert (app / 'dyn.lock').read_text() != pinned
        # A sha256 in dyn.dcf that does not match the archive is refused.
        manifest.write_text(f'dependencies {{\n  greet {{ git = "../greet", rev = "v1" }}\n'
                            f'  shout {{ archive = "file://{archive}", sha256 = "{digest}" }}\n}}\n')
        failed = dyn('get', status=1)
        assert 'not the' in failed.stderr and digest in failed.stderr, failed.stderr

        # -u moves a pin to where its rev points now (v1 was moved to v2).
        make_archive('LOUD')
        dyn('get')
        dyn('get', '-u')
        assert dyn('run', '.').stdout == 'v2 LOUD\n'
        # A rev that is a branch, and no rev: the branch's head.
        git(greet, 'checkout', '-qb', 'next')
        (greet / 'greet.dyn').write_text(module('next'))
        git(greet, 'commit', '-qam', 'next')
        git(greet, 'checkout', '-q', 'main')
        manifest.write_text(f'dependencies {{\n  greet {{ git = "../greet", rev = "next" }}\n'
                            f'  shout {{ archive = "file://{archive}" }}\n}}\n')
        dyn('get')
        assert dyn('run', '.').stdout == 'next LOUD\n'
        manifest.write_text(f'dependencies {{\n  greet {{ git = "../greet" }}\n'
                            f'  shout {{ archive = "file://{archive}" }}\n}}\n')
        dyn('get')
        assert dyn('run', '.').stdout == 'v2 LOUD\n'
        # Removing a dependency drops it from the lock.
        manifest.write_text('dependencies {\n  greet { git = "../greet" }\n}\n')
        (app / 'main.dyn').write_text('use "std/console"\nuse greet "deps/greet"\n\nfn main() {\n  console.println(greet.hello())\n}\n')
        dyn('get')
        assert 'shout' not in (app / 'dyn.lock').read_text()

        # Unsafe and broken inputs.
        evil = work / 'evil.tar.gz'
        make_archive('', evil, {'pkg/../../escape.dyn': 'x'})
        manifest.write_text(f'dependencies {{\n  evil {{ archive = "{evil}" }}\n}}\n')
        failed = dyn('get', status=1)
        assert 'outside the package' in failed.stderr, failed.stderr
        assert not (work / 'escape.dyn').exists()
        linked = work / 'linked'
        linked.mkdir()
        git(linked, 'init', '-q')
        (linked / 'a.dyn').write_text('pub fn a() i32 {\n  return 1\n}\n')
        os.symlink('/etc/passwd', linked / 'secret')
        git(linked, 'add', '.')
        git(linked, 'commit', '-qm', 'link')
        manifest.write_text('dependencies {\n  linked { git = "../linked" }\n}\n')
        failed = dyn('get', status=1)
        assert 'not a plain file' in failed.stderr, failed.stderr
        for text, message in (('dependencies {\n  x { git = "a", archive = "b" }\n}\n', 'not both'),
                              ('dependencies {\n  x { rev = "v1" }\n}\n', 'needs git or archive'),
                              ('dependencies {\n  Bad { git = "a" }\n}\n', 'lowercase'),
                              ('dependencies {\n  x { git = https://example.invalid/x }\n}\n', 'dyn.dcf:2:13'),
                              ('dependencies {\n  x { git = "a", branch = "b" }\n}\n', 'branch')):
            manifest.write_text(text)
            failed = dyn('get', status=1)
            assert message in failed.stderr, (text, failed.stderr)

        # A package with its own dyn.dcf: what it needs must be named here.
        needs = work / 'needs'
        needs.mkdir()
        git(needs, 'init', '-q')
        (needs / 'needs.dyn').write_text('pub fn n() i32 {\n  return 2\n}\n')
        (needs / 'dyn.dcf').write_text('dependencies {\n  greet { git = "https://example.invalid/greet" }\n}\n')
        git(needs, 'add', '.')
        git(needs, 'commit', '-qm', 'needs')
        manifest.write_text('dependencies {\n  needs { git = "../needs" }\n}\n')
        failed = dyn('get', status=1)
        assert 'needs greet' in failed.stderr, failed.stderr
        manifest.write_text('dependencies {\n  needs { git = "../needs" }\n  greet { git = "../greet" }\n}\n')
        dyn('get')

        # Executable bit preservation across dyn get (git and tar archives) + dyn add / dyn remove.
        script_repo = work / 'scriptpkg'
        script_repo.mkdir()
        git(script_repo, 'init', '-q')
        (script_repo / 'lib.dyn').write_text('pub fn ok() i32 {\n  return 1\n}\n')
        (script_repo / 'sub').mkdir()
        (script_repo / 'sub' / 'sub.dyn').write_text('pub fn sub_ok() i32 {\n  return 2\n}\n')
        helper = script_repo / 'run.sh'
        helper.write_text('#!/bin/sh\necho ok\n')
        helper.chmod(0o755)
        git(script_repo, 'add', '.')
        git(script_repo, 'commit', '-qm', 'with script')
        git(script_repo, 'tag', 'v1.0')

        add_app = work / 'add_app'
        add_app.mkdir()
        dyn('init', str(add_app), cwd=work)
        assert (add_app / 'dyn.dcf').read_text().startswith('//@schema $dyn/manifest\n')
        added = dyn('add', str(script_repo), '--rev', 'v1.0', cwd=add_app)
        assert 'import with: use "deps/scriptpkg"' in added.stdout, added.stdout
        added_manifest = (add_app / 'dyn.dcf').read_text()
        assert 'scriptpkg {' in added_manifest and 'rev = "v1.0"' in added_manifest, added_manifest
        vendored_script = add_app / 'deps/scriptpkg/run.sh'
        assert vendored_script.is_file()
        assert (vendored_script.stat().st_mode & 0o100) != 0, oct(vendored_script.stat().st_mode)
        dyn('get', '--check', cwd=add_app)

        dyn('add', str(script_repo), '--name', 'custom_pkg', '--dir', 'sub', cwd=add_app)
        assert 'custom_pkg {' in (add_app / 'dyn.dcf').read_text()
        assert (add_app / 'deps/custom_pkg/sub.dyn').is_file()
        dyn('remove', 'custom_pkg', cwd=add_app)
        assert 'custom_pkg' not in (add_app / 'dyn.dcf').read_text()
        assert not (add_app / 'deps/custom_pkg').exists()
        assert 'scriptpkg {' in (add_app / 'dyn.dcf').read_text()
        dyn('get', '--check', cwd=add_app)
        dyn('remove', 'nonexistent', status=1, cwd=add_app)

        # The documented schema is the one dyn get checks with.
        assert dyn('get', '--schema').stdout == (ROOT / 'docs/guide/dyn.schema.dcf').read_text()
        assert dyn('get', '--lock-schema').stdout == (ROOT / 'docs/guide/dyn.lock.schema.dcf').read_text()
    print('PASS package tool: git and archive dependencies pinned by commit and content hash, offline from the '
          'lock, -u, --check, exec-bit preservation, add/remove, unsafe input refused, schema documented')


main()
