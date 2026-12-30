#!/usr/bin/env python3
"""Compile-cost budget for generic call sites: peak RSS and a wall-time ceiling.

Arena code calls generic functions everywhere (mem.push<T>, push_array<T>).
A parallel semantic worker cannot instantiate generics: it gives such a body
back to be checked serially, and the errors that follow from giving up must
cost nothing. They once located each error in the source (a scan from the
start of the file) and probed its module directory, which made a module of a
few thousand generic call sites quadratic: this project's check took 91 MiB
and 0.21 s (a 2 MB module of 4000 such functions: 200 MiB and 2.3 s), now
39 MiB and 0.08 s.

Peak RSS barely depends on the host, so its budget sits 25 percent above the
measured value; wall time only catches gross slowdowns. Run with --measure
to print current values when updating the budgets.
"""
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT/'build/dyn-release')).resolve())
FUNCTIONS = 3000
# Measured on 2 to 32 cores; the budget allows 25 percent more.
PEAK_MIB = {'check': 40, '--debug': 58}
WALL_CEILING_MS = {'check': 1500, '--debug': 2500}
MARGIN = 1.25


def project(root):
    root.mkdir(parents=True)
    lines = ['use "std/console"', '',
             'struct Record { a: u64, b: u32, name: []const u8, weight: f64 }', '',
             'fn alloc_one<T>() *T in region { return #alloc(T) }',
             'fn alloc_many<T>(n: usize) []T in region { return #alloc_many(T, n) }', '']
    for i in range(FUNCTIONS):
        lines += [f'fn work{i}(items: []Record, seed: u64) u64 in region {{',
                  '  total: u64 = seed',
                  '  for r, k in items {',
                  f'    if r.b % 3 == 0 {{ total += r.a * {i % 7 + 1} }} else {{ total = total * 31 + #cast(u64, k) }}',
                  '  }',
                  '  extra := alloc_many<u64>(8)',
                  '  one := alloc_one<Record>()',
                  '  extra[0] = total + #cast(u64, one.b)',
                  '  return extra[0]',
                  '}', '']
    lines += ['fn main() {', '  region {',
              '    items := alloc_many<Record>(4)', '    total: u64 = 0']
    lines += [f'    total += work{i}(items, total)' for i in range(FUNCTIONS)]
    lines += ['    console.println("{}", total)', '  }', '}', '']
    (root/'main.dyn').write_text('\n'.join(lines))


def measure(mode, source, work):
    command = [DYN, 'check', source, '--no-cache'] if mode == 'check' else \
        [DYN, 'build', source, mode, '--no-cache', '--no-link', '--emit-object', '--output', work/'out']
    env = dict(os.environ, DYN_SDK=str(ROOT))
    start = time.perf_counter()
    process = subprocess.Popen(list(map(str, command)), env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    _, status, usage = os.wait4(process.pid, 0)
    wall = (time.perf_counter() - start) * 1000
    stderr = process.stderr.read().decode(errors='replace')
    process.stderr.close()
    if os.waitstatus_to_exitcode(status):
        sys.exit(f'FAIL generic compile budget {mode}: compiler failed\n{stderr}')
    peak = usage.ru_maxrss / (1024 * 1024 if platform.system() == 'Darwin' else 1024)
    return peak, wall


def main():
    record = '--measure' in sys.argv
    if b'__asan_init' in Path(DYN).read_bytes():
        print('SKIP generic compile budget: sanitizer-instrumented compiler')
        return
    with tempfile.TemporaryDirectory(prefix='dyn-compile-budget-generics-') as directory:
        work = Path(directory)
        source = work/'project'
        project(source)
        failures = []
        for mode in PEAK_MIB:
            # The first run warms the file cache.
            measure(mode, source, work)
            peak, wall = measure(mode, source, work)
            print(f'{mode}: peak {peak:.0f} MiB, wall {wall:.0f} ms')
            if record:
                continue
            if peak > PEAK_MIB[mode] * MARGIN:
                failures.append(f'{mode}: {peak:.0f} MiB peak RSS, budget {PEAK_MIB[mode] * MARGIN:.0f}')
            if wall > WALL_CEILING_MS[mode]:
                failures.append(f'{mode}: {wall:.0f} ms, ceiling {WALL_CEILING_MS[mode]}')
        if failures:
            sys.exit('FAIL generic compile budget\n' + '\n'.join(failures))
    if not record:
        print('PASS generic compile budget: peak RSS and wall time')


if __name__ == '__main__':
    main()
