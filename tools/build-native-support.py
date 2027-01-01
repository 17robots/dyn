#!/usr/bin/env python3
"""Compile portable freestanding runtime support with the independent compiler."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True, type=Path)
parser.add_argument('--target', required=True)
parser.add_argument('--output', required=True, type=Path)
# runtime/support, or runtime/uefi for the UEFI start runtime's object.
parser.add_argument('--source', default=ROOT/'runtime/support', type=Path)
parser.add_argument('--extra-file', action='append', default=[], type=Path)
args = parser.parse_args()
args.output.parent.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix='dyn-support-', dir=args.output.parent) as directory:
    source = args.source
    if args.extra_file:
        staged = Path(directory)/'src'
        shutil.copytree(args.source, staged)
        for extra in args.extra_file:
            shutil.copy2(extra, staged/extra.name)
        source = staged
    output = Path(directory)/'support'
    # Runtime support is checked like any program: its intentional wrapping is
    # marked #wrapping, so a failed check here is a real bug, reported once.
    # Skip pluggable checkers during bootstrap so building dynrt_support_pic.o
    # with dyn-stage0 cannot circularly require dynrt_support_pic.o itself.
    env = dict(os.environ)
    env['DYN_SKIP_CHECKERS'] = '1'
    env['DYN_SDK'] = str(ROOT)
    subprocess.run([str(args.compiler.resolve()), 'build', str(source),
                    '--release', '--shared', '--emit-object',
                    '--no-link', '--runtime-support', '--target', args.target,
                    '--output', str(output), '--quiet'], env=env, check=True)
    os.replace(output.with_suffix('.o'), args.output)
