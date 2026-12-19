// Freestanding AArch64 memory primitives: 64-byte ldp/stp loops, overlapping
// head/tail small-size fast paths, and overlap-safe forward/backward memmove.
// Preserves x0 (return value) and touches only caller-saved x1-x15 (never x18).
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
_bzero:
    mov x2, x1
    mov x1, #0
    b _memset
_memcpy:
#else
.global memcpy
.global memmove
.global memset
.hidden memcpy
.hidden memmove
.hidden memset
memcpy:
#endif
.Lmemcpy_body:
    cmp x2, #16
    b.hi .Lcopy_gt16
    cmp x2, #8
    b.lo .Lcopy_lt8
    sub x5, x2, #8
    ldr x6, [x1]
    add x7, x1, x5
    ldr x8, [x7]
    str x6, [x0]
    add x9, x0, x5
    str x8, [x9]
    ret
.Lcopy_lt8:
    cmp x2, #4
    b.lo .Lcopy_lt4
    sub x5, x2, #4
    ldr w6, [x1]
    add x7, x1, x5
    ldr w8, [x7]
    str w6, [x0]
    add x9, x0, x5
    str w8, [x9]
    ret
.Lcopy_lt4:
    cbz x2, .Lmemory_return
    ldrb w6, [x1]
    lsr x7, x2, #1
    add x8, x1, x7
    ldrb w9, [x8]
    sub x5, x2, #1
    add x10, x1, x5
    ldrb w11, [x10]
    strb w6, [x0]
    add x8, x0, x7
    strb w9, [x8]
    add x10, x0, x5
    strb w11, [x10]
.Lmemory_return:
    ret
.Lcopy_gt16:
    add x13, x1, x2
    add x14, x0, x2
    cmp x2, #64
    b.hi .Lcopy_gt64
    cmp x2, #32
    b.hi .Lcopy_33_64
    ldp x5, x6, [x1]
    ldp x7, x8, [x13, #-16]
    stp x5, x6, [x0]
    stp x7, x8, [x14, #-16]
    ret
.Lcopy_33_64:
    ldp x5, x6, [x1]
    ldp x7, x8, [x1, #16]
    ldp x9, x10, [x13, #-32]
    ldp x11, x12, [x13, #-16]
    stp x5, x6, [x0]
    stp x7, x8, [x0, #16]
    stp x9, x10, [x14, #-32]
    stp x11, x12, [x14, #-16]
    ret
.Lcopy_gt64:
    ldp x5, x6, [x1]
    stp x5, x6, [x0]
    and x3, x0, #-16
    add x3, x3, #16
    sub x7, x3, x0
    add x4, x1, x7
    sub x2, x2, x7
    cmp x2, #64
    b.lo .Lcopy_tail64
.Lcopy_loop64:
    ldp x5, x6, [x4]
    ldp x7, x8, [x4, #16]
    ldp x9, x10, [x4, #32]
    ldp x11, x12, [x4, #48]
    stp x5, x6, [x3]
    stp x7, x8, [x3, #16]
    stp x9, x10, [x3, #32]
    stp x11, x12, [x3, #48]
    add x4, x4, #64
    add x3, x3, #64
    sub x2, x2, #64
    cmp x2, #64
    b.hs .Lcopy_loop64
.Lcopy_tail64:
    ldp x5, x6, [x13, #-64]
    ldp x7, x8, [x13, #-48]
    ldp x9, x10, [x13, #-32]
    ldp x11, x12, [x13, #-16]
    stp x5, x6, [x14, #-64]
    stp x7, x8, [x14, #-48]
    stp x9, x10, [x14, #-32]
    stp x11, x12, [x14, #-16]
    ret

#ifdef DYN_MACOS
_memmove:
#else
memmove:
#endif
    cmp x0, x1
    b.eq .Lmemory_return
    cmp x2, #64
    b.ls .Lmemcpy_body
    cmp x0, x1
    b.hi .Lmove_check_back
    sub x5, x1, x0
    cmp x5, x2
    b.hs .Lmemcpy_body
    mov x3, x0
    mov x4, x1
.Lmove_fwd64:
    ldp x5, x6, [x4]
    ldp x7, x8, [x4, #16]
    ldp x9, x10, [x4, #32]
    ldp x11, x12, [x4, #48]
    stp x5, x6, [x3]
    stp x7, x8, [x3, #16]
    stp x9, x10, [x3, #32]
    stp x11, x12, [x3, #48]
    add x4, x4, #64
    add x3, x3, #64
    sub x2, x2, #64
    cmp x2, #64
    b.hs .Lmove_fwd64
    cmp x2, #16
    b.lo .Lmove_fwd_tail
.Lmove_fwd16:
    ldp x5, x6, [x4], #16
    stp x5, x6, [x3], #16
    sub x2, x2, #16
    cmp x2, #16
    b.hs .Lmove_fwd16
.Lmove_fwd_tail:
    cmp x2, #8
    b.lo .Lmove_fwd_lt8
    ldr x5, [x4]
    str x5, [x3]
    add x4, x4, #8
    add x3, x3, #8
    sub x2, x2, #8
.Lmove_fwd_lt8:
    cmp x2, #4
    b.lo .Lmove_fwd_bytes
    ldr w5, [x4]
    str w5, [x3]
    add x4, x4, #4
    add x3, x3, #4
    sub x2, x2, #4
.Lmove_fwd_bytes:
    cbz x2, .Lmemory_return
    ldrb w5, [x4]
    strb w5, [x3]
    add x4, x4, #1
    add x3, x3, #1
    sub x2, x2, #1
    cbnz x2, .Lmove_fwd_bytes
    ret
.Lmove_check_back:
    sub x5, x0, x1
    cmp x5, x2
    b.hs .Lmemcpy_body
    add x3, x0, x2
    add x4, x1, x2
.Lmove_bwd64:
    sub x4, x4, #64
    ldp x5, x6, [x4]
    ldp x7, x8, [x4, #16]
    ldp x9, x10, [x4, #32]
    ldp x11, x12, [x4, #48]
    sub x3, x3, #64
    stp x5, x6, [x3]
    stp x7, x8, [x3, #16]
    stp x9, x10, [x3, #32]
    stp x11, x12, [x3, #48]
    sub x2, x2, #64
    cmp x2, #64
    b.hs .Lmove_bwd64
    cmp x2, #16
    b.lo .Lmove_bwd_tail
.Lmove_bwd16:
    ldp x5, x6, [x4, #-16]!
    stp x5, x6, [x3, #-16]!
    sub x2, x2, #16
    cmp x2, #16
    b.hs .Lmove_bwd16
.Lmove_bwd_tail:
    cmp x2, #8
    b.lo .Lmove_bwd_lt8
    sub x4, x4, #8
    sub x3, x3, #8
    ldr x5, [x4]
    str x5, [x3]
    sub x2, x2, #8
.Lmove_bwd_lt8:
    cmp x2, #4
    b.lo .Lmove_bwd_bytes
    sub x4, x4, #4
    sub x3, x3, #4
    ldr w5, [x4]
    str w5, [x3]
    sub x2, x2, #4
.Lmove_bwd_bytes:
    cbz x2, .Lmemory_return
    sub x4, x4, #1
    sub x3, x3, #1
    ldrb w5, [x4]
    strb w5, [x3]
    sub x2, x2, #1
    cbnz x2, .Lmove_bwd_bytes
    ret

#ifdef DYN_MACOS
_memset:
#else
memset:
#endif
    and w1, w1, #255
    orr x1, x1, x1, lsl #8
    orr x1, x1, x1, lsl #16
    orr x1, x1, x1, lsl #32
    cmp x2, #16
    b.hi .Lset_gt16
    cmp x2, #8
    b.lo .Lset_lt8
    str x1, [x0]
    add x3, x0, x2
    sub x3, x3, #8
    str x1, [x3]
    ret
.Lset_lt8:
    cmp x2, #4
    b.lo .Lset_lt4
    str w1, [x0]
    add x3, x0, x2
    sub x3, x3, #4
    str w1, [x3]
    ret
.Lset_lt4:
    cbz x2, .Lmemory_return
    strb w1, [x0]
    lsr x4, x2, #1
    add x3, x0, x4
    strb w1, [x3]
    sub x5, x2, #1
    add x3, x0, x5
    strb w1, [x3]
    ret
.Lset_gt16:
    add x4, x0, x2
    cmp x2, #64
    b.hi .Lset_gt64
    cmp x2, #32
    b.hi .Lset_33_64
    stp x1, x1, [x0]
    stp x1, x1, [x4, #-16]
    ret
.Lset_33_64:
    stp x1, x1, [x0]
    stp x1, x1, [x0, #16]
    stp x1, x1, [x4, #-32]
    stp x1, x1, [x4, #-16]
    ret
.Lset_gt64:
    stp x1, x1, [x0]
    and x3, x0, #-16
    add x3, x3, #16
    sub x5, x4, x3
    cmp x5, #64
    b.lo .Lset_tail64
.Lset_loop64:
    stp x1, x1, [x3]
    stp x1, x1, [x3, #16]
    stp x1, x1, [x3, #32]
    stp x1, x1, [x3, #48]
    add x3, x3, #64
    sub x5, x5, #64
    cmp x5, #64
    b.hs .Lset_loop64
.Lset_tail64:
    stp x1, x1, [x4, #-64]
    stp x1, x1, [x4, #-48]
    stp x1, x1, [x4, #-32]
    stp x1, x1, [x4, #-16]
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
