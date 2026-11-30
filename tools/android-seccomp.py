#!/usr/bin/env python3
"""Writes tools/android-seccomp.tsv: the system calls bionic's app seccomp
filter allows on arm64 and x86_64, which every Android app process (and so
every Dyn library or program in one) runs under. A call outside it kills
the process with SIGSYS. tests/android-seccomp.py checks the runtime's and
std's calls against it.

The filter is generated (bionic/libc/tools/genseccomp.py) from libc's
SYSCALLS.TXT, the calls bionic itself makes, plus SECCOMP_ALLOWLIST_APP.TXT
and SECCOMP_ALLOWLIST_COMMON.TXT, minus SECCOMP_BLOCKLIST_APP.TXT and
SECCOMP_BLOCKLIST_COMMON.TXT. This reads the same files with the same rules:

  tools/android-seccomp.py DIRECTORY COMMIT

DIRECTORY holds the six files from platform/bionic libc/ at COMMIT, such as
https://android.googlesource.com/platform/bionic/+/COMMIT/libc/SYSCALLS.TXT
(?format=TEXT gives them base64-encoded)."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / 'tools/android-seccomp.tsv'
# Each policy's name in SYSCALLS.TXT and the architecture lists naming it.
ARCHES = {'arm64': {'arm64', 'lp64', 'all'}, 'x86_64': {'x86_64', 'lp64', 'all'}}


def names(path, arch):
    """The system calls a SYSCALLS.TXT-format file lists for arch. A line is
    `type func[|aliases][:syscall[:socketcall]](params) arches`; the call is
    syscall when given, else func."""
    found = set()
    for line in path.read_text().splitlines():
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        m = re.match(r'^(.*?)\s*\((.*)\)\s*(\S+)$', line)
        if not m:
            raise SystemExit(f'{path.name}: cannot read {line!r}')
        parts = m[1].split()[-1].lstrip('*').split(':')
        name = parts[1] if len(parts) > 1 and parts[1] else parts[0].split('|')[0]
        if ARCHES[arch] & set(m[3].split(',')):
            found.add(name)
    return found


def main(directory, commit):
    source = Path(directory)
    rows = []
    for arch in ARCHES:
        base = names(source / 'SYSCALLS.TXT', arch)
        allow = names(source / 'SECCOMP_ALLOWLIST_APP.TXT', arch) | names(source / 'SECCOMP_ALLOWLIST_COMMON.TXT', arch)
        block = names(source / 'SECCOMP_BLOCKLIST_APP.TXT', arch) | names(source / 'SECCOMP_BLOCKLIST_COMMON.TXT', arch)
        if block - base:
            raise SystemExit(f'blocklist names calls bionic does not have: {sorted(block - base)}')
        rows += [f'{arch}\t{name}' for name in sorted((base - block) | allow)]
    OUTPUT.write_text(
        f'# The system calls bionic\'s app seccomp filter allows, from platform/bionic\n'
        f'# libc/ at {commit} (SYSCALLS.TXT and SECCOMP_*_APP/COMMON.TXT).\n'
        f'# Regenerate with tools/android-seccomp.py; do not edit the rows by hand.\n'
        f'# arch\tname\n' + '\n'.join(rows) + '\n')
    print(f'wrote {OUTPUT.relative_to(ROOT)}: {len(rows)} rows')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    main(*sys.argv[1:])
