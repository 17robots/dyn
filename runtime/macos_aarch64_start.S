.text
#ifndef DYN_SHARED
.global _dyn_start
_dyn_start:
    bl _main
    mov x16, #1
    svc #0x80
    brk #0
#endif

.global _dyn_panic
_dyn_panic:
    stp x0, x1, [sp, #-16]!
    // The trace begins at the caller: its return address and frame pointer.
    mov x0, x30
    mov x1, x29
    bl _dyn_trace_capture
    ldp x0, x1, [sp]
    bl _dyn_unwind_begin
    ldp x19, x20, [sp]
    cbz x19, .Lpanic_exit
.Lpanic_write:
    cbz x20, .Lpanic_newline
    mov x0, #2
    mov x1, x19
    mov x2, x20
    mov x16, #4
    movk x16, #0x200, lsl #16
    svc #0x80
    b.cs .Lpanic_exit
    cbz x0, .Lpanic_exit
    add x19, x19, x0
    sub x20, x20, x0
    b .Lpanic_write
.Lpanic_newline:
    mov w0, #10
    strb w0, [sp]
    mov x0, #2
    mov x1, sp
    mov x2, #1
    mov x16, #4
    movk x16, #0x200, lsl #16
    svc #0x80
.Lpanic_exit:
    bl _dyn_trace_dump
    mov x0, #101
    mov x16, #1
    movk x16, #0x200, lsl #16
    svc #0x80
    brk #0

// Darwin arm64 syscall shim. Dyn passes Darwin's unclassed syscall number;
// x16 selects the Unix syscall class. Kernel errno is normalized to -errno.
.global _dyn_syscall6
_dyn_syscall6:
    mov x16, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    mov x5, x6
    movk x16, #0x200, lsl #16
    svc #0x80
    b.cc 1f
    neg x0, x0
1:  ret

// Stable libSystem entry points used by portable std/time and std/process.
.global _dyn_time_clock
_dyn_time_clock: b _clock_gettime
.global _dyn_time_sleep
_dyn_time_sleep: b _nanosleep
.global _dyn_arguments_count
_dyn_arguments_count: b __NSGetArgc
.global _dyn_arguments_vector
_dyn_arguments_vector: b __NSGetArgv

.global _dyn_arguments_length
_dyn_arguments_length: b _strlen
