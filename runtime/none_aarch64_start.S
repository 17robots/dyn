// Bare-metal AArch64 runtime for aarch64-none: EL1, no operating system.
// The board (docs/guide/bare-metal.md, "Board files") places the image; the
// linker defines __dyn_stack_top and __dyn_heap_start/end from it.
//
// Assembled three ways:
//   default            runtime "dyn": QEMU virt, entered at EL1 (or EL2,
//                      which it leaves for EL1) on one core, from an ELF
//                      (-kernel app.elf) or a Linux Image. It turns the MMU
//                      on with an identity map (the first GiB device memory,
//                      RAM above it normal and cached), enables the FPU and
//                      calls main. Output goes to the PL011 UART at
//                      0x09000000; exit is Arm semihosting (QEMU needs
//                      -semihosting-config enable=on,target=native), then
//                      PSCI SYSTEM_OFF if semihosting is off.
//   DYN_RUNTIME_NONE   runtime "none": no _start; the program's entry starts
//                      the image (MMU off), and the console, exit and panic
//                      go through the dyn_hook_* symbols, weak here.
//   DYN_UEFI           the UEFI start runtime (dynrt_aarch64_uefi_*.o, a
//                      board with image.format = "efi" and runtime "dyn"):
//                      _start is the EFI entry, the console is the
//                      firmware's ConOut and the exit goes through boot
//                      services, with the firmware calls in
//                      runtime/support/uefi.dyn. The firmware keeps its
//                      MMU, caches, FPU and exception vectors.
// All keep the vector table core/arch/aarch64 installs: VBAR_EL1 needs a
// 2 KiB-aligned table, which only an assembled object can give.
.text
#ifdef DYN_UEFI
// _start(image, table): the firmware calls the entry with the image handle
// in x0 and the system table in x1 (AAPCS64, Dyn's own convention), at EL1
// or EL2 with the MMU, caches and FP on. It keeps both, moves to the board's
// stack (reserved in the image, so the stack limit word starts at its
// bottom), ends the frame chain there for traces, turns the watchdog off
// and, with heap.boot, takes the heap from boot services, then runs main
// and exits with 0. The loader zeroed .bss.
.global _start
_start:
    adrp x2, dyn_uefi_image
    add x2, x2, :lo12:dyn_uefi_image
    str x0, [x2]
    adrp x2, dyn_uefi_table
    add x2, x2, :lo12:dyn_uefi_table
    str x1, [x2]
    adrp x1, __dyn_stack_top
    add x1, x1, :lo12:__dyn_stack_top
    mov sp, x1
    mov x29, #0
    mov x30, #0
    adrp x0, .Lheap_boot
    ldr x0, [x0, :lo12:.Lheap_boot]
    bl dyn_uefi_setup
    bl main
    mov x0, #0
    bl dyn_exit
// dyn_exit(status): frees the heap and returns to the firmware (Exit). If
// that fails, waits for interrupts forever.
.global dyn_exit
dyn_exit:
    bl dyn_uefi_exit
.Luefi_halt:
    wfi
    b .Luefi_halt
.global dyn_console_write
dyn_console_write:
    b dyn_uefi_console_write
#else
#ifndef DYN_RUNTIME_NONE
.global _start
_start:
    // x0: the devicetree on a Linux Image boot, 0 from an ELF.
    mov x19, x0
    // A Linux Image runs wherever the loader put it (2 MiB-aligned plus
    // text_offset): add the distance from its link address to each 64-bit
    // address of the image the linker listed. The table follows the file
    // bytes, where .bss goes, so this comes before anything else: it uses
    // no stack and no memory but the table and the words it fixes, with
    // the MMU off. __dyn_image_relocations is the table's offset from the
    // image's start, 0 in an ELF (which runs where it was linked).
    adrp x1, __executable_start
    add x1, x1, :lo12:__executable_start
    adrp x2, .Limage_relocations
    ldr x2, [x2, :lo12:.Limage_relocations]
    cbz x2, .Lrelocated
    add x2, x1, x2
    ldr x3, [x2]
    sub x3, x1, x3
    cbz x3, .Lrelocated
    ldr x4, [x2, #8]
    add x2, x2, #16
.Lrelocate:
    cbz x4, .Lrelocated
    ldr w5, [x2]
    add x5, x1, x5
    ldr x6, [x5]
    add x6, x6, x3
    str x6, [x5]
    add x2, x2, #4
    sub x4, x4, #1
    b .Lrelocate
.Lrelocated:
    bl dyn_aarch64_cpu_prepare
    adrp x1, __dyn_stack_top
    add x1, x1, :lo12:__dyn_stack_top
    mov sp, x1
    adrp x0, __bss_start
    add x0, x0, :lo12:__bss_start
    adrp x1, _end
    add x1, x1, :lo12:_end
    cbz x0, .Lbss_done
.Lbss:
    cmp x0, x1
    b.hs .Lbss_done
    strb wzr, [x0]
    add x0, x0, #1
    b .Lbss
.Lbss_done:
    // An ELF boot gets no register: QEMU puts the devicetree at the start
    // of virt's RAM, 0x40000000, when the image leaves room there.
    cbnz x19, .Lboot_dtb
    mov x0, #0x40000000
    ldr w1, [x0]
    mov w2, #0x0dd0
    movk w2, #0xedfe, lsl #16
    cmp w1, w2
    b.ne .Lboot_dtb
    mov x19, x0
.Lboot_dtb:
    adrp x0, dyn_boot_dtb
    add x0, x0, :lo12:dyn_boot_dtb
    str x19, [x0]
    mrs x1, mpidr_el1
    and x1, x1, #0xffffff
    adrp x0, dyn_boot_hart
    add x0, x0, :lo12:dyn_boot_hart
    str x1, [x0]
    // The boot core's identity map, then the MMU and caches on.
    bl dyn_aarch64_boot_map
    bl dyn_aarch64_mmu_on
    bl main
    mov x0, #0
    bl dyn_exit
// dyn_exit(status): semihosting SYS_EXIT with ADP_Stopped_ApplicationExit
// and the status; if semihosting is off (the hlt traps), PSCI SYSTEM_OFF.
.global dyn_exit
dyn_exit:
    adrp x1, .Lexiting
    add x1, x1, :lo12:.Lexiting
    mov x2, #1
    str x2, [x1]
    sub sp, sp, #16
    mov x1, #0x26
    movk x1, #2, lsl #16
    str x1, [sp]
    str x0, [sp, #8]
    mov x1, sp
    mov x0, #0x18
    hlt #0xf000
.Lpower_off:
    mov x0, #8
    movk x0, #0x8400, lsl #16
    hvc #0
.Lhalt:
    wfi
    b .Lhalt
// dyn_console_write(data, size) writes bytes to the PL011, waiting while
// its transmit FIFO is full.
.global dyn_console_write
dyn_console_write:
    mov x2, #0x09000000
    add x1, x0, x1
.Lnext:
    cmp x0, x1
    b.hs .Ldone
.Lbusy:
    ldr w3, [x2, #24]
    tbnz w3, #5, .Lbusy
    ldrb w3, [x0]
    str w3, [x2]
    add x0, x0, #1
    b .Lnext
.Ldone:
    ret
#else
// Runtime "none": the program's hooks. Each default here is weak, so an
// `export fn` (or assembly) of the same name replaces it.
// dyn_console_write(data, size): io.stdout, io.stderr, panic messages and
// traces. The default discards the bytes.
.global dyn_console_write
dyn_console_write:
    b dyn_hook_console_write
.weak dyn_hook_console_write
dyn_hook_console_write:
    ret
// dyn_exit(status): returning from a panic (101) or a stack overflow (104).
// The default masks interrupts and waits for interrupts forever.
.global dyn_exit
dyn_exit:
    bl dyn_hook_exit
.Lhalt:
    msr daifset, #15
    wfi
    b .Lhalt
.weak dyn_hook_exit
dyn_hook_exit:
    b .Lhalt
// dyn_hook_panic(message, size): after the trace is captured and the panic
// handler ran. The default writes the message and, in debug builds, the
// stack trace to the console, then exits with 101.
.weak dyn_hook_panic
dyn_hook_panic:
    cbz x1, .Lpanic_trace
    bl dyn_console_write
    adrp x0, .Lnewline
    add x0, x0, :lo12:.Lnewline
    mov x1, #1
    bl dyn_console_write
.Lpanic_trace:
#ifndef DYN_RELEASE
    bl dyn_trace_dump
#endif
    mov x0, #101
    bl dyn_exit
#endif
#endif
// Region backing: [dyn_memory_start(), dyn_memory_end()), the board's heap.
// Under UEFI with heap.boot, the region runtime asks these for the pages boot
// services gave (runtime/support/uefi.dyn).
.global dyn_memory_start
dyn_memory_start:
#ifdef DYN_UEFI
    adrp x0, .Lheap_boot
    ldr x0, [x0, :lo12:.Lheap_boot]
    cmp x0, #1
    b.ne .Lheap_fixed_start
    b dyn_uefi_heap_start
.Lheap_fixed_start:
#endif
    adrp x0, __dyn_heap_start
    add x0, x0, :lo12:__dyn_heap_start
    ret
.global dyn_memory_end
dyn_memory_end:
#ifdef DYN_UEFI
    adrp x0, .Lheap_boot
    ldr x0, [x0, :lo12:.Lheap_boot]
    cmp x0, #1
    b.ne .Lheap_fixed_end
    b dyn_uefi_heap_end
.Lheap_fixed_end:
#endif
    adrp x0, __dyn_heap_end
    add x0, x0, :lo12:__dyn_heap_end
    ret
.global dyn_heap_is_boot
dyn_heap_is_boot:
#ifdef DYN_UEFI
    mov x0, #0
#else
#ifdef DYN_RUNTIME_NONE
    mov x0, #0
#else
    adrp x0, .Lheap_boot_val
    ldr x0, [x0, :lo12:.Lheap_boot_val]
#endif
#endif
    ret
.global dyn_image_start
dyn_image_start:
#ifdef DYN_UEFI
    mov x0, #0
#else
#ifdef DYN_RUNTIME_NONE
    mov x0, #0
#else
    adrp x0, _start
    add x0, x0, :lo12:_start
#endif
#endif
    ret
.global dyn_image_end
dyn_image_end:
#ifdef DYN_UEFI
    mov x0, #0
#else
#ifdef DYN_RUNTIME_NONE
    mov x0, #0
#else
    adrp x0, .Limage_end_val
    ldr x0, [x0, :lo12:.Limage_end_val]
#endif
#endif
    ret
.global dyn_panic
dyn_panic:
    stp x0, x1, [sp, #-16]!
    // The trace begins at the caller: its return address and frame pointer.
    mov x0, x30
    mov x1, x29
    bl dyn_trace_capture
    ldp x0, x1, [sp]
    bl dyn_unwind_begin
    ldp x0, x1, [sp], #16
#ifdef DYN_RUNTIME_NONE
    bl dyn_hook_panic
    mov x0, #101
    bl dyn_exit
#else
    cbz x1, .Ltrace
    bl dyn_console_write
    adrp x0, .Lnewline
    add x0, x0, :lo12:.Lnewline
    mov x1, #1
    bl dyn_console_write
.Ltrace:
#ifndef DYN_RELEASE
    bl dyn_trace_dump
#endif
    mov x0, #101
    bl dyn_exit
#endif
// A stack overflow reports on the board's stack and exits with 104.
.global dyn_stack_overflow
dyn_stack_overflow:
    adrp x0, __dyn_stack_top
    add x0, x0, :lo12:__dyn_stack_top
    mov sp, x0
    adrp x0, .Lstack_overflow
    add x0, x0, :lo12:.Lstack_overflow
    mov x1, #15
    bl dyn_console_write
    mov x0, #104
    bl dyn_exit

// What a core needs before Dyn code runs, on the boot core from _start and
// on a second core from core/arch/aarch64's cpu entry: EL1 (leaving EL2 if
// the firmware entered there), the runtime's vector table and, unless the
// build has no floats, the FP unit. The MMU is the caller's: _start and a
// runtime "dyn" second core turn on the boot identity map after it. Uses
// x9-x11 only; sp may be unset.
.global dyn_aarch64_cpu_prepare
dyn_aarch64_cpu_prepare:
    mrs x9, currentel
    cmp x9, #8
    b.ne .Lel1
    // EL2: EL1 is AArch64 and may use the physical and virtual timers.
    mov x9, #0x80000000
    msr hcr_el2, x9
    mrs x9, cnthctl_el2
    orr x9, x9, #3
    msr cnthctl_el2, x9
    msr cntvoff_el2, xzr
    mov x9, #0x3c5
    msr spsr_el2, x9
    adr x9, .Lel1
    msr elr_el2, x9
    eret
.Lel1:
    adrp x9, dyn_aarch64_vectors
    add x9, x9, :lo12:dyn_aarch64_vectors
    msr vbar_el1, x9
    mov x9, #0x300000
    msr cpacr_el1, x9
    isb
    ret

#ifndef DYN_RUNTIME_NONE
#ifndef DYN_UEFI
// The boot identity map: one level-1 table of 1 GiB blocks for a 39-bit
// address space. The first GiB (QEMU virt's devices) and everything from
// 256 GiB (its high PCIe window) is device memory, never executable; 1 GiB
// to 256 GiB (RAM) is normal write-back memory, inner shareable. Uses
// x9-x12 only.
dyn_aarch64_boot_map:
    adrp x9, dyn_aarch64_boot_table
    add x9, x9, :lo12:dyn_aarch64_boot_table
    mov x10, #0
.Lmap_next:
    lsl x11, x10, #30
    cmp x10, #1
    b.lo .Lmap_device
    cmp x10, #256
    b.hs .Lmap_device
    mov x12, #0x705
    orr x11, x11, x12
    b .Lmap_store
.Lmap_device:
    mov x12, #0x401
    movk x12, #0x60, lsl #48
    orr x11, x11, x12
.Lmap_store:
    str x11, [x9]
    add x9, x9, #8
    add x10, x10, #1
    cmp x10, #512
    b.lo .Lmap_next
    ret
// MAIR attribute 0 device-nGnRnE, 1 normal write-back; TCR T0SZ = 25 with
// 4 KiB pages, inner shareable write-back walks, TTBR1 walks off, IPS from
// ID_AA64MMFR0_EL1; TTBR0 the boot table; then SCTLR M, C, SA and I.
// Uses x9-x11 only.
.global dyn_aarch64_mmu_on
dyn_aarch64_mmu_on:
    mov x9, #0xff00
    msr mair_el1, x9
    mrs x10, id_aa64mmfr0_el1
    and x10, x10, #7
    lsl x10, x10, #32
    mov x9, #0x3519
    movk x9, #0x80, lsl #16
    orr x9, x9, x10
    msr tcr_el1, x9
    adrp x9, dyn_aarch64_boot_table
    add x9, x9, :lo12:dyn_aarch64_boot_table
    msr ttbr0_el1, x9
    dsb ish
    tlbi vmalle1
    dsb ish
    isb
    mov x9, #0x180d
    movk x9, #0x30d0, lsl #16
    msr sctlr_el1, x9
    isb
    ret
#endif
#endif

// The exception vector table VBAR_EL1 points at: 16 entries of 128 bytes
// (current EL with SP_EL0, current EL with SP_ELx, lower EL AArch64, lower
// EL AArch32; each synchronous, IRQ, FIQ, SError). Each entry makes room for
// a TrapFrame, saves x16 and x17 in it, puts the entry's index in x17 and
// jumps through dyn_aarch64_trap_target: core/arch/aarch64's trap entry
// once installed, else the runtime's fatal handler.
.section .text.dyn_vectors
.p2align 11
.global dyn_aarch64_vectors
dyn_aarch64_vectors:
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #0
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #1
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #2
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #3
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #4
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #5
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #6
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #7
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #8
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #9
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #10
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #11
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #12
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #13
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #14
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7
    sub sp, sp, #304
    stp x16, x17, [sp, #128]
    mov x17, #15
    adrp x16, dyn_aarch64_trap_target
    ldr x16, [x16, :lo12:dyn_aarch64_trap_target]
    br x16
.p2align 7

.text
// Any exception before core/arch/aarch64 installs its entry is fatal:
// "unexpected trap" and status 102 (in runtime "none" through the hooks).
// An exception while exiting (semihosting off: the hlt is undefined) powers
// off through PSCI; one while reporting exits at once with 103.
dyn_aarch64_trap_fatal:
#ifndef DYN_RUNTIME_NONE
#ifndef DYN_UEFI
    adrp x0, .Lexiting
    add x0, x0, :lo12:.Lexiting
    ldr x0, [x0]
    cbnz x0, .Lpower_off
#endif
#endif
    adrp x0, .Ltrapping
    add x0, x0, :lo12:.Ltrapping
    ldr x1, [x0]
    cbnz x1, .Ltrap_again
    mov x1, #1
    str x1, [x0]
    adrp x0, __dyn_stack_top
    add x0, x0, :lo12:__dyn_stack_top
    mov sp, x0
    adrp x0, .Ltrap_unexpected
    add x0, x0, :lo12:.Ltrap_unexpected
    mov x1, #16
    bl dyn_console_write
    mov x0, #102
    bl dyn_exit
.Ltrap_again:
    mov x0, #103
    bl dyn_exit

// core/arch/aarch64's trap entry calls dyn_hook_trap(frame). The default
// hook: an unexpected trap is fatal (status 102).
.weak dyn_hook_trap
dyn_hook_trap:
    adrp x0, .Ltrap_unexpected
    add x0, x0, :lo12:.Ltrap_unexpected
    mov x1, #16
    bl dyn_console_write
    mov x0, #102
    bl dyn_exit

// A second core's start (core/arch/aarch64's cpu entry calls it after
// dyn_aarch64_cpu_prepare): runtime "dyn" turns on the boot identity map,
// which the boot core built. Nothing for runtime "none" or under UEFI.
.global dyn_aarch64_cpu_mmu
dyn_aarch64_cpu_mmu:
#ifdef DYN_UEFI
    ret
#else
#ifndef DYN_RUNTIME_NONE
    b dyn_aarch64_mmu_on
#else
    ret
#endif
#endif
.weak dyn_hook_hart_start
dyn_hook_hart_start:
    ret

.section .rodata
#ifdef DYN_UEFI
.p2align 3
// 1 with heap.boot: an absolute value the linker defines, not an address.
.Lheap_boot: .quad __dyn_heap_boot
#endif
.Lnewline: .byte 10
.Ltrap_unexpected: .ascii "unexpected trap\n"
.Lstack_overflow: .ascii "stack overflow\n"

.text
// core/embedded/interrupt: the core's IRQ and FIQ masks (DAIF.I and F).
.global dyn_irq_disable
dyn_irq_disable:
    mrs x0, daif
    msr daifset, #3
    ret
.global dyn_irq_restore
dyn_irq_restore:
    mrs x1, daif
    and x0, x0, #0xc0
    bic x1, x1, #0xc0
    orr x1, x1, x0
    msr daif, x1
    ret
.global dyn_irq_vector
dyn_irq_vector:
    msr vbar_el1, x0
    isb
    ret

.data
.p2align 3
.global dyn_aarch64_trap_target
dyn_aarch64_trap_target: .quad dyn_aarch64_trap_fatal
.Ltrapping: .quad 0
#ifdef DYN_UEFI
// No devicetree or core number under UEFI: heap.boot asks boot services.
.global dyn_boot_hart
dyn_boot_hart: .quad 0
.global dyn_boot_dtb
dyn_boot_dtb: .quad 0
#else
#ifndef DYN_RUNTIME_NONE
.Lexiting: .quad 0
.global dyn_boot_hart
dyn_boot_hart: .quad 0
.global dyn_boot_dtb
dyn_boot_dtb: .quad 0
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
.p2align 12
dyn_aarch64_boot_table: .zero 4096
#else
// Runtime "none": no firmware hand-off is kept, so heap.boot finds no
// devicetree unless the program defines these itself (weak here).
.weak dyn_boot_hart
dyn_boot_hart: .quad 0
.weak dyn_boot_dtb
dyn_boot_dtb: .quad 0
#endif
#endif

// The image handle and system table the UEFI start runtime keeps for
// runtime/uefi and core/arch/aarch64/uefi's firmware(). Weak and 0 in the
// other runtimes, where an efi_main program has them as parameters.
.data
.p2align 3
#ifdef DYN_UEFI
.global dyn_uefi_image
#else
.weak dyn_uefi_image
#endif
dyn_uefi_image: .quad 0
#ifdef DYN_UEFI
.global dyn_uefi_table
#else
.weak dyn_uefi_table
#endif
dyn_uefi_table: .quad 0
