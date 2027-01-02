#!/usr/bin/env python3
"""Regression benchmark harness: Dyn (--release / --opt-level 3) vs Clang -O3 & GCC -O3.

Covers:
  - 6 compute kernels in tools/bench/{bodies,fib,hash,matmul,points,sieve}
  - 4 extended workloads from tools/bench/extended.py (sort, map, utf8, allocate)

Verifies identical checksums across all builds, alternates run order to reduce
host drift, records Dyn spill slots / instruction counts, and supports --compare
against a saved JSON baseline as well as optional --aarch64 cross-compile +
qemu-aarch64 checksum & instruction-count verification.
"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import extended as ext_mod  # noqa: E402

EXTENDED_CASES = [
    ('sort', ['sort', '32768', '16', '7']),
    ('map', ['map', '16384', '16', '11']),
    ('utf8', ['utf8', '32768', '32', '13']),
    ('allocate', ['allocate', '16384', '16', '17']),
]

EXTENDED_DYN = r'''
use "std/console"
use "std/process"
use "core/sort"
use "core/bytes"

fn number(text: []const u8) usize {
  value: usize = 0
  for b in text {
    value = value * 10 + #cast(usize, b - 48)
  }
  return value
}

fn next(x: *u32) u32 {
  x.* = #wrapping(x.* * 1664525 + 1013904223)
  return x.*
}

fn sort_mode(n: usize, rounds: usize, seed: u32) u64 {
  sum: u64 = 0
  region {
    v := #alloc_many(u32, n)
    for r in 0..rounds {
      x := #wrapping(seed + #cast(u32, r))
      for i in 0..n {
        v[i] = next(&x)
      }
      sort.sort(v)
      for i in 0..n {
        sum = #wrapping(sum + #cast(u64, v[i]) * #cast(u64, i + 1))
      }
    }
  }
  return sum
}

fn map_mode(n: usize, rounds: usize, seed: u32) u64 {
  sum: u64 = 0
  capacity: usize = 1
  for capacity < n * 2 {
    capacity *= 2
  }
  region {
    k := #alloc_many(u32, capacity)
    v := #alloc_many(u32, capacity)
    input := #alloc_many(u32, n)
    for r in 0..rounds {
      for i in 0..capacity {
        k[i] = 0
        v[i] = 0
      }
      x := #wrapping(seed + #cast(u32, r))
      for i in 0..n {
        key := 1 + (next(&x) >> 8) % #cast(u32, n * 8)
        input[i] = key
        p := #cast(usize, #wrapping(key * 2654435761)) & (capacity - 1)
        for k[p] != 0 && k[p] != key {
          p = (p + 1) & (capacity - 1)
        }
        k[p] = key
        v[p] += 1
      }
      for p in 0..capacity {
        sum = #wrapping(sum + #cast(u64, k[p]) * #cast(u64, v[p]))
      }
      for key in input {
        p := #cast(usize, #wrapping(key * 2654435761)) & (capacity - 1)
        for k[p] != key {
          p = (p + 1) & (capacity - 1)
        }
        sum = #wrapping(sum + #cast(u64, key) * #cast(u64, v[p]))
      }
    }
  }
  return sum
}

fn utf8_mode(n: usize, rounds: usize, seed: u32) u64 {
  sum: u64 = 0
  region {
    v := #alloc_many(u8, n * 4)
    used: usize = 0
    x := seed
    for j in 0..n {
      c := next(&x) % 1112064
      if c >= 55296 {
        c += 2048
      }
      if c < 128 {
        v[used] = #cast(u8, c)
        used += 1
      } else if c < 2048 {
        v[used] = #cast(u8, 192 | (c >> 6))
        v[used + 1] = #cast(u8, 128 | (c & 63))
        used += 2
      } else if c < 65536 {
        v[used] = #cast(u8, 224 | (c >> 12))
        v[used + 1] = #cast(u8, 128 | ((c >> 6) & 63))
        v[used + 2] = #cast(u8, 128 | (c & 63))
        used += 3
      } else {
        v[used] = #cast(u8, 240 | (c >> 18))
        v[used + 1] = #cast(u8, 128 | ((c >> 12) & 63))
        v[used + 2] = #cast(u8, 128 | ((c >> 6) & 63))
        v[used + 3] = #cast(u8, 128 | (c & 63))
        used += 4
      }
    }
    for r in 0..rounds {
      i: usize = 0
      for i < used {
        c := #cast(u32, v[i])
        i += 1
        more: usize = 0
        if c >= 240 {
          c &= 7
          more = 3
        } else if c >= 224 {
          c &= 15
          more = 2
        } else if c >= 192 {
          c &= 31
          more = 1
        }
        for j in 0..more {
          c = (c << 6) | #cast(u32, v[i] & 63)
          i += 1
        }
        sum = #wrapping(sum + #cast(u64, c))
      }
    }
  }
  return sum
}

fn allocate_mode(n: usize, rounds: usize, seed: u32) u64 {
  sum: u64 = 0
  for r in 0..rounds {
    region {
      blocks := #alloc_many([]u64, n)
      x := #wrapping(seed + #cast(u32, r))
      for i in 0..n {
        blocks[i] = #alloc_many(u64, 8)
        blocks[i][0] = #cast(u64, next(&x))
        blocks[i][7] = #cast(u64, next(&x))
      }
      for b in blocks {
        sum = #wrapping(sum + b[0] + b[7])
      }
    }
  }
  return sum
}

fn main() {
  region {
    args := process.arguments() catch { #panic("args") }
    mode := args[1]
    n := number(args[2])
    rounds := number(args[3])
    seed := #cast(u32, number(args[4]))
    sum: u64 = 0
    if bytes.equal(mode, "sort") {
      sum = sort_mode(n, rounds, seed)
    } else if bytes.equal(mode, "map") {
      sum = map_mode(n, rounds, seed)
    } else if bytes.equal(mode, "utf8") {
      sum = utf8_mode(n, rounds, seed)
    } else if bytes.equal(mode, "allocate") {
      sum = allocate_mode(n, rounds, seed)
    } else {
      #panic("mode")
    }
    console.println("{}", sum)
  }
}
'''


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run_cmd(cmd, timeout=300, env=None):
    res = subprocess.run([str(x) for x in cmd], capture_output=True, text=True,
                         timeout=timeout, env=env)
    if res.returncode != 0:
        raise RuntimeError(f'{cmd!r} failed ({res.returncode}):\n{res.stdout}\n{res.stderr}')
    return res


def dyn_code_metrics(dyn, module_dir, extra_flags, work, tag):
    """Collect spill slot count, total instructions, and stack-touching instructions."""
    out = work / f'{tag}-bin'
    remarks = run_cmd([dyn, 'build', module_dir, '--release', *extra_flags,
                       '--opt-remarks', '--quiet', '--no-cache', '--output', out]).stderr
    spills = sum(int(m) for m in re.findall(r'SSA code generation, (\d+) spill slots', remarks))
    asm_base = work / f'{tag}-asm'
    run_cmd([dyn, 'build', module_dir, '--release', *extra_flags,
             '--emit-asm', '--no-link', '--quiet', '--no-cache', '--output', asm_base])
    asm_path = Path(str(asm_base) + '.s')
    if not asm_path.exists():
        asm_path = asm_base
    text = asm_path.read_text()
    insns = stack_insns = 0
    for line in text.splitlines():
        m = re.search(r'// \+0x[0-9a-f]+: (.*)', line)
        if m:
            insns += 1
            op = m.group(1)
            if '[rbp' in op or '[rsp' in op or '[sp' in op or '[x29' in op:
                stack_insns += 1
    return out, {'spills': spills, 'instructions': insns, 'stack_instructions': stack_insns,
                 'bytes': out.stat().st_size}


def timed_alternating(builds, run_args, warmups, samples):
    """Measure all builds with warmups and alternating order; verify identical stdout."""
    names = list(builds.keys())
    raw = {k: [] for k in names}
    outputs = {}
    for w in range(warmups):
        for k in names:
            res = run_cmd([builds[k], *run_args])
            outputs[k] = res.stdout.strip()
    for trial in range(samples):
        order = names if trial % 2 == 0 else list(reversed(names))
        for k in order:
            t0 = time.perf_counter()
            res = run_cmd([builds[k], *run_args])
            dt = time.perf_counter() - t0
            out = res.stdout.strip()
            if k in outputs and outputs[k] != out:
                raise RuntimeError(f'{k}: nondeterministic output {out!r} != {outputs[k]!r}')
            outputs[k] = out
            raw[k].append(dt)
    if len(set(outputs.values())) != 1:
        raise RuntimeError(f'checksum mismatch across compilers: {outputs}')
    medians = {k: statistics.median(v) for k, v in raw.items()}
    return medians, raw, next(iter(outputs.values()))


def fmt_ratio(a, b):
    if b is None or b <= 0 or a is None:
        return f'{"-":>6}'
    return f'{a / b:5.2f}x'


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--dyn', type=Path, default=ROOT / 'build/dyn-release')
    p.add_argument('--clang', default=shutil.which('clang') or '')
    p.add_argument('--gcc', default=shutil.which('gcc') or '')
    p.add_argument('--samples', type=int, default=7)
    p.add_argument('--warmups', type=int, default=2)
    p.add_argument('--aarch64', action='store_true',
                   help='also cross-compile Dyn for aarch64-linux and check metrics/qemu checksums')
    p.add_argument('--output', type=Path, default=ROOT / 'build/o3-baseline.json')
    p.add_argument('--compare', type=Path, help='compare against a previous baseline JSON')
    p.add_argument('--skip-extended', action='store_true')
    p.add_argument('kernels', nargs='*')
    args = p.parse_args()

    dyn = args.dyn.resolve()
    if not dyn.exists():
        raise SystemExit(f'dyn binary not found: {dyn}')
    have_clang = bool(args.clang and shutil.which(args.clang))
    have_gcc = bool(args.gcc and shutil.which(args.gcc))
    qemu_a64 = shutil.which('qemu-aarch64') if args.aarch64 else None

    kernels = args.kernels or sorted(d.name for d in HERE.iterdir() if (d / 'main.dyn').exists())
    report = {
        'host': platform.platform(),
        'machine': platform.machine(),
        'dyn': str(dyn),
        'dyn_sha256': digest(dyn),
        'clang': run_cmd([args.clang, '--version']).stdout.splitlines()[0] if have_clang else None,
        'gcc': run_cmd([args.gcc, '--version']).stdout.splitlines()[0] if have_gcc else None,
        'samples': args.samples,
        'warmups': args.warmups,
        'workloads': {},
    }

    print(f'{"workload":<10} {"dyn-O2":>8} {"dyn-O3":>8} {"clang-O3":>9} {"gcc-O3":>8}'
          f' {"/clang":>7} {"/gcc":>7} {"spills":>7} {"stack/insns":>13}')
    print('-' * 86)

    with tempfile.TemporaryDirectory(prefix='dyn-o3-bench-') as tmp:
        work = Path(tmp)

        def record_workload(name, builds, run_args, metrics_o2, metrics_o3, a64_info=None):
            medians, raw, checksum = timed_alternating(builds, run_args, args.warmups, args.samples)
            entry = {
                'checksum': checksum,
                'median_ms': {k: round(v * 1000.0, 3) for k, v in medians.items()},
                'samples_ms': {k: [round(x * 1000.0, 3) for x in v] for k, v in raw.items()},
                'dyn_o2_metrics': metrics_o2,
                'dyn_o3_metrics': metrics_o3,
            }
            if a64_info is not None:
                entry['aarch64'] = a64_info
            report['workloads'][name] = entry
            d2 = entry['median_ms']['dyn_o2']
            d3 = entry['median_ms']['dyn_o3']
            cl = entry['median_ms'].get('clang_o3')
            gc = entry['median_ms'].get('gcc_o3')
            best_dyn = min(d2, d3)
            cl_s = f'{cl:8.2f}ms' if cl is not None else f'{"-":>9}'
            gc_s = f'{gc:7.2f}ms' if gc is not None else f'{"-":>8}'
            print(f'{name:<10} {d2:6.2f}ms {d3:6.2f}ms {cl_s} {gc_s}'
                  f' {fmt_ratio(best_dyn, cl):>7} {fmt_ratio(best_dyn, gc):>7}'
                  f' {metrics_o2["spills"]:>7} {metrics_o2["stack_instructions"]:>5}/{metrics_o2["instructions"]:<7}',
                  flush=True)

        for name in kernels:
            src_dir = HERE / name
            builds = {}
            builds['dyn_o2'], m2 = dyn_code_metrics(dyn, src_dir, [], work, f'{name}-o2')
            builds['dyn_o3'], m3 = dyn_code_metrics(dyn, src_dir, ['--opt-level', '3'], work, f'{name}-o3')
            if have_clang:
                c_bin = work / f'{name}-clang'
                run_cmd([args.clang, '-O3', src_dir / 'main.c', '-lm', '-o', c_bin])
                builds['clang_o3'] = c_bin
            if have_gcc:
                g_bin = work / f'{name}-gcc'
                run_cmd([args.gcc, '-O3', src_dir / 'main.c', '-lm', '-o', g_bin])
                builds['gcc_o3'] = g_bin
            a64_info = None
            if args.aarch64:
                a64_bin, a64_m = dyn_code_metrics(dyn, src_dir, ['--target', 'aarch64-linux'],
                                                  work, f'{name}-a64')
                a64_info = dict(a64_m)
                if qemu_a64:
                    a64_out = run_cmd([qemu_a64, a64_bin]).stdout.strip()
                    a64_info['checksum'] = a64_out
            record_workload(name, builds, [], m2, m3, a64_info)
            if a64_info and 'checksum' in a64_info:
                expected = report['workloads'][name]['checksum']
                if a64_info['checksum'] != expected:
                    raise RuntimeError(f'{name}: aarch64 checksum {a64_info["checksum"]!r} != {expected!r}')

        if not args.skip_extended and not args.kernels:
            ext_dyn_dir = work / 'ext_dyn'
            ext_dyn_dir.mkdir()
            (ext_dyn_dir / 'main.dyn').write_text(EXTENDED_DYN)
            ext_c_src = work / 'ext.c'
            ext_c_src.write_text(ext_mod.C)
            ext_builds = {}
            ext_builds['dyn_o2'], ext_m2 = dyn_code_metrics(dyn, ext_dyn_dir, [], work, 'ext-o2')
            ext_builds['dyn_o3'], ext_m3 = dyn_code_metrics(dyn, ext_dyn_dir, ['--opt-level', '3'], work, 'ext-o3')
            if have_clang:
                cb = work / 'ext-clang'
                run_cmd([args.clang, '-O3', ext_c_src, '-o', cb])
                ext_builds['clang_o3'] = cb
            if have_gcc:
                gb = work / 'ext-gcc'
                run_cmd([args.gcc, '-O3', ext_c_src, '-o', gb])
                ext_builds['gcc_o3'] = gb
            ext_a64_bin = None
            ext_a64_m = None
            if args.aarch64:
                ext_a64_bin, ext_a64_m = dyn_code_metrics(dyn, ext_dyn_dir, ['--target', 'aarch64-linux'],
                                                          work, 'ext-a64')
            for wname, wargs in EXTENDED_CASES:
                a64_info = None
                if ext_a64_m is not None:
                    a64_info = dict(ext_a64_m)
                    if qemu_a64:
                        a64_info['checksum'] = run_cmd([qemu_a64, ext_a64_bin, *wargs]).stdout.strip()
                record_workload(wname, ext_builds, wargs, ext_m2, ext_m3, a64_info)
                if a64_info and 'checksum' in a64_info:
                    expected = report['workloads'][wname]['checksum']
                    if a64_info['checksum'] != expected:
                        raise RuntimeError(f'{wname}: aarch64 checksum mismatch')

    # Geometric mean ratios vs Clang -O3 and GCC -O3
    for ref in ('clang_o3', 'gcc_o3'):
        ratios = []
        for w in report['workloads'].values():
            r = w['median_ms'].get(ref)
            if r and r > 0:
                ratios.append(min(w['median_ms']['dyn_o2'], w['median_ms']['dyn_o3']) / r)
        if ratios:
            geomean = math.exp(sum(math.log(x) for x in ratios) / len(ratios))
            report[f'geomean_dyn_over_{ref}'] = round(geomean, 4)
            print(f'geomean best-dyn / {ref}: {geomean:.3f}x')

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n')
    print(f'wrote {args.output}')

    if args.compare:
        before = json.loads(args.compare.read_text())
        print(f'\nComparison vs {args.compare}:')
        print(f'{"workload":<10} {"before-O2":>10} {"after-O2":>10} {"ratio":>7} {"spills":>13} {"insns":>15}')
        for name, cur in report['workloads'].items():
            prev = before.get('workloads', {}).get(name)
            if not prev:
                continue
            b_ms = prev['median_ms']['dyn_o2']
            a_ms = cur['median_ms']['dyn_o2']
            bm = prev['dyn_o2_metrics']
            am = cur['dyn_o2_metrics']
            chk = '' if prev['checksum'] == cur['checksum'] else ' CHECKSUM CHANGED!'
            print(f'{name:<10} {b_ms:8.2f}ms {a_ms:8.2f}ms {a_ms/b_ms:6.3f}x'
                  f' {bm["spills"]:>5}->{am["spills"]:<5} {bm["instructions"]:>6}->{am["instructions"]:<6}{chk}')


if __name__ == '__main__':
    main()
