#!/usr/bin/env python3
"""Build the Dyn Book: compile examples/08-site and run it on the chapters.

usage: docs/book/build.py [OUTPUT]   (default: build/book)

DYN names the compiler (default: build/dyn-release, then dyn on PATH). The
site is plain HTML: index.html links every chapter, sorted by title.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CHAPTERS = ROOT / 'docs/book/chapters'


def compiler():
    named = os.environ.get('DYN')
    if named:
        return named
    local = ROOT / 'build/dyn-release'
    return str(local) if local.is_file() else (shutil.which('dyn') or 'dyn')


def build(output):
    output = Path(output).resolve()
    with tempfile.TemporaryDirectory(prefix='dyn-book-') as temporary:
        site = Path(temporary) / 'site'
        subprocess.run([compiler(), 'build', str(ROOT / 'examples/08-site'), '--release', '--quiet',
                        '--output', str(site)], check=True)
        if output.exists():
            shutil.rmtree(output)
        output.mkdir(parents=True)
        subprocess.run([str(site), str(CHAPTERS), str(output)], check=True)
    return output


if __name__ == '__main__':
    print(build(sys.argv[1] if len(sys.argv) > 1 else ROOT / 'build/book'))
