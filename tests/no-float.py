#!/usr/bin/env python3
"""--no-float: float code is an error naming each use, and generated code has
no FP or SIMD instruction.

tests/no-float (arrays, struct copies, zero fills, byte searches, vectorizable
loops, heap/io printing, AES-GCM) builds for x86_64 and aarch64 Linux and riscv64 bare
metal in debug, release and -O3; every instruction of every object is scanned
for x87/SSE, AArch64 V/Q/D/S and RISC-V F registers, and no SIMD runtime
routine is referenced. The same program without the flag does use SSE, so
the scan sees something. The hosted output is unchanged."""

def _with_raw(s): return s if s.lstrip().startswith(("#file(raw)", "#!")) else "#file(raw)\n" + s
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
SIMD_ROUTINES = ('dyn_find_byte', 'dyn_sha256_blocks', 'dyn_json_text_prefix', 'dyn_aesgcm_cpu', 'dyn_aes256_expand',
                 'dyn_aes256_ctr32', 'dyn_ghash_powers', 'dyn_ghash_clmul')


def run(*command, check=True):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=180)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


def fp_instructions(obj, target):
    found = []
    # Dyn's RISC-V objects carry no attributes section: name the extensions,
    # or objdump prints F/D/V instructions as <unknown>. With them named, what
    # is still <unknown> on RISC-V is data, such as a case jump table.
    extensions = ['--mattr=+m,+a,+f,+d,+c,+v'] if target.startswith('riscv') else []
    for line in run('llvm-objdump', '-d', '--no-show-raw-insn', *extensions, obj).stdout.splitlines():
        m = re.match(r'^\s*[0-9a-f]+:\s+(\S+)\s*(.*)$', line)
        if not m:
            continue
        mnemonic, operands = m.group(1), m.group(2).split('<')[0]
        if mnemonic == '<unknown>':
            bad = not target.startswith('riscv')
        elif target.startswith('x86'):
            bad = mnemonic.startswith('f') or re.search(r'%[xyz]mm|%st\b|%mm', operands)
        elif target.startswith('riscv'):
            bad = (mnemonic.startswith('f') and not mnemonic.startswith('fence')) or mnemonic.startswith('vset') or \
                re.search(r'\b(f[0-9]+|ft[0-9]+|fs[0-9]+|fa[0-9]+|frm|fflags|fcsr|v[0-9]+)\b', operands)
        else:
            bad = mnemonic.startswith('f') or mnemonic in ('scvtf', 'ucvtf') or \
                re.search(r'\b[vqdshb]([0-9]|[12][0-9]|3[01])\b', operands)
        if bad:
            found.append(line.strip())
    return found


with tempfile.TemporaryDirectory(prefix='dyn-no-float-') as temporary:
    work = Path(temporary)
    program = ROOT / 'tests/no-float'
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-none'):
        for mode in ([], ['--release'], ['--release', '--opt-level', '3']):
            obj = work / f'{target}-{len(mode)}'
            run(DYN, 'build', program, '--no-float', '--target', target, '--quiet', '--no-cache', '--emit-object',
                '--no-link', '--output', obj, *mode)
            path = str(obj) + '.o'
            bad = fp_instructions(path, target)
            assert not bad, (target, mode, bad[:10])
            relocations = run('llvm-objdump', '-r', path).stdout
            assert not any(name in relocations for name in SIMD_ROUTINES), (target, mode)
    plain = work / 'plain'
    run(DYN, 'build', program, '--target', 'x86_64-linux', '--release', '--quiet', '--no-cache', '--emit-object',
        '--no-link', '--output', plain)
    assert fp_instructions(str(plain) + '.o', 'x86_64'), 'the probe no longer uses SSE without --no-float'
    for flags in ([], ['--no-float']):
        exe = work / f'host{len(flags)}'
        run(DYN, 'build', program, '--quiet', '--no-cache', '--output', exe, *flags)
        assert run(exe).stdout == '2016 2 2 9 208\n'
    # A zero fill of 257 to 4096 bytes is rep stosb under --no-float, which
    # takes rdi, rcx and rax: the parameter in rdi must survive it.
    zero = work / 'zero'
    zero.mkdir()
    (zero / 'main.dyn').write_text(_with_raw('use "std/console"\n\nfn sum(data: *const u8, size: usize) usize {\n'
                                   '  buffer: [150]u16\n  total: usize = 0\n  for byte, i in #slice(data, size) {\n'
                                   '    buffer[i] = byte\n    total += buffer[i]\n  }\n  return total\n}\n\n'
                                   'fn main() {\n  text := "abc"\n  console.println("{}", sum(&text[0], text.len))\n}\n'))
    for mode in ([], ['--release']):
        exe = work / f'zero{len(mode)}'
        run(DYN, 'build', zero, '--no-float', '--quiet', '--no-cache', '--output', exe, *mode)
        assert run(exe).stdout == '294\n', (mode, run(exe).stdout)
    floats = work / 'floats'
    floats.mkdir()
    (floats / 'main.dyn').write_text(_with_raw('use "std/console"\n\nfn half(x: f64) f64 {\n  return x / 2.0\n}\n\n'
                                     'fn main() {\n  console.println("{}", half(3.0))\n}\n'))
    result = run(DYN, 'build', floats, '--no-float', '--quiet', '--no-cache', '--output', work / 'f', check=False)
    assert result.returncode != 0, result.stdout
    assert "--no-float: function 'half' takes or returns a float" in result.stdout, result.stdout
    assert '--no-float: this is a f64 value' in result.stdout, result.stdout
print('PASS --no-float: float code rejected; no FP/SIMD instruction on x86_64, aarch64 and riscv64 (debug/O2/O3)')
