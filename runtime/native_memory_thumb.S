// Freestanding Thumb-2 (ARMv7E-M / Cortex-M7) memory primitives: 32-byte
// unrolled word loops when 4-byte aligned, byte fallback when misaligned,
// overlap-safe forward/backward memmove. Preserves r0 and all callee-saved
// registers (r4-r11) with 8-byte stack alignment.
.syntax unified
.text
.global memcpy
memcpy:
    mov r12, r0
    cmp.w r2, #0
    beq.w .Lcopydone
    b.w .Lfwd

.global memmove
memmove:
    mov r12, r0
    cmp.w r2, #0
    beq.w .Lcopydone
    cmp.w r0, r1
    beq.w .Lcopydone
    blo.w .Lfwd
    sub.w r3, r0, r1
    cmp.w r3, r2
    bhs.w .Lfwd

// Backward copy (dst > src and dst - src < len).
    add.w r12, r12, r2
    add.w r1, r1, r2
    cmp.w r2, #4
    blo.w .Lbwd_bytes
    eor.w r3, r12, r1
    tst.w r3, #3
    bne.w .Lbwd_bytes
.Lbwd_align:
    tst.w r12, #3
    beq.w .Lbwd_aligned
    ldrb.w r3, [r1, #-1]!
    strb.w r3, [r12, #-1]!
    subs.w r2, r2, #1
    beq.w .Lcopydone
    b.w .Lbwd_align
.Lbwd_aligned:
    cmp.w r2, #32
    blo.w .Lbwd_word
    push {r4-r7}
.Lbwd_loop32:
    sub.w r1, r1, #32
    sub.w r12, r12, #32
    ldr.w r3, [r1, #16]
    ldr.w r4, [r1, #20]
    ldr.w r5, [r1, #24]
    ldr.w r6, [r1, #28]
    str.w r3, [r12, #16]
    str.w r4, [r12, #20]
    str.w r5, [r12, #24]
    str.w r6, [r12, #28]
    ldr.w r3, [r1, #0]
    ldr.w r4, [r1, #4]
    ldr.w r5, [r1, #8]
    ldr.w r6, [r1, #12]
    str.w r3, [r12, #0]
    str.w r4, [r12, #4]
    str.w r5, [r12, #8]
    str.w r6, [r12, #12]
    sub.w r2, r2, #32
    cmp.w r2, #32
    bhs.w .Lbwd_loop32
    pop {r4-r7}
.Lbwd_word:
    cmp.w r2, #4
    blo.w .Lbwd_tail
.Lbwd_wloop:
    ldr.w r3, [r1, #-4]!
    str.w r3, [r12, #-4]!
    sub.w r2, r2, #4
    cmp.w r2, #4
    bhs.w .Lbwd_wloop
.Lbwd_tail:
    cmp.w r2, #0
    beq.w .Lcopydone
.Lbwd_bytes:
    ldrb.w r3, [r1, #-1]!
    strb.w r3, [r12, #-1]!
    subs.w r2, r2, #1
    bne.w .Lbwd_bytes
    bx lr

// Forward copy.
.Lfwd:
    cmp.w r2, #4
    blo.w .Lfwd_bytes
    eor.w r3, r12, r1
    tst.w r3, #3
    bne.w .Lfwd_bytes
.Lfwd_align:
    tst.w r12, #3
    beq.w .Lfwd_aligned
    ldrb.w r3, [r1], #1
    strb.w r3, [r12], #1
    subs.w r2, r2, #1
    beq.w .Lcopydone
    b.w .Lfwd_align
.Lfwd_aligned:
    cmp.w r2, #32
    blo.w .Lfwd_word
    push {r4-r7}
.Lfwd_loop32:
    ldr.w r3, [r1, #0]
    ldr.w r4, [r1, #4]
    ldr.w r5, [r1, #8]
    ldr.w r6, [r1, #12]
    str.w r3, [r12, #0]
    str.w r4, [r12, #4]
    str.w r5, [r12, #8]
    str.w r6, [r12, #12]
    ldr.w r3, [r1, #16]
    ldr.w r4, [r1, #20]
    ldr.w r5, [r1, #24]
    ldr.w r6, [r1, #28]
    str.w r3, [r12, #16]
    str.w r4, [r12, #20]
    str.w r5, [r12, #24]
    str.w r6, [r12, #28]
    add.w r1, r1, #32
    add.w r12, r12, #32
    sub.w r2, r2, #32
    cmp.w r2, #32
    bhs.w .Lfwd_loop32
    pop {r4-r7}
.Lfwd_word:
    cmp.w r2, #4
    blo.w .Lfwd_tail
.Lfwd_wloop:
    ldr.w r3, [r1], #4
    str.w r3, [r12], #4
    sub.w r2, r2, #4
    cmp.w r2, #4
    bhs.w .Lfwd_wloop
.Lfwd_tail:
    cmp.w r2, #0
    beq.w .Lcopydone
.Lfwd_bytes:
    ldrb.w r3, [r1], #1
    strb.w r3, [r12], #1
    subs.w r2, r2, #1
    bne.w .Lfwd_bytes
.Lcopydone:
    bx lr

.global memset
memset:
    mov r12, r0
    cmp.w r2, #0
    beq.w .Lsetdone
    cmp.w r2, #4
    blo.w .Lset_bytes
    and.w r1, r1, #0xff
    orr.w r1, r1, r1, lsl #8
    orr.w r1, r1, r1, lsl #16
.Lset_align:
    tst.w r12, #3
    beq.w .Lset_aligned
    strb.w r1, [r12], #1
    subs.w r2, r2, #1
    beq.w .Lsetdone
    b.w .Lset_align
.Lset_aligned:
    cmp.w r2, #32
    blo.w .Lset_word
.Lset_loop32:
    str.w r1, [r12, #0]
    str.w r1, [r12, #4]
    str.w r1, [r12, #8]
    str.w r1, [r12, #12]
    str.w r1, [r12, #16]
    str.w r1, [r12, #20]
    str.w r1, [r12, #24]
    str.w r1, [r12, #28]
    add.w r12, r12, #32
    sub.w r2, r2, #32
    cmp.w r2, #32
    bhs.w .Lset_loop32
.Lset_word:
    cmp.w r2, #4
    blo.w .Lset_tail
.Lset_wloop:
    str.w r1, [r12], #4
    sub.w r2, r2, #4
    cmp.w r2, #4
    bhs.w .Lset_wloop
.Lset_tail:
    cmp.w r2, #0
    beq.w .Lsetdone
.Lset_bytes:
    strb.w r1, [r12], #1
    subs.w r2, r2, #1
    bne.w .Lset_bytes
.Lsetdone:
    bx lr
#ifdef __ELF__
.section .note.GNU-stack,"",%progbits
#endif
