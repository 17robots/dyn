#!/usr/bin/env python3
"""Constant-time checks for the secret-handling code in core/crypto and
heap/encoding/base64, in release and debug builds.

Instruction level: tests/ct-trace.c, a QEMU plugin, hashes every
instruction address and every memory access address of one call, and each
primitive runs on six secrets (a pattern, all zero bits, all one bits,
random), and equalities and failed opens on operands that differ in
different places. Every secret must give the same trace: no branch and no
memory address depends on it. x86_64 always, aarch64 and riscv64 when
qemu-user runs them. AES-GCM and SHA-256 have an instruction path and a
portable path, and both are traced: x86_64 also runs on a CPU without
AES-NI or SHA (qemu64), aarch64 also as a --no-float build.

Statistical: dudect's fixed-against-random Welch t-test on native timings
(x86_64 Linux). |t| above 10 in three measurements fails; dudect calls 4.5
suspicious.

A control, an early-exit equality, must fail both checks.
DYN_CT_FULL=1 also traces the P-256 signature on aarch64 and riscv64 and
takes ten times the timing samples."""
import math
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
FULL = os.environ.get('DYN_CT_FULL') == '1'
NAMES = ['equal', 'chacha20', 'poly1305', 'poly1305-equal', 'chachapoly-seal', 'chachapoly-open', 'aesgcm-seal',
         'aesgcm-open', 'x25519', 'ed25519-sign', 'p256-sign', 'hmac-sha256', 'x25519-public', 'ed25519-public',
         'base64-encode', 'base64-decode', 'leaky-equal']
CONTROL = NAMES.index('leaky-equal')
# Samples and calls per sample for the timing test; about 15 s in all.
TIMING = {'equal': (20000, 100), 'poly1305-equal': (20000, 100), 'leaky-equal': (20000, 100),
          'chacha20': (20000, 20), 'poly1305': (20000, 20), 'hmac-sha256': (10000, 5),
          'chachapoly-seal': (10000, 5), 'chachapoly-open': (10000, 5), 'base64-encode': (20000, 20),
          'base64-decode': (20000, 20), 'aesgcm-seal': (3000, 1), 'aesgcm-open': (3000, 1), 'x25519': (2000, 1),
          'x25519-public': (2000, 1), 'ed25519-sign': (1000, 1), 'ed25519-public': (1000, 1),
          'p256-sign': (100, 1)}
TARGETS = {'x86_64-linux': ('qemu-x86_64', 39), 'aarch64-linux': ('qemu-aarch64', 172),
           'riscv64-linux': ('qemu-riscv64', 172)}
# AES-GCM and SHA-256 take the CPU's instructions when it has them, as
# qemu-user's default CPU does, and portable code otherwise. The portable
# code is traced too: on x86_64 with a CPU without AES-NI and SHA (qemu64),
# and on aarch64, where every qemu CPU has AES, in a --no-float build, which
# uses no vector instructions.
VARIANTS = {'x86_64-linux': [('', [], []), (', no AES-NI or SHA (-cpu qemu64)', ['-cpu', 'qemu64'], [])],
            'aarch64-linux': [('', [], []), (', --no-float (portable AES-GCM)', [], ['--no-float'])],
            'riscv64-linux': [('', [], [])]}


def plugin(work):
    header = Path('/usr/include/qemu-plugin.h')
    flags = subprocess.run(['pkg-config', '--cflags', 'glib-2.0'], capture_output=True, text=True)
    if not header.exists() or flags.returncode or not shutil.which('cc'):
        return None
    library = work / 'ct-trace.so'
    subprocess.run(['cc', '-O2', '-shared', '-fPIC', *flags.stdout.split(), str(ROOT / 'tests/ct-trace.c'),
                    '-o', str(library)], check=True, timeout=60)
    return library


def traces(emulator, getpid, library, program, work, *arguments, cpu=()):
    out = work / 'trace.txt'
    subprocess.run([emulator, *cpu, '-plugin', f'{library},getpid={getpid},out={out}', str(program), 'trace',
                    *arguments], check=True, timeout=1800, capture_output=True)
    groups = {}
    for line in out.read_text().splitlines():
        name, *trace = line.split()
        groups.setdefault(int(name), []).append(tuple(trace))
    return groups


def welch(a, b):
    return (statistics.fmean(a) - statistics.fmean(b)) / math.sqrt(
        statistics.variance(a) / len(a) + statistics.variance(b) / len(b) + 1e-30)


def dudect(program, name, samples, repeats):
    """Largest |t| over the whole sample and crops at the 99th to 50th
    percentile, after dropping the first tenth as warm-up."""
    lines = subprocess.run([str(program), 'time', name, str(samples), str(repeats)], capture_output=True,
                           text=True, check=True, timeout=600).stdout.splitlines()
    data = [tuple(map(int, line.split())) for line in lines][samples // 10:]
    ordered = sorted(t for _, t in data)
    worst = 0.0
    for quantile in (1.0, 0.99, 0.9, 0.75, 0.5):
        cut = ordered[int(quantile * (len(ordered) - 1))]
        a = [t for c, t in data if c == 0 and t <= cut]
        b = [t for c, t in data if c == 1 and t <= cut]
        if len(a) > 10 and len(b) > 10:
            worst = max(worst, abs(welch(a, b)))
    return worst, statistics.median(ordered) / repeats


with tempfile.TemporaryDirectory(prefix='dyn-crypto-ct-') as scratch:
    work = Path(scratch)
    library = plugin(work)
    if library is None:
        print('SKIP constant-time traces: qemu-plugin.h, glib or cc is missing')
    for target, (emulator, getpid) in TARGETS.items():
        if library is None or not shutil.which(emulator):
            print(f'SKIP constant-time traces on {target}: no {emulator}')
            continue
        for (variant, cpu, flags), mode in [(v, m) for v in VARIANTS[target] for m in (['--release'], [])]:
            program = work / f'ct-{target}{mode[0] if mode else "-debug"}'
            subprocess.run([DYN, 'build', str(ROOT / 'tests/crypto-ct'), '--target', target, '--no-cache', '--quiet',
                            '--output', str(program), *mode, *flags], check=True, timeout=300)
            groups = traces(emulator, getpid, library, program, work, '6', 'fast', cpu=cpu)
            # The P-256 signature runs two billion instructions: release
            # x86_64 always, the rest with DYN_CT_FULL.
            if mode and not variant and (target == 'x86_64-linux' or FULL):
                groups.update(traces(emulator, getpid, library, program, work, '2', 'p256-sign', cpu=cpu))
            leaks = []
            for index, name in enumerate(NAMES):
                seen = set(groups.get(index, []))
                if index == CONTROL:
                    assert len(seen) > 1, f'{target}: the leaky control traced alike; the tracer sees nothing'
                elif index in groups:
                    if len(seen) != 1:
                        leaks.append(f'{name}: {sorted(seen)}')
                elif not (index == NAMES.index('p256-sign')):
                    leaks.append(f'{name}: no trace')
            assert not leaks, f'{target} {"release" if mode else "debug"}{variant}: secret-dependent traces:\n' + '\n'.join(leaks)
            checked = sum(1 for index in groups if index != CONTROL)
            print(f'PASS constant-time traces: {target} {"release" if mode else "debug"}{variant}, {checked} primitives, '
                  'same instructions and addresses for every secret', flush=True)

    if platform.machine() in ('x86_64', 'AMD64') and platform.system() == 'Linux':
        program = work / 'ct-native'
        subprocess.run([DYN, 'build', str(ROOT / 'tests/crypto-ct'), '--release', '--no-cache', '--quiet',
                        '--output', str(program)], check=True, timeout=300)
        report = []
        for name, (samples, repeats) in TIMING.items():
            if FULL:
                samples = min(65536, samples * 10)
            t, nanoseconds = dudect(program, name, samples, repeats)
            # A machine under load can push one measurement over; a leak
            # stays over. Measure twice more before calling it one.
            retries = 0
            while name != 'leaky-equal' and t >= 10 and retries < 2:
                t, nanoseconds = dudect(program, name, samples, repeats)
                retries += 1
            report.append(f'{name} |t|={t:.1f} ({nanoseconds:.0f} ns)')
            if name == 'leaky-equal':
                assert t > 10, f'the leaky control measured |t| = {t:.1f}; the timing test sees nothing'
            else:
                assert t < 10, f'{name}: fixed and random secrets time apart in three runs, |t| = {t:.1f}'
        print('PASS constant-time timing (dudect, x86_64): ' + ', '.join(report))
    else:
        print('SKIP constant-time timing: runs on x86_64 Linux')
print('PASS crypto constant-time: traces and timing')
