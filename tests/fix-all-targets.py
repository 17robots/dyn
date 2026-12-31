#!/usr/bin/env python3
"""`dyn fix` and `dyn check` over every target's files in one run.

A module keeps one file per kernel with #file(target(kernel: ...)). Plain
`dyn fix` checks the host target, so it rewrites only the files that target
keeps; the Windows and macOS files still use the removed name. `dyn fix
--targets ...` and `--all-targets` check each target in every pass and
rewrite all of them, and `dyn check --targets`/`--all-targets` report each
target under its own `check TARGET` line, failing when any target fails.
Option misuse (an unknown target, two target selections, another command)
is an error."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
DESKTOP = 'x86_64-linux,aarch64-macos,x86_64-windows'
MAIN = '''use "std/console"

fn main() {
  console.println("{}", turn())
}
'''
# math.pi was renamed math.Pi before the freeze: check names the new
# spelling and dyn fix writes it (src/removed_api.inc).
KERNEL = '''#file(target(kernel: KERNEL))
use "core/math"

fn turn() f64 {
  return 2.0 * math.pi
}
'''
KERNELS = ('linux', 'darwin', 'windows')


def dyn(*arguments, check=True):
    result = subprocess.run([DYN, *map(str, arguments)], env=ENV, capture_output=True, text=True, timeout=300)
    if check and result.returncode:
        raise AssertionError(f'dyn {" ".join(map(str, arguments))}: {result.returncode}\n{result.stdout}{result.stderr}')
    return result


def module(root, name):
    project = root / name
    project.mkdir()
    (project / 'main.dyn').write_text(MAIN)
    for kernel in KERNELS:
        (project / f'turn_{kernel}.dyn').write_text(KERNEL.replace('KERNEL', kernel))
    return project


def stale(project):
    return sorted(kernel for kernel in KERNELS if 'math.pi' in (project / f'turn_{kernel}.dyn').read_text())


with tempfile.TemporaryDirectory(prefix='dyn-fix-all-targets-') as temporary:
    root = Path(temporary)
    host_kernel = {'Linux': 'linux', 'Darwin': 'darwin', 'Windows': 'windows'}[platform.system()]

    # The host only: the other kernels' files keep the old name.
    host = module(root, 'host')
    dyn('fix', host, '--quiet')
    assert stale(host) == sorted(k for k in KERNELS if k != host_kernel), stale(host)

    # check --targets reports each target, and fails while one has errors.
    result = dyn('check', host, '--targets', DESKTOP, check=False)
    assert result.returncode != 0, result.stdout
    assert [line for line in result.stdout.splitlines() if line.startswith('check ')] == \
        [f'check {name}' for name in DESKTOP.split(',')], result.stdout
    assert result.stdout.rstrip().endswith(f'1 of 3 targets ok'), result.stdout
    assert "'math.pi' was removed" in result.stderr or 'math.Pi' in result.stderr, result.stderr

    # fix --targets rewrites every kernel's file; check then passes on each.
    listed = module(root, 'listed')
    result = dyn('fix', listed, '--targets', DESKTOP)
    assert stale(listed) == [], stale(listed)
    assert '3 fixes applied' in result.stdout and '3 of 3 targets ok' in result.stdout, result.stdout
    for name in DESKTOP.split(','):
        dyn('check', listed, '--target', name, '--quiet')

    # --all-targets covers them too; targets without std (bare metal, the
    # browser) may fail the closing check, but every file is fixed.
    everything = module(root, 'everything')
    result = dyn('fix', everything, '--all-targets', check=False)
    assert stale(everything) == [], (stale(everything), result.stdout, result.stderr)
    assert '3 fixes applied' in result.stdout, result.stdout
    lines = [line for line in result.stdout.splitlines() if line.startswith('check ')]
    assert len(lines) >= 20 and 'check x86_64-windows' in lines and 'check riscv64-none' in lines, lines
    result = dyn('check', everything, '--all-targets', check=False)
    assert ' targets ok' in result.stdout.splitlines()[-1], result.stdout

    # The host build still runs after the fix.
    output = root / 'turn'
    dyn('build', listed, '--quiet', '--output', output)
    assert subprocess.run([str(output)], capture_output=True, text=True, timeout=30).stdout.startswith('6.28318'), output

    for arguments, message in ((['check', host, '--targets', 'x86_64-linux,mars'], "unknown target 'mars'"),
                               (['check', host, '--targets', DESKTOP, '--all-targets'], 'give one of'),
                               (['check', host, '--all-targets', '--target', 'x86_64-linux'], 'give one of'),
                               (['build', host, '--all-targets'], 'are for check and fix')):
        result = dyn(*arguments, check=False)
        assert result.returncode == 2 and message in result.stderr, (arguments, result.stdout, result.stderr)
print('PASS fix/check --targets and --all-targets: every kernel\'s #target file is fixed in one run; '
      'each target is reported')
