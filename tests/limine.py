#!/usr/bin/env python3
"""x86_64-none: tests/limine/kernel builds with boards/limine-x86_64.dcf and no
assembly or linker script, debug and release. The image has the requests
first, at the link base, enters at kmain, and has no x87, SSE or AVX
instruction anywhere (the runtime and support objects included). Generated
prologues check the stack against dyn_stack_limit. Under QEMU with Limine
(when limine, xorriso and qemu-system-x86_64 are installed) the kernel gets
Limine's responses, runs core/arch/x86_64 and an arena, and exits through
isa-debug-exit. A build without a board, or with floats, is an error."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
LIMINE = Path('/usr/share/limine')
KERNEL = ROOT / 'tests/limine/kernel'
BOARD = ROOT / 'boards/limine-x86_64.dcf'
EXPECTED = ('limine revision true hhdm true memmap true\ncpuid leaves true cr0 pe true long true\narena 7 cs 28\n'
            'interrupts 2 vector 3 segment true\n')


def run(*command, check=True, timeout=120):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


def iso(kernel, output, work):
    root = work / 'iso'
    shutil.rmtree(root, ignore_errors=True)
    (root / 'boot/limine').mkdir(parents=True)
    (root / 'EFI/BOOT').mkdir(parents=True)
    shutil.copy(kernel, root / 'boot/kernel.elf')
    for name in ('limine-bios.sys', 'limine-bios-cd.bin', 'limine-uefi-cd.bin'):
        shutil.copy(LIMINE / name, root / 'boot/limine' / name)
    shutil.copy(ROOT / 'tests/limine/limine.conf', root / 'boot/limine/limine.conf')
    shutil.copy(LIMINE / 'BOOTX64.EFI', root / 'EFI/BOOT/BOOTX64.EFI')
    run('xorriso', '-as', 'mkisofs', '-R', '-r', '-J', '-b', 'boot/limine/limine-bios-cd.bin', '-no-emul-boot',
        '-boot-load-size', '4', '-boot-info-table', '-hfsplus', '-apm-block-size', '2048', '--efi-boot',
        'boot/limine/limine-uefi-cd.bin', '-efi-boot-part', '--efi-boot-image', '--protective-msdos-label', root,
        '-o', output)
    run('limine', 'bios-install', output)


with tempfile.TemporaryDirectory(prefix='dyn-limine-') as temporary:
    work = Path(temporary)
    bootable = all(shutil.which(t) for t in ('limine', 'xorriso', 'qemu-system-x86_64')) and LIMINE.is_dir()
    for mode in ([], ['--release']):
        kernel = work / f'kernel{len(mode)}.elf'
        run(DYN, 'build', KERNEL, '--board', BOARD, '--quiet', '--no-cache', '--output', kernel, *mode)
        headers = run('llvm-readelf', '-lSs', kernel).stdout
        requests = re.search(r'\.limine_requests\s+PROGBITS\s+([0-9a-f]+)', headers)
        assert requests and int(requests[1], 16) == 0xffffffff80000000, headers
        entry = int(re.search(r'Entry point 0x([0-9a-f]+)', headers)[1], 16)
        kmain = re.search(r'([0-9a-f]{16})\s+\d+\s+FUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+kmain', headers)
        assert kmain and int(kmain[1], 16) == entry, (hex(entry), kmain)
        dump = run('llvm-objdump', '-d', '--no-show-raw-insn', kernel).stdout
        float_code = [l for l in dump.splitlines() if re.match(r'\s*[0-9a-f]+:', l) and
                      re.search(r'%[xyz]mm|%st\b|%mm\d|\t(f[a-z]+|emms|ldmxcsr|stmxcsr|fxsave|fxrstor)\s', l)]
        assert not float_code, (mode, float_code[:5])
        # A generated prologue: the limit word, the frame size, compare, branch.
        assert re.search(r'movq\s+-?0x[0-9a-f]+\(%rip\), %r11.*\n.*addq\s+\$0x[0-9a-f]+, %r11\n.*cmpq\s+%r11, %rsp\n'
                         r'.*jae', dump), 'no x86_64-none stack check'
        if bootable:
            image = work / f'kernel{len(mode)}.iso'
            iso(kernel, image, work)
            result = run('timeout', '60', 'qemu-system-x86_64', '-M', 'q35', '-m', '256M', '-cdrom', image, '-boot',
                         'd', '-serial', 'stdio', '-display', 'none', '-no-reboot', '-device',
                         'isa-debug-exit,iobase=0xf4,iosize=0x04', check=False, timeout=90)
            # isa-debug-exit: (status << 1) | 1, so status 0 is 1.
            assert result.returncode == 1 and result.stdout.replace('\r', '') == EXPECTED, (mode, result.returncode,
                                                                                        result.stdout)
    result = run(DYN, 'build', KERNEL, '--target', 'x86_64-none', '--quiet', '--no-cache', '--output',
                 work / 'boardless.elf', check=False)
    assert result.returncode and 'x86_64-none has no built-in board' in result.stdout, result.stdout
    floats = work / 'floats'
    floats.mkdir()
    (floats / 'main.dyn').write_text('#file(raw)\nfn half(x: f64) f64 {\n  return x / 2.0\n}\n\nexport fn go "kmain"() {\n'
                                     '  _ = half(3.0)\n}\n')
    plain = work / 'plain.dcf'
    plain.write_text(BOARD.read_text().split('sections = [')[0])
    result = run(DYN, 'build', floats, '--board', plain, '--quiet', '--no-cache', '--output', work / 'f.elf',
                 check=False)
    assert result.returncode and '--no-float' in result.stdout, result.stdout
    board = work / 'hard.dcf'
    board.write_text(BOARD.read_text().replace('float = none\n', ''))
    result = run(DYN, 'build', KERNEL, '--board', board, '--quiet', '--no-cache', '--output', work / 'h.elf',
                 check=False)
    assert result.returncode and 'x86_64-none builds without floating point' in result.stdout, result.stdout
print('PASS x86_64-none: Limine kernel without assembly or linker script, no FP/SIMD code, stack checks'
      + (', booted under QEMU' if bootable else '') + ' (debug/release)')
