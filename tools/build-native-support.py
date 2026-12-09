#!/usr/bin/env python3
"""Compile portable freestanding runtime support with the independent compiler."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True, type=Path)
parser.add_argument('--target', required=True)
parser.add_argument('--output', required=True, type=Path)
# runtime/support, or runtime/uefi for the UEFI start runtime's object.
parser.add_argument('--source', default=ROOT/'runtime/support', type=Path)
args = parser.parse_args()
args.output.parent.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix='dyn-support-', dir=args.output.parent) as directory:
    output = Path(directory)/'support'
    # Runtime support stands in for instructions (soft float, 64-bit division
    # on 32-bit targets) and runs inside the panic and fault handlers, so, like
    # the prelude, its arithmetic wraps: an overflow check there would panic
    # from within a panic. Programs keep their default overflow checks.
    subprocess.run([str(args.compiler.resolve()), 'build', str(args.source),
                    '--backend', 'native', '--release', '--shared', '--emit-object',
                    '--no-check-overflow',
                    '--no-link', '--runtime-support', '--target', args.target,
                    '--output', str(output), '--quiet'], check=True)
    os.replace(output.with_suffix('.o'), args.output)
