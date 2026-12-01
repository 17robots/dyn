#!/usr/bin/env python3
"""core/embedded/fdt reads flattened devicetrees.

1. A blob this test builds (nested buses with their own #address-cells,
   /memreserve/ entries, /reserved-memory, compatible lists, NOPs) is
   #load'ed into a host program, which prints what the reader finds; the
   values are the ones the test put in. Malformed blobs fail with the
   error the reader names.
2. Under QEMU (when installed) a riscv64-none program reads the blob the
   firmware passes (dyn_boot_dtb): machine mode with -bios none and
   supervisor mode under OpenSBI, at two RAM sizes."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def cells(*values):
    return b''.join(struct.pack('>I', v) for v in values)


def fdt(tree, reservations=(), nops=False):
    """A version-17 blob of tree: (name, [(property, bytes)], [children])."""
    strings = bytearray()
    offsets = {}
    structure = bytearray()

    def string(name):
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name.encode() + b'\0')
        return offsets[name]

    def pad():
        while len(structure) % 4:
            structure.append(0)

    def node(name, properties, children):
        structure.extend(struct.pack('>I', 1) + name.encode() + b'\0')
        pad()
        for key, value in properties:
            if nops:
                structure.extend(struct.pack('>I', 4))
            structure.extend(struct.pack('>III', 3, len(value), string(key)) + value)
            pad()
        for child in children:
            node(*child)
        structure.extend(struct.pack('>I', 2))
    node(*tree)
    structure.extend(struct.pack('>I', 9))
    reserve = b''.join(struct.pack('>QQ', a, s) for a, s in reservations) + bytes(16)
    header = 40
    reserve_at = (header + 7) & ~7
    structure_at = reserve_at + len(reserve)
    strings_at = structure_at + len(structure)
    total = strings_at + len(strings)
    blob = struct.pack('>10I', 0xd00dfeed, total, structure_at, strings_at, reserve_at, 17, 16, 3, len(strings),
                       len(structure))
    blob += bytes(reserve_at - header) + reserve + bytes(structure) + bytes(strings)
    return blob


TREE = ('', [('#address-cells', cells(2)), ('#size-cells', cells(2)), ('compatible', b'test,board\0'),
             ('model', b'Dyn test board\0')], [
    ('chosen', [('stdout-path', b'/soc/serial@1000\0')], []),
    ('memory@80000000', [('device_type', b'memory\0'), ('reg', cells(0, 0x80000000, 0, 0x4000000))], []),
    ('memory@100000000', [('device_type', b'memory\0'),
                          ('reg', cells(1, 0, 0, 0x2000000, 1, 0x8000000, 0, 0x1000000))], []),
    ('reserved-memory', [('#address-cells', cells(2)), ('#size-cells', cells(2)), ('ranges', b'')], [
        ('firmware@80000000', [('reg', cells(0, 0x80000000, 0, 0x40000)), ('no-map', b'')], []),
        ('shared@84000000', [('reg', cells(0, 0x84000000, 0, 0x1000))], []),
    ]),
    ('cpus', [('#address-cells', cells(1)), ('#size-cells', cells(0))], [
        ('cpu@0', [('device_type', b'cpu\0'), ('reg', cells(0)), ('compatible', b'test,core\0riscv\0')], []),
        ('cpu@1', [('device_type', b'cpu\0'), ('reg', cells(1)), ('compatible', b'test,core\0riscv\0')], []),
    ]),
    ('soc', [('#address-cells', cells(1)), ('#size-cells', cells(1)), ('compatible', b'simple-bus\0')], [
        ('serial@1000', [('reg', cells(0x1000, 0x100)), ('compatible', b'test,uart\0ns16550a\0')], []),
        ('timer@2000', [('reg', cells(0x2000, 0x10, 0x3000, 0x20)), ('compatible', b'test,timer\0')], []),
    ]),
])

HOST = '''use "std/console"
use fdt "core/embedded/fdt"

const Blob: []const u8 = #load("tree.dtb")

fn show(tree: *const fdt.Tree, path: []const u8) {
  node := fdt.find(tree, path) catch err {
    console.println("{} missing", path)
    return
  }
  console.println("{} is {} at depth {} cells {} {}", path, node.name, node.depth, node.address_cells, node.size_cells)
}

fn third_missing(tree: *const fdt.Tree, timer: fdt.Node) bool {
  _ = fdt.reg(tree, timer, 2) catch err { return err == fdt.FdtErr.NotFound }
  return false
}

fn main() {
  tree := fdt.read(Blob) catch { #panic("read") }
  console.println("boot cpu {} size {}", tree.boot_cpu, fdt.size(&tree))
  root := fdt.root(&tree)
  model := fdt.property_string(&tree, root, "model") catch "?"
  console.println("model {}", model)
  show(&tree, "/")
  show(&tree, "/soc/serial@1000")
  show(&tree, "/soc/serial")
  show(&tree, "/cpus/cpu@1")
  show(&tree, "/memory")
  show(&tree, "/nothing")
  show(&tree, "/soc/serial@2000")
  uart := fdt.find_compatible(&tree, "ns16550a") catch { #panic("uart") }
  base := fdt.reg(&tree, uart, 0) catch { #panic("reg") }
  console.println("uart {} at {x} size {x}", uart.name, base.address, base.size)
  timer := fdt.find(&tree, "/soc/timer") catch { #panic("timer") }
  second := fdt.reg(&tree, timer, 1) catch { #panic("timer reg") }
  console.println("timer second {x} {x}", second.address, second.size)
  console.println("timer third {}", third_missing(&tree, timer))
  cpu := fdt.find(&tree, "/cpus/cpu@1") catch { #panic("cpu") }
  id := fdt.reg(&tree, cpu, 0) catch { #panic("cpu reg") }
  console.println("cpu {} riscv {} arm {}", id.address, fdt.is_compatible(&tree, cpu, "riscv"),
             fdt.is_compatible(&tree, cpu, "arm"))
  for i in 0..4 {
    range := fdt.memory(&tree, i) catch {
      console.println("memory {} none", i)
      break
    }
    console.println("memory {} {x} {x}", i, range.address, range.size)
  }
  for i in 0..3 {
    entry := fdt.reservation(&tree, i) catch {
      console.println("memreserve {} none", i)
      break
    }
    console.println("memreserve {} {x} {x}", i, entry.address, entry.size)
  }
  for i in 0..3 {
    entry := fdt.reserved(&tree, i) catch {
      console.println("reserved {} none", i)
      break
    }
    console.println("reserved {} {x} {x}", i, entry.address, entry.size)
  }
  state := fdt.walk(&tree)
  names := 0
  for {
    node := fdt.next(&state)
    if state.ended { break }
    names += 1
  }
  console.println("{} nodes failed {}", names, state.failed)
}
'''

EXPECTED = '''boot cpu 3 size {size}
model Dyn test board
/ is  at depth 0 cells 2 1
/soc/serial@1000 is serial@1000 at depth 2 cells 1 1
/soc/serial is serial@1000 at depth 2 cells 1 1
/cpus/cpu@1 is cpu@1 at depth 2 cells 1 0
/memory is memory@80000000 at depth 1 cells 2 2
/nothing missing
/soc/serial@2000 missing
uart serial@1000 at 1000 size 100
timer second 3000 20
timer third true
cpu 1 riscv true arm false
memory 0 80000000 4000000
memory 1 100000000 2000000
memory 2 108000000 1000000
memory 3 none
memreserve 0 87f00000 100000
memreserve 1 none
reserved 0 80000000 40000
reserved 1 84000000 1000
reserved 2 none
13 nodes failed false
'''

BOOT = '''use "std/console"
use fdt "core/embedded/fdt"

extern boot_dtb "dyn_boot_dtb": usize

fn main() {
  tree := fdt.open(boot_dtb) catch { #panic("no devicetree") }
  ram := fdt.memory(&tree, 0) catch { #panic("no memory") }
  uart := fdt.find_compatible(&tree, "ns16550a") catch { #panic("no uart") }
  base := fdt.reg(&tree, uart, 0) catch { #panic("no reg") }
  console.println("ram {x} {x} uart {x}", ram.address, ram.size, base.address)
}
'''

with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    host = work / 'host'
    host.mkdir()
    blob = fdt(TREE, reservations=[(0x87f00000, 0x100000)], nops=True)
    (host / 'tree.dtb').write_bytes(blob)
    (host / 'main.dyn').write_text(HOST)
    for mode in ([], ['--release']):
        program = work / f'host{len(mode)}'
        result = subprocess.run([DYN, 'build', host, *mode, '--quiet', '--output', program], capture_output=True,
                                text=True, timeout=180)
        expect(result.returncode == 0, f'host build: {result.stderr}')
        if result.returncode == 0:
            out = subprocess.run([program], capture_output=True, text=True, timeout=30).stdout
            expected = EXPECTED.replace('{size}', str(len(blob)))
            expect(out == expected, f'host {mode}:\n{out}\nexpected:\n{expected}')
    # Malformed blobs.
    bad = host / 'bad'
    bad.mkdir()
    (bad / 'main.dyn').write_text('''use "std/console"
use fdt "core/embedded/fdt"

const Magic: []const u8 = #load("magic.dtb")
const Cut: []const u8 = #load("cut.dtb")
const Token: []const u8 = #load("token.dtb")

fn read_fails(blob: []const u8, want: fdt.FdtErr) bool {
  _ = fdt.read(blob) catch err { return err == want }
  return false
}

fn find_fails(blob: []const u8, want: fdt.FdtErr) bool {
  tree := fdt.read(blob) catch { return false }
  _ = fdt.find_compatible(&tree, "x") catch err { return err == want }
  return false
}

fn main() {
  console.println("magic {}", read_fails(Magic, fdt.FdtErr.BadHeader))
  console.println("cut {}", read_fails(Cut, fdt.FdtErr.Malformed))
  console.println("token {}", find_fails(Token, fdt.FdtErr.Malformed))
}
''')
    (bad / 'magic.dtb').write_bytes(b'\0' * 4 + blob[4:])
    (bad / 'cut.dtb').write_bytes(blob[:len(blob) // 2])
    broken = bytearray(blob)
    structure_at = struct.unpack_from('>I', blob, 8)[0]
    struct.pack_into('>I', broken, structure_at + 8, 7)  # a token that does not exist, for the root's first NOP
    (bad / 'token.dtb').write_bytes(bytes(broken))
    result = subprocess.run([DYN, 'build', bad, '--quiet', '--output', work / 'bad'], capture_output=True, text=True,
                            timeout=180)
    expect(result.returncode == 0, f'bad build: {result.stderr}')
    if result.returncode == 0:
        out = subprocess.run([work / 'bad'], capture_output=True, text=True, timeout=30).stdout
        expect(out == 'magic true\ncut true\ntoken true\n', f'malformed: {out!r}')

    # The firmware's blob under QEMU.
    if shutil.which('qemu-system-riscv64'):
        boot = work / 'boot'
        boot.mkdir()
        (boot / 'main.dyn').write_text(BOOT)
        for name, flags, bios in (('machine', [], 'none'),
                                  ('supervisor', ['--board', ROOT / 'boards/qemu-virt-riscv64-sbi.dcf'], 'default')):
            image = work / f'{name}.elf'
            result = subprocess.run([DYN, 'build', boot, '--target', 'riscv64-none', *flags, '--quiet', '--output',
                                     image], capture_output=True, text=True, timeout=180)
            expect(result.returncode == 0, f'{name} build: {result.stderr}')
            if result.returncode:
                continue
            for megabytes in (128, 512):
                out = subprocess.run(['qemu-system-riscv64', '-machine', 'virt', '-m', f'{megabytes}M', '-bios', bios,
                                      '-nographic', '-kernel', image], capture_output=True, text=True,
                                     timeout=60).stdout.replace('\r', '')
                want = f'ram 80000000 {megabytes << 20:x} uart 10000000\n'
                expect(out.endswith(want), f'{name} {megabytes}M: {out[-200:]!r}')

if failures:
    sys.exit(1)
print('PASS fdt: nodes, paths, cells, reg, compatible, memory, reservations, malformed blobs, the firmware\'s blob')
