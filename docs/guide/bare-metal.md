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

| Need | RISC-V (`virt`) | Cortex-M7 (`mps2-an500`) |
| --- | --- | --- |
| Start | Code starts at `0x80000000`. The runtime sets the stack, enables the FPU, clears `.bss` and calls `main`. | The vector table is at address 0 in SSRAM1 (4 MiB, which holds the whole image). The runtime enables the FPU and the UART, clears `.bss` and calls `main`. |
| Output | `io.stdout()` and `io.stderr()` write to the NS16550 UART at `0x10000000`. | The CMSDK UART0 at `0x40004000`. |
| Memory | Arenas use the RAM between the end of the image and the stack. | Arenas use 3 MiB of SSRAM2/3 from `0x20000000`. |
| Stack | The last 1 MiB of the default 128 MiB of RAM. | The last 1 MiB of SSRAM2/3, below `0x20400000`. |
| Exit | Returning from `main` exits with status 0 through the SiFive test device at `0x100000`. | Arm semihosting (`SYS_EXIT_EXTENDED`); QEMU needs `-semihosting-config enable=on,target=native`. |

On both boards `io.stdin()` reports end of input, and arenas take memory in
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
Thumb `movw`/`movt`, a load, an `add` and `cmp`/`bhs`. The program defines
the word weakly in `.data` with the board's default above, so a kernel or
runtime start file may define it instead, and a stack can sit anywhere.
`core/embedded/stack` reads and moves it: `stack.set_bottom(address)`
before switching to another stack (a task's kernel stack, a second hart's
stack). There is one word per image, so harts that run at the same time
need stacks above the smallest bottom; only the lower bound is checked.
The module exists only on riscv64-none, riscv32-none and the thumbv7em-none
targets: using it on any other target is a compile error, never a silent
no-op. Hosted targets have no check and rely on guard pages; `x86_64-none`,
when it is added, will read the same word.

The image needs no loader: its program headers place every segment inside RAM,
and the ELF headers are not loaded.

## Memory

Arenas are the only allocator, as on every target. `mem.arena_alloc` takes
its capacity from one fixed region. Releasing the newest arena returns its
memory to the region; releasing an older one keeps its memory reserved until
every newer arena is released too. For predictable use, create long-lived
arenas first and carve short-lived work out of them with
`mem.arena_from_source(mem.within(parent, limit))`, or give
`mem.arena_from_buffer` a module-level array.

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

## Writing a kernel

A kernel builds its object with `--emit-object --no-link` and links it with
its own start file and linker script. What the compiler guarantees for that:

- **Entry points by name.** `export fn trap "kernel_trap"(frame: *TrapFrame)`
  gives a trap vector, an interrupt stub or a second hart's start code a
  fixed symbol to call (see the FFI guide). Pin the frame layout the
  assembly shares with `#assert(#offsetof(TrapFrame, sepc) == 256)`.
- **Data the loader reads.** A mutable global with a constant initializer
  is in `.data` with its value before any code runs, so boot-protocol
  requests (Limine) and tables can be plain Dyn globals. Place them with the
  linker script by input section; Dyn has no per-global section attribute.
- **No red zone on x86_64.** Generated code never stores below `rsp`: every
  frame slot is above `rsp` after the prologue's adjustment, in debug and
  release. An interrupt or exception taken on the same stack in ring 0
  cannot overwrite live data, so kernels need no `-mno-red-zone`
  equivalent. Generated x86_64 code uses only PC-relative and GOT
  relocations, so it links at `0xffffffff80000000` without a code model
  option, and has no stack probes.
- **Device registers and the FPU.** `core/embedded/mmio` and
  `#volatile_load`/`#volatile_store` (above) for devices, `--no-float`
  (below) to keep the FPU off, and `core/embedded/stack` to move the
  stack limit when switching stacks.
- **Several harts and page frames.** `core/sync/atomic` has atomics with an
  explicit ordering (`atomic.Acquire`, `atomic.SeqCst`, ...) and a `SpinLock`; `core/embedded/pages` hands out
  fixed-size pages from one region. Every atomic operation is emitted in
  place (RISC-V `amo*`, `lr`/`sc` and the fences of the standard mapping;
  Thumb `ldrex`/`strex` and `dmb`), so a kernel with its own start file needs
  no runtime routine for them. The ordering picks the instructions when it is
  a constant at the call, as it is after release builds inline the module's
  functions; otherwise the operation is SeqCst. 64-bit cells on RISC-V32 and
  Thumb, which have no 64-bit atomic instructions, call the start runtime's
  routines. Each one turns interrupts off for its two-word access and then
  restores the previous state (Thumb `PRIMASK`; RISC-V32 `mstatus.MIE`, or
  `sstatus.SIE` in a supervisor runtime), so an interrupt handler that uses
  the same cell never sees or causes a torn or lost update. They are atomic
  on one core only: cores that share a 64-bit cell need a lock.

`projects/kernel-eval-v2` beside the compiler checkout has a riscv64
supervisor kernel on OpenSBI and an x86_64 kernel booted by Limine built
this way.

## Code without floating point

`dyn build app --no-float` is for code that runs with the FPU off: a kernel
that never saves FP state, or that switches it lazily. Any `f32` or `f64`
value in the code the program reaches, its own or a library's, is an error
that names the use. Reachability is the executable's: only what `main`,
`export fn` and initializers reach counts, even for `--emit-object`, and a
`case` arm on `any` for a float type that is never boxed is dropped, so
`io.println("{}", count)` is fine. Generated code then uses no FP or SIMD
register on any target: zero fills and copies use integer stores or
`rep stosb`, nothing is vectorized, and `#target(float: none)` files replace
the SSE search and SHA routines on x86_64. The runtime objects the stock
x86_64 Linux build links still use SSE in a few routines (`fmod`, the
failed-check report); a kernel supplies its own. `tests/no-float.py` scans
every instruction on x86_64, aarch64 and riscv64.

## Library support

Every module under `core/` and `heap/` works: bytes,
UTF-8, hashing, crypto primitives, containers, `heap/mem`, `heap/io`,
`core/embedded/mmio`, `heap/fmt`, strings, parsers, codecs and images. The test suite
checks each of them for riscv64-none, riscv32-none and thumbv7em-none. The
std layer needs an operating system (`std/fs`, `std/net`, `std/process`,
`std/thread`, `std/time`) and does not compile for these targets. `#syscall`
is rejected.

## Limits

- Each board layout is fixed: QEMU `virt` with 128 MiB of RAM and one hart,
  or QEMU `mps2-an500`. Other boards need a different start runtime.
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
BSS. Arenas use the remaining AXI SRAM. The stack uses the separate 128 KiB
DTCM region ending at `0x20020000`. The linker rejects images exceeding
flash or AXI SRAM. The runtime's unwind buffers consume much of AXI SRAM;
size arenas accordingly (the example uses 64 KiB).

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
