#!/usr/bin/env python3
"""Every app on Android runs under bionic's app seccomp filter, which kills a
process (SIGSYS) at any system call outside it; tools/android-seccomp.tsv
lists the calls it allows on arm64 and x86_64 (from AOSP, see
tools/android-seccomp.py).

1. Statically: every raw system call Dyn code can make on aarch64-android and
   x86_64-android is listed and must be allowed: the start runtime's
   (runtime/linux_*_start.S), the runtime support's (runtime/support/linux-*.dyn)
   and std's, heap's and core's sys.* calls in every file Android builds use.
   std/fs/capability, which needs openat2, is not for Android.
2. Dynamically, on an x86_64 Linux host with a C compiler:
   tests/android/seccomp (files, directories, clocks, random bytes, an event
   queue, TCP on loopback with a thread, a fiber, a child process) runs as an
   x86_64-android program, debug and release, under a seccomp filter built
   from the x86_64 list (tests/android-seccomp-filter.c), and a call outside
   it is killed."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


# Android targets' #target properties (src/target.c).
PROPERTIES = {'kernel': 'linux', 'os': 'android', 'libc': 'bionic', 'family': 'unix', 'abi': 'sysv',
              'endian': 'little', 'pointer_bits': '64', 'float': 'hard', 'privilege': 'user', 'streams': 'yes',
              'processes': 'yes'}
# Each policy's architecture name, linux-syscalls.tsv column and runtime files.
ARCHES = {
    'aarch64': ('arm64', 2, 'linux_aarch64_start.S', r'mov x8, #(\d+)', 'linux-arm64.dyn'),
    'x86_64': ('x86_64', 1, 'linux_x86_64_start.S', r'mov \$(\d+), %eax', 'linux-x64.dyn'),
}

allowed = {}
for line in (ROOT / 'tools/android-seccomp.tsv').read_text().splitlines():
    if line and not line.startswith('#'):
        arch, name = line.split('\t')
        allowed.setdefault(arch, set()).add(name)
numbers = {}
for line in (ROOT / 'tools/linux-syscalls.tsv').read_text().splitlines():
    if line and not line.startswith('#'):
        fields = line.split('\t')
        numbers[fields[0]] = fields[1:]


def built_for(text, arch):
    """Whether a file's #target (if any) selects this Android target."""
    m = re.search(r'^#target\(([^)]*)\)', text, re.M)
    if not m:
        return True
    for pair in m[1].split(','):
        key, value = (part.strip() for part in pair.split(':'))
        if (arch if key == 'arch' else PROPERTIES.get(key)) != value:
            return False
    return True


for arch, (policy, column, start, pattern, support) in ARCHES.items():
    by_number = {fields[column - 1]: name for name, fields in numbers.items() if fields[column - 1] != '-'}
    calls = {}  # name -> where
    # The start runtime: a number loaded right before the trap.
    for n in re.findall(pattern, (ROOT / 'runtime' / start).read_text()):
        calls.setdefault(by_number[n], set()).add(f'runtime/{start}')
    # The runtime support's dyn_syscall6 numbers.
    for function, n in re.findall(r'fn (\w+_number)\(\) i64 \{\s*return (\d+)', (ROOT / 'runtime/support' / support).read_text()):
        calls.setdefault(by_number[n], set()).add(f'runtime/support/{support} {function}')
    # std, heap and core: the sys constants their Android files name.
    constants = dict(re.findall(r'^pub const (\w+): u64 = (\d+)',
                                (ROOT / f'std/os/linux/sys/numbers_{arch}.dyn').read_text(), re.M))
    for path in sorted(p for top in ('std', 'heap', 'core') for p in (ROOT / top).rglob('*.dyn')):
        text = path.read_text()
        if 'sys.' not in text or not built_for(text, arch):
            continue
        for constant in set(re.findall(r'\bsys\.([A-Z]\w*)\b', text)):
            if constant in constants:
                calls.setdefault(by_number[constants[constant]], set()).add(str(path.relative_to(ROOT)))
    blocked = sorted(name for name in calls if name not in allowed[policy])
    print(f'{arch}-android: {len(calls)} system calls: {" ".join(sorted(calls))}')
    for name in blocked:
        expect(False, f'{arch}-android: {name} is outside the app seccomp filter, used by {sorted(calls[name])}')
    expect(len(calls) > 60 and {'clone', 'mmap', 'rt_sigaction', 'exit_group', 'epoll_pwait', 'dup3'} <= set(calls),
           f'{arch}-android: the listing missed calls: {sorted(calls)}')

with tempfile.TemporaryDirectory(prefix='dyn-android-seccomp-') as directory:
    work = Path(directory)
    # openat2 is outside the filter: std/fs/capability is not for Android.
    (work / 'capability').mkdir()
    (work / 'capability' / 'main.dyn').write_text(
        'use capability "std/fs/capability"\n\nfn main() {\n  d := capability.Directory{}\n'
        '  buffer: [4]u8\n  _ = capability.read(&d, "x", buffer[..]) catch { return }\n}\n')
    for target in ('aarch64-android', 'x86_64-android'):
        result = subprocess.run([DYN, 'build', str(work / 'capability'), '--target', target, '--output', str(work / 'x')],
                                capture_output=True, text=True, env=ENV, timeout=120)
        expect(result.returncode != 0 and 'std/fs/capability is for x86_64-linux, aarch64-linux, riscv64-linux' in
               result.stderr + result.stdout, f'{target}: std/fs/capability {result.stderr!r}')

    cc = shutil.which(os.environ.get('CC', 'cc'))
    if platform.machine() != 'x86_64' or sys.platform != 'linux' or not cc:
        print('SKIP seccomp run: needs an x86_64 Linux host and a C compiler')
    else:
        runner = work / 'filter'
        subprocess.run([cc, '-std=c11', '-O2', str(ROOT / 'tests/android-seccomp-filter.c'), '-o', str(runner)],
                       check=True, timeout=120)
        listed = work / 'x86_64.txt'
        listed.write_text(''.join(f'{numbers[name][0]}\n' for name in sorted(allowed['x86_64'])
                                  if name in numbers and numbers[name][0] != '-'))
        for mode in ([], ['--release']):
            program = work / f'program{len(mode)}'
            subprocess.run([DYN, 'build', str(ROOT / 'tests/android/seccomp'), '--target', 'x86_64-android', '--quiet',
                            '--output', str(program), *mode], check=True, env=ENV, timeout=300)
            run = work / f'run{len(mode)}'
            run.mkdir()
            result = subprocess.run([str(runner), str(listed), str(program)], capture_output=True, text=True,
                                    cwd=run, timeout=120)
            expect(result.returncode == 0 and result.stdout == 'ok 1 2 0\n',
                   f'x86_64-android {mode} under the filter: {result.returncode} {result.stdout!r} {result.stderr[-1000:]!r}')
        # A call outside the filter (poll on x86_64) is killed with SIGSYS.
        (work / 'outside').mkdir()
        (work / 'outside' / 'main.dyn').write_text(
            'use "std/os/linux/sys"\nuse "std/console"\n\nfn main() {\n  console.println("before")\n'
            '  _ = sys.syscall3(sys.Poll, 0, 0, 0)\n  console.println("after")\n}\n')
        outside = work / 'outside-program'
        subprocess.run([DYN, 'build', str(work / 'outside'), '--target', 'x86_64-android', '--quiet', '--output',
                        str(outside)], check=True, env=ENV, timeout=120)
        result = subprocess.run([str(runner), str(listed), str(outside)], capture_output=True, text=True, timeout=60)
        expect(result.returncode == -31 and result.stdout == 'before\n', f'outside the filter: {result.returncode} {result.stdout!r}')

if failures:
    sys.exit(1)
print('PASS android seccomp: the runtime\'s and std\'s system calls on aarch64 and x86_64 are inside bionic\'s app '
      'filter; std/fs/capability is not for Android; the x86_64 program runs under the filter')
