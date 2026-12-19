// Freestanding memory primitives. String instructions permit arbitrary
// alignment; zero counts never dereference. Never change ABI's direction flag.
.text
#ifdef DYN_MACOS
.global _memcpy
.global _memmove
.global _memset
.global _bzero
.private_extern _memcpy
.private_extern _memmove
.private_extern _memset
.private_extern _bzero
.set _memcpy, memcpy
.set _memmove, memmove
.set _memset, memset
_bzero:
    mov %rsi, %rdx
    xor %esi, %esi
    jmp memset
#else
.global memcpy
.global memmove
.global memset
#endif
#ifndef DYN_WINDOWS
#ifndef DYN_MACOS
.hidden memcpy
.hidden memmove
.hidden memset
#endif
#endif
memcpy:
#ifdef DYN_WINDOWS
    push %rdi
    push %rsi
    mov %rcx, %rax
    mov %rcx, %rdi
    mov %rdx, %rsi
    mov %r8, %rcx
    rep movsb
    pop %rsi
    pop %rdi
#else
    mov %rdi, %rax
    mov %rdx, %rcx
    rep movsb
#endif
    ret
memmove:
#ifdef DYN_WINDOWS
    cmp %rdx, %rcx
    jbe memcpy
    mov %rcx, %rax
    sub %rdx, %rax
    cmp %r8, %rax
    jae memcpy
    mov %rcx, %rax
    add %r8, %rcx
    add %r8, %rdx
    cmp $8, %r8
    jb .Lmemory_backward
.Lmemory_backward8:
    sub $8, %rcx
    sub $8, %rdx
    mov (%rdx), %r9
    mov %r9, (%rcx)
    sub $8, %r8
    cmp $8, %r8
    jae .Lmemory_backward8
.Lmemory_backward:
    test %r8, %r8
    jz .Lmemory_return
    dec %rcx
    dec %rdx
    movzbl (%rdx), %r9d
    mov %r9b, (%rcx)
    dec %r8
#else
    cmp %rsi, %rdi
    jbe memcpy
    mov %rdi, %rax
    sub %rsi, %rax
    cmp %rdx, %rax
    jae memcpy
    mov %rdi, %rax
    add %rdx, %rdi
    add %rdx, %rsi
    cmp $8, %rdx
    jb .Lmemory_backward
.Lmemory_backward8:
    sub $8, %rdi
    sub $8, %rsi
    mov (%rsi), %r9
    mov %r9, (%rdi)
    sub $8, %rdx
    cmp $8, %rdx
    jae .Lmemory_backward8
.Lmemory_backward:
    test %rdx, %rdx
    jz .Lmemory_return
    dec %rdi
    dec %rsi
    movzbl (%rsi), %r9d
    mov %r9b, (%rdi)
    dec %rdx
#endif
    jmp .Lmemory_backward
.Lmemory_return:
    ret
memset:
#ifdef DYN_WINDOWS
    push %rdi
    mov %rcx, %rdi
    mov %rcx, %r9
    mov %edx, %eax
    mov %r8, %rcx
    rep stosb
    mov %r9, %rax
    pop %rdi
#else
    mov %rdi, %r8
    mov %esi, %eax
    mov %rdx, %rcx
    rep stosb
    mov %r8, %rax
#endif
    ret
#ifndef DYN_WINDOWS
#ifndef DYN_MACOS
.section .rodata
.p2align 3
.weak __dyn_tdata_start
.weak __dyn_tdata_end
.weak __dyn_tls_memsz
.weak __dyn_tls_align
__dyn_tdata_start:
__dyn_tdata_end:
__dyn_tls_memsz:
    .zero 8
__dyn_tls_align:
    .zero 8
#endif
#endif
#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
