// Bare-metal x86-64 runtime for x86_64-none: ring 0, no operating system.
// Runtime "none" (dynrt_x86_64_none_hooks*.o): the image starts at the
// board's entry, and the console, exit and panic go through the dyn_hook_*
// symbols, weak defaults here (docs/guide/bare-metal.md, "Runtime none").
// With DYN_UEFI (dynrt_x86_64_uefi_*.o, a board with image.format = "efi"
// and runtime "dyn") it is the UEFI start runtime: _start, the console on
// the firmware's ConOut and the exit through boot services, with the
// firmware calls in runtime/support/uefi.dyn. Nothing here touches FP or
// SSE registers.
.text
#ifdef DYN_UEFI
// _start(image, table): the linker's EFI entry stub calls it with the
// firmware's image handle and system table in rdi and rsi. It keeps both,
// moves to the board's stack (reserved in the image, so the stack limit
// word starts at its bottom), turns the watchdog off and, with heap.boot,
// takes the heap from boot services, then runs main and exits with 0.
.global _start
_start:
    mov %rdi, dyn_uefi_image(%rip)
    mov %rsi, dyn_uefi_table(%rip)
    mov .Lstack_top(%rip), %rsp
    mov .Lheap_boot(%rip), %rdi
    call dyn_uefi_setup
    call main
    xor %edi, %edi
    call dyn_exit
.global dyn_console_write
dyn_console_write:
    jmp dyn_uefi_console_write
// dyn_exit(status): frees the heap and returns to the firmware (Exit). If
// that fails, halts with interrupts off.
.global dyn_exit
dyn_exit:
    sub $8, %rsp
    call dyn_uefi_exit
.Lhalt:
    cli
    hlt
    jmp .Lhalt
#else
.global dyn_console_write
dyn_console_write:
    jmp dyn_hook_console_write
.weak dyn_hook_console_write
dyn_hook_console_write:
    ret
// dyn_exit(status): after a panic (101) or a stack overflow (104). The
// default halts with interrupts off.
.global dyn_exit
dyn_exit:
    sub $8, %rsp
    call dyn_hook_exit
.Lhalt:
    cli
    hlt
    jmp .Lhalt
.weak dyn_hook_exit
dyn_hook_exit:
    jmp .Lhalt
#endif
// dyn_hook_panic(message, size): the default writes the message and, in
// debug builds, the stack trace to the console, then exits with 101.
.weak dyn_hook_panic
dyn_hook_panic:
    sub $8, %rsp
    test %rsi, %rsi
    jz .Lpanic_trace
    call dyn_console_write
    lea .Lnewline(%rip), %rdi
    mov $1, %esi
    call dyn_console_write
.Lpanic_trace:
#ifndef DYN_RELEASE
    call dyn_trace_dump
#endif
    mov $101, %edi
    call dyn_exit
// dyn_panic(message, size): capture the trace from the caller, run the panic
// handler, then the hook.
.global dyn_panic
dyn_panic:
    mov (%rsp), %rax
    push %rdi
    push %rsi
    sub $8, %rsp
    mov %rax, %rdi
    mov %rbp, %rsi
    call dyn_trace_capture
    mov 16(%rsp), %rdi
    mov 8(%rsp), %rsi
    call dyn_unwind_begin
    mov 16(%rsp), %rdi
    mov 8(%rsp), %rsi
    call dyn_hook_panic
    mov $101, %edi
    call dyn_exit
// A stack overflow reports on the board's stack and exits with 104.
.global dyn_stack_overflow
dyn_stack_overflow:
    mov .Lstack_top(%rip), %rsp
    lea .Lstack_overflow(%rip), %rdi
    mov $15, %esi
    call dyn_console_write
    mov $104, %edi
    call dyn_exit
// Arena backing: [dyn_memory_start(), dyn_memory_end()), the board's heap.
// The bounds are absolute: a heap in another region may be out of reach of
// a 32-bit PC-relative displacement. With heap.boot, heap/mem asks these
// for the memory found at boot: under UEFI the pages boot services gave
// (runtime/support/uefi.dyn), elsewhere none (the program calls
// mem.set_region).
.global dyn_memory_start
dyn_memory_start:
#ifdef DYN_UEFI
    mov .Lheap_boot(%rip), %rax
    cmp $1, %rax
    jne .Lheap_fixed_start
    jmp dyn_uefi_heap_start
.Lheap_fixed_start:
#endif
    mov .Lheap_start(%rip), %rax
    ret
.global dyn_memory_end
dyn_memory_end:
#ifdef DYN_UEFI
    mov .Lheap_boot(%rip), %rax
    cmp $1, %rax
    jne .Lheap_fixed_end
    jmp dyn_uefi_heap_end
.Lheap_fixed_end:
#endif
    mov .Lheap_end(%rip), %rax
    ret
.section .rodata
.p2align 3
.Lheap_start: .quad __dyn_heap_start
.Lheap_end: .quad __dyn_heap_end
.Lstack_top: .quad __dyn_stack_top
.Lheap_boot: .quad __dyn_heap_boot
.Lnewline: .byte 10
.Lstack_overflow: .ascii "stack overflow\n"

// core/arch/x86_64's interrupt stubs (isr.dyn) call dyn_hook_interrupt(frame).
.section .text.dyn_isr
// The default hook: an unexpected interrupt is fatal (status 102).
.weak dyn_hook_interrupt
dyn_hook_interrupt:
    lea .Linterrupt_unexpected(%rip), %rdi
    mov $21, %esi
    call dyn_console_write
    mov $102, %edi
    call dyn_exit
.Linterrupt_unexpected: .ascii "unexpected interrupt\n"

// The image handle and system table the UEFI start runtime keeps for
// runtime/uefi and core/arch/x86_64/uefi's firmware(). Weak and 0 under
// runtime "none", where an efi_main program has them as parameters.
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
