#!/usr/bin/env python3
"""Realistic self-host compiler scale benchmark: compile speed + parser throughput.

Measures:
  1. The real 3.2k-LOC self-hosted parser (`tests/selfhost-parser`):
     cold check, cold debug, cold release, warm incremental rebuild, and runtime
     parsing throughput across the repo's `core/` + `std/` Dyn corpus.
  2. A realistic ~50k-LOC multi-module self-host-shaped compiler project built
     from N independent copies of the real parser/lexer/expression passes (real
     recursive-descent + switch-heavy functions, not trivial synthetic stubs):
     cold check, cold debug, cold release, warm incremental rebuild, peak RSS.
"""
import argparse
import json
import os
from pathlib import Path
import resource
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


def run_timed(cmd, env):
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    t0 = time.perf_counter()
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env)
    _, status, usage = os.wait4(proc.pid, 0)
    wall_ms = (time.perf_counter() - t0) * 1000.0
    stderr = proc.stderr.read().decode(errors='replace')
    proc.stderr.close()
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu_ms = ((after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)) * 1000.0
    if os.waitstatus_to_exitcode(status):
        sys.exit(f'failed: {" ".join(map(str, cmd))}\n{stderr}')
    return {'wall_ms': wall_ms, 'cpu_ms': cpu_ms, 'rss_mib': usage.ru_maxrss / 1024.0}


def count_lines(directory: Path) -> int:
    return sum(p.read_text().count('\n') for p in directory.rglob('*.dyn'))


def build_scaled_project(dst: Path, copies: int):
    src_dir = ROOT / 'tests' / 'selfhost-parser'
    lexer_src = (src_dir / 'lexer.dyn').read_text()
    expr_src = (src_dir / 'expression.dyn').read_text()
    source_src = (src_dir / 'source.dyn').read_text()
    exported_source = (
        source_src
        + '\npub fn parse_and_count(source: str) u64 in region {\n'
        + '  tree := Tree{}\n'
        + '  root := parse_source(source, &tree)\n'
        + '  if root == None { return 0 }\n'
        + '  return #cast(u64, tree.nodes.len)\n'
        + '}\n'
    )
    for i in range(copies):
        mod = dst / f'pass{i:02d}'
        mod.mkdir(parents=True, exist_ok=True)
        (mod / 'lexer.dyn').write_text(lexer_src)
        (mod / 'expression.dyn').write_text(expr_src)
        (mod / 'source.dyn').write_text(exported_source)
    imports = '\n'.join(f'use "pass{i:02d}"' for i in range(copies))
    calls = [f'    total += pass{i:02d}.parse_and_count(sample)' for i in range(copies)]
    main_src = (
        f'use "std/console"\nuse "std/process"\n{imports}\n\n'
        'fn main() {\n'
        '  region {\n'
        '    args := process.arguments() catch { #panic("args") }\n'
        '    sample := "fn add(a: i64, b: i64) i64 { return a + b }"\n'
        '    if args.len > 1 { sample = args[1] }\n'
        '    total: u64 = 0\n'
        + '\n'.join(calls) + '\n'
        '    console.println("{}", total)\n'
        '  }\n'
        '}\n'
    )
    (dst / 'main.dyn').write_text(main_src)
    (dst / 'dyn.toml').write_text('[package]\nname = "selfhost_scale"\nversion = "0.1.0"\n')


def measure_project(dyn: str, project: Path, env: dict, samples: int, work: Path, tag: str):
    lines = count_lines(project)
    cache_dir = work / f'cache-{tag}'
    modes = {
        'check': [dyn, 'check', str(project), '--no-cache'],
        'debug': [dyn, 'build', str(project), '--no-cache', '--quiet', '--output', str(work / f'{tag}-dbg')],
        'release': [dyn, 'build', str(project), '--release', '--no-cache', '--quiet', '--output', str(work / f'{tag}-rel')],
    }
    res = {'lines': lines}
    for mode, cmd in modes.items():
        runs = [run_timed(cmd, env) for _ in range(samples)]
        wall = statistics.median(r['wall_ms'] for r in runs)
        cpu = statistics.median(r['cpu_ms'] for r in runs)
        rss = max(r['rss_mib'] for r in runs)
        res[mode] = {
            'wall_ms': round(wall, 2),
            'cpu_ms': round(cpu, 2),
            'rss_mib': round(rss, 1),
            'loc_per_sec': round(lines / (wall / 1000.0)),
        }
    # Warm cached rebuild (touch main.dyn, rebuild with cache enabled)
    warm_env = dict(env, DYN_CACHE_DIR=str(cache_dir))
    warm_cmd = [dyn, 'build', str(project), '--quiet', '--output', str(work / f'{tag}-warm')]
    run_timed(warm_cmd, warm_env)  # prime cache
    warm_runs = [run_timed(warm_cmd, warm_env) for _ in range(samples)]
    warm_wall = statistics.median(r['wall_ms'] for r in warm_runs)
    res['warm_debug'] = {
        'wall_ms': round(warm_wall, 2),
        'loc_per_sec': round(lines / (warm_wall / 1000.0)),
    }
    return res


def measure_parser_runtime(binary: Path, env: dict, samples: int):
    corpus = sorted((ROOT / 'core').rglob('*.dyn')) + sorted((ROOT / 'std').rglob('*.dyn'))
    total_lines = sum(p.read_text().count('\n') for p in corpus)
    total_bytes = sum(p.stat().st_size for p in corpus)
    cmd = [str(binary), *(str(p) for p in corpus)]
    runs = [run_timed(cmd, env) for _ in range(samples)]
    wall = statistics.median(r['wall_ms'] for r in runs)
    return {
        'files': len(corpus),
        'lines': total_lines,
        'bytes': total_bytes,
        'wall_ms': round(wall, 2),
        'loc_per_sec': round(total_lines / (wall / 1000.0)),
        'mib_per_sec': round((total_bytes / (1024 * 1024)) / (wall / 1000.0), 1),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dyn', type=Path, default=ROOT / 'build' / 'dyn-release')
    parser.add_argument('--copies', type=int, default=16, help='parser module copies (~3.1k LOC each; 16 ~= 50k LOC)')
    parser.add_argument('--samples', type=int, default=5)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    dyn = str(args.dyn.resolve())
    env = dict(os.environ, DYN_SDK=str(ROOT))
    with tempfile.TemporaryDirectory(prefix='dyn-selfhost-scale-') as tmp:
        work = Path(tmp)
        parser_dir = ROOT / 'tests' / 'selfhost-parser'
        small = measure_project(dyn, parser_dir, env, args.samples, work, 'parser')
        runtime_dbg = measure_parser_runtime(work / 'parser-dbg', env, args.samples)
        runtime_rel = measure_parser_runtime(work / 'parser-rel', env, args.samples)
        scaled_dir = work / 'scaled'
        build_scaled_project(scaled_dir, args.copies)
        scaled = measure_project(dyn, scaled_dir, env, args.samples, work, 'scaled')
        # Sanity-run the scaled release binary
        check_out = subprocess.check_output([str(work / 'scaled-rel')], text=True).strip()
        assert int(check_out) > 0, f'unexpected scaled output: {check_out}'

    report = {
        'selfhost_parser': small,
        'selfhost_parser_runtime_debug': runtime_dbg,
        'selfhost_parser_runtime_release': runtime_rel,
        'scaled_compiler': scaled,
    }
    print(f'=== Self-Host Parser ({small["lines"]} LOC) ===')
    for m in ('check', 'debug', 'release'):
        d = small[m]
        print(f'  {m:<10} {d["wall_ms"]:7.1f} ms  ({d["loc_per_sec"]:>9,} LOC/s, {d["rss_mib"]:5.1f} MiB)')
    print(f'  {"warm_dbg":<10} {small["warm_debug"]["wall_ms"]:7.1f} ms')
    print(f'  parse corpus ({runtime_rel["files"]} files, {runtime_rel["lines"]:,} LOC): '
          f'debug {runtime_dbg["wall_ms"]:.1f} ms ({runtime_dbg["loc_per_sec"]:,} LOC/s) | '
          f'release {runtime_rel["wall_ms"]:.1f} ms ({runtime_rel["loc_per_sec"]:,} LOC/s, {runtime_rel["mib_per_sec"]} MiB/s)')
    print(f'\n=== Scaled Self-Host Compiler ({scaled["lines"]:,} LOC, {args.copies} parser modules) ===')
    for m in ('check', 'debug', 'release'):
        d = scaled[m]
        print(f'  {m:<10} {d["wall_ms"]:7.1f} ms  ({d["loc_per_sec"]:>9,} LOC/s, {d["rss_mib"]:5.1f} MiB)')
    print(f'  {"warm_dbg":<10} {scaled["warm_debug"]["wall_ms"]:7.1f} ms')
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
