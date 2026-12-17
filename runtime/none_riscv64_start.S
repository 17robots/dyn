// Bare-metal RV64 runtime. The board (docs/guide/bare-metal.md, "Board
// files") places the image; the linker defines __dyn_stack_top and
// __dyn_heap_start/end from it.
//
// Assembled four ways:
//   default            runtime "dyn", machine mode: QEMU virt entered with
//                      -bios none on one hart. Output goes to the NS16550
//                      UART at 0x10000000; exit writes the SiFive test
//                      device at 0x100000, which ends QEMU with the status.
//   DYN_SUPERVISOR     runtime "dyn", supervisor mode under SBI firmware
//                      (OpenSBI, QEMU's -bios default): sstatus/stvec, the
//                      same UART and test device (OpenSBI leaves both
//                      reachable from S-mode).
//   DYN_RUNTIME_NONE   runtime "none": no _start; the program's entry starts
//                      the image, and the console, exit and panic go
//                      through the dyn_hook_* symbols, weak here.
//   both               runtime "none" for a supervisor-mode kernel.
// Both start runtimes keep the a0 (hart id) and a1 (devicetree address) the
// firmware or QEMU passes in dyn_boot_hart and dyn_boot_dtb.
#ifdef DYN_SUPERVISOR
#define STATUS sstatus
#define TVEC stvec
#define IE 2
#else
#define STATUS mstatus
#define TVEC mtvec
#define IE 8
#endif
.text
#ifndef DYN_RUNTIME_NONE
.global _start
_start:
    // A Linux Image runs wherever the loader put it (a 2 MiB-aligned
    // address): add the distance from its link address to each 64-bit
    // address of the image the linker listed. The table follows the file
    // bytes, where .bss goes, so this comes first, using only t0-t5 (a0
    // and a1 hold the hart and the devicetree) and the words it fixes.
    // __dyn_image_relocations is the table's offset from the image's
    // start, 0 in an ELF (which runs where it was linked). The fixes are
    // data stores only, so no fence.i.
    la t0, __executable_start
    la t1, .Limage_relocations
    ld t1, 0(t1)
    beq t1, zero, .Lrelocated
    add t1, t0, t1
    ld t2, 0(t1)
    sub t2, t0, t2
    beq t2, zero, .Lrelocated
    ld t3, 8(t1)
    addi t1, t1, 16
.Lrelocate:
    beq t3, zero, .Lrelocated
    lwu t4, 0(t1)
    add t4, t0, t4
    ld t5, 0(t4)
    add t5, t5, t2
    sd t5, 0(t4)
    addi t1, t1, 4
    addi t3, t3, -1
    beq zero, zero, .Lrelocate
.Lrelocated:
    la sp, __dyn_stack_top
    la t0, dyn_boot_hart
    sd a0, 0(t0)
    la t0, dyn_boot_dtb
    sd a1, 0(t0)
    la t0, dyn_trap
#ifdef DYN_SUPERVISOR
    csrw stvec, t0
    li t0, 0x2000
    csrs sstatus, t0
#else
    csrw mtvec, t0
    li t0, 0x2000
    csrs mstatus, t0
#endif
    la t0, __bss_start
    la t1, _end
    beq t0, zero, .Lmain
.Lzero:
    bgeu t0, t1, .Lmain
    sb zero, 0(t0)
    addi t0, t0, 1
    beq zero, zero, .Lzero
.Lmain:
    call main
    li a0, 0
    call dyn_exit
// dyn_exit(status): 0 passes; any other status fails with that exit code.
.global dyn_exit
dyn_exit:
    li t0, 0x100000
    li t1, 0x5555
    beq a0, zero, .Lfinish
    slli t1, a0, 16
    li t2, 0x3333
    or t1, t1, t2
.Lfinish:
    sw t1, 0(t0)
.Lhalt:
    wfi
    beq zero, zero, .Lhalt
// dyn_console_write(data, size) writes bytes to the UART, waiting while it is busy.
.global dyn_console_write
dyn_console_write:
    li t0, 0x10000000
    add a1, a0, a1
.Lnext:
    bgeu a0, a1, .Ldone
.Lbusy:
    lbu t1, 5(t0)
    andi t1, t1, 32
    beq t1, zero, .Lbusy
    lbu t1, 0(a0)
    sb t1, 0(t0)
    addi a0, a0, 1
    beq zero, zero, .Lnext
.Ldone:
    ret
#else
// Runtime "none": the program's hooks. Each default here is weak, so an
// `export fn` (or assembly) of the same name replaces it.
// dyn_console_write(data, size): io.stdout, io.stderr, panic messages and
// traces. The default discards the bytes.
.global dyn_console_write
dyn_console_write:
    tail dyn_hook_console_write
.weak dyn_hook_console_write
dyn_hook_console_write:
    ret
// dyn_exit(status): returning from a panic (101) or a stack overflow (104).
// The default turns interrupts off and waits for interrupts forever.
.global dyn_exit
dyn_exit:
    call dyn_hook_exit
.Lhalt:
    csrci STATUS, IE
    wfi
    beq zero, zero, .Lhalt
.weak dyn_hook_exit
dyn_hook_exit:
    beq zero, zero, .Lhalt
// dyn_hook_panic(message, size): after the trace is captured and the panic
// handler ran. The default writes the message and, in debug builds, the
// stack trace to the console, then exits with 101.
.weak dyn_hook_panic
dyn_hook_panic:
    beq a1, zero, .Lpanic_trace
    call dyn_console_write
    la a0, .Lnewline
    li a1, 1
    call dyn_console_write
.Lpanic_trace:
#ifndef DYN_RELEASE
    call dyn_trace_dump
#endif
    li a0, 101
    call dyn_exit
#endif
// Arena backing: [dyn_memory_start(), dyn_memory_end()), the board's heap.
.global dyn_memory_start
dyn_memory_start:
    la a0, __dyn_heap_start
    ret
.global dyn_memory_end
dyn_memory_end:
    la a0, __dyn_heap_end
    ret
.global dyn_heap_is_boot
dyn_heap_is_boot:
#ifndef DYN_RUNTIME_NONE
    la a0, .Lheap_boot_val
    ld a0, 0(a0)
#else
    li a0, 0
#endif
    ret
.global dyn_image_start
dyn_image_start:
#ifndef DYN_RUNTIME_NONE
    la a0, _start
#else
    li a0, 0
#endif
    ret
.global dyn_image_end
dyn_image_end:
#ifndef DYN_RUNTIME_NONE
    la a0, .Limage_end_val
    ld a0, 0(a0)
#else
    li a0, 0
#endif
    ret
.global dyn_panic
dyn_panic:
    addi sp, sp, -16
    sd a0, 0(sp)
    sd a1, 8(sp)
    // The trace begins at the caller: its return address and frame pointer.
    mv a0, ra
    mv a1, s0
    call dyn_trace_capture
    ld a0, 0(sp)
    ld a1, 8(sp)
    call dyn_unwind_begin
    ld a0, 0(sp)
    ld a1, 8(sp)
    addi sp, sp, 16
#ifdef DYN_RUNTIME_NONE
    call dyn_hook_panic
    li a0, 101
    call dyn_exit
#else
    beq a1, zero, .Ltrace
    call dyn_console_write
    la a0, .Lnewline
    li a1, 1
    call dyn_console_write
.Ltrace:
#ifndef DYN_RELEASE
    call dyn_trace_dump
#endif
    li a0, 101
    call dyn_exit
#endif
// A stack overflow reports on the board's stack and exits with 104.
.p2align 2
.global dyn_stack_overflow
dyn_stack_overflow:
    la sp, __dyn_stack_top
    la a0, .Lstack_overflow
    li a1, 15
    li a2, 0
    call dyn_console_write
    li a0, 104
    call dyn_exit
#ifndef DYN_RUNTIME_NONE
// Any exception is fatal: there is no recovery on bare metal.
.p2align 2
dyn_trap:
    la t0, .Ltrap_again
    csrw TVEC, t0
    la sp, __dyn_stack_top
    la a0, .Ltrap
    li a1, 15
    call dyn_console_write
    li a0, 102
    call dyn_exit
// A trap while reporting a trap exits at once instead of looping.
.p2align 2
.Ltrap_again:
    la sp, __dyn_stack_top
    li a0, 103
    call dyn_exit
#endif

// core/arch/riscv64's trap entry (trap_supervisor.dyn, trap_machine.dyn)
// calls dyn_hook_trap(frame).
.section .text.dyn_trap
.p2align 2
// The default hook: an unexpected trap is fatal (status 102).
.weak dyn_hook_trap
dyn_hook_trap:
    la a0, .Ltrap_unexpected
    li a1, 16
    call dyn_console_write
    li a0, 102
    call dyn_exit

// What a second hart needs before Dyn code runs (core/arch/riscv64's
// hart_entry calls it first): the runtime's trap handler and the FP unit.
// Nothing for runtime "none". Uses t0 only.
.section .text.dyn_hart
.p2align 2
.global dyn_riscv64_hart_prepare
dyn_riscv64_hart_prepare:
#ifndef DYN_RUNTIME_NONE
    la t0, dyn_trap
    csrw TVEC, t0
    li t0, 0x2000
    csrs STATUS, t0
#endif
    ret
.weak dyn_hook_hart_start
dyn_hook_hart_start:
    ret

.section .rodata
.Lnewline: .byte 10
.Ltrap: .ascii "unexpected trap"
.Ltrap_unexpected: .ascii "unexpected trap\n"
.Lstack_overflow: .ascii "stack overflow\n"

.text
// core/embedded/interrupt: the hart's global interrupt enable, mstatus.MIE
// or, in a supervisor runtime, sstatus.SIE.
.global dyn_irq_disable
dyn_irq_disable:
    csrrci a0, STATUS, IE
    ret
.global dyn_irq_restore
dyn_irq_restore:
    andi a0, a0, IE
    csrci STATUS, IE
    csrs STATUS, a0
    ret
.global dyn_irq_vector
dyn_irq_vector:
    csrw TVEC, a0
    ret

#ifndef DYN_RUNTIME_NONE
.data
.p2align 3
// The offset of a Linux Image's relocation table (see _start), an absolute
// value the linker defines: not an address, so never relocated itself.
// Weak, so an external linker (which defines no such symbol) gives 0.
.weak __dyn_image_relocations
.Limage_relocations: .quad __dyn_image_relocations
.weak __dyn_heap_boot
.Lheap_boot_val: .quad __dyn_heap_boot
.weak __dyn_image_end
.Limage_end_val: .quad __dyn_image_end
.bss
.p2align 3
.global dyn_boot_hart
dyn_boot_hart: .zero 8
.global dyn_boot_dtb
dyn_boot_dtb: .zero 8
#else
// Runtime "none": no firmware hand-off is kept, so heap.boot finds no
// devicetree unless the program defines these itself (weak here).
.bss
.p2align 3
.weak dyn_boot_hart
dyn_boot_hart: .zero 8
.weak dyn_boot_dtb
dyn_boot_dtb: .zero 8
#endif
