// AES-256 and GHASH with the AArch64 AES and PMULL instructions (the
// Cryptographic Extension), for core/crypto/aesgcm. The same five routines
// as runtime/native_aes_x86_64.S:
//   bool dyn_aesgcm_cpu(void)
//   void dyn_aes256_expand(const u8 key[32], u8 keys[240])
//   void dyn_aes256_ctr32(const u8 keys[240], u8 counter[16], u8 *out,
//                         const u8 *in, usize blocks)
//   void dyn_ghash_powers(const u8 h[16], u8 powers[64])
//   void dyn_ghash_clmul(u8 state[16], const u8 powers[64], const u8 *data,
//                        usize blocks)
// dyn_aesgcm_cpu reads ID_AA64ISAR0_EL1 once (Linux emulates the read for
// user programs; bare metal reads it directly) and caches the answer. Every
// Apple processor has the instructions, so macOS and iOS answer yes without
// asking; Windows answers no for now, and aesgcm.dyn computes every block.
// GHASH reverses the bits of each byte (rbit), which turns GCM's reflected
// field elements into ordinary polynomials with x^0 in bit 0, multiplies
// with pmull and pmull2, and reduces with x^128 = x^7 + x^2 + x + 1 (0x87)
// in two carry-less folds. No branch or memory address depends on the key or
// the data. Only v0-v7 and v16-v31 are used: v8-v15 are callee-saved.
.text
#ifdef DYN_MACOS
.global _dyn_aesgcm_cpu
.private_extern _dyn_aesgcm_cpu
_dyn_aesgcm_cpu:
#else
.global dyn_aesgcm_cpu
#ifdef __ELF__
.hidden dyn_aesgcm_cpu
#endif
dyn_aesgcm_cpu:
#endif
#ifdef DYN_MACOS
    mov w0, #1
    ret
#else
#ifdef DYN_WINDOWS
    mov w0, #0
    ret
#else
    adrp x9, .Ldyn_aesgcm_cpu
    ldr w0, [x9, :lo12:.Ldyn_aesgcm_cpu]
    cbnz w0, .Ldyn_aesgcm_known
    // ID_AA64ISAR0_EL1.AES, bits 7-4: 2 means AES and PMULL.
    mrs x10, id_aa64isar0_el1
    lsr x10, x10, #4
    and x10, x10, #15
    mov w0, #2
    cmp x10, #2
    b.lo .Ldyn_aesgcm_store
    mov w0, #1
.Ldyn_aesgcm_store:
    str w0, [x9, :lo12:.Ldyn_aesgcm_cpu]
.Ldyn_aesgcm_known:
    cmp w0, #1
    b.ne .Ldyn_aesgcm_no
    mov w0, #1
    ret
.Ldyn_aesgcm_no:
    mov w0, #0
    ret
#endif
#endif

#ifdef DYN_MACOS
.global _dyn_aes256_expand
.private_extern _dyn_aes256_expand
_dyn_aes256_expand:
#else
.global dyn_aes256_expand
#ifdef __ELF__
.hidden dyn_aes256_expand
#endif
dyn_aes256_expand:
#endif
    // v1: words 8i to 8i + 3, v3: 8i + 4 to 8i + 7, v6 zero, v7 rcon in
    // every word, v31 the table that rotates word 3 and repeats it.
    ldr q1, [x0]
    ldr q3, [x0, #16]
    str q1, [x1]
    str q3, [x1, #16]
    movi v6.2d, #0
    mov w9, #1
    dup v7.4s, w9
    mov x9, #0x0e0d
    movk x9, #0x0c0f, lsl #16
    movk x9, #0x0e0d, lsl #32
    movk x9, #0x0c0f, lsl #48
    mov v31.d[0], x9
    mov v31.d[1], x9
    tbl v2.16b, {v3.16b}, v31.16b
    aese v2.16b, v6.16b
    eor v2.16b, v2.16b, v7.16b
    add v7.4s, v7.4s, v7.4s
    ext v20.16b, v6.16b, v1.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    eor v1.16b, v1.16b, v2.16b
    str q1, [x1, #32]
    dup v2.4s, v1.s[3]
    aese v2.16b, v6.16b
    ext v20.16b, v6.16b, v3.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    eor v3.16b, v3.16b, v2.16b
    str q3, [x1, #48]
    tbl v2.16b, {v3.16b}, v31.16b
    aese v2.16b, v6.16b
    eor v2.16b, v2.16b, v7.16b
    add v7.4s, v7.4s, v7.4s
    ext v20.16b, v6.16b, v1.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    eor v1.16b, v1.16b, v2.16b
    str q1, [x1, #64]
    dup v2.4s, v1.s[3]
    aese v2.16b, v6.16b
    ext v20.16b, v6.16b, v3.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    eor v3.16b, v3.16b, v2.16b
    str q3, [x1, #80]
    tbl v2.16b, {v3.16b}, v31.16b
    aese v2.16b, v6.16b
    eor v2.16b, v2.16b, v7.16b
    add v7.4s, v7.4s, v7.4s
    ext v20.16b, v6.16b, v1.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    eor v1.16b, v1.16b, v2.16b
    str q1, [x1, #96]
    dup v2.4s, v1.s[3]
    aese v2.16b, v6.16b
    ext v20.16b, v6.16b, v3.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    eor v3.16b, v3.16b, v2.16b
    str q3, [x1, #112]
    tbl v2.16b, {v3.16b}, v31.16b
    aese v2.16b, v6.16b
    eor v2.16b, v2.16b, v7.16b
    add v7.4s, v7.4s, v7.4s
    ext v20.16b, v6.16b, v1.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    eor v1.16b, v1.16b, v2.16b
    str q1, [x1, #128]
    dup v2.4s, v1.s[3]
    aese v2.16b, v6.16b
    ext v20.16b, v6.16b, v3.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    eor v3.16b, v3.16b, v2.16b
    str q3, [x1, #144]
    tbl v2.16b, {v3.16b}, v31.16b
    aese v2.16b, v6.16b
    eor v2.16b, v2.16b, v7.16b
    add v7.4s, v7.4s, v7.4s
    ext v20.16b, v6.16b, v1.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    eor v1.16b, v1.16b, v2.16b
    str q1, [x1, #160]
    dup v2.4s, v1.s[3]
    aese v2.16b, v6.16b
    ext v20.16b, v6.16b, v3.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    eor v3.16b, v3.16b, v2.16b
    str q3, [x1, #176]
    tbl v2.16b, {v3.16b}, v31.16b
    aese v2.16b, v6.16b
    eor v2.16b, v2.16b, v7.16b
    add v7.4s, v7.4s, v7.4s
    ext v20.16b, v6.16b, v1.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    eor v1.16b, v1.16b, v2.16b
    str q1, [x1, #192]
    dup v2.4s, v1.s[3]
    aese v2.16b, v6.16b
    ext v20.16b, v6.16b, v3.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v3.16b, v3.16b, v20.16b
    eor v3.16b, v3.16b, v2.16b
    str q3, [x1, #208]
    tbl v2.16b, {v3.16b}, v31.16b
    aese v2.16b, v6.16b
    eor v2.16b, v2.16b, v7.16b
    add v7.4s, v7.4s, v7.4s
    ext v20.16b, v6.16b, v1.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    ext v20.16b, v6.16b, v20.16b, #12
    eor v1.16b, v1.16b, v20.16b
    eor v1.16b, v1.16b, v2.16b
    str q1, [x1, #224]
    movi v1.2d, #0
    movi v2.2d, #0
    movi v3.2d, #0
    movi v20.2d, #0
    ret

#ifdef DYN_MACOS
.global _dyn_aes256_ctr32
.private_extern _dyn_aes256_ctr32
_dyn_aes256_ctr32:
#else
.global dyn_aes256_ctr32
#ifdef __ELF__
.hidden dyn_aes256_ctr32
#endif
dyn_aes256_ctr32:
#endif
    // v16-v30 the round keys, v4 the counter block with each word
    // byte-reversed (the counter is word 3), v5 one in word 3.
    ldr q16, [x0, #0]
    ldr q17, [x0, #16]
    ldr q18, [x0, #32]
    ldr q19, [x0, #48]
    ldr q20, [x0, #64]
    ldr q21, [x0, #80]
    ldr q22, [x0, #96]
    ldr q23, [x0, #112]
    ldr q24, [x0, #128]
    ldr q25, [x0, #144]
    ldr q26, [x0, #160]
    ldr q27, [x0, #176]
    ldr q28, [x0, #192]
    ldr q29, [x0, #208]
    ldr q30, [x0, #224]
    ldr q4, [x1]
    rev32 v4.16b, v4.16b
    movi v5.2d, #0
    mov w9, #1
    mov v5.s[3], w9
.Ldyn_aes_four:
    cmp x4, #4
    b.lo .Ldyn_aes_tail
    rev32 v0.16b, v4.16b
    add v4.4s, v4.4s, v5.4s
    rev32 v1.16b, v4.16b
    add v4.4s, v4.4s, v5.4s
    rev32 v2.16b, v4.16b
    add v4.4s, v4.4s, v5.4s
    rev32 v3.16b, v4.16b
    add v4.4s, v4.4s, v5.4s
    aese v0.16b, v16.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v16.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v16.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v16.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v17.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v17.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v17.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v17.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v18.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v18.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v18.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v18.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v19.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v19.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v19.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v19.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v20.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v20.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v20.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v20.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v21.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v21.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v21.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v21.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v22.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v22.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v22.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v22.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v23.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v23.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v23.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v23.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v24.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v24.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v24.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v24.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v25.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v25.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v25.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v25.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v26.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v26.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v26.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v26.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v27.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v27.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v27.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v27.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v28.16b
    aesmc v0.16b, v0.16b
    aese v1.16b, v28.16b
    aesmc v1.16b, v1.16b
    aese v2.16b, v28.16b
    aesmc v2.16b, v2.16b
    aese v3.16b, v28.16b
    aesmc v3.16b, v3.16b
    aese v0.16b, v29.16b
    eor v0.16b, v0.16b, v30.16b
    aese v1.16b, v29.16b
    eor v1.16b, v1.16b, v30.16b
    aese v2.16b, v29.16b
    eor v2.16b, v2.16b, v30.16b
    aese v3.16b, v29.16b
    eor v3.16b, v3.16b, v30.16b
    ld1 {v6.16b}, [x3], #16
    eor v0.16b, v0.16b, v6.16b
    st1 {v0.16b}, [x2], #16
    ld1 {v6.16b}, [x3], #16
    eor v1.16b, v1.16b, v6.16b
    st1 {v1.16b}, [x2], #16
    ld1 {v6.16b}, [x3], #16
    eor v2.16b, v2.16b, v6.16b
    st1 {v2.16b}, [x2], #16
    ld1 {v6.16b}, [x3], #16
    eor v3.16b, v3.16b, v6.16b
    st1 {v3.16b}, [x2], #16
    sub x4, x4, #4
    b .Ldyn_aes_four
.Ldyn_aes_tail:
    cbz x4, .Ldyn_aes_done
    rev32 v0.16b, v4.16b
    add v4.4s, v4.4s, v5.4s
    aese v0.16b, v16.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v17.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v18.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v19.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v20.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v21.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v22.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v23.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v24.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v25.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v26.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v27.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v28.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v29.16b
    eor v0.16b, v0.16b, v30.16b
    ld1 {v6.16b}, [x3], #16
    eor v0.16b, v0.16b, v6.16b
    st1 {v0.16b}, [x2], #16
    sub x4, x4, #1
    b .Ldyn_aes_tail
.Ldyn_aes_done:
    rev32 v4.16b, v4.16b
    str q4, [x1]
    movi v0.2d, #0
    movi v1.2d, #0
    movi v2.2d, #0
    movi v3.2d, #0
    movi v6.2d, #0
    movi v16.2d, #0
    movi v17.2d, #0
    movi v18.2d, #0
    movi v19.2d, #0
    movi v20.2d, #0
    movi v21.2d, #0
    movi v22.2d, #0
    movi v23.2d, #0
    movi v24.2d, #0
    movi v25.2d, #0
    movi v26.2d, #0
    movi v27.2d, #0
    movi v28.2d, #0
    movi v29.2d, #0
    movi v30.2d, #0
    ret

// v17 (low), v18 (middle), v19 (high) += \x * \h, unreduced, with v20 and
// v21 as scratch.
.macro DYN_GHASH_ACCUMULATE x, h
    pmull v20.1q, \x.1d, \h.1d
    eor v17.16b, v17.16b, v20.16b
    pmull2 v20.1q, \x.2d, \h.2d
    eor v19.16b, v19.16b, v20.16b
    ext v21.16b, \x.16b, \x.16b, #8
    pmull v20.1q, v21.1d, \h.1d
    eor v18.16b, v18.16b, v20.16b
    pmull2 v20.1q, v21.2d, \h.2d
    eor v18.16b, v18.16b, v20.16b
.endm
.macro DYN_GHASH_CLEAR
    movi v17.2d, #0
    movi v18.2d, #0
    movi v19.2d, #0
.endm
// v0 = the sum, reduced: the middle words join low and high, then the top
// word and the next one fold down times 0x87 (v5; v6 is zero).
.macro DYN_GHASH_REDUCE
    ext v20.16b, v6.16b, v18.16b, #8
    eor v17.16b, v17.16b, v20.16b
    ext v20.16b, v18.16b, v6.16b, #8
    eor v19.16b, v19.16b, v20.16b
    pmull2 v20.1q, v19.2d, v5.2d
    ext v21.16b, v6.16b, v20.16b, #8
    eor v17.16b, v17.16b, v21.16b
    ext v21.16b, v20.16b, v6.16b, #8
    eor v19.16b, v19.16b, v21.16b
    pmull v20.1q, v19.1d, v5.1d
    eor v0.16b, v17.16b, v20.16b
.endm
.macro DYN_GHASH_CONSTANTS
    movi v6.2d, #0
    mov x9, #0x87
    mov v5.d[0], x9
    mov v5.d[1], x9
.endm
#ifdef DYN_MACOS
.global _dyn_ghash_powers
.private_extern _dyn_ghash_powers
_dyn_ghash_powers:
#else
.global dyn_ghash_powers
#ifdef __ELF__
.hidden dyn_ghash_powers
#endif
dyn_ghash_powers:
#endif
    DYN_GHASH_CONSTANTS
    ldr q1, [x0]
    rbit v1.16b, v1.16b
    str q1, [x1]
    mov v0.16b, v1.16b
    DYN_GHASH_CLEAR
    DYN_GHASH_ACCUMULATE v0, v1
    DYN_GHASH_REDUCE
    str q0, [x1, #16]
    DYN_GHASH_CLEAR
    DYN_GHASH_ACCUMULATE v0, v1
    DYN_GHASH_REDUCE
    str q0, [x1, #32]
    DYN_GHASH_CLEAR
    DYN_GHASH_ACCUMULATE v0, v1
    DYN_GHASH_REDUCE
    str q0, [x1, #48]
    movi v0.2d, #0
    movi v1.2d, #0
    DYN_GHASH_CLEAR
    movi v20.2d, #0
    movi v21.2d, #0
    ret

#ifdef DYN_MACOS
.global _dyn_ghash_clmul
.private_extern _dyn_ghash_clmul
_dyn_ghash_clmul:
#else
.global dyn_ghash_clmul
#ifdef __ELF__
.hidden dyn_ghash_clmul
#endif
dyn_ghash_clmul:
#endif
    // v0 the state, v1 H, v2 H^2, v3 H^3, v4 H^4 (bit-reversed bytes).
    DYN_GHASH_CONSTANTS
    ldr q0, [x0]
    rbit v0.16b, v0.16b
    ldr q1, [x1]
    ldr q2, [x1, #16]
    ldr q3, [x1, #32]
    ldr q4, [x1, #48]
.Ldyn_ghash_four:
    cmp x3, #4
    b.lo .Ldyn_ghash_tail
    DYN_GHASH_CLEAR
    ld1 {v16.16b}, [x2], #16
    rbit v16.16b, v16.16b
    eor v16.16b, v16.16b, v0.16b
    DYN_GHASH_ACCUMULATE v16, v4
    ld1 {v16.16b}, [x2], #16
    rbit v16.16b, v16.16b
    DYN_GHASH_ACCUMULATE v16, v3
    ld1 {v16.16b}, [x2], #16
    rbit v16.16b, v16.16b
    DYN_GHASH_ACCUMULATE v16, v2
    ld1 {v16.16b}, [x2], #16
    rbit v16.16b, v16.16b
    DYN_GHASH_ACCUMULATE v16, v1
    DYN_GHASH_REDUCE
    sub x3, x3, #4
    b .Ldyn_ghash_four
.Ldyn_ghash_tail:
    cbz x3, .Ldyn_ghash_done
    DYN_GHASH_CLEAR
    ld1 {v16.16b}, [x2], #16
    rbit v16.16b, v16.16b
    eor v16.16b, v16.16b, v0.16b
    DYN_GHASH_ACCUMULATE v16, v1
    DYN_GHASH_REDUCE
    sub x3, x3, #1
    b .Ldyn_ghash_tail
.Ldyn_ghash_done:
    rbit v0.16b, v0.16b
    str q0, [x0]
    movi v0.2d, #0
    movi v1.2d, #0
    movi v2.2d, #0
    movi v3.2d, #0
    movi v4.2d, #0
    movi v16.2d, #0
    movi v20.2d, #0
    movi v21.2d, #0
    DYN_GHASH_CLEAR
    ret

#ifndef DYN_MACOS
#ifndef DYN_WINDOWS
.data
.p2align 2
.Ldyn_aesgcm_cpu:
    .long 0
#endif
#endif
#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
