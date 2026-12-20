// AES-256 and GHASH with the x86 AES-NI and PCLMULQDQ instructions, for
// core/crypto/aesgcm.
//   bool dyn_aesgcm_cpu(void)
//     Whether the CPU has AES-NI, PCLMULQDQ and SSSE3; the first call asks
//     CPUID and later calls read the cached answer.
//   void dyn_aes256_expand(const u8 key[32], u8 keys[240])
//     The 15 round keys of the AES-256 key schedule.
//   void dyn_aes256_ctr32(const u8 keys[240], u8 counter[16], u8 *out,
//                         const u8 *in, usize blocks)
//     out = in XOR E(counter), E(counter + 1), ... for whole blocks; the
//     counter's last four bytes count big-endian, modulo 2^32, as GCM's inc32,
//     and counter is left at the next unused value. out may equal in.
//   void dyn_ghash_powers(const u8 h[16], u8 powers[64])
//     H, H^2, H^3 and H^4 in the byte-reversed form dyn_ghash_clmul reads.
//   void dyn_ghash_clmul(u8 state[16], const u8 powers[64], const u8 *data,
//                        usize blocks)
//     state = (state XOR block) * H for each block, in GCM's bit order; four
//     blocks at a time as state * H^4 + ... + block * H, reduced once.
// Only call the others after dyn_aesgcm_cpu returned true. None has a branch
// or a memory address that depends on the key or the data.
// Products follow Intel's "Carry-Less Multiplication Instruction and its
// Usage for Computing the GCM Mode" (gfmul): byte-reversed operands, four
// carry-less products, the 256-bit sum shifted left one bit for GCM's
// reflected bit order, then reduced modulo x^128 + x^7 + x^2 + x + 1 with
// shifts. Legacy SSE memory operands must be 16-byte aligned, and the
// callers' buffers need not be, so memory is only accessed with movdqu.
// Win64 keeps xmm6-xmm15, rdi and rsi: only volatile general registers are
// used, and the xmm registers above xmm5 are saved there.
#ifdef DYN_MACOS
.global _dyn_aesgcm_cpu
.private_extern _dyn_aesgcm_cpu
.set _dyn_aesgcm_cpu, dyn_aesgcm_cpu
.global _dyn_aes256_expand
.private_extern _dyn_aes256_expand
.set _dyn_aes256_expand, dyn_aes256_expand
.global _dyn_aes256_ctr32
.private_extern _dyn_aes256_ctr32
.set _dyn_aes256_ctr32, dyn_aes256_ctr32
.global _dyn_ghash_powers
.private_extern _dyn_ghash_powers
.set _dyn_ghash_powers, dyn_ghash_powers
.global _dyn_ghash_clmul
.private_extern _dyn_ghash_clmul
.set _dyn_ghash_clmul, dyn_ghash_clmul
#endif
#ifdef __ELF__
.section .text.dyn_aesgcm_cpu,"ax",@progbits
#else
.text
#endif
.global dyn_aesgcm_cpu
#ifdef __ELF__
.hidden dyn_aesgcm_cpu
#endif
dyn_aesgcm_cpu:
    mov .Ldyn_aesgcm_cpu(%rip), %eax
    test %eax, %eax
    jnz .Ldyn_aesgcm_known
    push %rbx
    mov $1, %eax
    xor %ecx, %ecx
    cpuid
    mov $2, %edx
    // ECX bit 25 AES, bit 1 PCLMULQDQ, bit 9 SSSE3 (pshufb).
    and $0x2000202, %ecx
    cmp $0x2000202, %ecx
    jne .Ldyn_aesgcm_store
    mov $1, %edx
.Ldyn_aesgcm_store:
    pop %rbx
    mov %edx, .Ldyn_aesgcm_cpu(%rip)
    mov %edx, %eax
.Ldyn_aesgcm_known:
    cmp $1, %eax
    sete %al
    movzbl %al, %eax
    ret

// Round keys 2i (from xmm1, with rcon) and 2i + 1 (from xmm3).
.macro DYN_AES_EXPAND rcon, even, odd
    aeskeygenassist \rcon, %xmm3, %xmm2
    pshufd $0xff, %xmm2, %xmm2
    movdqa %xmm1, %xmm4
    pslldq $4, %xmm4
    pxor %xmm4, %xmm1
    pslldq $4, %xmm4
    pxor %xmm4, %xmm1
    pslldq $4, %xmm4
    pxor %xmm4, %xmm1
    pxor %xmm2, %xmm1
    movdqu %xmm1, \even(%rdx)
    aeskeygenassist $0x0, %xmm1, %xmm2
    pshufd $0xaa, %xmm2, %xmm2
    movdqa %xmm3, %xmm4
    pslldq $4, %xmm4
    pxor %xmm4, %xmm3
    pslldq $4, %xmm4
    pxor %xmm4, %xmm3
    pslldq $4, %xmm4
    pxor %xmm4, %xmm3
    pxor %xmm2, %xmm3
    movdqu %xmm3, \odd(%rdx)
.endm
#ifdef __ELF__
.section .text.dyn_aes256_expand,"ax",@progbits
#else
.text
#endif
.global dyn_aes256_expand
#ifdef __ELF__
.hidden dyn_aes256_expand
#endif
dyn_aes256_expand:
#ifndef DYN_WINDOWS
    mov %rsi, %rdx
    mov %rdi, %rcx
#endif
    movdqu 0(%rcx), %xmm1
    movdqu 16(%rcx), %xmm3
    movdqu %xmm1, 0(%rdx)
    movdqu %xmm3, 16(%rdx)
    DYN_AES_EXPAND $0x01, 32, 48
    DYN_AES_EXPAND $0x02, 64, 80
    DYN_AES_EXPAND $0x04, 96, 112
    DYN_AES_EXPAND $0x08, 128, 144
    DYN_AES_EXPAND $0x10, 160, 176
    DYN_AES_EXPAND $0x20, 192, 208
    aeskeygenassist $0x40, %xmm3, %xmm2
    pshufd $0xff, %xmm2, %xmm2
    movdqa %xmm1, %xmm4
    pslldq $4, %xmm4
    pxor %xmm4, %xmm1
    pslldq $4, %xmm4
    pxor %xmm4, %xmm1
    pslldq $4, %xmm4
    pxor %xmm4, %xmm1
    pxor %xmm2, %xmm1
    movdqu %xmm1, 224(%rdx)
    pxor %xmm1, %xmm1
    pxor %xmm2, %xmm2
    pxor %xmm3, %xmm3
    pxor %xmm4, %xmm4
    ret

#ifdef __ELF__
.section .text.dyn_aes256_ctr32,"ax",@progbits
#else
.text
#endif
.global dyn_aes256_ctr32
#ifdef __ELF__
.hidden dyn_aes256_ctr32
#endif
// xmm9: the counter block byte-reversed, so its counter is dword 0; xmm10
// the byte reversal, xmm11 one, xmm8 a round key.
dyn_aes256_ctr32:
#ifdef DYN_WINDOWS
    mov 40(%rsp), %rax
    mov %rcx, %r10
    mov %rdx, %r11
    sub $104, %rsp
    movdqu %xmm6, 0(%rsp)
    movdqu %xmm7, 16(%rsp)
    movdqu %xmm8, 32(%rsp)
    movdqu %xmm9, 48(%rsp)
    movdqu %xmm10, 64(%rsp)
    movdqu %xmm11, 80(%rsp)
#else
    mov %r8, %rax
    mov %rdx, %r8
    mov %rcx, %r9
    mov %rdi, %r10
    mov %rsi, %r11
#endif
    movdqu .Ldyn_aes_reverse(%rip), %xmm10
    movdqu .Ldyn_aes_one(%rip), %xmm11
    movdqu 0(%r11), %xmm9
    pshufb %xmm10, %xmm9
    cmp $8, %rax
    jb .Ldyn_aes_tail
.Ldyn_aes_eight:
    movdqa %xmm9, %xmm0
    pshufb %xmm10, %xmm0
    paddd %xmm11, %xmm9
    movdqa %xmm9, %xmm1
    pshufb %xmm10, %xmm1
    paddd %xmm11, %xmm9
    movdqa %xmm9, %xmm2
    pshufb %xmm10, %xmm2
    paddd %xmm11, %xmm9
    movdqa %xmm9, %xmm3
    pshufb %xmm10, %xmm3
    paddd %xmm11, %xmm9
    movdqa %xmm9, %xmm4
    pshufb %xmm10, %xmm4
    paddd %xmm11, %xmm9
    movdqa %xmm9, %xmm5
    pshufb %xmm10, %xmm5
    paddd %xmm11, %xmm9
    movdqa %xmm9, %xmm6
    pshufb %xmm10, %xmm6
    paddd %xmm11, %xmm9
    movdqa %xmm9, %xmm7
    pshufb %xmm10, %xmm7
    paddd %xmm11, %xmm9
    movdqu 0(%r10), %xmm8
    pxor %xmm8, %xmm0
    pxor %xmm8, %xmm1
    pxor %xmm8, %xmm2
    pxor %xmm8, %xmm3
    pxor %xmm8, %xmm4
    pxor %xmm8, %xmm5
    pxor %xmm8, %xmm6
    pxor %xmm8, %xmm7
    movdqu 16(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 32(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 48(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 64(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 80(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 96(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 112(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 128(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 144(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 160(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 176(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 192(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 208(%r10), %xmm8
    aesenc %xmm8, %xmm0
    aesenc %xmm8, %xmm1
    aesenc %xmm8, %xmm2
    aesenc %xmm8, %xmm3
    aesenc %xmm8, %xmm4
    aesenc %xmm8, %xmm5
    aesenc %xmm8, %xmm6
    aesenc %xmm8, %xmm7
    movdqu 224(%r10), %xmm8
    aesenclast %xmm8, %xmm0
    aesenclast %xmm8, %xmm1
    aesenclast %xmm8, %xmm2
    aesenclast %xmm8, %xmm3
    aesenclast %xmm8, %xmm4
    aesenclast %xmm8, %xmm5
    aesenclast %xmm8, %xmm6
    aesenclast %xmm8, %xmm7
    movdqu 0(%r9), %xmm8
    pxor %xmm8, %xmm0
    movdqu %xmm0, 0(%r8)
    movdqu 16(%r9), %xmm8
    pxor %xmm8, %xmm1
    movdqu %xmm1, 16(%r8)
    movdqu 32(%r9), %xmm8
    pxor %xmm8, %xmm2
    movdqu %xmm2, 32(%r8)
    movdqu 48(%r9), %xmm8
    pxor %xmm8, %xmm3
    movdqu %xmm3, 48(%r8)
    movdqu 64(%r9), %xmm8
    pxor %xmm8, %xmm4
    movdqu %xmm4, 64(%r8)
    movdqu 80(%r9), %xmm8
    pxor %xmm8, %xmm5
    movdqu %xmm5, 80(%r8)
    movdqu 96(%r9), %xmm8
    pxor %xmm8, %xmm6
    movdqu %xmm6, 96(%r8)
    movdqu 112(%r9), %xmm8
    pxor %xmm8, %xmm7
    movdqu %xmm7, 112(%r8)
    add $128, %r9
    add $128, %r8
    sub $8, %rax
    cmp $8, %rax
    jae .Ldyn_aes_eight
.Ldyn_aes_tail:
    test %rax, %rax
    jz .Ldyn_aes_done
.Ldyn_aes_block:
    movdqa %xmm9, %xmm0
    pshufb %xmm10, %xmm0
    paddd %xmm11, %xmm9
    movdqu 0(%r10), %xmm8
    pxor %xmm8, %xmm0
    movdqu 16(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 32(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 48(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 64(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 80(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 96(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 112(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 128(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 144(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 160(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 176(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 192(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 208(%r10), %xmm8
    aesenc %xmm8, %xmm0
    movdqu 224(%r10), %xmm8
    aesenclast %xmm8, %xmm0
    movdqu 0(%r9), %xmm8
    pxor %xmm8, %xmm0
    movdqu %xmm0, 0(%r8)
    add $16, %r9
    add $16, %r8
    dec %rax
    jnz .Ldyn_aes_block
.Ldyn_aes_done:
    pshufb %xmm10, %xmm9
    movdqu %xmm9, 0(%r11)
    pxor %xmm0, %xmm0
    pxor %xmm1, %xmm1
    pxor %xmm2, %xmm2
    pxor %xmm3, %xmm3
    pxor %xmm4, %xmm4
    pxor %xmm5, %xmm5
    pxor %xmm6, %xmm6
    pxor %xmm7, %xmm7
    pxor %xmm8, %xmm8
    pxor %xmm9, %xmm9
    pxor %xmm10, %xmm10
    pxor %xmm11, %xmm11
#ifdef DYN_WINDOWS
    movdqu 0(%rsp), %xmm6
    movdqu 16(%rsp), %xmm7
    movdqu 32(%rsp), %xmm8
    movdqu 48(%rsp), %xmm9
    movdqu 64(%rsp), %xmm10
    movdqu 80(%rsp), %xmm11
    add $104, %rsp
#endif
    ret

// xmm3 (low), xmm4 (middle), xmm6 (high) += \x * \h, unreduced; \x is lost.
.macro DYN_GHASH_ACCUMULATE x, h
    movdqa \x, %xmm5
    pclmulqdq $0x00, \h, %xmm5
    pxor %xmm5, %xmm3
    movdqa \x, %xmm5
    pclmulqdq $0x11, \h, %xmm5
    pxor %xmm5, %xmm6
    movdqa \x, %xmm5
    pclmulqdq $0x10, \h, %xmm5
    pxor %xmm5, %xmm4
    pclmulqdq $0x01, \h, \x
    pxor \x, %xmm4
.endm
.macro DYN_GHASH_CLEAR
    pxor %xmm3, %xmm3
    pxor %xmm4, %xmm4
    pxor %xmm6, %xmm6
.endm
// xmm0 = the sum in xmm3, xmm4 and xmm6, shifted and reduced.
.macro DYN_GHASH_REDUCE
    movdqa %xmm4, %xmm5
    pslldq $8, %xmm5
    psrldq $8, %xmm4
    pxor %xmm5, %xmm3
    pxor %xmm4, %xmm6
    movdqa %xmm3, %xmm7
    psrld $31, %xmm7
    movdqa %xmm6, %xmm8
    psrld $31, %xmm8
    pslld $1, %xmm3
    pslld $1, %xmm6
    movdqa %xmm7, %xmm9
    psrldq $12, %xmm9
    pslldq $4, %xmm8
    pslldq $4, %xmm7
    por %xmm7, %xmm3
    por %xmm8, %xmm6
    por %xmm9, %xmm6
    movdqa %xmm3, %xmm7
    pslld $31, %xmm7
    movdqa %xmm3, %xmm8
    pslld $30, %xmm8
    movdqa %xmm3, %xmm9
    pslld $25, %xmm9
    pxor %xmm8, %xmm7
    pxor %xmm9, %xmm7
    movdqa %xmm7, %xmm8
    psrldq $4, %xmm8
    pslldq $12, %xmm7
    pxor %xmm7, %xmm3
    movdqa %xmm3, %xmm2
    psrld $1, %xmm2
    movdqa %xmm3, %xmm4
    psrld $2, %xmm4
    movdqa %xmm3, %xmm5
    psrld $7, %xmm5
    pxor %xmm4, %xmm2
    pxor %xmm5, %xmm2
    pxor %xmm8, %xmm2
    pxor %xmm2, %xmm3
    pxor %xmm3, %xmm6
    movdqa %xmm6, %xmm0
.endm
.macro DYN_GHASH_SAVE
#ifdef DYN_WINDOWS
    sub $120, %rsp
    movdqu %xmm6, 0(%rsp)
    movdqu %xmm7, 16(%rsp)
    movdqu %xmm8, 32(%rsp)
    movdqu %xmm9, 48(%rsp)
    movdqu %xmm10, 64(%rsp)
    movdqu %xmm11, 80(%rsp)
    movdqu %xmm12, 96(%rsp)
#endif
.endm
.macro DYN_GHASH_RESTORE
#ifdef DYN_WINDOWS
    movdqu 0(%rsp), %xmm6
    movdqu 16(%rsp), %xmm7
    movdqu 32(%rsp), %xmm8
    movdqu 48(%rsp), %xmm9
    movdqu 64(%rsp), %xmm10
    movdqu 80(%rsp), %xmm11
    movdqu 96(%rsp), %xmm12
    add $120, %rsp
#endif
.endm

#ifdef __ELF__
.section .text.dyn_ghash_powers,"ax",@progbits
#else
.text
#endif
.global dyn_ghash_powers
#ifdef __ELF__
.hidden dyn_ghash_powers
#endif
dyn_ghash_powers:
#ifdef DYN_WINDOWS
    mov %rcx, %r10
    mov %rdx, %r11
#else
    mov %rdi, %r10
    mov %rsi, %r11
#endif
    DYN_GHASH_SAVE
    movdqu .Ldyn_aes_reverse(%rip), %xmm10
    movdqu 0(%r10), %xmm1
    pshufb %xmm10, %xmm1
    movdqu %xmm1, 0(%r11)
    movdqa %xmm1, %xmm0
    DYN_GHASH_CLEAR
    movdqa %xmm0, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm1
    DYN_GHASH_REDUCE
    movdqu %xmm0, 16(%r11)
    DYN_GHASH_CLEAR
    movdqa %xmm0, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm1
    DYN_GHASH_REDUCE
    movdqu %xmm0, 32(%r11)
    DYN_GHASH_CLEAR
    movdqa %xmm0, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm1
    DYN_GHASH_REDUCE
    movdqu %xmm0, 48(%r11)
    pxor %xmm0, %xmm0
    pxor %xmm1, %xmm1
    pxor %xmm2, %xmm2
    DYN_GHASH_CLEAR
    pxor %xmm5, %xmm5
    pxor %xmm7, %xmm7
    pxor %xmm8, %xmm8
    pxor %xmm9, %xmm9
    pxor %xmm10, %xmm10
    DYN_GHASH_RESTORE
    ret

#ifdef __ELF__
.section .text.dyn_ghash_clmul,"ax",@progbits
#else
.text
#endif
.global dyn_ghash_clmul
#ifdef __ELF__
.hidden dyn_ghash_clmul
#endif
// xmm0 the state, xmm1 H, xmm11 H^2, xmm12 H^3, xmm13 H^4 (byte-reversed),
// xmm10 the byte reversal.
dyn_ghash_clmul:
#ifdef DYN_WINDOWS
    mov %rcx, %r10
    mov %rdx, %r11
#else
    mov %rdi, %r10
    mov %rsi, %r11
    mov %rdx, %r8
    mov %rcx, %r9
#endif
    DYN_GHASH_SAVE
#ifdef DYN_WINDOWS
    sub $24, %rsp
    movdqu %xmm13, 0(%rsp)
#endif
    movdqu .Ldyn_aes_reverse(%rip), %xmm10
    movdqu 0(%r10), %xmm0
    pshufb %xmm10, %xmm0
    movdqu 0(%r11), %xmm1
    movdqu 16(%r11), %xmm11
    movdqu 32(%r11), %xmm12
    movdqu 48(%r11), %xmm13
    cmp $4, %r9
    jb .Ldyn_ghash_tail
.Ldyn_ghash_four:
    DYN_GHASH_CLEAR
    movdqu 0(%r8), %xmm2
    pshufb %xmm10, %xmm2
    pxor %xmm0, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm13
    movdqu 16(%r8), %xmm2
    pshufb %xmm10, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm12
    movdqu 32(%r8), %xmm2
    pshufb %xmm10, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm11
    movdqu 48(%r8), %xmm2
    pshufb %xmm10, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm1
    DYN_GHASH_REDUCE
    add $64, %r8
    sub $4, %r9
    cmp $4, %r9
    jae .Ldyn_ghash_four
.Ldyn_ghash_tail:
    test %r9, %r9
    jz .Ldyn_ghash_done
.Ldyn_ghash_block:
    DYN_GHASH_CLEAR
    movdqu 0(%r8), %xmm2
    pshufb %xmm10, %xmm2
    pxor %xmm0, %xmm2
    DYN_GHASH_ACCUMULATE %xmm2, %xmm1
    DYN_GHASH_REDUCE
    add $16, %r8
    dec %r9
    jnz .Ldyn_ghash_block
.Ldyn_ghash_done:
    pshufb %xmm10, %xmm0
    movdqu %xmm0, 0(%r10)
    pxor %xmm0, %xmm0
    pxor %xmm1, %xmm1
    pxor %xmm2, %xmm2
    DYN_GHASH_CLEAR
    pxor %xmm5, %xmm5
    pxor %xmm7, %xmm7
    pxor %xmm8, %xmm8
    pxor %xmm9, %xmm9
    pxor %xmm10, %xmm10
    pxor %xmm11, %xmm11
    pxor %xmm12, %xmm12
    pxor %xmm13, %xmm13
#ifdef DYN_WINDOWS
    movdqu 0(%rsp), %xmm13
    add $24, %rsp
#endif
    DYN_GHASH_RESTORE
    ret

.data
.p2align 2
.Ldyn_aesgcm_cpu:
    .long 0
#ifdef DYN_MACOS
.section __TEXT,__const
#else
.section .rodata
#endif
.p2align 4
.Ldyn_aes_reverse:
    .quad 0x08090a0b0c0d0e0f, 0x0001020304050607
.Ldyn_aes_one:
    .quad 1, 0
#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
