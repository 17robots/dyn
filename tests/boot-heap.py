#!/usr/bin/env python3
"""heap.boot: arenas take the memory found at boot, so a board names no RAM
size. Under QEMU (when installed) riscv64-none in machine mode (-bios none)
and supervisor mode (OpenSBI, which reserves its own image in the
devicetree) and riscv32-none take a 96 MiB arena from a 128 MiB machine and
fail on a 64 MiB one, with a board whose only region is the image's 4 MiB;
the arena lies in RAM after the image. mem.set_region gives the region
directly. A board with heap.boot and a size is an error."""
import os
from pathlib import Path
import shutil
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


APP = '''#file(raw)
use "std/console"
use fdt "core/embedded/fdt"

extern boot_dtb "dyn_boot_dtb": usize
extern image_start "_start": u8
extern image_end "__dyn_image_end": u8
extern fn set_heap "dyn_region_set_heap"(start: usize, end: usize)

fn main() {
  tree := fdt.open(boot_dtb) catch { #panic("no dtb") }
  start_addr := #cast(usize, &image_start)
  end_addr := #cast(usize, &image_end)
  taken: [1]fdt.Reg = [fdt.Reg{ address: #cast(u64, start_addr), size: #cast(u64, end_addr - start_addr) }]
  free := fdt.largest_free(&tree, taken[..]) catch { #panic("no ram") }
  set_heap(#cast(usize, free.address), #cast(usize, free.address + free.size))
  region {
    bytes := #alloc_many(u8, 96 * 1024 * 1024)
    bytes[3] = 40
    console.println("hello {} at {x} after {x}", bytes[3] + 2, #cast(usize, &bytes[0]), end_addr)
  }
}
'''

REGION = '''#file(raw)
use "std/console"

extern fn set_heap "dyn_region_set_heap"(start: usize, end: usize)

backing: [131072]u8

fn main() {
  start := #cast(usize, &backing[0])
  set_heap(start, start + backing.len)
  region {
    bytes := #alloc_many(u8, 16)
    console.println("inside {}", #cast(usize, &bytes[0]) >= start && #cast(usize, &bytes[0]) < start + backing.len)
  }
}
'''

PROVIDER = '''#file(raw)
use "std/console"

extern fn set_page_provider "dyn_region_set_page_provider"(
  alloc_fn: fn(usize) usize,
  free_fn: fn(usize, usize),
)

const SlotSize: usize = 32768
slot_mem: [3][32768]u8
slot_used: [3]bool
alloc_calls: usize
free_calls: usize

fn kalloc_pages(bytes: usize) usize {
  if bytes > SlotSize { return 0 }
  for i in 0..3 {
    if !slot_used[i] {
      slot_used[i] = true
      alloc_calls += 1
      return #cast(usize, &slot_mem[i][0])
    }
  }
  return 0
}

fn kfree_pages(addr: usize, _bytes: usize) {
  for i in 0..3 {
    if addr == #cast(usize, &slot_mem[i][0]) {
      slot_used[i] = false
      free_calls += 1
      return
    }
  }
}

struct Entity {
  data: []u8,
  mem: region,
}

fn main() {
  set_page_provider(kalloc_pages, kfree_pages)
  a := Entity{ mem: region(block: 32768) }
  in a.mem { a.data = #alloc_many(u8, 4096) }
  b := Entity{ mem: region(block: 32768) }
  in b.mem { b.data = #alloc_many(u8, 4096) }
  before_free := free_calls
  // Free older entity `a` BEFORE `b`: page provider must reclaim its block immediately!
  a = Entity{}
  after_free := free_calls
  // Third entity succeeds by reusing the freed slot while `b` is still alive!
  c := Entity{ mem: region(block: 32768) }
  in c.mem {
    c.data = #alloc_many(u8, 4096)
    c.data[0] = 77
  }
  ok := after_free == before_free + 1 && c.data[0] == 77
  c = Entity{}
  b = Entity{}
  console.println("provider {} {}", ok, free_calls >= 3)
}
'''


def board(target, origin, privilege='machine'):
    return f'''target = "{target}"
privilege = "{privilege}"
memory = [
  {{ name = "image", origin = {origin:#x}, length = 0x400000 }}
]
image {{ region = "image" }}
stack {{ size = 0x10000 }}
heap {{ boot = true }}
'''


def run(*command, timeout=120):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, timeout=timeout)


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    app = work / 'app'
    app.mkdir()
    (app / 'main.dyn').write_text(APP)
    cases = [('riscv64-none', 0x80000000, 'machine', 'qemu-system-riscv64', 'none'),
             ('riscv64-none', 0x80200000, 'supervisor', 'qemu-system-riscv64', 'default'),
             ('riscv32-none', 0x80000000, 'machine', 'qemu-system-riscv32', 'none')]
    for target, origin, privilege, qemu, bios in cases:
        path = work / f'{target}-{privilege}.dcf'
        path.write_text(board(target, origin, privilege))
        for mode in ([], ['--release']):
            image = work / f'{target}-{privilege}{len(mode)}.elf'
            result = run(DYN, 'build', app, '--board', path, *mode, '--quiet', '--output', image)
            expect(result.returncode == 0, f'{target} {privilege}: {result.stderr}')
            if result.returncode or not shutil.which(qemu):
                continue
            for megabytes, fits in ((128, True), (64, False)):
                out = run(qemu, '-machine', 'virt', '-m', f'{megabytes}M', '-bios', bios, '-nographic', '-kernel', image,
                          timeout=60)
                text = out.stdout.replace('\r', '')
                line = [l for l in text.splitlines() if l.startswith('hello 42 at ')]
                if fits:
                    expect(out.returncode == 0 and line, f'{target} {privilege} {megabytes}M: {text[-300:]!r}')
                    if line:
                        at, after = (int(x, 16) for x in line[0].split(' at ')[1].split(' after '))
                        expect(after <= at < 0x80000000 + (megabytes << 20), f'{target} {privilege}: {line[0]}')
                else:
                    expect(out.returncode == 101 and 'region: out of memory' in text,
                           f'{target} {privilege} {megabytes}M fits: {text[-300:]!r}')

    # mem.set_region, here on a machine whose board has no heap at all.
    region = work / 'region'
    region.mkdir()
    (region / 'main.dyn').write_text(REGION)
    image = work / 'region.elf'
    result = run(DYN, 'build', region, '--target', 'riscv64-none', '--quiet', '--output', image)
    expect(result.returncode == 0, f'set_region: {result.stderr}')
    if result.returncode == 0 and shutil.which('qemu-system-riscv64'):
        out = run('qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel', image, timeout=60)
        expect(out.stdout.replace('\r', '') == 'inside true\n', f'set_region: {out.stdout!r}')
    # dyn_region_set_page_provider: out-of-order mem: region freeing via kernel page allocator.
    provider = work / 'provider'
    provider.mkdir()
    (provider / 'main.dyn').write_text(PROVIDER)
    pimage = work / 'provider.elf'
    result = run(DYN, 'build', provider, '--target', 'riscv64-none', '--quiet', '--output', pimage)
    expect(result.returncode == 0, f'set_page_provider: {result.stderr}')
    if result.returncode == 0 and shutil.which('qemu-system-riscv64'):
        out = run('qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel', pimage, timeout=60)
        expect(out.stdout.replace('\r', '') == 'provider true true\n', f'set_page_provider: {out.stdout!r}')
    # x86_64-none: heap.boot leaves the region to the program.
    kernel = work / 'kernel'
    kernel.mkdir()
    (kernel / 'main.dyn').write_text('''#file(raw)
extern fn set_heap "dyn_region_set_heap"(start: usize, end: usize)

export fn entry "kmain"(start: usize, end: usize) {
  set_heap(start, end)
  region {
    _ = #alloc_many(u8, 16)
  }
}
''')
    (work / 'x86.dcf').write_text('''target = "x86_64-none"
runtime = "none"
float = "none"
entry = "kmain"
memory = [
  { name = "kernel", origin = 0xffffffff80000000, length = 0x200000 }
]
image { region = "kernel" }
stack { size = 0x4000 }
heap { boot = true }
''')
    result = run(DYN, 'build', kernel, '--board', work / 'x86.dcf', '--quiet', '--output', work / 'kernel.elf')
    expect(result.returncode == 0, f'x86_64-none heap.boot: {result.stderr}')
    # heap.boot takes no size.
    bad = work / 'bad.dcf'
    bad.write_text(board('riscv64-none', 0x80000000).replace('heap { boot = true }', 'heap { boot = true, size = 4096 }'))
    result = run(DYN, 'build', app, '--board', bad, '--quiet', '--output', work / 'bad.elf')
    expect(result.returncode != 0 and 'heap: boot = true finds the memory at boot; it takes no region or size'
           in result.stderr, result.stderr)

if failures:
    sys.exit(1)
print('PASS boot heap: devicetree RAM in machine, supervisor and RV32 images, set_region, x86_64-none, board errors')
