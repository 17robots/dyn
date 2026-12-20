.section .text._start,"ax",@progbits
#ifndef DYN_SHARED
.global _start
.type _start,@function
_start:
    xor %ebp, %ebp
    # Static PIE self-relocation and PT_GNU_RELRO protection.
    # Dynamic executables (PT_INTERP) are already relocated by ld.so;
    # non-PIE executables (ET_EXEC) need neither.
    lea __ehdr_start(%rip), %r12
    movzwl 16(%r12), %ecx
    cmp $3, %ecx
    jne .Lpie_done
    mov 32(%r12), %rbx
    add %r12, %rbx
    movzwl 56(%r12), %edx
    xor %r13d, %r13d
    xor %r14d, %r14d
    xor %r15d, %r15d
.Lpie_phdr:
    test %rdx, %rdx
    jz .Lpie_phdr_done
    movl 0(%rbx), %ecx
    cmp $3, %ecx
    je .Lpie_done
    cmp $2, %ecx
    jne .Lpie_check_relro
    mov 16(%rbx), %r13
    add %r12, %r13
    jmp .Lpie_phdr_next
.Lpie_check_relro:
    cmp $0x6474e552, %ecx
    jne .Lpie_phdr_next
    mov 16(%rbx), %r14
    add %r12, %r14
    mov 40(%rbx), %r15
.Lpie_phdr_next:
    add $56, %rbx
    dec %rdx
    jmp .Lpie_phdr
.Lpie_phdr_done:
    test %r13, %r13
    jz .Lpie_relro
    xor %esi, %esi
    xor %edx, %edx
.Lpie_dyn:
    mov 0(%r13), %rcx
    test %rcx, %rcx
    jz .Lpie_dyn_done
    cmp $7, %rcx
    jne .Lpie_check_relasz
    mov 8(%r13), %rsi
    add %r12, %rsi
    jmp .Lpie_dyn_next
.Lpie_check_relasz:
    cmp $8, %rcx
    jne .Lpie_dyn_next
    mov 8(%r13), %rdx
.Lpie_dyn_next:
    add $16, %r13
    jmp .Lpie_dyn
.Lpie_dyn_done:
    test %rsi, %rsi
    jz .Lpie_relro
    test %rdx, %rdx
    jz .Lpie_relro
.Lpie_rela:
    cmp $24, %rdx
    jb .Lpie_relro
    movl 8(%rsi), %ecx
    cmp $8, %ecx
    jne .Lpie_rela_next
    mov 0(%rsi), %rdi
    add %r12, %rdi
    mov 16(%rsi), %rcx
    add %r12, %rcx
    mov %rcx, 0(%rdi)
.Lpie_rela_next:
    add $24, %rsi
    sub $24, %rdx
    jmp .Lpie_rela
.Lpie_relro:
    test %r15, %r15
    jz .Lpie_done
    mov %r14, %rdi
    and $-4096, %rdi
    lea (%r14,%r15), %rsi
    and $-4096, %rsi
    sub %rdi, %rsi
    jbe .Lpie_done
    mov $1, %edx
    mov $10, %eax
    syscall
.Lpie_done:
    call dyn_tls_init_main
    call main
    mov %eax, %edi
    # Returning from main ends the process. With a C library linked, its
    # exit() runs atexit handlers and flushes stdio first; exit is weak, so a
    # freestanding program leaves the GOT slot at zero and exits directly.
    # exit_group (231), not exit (60): other threads must end with the process.
    movq exit@GOTPCREL(%rip), %rax
    test %rax, %rax
    jz 1f
    call *%rax
1:
    mov $231, %eax
    syscall
    ud2
.weak exit
#endif
.section .text.dyn_panic,"ax",@progbits
.global dyn_panic
.type dyn_panic,@function
dyn_panic:
#ifdef DYN_RELEASE
    # Release panics run the panic handler, report the message, and exit
    # without dumping a stack trace, so avoid pulling trace/unwind tables in.
    push %rdi
    push %rsi
    sub $8, %rsp
    call dyn_unwind_begin
    add $8, %rsp
    pop %rsi
    pop %rdi
    test %rsi, %rsi
    jz .Ldyn_panic_exit
    mov %rsi, %rdx
    mov %rdi, %rsi
    mov $2, %edi
    mov $1, %eax
    syscall
    lea .Ldyn_panic_newline(%rip), %rsi
    mov $1, %edx
    mov $2, %edi
    mov $1, %eax
    syscall
    jmp .Ldyn_panic_exit
#else
    # Capture the caller's registers so the trace starts at the panicking
    # frame, run the panic handler, then report and exit.
    push %rdi
    push %rsi
    sub $88, %rsp
    mov %rbx, 8(%rsp)
    mov %rbp, 16(%rsp)
    mov %r12, 24(%rsp)
    mov %r13, 32(%rsp)
    mov %r14, 40(%rsp)
    mov %r15, 48(%rsp)
    lea 112(%rsp), %rax
    mov %rax, 56(%rsp)
    mov 104(%rsp), %rax
    mov %rax, 64(%rsp)
    mov %rsp, %rdx
    call dyn_unwind_begin_state
    add $88, %rsp
    pop %rsi
    pop %rdi
    test %rsi, %rsi
    jz .Ldyn_panic_stack
    mov %rsi, %rdx
    mov %rdi, %rsi
    mov $2, %edi
    mov $1, %eax
    syscall
    lea .Ldyn_panic_newline(%rip), %rsi
    mov $1, %edx
    mov $2, %edi
    mov $1, %eax
    syscall
.Ldyn_panic_stack:
    # The trace was captured when the panic began.
    and $-16, %rsp
    call dyn_trace_dump
#endif
.Ldyn_panic_exit:
    # A panic ends every thread, without atexit handlers (state may be broken).
    mov $101, %edi
    mov $231, %eax
    syscall
    ud2
.section .rodata
.Ldyn_panic_newline:
    .byte 10
.section .text.__stack_chk_fail,"ax",@progbits
.weak __stack_chk_fail
.type __stack_chk_fail,@function
__stack_chk_fail:
    lea .Lstack_chk_msg(%rip), %rsi
    mov $24, %edx
    mov $2, %edi
    mov $1, %eax
    syscall
    mov $134, %edi
    mov $231, %eax
    syscall
    ud2
.section .rodata.__stack_chk_fail,"a",@progbits
.Lstack_chk_msg:
    .ascii "stack smashing detected\n"
.section .text.dyn_syscall6,"ax",@progbits
.global dyn_syscall6
.type dyn_syscall6,@function
dyn_syscall6:
    mov %rdi, %rax
    mov %rsi, %rdi
    mov %rdx, %rsi
    mov %rcx, %rdx
    mov %r8, %r10
    mov %r9, %r8
    mov 8(%rsp), %r9
    syscall
    ret

# clone-based thread. Stack storage belongs to caller and must outlive join.
# isize dyn_thread_spawn(void *base, usize size, fn, context, u32 *tid, usize tls)
.section .text.dyn_thread_spawn,"ax",@progbits
.global dyn_thread_spawn
.type dyn_thread_spawn,@function
dyn_thread_spawn:
    add %rsi, %rdi
    and $-16, %rdi
    sub $16, %rdi
    mov %rdx, 0(%rdi)
    mov %rcx, 8(%rdi)
    mov %rdi, %rsi
    mov %r8, %rdx
    mov %r8, %r10
    mov %r9, %r8
    mov $0x350f00, %edi
    test %r8, %r8
    jz 1f
    mov $0x3d0f00, %edi
1:
    mov $56, %eax
    syscall
    test %rax, %rax
    jz .Ldyn_thread_child
    ret
.Ldyn_thread_child:
    xor %ebp, %ebp
#ifndef DYN_RELEASE
    # Debug programs give each thread a stack for fault reports.
    call dyn_trace_thread
#endif
    pop %rax
    pop %rdi
    call *%rax
    mov %rax, %rdi
    mov $60, %eax
    syscall
    ud2

# void dyn_fiber_switch(usize *save, usize load): saves the callee-saved
# registers on the current stack, stores its pointer in *save and resumes
# the stack at load. std/fiber builds a new fiber's first frame so that the
# switch returns into dyn_fiber_boot with rbx = entry and r12 = argument.
.section .text.dyn_fiber_switch,"ax",@progbits
.global dyn_fiber_switch
.type dyn_fiber_switch,@function
dyn_fiber_switch:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp, (%rdi)
    mov %rsi, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret

.section .text.dyn_fiber_boot,"ax",@progbits
.global dyn_fiber_boot
.type dyn_fiber_boot,@function
dyn_fiber_boot:
    mov %r12, %rdi
    call *%rbx
    ud2

.section .text.dyn_sort_directory_entries,"ax",@progbits
.global dyn_sort_directory_entries
.type dyn_sort_directory_entries,@function
dyn_sort_directory_entries:
    push %rbx
    push %r12
    push %r13
    push %r14
    mov %rdi, %rbx
    mov %rsi, %r12
    mov %r12, %r13
.Lsort_outer:
    cmp $1, %r13
    jbe .Lsort_done
    mov $1, %r14
.Lsort_inner:
    cmp %r13, %r14
    jae .Lsort_next
    lea (%r14,%r14,2), %rax
    lea (,%rax,8), %rax
    lea (%rbx,%rax), %r9
    lea -24(%r9), %r8
    mov (%r8), %rdx
    mov (%r9), %rcx
    mov 8(%r8), %r10
    mov 8(%r9), %r11
    xor %eax, %eax
.Lsort_compare:
    cmp %r10, %rax
    jae .Lsort_left_end
    cmp %r11, %rax
    jae .Lsort_swap
    movzbl (%rdx,%rax), %edi
    movzbl (%rcx,%rax), %esi
    cmp %edi, %esi
    jb .Lsort_swap
    ja .Lsort_no_swap
    inc %rax
    jmp .Lsort_compare
.Lsort_left_end:
    cmp %r11, %r10
    ja .Lsort_swap
    jmp .Lsort_no_swap
.Lsort_swap:
    mov (%r8), %rax
    mov (%r9), %rdx
    mov %rdx, (%r8)
    mov %rax, (%r9)
    mov 8(%r8), %rax
    mov 8(%r9), %rdx
    mov %rdx, 8(%r8)
    mov %rax, 8(%r9)
    mov 16(%r8), %rax
    mov 16(%r9), %rdx
    mov %rdx, 16(%r8)
    mov %rax, 16(%r9)
.Lsort_no_swap:
    inc %r14
    jmp .Lsort_inner
.Lsort_next:
    dec %r13
    jmp .Lsort_outer
.Lsort_done:
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    ret

# Optional libc pthread hooks: each returns the function pointer when libc is
# linked (directly or transitively) and 0 in freestanding static executables.
.section .text.dyn_weak_pthread_create,"ax",@progbits
.global dyn_weak_pthread_create
.hidden dyn_weak_pthread_create
.type dyn_weak_pthread_create,@function
dyn_weak_pthread_create:
    movq pthread_create@GOTPCREL(%rip), %rax
    ret
.weak pthread_create

.section .text.dyn_weak_pthread_join,"ax",@progbits
.global dyn_weak_pthread_join
.hidden dyn_weak_pthread_join
.type dyn_weak_pthread_join,@function
dyn_weak_pthread_join:
    movq pthread_join@GOTPCREL(%rip), %rax
    ret
.weak pthread_join

.section .text.dyn_weak_pthread_attr_init,"ax",@progbits
.global dyn_weak_pthread_attr_init
.hidden dyn_weak_pthread_attr_init
.type dyn_weak_pthread_attr_init,@function
dyn_weak_pthread_attr_init:
    movq pthread_attr_init@GOTPCREL(%rip), %rax
    ret
.weak pthread_attr_init

.section .text.dyn_weak_pthread_attr_setstacksize,"ax",@progbits
.global dyn_weak_pthread_attr_setstacksize
.hidden dyn_weak_pthread_attr_setstacksize
.type dyn_weak_pthread_attr_setstacksize,@function
dyn_weak_pthread_attr_setstacksize:
    movq pthread_attr_setstacksize@GOTPCREL(%rip), %rax
    ret
.weak pthread_attr_setstacksize

.section .text.dyn_weak_pthread_attr_destroy,"ax",@progbits
.global dyn_weak_pthread_attr_destroy
.hidden dyn_weak_pthread_attr_destroy
.type dyn_weak_pthread_attr_destroy,@function
dyn_weak_pthread_attr_destroy:
    movq pthread_attr_destroy@GOTPCREL(%rip), %rax
    ret
.weak pthread_attr_destroy

.section .note.GNU-stack,"",@progbits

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
