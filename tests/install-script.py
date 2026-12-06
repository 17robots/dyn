#!/usr/bin/env python3
"""Verify tools/install.sh offline install, SHA-256 verification, dual license
files (MIT OR Apache-2.0), and symlinked SDK auto-discovery."""
import hashlib
import os
import subprocess
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    # Syntax check the POSIX installer
    r = subprocess.run(['sh', '-n', str(ROOT / 'tools/install.sh')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr

    # Verify MIT OR Apache-2.0 license files exist at repo root
    for name in ('LICENSE', 'LICENSE-MIT', 'LICENSE-APACHE', 'THIRD_PARTY_NOTICES.md'):
        assert (ROOT / name).is_file(), f'missing {name}'
    assert 'MIT OR Apache-2.0' in (ROOT / 'LICENSE').read_text()

    with tempfile.TemporaryDirectory(prefix='dyn-install-sh-') as td:
        work = Path(td)
        stage = work / 'stage'
        sdk = stage / 'dyn-sdk'
        subprocess.run(
            ['python3', str(ROOT / 'tools/install.py'), '--host'],
            env=dict(os.environ, BUILD=str(BUILD), DESTDIR=str(stage), PREFIX='/dyn-sdk'),
            check=True,
        )
        for name in ('LICENSE', 'LICENSE-MIT', 'LICENSE-APACHE', 'THIRD_PARTY_NOTICES.md'):
            assert (sdk / 'share/dyn' / name).is_file(), f'install.py missed {name}'

        archive = work / 'dyn-0.1.0-test-linux-x86_64.tar.gz'
        with tarfile.open(archive, 'w:gz') as tar:
            tar.add(sdk, arcname='dyn-sdk')

        # 1. Tampered checksum must be rejected without creating target dir
        bad_sums = work / 'BADSUMS'
        bad_sums.write_text('0' * 64 + '  ' + archive.name + '\n')
        install_dir = work / 'opt/dyn'
        bin_dir = work / 'bin'
        bad = subprocess.run(
            ['sh', str(ROOT / 'tools/install.sh'),
             '--archive', str(archive), '--checksums', str(bad_sums),
             '--dir', str(install_dir), '--bin-dir', str(bin_dir)],
            capture_output=True, text=True,
        )
        assert bad.returncode != 0 and 'SHA-256 mismatch' in bad.stderr, (bad.returncode, bad.stdout, bad.stderr)
        assert not install_dir.exists()

        # 2. Valid checksum installs and creates a working symlink
        good_sums = work / 'SHA256SUMS'
        good_sums.write_text(f'{sha256(archive)}  {archive.name}\n')
        ok = subprocess.run(
            ['sh', str(ROOT / 'tools/install.sh'),
             '--archive', str(archive), '--checksums', str(good_sums),
             '--dir', str(install_dir), '--bin-dir', str(bin_dir)],
            capture_output=True, text=True,
        )
        assert ok.returncode == 0, (ok.stdout, ok.stderr)
        assert (bin_dir / 'dyn').is_symlink()

        # 3. Symlinked binary locates its SDK with DYN_SDK unset
        env = {k: v for k, v in os.environ.items() if k != 'DYN_SDK'}
        env['DYN_CACHE_DIR'] = str(work / 'cache')
        hello = work / 'hello'
        hello.mkdir()
        (hello / 'main.dyn').write_text('use "std/console"\nfn main() { console.println("installed-ok") }\n')
        run = subprocess.run([str(bin_dir / 'dyn'), 'run', str(hello)], env=env, capture_output=True, text=True)
        assert run.returncode == 0 and run.stdout.strip() == 'installed-ok', (run.returncode, run.stdout, run.stderr)

    print('PASS install-script: POSIX sh installer verifies SHA-256, rejects tampering, ships MIT/Apache-2.0 licenses, and resolves SDK via symlink')


if __name__ == '__main__':
    main()
