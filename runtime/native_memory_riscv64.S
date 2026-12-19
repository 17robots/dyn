// Freestanding RISC-V memory primitives (shared by RV64 and RV32 targets).
// Strictly alignment-safe for bare-metal RISC-V: aligns pointers before word
// or doubleword unrolled loops (64B on RV64, 32B on RV32), falling back to
// byte loops when src and dst cannot be mutually aligned. Preserves a0 and
// touches only caller-saved registers (t0-t6, a1-a5).
.text
.global memcpy
memcpy:
    mv t0, a0
    beq a2, zero, .Lcopydone
    beq zero, zero, .Lfwd

.global memmove
memmove:
    mv t0, a0
    beq a2, zero, .Lcopydone
    beq a0, a1, .Lcopydone
    bltu a0, a1, .Lfwd
    sub t1, a0, a1
    bgeu t1, a2, .Lfwd

// Backward copy (dst > src and dst - src < len).
    add t0, t0, a2
    add a1, a1, a2
    li t1, 4
    bltu a2, t1, .Lbwd_bytes
    li t3, 1
    slli t3, t3, 31
    add t3, t3, t3
    beq t3, zero, .Lbwd32
    xor t1, t0, a1
    andi t2, t1, 7
    bne t2, zero, .Lbwd32
    li t1, 8
    bltu a2, t1, .Lbwd32
.Lbwd64_align:
    andi t1, t0, 7
    beq t1, zero, .Lbwd64_check
    addi t0, t0, -1
    addi a1, a1, -1
    lbu t1, 0(a1)
    sb t1, 0(t0)
    addi a2, a2, -1
    beq a2, zero, .Lcopydone
    beq zero, zero, .Lbwd64_align
.Lbwd64_check:
    li a5, 64
    bltu a2, a5, .Lbwd64_word
.Lbwd64_loop:
    addi a1, a1, -64
    ld t1, 56(a1)
    ld t2, 48(a1)
    ld t3, 40(a1)
    ld t4, 32(a1)
    ld t5, 24(a1)
    ld t6, 16(a1)
    ld a3, 8(a1)
    ld a4, 0(a1)
    addi t0, t0, -64
    sd t1, 56(t0)
    sd t2, 48(t0)
    sd t3, 40(t0)
    sd t4, 32(t0)
    sd t5, 24(t0)
    sd t6, 16(t0)
    sd a3, 8(t0)
    sd a4, 0(t0)
    addi a2, a2, -64
    bgeu a2, a5, .Lbwd64_loop
.Lbwd64_word:
    li a5, 8
    bltu a2, a5, .Lbwd_tail
.Lbwd64_wloop:
    addi a1, a1, -8
    addi t0, t0, -8
    ld t1, 0(a1)
    sd t1, 0(t0)
    addi a2, a2, -8
    bgeu a2, a5, .Lbwd64_wloop
.Lbwd_tail:
    beq a2, zero, .Lcopydone
    beq zero, zero, .Lbwd_bytes

.Lbwd32:
    xor t1, t0, a1
    andi t2, t1, 3
    bne t2, zero, .Lbwd_bytes
.Lbwd32_align:
    andi t1, t0, 3
    beq t1, zero, .Lbwd32_check
    addi t0, t0, -1
    addi a1, a1, -1
    lbu t1, 0(a1)
    sb t1, 0(t0)
    addi a2, a2, -1
    beq a2, zero, .Lcopydone
    beq zero, zero, .Lbwd32_align
.Lbwd32_check:
    li a5, 32
    bltu a2, a5, .Lbwd32_word
.Lbwd32_loop:
    addi a1, a1, -32
    lw t1, 28(a1)
    lw t2, 24(a1)
    lw t3, 20(a1)
    lw t4, 16(a1)
    lw t5, 12(a1)
    lw t6, 8(a1)
    lw a3, 4(a1)
    lw a4, 0(a1)
    addi t0, t0, -32
    sw t1, 28(t0)
    sw t2, 24(t0)
    sw t3, 20(t0)
    sw t4, 16(t0)
    sw t5, 12(t0)
    sw t6, 8(t0)
    sw a3, 4(t0)
    sw a4, 0(t0)
    addi a2, a2, -32
    bgeu a2, a5, .Lbwd32_loop
.Lbwd32_word:
    li a5, 4
    bltu a2, a5, .Lbwd_tail
.Lbwd32_wloop:
    addi a1, a1, -4
    addi t0, t0, -4
    lw t1, 0(a1)
    sw t1, 0(t0)
    addi a2, a2, -4
    bgeu a2, a5, .Lbwd32_wloop
    beq a2, zero, .Lcopydone
.Lbwd_bytes:
    addi t0, t0, -1
    addi a1, a1, -1
    lbu t1, 0(a1)
    sb t1, 0(t0)
    addi a2, a2, -1
    bne a2, zero, .Lbwd_bytes
    ret

// Forward copy.
.Lfwd:
    li t1, 4
    bltu a2, t1, .Lfwd_bytes
    li t3, 1
    slli t3, t3, 31
    add t3, t3, t3
    beq t3, zero, .Lfwd32
    xor t1, t0, a1
    andi t2, t1, 7
    bne t2, zero, .Lfwd32
    li t1, 8
    bltu a2, t1, .Lfwd32
.Lfwd64_align:
    andi t1, t0, 7
    beq t1, zero, .Lfwd64_check
    lbu t1, 0(a1)
    sb t1, 0(t0)
    addi t0, t0, 1
    addi a1, a1, 1
    addi a2, a2, -1
    beq a2, zero, .Lcopydone
    beq zero, zero, .Lfwd64_align
.Lfwd64_check:
    li a5, 64
    bltu a2, a5, .Lfwd64_word
.Lfwd64_loop:
    ld t1, 0(a1)
    ld t2, 8(a1)
    ld t3, 16(a1)
    ld t4, 24(a1)
    ld t5, 32(a1)
    ld t6, 40(a1)
    ld a3, 48(a1)
    ld a4, 56(a1)
    sd t1, 0(t0)
    sd t2, 8(t0)
    sd t3, 16(t0)
    sd t4, 24(t0)
    sd t5, 32(t0)
    sd t6, 40(t0)
    sd a3, 48(t0)
    sd a4, 56(t0)
    addi a1, a1, 64
    addi t0, t0, 64
    addi a2, a2, -64
    bgeu a2, a5, .Lfwd64_loop
.Lfwd64_word:
    li a5, 8
    bltu a2, a5, .Lfwd_tail
.Lfwd64_wloop:
    ld t1, 0(a1)
    sd t1, 0(t0)
    addi a1, a1, 8
    addi t0, t0, 8
    addi a2, a2, -8
    bgeu a2, a5, .Lfwd64_wloop
.Lfwd_tail:
    beq a2, zero, .Lcopydone
    beq zero, zero, .Lfwd_bytes

.Lfwd32:
    xor t1, t0, a1
    andi t2, t1, 3
    bne t2, zero, .Lfwd_bytes
.Lfwd32_align:
    andi t1, t0, 3
    beq t1, zero, .Lfwd32_check
    lbu t1, 0(a1)
    sb t1, 0(t0)
    addi t0, t0, 1
    addi a1, a1, 1
    addi a2, a2, -1
    beq a2, zero, .Lcopydone
    beq zero, zero, .Lfwd32_align
.Lfwd32_check:
    li a5, 32
    bltu a2, a5, .Lfwd32_word
.Lfwd32_loop:
    lw t1, 0(a1)
    lw t2, 4(a1)
    lw t3, 8(a1)
    lw t4, 12(a1)
    lw t5, 16(a1)
    lw t6, 20(a1)
    lw a3, 24(a1)
    lw a4, 28(a1)
    sw t1, 0(t0)
    sw t2, 4(t0)
    sw t3, 8(t0)
    sw t4, 12(t0)
    sw t5, 16(t0)
    sw t6, 20(t0)
    sw a3, 24(t0)
    sw a4, 28(t0)
    addi a1, a1, 32
    addi t0, t0, 32
    addi a2, a2, -32
    bgeu a2, a5, .Lfwd32_loop
.Lfwd32_word:
    li a5, 4
    bltu a2, a5, .Lfwd_tail
.Lfwd32_wloop:
    lw t1, 0(a1)
    sw t1, 0(t0)
    addi a1, a1, 4
    addi t0, t0, 4
    addi a2, a2, -4
    bgeu a2, a5, .Lfwd32_wloop
    beq a2, zero, .Lcopydone
.Lfwd_bytes:
    lbu t1, 0(a1)
    sb t1, 0(t0)
    addi t0, t0, 1
    addi a1, a1, 1
    addi a2, a2, -1
    bne a2, zero, .Lfwd_bytes
.Lcopydone:
    ret

.global memset
memset:
    mv t0, a0
    beq a2, zero, .Lsetdone
    li t1, 4
    bltu a2, t1, .Lset_bytes
    andi t1, a1, 0xff
    slli t2, t1, 8
    or t1, t1, t2
    slli t2, t1, 16
    or t1, t1, t2
    li t3, 1
    slli t3, t3, 31
    add t3, t3, t3
    beq t3, zero, .Lset32
    li t4, 8
    bltu a2, t4, .Lset32
    slli t2, t1, 16
    slli t2, t2, 16
    or t1, t1, t2
.Lset64_align:
    andi t2, t0, 7
    beq t2, zero, .Lset64_check
    sb t1, 0(t0)
    addi t0, t0, 1
    addi a2, a2, -1
    beq a2, zero, .Lsetdone
    beq zero, zero, .Lset64_align
.Lset64_check:
    li a5, 64
    bltu a2, a5, .Lset64_word
.Lset64_loop:
    sd t1, 0(t0)
    sd t1, 8(t0)
    sd t1, 16(t0)
    sd t1, 24(t0)
    sd t1, 32(t0)
    sd t1, 40(t0)
    sd t1, 48(t0)
    sd t1, 56(t0)
    addi t0, t0, 64
    addi a2, a2, -64
    bgeu a2, a5, .Lset64_loop
.Lset64_word:
    li a5, 8
    bltu a2, a5, .Lset_tail
.Lset64_wloop:
    sd t1, 0(t0)
    addi t0, t0, 8
    addi a2, a2, -8
    bgeu a2, a5, .Lset64_wloop
.Lset_tail:
    beq a2, zero, .Lsetdone
    beq zero, zero, .Lset_bytes

.Lset32:
.Lset32_align:
    andi t2, t0, 3
    beq t2, zero, .Lset32_check
    sb t1, 0(t0)
    addi t0, t0, 1
    addi a2, a2, -1
    beq a2, zero, .Lsetdone
    beq zero, zero, .Lset32_align
.Lset32_check:
    li a5, 32
    bltu a2, a5, .Lset32_word
.Lset32_loop:
    sw t1, 0(t0)
    sw t1, 4(t0)
    sw t1, 8(t0)
    sw t1, 12(t0)
    sw t1, 16(t0)
    sw t1, 20(t0)
    sw t1, 24(t0)
    sw t1, 28(t0)
    addi t0, t0, 32
    addi a2, a2, -32
    bgeu a2, a5, .Lset32_loop
.Lset32_word:
    li a5, 4
    bltu a2, a5, .Lset_tail
.Lset32_wloop:
    sw t1, 0(t0)
    addi t0, t0, 4
    addi a2, a2, -4
    bgeu a2, a5, .Lset32_wloop
    beq a2, zero, .Lsetdone
.Lset_bytes:
    sb a1, 0(t0)
    addi t0, t0, 1
    addi a2, a2, -1
    bne a2, zero, .Lset_bytes
.Lsetdone:
    ret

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
#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
