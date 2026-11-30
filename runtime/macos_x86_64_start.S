.text
#ifndef DYN_SHARED
.global _dyn_start
_dyn_start:
    push %rbp
    mov %rsp, %rbp
    call _main
    mov %eax, %edi
    call __exit
    ud2
#endif
.global _dyn_panic
_dyn_panic:
    push %rbp
    mov %rsp, %rbp
    push %rdi
    push %rsi
    # The trace begins at the caller: its return address and frame pointer.
    mov 8(%rbp), %rdi
    mov (%rbp), %rsi
    call _dyn_trace_capture
    mov -8(%rbp), %rdi
    mov -16(%rbp), %rsi
    call _dyn_unwind_begin
    pop %rdx
    pop %rsi
    mov $2, %edi
    call _write
    lea .Lpanic_newline(%rip), %rsi
    mov $1, %edx
    mov $2, %edi
    call _write
    call _dyn_trace_dump
    mov $101, %edi
    call __exit
    ud2

.global _dyn_syscall6
_dyn_syscall6:
    mov %rdi, %rax
    add $0x2000000, %rax
    mov %rsi, %rdi
    mov %rdx, %rsi
    mov %rcx, %rdx
    mov %r8, %r10
    mov %r9, %r8
    mov 8(%rsp), %r9
    syscall
    jae .Lsyscall_done
    neg %rax
.Lsyscall_done:
    ret
.global _dyn_time_clock
_dyn_time_clock:
    jmp _clock_gettime
.global _dyn_time_sleep
_dyn_time_sleep:
    jmp _nanosleep
.global _dyn_arguments_count
_dyn_arguments_count:
    jmp __NSGetArgc
.global _dyn_arguments_vector
_dyn_arguments_vector:
    jmp __NSGetArgv
.global _dyn_arguments_length
_dyn_arguments_length:
    jmp _strlen
# void dyn_fiber_switch(usize *save, usize load): saves the callee-saved
# registers on the current stack, stores its pointer in *save and resumes
# the stack at load. std/fiber/x64.dyn builds a new fiber's first frame so
# that the switch returns into dyn_fiber_boot with rbx = entry and r12 =
# argument. The same code as on Linux.
.global _dyn_fiber_switch
_dyn_fiber_switch:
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

.global _dyn_fiber_boot
_dyn_fiber_boot:
    mov %r12, %rdi
    call *%rbx
    ud2

.section .rodata
.Lpanic_newline:
    .byte 10
