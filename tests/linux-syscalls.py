#!/usr/bin/env python3
"""std/os/linux/sys numbers each call as its architecture does: the generated
numbers_<arch>.dyn files match tools/linux-syscalls.tsv (the kernel's
tables), every constant has the reference number on x86_64, aarch64 and
riscv64 (Dup2 and EpollWait are dup3 and epoll_pwait off x86_64), a call an
architecture lacks is a compile error there, and sys.syscall0 to
sys.syscall6 run the calls: natively on x86-64, under qemu-user elsewhere
when it is installed. #syscall itself is gone and says what replaces it."""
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
ARCHES = ('aarch64', 'riscv64')
# Kept in step with ALIASES in tools/linux-syscalls.py.
ALIASES = {'dup2': 'dup3', 'epoll_wait': 'epoll_pwait'}

PROGRAM = '''use sys "std/os/linux/sys"
fn require(ok: bool, what: []const u8) {
  if !ok { #panic(what) }
}
fn main() {
  // Paths are relative to the working directory, a fresh temporary one.
  first: [2]u8 = [97, 0]
  second: [2]u8 = [98, 0]
  third: [2]u8 = [99, 0]
  name: [4]u8 = [100, 121, 110, 0]
  data: [4]u8 = [1, 2, 3, 4]
  file := sys.syscall4(sys.Openat, -100, &first[0], 65, 384)
  require(file >= 0, "openat")
  require(sys.syscall2(sys.Fchmod, file, 420) == 0, "fchmod")
  require(sys.syscall3(sys.Write, file, &data[0], 4) == 4, "write")
  require(sys.syscall1(sys.Close, file) == 0, "close")
  require(sys.syscall5(sys.Renameat2, -100, &first[0], -100, &second[0], 0) == 0, "renameat2")
  require(sys.syscall4(sys.Fchmodat, -100, &second[0], 384, 0) == 0, "fchmodat")
  require(sys.syscall3(sys.Faccessat, -100, &second[0], 4) == 0, "faccessat")
  source := sys.syscall4(sys.Openat, -100, &second[0], 0, 0)
  copy := sys.syscall4(sys.Openat, -100, &third[0], 66, 384)
  require(source >= 0 && copy >= 0, "open copy ends")
  require(sys.syscall6(sys.CopyFileRange, source, 0, copy, 0, 4, 0) == 4, "copy_file_range")
  data[3] = 0
  require(sys.syscall4(sys.Pread64, copy, &data[0], 4, 0) == 4 && data[3] == 4, "pread64")
  require(sys.syscall3(sys.Unlinkat, -100, &second[0], 0) == 0, "unlinkat")
  require(sys.syscall3(sys.Unlinkat, -100, &third[0], 0) == 0, "unlinkat")
  memory := sys.syscall2(sys.MemfdCreate, &name[0], 0)
  require(memory >= 0, "memfd_create")
  require(sys.syscall2(sys.Ftruncate, memory, 4096) == 0, "ftruncate")
  require(sys.syscall1(sys.Fdatasync, memory) == 0, "fdatasync")
  _ = sys.syscall1(sys.Close, memory)
  pidfd := sys.syscall2(sys.PidfdOpen, sys.syscall0(sys.Getpid), 0)
  // qemu-user and old kernels may lack pidfds; a number the kernel rejects is ENOSYS.
  if pidfd != -38 {
    require(pidfd >= 0, "pidfd_open")
    require(sys.syscall4(sys.PidfdSendSignal, pidfd, 0, 0, 0) == 0, "pidfd_send_signal")
    _ = sys.syscall1(sys.Close, pidfd)
  }
  require(sys.syscall3(sys.Dup2, source, copy, 0) == copy, "dup2")
  _ = sys.syscall1(sys.Close, source)
  _ = sys.syscall1(sys.Close, copy)
  require(sys.syscall0(sys.Getuid) >= 0 && sys.syscall0(sys.Geteuid) >= 0, "getuid")
}
'''


def reference():
    rows = {}
    for line in (ROOT / 'tools/linux-syscalls.tsv').read_text().splitlines():
        if line.startswith('#'):
            continue
        name, x86, *native = line.split('\t')
        rows[name] = {'x86_64': int(x86), **dict(zip(ARCHES, (None if n == '-' else int(n) for n in native)))}
    return rows


def constants(arch):
    """Constant name -> number in numbers_<arch>.dyn, and names it leaves out."""
    found, missing = {}, []
    for line in (ROOT / f'std/os/linux/sys/numbers_{arch}.dyn').read_text().splitlines():
        if match := re.match(r'pub const (\w+): u64 = (\d+)', line):
            found[match.group(1)] = int(match.group(2))
        elif match := re.match(r'// (\w+): (\w+) is not on', line):
            missing.append((match.group(1), match.group(2)))
    return found, missing


def write(project, body):
    project.mkdir(exist_ok=True)
    (project / 'main.dyn').write_text(body)


def main():
    status = subprocess.run([sys.executable, str(ROOT / 'tools/linux-syscalls.py'), '--check'])
    if status.returncode:
        raise SystemExit('std/os/linux/sys/numbers_*.dyn do not match tools/linux-syscalls.tsv')
    rows = reference()
    assert rows['renameat2'] == {'x86_64': 316, 'aarch64': 276, 'riscv64': 276}
    assert rows['renameat']['riscv64'] is None
    # Each constant is the reference number of its call on its architecture.
    x86, _ = constants('x86_64')
    by_x86 = {numbers['x86_64']: name for name, numbers in rows.items()}
    for arch in ('x86_64',) + ARCHES:
        found, missing = constants(arch)
        for constant, number in x86.items():
            name = by_x86[x86[constant]]
            want = rows[ALIASES.get(name, name) if arch != 'x86_64' else name][arch]
            if want is None:
                assert constant not in found and (constant, name) in missing, (arch, constant)
            else:
                assert found.get(constant) == want, (arch, constant, found.get(constant), want)
        print(f'PASS linux syscalls numbers_{arch}.dyn: {len(found)} calls, {len(missing)} absent')
    env = dict(os.environ, DYN_SDK=str(ROOT))
    with tempfile.TemporaryDirectory(prefix='dyn-linux-syscalls-') as temporary:
        root = Path(temporary)
        # A call the architecture lacks does not exist there.
        lacking = root / 'lacking'
        write(lacking, 'use sys "std/os/linux/sys"\n\nfn main() {\n  _ = sys.syscall3(sys.Poll, 0, 0, 0)\n}\n')
        for target, fails in (('x86_64-linux', False), ('aarch64-linux', True), ('riscv64-linux', True)):
            result = subprocess.run([DYN, 'check', '--target', target, str(lacking)], env=env, capture_output=True,
                                    text=True, timeout=120)
            assert (result.returncode != 0) == fails and (not fails or 'Poll' in result.stderr), (target, result)
        # #syscall is an error that names its replacement.
        removed = root / 'removed'
        write(removed, 'fn main() {\n  _ = #syscall(39)\n}\n')
        result = subprocess.run([DYN, 'check', str(removed)], env=env, capture_output=True, text=True, timeout=60)
        assert result.returncode and '#syscall was removed: call sys.syscall0 to sys.syscall6' in result.stderr, result
        # The std names type-check on every Linux target and run where possible.
        program = root / 'program'
        write(program, PROGRAM)
        runners = {'x86_64-linux': [] if platform.machine() == 'x86_64' else None,
                   'aarch64-linux': [] if platform.machine() == 'aarch64' else None,
                   'riscv64-linux': [] if platform.machine() == 'riscv64' else None}
        for target, tool in (('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')):
            if runners[target] is None and shutil.which(tool):
                runners[target] = [shutil.which(tool)]
        for target, runner in runners.items():
            subprocess.run([DYN, 'check', '--target', target, str(program)], env=env, check=True,
                           stdout=subprocess.DEVNULL, timeout=120)
            if platform.system() != 'Linux' or runner is None:
                print(f'PASS linux syscalls std names check on {target} (not run)')
                continue
            for mode in ([], ['--release']):
                output = root / f'probe-{target}{len(mode)}'
                subprocess.run([DYN, 'build', str(program), '--quiet', *mode, '--target', target,
                                '--output', str(output)], env=env, check=True, timeout=120)
                work = root / f'work-{target}{len(mode)}'
                work.mkdir()
                subprocess.run([*runner, str(output)], cwd=work, check=True, timeout=30)
            print(f'PASS linux syscalls std names run on {target}')


if __name__ == '__main__':
    main()
