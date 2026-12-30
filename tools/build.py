#!/usr/bin/env python3
"""Incremental native artifacts for the compiler justfile (no Make dependency)."""
import argparse
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
import json
import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import platform

COMPILER = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', COMPILER/'build')).resolve()

def flags(name, default=''):
    return shlex.split(os.environ.get(name, default))

cc = flags('CC', 'cc')
clang = flags('CLANG', 'clang')
cflags = flags('CFLAGS', '-std=c11 -Wall -Wextra -Wpedantic -Werror -g')
if os.name != 'nt':
    # host.h exposes POSIX helpers even in independently compiled test units.
    cflags += ['-D_POSIX_C_SOURCE=200809L']
version = os.environ.get('DYN_VERSION', '0.1.0-dev')
if not re.fullmatch(r'(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-[0-9A-Za-z]+(?:[.-][0-9A-Za-z]+)*)?', version):
    sys.exit('DYN_VERSION must be a semantic version without build metadata')
if sys.platform == 'darwin':
    cflags += ['-D_DARWIN_C_SOURCE']
cflags += ['-DDYN_VERSION="' + version + '"']
# LLVM is an interchange format only; every compiler uses independent emission.
if os.environ.get('DYN_WITH_LLVM', '0') != '0':
    sys.exit('LLVM backend was removed; omit DYN_WITH_LLVM or set it to 0')
cppflags = flags('CPPFLAGS')
sources = sorted(COMPILER.glob('src/*.c'))
headers = sorted(COMPILER.glob('src/*.h'))
sema_sources = [COMPILER/'src'/name for name in ('sema.c', 'sema_errors.c', 'sema_regions.c', 'sema_maps.c', 'sema_parallel.c', 'sema_ties.c', 'sema_globals.c', 'sema_ctfe.c', 'sema_vet.c', 'sema_borrow.c', 'sema_comptime.c')]
ast_sources = [COMPILER/'src'/name for name in ('ast.c', 'ast_compact.c', 'ast_compact_declarations.c')]
asm_sources = [COMPILER/'src'/name for name in ('asm.c', 'asm_rv.c', 'asm_a64.c', 'asm_x86.c', 'asm_t32.c', 'asm_file.c')]
parser_sources = [COMPILER/'src/parser.c', COMPILER/'src/parser_source.c', COMPILER/'src/snapshot.c']
source_sources = [COMPILER/'src/source.c', COMPILER/'src/prelude_data.c']
board_sources = [COMPILER/'src/board.c', COMPILER/'src/boards_data.c']
frontend = [COMPILER/'src'/name for name in ('frontend.c', 'source_tree.c', 'diagnostic.c', 'target.c', 'pool.c')] + source_sources + sema_sources + ast_sources + asm_sources + parser_sources
artifacts = {}
requires = {}
depfiles = {}
def add(name, inputs, command, needs=(), depfile=None):
    artifacts[name] = (list(map(Path, inputs)), list(map(str, command)))
    requires[name] = list(needs)
    if depfile is not None:
        depfiles[name] = Path(depfile)

if sys.platform in ('win32', 'darwin') or platform.machine() == 'aarch64':
    clang = cc

# One object per source file lets independent units compile in parallel and
# recompiles only edited files.
# CPPFLAGS may carry linker search paths (Homebrew does); clang rejects those
# as unused under -Werror in compile-only commands, so pass them to the link.
def is_link_flag(flag):
    return flag.startswith(('-L', '-l', '-Wl,'))
object_cppflags = [f for f in cppflags if not is_link_flag(f)]
link_cppflags = [f for f in cppflags if is_link_flag(f)]
# GCC's Windows runtime must be static in packaged compilers. This is a
# link option, and Clang's compiler-rt toolchain does not consume it.
if sys.platform == 'win32':
    compiler_version = subprocess.check_output([*cc, '--version'], text=True)
    if 'clang' not in compiler_version.lower():
        link_cppflags += ['-static-libgcc']
    elif not any(flag.startswith('--driver-mode=') for flag in cc):
        # MSYS2 clang64 hardlinks clang.exe and clang++.exe; force C driver mode
        # so NTFS link-name resolution never treats .c inputs as C++.
        cc += ['--driver-mode=gcc']

def compiler_objects(kind, optimize, extra_sources=(), extra_inputs=()):
    del extra_inputs
    names = []
    seen = set()
    for source in [*sources, *extra_sources]:
        if source.stem in seen:
            raise ValueError(f'duplicate C source stem: {source.stem}')
        seen.add(source.stem)
        name = f'obj/{kind}/{source.stem}.o'
        depfile = BUILD/(name + '.d')
        add(name, [source],
            [*cc, *object_cppflags, *cflags, *optimize, '-DDYN_COMPILER_BUILD', f'-I{COMPILER}/src',
             '-MMD', '-MF', depfile, '-c', source, '-o', BUILD/name],
            depfile=depfile)
        names.append(name)
    return names

def compiler_link(name, objects, extra_flags=()):
    add(name, [BUILD/o for o in objects],
        [*cc, *cflags, *extra_flags, *[BUILD/o for o in objects], *link_cppflags, '-pthread', '-o', BUILD/name],
        objects)

def release_flags():
    flags_out = ['-O3', '-g0']
    if sys.platform == 'win32':
        if 'clang' not in compiler_version.lower():
            return ['-O2', '-g0'], ['-O2']
        return flags_out, ['-O3']
    if os.environ.get('DYN_NO_LTO') == '1':
        return flags_out, ['-O3']
    if any(f.startswith('-fsanitize') for f in cflags):
        return flags_out, ['-O3']
    try:
        ver = subprocess.check_output([*cc, '--version'], text=True, stderr=subprocess.STDOUT).lower()
    except OSError:
        return flags_out, ['-O3']
    if 'clang' in ver:
        return ['-O3', '-flto=thin', '-g0'], ['-O3', '-flto=thin']
    if 'gcc' in ver or 'free software foundation' in ver:
        return ['-O3', '-flto=auto', '-g0'], ['-O3', '-flto=auto']
    return flags_out, ['-O3']

# Native emission also bootstraps portable runtime support on every host.
backend = COMPILER/'src/backend'
native_sources = sorted(p for p in backend.glob('*.c') if not p.name.endswith('-unit.c'))
native_inputs = sorted(backend.glob('*.h')) + [COMPILER/'src/elf_class.h']
# The shipped compiler carries symbols but no DWARF; debug the unoptimized build/dyn instead.
rel_compile_flags, rel_link_flags = release_flags()
compiler_link('dyn-release', compiler_objects('release', rel_compile_flags, native_sources, native_inputs), rel_link_flags)
compiler_link('dyn', compiler_objects('debug', [], native_sources, native_inputs))

# Runtime objects are portable build products: no target C compiler/assembler.
NATIVE_STARTUPS = [
    'dynrt_start.o', 'dynrt_release.o', 'dynrt_shared.o',
    'dynrt_riscv64_start.o', 'dynrt_riscv64_release.o', 'dynrt_riscv64_shared.o',
    'dynrt_riscv64_none_start.o', 'dynrt_riscv64_none_release.o',
    'dynrt_riscv32_none_start.o', 'dynrt_riscv32_none_release.o',
    'dynrt_riscv32_none_soft_start.o', 'dynrt_riscv32_none_soft_release.o',
    'dynrt_thumbv7em_none_soft_start.o', 'dynrt_thumbv7em_none_soft_release.o',
    'dynrt_thumbv7em_none_start.o', 'dynrt_thumbv7em_none_release.o',
    'dynrt_nucleo_h753zi_start.o', 'dynrt_nucleo_h753zi_release.o',
    'dynrt_aarch64_start.o', 'dynrt_aarch64_release.o', 'dynrt_aarch64_shared.o',
    'dynrt_windows_start.o', 'dynrt_windows_shared.o', 'dynrt_windows_arm64_start.o', 'dynrt_windows_arm64_shared.o',
    'dynrt_macos_start.o', 'dynrt_macos_shared.o', 'dynrt_macos_x64_start.o', 'dynrt_macos_x64_shared.o',
    'dynrt_riscv64_none_sbi_start.o', 'dynrt_riscv64_none_sbi_release.o',
    'dynrt_aarch64_none_start.o', 'dynrt_aarch64_none_release.o']
# Runtime "none" (a board's runtime = "none"): hooks instead of a start file.
BARE_HOOKS = [f'dynrt_{base}_hooks{suffix}.o' for base in ('aarch64_none', 'riscv64_none', 'riscv64_none_sbi', 'riscv32_none',
              'riscv32_none_soft', 'thumbv7em_none', 'thumbv7em_none_soft') for suffix in ('', '_release')]
BARE_HOOKS += ['dynrt_x86_64_none_hooks.o', 'dynrt_x86_64_none_hooks_release.o']
NATIVE_STARTUPS += BARE_HOOKS
# The UEFI start runtime: x86_64-none with an EFI image and runtime "dyn".
NATIVE_STARTUPS += ['dynrt_x86_64_uefi_start.o', 'dynrt_x86_64_uefi_release.o',
                    'dynrt_aarch64_uefi_start.o', 'dynrt_aarch64_uefi_release.o']
for name in NATIVE_STARTUPS:
    add(name, [COMPILER/'tools/native-runtime.py', *sorted(COMPILER.glob('runtime/*.S'))],
        [sys.executable, COMPILER/'tools/native-runtime.py', '--output', BUILD/name])
NATIVE_SUPPORT = {
    'dynrt_support.o': 'x86_64-linux', 'dynrt_support_pic.o': 'x86_64-linux',
    'dynrt_riscv64_support.o': 'riscv64-linux', 'dynrt_riscv64_support_pic.o': 'riscv64-linux',
    'dynrt_riscv64_none_support.o': 'riscv64-none', 'dynrt_riscv32_none_support.o': 'riscv32-none',
    'dynrt_riscv32_none_soft_support.o': 'riscv32-none-soft',
    'dynrt_thumbv7em_none_soft_support.o': 'thumbv7em-none-soft',
    'dynrt_thumbv7em_none_support.o': 'thumbv7em-none',
    'dynrt_nucleo_h753zi_support.o': 'thumbv7em-none-nucleo-h753zi',
    'dynrt_x86_64_none_support.o': 'x86_64-none',
    'dynrt_aarch64_none_support.o': 'aarch64-none',
    'dynrt_aarch64_support.o': 'aarch64-linux', 'dynrt_aarch64_support_pic.o': 'aarch64-linux',
    'dynrt_windows_support.o': 'x86_64-windows', 'dynrt_windows_arm64_support.o': 'aarch64-windows', 'dynrt_macos_support.o': 'aarch64-macos', 'dynrt_macos_x64_support.o': 'x86_64-macos'}
for name, target in NATIVE_SUPPORT.items():
    compiler = BUILD/('dyn-release.exe' if sys.platform == 'win32' else 'dyn-release')
    add(name, [COMPILER/'tools/build-native-support.py', *sorted(COMPILER.glob('runtime/support/*.dyn')), compiler],
        [sys.executable, COMPILER/'tools/build-native-support.py', '--compiler', compiler,
         '--target', target, '--output', BUILD/name], needs=['dyn-release'])
# The UEFI start runtime's firmware calls, linked only into EFI images on it.
UEFI_SUPPORT = {'dynrt_x86_64_uefi_support.o': 'x86_64-none', 'dynrt_aarch64_uefi_support.o': 'aarch64-none'}
for name, target in UEFI_SUPPORT.items():
    compiler = BUILD/('dyn-release.exe' if sys.platform == 'win32' else 'dyn-release')
    add(name, [COMPILER/'tools/build-native-support.py', *sorted(COMPILER.glob('runtime/uefi/*.dyn')), compiler],
        [sys.executable, COMPILER/'tools/build-native-support.py', '--compiler', compiler, '--source',
         COMPILER/'runtime/uefi', '--target', target, '--output', BUILD/name], needs=['dyn-release'])

add('dyn-sanitize', [*sources, *headers, *native_sources, *native_inputs],
    [*cc, *cppflags, *cflags, '-O1', '-fno-omit-frame-pointer', '-fsanitize=address,undefined', f'-I{COMPILER}/src', *sources, *native_sources, '-pthread', '-o', f'{BUILD}/dyn-sanitize'])

# Wasm runtime objects are generated directly; no target C compiler is needed.
WASM_RUNTIME = ['dynrt_wasm.o', 'dynrt_wasi_start.o', 'dynrt_wasi_support.o']
for name in WASM_RUNTIME:
    add(name, [COMPILER/'tools/wasm-runtime.py'],
        [sys.executable, COMPILER/'tools/wasm-runtime.py', '--output', BUILD/name])
WASM_REGION_RUNTIME = ['dynrt_wasm_region.o']
add('dynrt_wasm_region.o',
    [COMPILER/'tools/build-native-support.py', COMPILER/'runtime/wasm_region/wasm_shims.dyn',
     COMPILER/'runtime/support/region.dyn', BUILD/('dyn-release.exe' if sys.platform == 'win32' else 'dyn-release')],
    [sys.executable, COMPILER/'tools/build-native-support.py',
     '--compiler', BUILD/('dyn-release.exe' if sys.platform == 'win32' else 'dyn-release'),
     '--source', COMPILER/'runtime/wasm_region',
     '--extra-file', COMPILER/'runtime/support/region.dyn',
     '--target', 'wasm32-browser', '--output', BUILD/'dynrt_wasm_region.o'],
    needs=['dyn-release'])

add('cache-failure-test', [f'{COMPILER}/tests/cache-failure.c', f'{COMPILER}/src/cache.c', f'{COMPILER}/src/build.c', *board_sources, f'{COMPILER}/src/target.c', *headers],
    [*cc, *cppflags, *cflags, f'-I{COMPILER}/src', 'tests/cache-failure.c', f'{COMPILER}/src/build.c', *board_sources, f'{COMPILER}/src/target.c', '-pthread', '-o', f'{BUILD}/cache-failure-test'])

add('interface-allocation-test', [f'{COMPILER}/tests/interface-allocation.c', f'{COMPILER}/src/interface.c', *headers],
    [*cc, *cppflags, *cflags, f'-I{COMPILER}/src', 'tests/interface-allocation.c', f'{COMPILER}/src/source_tree.c', *parser_sources, '-o', f'{BUILD}/interface-allocation-test'])

add('module-allocation-test', [f'{COMPILER}/tests/interface-allocation.c', f'{COMPILER}/src/module.c', f'{COMPILER}/src/module_cache.c', f'{COMPILER}/src/pool.c', *headers],
    [*cc, *cppflags, *cflags, '-DTEST_MODULE', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', f'-I{COMPILER}/src', 'tests/interface-allocation.c', f'{COMPILER}/src/module_cache.c', f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/pool.c', *parser_sources, '-pthread', '-o', f'{BUILD}/module-allocation-test'])

add('global-allocation-test', [f'{COMPILER}/tests/global-allocation.c', f'{COMPILER}/src/sema_globals.c', *source_sources, f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/pool.c', *headers],
    [*cc, *cppflags, *cflags, '-D_POSIX_C_SOURCE=200809L', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', f'-I{COMPILER}/src', 'tests/global-allocation.c', *source_sources, f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/pool.c', *parser_sources, '-pthread', '-o', f'{BUILD}/global-allocation-test'])

add('source-failure-test', [f'{COMPILER}/tests/source-failure.c', *source_sources, f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/target.c', f'{COMPILER}/src/pool.c', *headers],
    [*cc, *cppflags, *cflags, '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', f'-I{COMPILER}/src', 'tests/source-failure.c', f'{COMPILER}/src/prelude_data.c', f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/target.c', f'{COMPILER}/src/pool.c', *parser_sources, '-pthread', '-o', f'{BUILD}/source-failure-test'])

add('ast-allocation-test', [f'{COMPILER}/tests/ast-allocation.c', *ast_sources, *source_sources, f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/target.c', f'{COMPILER}/src/pool.c', *headers],
    [*cc, *cppflags, *cflags, '-D_POSIX_C_SOURCE=200809L', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', f'-I{COMPILER}/src', 'tests/ast-allocation.c', *source_sources, f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/target.c', f'{COMPILER}/src/pool.c', *parser_sources, '-pthread', '-o', f'{BUILD}/ast-allocation-test'])

add('module-rewrite-allocation-test', [f'{COMPILER}/tests/module-rewrite-allocation.c', f'{COMPILER}/src/module_rewrite.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/pool.c', *headers],
    [*cc, *cppflags, *cflags, '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', f'-I{COMPILER}/src', 'tests/module-rewrite-allocation.c', *source_sources, f'{COMPILER}/src/source_tree.c', f'{COMPILER}/src/diagnostic.c', f'{COMPILER}/src/target.c', f'{COMPILER}/src/pool.c', *parser_sources, '-pthread', '-o', f'{BUILD}/module-rewrite-allocation-test'])

add('stack-probe-test', [f'{COMPILER}/tests/stack-probe.c', f'{COMPILER}/tests/stack-probe.S', f'{COMPILER}/runtime/windows_stack_probe.S'],
    [*cc, *cppflags, *cflags, 'tests/stack-probe.c', 'tests/stack-probe.S', f'{COMPILER}/runtime/windows_stack_probe.S', '-o', f'{BUILD}/stack-probe-test'])

add('frontend-state-test', [f'{COMPILER}/tests/frontend-state.c', *frontend, *headers],
    [*cc, *cppflags, *cflags, '-D_POSIX_C_SOURCE=200809L', f'-I{COMPILER}/src', f'{COMPILER}/tests/frontend-state.c', *frontend, '-pthread', '-o', f'{BUILD}/frontend-state-test'])

add('frontend-failure-test', [f'{COMPILER}/tests/frontend-failure.c', f'{COMPILER}/tests/fault-alloc.h', *frontend, f'{COMPILER}/src/ir.c', f'{COMPILER}/src/ir_reachability.c', *headers],
    [*cc, *cppflags, *cflags, '-D_POSIX_C_SOURCE=200809L', f'-I{COMPILER}/src', f'{COMPILER}/tests/frontend-failure.c', *frontend, f'{COMPILER}/src/ir.c', f'{COMPILER}/src/ir_reachability.c', '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=strndup', '-o', f'{BUILD}/frontend-failure-test'])

add('analysis-cache-test', [f'{COMPILER}/tests/analysis-cache.c', f'{COMPILER}/tests/fault-alloc.h', f'{COMPILER}/src/analysis_cache.c', *frontend, *headers],
    [*cc, *cppflags, *cflags, '-D_POSIX_C_SOURCE=200809L', f'-I{COMPILER}/src', f'{COMPILER}/tests/analysis-cache.c', f'{COMPILER}/src/analysis_cache.c', *frontend, '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=strndup', '-o', f'{BUILD}/analysis-cache-test'])

add('codegen-failure-test', [f'{COMPILER}/tests/frontend-failure.c', f'{COMPILER}/tests/fault-alloc.h', *frontend, f'{COMPILER}/src/ir.c', f'{COMPILER}/src/ir_reachability.c', *board_sources, f'{COMPILER}/src/codegen.c', f'{COMPILER}/src/link_elf.c', f'{COMPILER}/src/link_script.c', f'{COMPILER}/src/link_macho.c', f'{COMPILER}/src/link_coff.c', f'{COMPILER}/src/link_wasm.c', *[COMPILER/'src'/n for n in ('native_asm.c', 'codegen_wasm.c', 'codegen_wasm_wide.c', 'codegen_wasm_asm.c')], *native_sources, *native_inputs, *headers],
    [*cc, *cppflags, *cflags, '-DTEST_CODEGEN', '-D_POSIX_C_SOURCE=200809L', f'-I{COMPILER}/src', f'{COMPILER}/tests/frontend-failure.c', *frontend, f'{COMPILER}/src/ir.c', f'{COMPILER}/src/ir_reachability.c', *board_sources, f'{COMPILER}/src/codegen.c', f'{COMPILER}/src/link_elf.c', f'{COMPILER}/src/link_script.c', f'{COMPILER}/src/link_macho.c', f'{COMPILER}/src/link_coff.c', f'{COMPILER}/src/link_wasm.c', *[COMPILER/'src'/n for n in ('native_asm.c', 'codegen_wasm.c', 'codegen_wasm_wide.c', 'codegen_wasm_asm.c')], *native_sources, '-pthread', '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=strndup', '-o', f'{BUILD}/codegen-failure-test'])

add('project-failure-test', [f'{COMPILER}/tests/project-failure.c', f'{COMPILER}/tests/fault-alloc.h', *frontend, f'{COMPILER}/src/module.c', f'{COMPILER}/src/module_cache.c', f'{COMPILER}/src/module_rewrite.c', *headers],
    [*cc, *cppflags, *cflags, '-D_POSIX_C_SOURCE=200809L', f'-I{COMPILER}/src', f'{COMPILER}/tests/project-failure.c', *frontend, f'{COMPILER}/src/module.c', f'{COMPILER}/src/module_cache.c', f'{COMPILER}/src/module_rewrite.c', '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=strndup', '-o', f'{BUILD}/project-failure-test'])

add('syntax-cache-test', [f'{COMPILER}/tests/syntax-cache.c', f'{COMPILER}/tests/fault-alloc.h', f'{COMPILER}/src/source_tree.c', *headers],
    [*cc, *cppflags, *cflags, f'-I{COMPILER}/src', 'tests/syntax-cache.c', *parser_sources, '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=strndup', '-o', f'{BUILD}/syntax-cache-test'])

add('scope-index-test', [f'{COMPILER}/tests/scope-index.c', f'{COMPILER}/tests/fault-alloc.h', *headers],
    [*cc, *cppflags, *cflags, f'-I{COMPILER}/src', 'tests/scope-index.c', f'{COMPILER}/src/source_tree.c', *parser_sources, '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=strndup', '-o', f'{BUILD}/scope-index-test'])

add('parser-recovery-test', [COMPILER/'tests/parser-recovery.c', *parser_sources, *headers],
    [*cc, *cflags, '-O1', f'-I{COMPILER}/src', COMPILER/'tests/parser-recovery.c', *parser_sources, '-o', BUILD/'parser-recovery-test'])

add('parser-unit-test', [COMPILER/'tests/parser-unit.c', *parser_sources, *headers],
    [*cc, *cflags, '-O1', f'-I{COMPILER}/src', COMPILER/'tests/parser-unit.c', '-o', BUILD/'parser-unit-test'])
add('parser-snapshot-test', [COMPILER/'tests/parser-snapshot.c', *parser_sources, *headers],
    [*cc, *cflags, '-O1', f'-I{COMPILER}/src', COMPILER/'tests/parser-snapshot.c', '-pthread', '-o', BUILD/'parser-snapshot-test'])

add('dyn-per-file', [*sources, *headers, *native_sources, *native_inputs],
    [*cc, *cppflags, *cflags, f'-I{COMPILER}/src', *sources, *native_sources, '-pthread', '-o', BUILD/'dyn-per-file'])

add('asm-tool', [COMPILER/'tests/asm-tool.c', *asm_sources, *headers],
    [*cc, *cflags, f'-I{COMPILER}/src', COMPILER/'tests/asm-tool.c', *asm_sources, '-o', BUILD/'asm-tool'])
add('build-plan-test', [COMPILER/'tests/build-plan.c', COMPILER/'src/build.c', *headers],
    [*cc, *cppflags, *cflags, f'-I{COMPILER}/src', COMPILER/'tests/build-plan.c', COMPILER/'src/build.c', '-pthread', '-Wl,--wrap=waitpid', '-o', BUILD/'build-plan-test'])
add('interface-test', [COMPILER/'tests/interface-cache.c', *[COMPILER/'src'/n for n in ('interface.c', 'source_tree.c', 'diagnostic.c', 'target.c', 'pool.c')], *source_sources, *headers],
    [*cc, *cppflags, *cflags, f'-I{COMPILER}/src', COMPILER/'tests/interface-cache.c', *[COMPILER/'src'/n for n in ('interface.c', 'source_tree.c', 'diagnostic.c', 'target.c', 'pool.c')], *source_sources, *parser_sources, '-pthread', '-o', BUILD/'interface-test'])

ALL = ['asm-tool', 'dynrt_wasi_start.o', 'dynrt_wasi_support.o', 'dynrt_wasm.o', 'dynrt_wasm_region.o', 'dyn', 'dynrt_start.o', 'dynrt_release.o', 'dynrt_support.o', 'dynrt_support_pic.o', 'dynrt_aarch64_support_pic.o', 'dynrt_shared.o', 'dynrt_aarch64_shared.o', 'dynrt_aarch64_start.o', 'dynrt_aarch64_release.o', 'dynrt_aarch64_support.o', 'dynrt_windows_start.o', 'dynrt_windows_support.o', 'dynrt_macos_start.o', 'dynrt_macos_support.o', 'dynrt_windows_shared.o', 'dynrt_macos_shared.o']


ALL += ['dynrt_windows_arm64_start.o', 'dynrt_windows_arm64_shared.o', 'dynrt_windows_arm64_support.o', 'dynrt_macos_x64_start.o', 'dynrt_macos_x64_shared.o', 'dynrt_macos_x64_support.o']
ALL += ['dynrt_riscv64_start.o', 'dynrt_riscv64_release.o', 'dynrt_riscv64_shared.o', 'dynrt_riscv64_support.o', 'dynrt_riscv64_support_pic.o']
ALL += ['dynrt_riscv64_none_start.o', 'dynrt_riscv64_none_release.o', 'dynrt_riscv64_none_support.o',
        'dynrt_riscv32_none_start.o', 'dynrt_riscv32_none_release.o', 'dynrt_riscv32_none_support.o',
        'dynrt_thumbv7em_none_start.o', 'dynrt_thumbv7em_none_release.o',
        'dynrt_nucleo_h753zi_start.o', 'dynrt_nucleo_h753zi_release.o',
        'dynrt_nucleo_h753zi_support.o', 'dynrt_thumbv7em_none_support.o']
ALL += ['dynrt_riscv32_none_soft_start.o', 'dynrt_riscv32_none_soft_release.o', 'dynrt_riscv32_none_soft_support.o']
ALL += ['dynrt_thumbv7em_none_soft_start.o', 'dynrt_thumbv7em_none_soft_release.o', 'dynrt_thumbv7em_none_soft_support.o']
ALL += ['dynrt_riscv64_none_sbi_start.o', 'dynrt_riscv64_none_sbi_release.o', *BARE_HOOKS, 'dynrt_x86_64_none_support.o',
        'dynrt_x86_64_uefi_start.o', 'dynrt_x86_64_uefi_release.o',
        'dynrt_aarch64_uefi_start.o', 'dynrt_aarch64_uefi_release.o', *UEFI_SUPPORT, 'dynrt_aarch64_none_start.o', 'dynrt_aarch64_none_release.o', 'dynrt_aarch64_none_support.o']
HOST = ['dyn-release', *WASM_RUNTIME, *WASM_REGION_RUNTIME, *NATIVE_STARTUPS, *NATIVE_SUPPORT, *UEFI_SUPPORT]
if sys.platform == 'win32':
    for name, (inputs, command) in artifacts.items():
        if name.startswith('dyn') and not name.endswith('.o'):
            command[-1] += '.exe'


def write_changed(path, text):
    if not path.exists() or path.read_text() != text:
        path.write_text(text)

def parse_depfile(path):
    text = path.read_text()
    text = re.sub(r'\\\r?\n', ' ', text)
    # Target precedes the first ': ' (or ':' at end of line); avoids splitting Windows drive letters.
    match = re.search(r':(?:\s|$)', text)
    if not match:
        return []
    body = text[match.end():]
    deps = []
    token = []
    i = 0
    while i < len(body):
        ch = body[i]
        if ch == '\\' and i + 1 < len(body) and body[i + 1] in ' \t#':
            token.append(body[i + 1])
            i += 2
        elif ch.isspace():
            if token:
                deps.append(''.join(token))
                token = []
            i += 1
        else:
            token.append(ch)
            i += 1
    if token:
        deps.append(''.join(token))
    resolved = []
    for item in deps:
        p = Path(item)
        if not p.is_absolute():
            p = (COMPILER/p).resolve()
        resolved.append(p)
    return resolved

def stat_inputs(paths):
    seen = {}
    for p in paths:
        key = str(p)
        if key not in seen:
            st = p.stat()
            seen[key] = [st.st_mtime_ns, st.st_size]
    return seen

def stamp_fresh(stamp, command):
    try:
        data = json.loads(stamp.read_text())
    except (OSError, ValueError):
        return False
    if data.get('command') != command:
        return False
    recorded = data.get('inputs')
    if not isinstance(recorded, dict):
        return False
    for path_str, sig in recorded.items():
        try:
            st = Path(path_str).stat()
        except OSError:
            return False
        if [st.st_mtime_ns, st.st_size] != sig:
            return False
    return True

def build(name):
    inputs, command = artifacts[name]
    inputs = list(inputs)
    depfile = depfiles.get(name)
    output = BUILD/(name + ('.exe' if sys.platform == 'win32' and name.startswith('dyn') and not name.endswith('.o') else ''))
    stamp = BUILD/(name + '.build.json')
    # Header changes, flags, compiler selection and removed source files invalidate
    # artifacts too. Signatures are written only after a successful command.
    executable = shutil.which(command[0])
    if executable:
        inputs.append(Path(executable).resolve())
    inputs += [Path(__file__), COMPILER/'justfile']
    if depfile is not None:
        if output.is_file() and stamp.is_file() and depfile.is_file() and stamp_fresh(stamp, command):
            return
        print(shlex.join(command), flush=True)
        stamp.unlink(missing_ok=True)
        depfile.unlink(missing_ok=True)
        output.parent.mkdir(parents=True, exist_ok=True)
        depfile.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(command, cwd=COMPILER, check=True)
        all_inputs = inputs + parse_depfile(depfile)
        encoded = json.dumps(dict(command=command, inputs=stat_inputs(all_inputs)), sort_keys=True)
        stamp.write_text(encoded)
        return
    encoded = json.dumps(dict(command=command, inputs=stat_inputs(inputs)), sort_keys=True)
    if output.is_file() and stamp.is_file() and stamp.read_text() == encoded:
        return
    print(shlex.join(command), flush=True)
    stamp.unlink(missing_ok=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(command, cwd=COMPILER, check=True)
    stamp.write_text(encoded)

def build_all(names, jobs):
    # Artifacts write distinct outputs, so anything whose requirements are
    # built can run concurrently. After a failure, finish running work only.
    order = {}
    def visit(name):
        for need in requires[name]:
            visit(need)
        order.setdefault(name)
    for name in names:
        visit(name)
    done, running, failure = set(), {}, None
    with ThreadPoolExecutor(jobs) as pool:
        while order or running:
            if failure is None:
                for name in [n for n in order if all(r in done for r in requires[n])]:
                    del order[name]
                    running[pool.submit(build, name)] = name
            elif not running:
                break
            finished, _ = wait(running, return_when=FIRST_COMPLETED)
            for future in finished:
                name = running.pop(future)
                try:
                    future.result()
                    done.add(name)
                except Exception as error:
                    failure = failure or error
    if failure is not None:
        raise failure

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('targets', nargs='+', choices=[*artifacts, 'all', 'host'])
    parser.add_argument('--jobs', type=int, default=int(os.environ.get('JOBS', os.cpu_count() or 1)))
    args = parser.parse_args()
    BUILD.mkdir(parents=True, exist_ok=True)
    # Serialize writers to the same build directory, including recursive recipes.
    with (BUILD/'.build.lock').open('w') as lock:
        if sys.platform == 'win32':
            import msvcrt
            lock.write('0'); lock.flush(); lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_LOCK, 1)
        else:
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX)
        write_changed(BUILD/'libSystem.tbd', (COMPILER/'runtime/libSystem.tbd').read_text())
        # Android import stubs (dyn-elf-stub text) for #link("android"), #link("log").
        (BUILD/'android').mkdir(exist_ok=True)
        for stub in sorted((COMPILER/'runtime/android').glob('lib*.so')):
            write_changed(BUILD/'android'/stub.name, stub.read_text())
        targets = dict.fromkeys(n for t in args.targets for n in (ALL if t == 'all' else HOST if t == 'host' else [t]))
        build_all(targets, max(1, args.jobs))

if __name__ == '__main__':
    try:
        main()
    except (OSError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
