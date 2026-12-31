# Bare metal

The experimental `riscv32-none-soft` target uses the ILP32 integer calling
convention and software binary32/binary64 arithmetic. It runs on the same
QEMU `virt` layout without an FPU:

```sh
dyn build app --target riscv32-none-soft --output app-soft.elf
qemu-system-riscv32 -machine virt -cpu sifive-e31 -bios none -nographic -kernel app-soft.elf
```

Software arithmetic rounds to nearest, ties to even, with gradual underflow.
NaN results are canonical quiet NaNs; floating exception flags are not exposed.
Release builds use SSA where supported; debug builds use the tree emitter.
`tests/rv32-soft.py` checks
debug/release execution, C interoperability, and absence of floating-point
instructions throughout executable sections of the linked image.

`thumbv7em-none-soft` uses the integer AAPCS convention and the same software
arithmetic on QEMU `mps2-an500`. Startup leaves FPU access disabled; internal
64-bit values use core registers and frame storage. Build with
`dyn build app --target thumbv7em-none-soft --output app-soft.elf`, then run:

```sh
qemu-system-arm -machine mps2-an500 -semihosting-config enable=on,target=native -nographic -kernel app-soft.elf
```

Release builds likewise use SSA where supported. `tests/thumb-soft.py` verifies disabled
FPU access, C interoperability, recursive frames, panic cleanup, and a strict
mapping-aware scan for VFP instructions. The linker validates ARM floating
calling conventions from explicit ELF flags and AEABI file attributes.

`--target riscv64-none`, `--target riscv32-none` and `--target thumbv7em-none`
build a static image that runs with no operating system. All three targets
are experimental. The default profiles support one emulated board each. The RISC-V targets run on the
QEMU `virt` machine (RV64GC or RV32GC), entered in machine mode on one hart.
`thumbv7em-none` runs on the QEMU `mps2-an500` board, a Cortex-M7 with a
double-precision FPU:

```sh
dyn build app --target riscv64-none --output app.elf
qemu-system-riscv64 -machine virt -bios none -nographic -kernel app.elf

dyn build app --target riscv32-none --output app32.elf
qemu-system-riscv32 -machine virt -bios none -nographic -kernel app32.elf

dyn build app --target thumbv7em-none --output app-m7.elf
qemu-system-arm -machine mps2-an500 -semihosting-config enable=on,target=native \
  -nographic -kernel app-m7.elf
```

On `riscv32-none`, pointers and `usize` are 32 bits and the image is an ELF32
file. `u64`, `i64` and `f64` keep their full width: 64-bit integers live in
register pairs, so their arithmetic costs a few instructions more than 32-bit
arithmetic, and 64-bit division and checked multiplication call runtime
helpers. Calls follow the ILP32D convention.

`thumbv7em-none` uses the same 32-bit model with Thumb-2 instructions and the
AAPCS calling convention with floating-point registers (`eabihf`). The core
has too few registers to hold every 64-bit value in a register pair, so some
high words live in floating-point registers and cost one extra move each.

`dyn run` refuses bare-metal targets: run the image under QEMU or load it on
the board.

## What the runtime provides

The table describes the built-in boards (see [Board files](#board-files)); a
board moves the image, stack and region memory.

| Need | RISC-V (`virt`) | Cortex-M7 (`mps2-an500`) |
| --- | --- | --- |
| Start | Code starts at `0x80000000`. The runtime sets the stack, enables the FPU, clears `.bss` and calls `main`. | The vector table is at address 0 in SSRAM1 (4 MiB, which holds the whole image). The runtime enables the FPU and the UART, clears `.bss` and calls `main`. |
| Output | `console.stdout()` and `console.stderr()` (and so `console.println`) write to the NS16550 UART at `0x10000000`. | The CMSDK UART0 at `0x40004000`. |
| Memory | Regions use the RAM between the end of the image and the stack. | Regions use 3 MiB of SSRAM2/3 from `0x20000000`. |
| Stack | The last 1 MiB of the default 128 MiB of RAM. | The last 1 MiB of SSRAM2/3, below `0x20400000`. |
| Exit | Returning from `main` exits with status 0 through the SiFive test device at `0x100000`. | Arm semihosting (`SYS_EXIT_EXTENDED`); QEMU needs `-semihosting-config enable=on,target=native`. |

On both boards `console.stdin()` reports end of input, and regions take memory in
last-in first-out order. A panic runs the panic handler, prints the message (and a stack
trace in debug builds) to the UART, then exits with status 101. Any trap or
fault prints `unexpected trap` and exits with status 102. Generated Dyn code
checks stack space before allocating frames and outgoing argument storage.
Stack overflow prints `stack overflow` and exits with status 104 without
running defers. The runtime reserves 4 KiB of headroom for bounded assembly
helpers; external C and handwritten assembly must manage their own stack use.

Every bare-metal target reads the limit from the same word,
`dyn_stack_limit` (the stack's bottom plus the 4 KiB headroom). On RISC-V
the check is `auipc`, a load, an `addi` of the frame size and a branch; on
Thumb `movw`/`movt`, a load, an `add` and `cmp`/`bhs`; on `x86_64-none` a
RIP-relative `mov` into `r11`, an `add`, `cmp rsp, r11` and `jae` in each
prologue (four instructions and one load). The program defines
the word weakly in `.data` with the board's default above, so a kernel or
runtime start file may define it instead, and a stack can sit anywhere.
`core/embedded/stack` reads and moves it: `stack.set_bottom(address)`
before switching to another stack (a task's kernel stack, a second hart's
stack). There is one word per image, so harts that run at the same time
need stacks above the smallest bottom; only the lower bound is checked.
The module exists only on riscv64-none, riscv32-none, the thumbv7em-none
targets, x86_64-none and aarch64-none: using it on any other target is a compile error,
never a silent no-op. Hosted targets have no check and rely on guard pages.

The image needs no loader: its program headers place every segment inside RAM,
and the ELF headers are not loaded.

## Board files

A board file says where an image runs. It is a [DCF](https://github.com/17robots/dcf)
file, checked against [`boards/board.schema.dcf`](../../boards/board.schema.dcf), which documents
every key with its default. Names such as `riscv64-none` and `ram` are bare
words; only text with spaces or other punctuation needs quotes:

```dcf
// QEMU virt, RV64GC, machine mode, 128 MiB of RAM.
target = riscv64-none
privilege = machine
memory = [
  { name = ram, origin = 0x80000000, length = 0x8000000 }
]
image { region = ram }
stack { region = ram, size = 0x100000 }
heap { region = ram }
```

```sh
dyn build app --board boards/qemu-virt-riscv64.dcf --output app.elf
dyn build app --board qemu-virt-riscv64-sbi --output app.elf
```

`--board NAME`, a word without `/` and without the `.dcf` suffix, picks a
shipped board, embedded in the compiler: `qemu-virt-riscv64`,
`qemu-virt-riscv64-sbi`, `qemu-virt-riscv32`, `qemu-mps2-an500`,
`qemu-virt-aarch64`, `limine-x86_64`, `uefi-x86_64` and `uefi-aarch64`. Anything else
is a file.

A board gives the target (and `--target`, if also given, must agree), the
memory regions, where the image is linked (`image.region`, `image.address`),
the stack, the region heap, the runtime (`runtime`, `privilege`),
`float = none` for a `--no-float` build, and output sections for named
globals. A mistake is reported at the board's line and column with the key
path:

```text
app.dcf:8:48: error: stack.check: expected one of "global", "off"
app.dcf:7:18: error: image.region: no memory region is named "rom"
```

Every bare-metal build has a board. Without `--board`, a target uses its
built-in one, which is the same text as the shipped file:
`boards/qemu-virt-riscv64.dcf` for `riscv64-none`, `qemu-virt-riscv32.dcf`
for both `riscv32-none` targets, `qemu-mps2-an500.dcf` for both
`thumbv7em-none` targets and `qemu-virt-aarch64.dcf` for `aarch64-none`
(`tests/boards.py` and `tests/aarch64-none.py` check that building with the
file gives the same bytes). `boards/qemu-virt-riscv64-sbi.dcf` is the same
machine in supervisor mode under OpenSBI.

The compiler's own linker lays the image out from the board; no linker
script is needed:

- **Image.** Code first at `image.address` (the region's origin by default),
  then constants, then data and `.bss`. The image must fit its region, below
  the stack when they share one. `image.data_region` puts writable data in
  another region (a flash board; Thumb only), with its initial bytes in the
  image region for the start runtime to copy.
- **Stack.** `stack.region` gives the stack the top `stack.size` bytes of that
  region. Without a region the stack is reserved in the image after `.bss`
  (zeroed by the loader, as `.bss` is), for a loader that maps only the image.
  `stack.check = global` (the default) is the one `dyn_stack_limit` word
  described under [What the runtime provides](#what-the-runtime-provides):
  it starts at the stack's bottom plus 4 KiB, a constant when the stack is in
  a region and the linker symbol `__dyn_stack_limit` when it is reserved in
  the image. `"off"` emits no stack checks (use guard pages); the word then
  starts at 0, so the runtime's own checks always pass.
- **Heap.** The memory `region` blocks take. In the image's region it
  starts on the first page after the image (and any placed sections) and
  ends below the stack or at the region's end, or after `heap.size` bytes.
  In another region it starts at the region's origin. Without a region,
  `heap.size` bytes are reserved in the image after the stack. Without a
  `heap` table there is no dynamic region memory. `heap { boot = true }` takes the
  memory found at boot instead, so the board names no RAM size: on RISC-V
  the first region takes the largest RAM range of the firmware's devicetree
  (`dyn_boot_dtb`, read with `core/embedded/fdt`) that the image, the stack,
  the blob, `/memreserve/` and `/reserved-memory` leave free; on x86_64 and
  Thumb, where Dyn knows no boot protocol, there is none until the program
  calls `dyn_region_set_heap(start, end)` with a range of its loader's memory map
  (Limine's, UEFI's), or registers its own page allocator with
  `dyn_region_set_page_provider(alloc_fn, free_fn)` (`fn(usize) usize`, `fn(usize, usize)`).
  Any bare-metal program may call `dyn_region_set_heap` or `dyn_region_set_page_provider`
  before its first dynamic region to choose the backing memory itself, as a kernel that
  splits RAM between regions and its page allocator (or backs regions directly from its
  page allocator for out-of-order freeing) does.
- **Symbols.** The linker defines `__dyn_stack_bottom`, `__dyn_stack_top`,
  `__dyn_stack_limit`, `__dyn_heap_start`, `__dyn_heap_end`, `__dyn_heap_boot`
  (1 with `heap.boot`), `__dyn_image_end` (the image's end, placed sections
  and reservations included) and, for each
  region, `__dyn_region_<name>_start` and `__dyn_region_<name>_end`, all
  absolute. The start runtimes read the stack and heap ones; a kernel can
  declare any of them with `extern name "symbol": u8` and take its address.

Named globals go to the board's own output sections, in board order, each in
its own segment:

```dcf
sections = [
  { name = .limine_requests, globals = [requests_start, base_revision, requests_end] }
  { name = .page_tables, align = 4096, globals = [./mm.root_table] }
]
```

A global is named as the build names it: by its name in the main module
(`requests_start`), else by the module's path and the name: a project
module from the project root (`"./mm.root_table"`), a library module by its
import path (`"core/embedded/stack.limit"`). Only variables are placed, not
`const`s, and a placed global is kept even when nothing uses it, so a
loader can find it. A variable with a constant initializer has its value in
the file; the rest of a section is zero-filled (`NOBITS` when nothing in it
has a value). A section is in the image's region after the image unless it
names another `region`, where it starts at the region's origin. With
`--emit-object` the object has the same sections, for a linker script to
place. A global the program does not have is an error at the board's line.

For a layout the board cannot describe, `--linker-script FILE` lays the
image out from a GNU linker script, still in Dyn's own linker:

```ld
ENTRY(_start)
MEMORY
{
  ram (rwx) : ORIGIN = 0x80000000, LENGTH = 128M
  rom (rx) : ORIGIN = 0x87000000, LENGTH = 1M
}
SECTIONS
{
  .text : { KEEP(*(.text.boot)) *(.text .text.*) } > ram
  .rodata : ALIGN(64) { *(.rodata .rodata.*) } > ram
  .data : { __data_begin = .; *(.data .data.*) . = ALIGN(8); } > ram AT> rom
  .bss : { *(.bss .bss.*) *(COMMON) } > ram
  _end = .;
  __dyn_heap_start = ALIGN(4096);
  __dyn_heap_end = ORIGIN(ram) + LENGTH(ram) - 1M;
  PROVIDE(__dyn_stack_top = ORIGIN(ram) + LENGTH(ram));
  /DISCARD/ : { *(.comment) }
}
```

The subset: `ENTRY` (it must name the board's entry), `MEMORY` regions
(`ORIGIN`/`org`, `LENGTH`/`len`, `K`/`M` suffixes), and in `SECTIONS`
output sections with an address, `AT(address)`, `ALIGN(n)`, `> region` and
`AT> region`, input sections as `file(pattern ...)` with `*` and `?`
(`COMMON` for common symbols), `KEEP`, `/DISCARD/`, symbol assignments
(`=`, `+=` and the other operators), `PROVIDE` (defined only when an input
uses the symbol and none defines it) and the location counter `.`, which
starts at the board's image address. Expressions have C's operators and
`ORIGIN`, `LENGTH`, `ALIGN(n)`, `ALIGN(e, n)`, `ADDR`, `SIZEOF`,
`LOADADDR`, `MIN`, `MAX`, `DEFINED` and `ABSOLUTE`. An input section no
pattern takes (an orphan) gets an output of its own name after the last
output of its kind (code, read-only data, data, zero-filled), as ld.lld
places it. Everything else (`SORT`, `INCLUDE`, `PHDRS`, `OVERLAY`, `BYTE`
and the like, `(NOLOAD)`) is an error naming the script's line, as are an
unknown region, a section that overflows its region, `.` moving backwards
and an expression on an undefined symbol.

Each output section is one load segment whose file offset is congruent to
its address. The board still decides the target, runtime, stack checks and
`float`; its symbols (`__dyn_region_*`, a stack or heap in a region) are
defined when the script does not define them, its `sections` are kept
from garbage collection (the script places them, or they are orphans), and
a stack or heap reserved in the image follows as the orphan `.dyn_stack`
and `.dyn_heap`. `DYN_LINKER=external` hands the script to `ld.lld -T`
instead; `tests/linker-scripts.py` checks that both lay a program out the
same.

## Runtime none

`runtime = none` in the board, or `--runtime none`, links no Dyn start
code: the image starts at the board's `entry`, which the program provides.
The ABI pieces of the runtime stay (memory copies, the panic and trace
machinery, the 64-bit helpers of the 32-bit targets, `core/embedded`'s
interrupt functions), and the console, exit and panic go through hooks the
program exports. Each has a weak default:

| Hook | Called for | Default |
| --- | --- | --- |
| `export fn f "dyn_hook_console_write"(data: *const u8, size: usize)` | `console.stdout()`, `console.stderr()`, panic messages and traces | discards the bytes |
| `export fn f "dyn_hook_exit"(status: i32)` | after a panic (101) or a stack overflow (104) | interrupts off, then waits for interrupts forever |
| `export fn f "dyn_hook_panic"(message: *const u8, size: usize)` | a panic, after the trace is captured and the panic handler ran | writes the message (and the trace in debug builds) to the console, then exits with 101 |

These are the only `dyn_` symbols a program may export; another
`dyn_hook_` name is an error that lists them. If `dyn_hook_exit` or
`dyn_hook_panic` returns, the runtime exits with the status or halts.

The entry is either assembly or an `export fn`:

- An `export fn` named by `entry` runs module initialization before its
  body, as `main` does, so it can be the whole program (`main` is then not
  needed). The loader must provide a stack: Limine does; OpenSBI and QEMU's
  `-bios none` reset do not. Nothing describes the loader's stack, so the
  stack limit word starts at 0 (no limit) in such a program: move to the
  board's stack with `arch.switch_stack(__dyn_stack_top, next)` and call
  `stack.set_bottom(__dyn_stack_bottom)` there.
- An assembly entry sets `sp` (to `__dyn_stack_top`, say), clears `.bss` if
  the loader does not, enables the FPU unless the build is `float = none`,
  and calls `main`, which runs initialization. A program whose entry is
  neither `main` nor an `export fn` but whose globals need initialization at
  run time is an error, since nothing would initialize them.

On RISC-V the input section that defines the entry is linked first, at
`image.address`: the CPU starts at the image's first byte (QEMU `-bios
none`). On Thumb the program's vector table must be at the image's start.
A stack overflow resets `sp` to `__dyn_stack_top` before it calls the
console hook.

The runtimes for `privilege = supervisor` (riscv64 only) use `sstatus`
and `stvec` instead of `mstatus` and `mtvec`, and `core/embedded/interrupt`
masks `sstatus.SIE`. Under OpenSBI the image is entered at `0x80200000` in
S-mode (`boards/qemu-virt-riscv64-sbi.dcf`):

```sh
dyn build app --board boards/qemu-virt-riscv64-sbi.dcf --output app.elf
qemu-system-riscv64 -machine virt -bios default -nographic -kernel app.elf
```

Both RISC-V start runtimes keep the hart id and the devicetree address the
firmware or QEMU passes in `a0` and `a1`, as the words `dyn_boot_hart` and
`dyn_boot_dtb` (`extern boot_dtb "dyn_boot_dtb": usize`).

`image { region = ram, format = linux }` makes a `riscv64-none` build a
Linux RISC-V Image, the format U-Boot's `booti` and OpenSBI load: `--output
Image` writes the raw bytes from the image address on, the first 64 of them
the Image header, and the ELF beside it as `Image.elf` for debuggers. The
header's first instruction jumps to the entry (the start runtime's `_start`
or the board's `entry`), `text_offset` is the image address's offset from the
1 GiB boundary below it (0x200000 for an image at 0x80200000, where both
load it when RAM starts at 0x80000000) and `image_size` covers `.bss` and
the relocation table. `qemu-system-riscv64 -machine virt -bios default
-kernel Image` boots it.

The Image is position-independent, as loaders put it at the first 2 MiB
boundary after the firmware whatever its link address: code reaches the
image PC-relatively (`auipc`), and the linker appends a table of every
64-bit address of the image the link wrote (pointers in data, the GOT, the
trace table) after the file bytes, as for arm64 below. The start runtime
applies it first, before it touches the stack or `.bss`, keeping `a0` and
`a1`. An absolute address of the image built with `lui` or a 32-bit word
is a link error. Its board reserves the stack in the image (`stack` with
no region) and takes the heap from the devicetree or a size (no
`heap.region`). Under runtime `"none"` nothing applies a table, so that
Image has none and the loader must put it at its link address.
A linker script cannot be combined with the format, and
`tests/linux-image.py` checks the header, the relocation table and OpenSBI
boots of Images linked at, 128 MiB above and 1 GiB below where OpenSBI puts
them.

## x86_64-none

`--target x86_64-none` is 64-bit ring 0 with no operating system. It has
no built-in board, and its only Dyn start runtime is UEFI's (see
[UEFI](#uefi)): give a board with `float = none` and either an EFI image
or `runtime = none` (the target never uses FP or SIMD registers,
so its runtime and the code it links save none and a kernel can leave SSE
off). Its runtime objects are the hooks, the panic and trace machinery and
`rep movsb`/`rep stosb` memory routines, with no `syscall` and no SSE
(`fmod` is not built for it). Generated code has no red zone and stack checks
on the `dyn_stack_limit` word, and `core/arch/x86_64` and
`core/embedded/stack` work on it.

`boards/limine-x86_64.dcf` is an example board for a kernel booted by
[Limine](https://limine-bootloader.org): Limine itself is not part of Dyn.
The kernel links at `0xffffffff80000000`, enters at `export fn entry
"kmain"()` on Limine's stack, and its request globals go to
`.limine_requests` at the image's start (`position = before`, where Limine
looks for them). `tests/limine` is such a kernel with no assembly and no
linker script; `tests/limine.py` boots it:

```dyn
export fn entry "kmain"() {
  arch.switch_stack(#cast(usize, &stack_top), kernel_main)
}

fn kernel_main() {
  stack.set_bottom(#cast(usize, &stack_bottom))
  console.println("limine revision {}", base_revision[2] == 0)
}
```

with `extern stack_top "__dyn_stack_top": u8` and the console and exit hooks
on `arch.outb` to COM1 and QEMU's `isa-debug-exit` port.

## aarch64-none

`--target aarch64-none` is AArch64 at EL1 with no operating system. Its
built-in board, `boards/qemu-virt-aarch64.dcf`, is QEMU `virt`: 128 MiB of
RAM at `0x40000000`, the image at `0x40200000` (2 MiB in, which leaves QEMU
room for the devicetree it puts at the start of RAM), the stack the last MiB
and the region heap between them:

```sh
dyn build app --target aarch64-none --output app.elf
qemu-system-aarch64 -machine virt -cpu cortex-a72 -nographic \
  -semihosting-config enable=on,target=native -kernel app.elf
```

The start runtime (runtime `"dyn"`):

- leaves EL2 for EL1 when the loader entered at EL2 (QEMU with
  `virtualization=on`, U-Boot, most firmware), with EL1 allowed the
  physical and virtual timers;
- points `VBAR_EL1` at its vector table, enables the FP unit (`CPACR_EL1`)
  and clears `.bss`;
- keeps the devicetree's address in `dyn_boot_dtb`: `x0` when the loader
  passes one (a Linux Image boot), else `0x40000000`, the start of
  `virt`'s RAM, when a devicetree is there (QEMU's ELF boot of an image
  that leaves room for it), else 0; and the
  boot core's `MPIDR_EL1` affinity in `dyn_boot_hart`;
- turns the MMU and caches on with an identity map of 1 GiB blocks: the
  first GiB (QEMU `virt`'s devices) and everything from 256 GiB (its high
  PCIe window) device-nGnRnE and never executable, the RAM between normal
  write-back memory. With the MMU off every data access is to device
  memory, where an unaligned access faults and exclusive accesses (the
  atomics) are not guaranteed, so Dyn code needs the map;
- calls `main`. Output goes to the PL011 UART at `0x09000000`. Exit is Arm
  semihosting (`SYS_EXIT` with the status, as on Thumb; QEMU needs
  `-semihosting-config enable=on,target=native`); without semihosting the
  `hlt` traps and the runtime powers off through PSCI `SYSTEM_OFF` (QEMU
  then exits with status 0).

A panic, a stack overflow and a fault report and exit with 101, 104 and 102
as on the other boards. The stack check is the shared `dyn_stack_limit`
word: `adrp`, `add`, a load, an `add` of the frame size, `cmp sp` and
`b.hs` in each prologue, through `x16` (the intra-procedure-call scratch
register). `core/embedded/stack`, `interrupt` (`DAIF.I` and `F`; a vector
table needs 2 KiB alignment), `timer` (the generic timer: `generic_now`,
`generic_frequency`, `generic_deadline`, `generic_disarm`) and
`uart.pl011(base)` work on it.

Runtime `none` has no `_start`: the image enters at the board's `entry`
with the MMU off, and the console, exit and panic are the hooks. QEMU gives
an ELF entry no stack, so the entry is an `#asm`-only `export fn` that sets
`sp`, or assembly. A program in runtime none turns the MMU on itself before
it relies on unaligned accesses or atomics. Both runtimes have the vector
table (`dyn_aarch64_vectors`, 2 KiB aligned) `core/arch/aarch64` installs.

`image { region = ram, format = linux }` makes an `aarch64-none` build a
Linux arm64 Image (Documentation/arch/arm64/booting.rst), which QEMU's
`-kernel` and U-Boot's `booti` load: `code0` is a `b` to the entry,
`text_offset` the image address's offset from the 1 GiB boundary below it
(0x200000 at `0x40200000`), `image_size` covers `.bss` and the reserves,
the flags say little-endian, 4 KiB pages and placement anywhere in RAM,
and the magic is `ARM\x64`. The loader passes the devicetree in `x0`, so
`heap { boot = true }` finds the RAM (`fdt.largest_free`, as on RISC-V).

The Image is position-independent, as the boot protocol lets a loader put
it at any 2 MiB-aligned base plus `text_offset`: code reaches the image
PC-relatively, and the linker appends a table of every 64-bit address of
the image the link wrote (pointers in data, literal pools, the GOT, the
trace table) after the file bytes. The start runtime's first act, before
it touches the stack or `.bss` (where the table lies in memory), is to add
the distance from the link address to each. An absolute address of the
image built another way (`movz`/`movk`, a 32-bit word) is a link error. So
that what the image uses moves with it, its board reserves the stack in
the image (`stack` with no region) and takes the heap from the devicetree
or a size (no `heap.region`). Under runtime `none` nothing would apply
a table, so that Image has none and is not relocatable: its flags ask for
placement near the start of RAM, and the loader must put it at its link
address.
`tests/aarch64-none.py` checks the board, the exits, EL2 entry, the Image
header, its relocation table and boot, the same Image loaded 128 MiB above
its link address, runtime none and `core/arch/aarch64`, under QEMU when
installed.

## UEFI

`image { region = image, format = efi }` on an `x86_64-none` board makes
the output a PE32+ EFI application (`--output BOOTX64.EFI`; the ELF is
written beside it). The firmware loads it anywhere and applies its base
relocations, one for each 64-bit address of the image the link writes (a
32-bit absolute address of the image is an error), and enters it through a
stub the linker adds: the firmware's Microsoft x64 convention to Dyn's, with
`rdi` and `rsi` kept for the firmware.

`boards/uefi-x86_64.dcf` (`--board uefi-x86_64`) runs an ordinary program
with `main` on Dyn's UEFI start runtime:

```sh
dyn build app --board uefi-x86_64 --output disk/EFI/BOOT/BOOTX64.EFI
qemu-system-x86_64 -machine q35 -m 256M -nographic \
  -drive if=pflash,format=raw,readonly=on,file=OVMF_CODE.4m.fd \
  -drive if=pflash,format=raw,file=OVMF_VARS.4m.fd -drive format=raw,file=fat:rw:disk
```

The runtime (`_start`, which the stub calls with the image handle and the
system table):

- keeps the image handle and the system table, which
  `core/arch/x86_64/uefi`'s `uefi.firmware()` returns;
- moves to the board's stack (1 MiB reserved in the image), so the stack
  limit word starts at its bottom and an overflow prints `stack overflow`;
- turns off the five-minute watchdog the firmware arms for a boot option;
- with `heap { boot = true }`, takes the region heap from boot services: the
  largest free range of the memory map, less 8 MiB (or half of a range under
  16 MiB) left to the firmware, allocated as `EfiLoaderData`;
- calls `main`. Standard output and error go to the firmware console
  (`ConOut`, as UCS-2, with a carriage return before each line feed).

The exit frees the heap and returns to the firmware with `Exit`:
`EFI_SUCCESS` when `main` returns, an error status with the exit status in
its low bits after a panic (101) or a stack overflow (104), which the boot
manager or the shell reports. The program runs before `ExitBootServices`;
it may call the firmware itself through `core/arch/x86_64/uefi`.

A program that is its own entry uses a copy of the board with
`runtime = none` and `entry = efi_main`; the entry is an `export fn`:

```dyn
use uefi "core/arch/x86_64/uefi"

extern fn set_heap "dyn_region_set_heap"(start: usize, end: usize)

export fn entry "efi_main"(image: usize, table: usize) usize {
  firmware := uefi.system(image, table)
  _ = uefi.print(&firmware, "hello from UEFI\r\n")
  free := uefi.largest_free(&firmware)
  set_heap(free.start, free.end)
  return uefi.Success
}
```

It runs on the firmware's stack, so the stack limit word starts at 0 (no
check), and the console and exit are its hooks. `core/arch/x86_64/uefi`
calls the firmware: `print` (UCS-2 on `ConOut`), `largest_free` (the
largest `EfiConventionalMemory` range of the memory map, for
`dyn_region_set_heap`), `reset` and `firmware`. Its `call2` to `call5` are
`#asm` functions that put the arguments in `rcx`, `rdx`, `r8`, `r9` and the
stack with 32 bytes of shadow space. The image cannot be laid out by a
linker script.

### AArch64

The same on an `aarch64-none` board makes a PE32+ EFI application for ARM64
(machine `0xaa64`, `--output BOOTAA64.EFI`), the format of EDK2's
ArmVirtQemu (AAVMF), servers' and boards' UEFI. AArch64 firmware calls with
AAPCS64, Dyn's own convention, so the linker's entry stub is one branch to
the entry; base relocations are the image's 64-bit addresses, and an
absolute address of the image built with `movz`/`movk` or a 32-bit word is
an error. `boards/uefi-aarch64.dcf` (`--board uefi-aarch64`) runs `main`
on the UEFI start runtime, which does what the x86-64 one does (image
handle and system table, its own 1 MiB stack, the watchdog off, the heap
from boot services, the console on `ConOut`, `Exit` with the status) and
leaves the firmware's MMU, caches, FPU and exception vectors as they are:
a fault is the firmware's to report. `heap { boot = true }` takes the boot
services' pages when there is no devicetree. `core/arch/aarch64/uefi` is
`core/arch/x86_64/uefi`'s interface (`firmware`, `system`, `print`,
`largest_free`, `reset`) with direct calls; an `efi_main` program uses a
copy of the board with `runtime = "none"` and `entry = "efi_main"`.

```sh
dyn build app --board uefi-aarch64 --output disk/EFI/BOOT/BOOTAA64.EFI
qemu-system-aarch64 -machine virt -cpu cortex-a72 -m 512M -nographic \
  -bios QEMU_EFI.fd -drive if=none,format=raw,file=fat:rw:disk,id=disk \
  -device virtio-blk-device,drive=disk
```

`tests/uefi.py` checks the headers, the stub and every relocation on both
architectures, and boots images linked far above RAM, which the firmware
must relocate, under QEMU with OVMF and with EDK2's AArch64 `QEMU_EFI.fd`:
the start runtime's console, heap, `firmware()`, exit status, panic and
stack overflow, and an `efi_main` program.

## Memory

Built-in regions are the only allocator, as on every target. By default, a `region`
takes its backing blocks from the board's fixed heap range (or the range passed
to `dyn_region_set_heap`), where exiting the newest region returns its memory to the
range and exiting an older one keeps its memory reserved until every newer region
exits too. Kernels that free long-lived `mem: region` objects out of order can call
`dyn_region_set_page_provider(alloc_fn, free_fn)` once at boot (`fn(usize) usize` returning
an address or `0` on OOM, and `fn(usize, usize)` releasing it) so every `region` allocates
and returns blocks directly through the kernel's page allocator. For predictable local use,
nest lexical regions (`region scratch(from: &parent, limit: N) { ... }`),
or back a region with a static/stack buffer (`region scratch(buf[..]) { ... }`).

## Device registers

Use `core/embedded/mmio` for hardware registers. Each call performs exactly
one access of the stated width, and the compiler never removes, merges,
duplicates or caches it, or moves it across another device access or a call:

```dyn
use "core/embedded/mmio"

const UartData: usize = 0x10000000
const UartStatus: usize = 0x10000005

fn uart_put(byte: u8) {
  for (mmio.load_u8(UartStatus) & 0x20) == 0 {
  }
  mmio.store_u8(UartData, byte)
}
```

Ordinary pointer loads and stores may be combined or removed when the
compiler proves the program cannot observe the difference, so never use them
for devices. The module is plain Dyn on `#volatile_load(T, address)` and
`#volatile_store(T, address, value)`, and release builds inline each call: the
loop above is a load, a test and a branch. On RISC-V each load is followed
by `fence i,ir` and each store preceded by `fence w,o`, as Linux `readl` and
`writel` do, so memory reads after a device read see what the device wrote and
a device write sees earlier memory writes (a DMA descriptor before its
doorbell). The builtins themselves add no fence; use them directly for
registers that need no ordering with memory.

Measured on the evaluation kernels (QEMU `-icount`, instructions per access
over an empty loop, release): `mmio.load_u32` 5 on riscv64 (30 before, as a
runtime call) and 2 on x86_64 (18); `mmio.store_u32` 2 (28) and 1 (16).

## CPU instructions

`core/arch/riscv64`, `core/arch/x86_64` and `core/arch/aarch64` give
privileged and special instructions as functions. Each one is a single `#asm` block (see the
language guide), so release builds inline it to the instruction itself and
a kernel with its own start file needs nothing from Dyn's runtime for them.
They are ordinary functions: their address can be taken.

```dyn
use arch "core/arch/riscv64"

fn enable_timer() {
  arch.set_sie(arch.InterruptSupervisorTimer)
  arch.set_sstatus(arch.StatusSie)
}
```

- **riscv64**: for each CSR a kernel needs (`sstatus`, `sie`, `sip`, `stvec`,
  `sepc`, `scause`, `stval`, `satp`, `sscratch`, `scounteren` and the
  machine ones `mstatus`, `mie`, `mip`, `mtvec`, `mepc`, `mcause`, `mtval`,
  `mscratch`, `medeleg`, `mideleg`, `misa`, `mcounteren`, `pmpcfg0`,
  `pmpaddr0`), `read_`, `write_`, `set_` (bits), `clear_` and `swap_`
  functions, and `read_` only for `time`, `cycle`, `instret` and `mhartid`.
  A CSR number is part of the instruction, which is why each has its own
  functions. Then `sfence_vma` (all, `_address`, `_asid`,
  `_address_asid`), `fence`, `fence_i`, `wfi`, `ebreak`, `ecall` and
  `switch_stack(top, next)`, plus constants for the status, interrupt,
  cause and `satp` fields. `ecall` and `switch_stack` are asm-only
  functions: their arguments are already in the registers the instruction
  reads, so they are calls.
- **x86_64**: `inb`/`inw`/`inl`, `outb`/`outw`/`outl`, `read_cr0`-`read_cr4`
  and `write_cr0`-`write_cr4`, `rdmsr`/`wrmsr`, `lgdt`/`lidt` (with
  `DescriptorPointer`), `ltr`, `cli`, `sti`, `hlt`, `sti_hlt`, `pause`,
  `flags`/`interrupts_enabled`, `invlpg`, `rdtsc`, `cpuid`, `swapgs`,
  `read_cs`, `int3` and `switch_stack(top, next)`.
- **aarch64**: `read_` and `write_` for the EL1 system registers a kernel
  needs (`sctlr_el1`, `tcr_el1`, `ttbr0_el1`, `ttbr1_el1`, `mair_el1`,
  `vbar_el1`, `esr_el1`, `far_el1`, `elr_el1`, `spsr_el1`, `sp_el0`,
  `cpacr_el1`, the thread ID registers, `contextidr_el1`, `par_el1`,
  `daif`, `cntkctl_el1` and the physical and virtual timer's `ctl`, `cval`
  and `tval`), `read_` only for `cntfrq_el0`, `cntpct_el0`, `cntvct_el0`,
  `mpidr_el1`, `midr_el1`, `currentel` and the ID registers. Then
  `mask_irq`/`unmask_irq`, `dsb_sy`, `dsb_ish`, `dsb_ishst`, `dmb_ish`,
  `isb`, `tlbi_vmalle1`, `tlbi_vmalle1is`, `tlbi_vaae1is(address)`,
  `ic_iallu`, `wfi`, `wfe`, `sev`, `brk`, `svc`/`hvc`/`smc` (asm-only:
  `x0`-`x7` in, `x0`:`x1` out) and `switch_stack(top, next)`, plus
  constants for `SCTLR`, `CPACR`, `SPSR` and the exception classes. The
  built-in assembler has the `tlbi`, `ic`, `dc` and `at` operations.

In release builds `arch.read_time()` is one `rdtime` into the register that
keeps the value; a CSR write is the instruction after its operand is in any
register. The modules exist only for their architecture on bare metal: using
one elsewhere is a compile error. `tests/core-arch.py` disassembles a
program that calls every function and checks that each instruction is
there, and that a wrapper inlines to its instruction.

## System calls, firmware calls and semihosting

In `#asm`, an instruction that enters a kernel, firmware or a debugger
writes registers its text does not name. The compiler keeps nothing it
needs in them across the block, so a block that loads only the call number
(`mov x8, #172` then `svc #0`) is enough:

| Instruction | Writes | Why |
| --- | --- | --- |
| x86-64 `syscall` | rax, rcx, r11; rdx too on macOS, the iOS simulator and `x86_64-none`; rdx and r8-r10 too on Windows | Linux returns only rax; the CPU puts the return address in rcx and the flags in r11. macOS returns a second word in rdx. Windows documents no system call interface, so its volatile registers count as changed. On `x86_64-none` the kernel is yours, so the block assumes the macOS set. |
| AArch64 `svc` | x0; x1 too on macOS, iOS and `aarch64-none`; x1-x17 too on Windows | As above: Linux and Android return x0, Apple kernels x0:x1. |
| AArch64 `hvc`, `smc` | x0-x17 | Firmware calls ([SMCCC](https://developer.arm.com/documentation/den0028/latest)): see below. |
| RISC-V `ecall` | a0; a0 and a1 on `riscv64-none` and `riscv32-none` | Linux returns a0; SBI returns an error in a0 and a value in a1. |
| Thumb `svc` | r0 | A handler's result. |
| Thumb `bkpt`, AArch64 `hlt` and `brk`, RISC-V `ebreak` | r0, x0 or a0, and memory | Semihosting (`bkpt 0xab`, `hlt #0xf000`, `slli zero, zero, 31; ebreak; srai zero, zero, 7`) returns its result there and may write the buffer its parameter block names. Any immediate counts, since a debugger may handle any breakpoint. |

These instructions also order memory like a barrier. Naming a written
register in the block (`mov x0, {}`) is still the way to pass an argument
in it.

**Firmware calls.** `hvc` and `smc` follow the SMC Calling Convention, and
its versions differ in what survives a call: SMCCC 1.0 leaves x4-x17
unpredictable, 1.1 preserves them, and 1.2 lets a call return results in
x4-x17 (FF-A returns eight words). A block cannot tell which version the
firmware implements, and treating the call as 1.1's x0-x3 would let a value
kept in x4-x17 come back changed under 1.0 firmware or a 1.2 call. So the
compiler takes the sound choice for every version: `hvc` and `smc` write
x0-x17, and there is no option to narrow it. The cost is small and only in
the block's function: values live across the call stay in x19-x28 or on
the stack, and firmware calls are rare (PSCI power management, TRNG). x18,
x19-x30, the stack pointers and the FP and SIMD registers are preserved in
every version, and the compiler relies on that. `core/arch/aarch64`'s
`hvc` and `smc` are asm-only functions, so a call to them already treats
every caller-saved register as changed.

## Traps, harts and SBI

`core/arch` has trap entry code a kernel can point the CPU at instead of
writing its own, as asm-only functions (`trap_supervisor.dyn` and
`trap_machine.dyn` for riscv64, `isr.dyn` for x86_64; they are linked only
when used, and a kernel with its own entry just doesn't use them):

- **riscv64**: `arch.write_stvec(arch.trap_entry())` (or `mtvec` in a
  machine-mode runtime). The entry saves `x1`-`x31` in an `arch.TrapFrame`
  (`regs[32]`, then `epc`, `status`, `cause`, `tval`; 288 bytes, pinned with
  `#assert`) on the kernel stack and calls `export fn f "dyn_hook_trap"(frame:
  *arch.TrapFrame)`. When the hook returns, the frame, which it may have
  rewritten for a context switch, is restored and the entry returns with
  `sret` (`mret`). `sscratch` holds the kernel stack top while U-mode runs
  and 0 while the kernel runs. `arch.trap_return(frame)` enters a user task
  the first time, from a frame at the top of its kernel stack.
- **Second harts**: `sbi.hart_start(hart, arch.hart_entry(), stack_top)`
  starts a hart on `stack_top` in `export fn f "dyn_hook_hart_start"(hart:
  usize)`. One stack limit word serves every hart: carve the hart's stack
  from the board's stack region, above the limit, or move the limit first.
- **aarch64**: `arch.install_traps()` points `VBAR_EL1` at the runtime's
  vector table and its 16 entries at `trap.dyn`'s entry. An entry takes an
  `arch.TrapFrame` (`regs[31]`, then `kind` (the entry: 0-3 the current EL
  on `SP_EL0`, 4-7 on `SP_EL1`, 8-11 a lower EL in AArch64), `elr`, `spsr`,
  `esr`, `far`, `sp_el0`; 304 bytes, pinned with `#assert`) off `SP_EL1`,
  saves every register and calls `dyn_hook_trap(frame)`, then restores the
  frame and returns with `eret`. `arch.trap_kind`, `trap_from_lower` and
  `trap_class` (`ClassSvc`, `ClassBreakpoint`, the aborts) read it.
  `arch.trap_return(frame)` enters an EL0 task the first time (`spsr`
  `SpsrEl0`); a trap from EL0 lands on the `SP_EL1` the `eret` left, the
  frame's end. The vector table itself is in the start object because
  `VBAR_EL1` needs 2 KiB alignment, which a Dyn function cannot ask for.
  `psci.cpu_on(conduit, mpidr, arch.cpu_entry(), stack_top)`
  (`core/arch/aarch64/psci`) starts a second core in `dyn_hook_hart_start`
  with the boot map on; `psci` also has `version`, `cpu_off`,
  `affinity_info`, `system_off` and `system_reset`, over `hvc` or `smc`
  (the devicetree's `/psci` method, `psci.conduit(method)`).
  `core/arch/aarch64/gic` is a GICv2's basics: `init`, `cpu_init`,
  `enable`, `disable`, `set_priority`, `set_targets`, `acknowledge` and
  `end`, with `qemu_virt()` and `TimerPhysical` (PPI 14).
- **x86_64**: `arch.isr_table[vector]` is the address of a 16-byte stub for
  each of the 256 vectors, for the IDT. A stub pushes a zero error code where the CPU
  pushes none, saves every integer register in an `arch.InterruptFrame`
  (176 bytes, the layout `projects/kernel-eval` used) and calls `export fn f
  "dyn_hook_interrupt"(frame: *arch.InterruptFrame)` on a 16-byte aligned
  stack, then restores the frame and returns with `iretq`.

No FP or SIMD state is saved: build such kernels with `--no-float`. Without
the hook a trap or interrupt is fatal (status 102). `tests/limine` installs
an IDT from `isr_table`.

`core/arch/riscv64/sbi` calls the SBI firmware with `arch.ecall`:
`spec_version`, `probe_extension`, `set_timer`, the legacy
`console_putchar`/`console_getchar`, the debug console's
`debug_console_write` and `debug_console_write_byte`, `hart_start`,
`hart_stop`, `hart_status` (a `HartState`) and `system_reset`. A failure is
the firmware's error code as an `SbiErr` (`InvalidParam`, `Denied`,
`AlreadyStarted` and the rest of SBI 2.0's codes):

```dyn
sbi.hart_start(1, arch.hart_entry(), top) catch err {
  console.println("hart 1 did not start: {}", err)
}
```

`core/embedded/timer` has `supervisor_now`, `supervisor_deadline` and
`supervisor_disarm` for an S-mode kernel, which cannot reach the CLINT's
`mtimecmp`: the `time` CSR and the SBI timer. `core/embedded/interrupt`
follows the runtime's privilege (`sstatus.SIE` in a supervisor runtime).
`tests/core-arch/sbi` starts hart 1, takes a timer interrupt through the
trap entry and reads an SBI error, under OpenSBI.

## Devicetree

`core/embedded/fdt` reads a flattened devicetree, the blob firmware hands a
kernel (QEMU and OpenSBI pass it in `a1`; the RISC-V start runtimes keep it
as `dyn_boot_dtb`, and so does the aarch64-none runtime, from `x0` or the
start of RAM). It allocates and copies nothing: the `Tree`, its `Node`s
and every property value borrow the blob.

```dyn
use fdt "core/embedded/fdt"

extern boot_dtb "dyn_boot_dtb": usize

fn console_base() usize!fdt.FdtErr {
  tree := try fdt.open(boot_dtb)
  uart := try fdt.find_compatible(&tree, "ns16550a")
  return #cast(usize, (try fdt.reg(&tree, uart, 0)).address)
}
```

- `read(blob)` and `open(address)` check the header (version 17, offsets
  inside the blob); `root`, `find(tree, "/soc/serial@10000000")` (a
  component without `@` matches the first node of that name with any unit
  address, so `"/memory"` finds `memory@80000000`), `find_compatible` and
  `walk`/`next` (every node in document order; `fdt.next(&walk)` returns `bool` and stores the current node in `walk.item`).
- `property`, `property_u32`, `property_string` and `is_compatible` read a
  node's properties; `reg(tree, node, index)` reads its addresses with the
  parent's `#address-cells` and `#size-cells` (2 and 1 by default).
- `memory(tree, index)` is the RAM: each `reg` entry of every node whose
  `device_type` is `"memory"`. `reservation(tree, index)` is the
  `/memreserve/` block and `reserved(tree, index)` the children of
  `/reserved-memory` (OpenSBI reserves its own image there).

A missing node, property or entry fails with `NotFound`; a blob with a bad
header with `BadHeader`, one with offsets or tokens out of place with
`Malformed`. `tests/fdt.py` checks a generated tree and the blob QEMU
passes in machine and supervisor mode.

## Writing a kernel

A kernel builds with a board file: the built-in linker places the image,
the stack and the region memory, `runtime = none` lets the kernel supply
its own entry and console, and `sections` places boot-protocol data. A
kernel with unusual layout needs passes `--linker-script` (Dyn's linker
reads the script), or builds its object with `--emit-object --no-link`
(the board's sections are in it) for another linker. What the compiler guarantees:

- **Entry points by name.** `export fn trap "kernel_trap"(frame: *TrapFrame)`
  gives a trap vector, an interrupt stub or a second hart's start code a
  fixed symbol to call (see the FFI guide). Pin the frame layout the
  assembly shares with `#assert(reflect.field_offset<TrapFrame>("sepc") == 256)`.
- **Data the loader reads.** A mutable global with a constant initializer
  is in `.data` with its value before any code runs, so boot-protocol
  requests (Limine) and tables can be plain Dyn globals. A board's
  `sections` put named globals in their own output section (see
  [Board files](#board-files)); Dyn has no per-global section attribute.
- **No red zone on x86_64.** Generated code never stores below `rsp`: every
  frame slot is above `rsp` after the prologue's adjustment, in debug and
  release. An interrupt or exception taken on the same stack in ring 0
  cannot overwrite live data, so kernels need no `-mno-red-zone`
  equivalent. Generated x86_64 code uses only PC-relative and GOT
  relocations, so it links at `0xffffffff80000000` without a code model
  option, and has no stack probes.
- **Instructions.** `#asm` (see the language guide) runs any instruction of
  the target with operands the compiler places, and a function whose body is
  only `#asm` has no prologue, for trap entry and boot stubs.
- **Device registers and the FPU.** `core/embedded/mmio` and
  `#volatile_load`/`#volatile_store` (above) for devices, `--no-float`
  (below) to keep the FPU off, and `core/embedded/stack` to move the
  stack limit when switching stacks.
- **Several harts and page frames.** `core/sync/atomic` has atomics with an
  explicit ordering (`atomic.Acquire`, `atomic.SeqCst`, ...) and a `SpinLock`; `core/embedded/pages` hands out
  fixed-size pages from one region. Every atomic operation is `#asm` in the
  module's file for the architecture (RISC-V `amo*`, `lr`/`sc` and the fences
  of the standard mapping; Thumb `ldrex`/`strex` and `dmb`), so a kernel with
  its own start file needs no runtime routine for them. A `case` on the
  ordering picks the instructions; it folds when the ordering is a constant
  at the call, as it is after release builds inline the module's functions.
  64-bit cells on RISC-V32 and Thumb, which have no 64-bit atomic
  instructions, use the module's own functions. Each one turns interrupts
  off for its two-word access and then
  restores the previous state (Thumb `PRIMASK`, RISC-V32 `mstatus.MIE`), so
  an interrupt handler that uses the same cell never sees or causes a torn
  or lost update. They are atomic on one core only: cores that share a
  64-bit cell need a lock.

`projects/kernel-eval-v4` beside the compiler checkout has a riscv64
supervisor kernel on OpenSBI and an x86_64 kernel booted by Limine built
this way, with no tool but Dyn: each is `dyn build kernel --board
board.dcf`, with no linker script; the x86_64 kernel has no assembly at all,
and the riscv64 one only a five-line `.incbin` of its user program, which
`--link` assembles (see [Assembly files](#assembly-files)). Neither board
names a RAM size: the riscv64 kernel reads its RAM and UART from the
devicetree (see [Devicetree](#devicetree)) and the x86_64 one has
`heap.boot`. Its `riscv64/kernel.ld` lays the same kernel out from a linker
script instead (`LAYOUT=script`), and `FORMAT=linux` builds it as a Linux
Image. `projects/kernel-eval-aarch64` is the same kernel for
`aarch64-none` at EL1, with every milestone (traps, the generic timer
through the GICv2, its own translation tables, the page allocator, two EL0
tasks, a second core through PSCI), as an ELF and as a Linux arm64 Image.
`projects/kernel-eval-v3` assembled that file with
clang, and `projects/kernel-eval-v2` had a start file, trap entry and CPU
helpers in assembly and its own linker scripts.

## Assembly files

`--link start.S` (or `.s`) assembles the file with Dyn's built-in assembler,
the one `#asm` uses, and links the object; no external assembler is
involved on any target. The syntax is the GNU assembler's, with x86_64 in
Intel syntax (`.intel_syntax noprefix` is accepted, AT&T is an error):

```asm
.equ FRAME, 16
.section .text.boot, "ax"
.globl _start
_start:
  la sp, __dyn_stack_top
  addi sp, sp, -FRAME
  call kernel_main
1: wfi
  j 1b

.section .rodata
.globl user_image, user_image_size
user_image: .incbin "../out/user.elf"
user_end:
.p2align 2
user_image_size: .word user_end - user_image
```

- **Statements.** Named labels, GNU local labels (`1:`, `1b`, `1f`),
  `//` and `/* */` comments and the architecture's comment character (`#`
  on x86_64 and RISC-V, `@` on Thumb), `;` between statements.
- **Sections.** `.text`, `.data`, `.bss`, `.rodata`, `.section name[,
  "awx"[, @progbits|@nobits]]`, `.pushsection`/`.popsection`, `.previous`.
  A section with another name and no flags is allocated read-only data.
- **Symbols.** `.globl`/`.global`, `.weak`, `.local`, `.hidden`, `.type`
  (`@function`, `@object`), `.size` (a constant or `. - name`), and
  `.thumb_func` on Thumb. A name the file uses but does not define is an
  undefined symbol for the link: a Dyn `export fn`, a Dyn function by its
  dotted name in quotes (`call "drivers.uart.init"`), or another object's.
- **Data.** `.byte`, `.2byte`/`.short`/`.half`, `.4byte`/`.long`/`.int`,
  `.8byte`/`.quad`/`.dword`, `.word` (2 bytes on x86_64, 4 elsewhere, as
  GNU), `.ascii`, `.asciz`/`.string`, `.zero`, `.space`/`.skip` with a fill,
  `.fill`, and `.incbin "file"[, skip[, count]]`. A value is a constant, a
  symbol plus or minus a constant (an address, relocated), or the
  difference of two labels of one section.
- **Alignment.** `.p2align`, `.balign` and `.align` (bytes on x86_64, a
  power of two elsewhere, as GNU). Code is padded with no-ops.
- **Constants.** `.equ`/`.set name, value` and `name = value`. In
  instructions a constant's name becomes its value and constant arithmetic
  folds, so `sd ra, 8*1(sp)` and `[rbp - FRAME]` work.
- **Branches.** A branch to a label of the same section is resolved by the
  assembler (x86_64 takes the 2-byte form when it reaches); a call, an
  address or a jump elsewhere is a relocation.

There is no C preprocessor and there are no macros: a `#include`/`#define`
line, `.macro`, `.rept`, `.if` and `.include` are errors that say so, and
an unknown directive is an error. `.cfi_*`, `.file`, `.ident`, `.option`,
`.attribute` and the Arm `.syntax unified`/`.arch`/`.fpu` notes are accepted
and change nothing (no unwind information is written). `.incbin` names are
relative to the `.S` file's own directory, not the current directory as in
GNU `as`. Errors give the file and line. RISC-V relocation operators
(`%hi`, `%lo`, `%pcrel_hi`) are not supported: use `la`, `li` and `call`.
`tests/asm-files.py` assembles a file for each architecture and compares
the code and data with Clang's.

## Code without floating point

`dyn build app --no-float` is for code that runs with the FPU off: a kernel
that never saves FP state, or that switches it lazily. Any `f32` or `f64`
value in the code the program reaches, its own or a library's, is an error
that names the use. Reachability is the executable's: only what `main`,
`export fn` and initializers reach counts, even for `--emit-object`, and a
`case` arm on `any` for a float type that is never boxed is dropped, so
`console.println("{}", count)` is fine, and so is printing an enum: reflection
can only produce a type that some TypeInfo names (a boxed type, a
`#typeof(T)` type, or a field, element or payload type inside one), so a
struct with an `f64` field brings the float formatting back, and an enum
does not. Generated code then uses no FP or SIMD
register on any target: zero fills and copies use integer stores or
`rep stosb`, nothing is vectorized, and `#file(target(float: none))` files replace
the SSE search and SHA routines on x86_64. On `thumbv7em-none` the integer
register model keeps its high words in a frame bank instead of VFP
registers, as `thumbv7em-none-soft` does. The runtime objects the stock
builds link still use FP in a few routines (`fmod` and the failed-check
report on x86_64 Linux, VFP enable and conversions on Thumb); a kernel
supplies its own. Wasm has no FP register state, so `--no-float` is an
error there. `tests/no-float.py` scans every instruction on x86_64, aarch64
and riscv64, and `tests/no-float-print.py` scans the objects and symbols of
a program that prints enums, integers and text on twelve native targets.

## Library support

Every module under `core/` works: bytes,
UTF-8, hashing, crypto primitives, containers, `core/io`,
`core/embedded/mmio`, `core/fmt`, strings, parsers, codecs and images. The test suite
checks each of them for riscv64-none, riscv32-none and thumbv7em-none. The
std layer needs an operating system (`std/fs`, `std/net`, `std/process`,
`std/thread`, `std/time`) and does not compile for these targets, and neither
do the system calls of `std/os/linux/sys`.

## Limits

- The Dyn start runtimes drive QEMU `virt`'s NS16550 UART and test device,
  its PL011 and semihosting (aarch64), or `mps2-an500`'s CMSDK UART and
  semihosting. A board changes their memory
  layout; other devices need their own console and exit.
- The runtime reserves about 300 KiB of `.bss` for panic unwinding and trace
  records sized for 64 threads.
- RV32 and Thumb hard- and soft-float release builds use SSA for a conservative
  subset with stack slots for values. Local aggregates, descriptor arguments,
  and string/slice returns are supported. The frontend still rejects any
  returns. Struct and raw-array parameters, arguments and returns use target
  ABI plans, including hidden result pointers and caller-owned copies.
  Unsupported functions use the tree emitter. Checked integer arithmetic and division
  use SSA when the surrounding function is supported. Ordinary integer and
  pointer direct/indirect calls also use SSA. Scalar hard-float arithmetic,
  comparisons, conversions, remainder, memory and calls use raw-bit slots;
  direct Dyn packed variadic and foreign C variadic call sites are supported.
  Protected calls, panic and deferred cleanup also use SSA when supported.
  Internal lowering and resource limits can still require tree fallback.
- `thumbv7em-none` needs a double-precision FPU (Cortex-M7 with FPv5-D16).
  Cores with only single precision, such as the Cortex-M4F, are not
  supported.
- Floating aggregate interoperability is tested against Clang: RV32 uses
  floating/integer argument fields, and Thumb supports homogeneous floating
  aggregates in VFP registers. Large Thumb structures pass by value, with
  core/stack splitting. RV32 wide arguments can split across `a7` and the
  stack. These paths have Clang interoperability tests under QEMU in both
  debug and release builds; physical hardware validation remains pending.

## Debugging

Both 32-bit targets emit DWARF with `--debug-info` (enabled by default in
debug builds). The information includes source lines, frame unwinding,
parameters, locals and 32-bit pointer/slice layouts. Start QEMU with `-S`
and `-gdb tcp::1234`, then connect an architecture-capable GDB with
`target remote :1234`. `tests/bare-debugger.py` checks live nested frames,
locals and return stepping on RV32 and Cortex-M7 when QEMU and GDB are available.

The first physical board profile is NUCLEO-H753ZI. ST lists this
board as active and recommends it as the replacement for the obsolete
NUCLEO-H743ZI. The profile builds flash firmware; hardware qualification is pending.
See [ST's board page](https://www.st.com/en/evaluation-tools/nucleo-h753zi.html).

## NUCLEO-H753ZI flash profile

Build and flash the board example:

```sh
dyn build tests/nucleo --target thumbv7em-none-nucleo-h753zi --output nucleo.elf
openocd -f interface/stlink.cfg -f target/stm32h7x.cfg \
  -c "program nucleo.elf verify reset exit"
```

Connect the STLINK USB port and open its virtual serial port at 115200 baud,
8 data bits, no parity, one stop bit. The example prints
`hello from NUCLEO-H753ZI`. Use a system reset when starting firmware; the
profile assumes the reset HSI clock at 64 MHz and leaves caches disabled.
USART3 TX uses PD8/AF7 with the board's default virtual-COM solder bridges.

Code, constants and the initial writable-data image occupy the 2 MiB flash
region starting at `0x08000000`. Writable data and BSS start at `0x24000000`
in 512 KiB AXI SRAM. Startup copies initialized data from flash and clears
BSS. Regions use the remaining AXI SRAM. The stack uses the separate 128 KiB
DTCM region ending at `0x20020000`. The linker rejects images exceeding
flash or AXI SRAM. The runtime's unwind buffers consume much of AXI SRAM;
size regions accordingly (the example uses 64 KiB).

Returning from `main` records zero in `dyn_exit_status` and sleeps. Panic
and fault paths record their nonzero status there. No semihosting debugger
is required. To debug, run OpenOCD without its `program ... exit` command,
then use an Arm-capable GDB:

```text
file nucleo.elf
target extended-remote :3333
monitor reset halt
load
monitor reset halt
break main
continue
```

`tests/nucleo-profile.py` checks vectors, flash/RAM placement, startup symbols
and RAM overflow rejection. With the optional Unicorn package it also runs
startup and the example against CPU/memory emulation, including dirty RAM
and UART-register writes. This does not simulate STM32 peripheral timing or
prove physical-board execution. Hardware qualification is still pending.

Profile references: [UM2407 board manual](https://www.st.com/resource/en/user_manual/um2407-stm32h7-nucleo144-board-stmicroelectronics.pdf),
[RM0433 reference manual](https://www.st.com/resource/en/reference_manual/rm0433-stm32h742-stm32h743-753-and-stm32h750-value-line-advanced-armbased-32bit-mcus-stmicroelectronics.pdf),
and [ST device definitions](https://github.com/STMicroelectronics/cmsis-device-h7/blob/master/Include/stm32h753xx.h).
