#!/usr/bin/env python3
"""core/arch: CPU instructions as dyn_insn_* extern fns that every native
code generator emits in place. A probe calls every riscv64 and x86_64
instruction; the object, debug and release, has each instruction and no
call, relocation or symbol for any dyn_insn_ name. tests/core-arch/riscv64
runs core/arch/riscv64 in machine mode under QEMU. Taking an instruction's
address is a compile error."""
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


def module_externs(path):
    """name -> (link name, parameters) for every extern fn of a core/arch module."""
    found = {}
    for m in re.finditer(r'(?:pub )?extern fn (\w+) "(dyn_insn_\w+)"\(([^)]*)\)', Path(path).read_text()):
        found[m[1]] = (m[2], [p.split(':')[1].strip() for p in m[3].split(',') if p.strip()])
    return found


def probe(target_module, externs, arguments):
    """A main that calls every extern of the module once."""
    lines = [f'use arch "{target_module}"', '', 'value: usize', 'fn ignore() {', '}', '', 'fn main() {']
    for name, (_, params) in externs.items():
        values = [arguments(t, i) for i, t in enumerate(params)]
        call = f'arch.{name}({", ".join(values)})'
        lines.append(f'  _ = {call}' if not name.startswith(('write_', 'set_', 'clear_', 'sfence', 'fence', 'wfi',
                                                             'ebreak', 'out', 'lgdt', 'lidt', 'ltr', 'cli', 'sti',
                                                             'hlt', 'pause', 'invlpg', 'swapgs', 'int3',
                                                             'switch_stack', 'wrmsr', 'cpuid_into')) else f'  {call}')
    lines.append('}')
    return '\n'.join(lines) + '\n'


def riscv_argument(kind, index):
    return 'ignore' if kind.startswith('fn') else str(index + 1)


def x86_argument(kind, index):
    if kind.startswith('fn'):
        return 'ignore'
    if kind.startswith('*'):
        return '#cast(' + kind + ', &value)'
    return str(index + 1)


EXPECTED = {
    'riscv64-none': ['csrr', 'csrw', 'csrs', 'csrc', 'csrrw', 'sfence.vma', 'fence.i', 'fence', 'wfi', 'ebreak', 'ecall',
                     'rdtime', 'rdcycle', 'rdinstret'],
}

with tempfile.TemporaryDirectory(prefix='dyn-core-arch-') as temporary:
    work = Path(temporary)
    # riscv64: every CSR function and fence through core/arch/riscv64.
    externs = module_externs(ROOT / 'core/arch/riscv64/riscv64.dyn')
    assert len(externs) > 120, len(externs)
    (work / 'rv').mkdir()
    (work / 'rv' / 'main.dyn').write_text(probe('core/arch/riscv64', externs, riscv_argument))
    for mode in ([], ['--release']):
        obj = work / f'rv{len(mode)}.o'
        run(DYN, 'build', work / 'rv', '--target', 'riscv64-none', '--quiet', '--no-cache', '--emit-object',
            '--no-link', '--output', obj, *mode)
        dump = run('llvm-objdump', '-dr', '--mattr=+m,+a,+f,+d,+c', obj).stdout
        assert 'dyn_insn' not in dump, [l for l in dump.splitlines() if 'dyn_insn' in l][:5]
        assert 'dyn_insn' not in run('llvm-nm', obj).stdout
        for mnemonic in EXPECTED['riscv64-none']:
            assert re.search(r'\t' + re.escape(mnemonic) + r'\b', dump), (mode, mnemonic)
        # Each CSR appears by name in an instruction.
        for name in ('sstatus', 'stvec', 'satp', 'sscratch', 'mstatus', 'mtvec', 'mepc', 'mhartid', 'pmpcfg0'):
            assert re.search(r'csr\w*\s+(\w+, )?' + name + r'\b', dump), (mode, name)
    # x86_64: the lowering works on any System V x86-64 target; the probe
    # declares core/arch/x86_64's externs itself (its module is x86_64-none's).
    x86 = module_externs(ROOT / 'core/arch/x86_64/x86_64.dyn')
    source = (ROOT / 'core/arch/x86_64/x86_64.dyn').read_text()
    structs = source[source.index('pub packed struct DescriptorPointer'):source.index('pub extern fn lgdt')]
    structs += source[source.index('pub struct CpuidResult'):source.index('extern fn cpuid_into')]
    lines = [structs.replace('pub ', ''), 'value: usize', 'fn ignore() {', '}', '']
    for name, (link, params) in x86.items():
        signature = re.search(r'extern fn ' + name + r' "' + link + r'"(\([^)]*\)[^\n]*)', source)[1]
        lines.append(f'extern fn {name} "{link}"{signature}')
    lines += ['', 'fn main() {']
    for name, (_, params) in x86.items():
        values = [x86_argument(t, i).replace('DescriptorPointer', 'DescriptorPointer').replace('CpuidResult', 'CpuidResult')
                  for i, t in enumerate(params)]
        results = re.search(r'extern fn ' + name + r' "[^"]+"\([^)]*\) (\w+)', source)
        lines.append(f'  {"_ = " if results else ""}{name}({", ".join(values)})')
    lines.append('}')
    (work / 'x86').mkdir()
    (work / 'x86' / 'main.dyn').write_text('\n'.join(lines) + '\n')
    wanted = ['inb\t', 'inw\t', 'inl\t', 'outb\t', 'outw\t', 'outl\t', '%cr0', '%cr2', '%cr3', '%cr4', 'rdmsr', 'wrmsr', 'lgdtq', 'lidtq', 'ltrw', 'cli', 'sti',
              'hlt', 'invlpg', 'rdtsc', 'cpuid', 'pause', 'swapgs', 'pushfq', 'int3', '%cs']
    for mode in ([], ['--release']):
        obj = work / f'x86{len(mode)}.o'
        run(DYN, 'build', work / 'x86', '--target', 'x86_64-linux', '--quiet', '--no-cache', '--emit-object',
            '--no-link', '--output', obj, *mode)
        dump = run('llvm-objdump', '-dr', obj).stdout
        assert 'dyn_insn' not in dump and 'dyn_insn' not in run('llvm-nm', obj).stdout, mode
        for mnemonic in wanted:
            assert mnemonic in dump, (mode, mnemonic)
    # Taking the address is an error.
    (work / 'address').mkdir()
    (work / 'address' / 'main.dyn').write_text('#target(arch: riscv64, kernel: none)\nuse arch "core/arch/riscv64"\n\n'
                                              'fn main() {\n  f := arch.wfi\n  f()\n}\n')
    result = run(DYN, 'build', work / 'address', '--target', 'riscv64-none', '--quiet', '--no-cache', '--output',
                 work / 'address.elf', check=False)
    assert result.returncode and 'dyn_insn_riscv64_wfi is lowered to an instruction' in result.stdout, result.stdout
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
            assert out == ('sbi 3000000 timer true hsm true\nok\nhart 1 started\ntick 1\n'
                           'hart 5: invalid param true\n'), (mode, out)
    # The trap stubs: every register in the frame, in the documented order.
    hooks = Path(DYN).parent / 'dynrt_riscv64_none_sbi_hooks.o'
    rv = run('llvm-objdump', '-d', '--mattr=+m,+a,+f,+d,+c', hooks).stdout
    entry = rv[rv.index('<dyn_riscv64_trap_entry>:'):]
    entry = entry[:entry.index('<dyn_riscv64_trap_return>:')]
    for register in [1, 3, 4] + list(range(6, 32)):
        assert re.search(rf'sd\s+\w+, 0x{8 * register:x}\(sp\)', entry), register
    assert 'sret' in entry and 'sscratch' in entry and 'dyn_hook_trap' not in run('llvm-nm', '-u', hooks).stdout
print('PASS core/arch: riscv64 and x86_64 instructions emitted in place (debug/release), no address, riscv64 under '
      'QEMU, SBI with HSM, trap entry and timer under OpenSBI')
