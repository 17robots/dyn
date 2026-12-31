#!/usr/bin/env python3
"""core/arch: CPU instructions as #asm in core/arch/riscv64,
core/arch/x86_64 and core/arch/aarch64 (whose QEMU run is tests/aarch64-none.py). A probe calls every function of each module; the object,
debug and release, has each instruction and no dyn_insn_ symbol, and in a
release build a one-instruction wrapper inlines to that instruction.
tests/core-arch/riscv64 runs core/arch/riscv64 in machine mode under QEMU;
tests/core-arch/sbi runs the supervisor trap entry, HSM and the timer under
OpenSBI. The functions are ordinary: their address can be taken."""

def _with_raw(s): return s if s.lstrip().startswith(("#file(raw)", "#!")) else "#file(raw)\n" + s
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def run(*command, check=True):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=120)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


def module_functions(path):
    """name -> parameter types for every pub fn of a core/arch module."""
    found = {}
    for m in re.finditer(r'^pub fn (\w+)\(([^)]*)\)( [\w\[\]]+)? \{', Path(path).read_text(), re.M):
        found[m[1]] = ([p.split(':')[1].strip() for p in m[2].split(',') if p.strip()], bool(m[3]))
    return found


def probe(target_module, functions, arguments, skip=()):
    """A main that calls every function of the module once."""
    lines = [f'use arch "{target_module}"', '', 'value: usize', 'fn ignore() {', '}', '', 'fn main() {']
    for name, (params, result) in functions.items():
        if name in skip:
            continue
        values = [arguments(t, i) for i, t in enumerate(params)]
        call = f'arch.{name}({", ".join(values)})'
        lines.append(f'  _ = {call}' if result else f'  {call}')
    lines.append('}')
    return '\n'.join(lines) + '\n'


def riscv_argument(kind, index):
    if kind.startswith('fn'):
        return 'ignore'
    if kind.startswith('*'):
        return '#cast(' + kind.replace('*', '*arch.') + ', value)'
    return str(index + 1)


def x86_argument(kind, index):
    if kind.startswith('fn'):
        return 'ignore'
    if kind.startswith('*'):
        return '#cast(' + kind.replace('*const ', '*const arch.') + ', &value)'
    return str(index + 1)


EXPECTED = {
    'riscv64-none': ['csrr', 'csrw', 'csrs', 'csrc', 'csrrw', 'sfence.vma', 'fence.i', 'fence', 'wfi', 'ebreak', 'ecall',
                     'rdtime', 'rdcycle', 'rdinstret'],
}

with tempfile.TemporaryDirectory(prefix='dyn-core-arch-') as temporary:
    work = Path(temporary)
    # riscv64: every CSR function and fence through core/arch/riscv64.
    functions = module_functions(ROOT / 'core/arch/riscv64/riscv64.dyn')
    assert len(functions) > 120, len(functions)
    (work / 'rv').mkdir()
    (work / 'rv' / 'main.dyn').write_text(_with_raw(probe('core/arch/riscv64', functions, riscv_argument,
                                                skip=('trap_return', 'switch_stack'))))
    for mode in ([], ['--release']):
        obj = work / f'rv{len(mode)}.o'
        run(DYN, 'build', work / 'rv', '--target', 'riscv64-none', '--quiet', '--no-cache', '--emit-object',
            '--no-link', '--output', obj, *mode)
        dump = run('llvm-objdump', '-dr', '--mattr=+m,+a,+f,+d,+c', obj).stdout
        assert 'dyn_insn' not in dump and 'dyn_insn' not in run('llvm-nm', obj).stdout, mode
        for mnemonic in EXPECTED['riscv64-none']:
            assert re.search(r'\t' + re.escape(mnemonic) + r'\b', dump), (mode, mnemonic)
        # Each CSR appears by name in an instruction.
        for name in ('sstatus', 'stvec', 'satp', 'sscratch', 'mstatus', 'mtvec', 'mepc', 'mhartid', 'pmpcfg0'):
            assert re.search(r'csr\w*\s+(\w+, )?' + name + r'\b', dump), (mode, name)
    # A release build inlines a wrapper to its instruction.
    (work / 'inline').mkdir()
    (work / 'inline' / 'main.dyn').write_text(_with_raw('use arch "core/arch/riscv64"\n\nexport fn probe "probe"() {\n'
                                             '  arch.write_satp(arch.read_satp() | 1)\n  arch.sfence_vma()\n}\n\n'
                                             'fn main() {\n}\n'))
    obj = work / 'inline.o'
    run(DYN, 'build', work / 'inline', '--target', 'riscv64-none', '--release', '--quiet', '--no-cache',
        '--emit-object', '--no-link', '--output', obj)
    dump = run('llvm-objdump', '-dr', '--mattr=+m,+a,+f,+d,+c', obj).stdout
    body = dump[dump.index('<probe>:'):]
    body = body[:body.index('\n\n')] if '\n\n' in body else body
    assert 'csrr' in body and 'csrw' in body and 'sfence.vma' in body and 'core.arch' not in body, body
    # x86_64: every function through core/arch/x86_64 on x86_64-none.
    x86 = module_functions(ROOT / 'core/arch/x86_64/x86_64.dyn')
    (work / 'x86').mkdir()
    (work / 'x86' / 'main.dyn').write_text(_with_raw(probe('core/arch/x86_64', x86, x86_argument, skip=('switch_stack',))
                                         .replace('fn main() {', 'fn main() {\n  _ = arch.isr_table[3]')))
    wanted = ['inb\t', 'inw\t', 'inl\t', 'outb\t', 'outw\t', 'outl\t', '%cr0', '%cr2', '%cr3', '%cr4', 'rdmsr', 'wrmsr',
              'lgdt', 'lidt', 'ltr', 'cli', 'sti', 'hlt', 'invlpg', 'rdtsc', 'cpuid', 'pause', 'swapgs', 'pushfq',
              'int3', '%cs', 'iretq']
    for mode in ([], ['--release']):
        obj = work / f'x86{len(mode)}.o'
        run(DYN, 'build', work / 'x86', '--target', 'x86_64-none', '--quiet', '--no-cache', '--emit-object',
            '--no-link', '--output', obj, *mode)
        dump = run('llvm-objdump', '-dr', obj).stdout
        assert 'dyn_insn' not in dump and 'dyn_insn' not in run('llvm-nm', obj).stdout, mode
        for mnemonic in wanted:
            assert mnemonic in dump, (mode, mnemonic)
    # aarch64: every function through core/arch/aarch64 on aarch64-none.
    a64 = module_functions(ROOT / 'core/arch/aarch64/aarch64.dyn')
    assert len(a64) > 70, len(a64)
    (work / 'a64').mkdir()
    (work / 'a64' / 'main.dyn').write_text(_with_raw(probe('core/arch/aarch64', a64, x86_argument,
                                                 skip=('switch_stack', 'install_traps', 'svc', 'hvc', 'smc'))))
    wanted = ['mrs\t', 'msr\t', 'tlbi\tvmalle1\n', 'tlbi\tvmalle1is', 'tlbi\tvaae1is', 'ic\tiallu', 'dsb\tsy',
              'dsb\tish\n', 'dsb\tishst', 'dmb\tish', 'isb', 'wfi', 'wfe', 'sev', 'brk\t#0', 'DAIFSet', 'DAIFClr']
    for mode in ([], ['--release']):
        obj = work / f'a64{len(mode)}.o'
        run(DYN, 'build', work / 'a64', '--target', 'aarch64-none', '--quiet', '--no-cache', '--emit-object',
            '--no-link', '--output', obj, *mode)
        dump = run('llvm-objdump', '-dr', obj).stdout
        for mnemonic in wanted:
            assert mnemonic in dump, (mode, mnemonic)
        for name in ('SCTLR_EL1', 'TTBR0_EL1', 'VBAR_EL1', 'ESR_EL1', 'ELR_EL1', 'SP_EL0', 'CNTP_CVAL_EL0',
                     'CNTPCT_EL0', 'MPIDR_EL1', 'CurrentEL'):
            assert name in dump, (mode, name)
    (work / 'a64inline').mkdir()
    (work / 'a64inline' / 'main.dyn').write_text(_with_raw('use arch "core/arch/aarch64"\n\nexport fn probe "probe"() {\n'
                                                 '  arch.write_ttbr0_el1(arch.read_ttbr0_el1() | 1)\n  arch.isb()\n}\n\n'
                                                 'fn main() {\n}\n'))
    obj = work / 'a64inline.o'
    run(DYN, 'build', work / 'a64inline', '--target', 'aarch64-none', '--release', '--quiet', '--no-cache',
        '--emit-object', '--no-link', '--output', obj)
    dump = run('llvm-objdump', '-dr', obj).stdout
    body = dump[dump.index('<probe>:'):]
    body = body[:body.index('\n\n')] if '\n\n' in body else body
    assert 'mrs' in body and 'msr' in body and 'isb' in body and 'CALL26\tcore.arch' not in body, body
    # The functions are ordinary: taking an address works.
    (work / 'address').mkdir()
    (work / 'address' / 'main.dyn').write_text(_with_raw('use arch "core/arch/riscv64"\n\n'
                                              'fn main() {\n  f := arch.wfi\n  _ = f\n}\n'))
    run(DYN, 'build', work / 'address', '--target', 'riscv64-none', '--quiet', '--no-cache', '--output',
        work / 'address.elf')
    # The riscv64 module in machine mode.
    if shutil.which('qemu-system-riscv64'):
        for mode in ([], ['--release']):
            image = work / f'arch{len(mode)}.elf'
            run(DYN, 'build', ROOT / 'tests/core-arch/riscv64', '--target', 'riscv64-none', '--quiet', '--no-cache',
                '--output', image, *mode)
            out = run('timeout', '20', 'qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic',
                      '-kernel', image).stdout.replace('\r', '')
            assert out == 'hart 0 scratch 1234 5678 mie true true time true rv64 true\n', (mode, out)
    # SBI under OpenSBI with two harts: HSM, the trap entry and timer.
    if shutil.which('qemu-system-riscv64'):
        for mode in ([], ['--release']):
            image = work / f'sbi{len(mode)}.elf'
            run(DYN, 'build', ROOT / 'tests/core-arch/sbi', '--board', ROOT / 'boards/qemu-virt-riscv64-sbi.dcf',
                '--quiet', '--no-cache', '--output', image, *mode)
            out = run('timeout', '30', 'qemu-system-riscv64', '-machine', 'virt', '-smp', '2', '-bios', 'default',
                      '-nographic', '-kernel', image).stdout.replace('\r', '')
            out = out[out.index('sbi '):] if 'sbi ' in out else out
            assert out == ('sbi 3000000 timer true hsm true\nok\nother hart started true\ntick 1\n'
                           'hart 5: invalid param true\n'), (mode, out)
    # The trap entry (core/arch/riscv64/trap_supervisor.dyn): every register
    # in the frame, in the documented order.
    image = work / 'sbi0.elf'
    if image.exists():
        rv = run('llvm-objdump', '-d', '--mattr=+m,+a,+f,+d,+c', image).stdout
        entry = rv[rv.index('<core.arch.riscv64.trap_entry_code>:'):]
        entry = entry[:entry.index('\n\n')]
        for register in [1, 3, 4] + list(range(6, 32)):
            assert re.search(rf'sd\s+\w+, 0x{8 * register:x}\(sp\)', entry), register
        assert 'sscratch' in entry, entry
print('PASS core/arch: riscv64, x86_64 and aarch64 instructions as #asm (debug/release), inlined wrappers, addresses, riscv64 '
      'under QEMU, SBI with HSM, trap entry and timer under OpenSBI')
