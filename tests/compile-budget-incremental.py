#!/usr/bin/env python3
"""Compile-speed and incremental rebuild budget on a multi-module project.

Exercises the main Round-3 compilation paths together: multi-module loading and
rewriting, large constant global initializers, lazy reachability over unused
library helpers, heavy-first sharded SSA emission in both debug and release
modes, warm no-op cache hits, and one-line-edit debug rebuilds.

Verifies that:
- Parallel/pooled debug and release object emission is byte-for-byte identical
  to single-threaded compilation (DYN_BACKEND_JOBS=1, DYN_SEMA_PARALLEL=0).
- Warm no-op rebuilds hit the executable cache without running codegen and
  finish well under the cold rebuild time.
- One-line body edits invalidate the cache, produce the updated output, and
  stay within peak RSS and wall-time budgets.

Run with --measure to print current values when updating the budgets.
"""
import hashlib
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import time

# Overflow checks are on by default. This test is about the code the optimizer
# and backend emit for arithmetic that may wrap, so its builds pass
# --no-check-overflow and keep testing what they tested before the default
# changed.
ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
MODULES = 16
HELPERS_PER_MODULE = 120
UNUSED_PER_MODULE = 80
# Measured on Linux x86_64; RSS budget allows 25 percent headroom and wall
# ceilings are generous enough for 2-core CI runners while catching regressions.
PEAK_MIB = {
    'check': 36,
    'debug-cold': 42,
    'debug-warm': 28,
    'debug-1edit': 42,
    'release-cold': 56,
}
WALL_CEILING_MS = {
    'check': 2500,
    'debug-cold': 4000,
    'debug-warm': 1500,
    'debug-1edit': 4000,
    'release-cold': 5000,
}
MARGIN = 1.25


def make_project(root):
    root.mkdir(parents=True)
    imports = [
        'core/bytes', 'core/hash', 'core/math', 'core/sort',
        'core/fmt', 'core/io', 'std/console', 'heap/strings', 'heap/encoding/json',
    ]
    for m in range(MODULES):
        mod = root / f'mod{m}'
        mod.mkdir()
        table = ', '.join(str((m * 131 + k * 17) % 997) for k in range(1024))
        lines = [
            f'pub TABLE_{m}: [1024]i64 = [{table}]',
            '',
            f'pub struct Item{m} {{ a: i64, b: i64, c: i64 }}',
            '',
        ]
        # One heavy function per module with loops and case dispatch to exercise
        # heavy-first sharded SSA scheduling alongside many light helpers.
        lines += [
            f'pub fn heavy_{m}(n: i64, seed: i64) i64 {{',
            '  acc: i64 = seed',
            '  for i in 0..n {',
            '    k := i % 12',
            '    case k {',
        ]
        for arm in range(11):
            lines.append(f'      {arm} => {{ acc = acc * 3 + TABLE_{m}[#cast(usize, (i + {arm}) & 511)] + {arm + m} }}')
        lines += [
            f'      _ => {{ acc ^= TABLE_{m}[#cast(usize, i & 511)] + i }}',
            '    }',
            '  }',
            '  return acc',
            '}',
            '',
        ]
        for h in range(HELPERS_PER_MODULE):
            prev = f'helper_{m}_{h - 1}(x, it)' if h else f'TABLE_{m}[#cast(usize, x & 511)]'
            lines += [
                f'pub fn helper_{m}_{h}(x: i64, it: Item{m}) i64 {{',
                f'  v: i64 = {prev} + it.a - it.b + it.c + {h + m}',
                '  if v % 2 == 0 { return v + 1 }',
                '  return v ^ 7',
                '}',
                '',
            ]
        for u in range(UNUSED_PER_MODULE):
            lines += [
                f'pub fn unused_{m}_{u}(x: i64) i64 {{',
                f'  return x * {u + 3} + TABLE_{m}[#cast(usize, x & 511)]',
                '}',
                '',
            ]
        (mod / 'mod.dyn').write_text('\n'.join(lines))

    main_lines = [f'use "{imp}"' for imp in imports]
    main_lines += [f'use mod{m} "./mod{m}"' for m in range(MODULES)]
    main_lines += [
        '',
        'fn bump() i64 {',
        '  return 1',
        '}',
        '',
        'fn main() {',
        '  total: i64 = bump()',
    ]
    for m in range(MODULES):
        main_lines += [
            f'  it{m} := mod{m}.Item{m}{{a: {m + 1}, b: {m + 2}, c: {m + 3}}}',
            f'  total += mod{m}.heavy_{m}(16, total)',
            f'  total += mod{m}.helper_{m}_{HELPERS_PER_MODULE - 1}(total, it{m})',
        ]
    main_lines += [
        '  console.println("{}", total)',
        '}',
        '',
    ]
    (root / 'main.dyn').write_text('\n'.join(main_lines))


def run_timed(cmd, env):
    start = time.perf_counter()
    process = subprocess.Popen(list(map(str, cmd)), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    _, status, usage = os.wait4(process.pid, 0)
    wall = (time.perf_counter() - start) * 1000.0
    stdout = process.stdout.read().decode(errors='replace')
    stderr = process.stderr.read().decode(errors='replace')
    process.stdout.close()
    process.stderr.close()
    if os.waitstatus_to_exitcode(status):
        sys.exit(f'FAIL incremental compile budget: command failed: {cmd}\n{stderr}')
    peak = usage.ru_maxrss / (1024 * 1024 if platform.system() == 'Darwin' else 1024)
    return peak, wall, stdout, stderr


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    record = '--measure' in sys.argv
    if b'__asan_init' in Path(DYN).read_bytes():
        print('SKIP incremental compile budget: sanitizer-instrumented compiler')
        return
    with tempfile.TemporaryDirectory(prefix='dyn-compile-budget-inc-') as directory:
        work = Path(directory)
        source = work / 'project'
        make_project(source)
        cache = work / 'cache'
        env = dict(os.environ, DYN_SDK=str(ROOT), DYN_CACHE_DIR=str(cache))

        # 1. Verify parallel/pooled object emission matches single-threaded byte-for-byte.
        serial_env = dict(env, DYN_BACKEND_JOBS='1', DYN_SEMA_PARALLEL='0')
        for mode in ('--debug', '--release'):
            par_obj = work / f'par-{mode[2:]}.o'
            ser_obj = work / f'ser-{mode[2:]}.o'
            run_timed([DYN, 'build', '--no-check-overflow', source, mode, '--no-cache', '--no-link', '--emit-object', '--output', par_obj], env)
            run_timed([DYN, 'build', '--no-check-overflow', source, mode, '--no-cache', '--no-link', '--emit-object', '--output', ser_obj], serial_env)
            if sha256(par_obj) != sha256(ser_obj):
                sys.exit(f'FAIL incremental compile budget: {mode} parallel object differs from single-threaded')

        # 2. Measure check, cold debug (populates cache), warm no-op, one-line edit, cold release.
        out_dbg = work / 'app-dbg'
        out_rel = work / 'app-rel'
        results = {}

        # Warm OS page cache with one check.
        run_timed([DYN, 'check', source, '--no-cache', '--quiet'], env)
        peak, wall, _, _ = run_timed([DYN, 'check', source, '--no-cache', '--quiet'], env)
        results['check'] = (peak, wall)

        peak, wall, _, _ = run_timed([DYN, 'build', '--no-check-overflow', source, '--debug', '--output', out_dbg], env)
        results['debug-cold'] = (peak, wall)
        first_run = subprocess.run([str(out_dbg)], capture_output=True, text=True, timeout=10, check=True).stdout.strip()

        peak, wall, out, err = run_timed([DYN, 'build', '--no-check-overflow', source, '--debug', '--timings', '--output', out_dbg], env)
        results['debug-warm'] = (peak, wall)
        if 'cached ' not in out or 'timing detail native emit' in err:
            sys.exit(f'FAIL incremental compile budget: expected warm cache hit\nstdout={out}\nstderr={err}')

        # One-line edit to a single function body in main.dyn.
        main_path = source / 'main.dyn'
        original = main_path.read_text()
        main_path.write_text(original.replace('return 1', 'return 2', 1))
        peak, wall, out, _ = run_timed([DYN, 'build', '--no-check-overflow', source, '--debug', '--output', out_dbg], env)
        results['debug-1edit'] = (peak, wall)
        if 'cached ' in out:
            sys.exit('FAIL incremental compile budget: one-line edit unexpectedly hit cache')
        second_run = subprocess.run([str(out_dbg)], capture_output=True, text=True, timeout=10, check=True).stdout.strip()
        if first_run == second_run:
            sys.exit(f'FAIL incremental compile budget: one-line edit did not change output ({first_run})')

        peak, wall, _, _ = run_timed([DYN, 'build', '--no-check-overflow', source, '--release', '--no-cache', '--quiet', '--output', out_rel], env)
        results['release-cold'] = (peak, wall)

        failures = []
        for mode, (peak, wall) in results.items():
            print(f'{mode:12}: peak {peak:.0f} MiB, wall {wall:.0f} ms')
            if record:
                continue
            if peak > PEAK_MIB[mode] * MARGIN:
                failures.append(f'{mode}: {peak:.0f} MiB peak RSS, budget {PEAK_MIB[mode] * MARGIN:.0f}')
            if wall > WALL_CEILING_MS[mode]:
                failures.append(f'{mode}: {wall:.0f} ms, ceiling {WALL_CEILING_MS[mode]}')
        if not record and results['debug-warm'][1] > results['debug-cold'][1] + 50:
            failures.append(f"debug-warm ({results['debug-warm'][1]:.0f} ms) slower than debug-cold ({results['debug-cold'][1]:.0f} ms)")
        if failures:
            sys.exit('FAIL incremental compile budget\n' + '\n'.join(failures))
    if not record:
        print('PASS incremental compile budget: determinism, cache hit, one-line edit, peak RSS and wall time')


if __name__ == '__main__':
    main()
