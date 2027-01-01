#!/usr/bin/env python3
"""Build the standalone native backend and its unit tests against the frontend."""
import os
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
BUILD.mkdir(parents=True, exist_ok=True)
sources = ['frontend.c', 'ast.c', 'ast_compact.c', 'ast_compact_declarations.c',
           'asm.c', 'asm_rv.c', 'asm_a64.c', 'asm_x86.c', 'asm_t32.c', 'asm_file.c',
           'sema.c', 'sema_ctfe.c', 'sema_errors.c', 'sema_regions.c', 'sema_maps.c', 'sema_parallel.c', 'sema_ties.c', 'sema_globals.c', 'checker_host.c', 'sema_borrow.c', 'sema_comptime.c', 'source.c', 'prelude_data.c',
           'source_tree.c', 'diagnostic.c', 'target.c', 'pool.c', 'ir.c', 'ir_reachability.c', 'parser.c', 'parser_source.c', 'snapshot.c']
backend_dir = ROOT / 'src/backend'
backend_sources = sorted(
    str(p) for p in backend_dir.glob('*.c')
    if p.name not in ('compiler.c', 'reentrant-unit.c', 'output-unit.c')
)
command = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O2', '-g',
           '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-D_POSIX_C_SOURCE=200809L',
           '-DDYN_BACKEND_STANDALONE_MAIN',
           *shlex.split(os.environ.get('CFLAGS', '')),
           '-I' + str(ROOT / 'src'),
           *backend_sources,
           *(str(ROOT / 'src' / name) for name in sources),
           '-pthread', '-ldl', '-o', str(BUILD / 'scalar-backend')]
subprocess.run(command, check=True)

# The native unit exercises multiple emissions in one process and concurrent calls.
unit = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O2', '-g',
        '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-D_POSIX_C_SOURCE=200809L',
        '-DDYN_BACKEND_TEST_ALLOC',
        *shlex.split(os.environ.get('CFLAGS', '')),
        '-I' + str(ROOT / 'src'),
        str(backend_dir / 'reentrant-unit.c'),
        *backend_sources,
        *(str(ROOT / 'src' / name) for name in sources),
        '-pthread', '-ldl', '-o', str(BUILD / 'backend-reentrant-test')]
subprocess.run(unit, check=True)
subprocess.run([str(BUILD / 'backend-reentrant-test')], check=True)

output_unit = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O2', '-g',
               '-Wall', '-Wextra', '-Wpedantic', '-Werror',
               *shlex.split(os.environ.get('CFLAGS', '')),
               str(ROOT / 'src/backend' / 'output-unit.c'), '-pthread',
               '-o', str(BUILD / 'backend-output-test')]
subprocess.run(output_unit, check=True)
subprocess.run([str(BUILD / 'backend-output-test')], check=True)
