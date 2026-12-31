#!/usr/bin/env python3
""".S files through the built-in assembler (src/asm_file.inc).

1. One file per architecture with labels, local labels, .equ constants,
   folded operands, data directives, .incbin, sections and alignment is
   assembled by build/asm-tool and by clang (when installed); the code
   disassembles the same and every data section has the same bytes.
2. Errors name the file and line: cpp lines, unknown directives, AT&T
   syntax, macros, a missing .incbin file, a jump to no label, an
   instruction outside code.
3. `dyn build --link file.S` links the assembled object: an x86_64 Linux
   program and a riscv64-none image (under QEMU when installed) call a
   function and read an .incbin'd blob the .S file defines; .S edits and
   .incbin edits rebuild."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
TOOL = BUILD / 'asm-tool'
DYN = BUILD / 'dyn'
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


CLANG = {
    'x86_64': ['--target=x86_64-unknown-elf'],
    'riscv64': ['--target=riscv64-unknown-elf', '-march=rv64g', '-mabi=lp64d', '-mno-relax'],
    'riscv32': ['--target=riscv32-unknown-elf', '-march=rv32g', '-mabi=ilp32d', '-mno-relax'],
    'aarch64': ['--target=aarch64-unknown-elf'],
    'thumbv7em': ['--target=thumbv7em-none-eabihf', '-mfpu=fpv5-d16'],
}
FLAGS = {'x86_64': '0', 'riscv64': '4', 'riscv32': '4', 'aarch64': '0', 'thumbv7em': '0x05000000'}

COMMON_DATA = '''
.data
.p2align 3
message: .asciz "hi\\n"
  .ascii "a\\tb", "\\x41\\101"
.balign 8
table: .quad 0x1234, 2 + 3 * 4
  .long LIMIT << 2, -1
  .2byte 7
  .byte 1, 2, 'z'
  .word table_end - table
table_end:
  .fill 3, 2, 0x0102
  .zero 5
  .space 2, 0xee
.section .rodata.blob, "a"
blob: .incbin "blob.bin"
  .incbin "blob.bin", 1, 2
.bss
.balign 16
buffer: .zero 64
'''

SOURCES = {
    'x86_64': '''.intel_syntax noprefix
.equ LIMIT, 3
.set FRAME, 8*2
.text
.globl entry
.type entry, @function
entry:
  push rbp
  mov rbp, rsp
  sub rsp, FRAME
  mov qword ptr [rbp - 8], rdi
  mov rcx, qword ptr [rax + 8*1]
  cmp rcx, LIMIT
  jae 1f
  add rax, FRAME - 4
  jmp done
1:
  xor eax, eax
done:
  leave
  ret
.size entry, .-entry
''',
    'riscv64': '''.equ LIMIT, 3
.equ FRAME, 16
.section .text.start, "ax", @progbits
.globl _start
_start:
  addi sp, sp, -FRAME
  sd ra, 8*1(sp)
  li a1, LIMIT
  bltu a0, a1, 1f
  j done
1: addi a0, a0, LIMIT + 1
done:
  ld ra, FRAME-8(sp)
  addi sp, sp, FRAME
  ret
.p2align 4
next: nop
''',
    'riscv32': '''.equ LIMIT, 3
.text
.globl _start
_start:
  addi sp, sp, -16
  sw ra, 4*3(sp)
  li a1, LIMIT
  beq a0, a1, done
  addi a0, a0, 1
done:
  lw ra, 12(sp)
  addi sp, sp, 16
  ret
''',
    'aarch64': '''.equ LIMIT, 3
.text
.globl entry
entry:
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  cmp x0, #LIMIT
  b.hs 1f
  add x0, x0, #(LIMIT + 1)
  b done
1:
  mov x0, #0
done:
  ldp x29, x30, [sp], #16
  ret
''',
    'thumbv7em': '''.syntax unified
.thumb
.equ LIMIT, 3
.text
.globl entry
.thumb_func
entry:
  push {r4, lr}
  cmp r0, #LIMIT
  bhs 1f
  adds r0, r0, #1
  b done
1:
  movs r0, #0
done:
  pop {r4, pc}
''',
}


def run(*command, **options):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, **options)


def disassembly(path, arch):
    extra = ['-M', 'intel'] if arch == 'x86_64' else ['--triple=thumbv7em', '--mattr=+fp-armv8d16'] if arch == 'thumbv7em' else []
    out = run('llvm-objdump', '-d', '--no-show-raw-insn', *extra, path).stdout
    lines = []
    for line in out.splitlines():
        if 'file format' in line or not line.strip() or line.startswith('Disassembly'):
            continue
        line = re.sub(r'<[^>]*>', '', line)
        line = re.sub(r'^\s*[0-9a-f]+:\s*', '', line).strip()
        line = re.sub(r'\s+', ' ', line)
        line = re.sub(r'\s*//.*$', '', line)
        if line.endswith(':'):
            continue
        lines.append(line)
    return lines


def elf_sections(data):
    """name -> bytes of each section of a little-endian ELF object."""
    import struct
    wide = data[4] == 2
    if wide:
        shoff, = struct.unpack_from('<Q', data, 0x28)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x3a)
    else:
        shoff, = struct.unpack_from('<I', data, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x2e)
    headers = []
    for i in range(shnum):
        at = shoff + i * shentsize
        if wide:
            name, kind, flags, addr, offset, size = struct.unpack_from('<IIQQQQ', data, at)
        else:
            name, kind, flags, addr, offset, size = struct.unpack_from('<IIIIII', data, at)
        headers.append((name, kind, offset, size))
    strings = headers[shstrndx]
    result = {}
    for name, kind, offset, size in headers:
        start = strings[2] + name
        label = data[start:data.index(b'\0', start)].decode()
        result[label] = data[offset:offset + size] if kind != 8 else bytes(size)
    return result


def sections(path):
    data = elf_sections(Path(path).read_bytes())
    return {name: value for name, value in data.items()
            if name.startswith(('.data', '.rodata', '.bss')) and not name.startswith('.rela')}


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / 'blob.bin').write_bytes(b'BLOB\x00\x01')
    clang = shutil.which('clang') and shutil.which('llvm-objdump')
    for arch, code in SOURCES.items():
        source = work / f'{arch}.S'
        source.write_text(code + COMMON_DATA.replace('LIMIT << 2', '3 << 2'))
        ours = work / f'{arch}.o'
        result = run(TOOL, arch, '-f', source, ours, FLAGS[arch])
        expect(result.returncode == 0, f'{arch}: {result.stderr.strip()}')
        if result.returncode or not clang:
            continue
        theirs = work / f'{arch}.clang.o'
        result = run('clang', *CLANG[arch], '-c', source, '-o', theirs, cwd=work)
        expect(result.returncode == 0, f'{arch}: clang: {result.stderr.strip()}')
        if result.returncode:
            continue
        a, b = disassembly(ours, arch), disassembly(theirs, arch)
        # Padding in code: clang may use one long no-op where we repeat nop.
        a = [line for line in a if not line.startswith('nop')]
        b = [line for line in b if not line.startswith('nop')]
        expect(a == b, f'{arch}: code differs from clang:\n  ours   {a}\n  clang  {b}')
        sa, sb = sections(ours), sections(theirs)
        for name in sb:
            expect(sa.get(name) == sb[name], f'{arch}: {name} {sa.get(name)!r} != clang {sb[name]!r}')

    # Errors name the file and line.
    cases = [
        ('#include "x.h"\n', ':1: error: #include: .S files are not run through the C preprocessor'),
        ('.text\n  nop\n.frobnicate 1\n', ":3: error: unknown directive '.frobnicate'"),
        ('.att_syntax\n', 'AT&T syntax is not supported'),
        ('.macro m\n', '.macro is not supported'),
        ('.data\n.incbin "missing.bin"\n', "cannot read"),
        ('.text\n  jmp 1f\n', ':2: error: jmp jumps to 1f, which is not a label in this section'),
        ('.data\n  ret\n', ":2: error: instruction in .data, which is not code"),
        ('.text\n  frob rax\n', ":2: error: unknown instruction 'frob'"),
        ('.equ A, 1\n.equ A, 2\n', "'A' is already defined"),
        ('.bss\n.byte 1\n', '.bss holds no data'),
    ]
    for text, message in cases:
        source = work / 'bad.S'
        source.write_text(text)
        result = run(TOOL, 'x86_64', '-f', source, work / 'bad.o', '0')
        expect(result.returncode != 0 and message in result.stderr and str(source) in result.stderr,
               f'error for {text!r}: {result.stderr.strip()!r}')

    # dyn build --link file.S
    project = work / 'app'
    project.mkdir()
    (project / 'blob.bin').write_bytes(b'Dyn!')
    (project / 'main.dyn').write_text('''#file(raw)
use "std/console"

extern fn twice "asm_twice"(x: u64) u64
extern blob "asm_blob": [4]u8
extern blob_size "asm_blob_size": u32

fn main() {
  console.println("{} {} {}", twice(21), blob_size, blob[0])
}
''')
    (project / 'x86.S').write_text('''.intel_syntax noprefix
.text
.globl asm_twice
asm_twice:
  lea rax, [rdi + rdi]
  ret
.section .rodata
.globl asm_blob, asm_blob_size
asm_blob: .incbin "blob.bin"
end:
.p2align 2
asm_blob_size: .long end - asm_blob
''')
    if sys.platform.startswith('linux') and os.uname().machine == 'x86_64':
        image = work / 'app.elf'
        for attempt in ('first', 'again'):
            result = run(DYN, 'build', project, '--link', project / 'x86.S', '--output', image, '--quiet')
            expect(result.returncode == 0, f'x86_64 build: {result.stderr}')
            if result.returncode == 0:
                out = run(image).stdout
                expect(out == ('42 4 68\n' if attempt == 'first' else '42 4 69\n'), f'x86_64 {attempt}: {out!r}')
            # An .incbin'd file is part of the object: changing it rebuilds.
            (project / 'blob.bin').write_bytes(b'Eyn!')
    (project / 'blob.bin').write_bytes(b'Dyn!')
    (project / 'rv.S').write_text('''.text
.globl asm_twice
asm_twice:
  slli a0, a0, 1
  ret
.section .rodata
.globl asm_blob, asm_blob_size
asm_blob: .incbin "blob.bin"
end:
.p2align 2
asm_blob_size: .word end - asm_blob
''')
    image = work / 'app-rv.elf'
    result = run(DYN, 'build', project, '--target', 'riscv64-none', '--link', project / 'rv.S', '--output', image,
                 '--quiet')
    expect(result.returncode == 0, f'riscv64-none build: {result.stderr}')
    if result.returncode == 0 and shutil.which('qemu-system-riscv64'):
        out = run('qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel', image,
                  timeout=60).stdout
        expect(out.replace('\r', '') == '42 4 68\n', f'riscv64-none: {out!r}')
    # An error in the file stops the build with its location.
    (project / 'rv.S').write_text('.text\n  frob a0\n')
    result = run(DYN, 'build', project, '--target', 'riscv64-none', '--link', project / 'rv.S', '--output', image)
    expect(result.returncode != 0 and 'rv.S:2: error: unknown instruction' in result.stderr, result.stderr)

if failures:
    sys.exit(1)
print('PASS .S files: five architectures against clang, errors, dyn build --link file.S')
