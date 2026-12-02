#!/usr/bin/env python3
"""Build the documentation site: compile docs/site and run it on the repository.

usage: docs/site/build.py [OUTPUT]   (default: build/site)

DYN names the compiler (default: build/dyn-release, then dyn on PATH). The
generator is the Dyn program in docs/site; this script only builds and runs it.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def compiler():
    named = os.environ.get('DYN')
    if named:
        return named
    local = ROOT / 'build/dyn-release'
    return str(local) if local.is_file() else (shutil.which('dyn') or 'dyn')


def build(output):
    output = Path(output).resolve()
    dyn = compiler()
    with tempfile.TemporaryDirectory(prefix='dyn-site-') as temporary:
        temp = Path(temporary)
        extra = temp / 'extra'
        subprocess.run([sys.executable, str(ROOT / 'tools/site_api.py'), str(extra), dyn],
                       check=True, cwd=ROOT)
        generator = temp / 'site'
        subprocess.run([dyn, 'build', str(ROOT / 'docs/site'), '--release', '--quiet',
                        '--output', str(generator)], check=True)
        if output.exists():
            shutil.rmtree(output)
        output.mkdir(parents=True)
        subprocess.run([str(generator), str(ROOT), str(output), str(extra)], check=True)
    return output


if __name__ == '__main__':
    print(build(sys.argv[1] if len(sys.argv) > 1 else ROOT / 'build/site'))
