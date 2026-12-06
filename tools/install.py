#!/usr/bin/env python3
"""Install compiler artifacts and SDK sources, or clean the selected build directory."""
import os
from pathlib import Path
import shutil
import sys

COMPILER = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', COMPILER/'build')).resolve()
if sys.argv[1:] == ['--clean']:
    if BUILD in (Path('/'), COMPILER) or COMPILER.is_relative_to(BUILD):
        sys.exit('Refusing unsafe BUILD for clean')
    if BUILD.exists():
        shutil.rmtree(BUILD)
else:
    prefix = Path(os.environ.get('DESTDIR', '') + os.environ.get('PREFIX', '/usr/local'))
    for relative in ('bin', 'lib/dyn', 'share/dyn'):
        (prefix/relative).mkdir(parents=True, exist_ok=True)
    programs = {'dyn': BUILD/'dyn-release', 'dyn-query': COMPILER/'tools/dyn-query.py',
                'dyn-sandbox': COMPILER/'tools/dyn-sandbox.py', 'dyn-browser-ffmpeg': COMPILER/'tools/setup-browser-ffmpeg.py',
                'dyn-bind': COMPILER/'tools/dyn-bind.py', 'dyn-build-vendors': COMPILER/'tools/build-vendors.py',
                'dyn-bind-vendors': COMPILER/'tools/bind-vendors.py', 'dyn-raw-bind': COMPILER/'tools/vendor-bindings.py'}
    host_only = '--host' in sys.argv
    if host_only:
        programs = {'dyn.exe' if os.name == 'nt' else 'dyn': BUILD/('dyn-release.exe' if os.name == 'nt' else 'dyn-release')}
    for name, source in programs.items():
        destination = prefix/'bin'/name
        shutil.copyfile(source, destination)
        destination.chmod(0o755)
    # Use the build manifest's runtime list rather than a glob that could package stale objects.
    from build import ALL, HOST
    for name in (HOST if host_only else ALL):
        if name.startswith('dynrt_'):
            destination = prefix/'lib/dyn'/name
            shutil.copyfile(BUILD/name, destination)
            destination.chmod(0o644)
    shutil.copy2(COMPILER/'runtime/libSystem.tbd', prefix/'lib/dyn/libSystem.tbd')
    (prefix/'lib/dyn/android').mkdir(parents=True, exist_ok=True)
    for stub in sorted((COMPILER/'runtime/android').glob('lib*.so')):
        shutil.copy2(stub, prefix/'lib/dyn/android'/stub.name)
    for license_file in ('LICENSE', 'LICENSE-MIT', 'LICENSE-APACHE', 'THIRD_PARTY_NOTICES.md'):
        shutil.copy2(COMPILER/license_file, prefix/'share/dyn'/license_file)
    for library in ('core', 'heap', 'std', 'vendor', 'boards'):
        shutil.copytree(COMPILER/library, prefix/'share/dyn'/library, dirs_exist_ok=True)
    (prefix/'share/gdb').mkdir(parents=True, exist_ok=True)
    shutil.copy2(COMPILER/'tools/debugger/dyn_gdb.py', prefix/'share/gdb/dyn.py')
