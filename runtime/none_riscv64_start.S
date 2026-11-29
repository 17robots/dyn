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
#define SCRATCH sscratch
#define EPC sepc
#define CAUSE scause
#define TVAL stval
#define TRET sret
#define PREVIOUS 0x100
#else
#define STATUS mstatus
#define TVEC mtvec
#define IE 8
#define SCRATCH mscratch
#define EPC mepc
#define CAUSE mcause
#define TVAL mtval
#define TRET mret
#define PREVIOUS 0x1800
#endif
// core/arch/riscv64's TrapFrame: x0-x31 (x2 the interrupted sp), then epc,
// status, cause and tval.
#define FRAME 288
.text
#ifndef DYN_RUNTIME_NONE
.global _start
_start:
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

// Trap entry for core/arch/riscv64 (point TVEC at dyn_riscv64_trap_entry):
// saves every integer register in a TrapFrame on the kernel stack, calls
// dyn_hook_trap(frame), then restores the frame, which the hook may have
// rewritten (a context switch), and returns with sret/mret. SCRATCH holds
// the kernel stack top while a lower mode (U-mode) runs and 0 while the
// kernel runs; returning to the lower mode sets it to frame + FRAME again.
// Nothing else is used: no FP state is saved (build the kernel --no-float).
.section .text.dyn_trap
.p2align 2
.global dyn_riscv64_trap_entry
dyn_riscv64_trap_entry:
    csrrw sp, SCRATCH, sp
    bne sp, zero, .Ltrap_lower
    csrrw sp, SCRATCH, sp
    addi sp, sp, -FRAME
    sd t0, 40(sp)
    addi t0, sp, FRAME
    sd t0, 16(sp)
    beq zero, zero, .Ltrap_save
.Ltrap_lower:
    addi sp, sp, -FRAME
    sd t0, 40(sp)
    csrr t0, SCRATCH
    sd t0, 16(sp)
    csrw SCRATCH, zero
.Ltrap_save:
    sd x1, 8(sp)
    sd x3, 24(sp)
    sd x4, 32(sp)
    sd x6, 48(sp)
    sd x7, 56(sp)
    sd x8, 64(sp)
    sd x9, 72(sp)
    sd x10, 80(sp)
    sd x11, 88(sp)
    sd x12, 96(sp)
    sd x13, 104(sp)
    sd x14, 112(sp)
    sd x15, 120(sp)
    sd x16, 128(sp)
    sd x17, 136(sp)
    sd x18, 144(sp)
    sd x19, 152(sp)
    sd x20, 160(sp)
    sd x21, 168(sp)
    sd x22, 176(sp)
    sd x23, 184(sp)
    sd x24, 192(sp)
    sd x25, 200(sp)
    sd x26, 208(sp)
    sd x27, 216(sp)
    sd x28, 224(sp)
    sd x29, 232(sp)
    sd x30, 240(sp)
    sd x31, 248(sp)
    csrr t0, EPC
    sd t0, 256(sp)
    csrr t0, STATUS
    sd t0, 264(sp)
    csrr t0, CAUSE
    sd t0, 272(sp)
    csrr t0, TVAL
    sd t0, 280(sp)
    // A fresh frame-pointer chain for traces.
    li s0, 0
    mv a0, sp
    call dyn_hook_trap
.Ltrap_restore:
    ld t0, 264(sp)
    li t1, PREVIOUS
    and t1, t0, t1
    bne t1, zero, .Ltrap_kernel
    addi t1, sp, FRAME
    csrw SCRATCH, t1
.Ltrap_kernel:
    csrw STATUS, t0
    ld t0, 256(sp)
    csrw EPC, t0
    ld x1, 8(sp)
    ld x3, 24(sp)
    ld x4, 32(sp)
    ld x5, 40(sp)
    ld x6, 48(sp)
    ld x7, 56(sp)
    ld x8, 64(sp)
    ld x9, 72(sp)
    ld x10, 80(sp)
    ld x11, 88(sp)
    ld x12, 96(sp)
    ld x13, 104(sp)
    ld x14, 112(sp)
    ld x15, 120(sp)
    ld x16, 128(sp)
    ld x17, 136(sp)
    ld x18, 144(sp)
    ld x19, 152(sp)
    ld x20, 160(sp)
    ld x21, 168(sp)
    ld x22, 176(sp)
    ld x23, 184(sp)
    ld x24, 192(sp)
    ld x25, 200(sp)
    ld x26, 208(sp)
    ld x27, 216(sp)
    ld x28, 224(sp)
    ld x29, 232(sp)
    ld x30, 240(sp)
    ld x31, 248(sp)
    ld sp, 16(sp)
    TRET
// dyn_riscv64_trap_return(frame): restores a TrapFrame that sits right below
// a kernel stack's top (frame + FRAME is the top), as after a trap: the
// first entry to a user task.
.global dyn_riscv64_trap_return
dyn_riscv64_trap_return:
    mv sp, a0
    beq zero, zero, .Ltrap_restore
// The default hook: an unexpected trap is fatal (status 102).
.weak dyn_hook_trap
dyn_hook_trap:
    la a0, .Ltrap_unexpected
    li a1, 16
    call dyn_console_write
    li a0, 102
    call dyn_exit

// A second hart's start for SBI hart_start (or a release from a spin
// table): a0 = hart id, a1 = the opaque word, here the hart's stack top.
// Calls dyn_hook_hart_start(hart) on that stack, with no frame-pointer chain;
// if it returns the hart waits for interrupts forever.
.section .text.dyn_hart
.p2align 2
.global dyn_riscv64_hart_entry
dyn_riscv64_hart_entry:
    mv sp, a1
    li s0, 0
#ifndef DYN_RUNTIME_NONE
    la t0, dyn_trap
    csrw TVEC, t0
    li t0, 0x2000
    csrs STATUS, t0
#endif
    call dyn_hook_hart_start
.Lhart_idle:
    wfi
    beq zero, zero, .Lhart_idle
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
.bss
.p2align 3
.global dyn_boot_hart
dyn_boot_hart: .zero 8
.global dyn_boot_dtb
dyn_boot_dtb: .zero 8
#endif
