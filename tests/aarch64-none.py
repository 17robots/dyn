#!/usr/bin/env python3
"""aarch64-none: bare-metal AArch64 at EL1 on QEMU virt.

1. The built-in board is boards/qemu-virt-aarch64.dcf (the same bytes either
   way): the image links at 0x40200000, its entry is the runtime's _start,
   and the stack is the last MiB of the 128 MiB of RAM.
2. Under qemu-system-aarch64 (when installed; QEMU_AARCH64 names another
   binary), debug and release: output through the PL011, arenas, floats,
   exit status through semihosting, a panic (101, with a trace in debug), a
   stack overflow (104), a fault before any trap entry is installed (102),
   PSCI SYSTEM_OFF when semihosting is off, entry at EL2 (virtualization=on)
   and the devicetree QEMU puts at the start of RAM (dyn_boot_dtb).
3. image.format = "linux" writes an arm64 Linux Image: code0 a b to the
   entry, text_offset the offset from the 1 GiB boundary, image_size, flags
   (little-endian, 4 KiB pages, placement anywhere) and the "ARM\\x64" magic,
   then the relocation table (link base, count, offsets of every 64-bit
   address of the image). QEMU boots it with the devicetree in x0, heap.boot
   takes the devicetree's free RAM, and the same Image with text_offset
   moved 128 MiB up boots there: _start relocates its addresses (pointers
   in data, strings, the trace table). A stack in a RAM region is an error.
4. Runtime "none": the image enters at the program's export fn and the
   console goes through dyn_hook_console_write.
5. core/arch/aarch64 (tests/core-arch/aarch64): the trap entry (brk resumed,
   an svc from EL1), the generic timer through the GICv2, PSCI version and
   a second core started with PSCI CPU_ON on the runtime's atomics."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from qemu_find import find_qemu

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
# QEMU_AARCH64, PATH or a usual install path (tests/qemu_find.py).
QEMU = find_qemu('aarch64')
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def run(*command, check=False, timeout=120):
    result = subprocess.run([str(c) for c in command], env=ENV, capture_output=True, text=True, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}{result.stderr}')
    return result


def elf(path):
    data = Path(path).read_bytes()
    machine, = struct.unpack_from('<H', data, 18)
    entry, phoff = struct.unpack_from('<QQ', data, 24)
    phentsize, phnum = struct.unpack_from('<HH', data, 54)
    segments = []
    for i in range(phnum):
        kind, flags, offset, vaddr, paddr, filesz, memsz = struct.unpack_from('<IIQQQQQ', data, phoff + i * phentsize)
        if kind == 1:
            segments.append((vaddr, filesz, memsz, flags))
    return machine, entry, segments


def boot(image, *machine, semihosting=True):
    """(status, console) or None without QEMU."""
    if not QEMU:
        return None
    command = [*QEMU, '-machine', ','.join(['virt', *machine]), '-cpu', 'cortex-a72', '-smp', '2', '-nographic',
               '-nic', 'none', '-kernel', image]
    if semihosting:
        command += ['-semihosting-config', 'enable=on,target=native']
    result = run('timeout', '30', *command)
    return result.returncode, result.stdout.replace('\r', '')


PROGRAMS = {
    'hello': '''#file(raw)
use "std/console"
extern boot_dtb "dyn_boot_dtb": usize
fn fib(n: u64) u64 {
  if n < 2 { return n }
  return fib(n - 1) + fib(n - 2)
}
fn main() {
  region {
    xs := #alloc_many(u64, 10)
    for i in 0..10 {
      xs[i] = #cast(u64, i) * 3
    }
    total: u64 = 0
    for x in xs {
      total += x
    }
    half: f64 = 1.5
    magic := #cast(*const u32, boot_dtb).*
    console.println("hello {} {} {} dtb 0x{x} magic 0x{x}", fib(20), total, half * 3.0, boot_dtb, magic)
  }
}
''',
    'panic': '''use "std/console"
fn inner(x: u64) {
  if x > 2 { #panic("boom") }
}
fn main() {
  console.println("before")
  inner(5)
}
''',
    'overflow': '''use "std/console"
fn deep(x: u64) u64 {
  buffer: [64]u64
  buffer[x % 64] = x
  return deep(x + 1) + buffer[3]
}
fn main() {
  console.println("deep {}", deep(0))
}
''',
    'fault': '''#file(raw)
use "std/console"
fn main() {
  console.println("fault next")
  address: usize = 0x8000000000
  p := #cast(*u64, address)
  console.println("{}", p.*)
}
''',
    'status': '''#file(raw)
use "std/console"
extern fn exit "dyn_exit"(status: i32)
fn main() {
  console.println("exit 7")
  exit(7)
}
''',
    'boot': '''#file(raw)
use "std/console"
extern boot_dtb "dyn_boot_dtb": usize
struct Named {
  name: []const u8,
  count: u64,
}
// Addresses in data, which a moved Image relocates.
table: [2]Named = [Named{ name: "first", count: 1 }, Named{ name: "second", count: 2 }]
fn main() {
  region {
    xs := #alloc_many(u8, 1000)
    xs[999] = 1
    console.println("dtb 0x{x} arena 0x{x}", boot_dtb, #cast(usize, &xs[0]))
    console.println("data 0x{x} {} {} {}", #cast(usize, &table[0]), table[0].name, table[1].name, table[1].count)
  }
}
''',
    'hooks': '''#file(raw)
use "std/console"
use arch "core/arch/aarch64"
use stack "core/embedded/stack"
extern stack_top "__dyn_stack_top": u8
extern stack_bottom "__dyn_stack_bottom": u8
// QEMU gives an ELF entry no stack: the entry is only #asm (no prologue)
// and moves to the board's stack, the top of RAM.
const StackTop: usize = 0x48000000
export fn entry "kmain"() {
  #asm({
    "mov x0, {}"
    "mov sp, x0"
    "b {}"
  }, StackTop, kernel_main)
}
fn kernel_main() {
  stack.set_bottom(#cast(usize, &stack_bottom))
  console.println("runtime none: entered at kmain, stack top 0x{x}", #cast(usize, &stack_top))
  for true {
    arch.wfi()
  }
}
export fn console "dyn_hook_console_write"(data: *const u8, size: usize) {
  for i in 0..size {
    for (#volatile_load(u32, 0x09000018) & 0x20) != 0 {
    }
    #volatile_store(u32, 0x09000000, #cast(u32, #cast(*const u8, #cast(usize, data) + i).*))
  }
}
''',
}

with tempfile.TemporaryDirectory(prefix='dyn-aarch64-none-') as directory:
    work = Path(directory)
    for name, text in PROGRAMS.items():
        (work / name).mkdir()
        (work / name / 'main.dyn').write_text(text)

    # 1. The built-in board is the shipped file.
    for mode in ([], ['--release']):
        built, boarded, named = (work / f'hello{len(mode)}-{kind}.elf' for kind in ('target', 'board', 'name'))
        run(DYN, 'build', work / 'hello', '--target', 'aarch64-none', '--quiet', '--no-cache', '--output', built,
            *mode, check=True)
        run(DYN, 'build', work / 'hello', '--board', ROOT / 'boards/qemu-virt-aarch64.dcf', '--quiet', '--no-cache',
            '--output', boarded, *mode, check=True)
        run(DYN, 'build', work / 'hello', '--board', 'qemu-virt-aarch64', '--quiet', '--no-cache', '--output', named,
            *mode, check=True)
        expect(built.read_bytes() == boarded.read_bytes() == named.read_bytes(),
               'aarch64-none: the built-in board differs from boards/qemu-virt-aarch64.dcf')
        machine, entry, segments = elf(built)
        expect(machine == 183 and entry == 0x40200000, f'machine {machine}, entry 0x{entry:x}')
        expect(segments and segments[0][0] == 0x40200000 and segments[0][3] == 5, f'segments {segments}')
        expect(all(0x40200000 <= s[0] and s[0] + s[2] <= 0x47f00000 for s in segments), f'segments {segments}')

    # 2. Boot under QEMU.
    for mode in ([], ['--release']):
        label = 'release' if mode else 'debug'
        images = {}
        for name in ('hello', 'panic', 'overflow', 'fault', 'status', 'boot'):
            images[name] = work / f'{name}{len(mode)}.elf'
            run(DYN, 'build', work / name, '--target', 'aarch64-none', '--quiet', '--output', images[name], *mode,
                check=True)
        if not QEMU:
            continue
        status, out = boot(images['hello'])
        expect(status == 0 and out.startswith('hello 6765 135 4.5 dtb 0x40000000 magic 0xedfe0dd0'),
               f'{label} hello: {status} {out!r}')
        status, out = boot(images['panic'])
        trace = 'stack trace:\n  at inner' in out
        expect(status == 101 and 'before\nboom\n' in out and trace == (label == 'debug'), f'{label} panic: {status} {out!r}')
        status, out = boot(images['overflow'])
        expect(status == 104 and out.endswith('stack overflow\n'), f'{label} overflow: {status} {out!r}')
        status, out = boot(images['fault'])
        expect(status == 102 and out.endswith('unexpected trap\n'), f'{label} fault: {status} {out!r}')
        status, out = boot(images['status'])
        expect(status == 7 and out == 'exit 7\n', f'{label} status: {status} {out!r}')
        # Semihosting off: the hlt traps and PSCI SYSTEM_OFF ends QEMU with 0.
        status, out = boot(images['status'], semihosting=False)
        expect(status == 0 and out == 'exit 7\n', f'{label} no semihosting: {status} {out!r}')
        # Entered at EL2 (QEMU with virtualization): the runtime drops to EL1.
        status, out = boot(images['hello'], 'virtualization=on')
        expect(status == 0 and out.startswith('hello 6765'), f'{label} EL2: {status} {out!r}')

    # 3. A Linux arm64 Image: the header, then the image; x0 is the devicetree.
    board = work / 'image.dcf'
    board.write_text('''target = "aarch64-none"
memory = [
  { name = "ram", origin = 0x40200000, length = 0x400000 }
]
image { region = "ram", format = "linux" }
stack { size = 0x10000 }
heap { boot = true }
''')
    for mode in ([], ['--release']):
        image = work / f'Image{len(mode)}'
        run(DYN, 'build', work / 'boot', '--board', board, '--quiet', '--output', image, *mode, check=True)
        data = image.read_bytes()
        code0, = struct.unpack_from('<I', data, 0)
        text_offset, image_size, flags = struct.unpack_from('<QQQ', data, 8)
        machine, entry, segments = elf(f'{image}.elf')
        expect(code0 >> 26 == 5 and 0x40200000 + (code0 & 0x3ffffff) * 4 == entry, f'code0 0x{code0:08x}, entry 0x{entry:x}')
        expect(text_offset == 0x200000 and flags == 10 and data[56:60] == b'ARM\x64', f'header {data[:64].hex()}')
        top = max(s[0] + s[2] for s in segments)
        file_end = max(s[0] + s[1] for s in segments) - 0x40200000
        table = (file_end + 7) // 8 * 8
        link_base, count = struct.unpack_from('<QQ', data, table)
        expect(link_base == 0x40200000 and count > 0 and len(data) == table + 16 + 4 * count,
               f'relocation table at 0x{table:x}: base 0x{link_base:x} count {count}, Image {len(data)} bytes')
        expect(image_size == (max(top - 0x40200000, len(data)) + 4095) // 4096 * 4096,
               f'image_size 0x{image_size:x}, top 0x{top:x}')
        for k in range(count):
            at, = struct.unpack_from('<I', data, table + 16 + 4 * k)
            value, = struct.unpack_from('<Q', data, at)
            expect(0x40200000 <= value <= 0x40200000 + image_size, f'relocation at 0x{at:x}: 0x{value:x}')
        if QEMU:
            status, out = boot(image)
            lines = out.splitlines()
            words = lines[0].split() if lines else []
            ok = status == 0 and len(words) == 4 and words[0] == 'dtb' and int(words[1], 16) >= 0x40600000
            expect(ok and int(words[3], 16) >= 0x40600000 and lines[1].endswith(' first second 2'),
                   f'Image boot: {status} {out!r}')
            # The loader puts the Image at RAM + text_offset: 128 MiB higher
            # than it was linked, in 256 MiB of RAM.
            moved = work / f'Image{len(mode)}.moved'
            moved.write_bytes(data[:8] + struct.pack('<Q', 0x8200000) + data[16:])
            result = run('timeout', '30', *QEMU, '-machine', 'virt', '-cpu', 'cortex-a72', '-m', '256M', '-nographic',
                         '-nic', 'none', '-semihosting-config', 'enable=on,target=native', '-kernel', moved)
            lines = result.stdout.replace('\r', '').splitlines()
            data_words = lines[1].split() if len(lines) > 1 else []
            expect(result.returncode == 0 and len(data_words) == 5 and int(data_words[1], 16) >= 0x48200000 and
                   data_words[2:] == ['first', 'second', '2'], f'moved Image boot: {result.returncode} {lines!r}')
    regioned = work / 'regioned.dcf'
    regioned.write_text(board.read_text().replace('stack { size = 0x10000 }', 'stack { region = "ram", size = 0x10000 }'))
    result = run(DYN, 'build', work / 'boot', '--board', regioned, '--output', work / 'x')
    expect(result.returncode != 0 and 'reserve its stack in the image' in result.stderr + result.stdout, result.stderr)
    result = run(DYN, 'build', work / 'boot', '--board', board, '--linker-script', board, '--output', work / 'x')
    expect(result.returncode != 0 and 'takes no --linker-script' in result.stderr + result.stdout, result.stderr)

    # 4. Runtime none: the program's export fn entry and console hook.
    hooks = work / 'hooks.dcf'
    hooks.write_text((ROOT / 'boards/qemu-virt-aarch64.dcf').read_text().replace(
        'target = aarch64-none', 'target = aarch64-none\nruntime = none\nentry = kmain'))
    for mode in ([], ['--release']):
        image = work / f'hooks{len(mode)}.elf'
        run(DYN, 'build', work / 'hooks', '--board', hooks, '--quiet', '--output', image, *mode, check=True)
        machine, entry, segments = elf(image)
        expect(0x40200000 <= entry < 0x40200000 + segments[0][1], f'hooks entry 0x{entry:x}')
        if QEMU:
            result = run('timeout', '5', *QEMU, '-machine', 'virt', '-cpu', 'cortex-a72', '-nographic', '-nic', 'none',
                         '-kernel', image)
            expect('runtime none: entered at kmain, stack top 0x48000000' in result.stdout, f'runtime none: {result.stdout!r}')

    # 5. core/arch/aarch64 on QEMU.
    for mode in ([], ['--release']):
        image = work / f'arch{len(mode)}.elf'
        run(DYN, 'build', ROOT / 'tests/core-arch/aarch64', '--target', 'aarch64-none', '--quiet', '--output', image,
            *mode, check=True)
        if QEMU:
            status, out = boot(image)
            expected = ['[arch] EL1 on core 0', '[arch] breakpoints 2, svc 0x2a returned 0x2b', '[arch] timer: 5 interrupts',
                        '[arch] psci 1.1', '[arch] core 1 started; shared counter 200000']
            expect(status == 0 and all(line in out for line in expected), f'core/arch {mode}: {status} {out!r}')

if failures:
    sys.exit(1)
print('PASS aarch64-none: built-in board, EL1 runtime, panic/overflow/trap exits, semihosting and PSCI, EL2 entry, '
      'Linux Image, runtime none, core/arch traps/timer/GIC/PSCI/second core' + ('' if QEMU else ' (no QEMU: structure only)'))
