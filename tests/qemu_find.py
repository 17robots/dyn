"""Finding QEMU system emulators and AArch64 UEFI firmware for the tests.

find_qemu('aarch64') returns the command for qemu-system-aarch64: the
QEMU_AARCH64 variable (a path or a command with arguments), else the
program on PATH or in a common install directory (Homebrew, MacPorts, Nix,
/usr/local, /opt). find_aarch64_firmware(qemu) returns EDK2's firmware for
QEMU's virt board: the AAVMF variable, else the file a QEMU firmware
descriptor (share/qemu/firmware/*.json beside that QEMU, then the system's)
names, else the paths distributions install (Arch, Debian/Ubuntu, Fedora,
Homebrew, QEMU's bundled edk2-aarch64-code.fd). Each returns None when
nothing usable is found, so a test can skip that part cleanly; a QEMU that
does not start (`--version` fails) counts as missing. A QEMU unpacked
outside its usual prefix may need its data directory as well, as in
QEMU_AARCH64="/opt/x/usr/bin/qemu-system-aarch64 -L /usr/share/qemu"."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess

PREFIXES = ('/usr', '/usr/local', '/opt/homebrew', '/opt/local', '/opt/qemu', str(Path.home() / '.nix-profile'),
            '/run/current-system/sw', '/snap/qemu/current/usr')


def _runs(command):
    try:
        return subprocess.run([*command, '--version'], capture_output=True, timeout=20).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def find_qemu(arch, variable=None):
    """The command list for qemu-system-ARCH, or None."""
    variable = variable or f'QEMU_{arch.upper()}'
    program = f'qemu-system-{arch}'
    given = os.environ.get(variable, '').strip()
    if given:
        command = shlex.split(given)
        return command if _runs(command) else None
    candidates = [shutil.which(program)] + [str(Path(prefix) / 'bin' / program) for prefix in PREFIXES]
    for candidate in candidates:
        if candidate and os.access(candidate, os.X_OK) and _runs([candidate]):
            return [candidate]
    return None


def _prefix(qemu):
    """The install prefix of a QEMU binary (bin/..), or None for a command."""
    if not qemu:
        return None
    path = Path(shutil.which(qemu[0]) or qemu[0])
    return path.resolve().parent.parent if path.exists() else None


def _descriptor_firmware(directory, prefix):
    """aarch64 UEFI firmware a QEMU firmware descriptor in directory names."""
    found = []
    for descriptor in sorted(directory.glob('*.json')) if directory.is_dir() else ():
        try:
            data = json.loads(descriptor.read_text())
        except (OSError, ValueError):
            continue
        targets = [t.get('architecture') for t in data.get('targets', [])]
        if 'aarch64' not in targets or 'uefi' not in data.get('interface-types', []):
            continue
        mapping = data.get('mapping', {})
        name = mapping.get('executable', {}).get('filename') or mapping.get('filename')
        if not name:
            continue
        # An extracted package keeps the absolute path under its own prefix.
        for path in (Path(name), prefix / Path(name).relative_to('/usr') if prefix and name.startswith('/usr/') else None):
            if path and path.is_file():
                found.append(path)
                break
    return found


def find_aarch64_firmware(qemu=None):
    """EDK2 firmware for qemu-system-aarch64's virt board, or None."""
    given = os.environ.get('AAVMF', '').strip()
    if given:
        return Path(given) if Path(given).is_file() else None
    prefix = _prefix(qemu)
    directories = [prefix / 'share/qemu/firmware'] if prefix else []
    directories += [Path('/usr/share/qemu/firmware'), Path('/etc/qemu/firmware')]
    for directory in directories:
        found = _descriptor_firmware(directory, prefix)
        if found:
            return found[0]
    names = ('share/edk2/aarch64/QEMU_EFI.fd', 'share/qemu-efi-aarch64/QEMU_EFI.fd', 'share/AAVMF/AAVMF_CODE.fd',
             'share/edk2/aarch64/QEMU_EFI-pflash.raw', 'share/edk2-armvirt/aarch64/QEMU_EFI.fd',
             'share/qemu/edk2-aarch64-code.fd')
    for base in ([prefix] if prefix else []) + [Path(p) for p in PREFIXES]:
        for name in names:
            if (base / name).is_file():
                return base / name
    return None



def aarch64_flash(firmware, work, label):
    """QEMU options for firmware: -bios for a small image, or for a 64 MiB
    flash image read-only code plus a writable copy of its variable store
    (QEMU_VARS.fd, AAVMF_VARS.fd or edk2-arm-vars.fd beside it, else an
    empty store)."""
    if firmware.stat().st_size != 64 * 1024 * 1024:
        return ['-bios', str(firmware)]
    variables = Path(work) / f'aavmf-vars-{label}.fd'
    name = firmware.name
    templates = [name.replace('CODE', 'VARS'), name.replace('code', 'vars'), name.replace('EFI', 'VARS'),
                 'edk2-arm-vars.fd']
    template = next((firmware.with_name(t) for t in templates
                     if t != name and firmware.with_name(t).is_file()), None)
    if template:
        shutil.copy(template, variables)
    else:
        with open(variables, 'wb') as out:
            out.truncate(64 * 1024 * 1024)
    return ['-drive', f'if=pflash,format=raw,readonly=on,file={firmware}',
            '-drive', f'if=pflash,format=raw,file={variables}']
