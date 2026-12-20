.section .text._start,"ax",%progbits
#ifndef DYN_SHARED
.global _start
.type _start,%function
_start:
    // Static PIE self-relocation and PT_GNU_RELRO protection.
    // Separate adrp and add so neither link_elf nor ld.lld relaxes __ehdr_start.
    adrp x9, __ehdr_start
    mov x29, #0
    add x9, x9, :lo12:__ehdr_start
    ldrh w10, [x9, #16]
    cmp w10, #3
    b.ne .Lpie_done
    ldr x11, [x9, #32]
    add x11, x9, x11
    ldrh w12, [x9, #56]
    mov x13, #0
    mov x14, #0
    mov x15, #0
    mov w16, #0xe552
    movk w16, #0x6474, lsl #16
.Lpie_phdr:
    cbz w12, .Lpie_phdr_done
    ldr w10, [x11, #0]
    cmp w10, #3
    b.eq .Lpie_done
    cmp w10, #2
    b.ne .Lpie_check_relro
    ldr x15, [x11, #16]
    add x15, x9, x15
    b .Lpie_phdr_next
.Lpie_check_relro:
    cmp w10, w16
    b.ne .Lpie_phdr_next
    ldr x13, [x11, #16]
    add x13, x9, x13
    ldr x14, [x11, #40]
.Lpie_phdr_next:
    add x11, x11, #56
    sub w12, w12, #1
    b .Lpie_phdr
.Lpie_phdr_done:
    cbz x15, .Lpie_relro
    mov x11, #0
    mov x12, #0
.Lpie_dyn:
    ldr x10, [x15, #0]
    cbz x10, .Lpie_dyn_done
    cmp x10, #7
    b.ne .Lpie_check_relasz
    ldr x11, [x15, #8]
    add x11, x9, x11
    b .Lpie_dyn_next
.Lpie_check_relasz:
    cmp x10, #8
    b.ne .Lpie_dyn_next
    ldr x12, [x15, #8]
.Lpie_dyn_next:
    add x15, x15, #16
    b .Lpie_dyn
.Lpie_dyn_done:
    cbz x11, .Lpie_relro
    cbz x12, .Lpie_relro
.Lpie_rela:
    cmp x12, #24
    b.lo .Lpie_relro
    ldr w10, [x11, #8]
    cmp w10, #1027
    b.ne .Lpie_rela_next
    ldr x10, [x11, #0]
    add x10, x9, x10
    ldr x15, [x11, #16]
    add x15, x9, x15
    str x15, [x10, #0]
.Lpie_rela_next:
    add x11, x11, #24
    sub x12, x12, #24
    b .Lpie_rela
.Lpie_relro:
    cbz x14, .Lpie_done
    // Discover AT_PAGESZ from the initial stack auxv (supports 4K/16K/64K kernels).
    mov x17, #4096
    ldr x10, [sp, #0]
    add x10, x10, #2
    lsl x10, x10, #3
    mov x11, sp
    add x11, x11, x10
.Lpie_envp:
    ldr x10, [x11, #0]
    add x11, x11, #8
    cbnz x10, .Lpie_envp
.Lpie_auxv:
    ldr x10, [x11, #0]
    cbz x10, .Lpie_auxv_done
    cmp x10, #6
    b.ne .Lpie_auxv_next
    ldr x17, [x11, #8]
    b .Lpie_auxv_done
.Lpie_auxv_next:
    add x11, x11, #16
    b .Lpie_auxv
.Lpie_auxv_done:
    neg x17, x17
    and x0, x13, x17
    add x1, x13, x14
    and x1, x1, x17
    cmp x1, x0
    b.ls .Lpie_done
    sub x1, x1, x0
    mov x2, #1
    mov x8, #226
    svc #0
.Lpie_done:
    bl dyn_tls_init_main
    bl main
    // Returning from main ends the process: through the C library's exit()
    // when one is linked (atexit handlers, stdio), else exit_group (94), so
    // other threads end too. exit is weak: zero when nothing defines it.
    adrp x1, :got:exit
    ldr x1, [x1, :got_lo12:exit]
    cbz x1, 1f
    blr x1
1:  mov x8, #94
    svc #0
    brk #0
.weak exit
#endif

.section .text.dyn_panic,"ax",%progbits
.global dyn_panic
.type dyn_panic,%function
dyn_panic:
    stp x0, x1, [sp, #-16]!
#ifndef DYN_RELEASE
    // The trace begins at the caller: its return address and frame pointer.
    mov x0, x30
    mov x1, x29
    bl dyn_trace_capture
    ldp x0, x1, [sp]
#endif
    bl dyn_unwind_begin
    ldp x0, x1, [sp], #16
    cbz x1, 1f
    mov x2, x1
    mov x1, x0
    mov x0, #2
    mov x8, #64
    svc #0
    adrp x1, .Lnewline
    add x1, x1, :lo12:.Lnewline
    mov x0, #2
    mov x2, #1
    mov x8, #64
    svc #0
1:  mov x0, #101
#ifndef DYN_RELEASE
    bl dyn_trace_dump
    mov x0, #101
#endif
    // A panic ends every thread, without atexit handlers.
    mov x8, #94
    svc #0
    brk #0

.section .rodata
.Lnewline: .byte 10

.section .text.__stack_chk_fail,"ax",%progbits
.weak __stack_chk_fail
.type __stack_chk_fail,%function
__stack_chk_fail:
    adrp x1, .Lstack_chk_msg
    add x1, x1, :lo12:.Lstack_chk_msg
    mov x2, #24
    mov x0, #2
    mov x8, #64
    svc #0
    mov x0, #134
    mov x8, #94
    svc #0
    brk #0
.section .rodata.__stack_chk_fail,"a",%progbits
.Lstack_chk_msg:
    .ascii "stack smashing detected\n"
.section .data.__stack_chk_guard,"aw",%progbits
.p2align 3
.weak __stack_chk_guard
.type __stack_chk_guard,%object
__stack_chk_guard:
    .quad 0x000aff0d5a3c9e00

.section .text.dyn_syscall6,"ax",%progbits
.global dyn_syscall6
.type dyn_syscall6,%function
dyn_syscall6:
    mov x8, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    mov x5, x6
    svc #0
    ret

// clone-based thread. Caller owns stack until join completes.
// void dyn_fiber_switch(usize *save, usize load): saves x19-x30 and d8-d15
// on the current stack, stores its pointer in *save and resumes the stack at
// load. A new fiber's first frame returns into dyn_fiber_boot with
// x19 = entry and x20 = argument.
.section .text.dyn_fiber_switch,"ax",%progbits
.global dyn_fiber_switch
.type dyn_fiber_switch,%function
dyn_fiber_switch:
    sub sp, sp, #160
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x2, sp
    str x2, [x0]
    mov sp, x1
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #160
    ret

.section .text.dyn_fiber_boot,"ax",%progbits
.global dyn_fiber_boot
.type dyn_fiber_boot,%function
dyn_fiber_boot:
    mov x0, x20
    blr x19
    brk #0

// isize dyn_thread_spawn(void *base, usize size, fn, context, u32 *tid, usize tls)
.section .text.dyn_thread_spawn,"ax",%progbits
.global dyn_thread_spawn
.type dyn_thread_spawn,%function
dyn_thread_spawn:
    add x1, x0, x1
    and x1, x1, #-16
    sub x1, x1, #16
    stp x2, x3, [x1]
    mov x2, x4
    mov x3, x5
    mov x0, #0x0f00
    movk x0, #0x35, lsl #16
    cbz x5, 1f
    movk x0, #0x3d, lsl #16
1:  mov x8, #220
    svc #0
    cbz x0, .Ldyn_thread_child
    ret
.Ldyn_thread_child:
    mov x29, #0
#ifndef DYN_RELEASE
    // Debug programs give each thread a stack for fault reports.
    bl dyn_trace_thread
#endif
    ldp x9, x0, [sp]
    blr x9
    mov x8, #93
    svc #0
    brk #0

.section .text.dyn_tls_get_tp,"ax",%progbits
.global dyn_tls_get_tp
.type dyn_tls_get_tp,%function
dyn_tls_get_tp:
    mrs x0, tpidr_el0
    ret

.section .text.dyn_tls_set_tp,"ax",%progbits
.global dyn_tls_set_tp
.type dyn_tls_set_tp,%function
dyn_tls_set_tp:
    msr tpidr_el0, x0
    ret

.section .text.dyn_weak_pthread_create,"ax",%progbits
.global dyn_weak_pthread_create
.hidden dyn_weak_pthread_create
.type dyn_weak_pthread_create,%function
dyn_weak_pthread_create:
    adrp x0, :got:pthread_create
    ldr x0, [x0, :got_lo12:pthread_create]
    ret
.weak pthread_create

.section .text.dyn_weak_pthread_join,"ax",%progbits
.global dyn_weak_pthread_join
.hidden dyn_weak_pthread_join
.type dyn_weak_pthread_join,%function
dyn_weak_pthread_join:
    adrp x0, :got:pthread_join
    ldr x0, [x0, :got_lo12:pthread_join]
    ret
.weak pthread_join

.section .text.dyn_weak_pthread_attr_init,"ax",%progbits
.global dyn_weak_pthread_attr_init
.hidden dyn_weak_pthread_attr_init
.type dyn_weak_pthread_attr_init,%function
dyn_weak_pthread_attr_init:
    adrp x0, :got:pthread_attr_init
    ldr x0, [x0, :got_lo12:pthread_attr_init]
    ret
.weak pthread_attr_init

.section .text.dyn_weak_pthread_attr_setstacksize,"ax",%progbits
.global dyn_weak_pthread_attr_setstacksize
.hidden dyn_weak_pthread_attr_setstacksize
.type dyn_weak_pthread_attr_setstacksize,%function
dyn_weak_pthread_attr_setstacksize:
    adrp x0, :got:pthread_attr_setstacksize
    ldr x0, [x0, :got_lo12:pthread_attr_setstacksize]
    ret
.weak pthread_attr_setstacksize

.section .text.dyn_weak_pthread_attr_destroy,"ax",%progbits
.global dyn_weak_pthread_attr_destroy
.hidden dyn_weak_pthread_attr_destroy
.type dyn_weak_pthread_attr_destroy,%function
dyn_weak_pthread_attr_destroy:
    adrp x0, :got:pthread_attr_destroy
    ldr x0, [x0, :got_lo12:pthread_attr_destroy]
    ret
.weak pthread_attr_destroy

# libc's atexit/pthread_atfork wrappers require the CRT DSO identity.
# An external C driver may provide a strong crtbegin definition instead.
.section .data.__dso_handle,"aw",@progbits
.p2align 3
.weak __dso_handle
.hidden __dso_handle
__dso_handle:
#ifdef DYN_SHARED
    .quad __dso_handle
#else
    .quad 0
#endif

.section .rodata
.p2align 3
.weak __dyn_tdata_start
.weak __dyn_tdata_end
.weak __dyn_tls_memsz
.weak __dyn_tls_align
__dyn_tdata_start:
__dyn_tdata_end:
__dyn_tls_memsz:
    .quad 0
__dyn_tls_align:
    .quad 16
#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
