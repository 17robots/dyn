#!/usr/bin/env python3
"""Generates the Linux system call numbers of std/os/linux/sys.

Each Linux architecture numbers its calls differently. tools/linux-syscalls.tsv
is the reference table of kernel numbers; EXPORTS below are the calls std
names, as Dyn constants (sys.Read). This writes one file per architecture,
std/os/linux/sys/numbers_<arch>.dyn, with each constant's number there. A call
an architecture lacks has no constant in its file, only a comment naming the
replacement, so using it is a compile error on that architecture. Two calls
are aliases: on every architecture Dup2 is dup3 and EpollWait epoll_pwait,
which take one more argument that must be 0 (aarch64 and riscv64 have only
those, and Android's app seccomp filter allows only those on x86_64).

  tools/linux-syscalls.py                 regenerate the numbers files
  tools/linux-syscalls.py --check         exit 1 when one is out of date
  tools/linux-syscalls.py --kernel X86 GENERIC VERSION
      rebuild the reference from a kernel tree's tables: X86 is
      arch/x86/entry/syscalls/syscall_64.tbl (or the installed
      asm/unistd_64.h), GENERIC is scripts/syscall.tbl, VERSION is the
      kernel version they come from, such as 7.3.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
REFERENCE = ROOT / 'tools/linux-syscalls.tsv'
OUTPUT = ROOT / 'std/os/linux/sys'
ARCHES = ('aarch64', 'riscv64')

# The scripts/syscall.tbl ABIs each 64-bit target selects
# (arch/arm64/kernel/Makefile.syscalls, arch/riscv/kernel/Makefile.syscalls).
GENERIC_ABIS = {
    'aarch64': {'common', '64', 'renameat', 'rlimit', 'memfd_secret'},
    'riscv64': {'common', '64', 'riscv', 'rlimit', 'memfd_secret'},
}

# x86-64 calls the generic table replaces with a superset taking one more
# trailing argument that is zero, or NULL, for the old behaviour: callers
# pass that argument (0) on every architecture, and x86_64 uses the
# superset too, since bionic's app seccomp filter (tests/android-seccomp.py)
# kills a process that makes the old call.
ALIASES = {
    'dup2': 'dup3',  # flags 0; dup3 fails with EINVAL when both descriptors match
    'epoll_wait': 'epoll_pwait',  # NULL signal mask
}

# The call to use instead of an x86-64 call another target lacks. Every such
# call needs an entry, so a kernel update cannot add a silent gap.
REPLACEMENTS = {
    'open': 'use openat with AT_FDCWD',
    'stat': 'use statx or newfstatat',
    'lstat': 'use statx or newfstatat with AT_SYMLINK_NOFOLLOW',
    'poll': 'use ppoll',
    'access': 'use faccessat',
    'pipe': 'use pipe2',
    'select': 'use pselect6',
    'pause': 'use rt_sigsuspend or ppoll',
    'alarm': 'use setitimer',
    'fork': 'use clone with SIGCHLD',
    'vfork': 'use clone with CLONE_VM | CLONE_VFORK | SIGCHLD',
    'getdents': 'use getdents64',
    'rename': 'use renameat2',
    'renameat': 'use renameat2',
    'mkdir': 'use mkdirat',
    'rmdir': 'use unlinkat with AT_REMOVEDIR',
    'creat': 'use openat with O_CREAT | O_WRONLY | O_TRUNC',
    'link': 'use linkat',
    'unlink': 'use unlinkat',
    'symlink': 'use symlinkat',
    'readlink': 'use readlinkat',
    'chmod': 'use fchmodat',
    'chown': 'use fchownat',
    'lchown': 'use fchownat with AT_SYMLINK_NOFOLLOW',
    'getpgrp': 'use getpgid(0)',
    'utime': 'use utimensat',
    'utimes': 'use utimensat',
    'futimesat': 'use utimensat',
    'mknod': 'use mknodat',
    'ustat': 'use statfs',
    'time': 'use clock_gettime',
    'epoll_create': 'use epoll_create1',
    'inotify_init': 'use inotify_init1',
    'signalfd': 'use signalfd4',
    'eventfd': 'use eventfd2',
    'sysfs': 'read /proc/filesystems instead',
    '_sysctl': 'removed from Linux; use /proc/sys',
    'uselib': 'removed from Linux',
    'modify_ldt': 'it is x86-only',
    'arch_prctl': 'it is x86-only',
    'iopl': 'it is x86-only',
    'ioperm': 'it is x86-only',
    'set_thread_area': 'it is x86-only',
    'get_thread_area': 'it is x86-only',
    'uretprobe': 'it is x86-only',
    'uprobe': 'it is x86-only',
    'create_module': 'Linux does not implement it',
    'get_kernel_syms': 'Linux does not implement it',
    'query_module': 'Linux does not implement it',
    'getpmsg': 'Linux does not implement it',
    'putpmsg': 'Linux does not implement it',
    'afs_syscall': 'Linux does not implement it',
    'tuxcall': 'Linux does not implement it',
    'security': 'Linux does not implement it',
    'vserver': 'Linux does not implement it',
    'epoll_ctl_old': 'Linux does not implement it',
    'epoll_wait_old': 'Linux does not implement it',
}


def read_x86(path):
    """name -> number from syscall_64.tbl (common/64 rows) or unistd_64.h."""
    text = Path(path).read_text()
    table = {}
    for match in re.finditer(r'^#define __NR_(\w+)\s+(\d+)\s*$', text, re.M):
        table[match.group(1)] = int(match.group(2))
    for line in text.splitlines():
        fields = line.split()
        if len(fields) >= 3 and fields[0].isdigit() and fields[1] in ('common', '64'):
            table[fields[2]] = int(fields[0])
    return table


def read_generic(path, abis):
    table = {}
    for line in Path(path).read_text().splitlines():
        fields = line.split()
        if len(fields) >= 3 and fields[0].isdigit() and fields[1] in abis:
            table[fields[2]] = int(fields[0])
    return table


def write_reference(x86_path, generic_path, version):
    x86 = read_x86(x86_path)
    arch = {name: read_generic(generic_path, abis) for name, abis in GENERIC_ABIS.items()}
    lines = [f'# Linux {version} syscall numbers: x86_64 from the x86-64 table ({Path(x86_path).name}),',
             '# aarch64 and riscv64 from scripts/syscall.tbl with the ABIs arm64 and riscv',
             '# select. "-" marks a call the target does not have. Regenerate with',
             '# tools/linux-syscalls.py --kernel; do not edit the rows by hand.',
             '# name\tx86_64\taarch64\triscv64']
    for name, number in sorted(x86.items(), key=lambda item: item[1]):
        native = [str(arch[a][name]) if name in arch[a] else '-' for a in ARCHES]
        lines.append('\t'.join([name, str(number), *native]))
    REFERENCE.write_text('\n'.join(lines) + '\n')


def read_reference():
    version = None
    rows = []
    for line in REFERENCE.read_text().splitlines():
        if line.startswith('#'):
            match = re.match(r'# Linux (\S+) syscall numbers', line)
            version = version or (match and match.group(1))
            continue
        name, x86, *native = line.split('\t')
        rows.append((name, int(x86), [None if n == '-' else int(n) for n in native]))
    return version, rows


EXPORTS = [
    ('Read', 'read', ''),
    ('Write', 'write', ''),
    ('Close', 'close', ''),
    ('Fstat', 'fstat', 'struct stat differs between x86-64 and the generic layout'),
    ('Poll', 'poll', 'x86-64 only: use Ppoll elsewhere'),
    ('Lseek', 'lseek', ''),
    ('Mmap', 'mmap', ''),
    ('Mprotect', 'mprotect', ''),
    ('Munmap', 'munmap', ''),
    ('RtSigaction', 'rt_sigaction', ''),
    ('RtSigprocmask', 'rt_sigprocmask', ''),
    ('RtSigreturn', 'rt_sigreturn', ''),
    ('Ioctl', 'ioctl', ''),
    ('Pread64', 'pread64', ''),
    ('Pwrite64', 'pwrite64', ''),
    ('Readv', 'readv', ''),
    ('Writev', 'writev', ''),
    ('SchedYield', 'sched_yield', ''),
    ('Mremap', 'mremap', ''),
    ('Msync', 'msync', ''),
    ('Madvise', 'madvise', ''),
    ('Dup2', 'dup2', ''),
    ('Nanosleep', 'nanosleep', ''),
    ('Getpid', 'getpid', ''),
    ('Sendfile', 'sendfile', ''),
    ('Socket', 'socket', ''),
    ('Connect', 'connect', ''),
    ('Accept', 'accept', ''),
    ('Sendto', 'sendto', ''),
    ('Recvfrom', 'recvfrom', ''),
    ('Sendmsg', 'sendmsg', ''),
    ('Recvmsg', 'recvmsg', ''),
    ('Shutdown', 'shutdown', ''),
    ('Bind', 'bind', ''),
    ('Listen', 'listen', ''),
    ('Getsockname', 'getsockname', ''),
    ('Getpeername', 'getpeername', ''),
    ('Socketpair', 'socketpair', ''),
    ('Setsockopt', 'setsockopt', ''),
    ('Getsockopt', 'getsockopt', ''),
    ('Clone', 'clone', 'aarch64 and riscv64 take tls before child_tid'),
    ('Fork', 'fork', 'x86-64 only: use Clone elsewhere'),
    ('Execve', 'execve', ''),
    ('Exit', 'exit', ''),
    ('Wait4', 'wait4', ''),
    ('Kill', 'kill', ''),
    ('Uname', 'uname', ''),
    ('Fcntl', 'fcntl', ''),
    ('Flock', 'flock', ''),
    ('Fsync', 'fsync', ''),
    ('Fdatasync', 'fdatasync', ''),
    ('Truncate', 'truncate', ''),
    ('Ftruncate', 'ftruncate', ''),
    ('Getcwd', 'getcwd', ''),
    ('Chdir', 'chdir', ''),
    ('Setpgid', 'setpgid', ''),
    ('Fchmod', 'fchmod', ''),
    ('Fchdir', 'fchdir', ''),
    ('Fchown', 'fchown', ''),
    ('Umask', 'umask', ''),
    ('Getrusage', 'getrusage', ''),
    ('Sysinfo', 'sysinfo', ''),
    ('Getuid', 'getuid', ''),
    ('Getgid', 'getgid', ''),
    ('Geteuid', 'geteuid', ''),
    ('Getegid', 'getegid', ''),
    ('Getppid', 'getppid', ''),
    ('Setsid', 'setsid', ''),
    ('Getpgid', 'getpgid', ''),
    ('Getsid', 'getsid', ''),
    ('Sigaltstack', 'sigaltstack', ''),
    ('Statfs', 'statfs', ''),
    ('Fstatfs', 'fstatfs', ''),
    ('Getpriority', 'getpriority', ''),
    ('Setpriority', 'setpriority', ''),
    ('Prctl', 'prctl', ''),
    ('Sync', 'sync', ''),
    ('Gettid', 'gettid', ''),
    ('Futex', 'futex', ''),
    ('SchedSetaffinity', 'sched_setaffinity', ''),
    ('SchedGetaffinity', 'sched_getaffinity', ''),
    ('Getdents64', 'getdents64', ''),
    ('ClockGettime', 'clock_gettime', ''),
    ('ClockGetres', 'clock_getres', ''),
    ('ClockNanosleep', 'clock_nanosleep', ''),
    ('ExitGroup', 'exit_group', ''),
    ('EpollWait', 'epoll_wait', ''),
    ('EpollCtl', 'epoll_ctl', ''),
    ('Tgkill', 'tgkill', ''),
    ('Waitid', 'waitid', ''),
    ('InotifyAddWatch', 'inotify_add_watch', ''),
    ('InotifyRmWatch', 'inotify_rm_watch', ''),
    ('Openat', 'openat', ''),
    ('Mkdirat', 'mkdirat', ''),
    ('Fchownat', 'fchownat', ''),
    ('Newfstatat', 'newfstatat', 'struct stat differs between x86-64 and the generic layout'),
    ('Unlinkat', 'unlinkat', ''),
    ('Renameat', 'renameat', 'not on riscv64: use Renameat2'),
    ('Linkat', 'linkat', ''),
    ('Symlinkat', 'symlinkat', ''),
    ('Readlinkat', 'readlinkat', ''),
    ('Faccessat', 'faccessat', ''),
    ('Fchmodat', 'fchmodat', ''),
    ('Pselect6', 'pselect6', ''),
    ('Ppoll', 'ppoll', ''),
    ('SetRobustList', 'set_robust_list', ''),
    ('Utimensat', 'utimensat', ''),
    ('EpollPwait', 'epoll_pwait', ''),
    ('TimerfdCreate', 'timerfd_create', ''),
    ('Fallocate', 'fallocate', ''),
    ('TimerfdSettime', 'timerfd_settime', ''),
    ('Accept4', 'accept4', ''),
    ('Signalfd4', 'signalfd4', ''),
    ('Eventfd2', 'eventfd2', ''),
    ('EpollCreate1', 'epoll_create1', ''),
    ('Dup3', 'dup3', ''),
    ('Pipe2', 'pipe2', ''),
    ('InotifyInit1', 'inotify_init1', ''),
    ('Renameat2', 'renameat2', ''),
    ('Prlimit64', 'prlimit64', ''),
    ('Syncfs', 'syncfs', ''),
    ('Getrandom', 'getrandom', ''),
    ('CopyFileRange', 'copy_file_range', ''),
    ('MemfdCreate', 'memfd_create', ''),
    ('Preadv2', 'preadv2', ''),
    ('Pwritev2', 'pwritev2', ''),
    ('Statx', 'statx', ''),
    ('PidfdSendSignal', 'pidfd_send_signal', ''),
    ('IoUringSetup', 'io_uring_setup', ''),
    ('IoUringEnter', 'io_uring_enter', ''),
    ('IoUringRegister', 'io_uring_register', ''),
    ('PidfdOpen', 'pidfd_open', ''),
    ('Clone3', 'clone3', ''),
    ('CloseRange', 'close_range', ''),
    ('Openat2', 'openat2', ''),
    ('Faccessat2', 'faccessat2', ''),
    ('EpollPwait2', 'epoll_pwait2', ''),
    ('Fchmodat2', 'fchmodat2', ''),
]


def generate():
    """file name -> text of each architecture's numbers file."""
    version, rows = read_reference()
    by_name = {name: (x86, native) for name, x86, native in rows}
    problems = []
    files = {}
    for index, arch in enumerate(('x86_64',) + ARCHES):
        lines = [f'#file(target(kernel: linux, arch: {arch}))',
                 f'// Generated by tools/linux-syscalls.py from tools/linux-syscalls.tsv (Linux {version});',
                 '// edit those. The system call numbers std names, as this architecture',
                 '// numbers them; sys.syscall0 to sys.syscall6 take them.']
        for constant, name, note in EXPORTS:
            if name not in by_name:
                problems.append(name)
                continue
            target = ALIASES.get(name)
            x86, native = by_name[target or name]
            number = x86 if arch == 'x86_64' else native[index - 1]
            if number is None:
                replacement = REPLACEMENTS.get(name)
                if replacement is None:
                    problems.append(name)
                lines.append(f'// {constant}: {name} is not on {arch}; {replacement}')
                continue
            comment = f' // {target}: pass 0 for its last argument' if target else (f' // {note}' if note else '')
            lines.append(f'pub const {constant}: u64 = {number}{comment}')
        files[f'numbers_{arch}.dyn'] = '\n'.join(lines) + '\n'
    if problems:
        raise SystemExit('tools/linux-syscalls.py: unknown calls or missing REPLACEMENTS entries: ' + ', '.join(problems))
    return files


arguments = sys.argv[1:]
if arguments[:1] == ['--kernel'] and len(arguments) == 4:
    write_reference(*arguments[1:])
    arguments = []
files = generate()
if arguments == ['--check']:
    stale = [name for name, text in files.items()
             if not (OUTPUT / name).exists() or (OUTPUT / name).read_text() != text]
    if stale:
        print('out of date: ' + ', '.join(f'std/os/linux/sys/{name}' for name in stale) + ': run tools/linux-syscalls.py')
        raise SystemExit(1)
    print('PASS linux syscalls: std/os/linux/sys/numbers_*.dyn match tools/linux-syscalls.tsv')
elif not arguments:
    for name, text in files.items():
        (OUTPUT / name).write_text(text)
else:
    raise SystemExit(__doc__)
