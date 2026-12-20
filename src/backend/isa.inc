/* Target instruction layer for the native emitter (included by driver.c).

   The IR walker in driver.c is a stack machine over a small register model:
   A is the accumulator and first return register, D carries the second word of
   descriptors, C is the right operand, R10/R11 are scratch value/address
   registers, and SI/DI are copy source/destination. FP addresses the frame;
   pushes and pops use the hardware stack. Each operation below has one
   encoding per target. x86-64 encodings are the original emitter's bytes. */


static const unsigned char x86_jcc[] = {0x84, 0x85, 0x82, 0x83, 0x86, 0x87, 0x8c, 0x8d, 0x8e, 0x8f, 0x81, 0x83};
static const unsigned char x86_setcc[] = {0x94, 0x95, 0x92, 0x93, 0x96, 0x97, 0x9c, 0x9d, 0x9e, 0x9f, 0x91, 0x93};
/* ModRM register field and REX.R/B bit for each model register. */
static const unsigned char x86_code[] = {0, 1, 2, 6, 7, 0, 2, 3};
static const unsigned char x86_extended[] = {0, 0, 0, 0, 0, 1, 1, 1};
/* Hardware numbers of the integer argument registers: SysV RDI, RSI, RDX, RCX,
   R8, R9; Microsoft x64 RCX, RDX, R8, R9. */
static const unsigned char x86_sysv_arguments[] = {7, 6, 2, 1, 8, 9};
static const unsigned char x86_win64_arguments[] = {1, 2, 8, 9};
/* Physical registers reserved by the local interval allocator. */
static int allocation_register(BackendContext *ctx, uint32_t offset) {
  unsigned low = 0, high = ctx->allocator_local_count;
  while (low < high) {
    unsigned mid = low + (high - low) / 2;
    if (ctx->local_offsets[mid] > offset) low = mid + 1;
    else high = mid;
  }
  return low < ctx->allocator_local_count && ctx->local_offsets[low] == offset
      ? ctx->allocator_registers[low] : -1;
}
static unsigned allocation_hardware(BackendContext *ctx, unsigned r) {
  return (ctx->a64 ? 19 : 12) + r;
}
static unsigned allocation_model(BackendContext *ctx, Reg r) {
  return ctx->a64 ? a64_reg[r] : x86_code[r] + 8 * x86_extended[r];
}
static void allocation_move(BackendContext *ctx, unsigned dest, unsigned source) {
  if (dest == source) return;
  if (ctx->a64) { a64_word(ctx, 0xaa0003e0 | source << 16 | dest); return; }
  byte(ctx, 0x48 | (source >= 8) << 2 | (dest >= 8)); byte(ctx, 0x89);
  byte(ctx, 0xc0 | (source & 7) << 3 | (dest & 7));
}
static unsigned x86_argument_register(BackendContext *ctx, int cls) {
  return ctx->win64 ? x86_win64_arguments[cls] : x86_sysv_arguments[cls];
}
/* ModRM (+SIB) and displacement for [base + displacement] with base RSP or
   RBP: no displacement, 8 bits or 32 bits, whichever is shortest. */
static void x86_address(BackendContext *ctx, unsigned reg, unsigned base, uint32_t displacement) {
  int32_t value = (int32_t)displacement;
  unsigned mode = value == 0 && base != 5 ? 0x00 : value >= -128 && value <= 127 ? 0x40 : 0x80;
  byte(ctx, mode | (reg & 7) << 3 | base);
  if (base == 4) byte(ctx, 0x24);
  if (mode == 0x40) byte(ctx, (uint8_t)value);
  else if (mode == 0x80) word(ctx, displacement);
}
/* REX.W opcode with a hardware register and [base + displacement] (base RSP or RBP). */
static void x86_memory(BackendContext *ctx, unsigned opcode, unsigned reg, unsigned base, uint32_t displacement) {
  byte(ctx, 0x48 | (reg >= 8) << 2); byte(ctx, opcode);
  x86_address(ctx, reg, base, displacement);
}
/* RSP += value (negative to reserve), in the shortest form. */
static void x86_stack_adjust(BackendContext *ctx, int64_t value) {
  bool add = value >= 0;
  uint64_t amount = add ? (uint64_t)value : (uint64_t)-value;
  if (!amount) return;
  if (amount < 128) { CODE(0x48, 0x83, add ? 0xc4 : 0xec); byte(ctx, (uint8_t)amount); return; }
  CODE(0x48, 0x81, add ? 0xc4 : 0xec); word(ctx, (uint32_t)amount);
}
/* Allocate total bytes below RSP on Unix x86-64, probing every 4096-byte page
   after decrementing RSP (no red-zone access) when total >= 4096. */
static void x86_unix_stack_alloc(BackendContext *ctx, uint64_t total) {
  if (!total) return;
  if (!unix_stack_hardening(ctx) || total < 4096) {
    x86_stack_adjust(ctx, -(int64_t)total);
    return;
  }
  uint64_t pages = total & ~(uint64_t)4095, rem = total & 4095u;
  if (total <= 16384) {
    for (uint64_t p = 0; p < pages; p += 4096) {
      CODE(0x48, 0x81, 0xec); word(ctx, 4096);      /* subq $4096, %rsp */
      CODE(0x48, 0x83, 0x0c, 0x24, 0x00);           /* orq $0, (%rsp) */
    }
  } else {
    CODE(0x49, 0x89, 0xe3);                         /* movq %rsp, %r11 */
    CODE(0x49, 0x81, 0xeb); word(ctx, (uint32_t)pages); /* subq $pages, %r11 */
    CODE(0x48, 0x81, 0xec); word(ctx, 4096);        /* subq $4096, %rsp (7B) */
    CODE(0x48, 0x83, 0x0c, 0x24, 0x00);             /* orq $0, (%rsp) (5B) */
    CODE(0x4c, 0x39, 0xdc);                         /* cmpq %r11, %rsp (3B) */
    CODE(0x75, 0xef);                               /* jne -17 (2B) */
  }
  if (rem) {
    x86_stack_adjust(ctx, -(int64_t)rem);
    CODE(0x48, 0x83, 0x0c, 0x24, 0x00);             /* orq $0, (%rsp) */
  }
}
/* Allocate total bytes below SP on Unix AArch64, probing every 4096-byte page
   after decrementing SP when total >= 4096. */
static void a64_unix_stack_alloc(BackendContext *ctx, uint64_t total) {
  if (!total) return;
  if (!unix_stack_hardening(ctx) || total < 4096) {
    a64_sp_adjust(ctx, -(int64_t)total);
    return;
  }
  uint64_t pages = total & ~(uint64_t)4095, rem = total & 4095u;
  if (total <= 16384) {
    for (uint64_t p = 0; p < pages; p += 4096) {
      a64_word(ctx, 0xd14007ffu);                   /* sub sp, sp, #4096 */
      a64_word(ctx, 0xf90003ffu);                   /* str xzr, [sp] */
    }
  } else {
    a64_immediate(ctx, A64_SCRATCH, pages);
    a64_word(ctx, 0x910003f1u);                     /* mov x17, sp */
    a64_word(ctx, 0xcb100231u);                     /* sub x17, x17, x16 */
    a64_word(ctx, 0xd14007ffu);                     /* sub sp, sp, #4096 */
    a64_word(ctx, 0xf90003ffu);                     /* str xzr, [sp] */
    a64_word(ctx, 0xeb3163ffu);                     /* cmp sp, x17 */
    a64_word(ctx, 0x54ffffa1u);                     /* b.ne -12 */
  }
  if (rem) {
    a64_sp_adjust(ctx, -(int64_t)rem);
    a64_word(ctx, 0xf90003ffu);                     /* str xzr, [sp] */
  }
}
/* Store the ABI stack guard at [FP - 8] and scrub the scratch register. */
static void canary_emit_prologue(BackendContext *ctx) {
  if (ctx->rv64) { rv_canary_prologue(ctx); return; }
  if (ctx->a64) {
    unsigned sym = runtime_symbol(ctx, RUNTIME_STACK_CHK_GUARD);
    relocate(ctx, sym, R_AARCH64_ADR_GOT_PAGE, 0); a64_word(ctx, 0x90000000u | A64_SCRATCH);
    relocate(ctx, sym, R_AARCH64_LD64_GOT_LO12_NC, 0); a64_word(ctx, 0xf9400000u | A64_SCRATCH << 5 | A64_SCRATCH);
    a64_word(ctx, 0xf9400000u | A64_SCRATCH << 5 | A64_SCRATCH); /* ldr x16, [x16] */
    a64_frame_raw(ctx, A64_STR, A64_SCRATCH, 0u - 8);            /* stur x16, [x29, #-8] */
    a64_word(ctx, 0xd2800000u | A64_SCRATCH);                    /* mov x16, #0 */
    return;
  }
  if (ctx->darwin) {
    unsigned sym = runtime_symbol(ctx, RUNTIME_STACK_CHK_GUARD);
    CODE(0x4c, 0x8b, 0x1d); relocate(ctx, sym, R_X86_64_GOTPCREL, -4); word(ctx, 0); /* mov __stack_chk_guard@GOTPCREL(%rip), %r11 */
    CODE(0x4d, 0x8b, 0x1b);                                       /* mov (%r11), %r11 */
  } else {
    CODE(0x64, 0x4c, 0x8b, 0x1c, 0x25, 0x28, 0x00, 0x00, 0x00);   /* mov %fs:0x28, %r11 */
  }
  CODE(0x4c, 0x89, 0x5d, 0xf8);                                   /* mov %r11, -8(%rbp) */
  CODE(0x45, 0x31, 0xdb);                                         /* xor %r11d, %r11d */
}
/* Verify [FP - 8] against the ABI stack guard without clobbering return regs;
   returns a forward branch patch offset for isa_patch to the cold fail stub. */
static size_t canary_emit_check(BackendContext *ctx) {
  if (ctx->rv64) return rv_canary_check(ctx);
  if (ctx->a64) {
    a64_frame_raw(ctx, A64_LDR, A64_SCRATCH, 0u - 8);            /* ldur x16, [x29, #-8] */
    unsigned sym = runtime_symbol(ctx, RUNTIME_STACK_CHK_GUARD);
    relocate(ctx, sym, R_AARCH64_ADR_GOT_PAGE, 0); a64_word(ctx, 0x90000000u | A64_SCRATCH2);
    relocate(ctx, sym, R_AARCH64_LD64_GOT_LO12_NC, 0); a64_word(ctx, 0xf9400000u | A64_SCRATCH2 << 5 | A64_SCRATCH2);
    a64_word(ctx, 0xf9400000u | A64_SCRATCH2 << 5 | A64_SCRATCH2); /* ldr x17, [x17] */
    a64_word(ctx, 0xeb110210u);                                    /* subs x16, x16, x17 */
    a64_word(ctx, 0xd2800011u);                                    /* mov x17, #0 (flags intact) */
    return a64_branch(ctx, CC_NE);
  }
  if (ctx->darwin) {
    unsigned sym = runtime_symbol(ctx, RUNTIME_STACK_CHK_GUARD);
    CODE(0x4c, 0x8b, 0x1d); relocate(ctx, sym, R_X86_64_GOTPCREL, -4); word(ctx, 0); /* mov __stack_chk_guard@GOTPCREL(%rip), %r11 */
    CODE(0x4d, 0x8b, 0x1b);                                       /* mov (%r11), %r11 */
    CODE(0x4c, 0x33, 0x5d, 0xf8);                                 /* xor -8(%rbp), %r11 */
  } else {
    CODE(0x4c, 0x8b, 0x5d, 0xf8);                                 /* mov -8(%rbp), %r11 */
    CODE(0x64, 0x4c, 0x33, 0x1c, 0x25, 0x28, 0x00, 0x00, 0x00);   /* xor %fs:0x28, %r11 */
  }
  CODE(0x0f, 0x85);                                               /* jne rel32 */
  size_t at = ctx->text.n; word(ctx, 0);
  return at;
}


/* reg <- [FP + offset], 64-bit. */
static void isa_load(BackendContext *ctx, Reg r, uint32_t offset) {
  if (ctx->t32) { t32_load(ctx, r, offset); return; }
  if (ctx->rv32) { r32_load(ctx, r, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,false,rv_reg[r],8,(int32_t)offset,3,false); return; }
  int assigned = allocation_register(ctx, offset);
  if (assigned >= 0) { allocation_move(ctx, allocation_model(ctx, r), allocation_hardware(ctx, (unsigned)assigned)); return; }
  if (ctx->a64) { a64_frame(ctx, A64_LDR, r, offset); return; }
  byte(ctx, x86_extended[r] ? 0x4c : 0x48); byte(ctx, 0x8b); x86_address(ctx, x86_code[r], 5, offset);
}
/* [FP + offset] <- reg, 64-bit. */
static void isa_store(BackendContext *ctx, Reg r, uint32_t offset) {
  if (ctx->t32) { t32_store(ctx, r, offset); return; }
  if (ctx->rv32) { r32_store(ctx, r, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,true,rv_reg[r],8,(int32_t)offset,3,false); return; }
  int assigned = allocation_register(ctx, offset);
  if (assigned >= 0) { allocation_move(ctx, allocation_hardware(ctx, (unsigned)assigned), allocation_model(ctx, r)); return; }
  if (ctx->a64) { a64_frame(ctx, A64_STR, r, offset); return; }
  byte(ctx, x86_extended[r] ? 0x4c : 0x48); byte(ctx, 0x89); x86_address(ctx, x86_code[r], 5, offset);
}
/* reg <- FP + offset. */
static void isa_lea(BackendContext *ctx, Reg r, uint32_t offset) {
  if (ctx->t32) { t32_lea(ctx, r, offset); return; }
  if (ctx->rv32) { r32_lea(ctx, r, offset); return; }
  if (ctx->rv64) { rv_address(ctx,rv_reg[r],8,(int32_t)offset); return; }
  if (allocation_register(ctx, offset) >= 0) { ctx->text.failed = true; return; }
  if (ctx->a64) { a64_frame(ctx, A64_ADD, r, offset); return; }
  byte(ctx, x86_extended[r] ? 0x4c : 0x48); byte(ctx, 0x8d); x86_address(ctx, x86_code[r], 5, offset);
}
static void isa_immediate(BackendContext *ctx, Reg r, uint64_t n) {
  if (ctx->t32) { t32_immediate(ctx, r, n); return; }
  if (ctx->rv32) { r32_immediate(ctx, r, n); return; }
  if (ctx->rv64) { rv_imm(ctx,rv_reg[r],n); return; }
  if (ctx->a64) { a64_immediate(ctx, a64_reg[r], n); return; }
  /* Shortest flag-preserving move: zero-extending 32-bit, sign-extending
     32-bit, then the full 64-bit form. */
  if (n <= UINT32_MAX) {
    if (x86_extended[r]) byte(ctx, 0x41);
    byte(ctx, 0xb8 + x86_code[r]); word(ctx, (uint32_t)n);
    return;
  }
  if ((int64_t)n >= INT32_MIN && (int64_t)n <= INT32_MAX) {
    byte(ctx, x86_extended[r] ? 0x49 : 0x48); byte(ctx, 0xc7); byte(ctx, 0xc0 | x86_code[r]); word(ctx, (uint32_t)n);
    return;
  }
  byte(ctx, x86_extended[r] ? 0x49 : 0x48); byte(ctx, 0xb8 + x86_code[r]); immediate(ctx, n);
}
static void isa_zero(BackendContext *ctx, Reg r) {
  if (ctx->t32) { t32_immediate(ctx, r, 0); return; }
  if (ctx->rv32) { r32_zero(ctx, r); return; }
  if (ctx->rv64) { rv_imm(ctx,rv_reg[r],0); return; }
  if (ctx->a64) { a64_immediate(ctx, a64_reg[r], 0); return; }
  byte(ctx, 0x31); byte(ctx, 0xc0 | x86_code[r] << 3 | x86_code[r]);
}
static void isa_move(BackendContext *ctx, Reg to, Reg from) {
  if (ctx->t32) { t32_move(ctx, to, from); return; }
  if (ctx->rv32) { r32_move(ctx, to, from); return; }
  if (ctx->rv64) { rv_move(ctx,rv_reg[to],rv_reg[from]); return; }
  if (ctx->a64) { a64_word(ctx, 0xaa0003e0 | a64_reg[from] << 16 | a64_reg[to]); return; }
  byte(ctx, 0x48 | x86_extended[from] << 2 | x86_extended[to]); byte(ctx, 0x89);
  byte(ctx, 0xc0 | x86_code[from] << 3 | x86_code[to]);
}
static void isa_push(BackendContext *ctx, Reg r) {
  if (ctx->t32) { t32_push(ctx, r); return; }
  if (ctx->rv32) { r32_push(ctx, r); return; }
  if (ctx->rv64) { rv_push(ctx,r); return; }
  ++ctx->stack_slots;
  if (ctx->a64) { a64_word(ctx, 0xf81f0fe0 | a64_reg[r]); return; } /* str x, [sp, #-16]! */
  if (x86_extended[r]) byte(ctx, 0x41);
  byte(ctx, 0x50 + x86_code[r]);
}
static void isa_pop(BackendContext *ctx, Reg r) {
  if (ctx->t32) { t32_pop(ctx, r); return; }
  if (ctx->rv32) { r32_pop(ctx, r); return; }
  if (ctx->rv64) { rv_pop(ctx,r); return; }
  --ctx->stack_slots;
  if (ctx->a64) { a64_word(ctx, 0xf84107e0 | a64_reg[r]); return; } /* ldr x, [sp], #16 */
  if (x86_extended[r]) byte(ctx, 0x41);
  byte(ctx, 0x58 + x86_code[r]);
}
/* reg <- the value `slot` pushes below the top, x86-64 short displacement form. */
static void isa_peek_short(BackendContext *ctx, Reg r, unsigned slot) {
  if (ctx->t32) { t32_peek(ctx, r, slot); return; }
  if (ctx->rv32) { r32_peek(ctx, r, slot); return; }
  if (ctx->rv64) { rv_memory(ctx,false,rv_reg[r],2,(uint64_t)slot*16,3,false); return; }
  if (ctx->a64) { a64_sp_offset(ctx, A64_LDR, a64_reg[r], slot * 16); return; }
  byte(ctx, x86_extended[r] ? 0x4c : 0x48); byte(ctx, 0x8b);
  if (!slot) { byte(ctx, 0x04 | x86_code[r] << 3); byte(ctx, 0x24); return; }
  byte(ctx, 0x44 | x86_code[r] << 3); byte(ctx, 0x24); byte(ctx, slot * 8);
}
/* reg <- the 64-bit value pushed `slot` pushes before the top (slot 0 is the top). */
static void isa_peek(BackendContext *ctx, Reg r, unsigned slot) {
  if (ctx->t32) { t32_peek(ctx, r, slot); return; }
  if (ctx->rv32) { r32_peek(ctx, r, slot); return; }
  if (ctx->rv64) { rv_memory(ctx,false,rv_reg[r],2,(uint64_t)slot*16,3,false); return; }
  if (ctx->a64) { a64_sp_offset(ctx, A64_LDR, a64_reg[r], slot * 16); return; }
  byte(ctx, x86_extended[r] ? 0x4c : 0x48); byte(ctx, 0x8b); x86_address(ctx, x86_code[r], 4, slot * 8);
}
/* Forget `count` pushed values without loading them. */
static void isa_drop(BackendContext *ctx, unsigned count) {
  if (ctx->t32) { t32_drop(ctx, count); return; }
  if (ctx->rv32) { r32_drop(ctx, count); return; }
  if (ctx->rv64) { ctx->stack_slots-=count; rv_address(ctx,2,2,(uint64_t)count*16); return; }
  ctx->stack_slots -= count;
  if (!count) return;
  if (ctx->a64) { a64_sp_adjust(ctx, (int64_t)count * 16); return; }
  x86_stack_adjust(ctx, (int64_t)count * 8);
}
/* Branches: a forward branch slot is patched once its destination is known. */
static size_t isa_branch(BackendContext *ctx, int condition) {
  if (ctx->t32) return t32_branch(ctx, condition);
  if (ctx->rv32) return r32_branch(ctx, condition);
  if (ctx->rv64) { return rv_branch(ctx,condition); }
  if (ctx->a64) return a64_branch(ctx, condition);
  if (condition >= 0) { byte(ctx, 0x0f); byte(ctx, x86_jcc[condition]); } else byte(ctx, 0xe9);
  size_t at = ctx->text.n; word(ctx, 0); return at;
}
static void isa_patch(BackendContext *ctx, size_t at, size_t destination) {
  if (ctx->t32) { t32_patch(ctx,at,destination); return; }
  if (ctx->rv64 || ctx->rv32) { rv_patch(ctx,at,destination); return; }
  if (ctx->a64) { a64_patch(ctx, at, destination); return; }
  patch_word(ctx, at, (uint32_t)(destination - (at + 4)));
}
static void isa_jump_back(BackendContext *ctx, size_t destination) {
  if (ctx->t32) { t32_patch(ctx,t32_jump(ctx),destination); return; }
  if (ctx->rv64 || ctx->rv32) { size_t at=rv_branch(ctx,-1);rv_patch(ctx,at,destination); return; }
  isa_patch(ctx, isa_branch(ctx, -1), destination);
}
/* Compare A with zero, C, an immediate, or a frame slot; flags feed a branch. */
static void isa_test(BackendContext *ctx, Reg r) {
  if (ctx->t32) { t32_test(ctx, r); return; }
  if (ctx->rv32) { r32_test(ctx, r); return; }
  if (ctx->rv64) { rv_compare(ctx,rv_reg[r],0); return; }
  if (ctx->a64) { a64_word(ctx, 0xf100001f | a64_reg[r] << 5); return; } /* cmp x, #0 */
  byte(ctx, 0x48 | x86_extended[r] << 2 | x86_extended[r]); byte(ctx, 0x85); byte(ctx, 0xc0 | x86_code[r] << 3 | x86_code[r]);
}
static void isa_compare(BackendContext *ctx, Reg left, Reg right) {
  if (ctx->t32) { t32_compare(ctx, left, right); return; }
  if (ctx->rv32) { r32_compare(ctx, left, right); return; }
  if (ctx->rv64) { rv_compare(ctx,rv_reg[left],rv_reg[right]); return; }
  if (ctx->a64) { a64_word(ctx, 0xeb00001f | a64_reg[right] << 16 | a64_reg[left] << 5); return; }
  byte(ctx, 0x48 | x86_extended[right] << 2 | x86_extended[left]); byte(ctx, 0x39);
  byte(ctx, 0xc0 | x86_code[right] << 3 | x86_code[left]);
}
static void isa_compare_frame(BackendContext *ctx, uint32_t offset) {
  if (ctx->t32) { t32_compare_frame(ctx, offset); return; }
  if (ctx->rv32) { r32_compare_frame(ctx, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,false,6,8,(int32_t)offset,3,false);rv_compare(ctx,10,6); return; }
  int assigned = allocation_register(ctx, offset);
  if (assigned >= 0) {
    unsigned reg = allocation_hardware(ctx, (unsigned)assigned);
    if (ctx->a64) a64_word(ctx, 0xeb00001f | reg << 16);
    else { CODE(0x4c, 0x39); byte(ctx, 0xc0 | (reg & 7) << 3); }
    return;
  }
  if (ctx->a64) { a64_frame(ctx, A64_LDR, R_C, offset); a64_word(ctx, 0xeb00001f | a64_reg[R_C] << 16 | a64_reg[R_A] << 5); return; }
  CODE(0x48, 0x3b, 0x85); word(ctx, offset);
}
static void isa_set(BackendContext *ctx, Cond condition) {
  if (ctx->t32) { t32_set(ctx, condition); return; }
  if (ctx->rv32) { r32_set(ctx, condition); return; }
  if (ctx->rv64) { rv_set(ctx,condition); return; }
  if (ctx->a64) { a64_word(ctx, 0x9a9f07e0 | (unsigned)(a64_cond[condition] ^ 1) << 12); return; } /* cset x0 */
  CODE(0x0f); byte(ctx, x86_setcc[condition]); CODE(0xc0, 0x0f, 0xb6, 0xc0);
}
static void isa_trap(BackendContext *ctx) {
  if (ctx->t32) { t32_trap(ctx); return; }
  if (ctx->rv64 || ctx->rv32) { word(ctx,0x00100073); return; }
  if (ctx->a64) { a64_word(ctx, 0xd4200000); return; } /* brk #0 */
  CODE(0x0f, 0x0b);
}
/* Relocated references. x86-64 uses RIP-relative forms; AArch64 uses adrp pairs. */
static void isa_call_symbol(BackendContext *ctx, unsigned symbol) {
  if (ctx->holding) ctx->text.failed = true; /* R9 would not survive the call */
  if (ctx->t32) { t32_call(ctx,symbol); return; }
  if (ctx->rv64 || ctx->rv32) { rv_call(ctx,symbol); return; }
  if (ctx->a64) { relocate(ctx, symbol, R_AARCH64_CALL26, 0); a64_word(ctx, 0x94000000); return; }
  /* Microsoft x64 callers reserve a 32-byte home area just above the return
     address; stack arguments already pushed then sit at [RSP + 32]. */
  if (ctx->win64) CODE(0x48, 0x83, 0xec, 32);
  byte(ctx, 0xe8); relocate(ctx, symbol, R_X86_64_PLT32, -4); word(ctx, 0);
  if (ctx->win64) CODE(0x48, 0x83, 0xc4, 32);
}
/* Check before any stack store. Only caller-saved scratch is changed on the
   success path; argument registers and synthesized comparison flags survive. */
static void bare_stack_check(BackendContext *ctx, uint32_t bytes) {
  if (!ctx->bare_stack_checks || !bytes) return;
  /* The limit is the word dyn_stack_limit: the program's own global when it
     names one (core/embedded/stack), else the weak default the object
     defines, which a start file may replace. */
  unsigned symbol;
  if (ctx->stack_limit_global && ctx->global_symbols[ctx->stack_limit_global - 1])
    symbol = ctx->global_symbols[ctx->stack_limit_global - 1];
  else {
    if (!ctx->runtime_index[RUNTIME_STACK_LIMIT])
      ctx->runtime_index[RUNTIME_STACK_LIMIT] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
    symbol = ctx->runtime_index[RUNTIME_STACK_LIMIT];
  }
  if (ctx->t32) {
    /* r12 <- dyn_stack_limit + bytes; cmp sp, r12. Only r12: the check
       runs before the prologue saves anything, so a callee-saved register
       such as r10 must not be touched. A large size is added in pieces, each
       an 8-bit value at a shift (a modified immediate), the low 12 bits
       last. */
    t32_symbol(ctx,T32_T2,symbol,0);
    t32_mem(ctx,T32_LDR,T32_T2,T32_T2,0);
    uint32_t rest = bytes;
    while (rest > 4095) {
      unsigned top = 31 - (unsigned)__builtin_clz(rest), shift = top >= 7 ? top - 7 : 0;
      uint32_t piece = rest & (UINT32_C(0xff) << shift);
      t32_dpi(ctx,T32_ADD,false,T32_T2,T32_T2,(unsigned)t32_modimm(piece));
      rest -= piece;
    }
    if (rest) t32_add_imm(ctx,T32_T2,T32_T2,rest);
    t32_dp(ctx,T32_SUB,true,15,T32_SP,T32_T2,0,0);
    size_t enough = t32_skip(ctx,T32_HS);
    runtime_call(ctx,RUNTIME_STACK_OVERFLOW);
    t16(ctx,0xDE00); /* UDF if a fatal handler unexpectedly returns. */
    t32_land(ctx,enough);
    return;
  }
  if (ctx->a64) {
    /* aarch64-none: x16 <- dyn_stack_limit + bytes; cmp sp, x16. x16 and
       x17 are the intra-procedure-call scratch registers, free here. */
    relocate(ctx, symbol, R_AARCH64_ADR_PREL_PG_HI21, 0); a64_word(ctx, 0x90000000u | A64_SCRATCH);
    relocate(ctx, symbol, R_AARCH64_ADD_ABS_LO12_NC, 0); a64_word(ctx, 0x91000000u | A64_SCRATCH << 5 | A64_SCRATCH);
    a64_word(ctx, 0xf9400000u | A64_SCRATCH << 5 | A64_SCRATCH); /* ldr x16, [x16] */
    if (bytes < 4096) a64_word(ctx, 0x91000000u | bytes << 10 | A64_SCRATCH << 5 | A64_SCRATCH);
    else {
      a64_immediate(ctx, A64_SCRATCH2, bytes);
      a64_word(ctx, 0x8b000000u | A64_SCRATCH2 << 16 | A64_SCRATCH << 5 | A64_SCRATCH); /* add x16, x16, x17 */
    }
    a64_word(ctx, 0xeb2063ffu | A64_SCRATCH << 16); /* cmp sp, x16 */
    size_t skip = ctx->text.n;
    a64_word(ctx, 0x54000002u); /* b.hs past the call and the trap */
    runtime_call(ctx, RUNTIME_STACK_OVERFLOW);
    a64_word(ctx, 0xd4200000u); /* brk #0 if the handler returns */
    uint32_t distance = (uint32_t)((ctx->text.n - skip) / 4);
    uint32_t branch = 0x54000002u | distance << 5;
    for (unsigned k = 0; k < 4; ++k) ctx->text.data[skip + k] = (unsigned char)(branch >> (8 * k));
    return;
  }
  if (!ctx->rv64 && !ctx->rv32 && !ctx->a64) {
    /* x86_64-none, in the prologue only (no flags are live there):
       mov r11, [rip + dyn_stack_limit]; add r11, bytes; cmp rsp, r11; jae ok. */
    CODE(0x4c, 0x8b, 0x1d); relocate(ctx, symbol, R_X86_64_PC32, -4); word(ctx, 0);
    CODE(0x49, 0x81, 0xc3); word(ctx, bytes);
    CODE(0x4c, 0x39, 0xdc);
    CODE(0x73, 0x00);
    size_t skip = ctx->text.n;
    runtime_call(ctx, RUNTIME_STACK_OVERFLOW);
    CODE(0x0f, 0x0b); /* ud2 if the handler returns */
    if (ctx->text.n - skip > 127) { ctx->text.failed = true; return; }
    ctx->text.data[skip - 1] = (unsigned char)(ctx->text.n - skip);
    return;
  }
  /* t1 <- dyn_stack_limit + bytes: auipc and a load through the anchor. */
  if (ctx->rv_anchor_count >= MAX_NODES) { ctx->text.failed = true; return; }
  unsigned anchor = ctx->rv_anchor_count++; ctx->rv_anchors[anchor] = (uint32_t)ctx->text.n;
  relocate(ctx, symbol, 23, 0); word(ctx, 6 << 7 | 0x17);            /* auipc t1, %pcrel_hi */
  relocate(ctx, 0x80000000u | anchor, 24, 0); rv_i(ctx, 3, 6, 6, 0, ctx->rv32 ? 2 : 3); /* lw/ld t1, %pcrel_lo(t1) */
  if (bytes < 2048) rv_i(ctx, 0x13, 6, 6, bytes, 0);
  else { rv_imm(ctx, 7, bytes); rv_r(ctx, 0x33, 6, 6, 7, 0, 0); }
  rv_b(ctx,2,6,7,16); /* bgeu sp,t1 past call and trap */
  runtime_call(ctx,RUNTIME_STACK_OVERFLOW);
  word(ctx,0x00100073); /* ebreak */
}
/* reg <- address of .rodata + offset. */
/* reg <- address of a local symbol plus offset, PC-relative with no GOT. */
static void isa_local_address(BackendContext *ctx, Reg r, unsigned symbol, size_t offset) {
  if (ctx->t32) { t32_local_address(ctx, r, symbol, offset); return; }
  if (ctx->rv32) { r32_local_address(ctx, r, symbol, offset); return; }
  if (ctx->rv64) { rv_symbol(ctx,rv_reg[r],symbol,(int64_t)offset,false); return; }
  if (ctx->a64) {
    if (ctx->winarm64) {
      relocate(ctx,symbol,R_AARCH64_ADR_PREL_PG_HI21,0); a64_word(ctx,0x90000000|a64_reg[r]);
      relocate(ctx,symbol,R_AARCH64_ADD_ABS_LO12_NC,0); a64_word(ctx,0x91000000|a64_reg[r]<<5|a64_reg[r]);
      if (offset) { a64_immediate(ctx,A64_SCRATCH,offset); a64_word(ctx,0x8b000000|A64_SCRATCH<<16|a64_reg[r]<<5|a64_reg[r]); }
      return;
    }
    relocate(ctx, symbol, R_AARCH64_ADR_PREL_PG_HI21, (int64_t)offset); a64_word(ctx, 0x90000000 | a64_reg[r]);
    relocate(ctx, symbol, R_AARCH64_ADD_ABS_LO12_NC, (int64_t)offset); a64_word(ctx, 0x91000000 | a64_reg[r] << 5 | a64_reg[r]);
    return;
  }
  byte(ctx, x86_extended[r] ? 0x4c : 0x48); byte(ctx, 0x8d); byte(ctx, 0x05 | x86_code[r] << 3);
  relocate(ctx, symbol, R_X86_64_PC32, (int64_t)offset - 4); word(ctx, 0);
}
static void isa_rodata_address(BackendContext *ctx, Reg r, size_t offset) {
  isa_local_address(ctx, r, 1, offset);
}
/* reg <- address of a symbol through the GOT, so interposed definitions win. */
static void isa_symbol_address(BackendContext *ctx, Reg r, unsigned symbol) {
  if (ctx->t32) { t32_symbol_address(ctx, r, symbol); return; }
  if (ctx->rv32) { r32_symbol_address(ctx, r, symbol); return; }
  if (ctx->rv64) { rv_symbol(ctx,rv_reg[r],symbol,0,true); return; }
  if (ctx->a64) {
    if (ctx->winarm64) {
      relocate(ctx,symbol,R_AARCH64_ADR_PREL_PG_HI21,0); a64_word(ctx,0x90000000|a64_reg[r]);
      relocate(ctx,symbol,R_AARCH64_ADD_ABS_LO12_NC,0); a64_word(ctx,0x91000000|a64_reg[r]<<5|a64_reg[r]);
      return;
    }
    relocate(ctx, symbol, R_AARCH64_ADR_GOT_PAGE, 0); a64_word(ctx, 0x90000000 | a64_reg[r]);
    relocate(ctx, symbol, R_AARCH64_LD64_GOT_LO12_NC, 0); a64_word(ctx, 0xf9400000 | a64_reg[r] << 5 | a64_reg[r]);
    return;
  }
  /* COFF has no GOT: Dyn and its runtime link statically, so use the address directly. */
  byte(ctx, x86_extended[r] ? 0x4c : 0x48); byte(ctx, ctx->win64 ? 0x8d : 0x8b); byte(ctx, 0x05 | x86_code[r] << 3);
  relocate(ctx, symbol, ctx->win64 ? R_X86_64_PC32 : R_X86_64_GOTPCREL, -4); word(ctx, 0);
}
/* Load the current thread's address of TLS symbol into architectural register d. */
static void isa_tls_address_reg(BackendContext *ctx, unsigned d, unsigned symbol) {
  if (ctx->rv64) {
    relocate(ctx, symbol, R_RISCV_TPREL_HI20, 0);
    word(ctx, 0x37u | d << 7); /* lui xD, %tprel_hi(sym) */
    relocate(ctx, symbol, R_RISCV_TPREL_ADD, 0);
    word(ctx, 0x33u | d << 7 | d << 15 | 4u << 20); /* add xD, xD, tp */
    relocate(ctx, symbol, R_RISCV_TPREL_LO12_I, 0);
    word(ctx, 0x13u | d << 7 | d << 15); /* addi xD, xD, %tprel_lo(sym) */
    return;
  }
  if (ctx->a64) {
    if (ctx->darwin) {
      a64_word(ctx, 0xa9bf7be0u); /* stp x0, x30, [sp, #-16]! */
      a64_word(ctx, 0xa9bf27e8u); /* stp x8, x9, [sp, #-16]! */
      relocate(ctx, symbol, R_AARCH64_ADR_PREL_PG_HI21, 0);
      a64_word(ctx, 0x90000000u); /* adrp x0, sym@PAGE */
      relocate(ctx, symbol, R_AARCH64_ADD_ABS_LO12_NC, 0);
      a64_word(ctx, 0x91000000u); /* add x0, x0, sym@PAGEOFF */
      a64_word(ctx, 0xf9400008u); /* ldr x8, [x0] */
      a64_word(ctx, 0xd63f0100u); /* blr x8 */
      if (d != 0 && d != 8 && d != 9 && d != 30) a64_word(ctx, 0xaa0003e0u | d); /* mov xD, x0 */
      else if (d == 8 || d == 9 || d == 30) a64_word(ctx, 0xaa0003f0u); /* mov x16, x0 */
      a64_word(ctx, 0xa8c127e8u); /* ldp x8, x9, [sp], #16 */
      if (d == 0) {
        a64_word(ctx, 0xf94007feu); /* ldr x30, [sp, #8] */
        a64_word(ctx, 0x910043ffu); /* add sp, sp, #16 */
      } else {
        a64_word(ctx, 0xa8c17be0u); /* ldp x0, x30, [sp], #16 */
        if (d == 8 || d == 9 || d == 30) a64_word(ctx, 0xaa1003e0u | d); /* mov xD, x16 */
      }
      return;
    }
    if (ctx->winarm64) {
      unsigned idx = runtime_symbol(ctx, RUNTIME_TLS_INDEX);
      relocate(ctx, idx, R_AARCH64_ADR_PREL_PG_HI21, 0);
      a64_word(ctx, 0x90000000u | 16u); /* adrp x16, _tls_index */
      relocate(ctx, idx, R_AARCH64_ADD_ABS_LO12_NC, 0);
      a64_word(ctx, 0x91000000u | 16u << 5 | 16u); /* add x16, x16, #:lo12:_tls_index */
      a64_word(ctx, 0xb9400000u | 16u << 5 | 16u); /* ldr w16, [x16] */
      a64_word(ctx, 0xf9402e51u); /* ldr x17, [x18, #0x58] */
      a64_word(ctx, 0xf8707a20u | d); /* ldr xD, [x17, x16, lsl #3] */
      relocate(ctx, symbol, R_AARCH64_TLSLE_ADD_TPREL_HI12, 0);
      a64_word(ctx, 0x91400000u | d << 5 | d);
      relocate(ctx, symbol, R_AARCH64_TLSLE_ADD_TPREL_LO12_NC, 0);
      a64_word(ctx, 0x91000000u | d << 5 | d);
      return;
    }
    a64_word(ctx, 0xd53bd040u | d); /* mrs xD, tpidr_el0 */
    relocate(ctx, symbol, R_AARCH64_TLSLE_ADD_TPREL_HI12, 0);
    a64_word(ctx, 0x91400000u | d << 5 | d);
    relocate(ctx, symbol, R_AARCH64_TLSLE_ADD_TPREL_LO12_NC, 0);
    a64_word(ctx, 0x91000000u | d << 5 | d);
    return;
  }
  if (ctx->darwin) {
    /* x86-64 Darwin TLV: call *(%rdi) on __thread_vars descriptor, preserving all regs except d. */
    byte(ctx, 0x57); /* push rdi */
    byte(ctx, 0x50); /* push rax (16-byte aligned) */
    CODE(0x48, 0x8d, 0x3d); /* lea sym(%rip), %rdi */
    relocate(ctx, symbol, R_X86_64_PC32, -4); word(ctx, 0);
    CODE(0xff, 0x17); /* call *(%rdi) */
    if (d == 0) {
      CODE(0x48, 0x83, 0xc4, 0x08); /* add $8, %rsp */
      byte(ctx, 0x5f); /* pop rdi */
    } else if (d == 7) {
      CODE(0x48, 0x89, 0xc7); /* mov rax, rdi */
      byte(ctx, 0x58); /* pop rax */
      CODE(0x48, 0x83, 0xc4, 0x08); /* add $8, %rsp */
    } else {
      byte(ctx, (uint8_t)(0x48 | (d >= 8 ? 1 : 0)));
      byte(ctx, 0x89);
      byte(ctx, (uint8_t)(0xc0 | (d & 7))); /* mov rax, d */
      byte(ctx, 0x58); /* pop rax */
      byte(ctx, 0x5f); /* pop rdi */
    }
    return;
  }
  if (ctx->win64) {
    unsigned idx = runtime_symbol(ctx, RUNTIME_TLS_INDEX);
    unsigned tmp = d == 10 ? 11u : 10u;
    byte(ctx, 0x41); byte(ctx, (uint8_t)(0x50 | (tmp & 7))); /* push r10/r11 */
    if (d >= 8) byte(ctx, 0x44); /* REX.R */
    byte(ctx, 0x8b); byte(ctx, (uint8_t)(0x05 | ((d & 7) << 3))); /* mov _tls_index(%rip), d32 */
    relocate(ctx, idx, R_X86_64_PC32, -4); word(ctx, 0);
    byte(ctx, 0x65); /* GS prefix */
    byte(ctx, 0x4c); /* REX.W | REX.R */
    byte(ctx, 0x8b); byte(ctx, (uint8_t)(0x04 | ((tmp & 7) << 3))); byte(ctx, 0x25); word(ctx, 0x58); /* mov gs:0x58, tmp */
    byte(ctx, (uint8_t)(0x49 | (d >= 8 ? 6 : 0))); /* REX.W | R(d) | X(d) | B(tmp) */
    byte(ctx, 0x8b);
    byte(ctx, (uint8_t)(0x04 | ((d & 7) << 3)));
    byte(ctx, (uint8_t)(0xc0 | ((d & 7) << 3) | (tmp & 7))); /* mov (%tmp, %d, 8), %d */
    byte(ctx, 0x41); byte(ctx, (uint8_t)(0x58 | (tmp & 7))); /* pop r10/r11 */
    byte(ctx, (uint8_t)(0x48 | (d >= 8 ? 1 : 0)));
    byte(ctx, 0x81); byte(ctx, (uint8_t)(0xc0 | (d & 7))); /* add $sym@SECREL, d */
    relocate(ctx, symbol, R_X86_64_TPOFF32, 0); word(ctx, 0);
    return;
  }
  /* x86-64 ELF Local-Exec TLS: mov %fs:0, %d; add $tpoff(sym), %d */
  byte(ctx, 0x64);
  byte(ctx, (uint8_t)(0x48 | (d >= 8 ? 4 : 0)));
  byte(ctx, 0x8b);
  byte(ctx, (uint8_t)(0x04 | ((d & 7) << 3)));
  byte(ctx, 0x25);
  word(ctx, 0);
  byte(ctx, (uint8_t)(0x48 | (d >= 8 ? 1 : 0)));
  byte(ctx, 0x81);
  byte(ctx, (uint8_t)(0xc0 | (d & 7)));
  relocate(ctx, symbol, R_X86_64_TPOFF32, 0);
  word(ctx, 0);
}
static void isa_tls_address(BackendContext *ctx, Reg r, unsigned symbol) {
  if (ctx->rv64) { isa_tls_address_reg(ctx, rv_reg[r], symbol); return; }
  if (ctx->a64) { isa_tls_address_reg(ctx, a64_reg[r], symbol); return; }
  isa_tls_address_reg(ctx, (unsigned)(x86_code[r] + (x86_extended[r] ? 8 : 0)), symbol);
}
/* Panic message arguments: pointer and length in the first two argument registers. */
static void isa_string_arguments(BackendContext *ctx, size_t offset, size_t length) {
  if (ctx->t32) { t32_string_arguments(ctx, offset, length); return; }
  if (ctx->rv32) { r32_string_arguments(ctx, offset, length); return; }
  if (ctx->rv64) { rv_symbol(ctx,10,1,(int64_t)offset,false);rv_imm(ctx,11,length); return; }
  if (ctx->a64) { isa_rodata_address(ctx, R_A, offset); a64_immediate(ctx, 1, length); return; }
  if (ctx->win64) { isa_rodata_address(ctx, R_C, offset); byte(ctx, 0xba); word(ctx, (uint32_t)length); return; } /* rcx, edx */
  CODE(0x48, 0x8d, 0x3d); /* lea rdi, [rip + string] */
  relocate(ctx, 1, R_X86_64_PC32, (int64_t)offset - 4); word(ctx, 0);
  byte(ctx, 0xbe); word(ctx, (uint32_t)length); /* mov esi, length */
}
/* Restore SP to the fixed frame, discarding pushed temporaries. */
static void isa_reset_stack(BackendContext *ctx) {
  if (ctx->t32) { t32_reset_stack(ctx); return; }
  if (ctx->rv32) { r32_reset_stack(ctx); return; }
  if (ctx->rv64) { rv_address(ctx,2,8,-(int64_t)ctx->frame_bytes); return; }
  if (ctx->a64) {
    a64_immediate(ctx, A64_SCRATCH, ctx->frame_bytes);
    a64_word(ctx, 0xcb3063bf | A64_SCRATCH << 16); /* sub sp, x29, x16 */
    return;
  }
  CODE(0x48, 0x8d); x86_address(ctx, 4, 5, 0u - ctx->frame_bytes); /* lea rsp, [rbp - frame] */
}
/* Sign- or zero-extend A from a narrow integer width (bool keeps bit zero). */
static void isa_extend(BackendContext *ctx, unsigned bits, bool sign) {
  if (ctx->t32) { t32_extend(ctx, bits, sign); return; }
  if (ctx->rv32) { r32_extend(ctx, bits, sign); return; }
  if (ctx->rv64) { rv_extend(ctx,bits,sign); return; }
  if (ctx->a64) {
    if (bits == 1) a64_word(ctx, 0x92400000);
    else if (bits == 8) a64_word(ctx, sign ? 0x93401c00 : 0x53001c00);
    else if (bits == 16) a64_word(ctx, sign ? 0x93403c00 : 0x53003c00);
    else if (bits == 32) a64_word(ctx, sign ? 0x93407c00 : 0x2a0003e0);
    return;
  }
  if (bits == 1) CODE(0x48,0x83,0xe0,1);
  else if (bits == 8) { if (sign) CODE(0x48,0x0f,0xbe,0xc0); else CODE(0x0f,0xb6,0xc0); }
  else if (bits == 16) { if (sign) CODE(0x48,0x0f,0xbf,0xc0); else CODE(0x0f,0xb7,0xc0); }
  else if (bits == 32) { if (sign) CODE(0x48,0x63,0xc0); else CODE(0x89,0xc0); }
}
/* A <- [A], extended from bits. */
static void isa_load_value(BackendContext *ctx, unsigned bits, bool sign) {
  if (ctx->t32) { t32_load_value(ctx, bits, sign); return; }
  if (ctx->rv32) { r32_load_value(ctx, bits, sign); return; }
  if (ctx->rv64) { rv_memory(ctx,false,10,10,0,bits<=8?(sign?0:4):bits==16?(sign?1:5):bits==32?(sign?2:6):3,false); return; }
  if (ctx->a64) {
    if (bits == 1 || bits == 8) a64_word(ctx, sign ? 0x39800000 : 0x39400000);
    else if (bits == 16) a64_word(ctx, sign ? 0x79800000 : 0x79400000);
    else if (bits == 32) a64_word(ctx, sign ? 0xb9800000 : 0xb9400000);
    else a64_word(ctx, 0xf9400000);
    return;
  }
  if (bits==1 || bits==8) { if (sign) CODE(0x48,0x0f,0xbe,0x00); else CODE(0x0f,0xb6,0x00); }
  else if (bits==16) { if (sign) CODE(0x48,0x0f,0xbf,0x00); else CODE(0x0f,0xb7,0x00); }
  else if (bits==32) { if (sign) CODE(0x48,0x63,0x00); else CODE(0x8b,0x00); }
  else CODE(0x48,0x8b,0x00);
}
/* [R11] <- low bits of A. */
static void isa_store_value(BackendContext *ctx, unsigned bits) {
  if (ctx->t32) { t32_store_value(ctx, bits); return; }
  if (ctx->rv32) { r32_store_value(ctx, bits); return; }
  if (ctx->rv64) { rv_memory(ctx,true,10,16,0,bits<=8?0:bits==16?1:bits==32?2:3,false); return; }
  if (ctx->a64) {
    unsigned base = bits <= 8 ? 0x39000000 : bits == 16 ? 0x79000000 : bits == 32 ? 0xb9000000 : 0xf9000000;
    a64_word(ctx, base | a64_reg[R_11] << 5 | a64_reg[R_A]);
    return;
  }
  if (bits==1 || bits==8) CODE(0x41,0x88,0x03);
  else if (bits==16) CODE(0x66,0x41,0x89,0x03);
  else if (bits==32) CODE(0x41,0x89,0x03);
  else CODE(0x49,0x89,0x03);
}
/* R10 <- exactly `size` bytes at [R11 + offset], zero-extended. Never reads past
   the object, even when it ends at a page boundary. */
static void isa_load_chunk(BackendContext *ctx, unsigned offset, unsigned size) {
  if (ctx->t32) { t32_load_chunk(ctx, offset, size); return; }
  if (ctx->rv32) { r32_load_chunk(ctx, offset, size); return; }
  if (ctx->rv64) { rv_load_chunk(ctx,offset,size); return; }
  if (ctx->a64) {
    unsigned base = a64_reg[R_11];
    if (offset) { a64_immediate(ctx, A64_SCRATCH, offset); a64_word(ctx, 0x8b000000 | A64_SCRATCH << 16 | base << 5 | A64_SCRATCH); base = A64_SCRATCH; }
    if (size == 8) { a64_word(ctx, 0xf9400000 | base << 5 | a64_reg[R_10]); return; }
    a64_immediate(ctx, a64_reg[R_10], 0);
    for (unsigned i = 0; i < size; ++i) {
      a64_word(ctx, 0x39400000 | i << 10 | base << 5 | A64_SCRATCH2); /* ldrb w17, [base, #i] */
      a64_word(ctx, 0xaa000000 | A64_SCRATCH2 << 16 | (i * 8) << 10 | a64_reg[R_10] << 5 | a64_reg[R_10]); /* orr x11, x11, x17, lsl #8i */
    }
    return;
  }
  if (size==8) { CODE(0x4d,0x8b); x86_address(ctx, 10, 3, offset); return; } /* mov r10, [r11+offset] */
  CODE(0x45,0x31,0xd2);
  for (unsigned i=0;i<size;++i) {
    CODE(0x4d,0x0f,0xb6); x86_address(ctx, 8, 3, offset+i); /* movzx r8, byte [r11+offset+i] */
    if (i) { CODE(0x49,0xc1,0xe0); byte(ctx, i*8); }
    CODE(0x4d,0x09,0xc2);
  }
}
/* Flags from A & mask, for alignment tests. mask is 2^k - 1. */
static void isa_test_mask(BackendContext *ctx, uint32_t mask) {
  if (ctx->t32) { t32_test_mask(ctx, mask); return; }
  if (ctx->rv32) { r32_test_mask(ctx, mask); return; }
  if (ctx->rv64) { rv_imm(ctx,6,mask);rv_r(ctx,0x33,6,10,6,7,0);rv_compare(ctx,6,0); return; }
  if (ctx->a64) {
    unsigned ones = 0; while (mask >> ones & 1) ++ones;
    a64_word(ctx, 0xf240001f | (ones - 1) << 10 | a64_reg[R_A] << 5); /* tst x0, #mask */
    return;
  }
  if (mask < 256) { CODE(0xa8); byte(ctx, (uint8_t)mask); return; } /* test al, mask */
  CODE(0x48,0xa9); word(ctx, mask);
}
/* Flags from reg compared with a small signed immediate. */
static void isa_compare_small(BackendContext *ctx, Reg r, int value) {
  if (ctx->t32) { t32_compare_small(ctx, r, value); return; }
  if (ctx->rv32) { r32_compare_small(ctx, r, value); return; }
  if (ctx->rv64) { rv_imm(ctx,6,(uint64_t)(int64_t)value);rv_compare(ctx,rv_reg[r],6); return; }
  if (ctx->a64) {
    if (value < 0) a64_word(ctx, 0xb100001f | (unsigned)(-value) << 10 | a64_reg[r] << 5); /* cmn */
    else a64_word(ctx, 0xf100001f | (unsigned)value << 10 | a64_reg[r] << 5);
    return;
  }
  byte(ctx, x86_extended[r] ? 0x49 : 0x48); byte(ctx, 0x83); byte(ctx, 0xf8 | x86_code[r]); byte(ctx, (unsigned)value & 0xff);
}
/* Compares A with a 64-bit constant without loading it into a register.
   Returns false when the constant has no immediate form on this target. */
static bool isa_compare_immediate(BackendContext *ctx, uint64_t value) {
  if (ctx->t32) return t32_compare_immediate(ctx, value);
  if (ctx->rv32) return r32_compare_immediate(ctx, value);
  int64_t n = (int64_t)value;
  if (ctx->rv64) { rv_imm(ctx, 6, value); rv_compare(ctx, rv_reg[R_A], 6); return true; }
  if (ctx->a64) {
    if (n < -4095 || n > 4095) return false;
    isa_compare_small(ctx, R_A, (int)n);
    return true;
  }
  if (n == 0) { isa_test(ctx, R_A); return true; }
  if (n >= -128 && n <= 127) { isa_compare_small(ctx, R_A, (int)n); return true; }
  if (n < INT32_MIN || n > INT32_MAX) return false;
  CODE(0x48, 0x3d); word(ctx, (uint32_t)n); /* cmp rax, imm32 */
  return true;
}
/* A <- A / C or A % C; the caller has already checked the divisor. */
static void isa_divide(BackendContext *ctx, bool sign, bool remainder) {
  if (ctx->t32) { t32_divide(ctx, sign, remainder); return; }
  if (ctx->rv32) { r32_divide(ctx, sign, remainder); return; }
  if (ctx->rv64) { rv_r(ctx,0x33,10,10,5,(remainder?6:4)+(sign?0:1),1); return; }
  if (ctx->a64) {
    a64_word(ctx, (sign ? 0x9ac00c00 : 0x9ac00800) | a64_reg[R_C] << 16 | a64_reg[R_A] << 5 | A64_SCRATCH);
    if (remainder) a64_word(ctx, 0x9b008000 | a64_reg[R_C] << 16 | a64_reg[R_A] << 10 | A64_SCRATCH << 5 | a64_reg[R_A]);
    else a64_word(ctx, 0xaa0003e0 | A64_SCRATCH << 16 | a64_reg[R_A]);
    return;
  }
  if (sign) CODE(0x48, 0x99, 0x48, 0xf7, 0xf9); /* cqo; idiv rcx */
  else CODE(0x31, 0xd2, 0x48, 0xf7, 0xf1); /* xor edx, edx; div rcx */
  if (remainder) CODE(0x48, 0x89, 0xd0); /* mov rax, rdx */
}
/* reg <- reg shifted by C (count already checked below the width). */
static void isa_shift(BackendContext *ctx, Reg r, int kind) {
  if (ctx->t32) { t32_shift(ctx, r, kind); return; }
  if (ctx->rv32) { r32_shift(ctx, r, kind); return; }
  if (ctx->rv64) { rv_r(ctx,0x33,rv_reg[r],rv_reg[r],5,kind==0?1:5,kind==2?32:0); return; }
  if (ctx->a64) {
    unsigned op = kind == SHIFT_LEFT ? 0x9ac02000 : kind == SHIFT_RIGHT ? 0x9ac02400 : 0x9ac02800;
    a64_word(ctx, op | a64_reg[R_C] << 16 | a64_reg[r] << 5 | a64_reg[r]);
    return;
  }
  if (ctx->bmi2) {
    /* VEX.NDD.LZ.F2/F3/66.0F38.W1 F7 /r: RCX is VEX.vvvv.
       REX.R and REX.B are inverted in VEX because source == destination. */
    CODE(0xc4);
    byte(ctx, x86_extended[r] ? 0x42 : 0xe2);
    byte(ctx, kind == SHIFT_LEFT ? 0xf1 : kind == SHIFT_RIGHT ? 0xf3 : 0xf2);
    CODE(0xf7);
    byte(ctx, 0xc0 | (x86_code[r] << 3) | x86_code[r]);
    return;
  }
  byte(ctx, x86_extended[r] ? 0x49 : 0x48); byte(ctx, 0xd3);
  byte(ctx, (kind == SHIFT_LEFT ? 0xe0 : kind == SHIFT_RIGHT ? 0xe8 : 0xf8) | x86_code[r]);
}
/* to <- to op from. Addition and subtraction set overflow and carry flags. */
static void isa_alu(BackendContext *ctx, int op, Reg to, Reg from) {
  if (ctx->t32) { t32_alu(ctx, op, to, from); return; }
  if (ctx->rv32) { r32_alu(ctx, op, to, from); return; }
  if (ctx->rv64) { rv_alu(ctx,op,to,from); return; }
  if (ctx->a64) {
    static const uint32_t a64_ops[] = {0xab000000, 0xeb000000, 0x8a000000, 0xaa000000, 0xca000000};
    a64_word(ctx, a64_ops[op] | a64_reg[from] << 16 | a64_reg[to] << 5 | a64_reg[to]);
    return;
  }
  static const unsigned char x86_ops[] = {0x01, 0x29, 0x21, 0x09, 0x31};
  byte(ctx, 0x48 | x86_extended[from] << 2 | x86_extended[to]); byte(ctx, x86_ops[op]);
  byte(ctx, 0xc0 | x86_code[from] << 3 | x86_code[to]);
}
/* A <- A + unsigned 32-bit immediate (address offsets). */
static void isa_add_immediate(BackendContext *ctx, uint32_t n) {
  if (ctx->t32) { t32_add_immediate(ctx, n); return; }
  if (ctx->rv32) { r32_add_immediate(ctx, n); return; }
  if (ctx->rv64) { rv_address(ctx,10,10,n); return; }
  if (ctx->a64) {
    if (n < 4096) { a64_word(ctx, 0x91000000 | n << 10 | a64_reg[R_A] << 5 | a64_reg[R_A]); return; }
    a64_immediate(ctx, A64_SCRATCH, n);
    a64_word(ctx, 0x8b000000 | A64_SCRATCH << 16 | a64_reg[R_A] << 5 | a64_reg[R_A]);
    return;
  }
  /* add rax,imm32 sign-extends; large heap field offsets are unsigned. */
  while (n > INT32_MAX) { CODE(0x48,0x05); word(ctx, INT32_MAX); n -= INT32_MAX; }
  if (!n) return;
  if (n < 128) { CODE(0x48,0x83,0xc0); byte(ctx, (uint8_t)n); return; }
  CODE(0x48,0x05); word(ctx, n);
}
/* reg <- reg * unsigned 32-bit immediate (element scaling; cannot overflow after bounds checks). */
static void isa_scale(BackendContext *ctx, Reg r, uint32_t n) {
  if (ctx->t32) { t32_scale(ctx, r, n); return; }
  if (ctx->rv32) { r32_scale(ctx, r, n); return; }
  if (ctx->rv64) { rv_imm(ctx,6,n);rv_r(ctx,0x33,rv_reg[r],rv_reg[r],6,0,1); return; }
  if (ctx->a64) {
    a64_immediate(ctx, A64_SCRATCH, n);
    a64_word(ctx, 0x9b007c00 | A64_SCRATCH << 16 | a64_reg[r] << 5 | a64_reg[r]);
    return;
  }
  if (n > INT32_MAX) {
    Reg scratch = r == R_11 ? R_10 : R_11;
    isa_push(ctx, scratch);
    isa_immediate(ctx, scratch, n);
    byte(ctx, 0x48 | x86_extended[r] << 2 | x86_extended[scratch]);
    CODE(0x0f,0xaf); byte(ctx, 0xc0 | x86_code[r] << 3 | x86_code[scratch]);
    isa_pop(ctx, scratch);
    return;
  }
  if (n && !(n & (n - 1)) && n >= 128) { /* shl r, log2(n) */
    unsigned shift = 0; while (!(n >> shift & 1)) ++shift;
    byte(ctx, x86_extended[r] ? 0x49 : 0x48); byte(ctx, 0xc1); byte(ctx, 0xe0 | x86_code[r]); byte(ctx, (uint8_t)shift);
    return;
  }
  byte(ctx, x86_extended[r] ? 0x4d : 0x48); byte(ctx, n < 128 ? 0x6b : 0x69); byte(ctx, 0xc0 | x86_code[r] << 3 | x86_code[r]);
  if (n < 128) byte(ctx, (uint8_t)n); else word(ctx, n);
}
/* Calls need a 16-byte aligned stack. x86-64 pushes are 8 bytes, so an odd
   push count needs one padding slot; AArch64 pushes keep alignment. */
static bool isa_align_call(BackendContext *ctx) {
  if (ctx->rv64 || ctx->rv32 || ctx->t32) { return false; }
  if (ctx->a64 || !(ctx->stack_slots & 1)) return false;
  x86_stack_adjust(ctx, -8);
  return true;
}
static void isa_unalign_call(BackendContext *ctx, bool padded) {
  if (ctx->rv64 || ctx->rv32 || ctx->t32) { (void)padded; return; }
  if (padded) CODE(0x48,0x83,0xc4,8);
}
/* The nth integer argument register (n < 2), for runtime calls. */
static Reg isa_argument(BackendContext *ctx, unsigned n) {
  if (ctx->rv64 || ctx->rv32 || ctx->t32) { return n?R_D:R_A; }
  return ctx->a64 ? (n ? R_D : R_A) : ctx->win64 ? (n ? R_D : R_C) : (n ? R_SI : R_DI);
}
/* Bytes per pushed expression-stack slot. */
static unsigned isa_slot(BackendContext *ctx) {
  if (ctx->rv64 || ctx->rv32 || ctx->t32) { return 16; } return ctx->a64 ? 16 : 8; }
/* A <- small unsigned immediate (x86-64 uses the 32-bit form). */
static void isa_small_immediate(BackendContext *ctx, Reg r, uint32_t n) {
  if (ctx->t32) { t32_small_immediate(ctx, r, n); return; }
  if (ctx->rv32) { r32_small_immediate(ctx, r, n); return; }
  if (ctx->rv64) { rv_imm(ctx,rv_reg[r],n); return; }
  if (ctx->a64) { a64_immediate(ctx, a64_reg[r], n); return; }
  byte(ctx, 0xb8 + x86_code[r]); word(ctx, n);
}
/* Argument register `cls` (GP index, or 8 + FP index) <- stack slot at byte offset. */
static void isa_argument_load(BackendContext *ctx, int cls, uint32_t offset) {
  if (ctx->t32) { t32_argument_load(ctx, cls, offset); return; }
  if (ctx->rv32) { r32_argument_load(ctx, cls, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,false,cls>=8?10+(unsigned)(cls%8):10+(unsigned)cls,2,offset,cls>=16?2:3,cls>=8); return; }
  if (ctx->a64) {
    if (cls >= 8) { a64_word(ctx, 0xfd400000 | (offset / 8) << 10 | A64_SP << 5 | (unsigned)(cls - 8)); return; }
    a64_sp_offset(ctx, A64_LDR, (unsigned)cls, offset);
    return;
  }
  if (cls >= 8) { CODE(0xf3,0x0f,0x7e); x86_address(ctx, (unsigned)(cls - 8), 4, offset); return; }
  x86_memory(ctx, 0x8b, x86_argument_register(ctx, cls), 4, offset);
}
/* Reserve bytes below SP for outgoing stack arguments (a multiple of 16 on AArch64). */
static void isa_reserve(BackendContext *ctx, uint32_t bytes) {
  bare_stack_check(ctx,bytes);
  if (ctx->t32) { t32_add_imm(ctx,T32_SP,T32_SP,-(int64_t)bytes); return; }
  if (ctx->rv64 || ctx->rv32) { rv_address(ctx,2,2,-(int64_t)bytes); return; }
  if (!bytes) return;
  if (ctx->a64) { a64_sp_adjust(ctx, -(int64_t)bytes); return; }
  x86_stack_adjust(ctx, -(int64_t)bytes);
}
static void isa_release(BackendContext *ctx, uint32_t bytes) {
  if (ctx->t32) { t32_add_imm(ctx,T32_SP,T32_SP,bytes); return; }
  if (ctx->rv64 || ctx->rv32) { rv_address(ctx,2,2,bytes); return; }
  if (!bytes) return;
  if (ctx->a64) { a64_sp_adjust(ctx, bytes); return; }
  x86_stack_adjust(ctx, bytes);
}
/* [SP + to] <- the low `bytes` of the 64-bit [SP + from]; only Apple AArch64
   stores fewer than eight. */
static void isa_stack_store(BackendContext *ctx, uint32_t from, uint32_t to, uint32_t bytes) {
  if (ctx->t32) { t32_stack_store(ctx, from, to, bytes); return; }
  if (ctx->rv32) { r32_stack_store(ctx, from, to, bytes); return; }
  if (ctx->rv64) { rv_memory(ctx,false,6,2,from,3,false);rv_memory(ctx,true,6,2,to,3,false); return; }
  if (ctx->a64) {
    a64_sp_offset(ctx, A64_LDR, A64_SCRATCH, from);
    if (bytes == 8) { a64_sp_offset(ctx, A64_STR, A64_SCRATCH, to); return; }
    if (to / bytes >= 4096) { ctx->text.failed = true; return; }
    uint32_t opcode = bytes == 1 ? 0x39000000u : bytes == 2 ? 0x79000000u : 0xb9000000u; /* strb/strh/str w16 */
    a64_word(ctx, opcode | (to / bytes) << 10 | A64_SP << 5 | A64_SCRATCH);
    return;
  }
  x86_memory(ctx, 0x8b, 0, 4, from);
  x86_memory(ctx, 0x89, 0, 4, to);
}
/* Hidden result pointer argument: RDI on SysV, RCX on Microsoft x64, X8 on AArch64. */
static void isa_result_pointer(BackendContext *ctx, uint32_t offset) {
  if (ctx->t32) { t32_result_pointer(ctx,offset); return; }
  if (ctx->rv64 || ctx->rv32) { rv_address(ctx,10,8,(int32_t)offset); return; }
  if (ctx->a64) { a64_frame_address(ctx, 8, (int32_t)offset); return; }
  x86_memory(ctx, 0x8d, ctx->win64 ? 1 : 7, 5, offset);
}
/* Call the address stored at [SP + offset]. */
static void isa_call_stack(BackendContext *ctx, uint32_t offset) {
  if (ctx->t32) { t32_call_stack(ctx, offset); return; }
  if (ctx->rv32) { r32_call_stack(ctx, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,false,6,2,offset,3,false);rv_i(ctx,0x67,1,6,0,0); return; }
  if (ctx->a64) { a64_sp_offset(ctx, A64_LDR, A64_SCRATCH, offset); a64_word(ctx, 0xd63f0000 | A64_SCRATCH << 5); return; }
  x86_memory(ctx, 0x8b, 11, 4, offset);
  if (ctx->win64) CODE(0x48, 0x83, 0xec, 32); /* home area */
  CODE(0x41,0xff,0xd3); /* call r11 */
  if (ctx->win64) CODE(0x48, 0x83, 0xc4, 32);
}
/* First floating argument/result register <- raw bits in A. */
static void isa_a_to_float(BackendContext *ctx) {
  if (ctx->t32) { t32_a_to_float(ctx); return; }
  if (ctx->rv32) { r32_a_to_float(ctx); return; }
  if (ctx->rv64) { rv_fp_bits(ctx,true,false,10,10); return; }
  if (ctx->a64) { a64_word(ctx, 0x9e670000); return; } /* fmov d0, x0 */
  CODE(0x66,0x48,0x0f,0x6e,0xc0);
}
/* Flags from A compared with the top of the expression stack. */
static void isa_compare_top(BackendContext *ctx) {
  if (ctx->t32) { t32_compare_top(ctx); return; }
  if (ctx->rv32) { r32_compare_top(ctx); return; }
  if (ctx->rv64) { rv_memory(ctx,false,6,2,0,3,false);rv_compare(ctx,10,6); return; }
  if (ctx->a64) { a64_word(ctx, 0xf94003f0); a64_word(ctx, 0xeb10001f); return; } /* ldr x16, [sp]; cmp x0, x16 */
  CODE(0x48,0x3b,0x04,0x24);
}
/* D <- [A + 8]; A <- [A]: load a two-word descriptor. */
static void isa_load_descriptor(BackendContext *ctx, DynType type) {
  if (ctx->t32) { t32_load_descriptor(ctx, type == DYN_TYPE_ANY); return; }
  if (ctx->rv32) { r32_load_descriptor(ctx, type == DYN_TYPE_ANY); return; }
  if (ctx->rv64) { rv_memory(ctx,false,11,10,8,3,false);rv_memory(ctx,false,10,10,0,3,false); return; }
  if (ctx->a64) { a64_word(ctx, 0xa9400400); return; } /* ldp x0, x1, [x0] */
  CODE(0x48,0x8b,0x50,8,0x48,0x8b,0x00);
}
/* [R11] <- A, [R11 + 8] <- D. */
static void isa_store_descriptor(BackendContext *ctx, DynType type) {
  if (ctx->t32) { t32_store_descriptor(ctx, type == DYN_TYPE_ANY); return; }
  if (ctx->rv32) { r32_store_descriptor(ctx, type == DYN_TYPE_ANY); return; }
  if (ctx->rv64) { rv_memory(ctx,true,10,16,0,3,false);rv_memory(ctx,true,11,16,8,3,false); return; }
  if (ctx->a64) { a64_word(ctx, 0xa9000400 | a64_reg[R_11] << 5); return; } /* stp x0, x1, [x12] */
  CODE(0x49,0x89,0x03,0x49,0x89,0x53,8);
}
/* dyn_syscall6(a, b, c, d, e, f, number): seven pushed values, first pushed first. */
static void isa_int_to_float(BackendContext *ctx, bool f32, bool unsigned64) {
  if (ctx->t32) { t32_int_to_float(ctx, f32, unsigned64); return; }
  if (ctx->rv32) { r32_int_to_float(ctx, f32, unsigned64); return; }
  if (ctx->rv64) { rv_r(ctx,0x53,10,10,unsigned64?3:2,7,f32?0x68:0x69);rv_fp_bits(ctx,false,f32,10,10); return; }
  if (ctx->a64) {
    a64_word(ctx, (f32 ? 0x9e220000 : 0x9e620000) | (unsigned64 ? 0x10000 : 0)); /* scvtf/ucvtf */
    a64_word(ctx, f32 ? 0x1e260000 : 0x9e660000); /* fmov w0, s0 / x0, d0 */
    return;
  }
  unsigned prefix=f32?0xf3:0xf2;
  CODE(0x0f,0x57,0xc0); /* clear upper carrier bits for scalar f32 conversion */
  if (unsigned64) {
    CODE(0x48,0x85,0xc0,0x0f,0x89); size_t ordinary=ctx->text.n; word(ctx, 0);
    /* Sticky low bit preserves exact rounding when halving an unsigned i64. */
    CODE(0x48,0x89,0xc1,0x83,0xe1,1,0x48,0xd1,0xe8,0x48,0x09,0xc8);
    byte(ctx, prefix); CODE(0x48,0x0f,0x2a,0xc0);
    byte(ctx, prefix); CODE(0x0f,0x58,0xc0,0xe9); size_t done=ctx->text.n; word(ctx, 0);
    patch_word(ctx, ordinary,(uint32_t)(ctx->text.n-ordinary-4));
    byte(ctx, prefix); CODE(0x48,0x0f,0x2a,0xc0);
    patch_word(ctx, done,(uint32_t)(ctx->text.n-done-4));
  } else { byte(ctx, prefix); CODE(0x48,0x0f,0x2a,0xc0); }
  CODE(0x66,0x48,0x0f,0x7e,0xc0);
}
/* Floating bits in A -> integer in A, truncating toward zero. */
static void isa_float_to_int(BackendContext *ctx, bool f32, bool unsigned64) {
  if (ctx->t32) { t32_float_to_int(ctx, f32, unsigned64); return; }
  if (ctx->rv32) { r32_float_to_int(ctx, f32, unsigned64); return; }
  if (ctx->rv64) { rv_fp_bits(ctx,true,f32,10,10);rv_r(ctx,0x53,10,10,unsigned64?3:2,1,f32?0x60:0x61); return; }
  if (ctx->a64) {
    a64_word(ctx, f32 ? 0x1e270000 : 0x9e670000); /* fmov s0, w0 / d0, x0 */
    a64_word(ctx, (f32 ? 0x9e380000 : 0x9e780000) | (unsigned64 ? 0x10000 : 0)); /* fcvtzs/fcvtzu x0 */
    return;
  }
  unsigned prefix=f32?0xf3:0xf2;
  CODE(0x66,0x48,0x0f,0x6e,0xc0);
  if (unsigned64) {
    CODE(0x48,0xb9); immediate(ctx, f32?UINT64_C(0x5f000000):UINT64_C(0x43e0000000000000));
    CODE(0x66,0x48,0x0f,0x6e,0xc9);
    if (!f32) byte(ctx, 0x66);
    CODE(0x0f,0x2e,0xc1,0x0f,0x82); size_t ordinary=ctx->text.n; word(ctx, 0);
    byte(ctx, prefix); CODE(0x0f,0x5c,0xc1);
    byte(ctx, prefix); CODE(0x48,0x0f,0x2c,0xc0);
    CODE(0x48,0xb9); immediate(ctx, UINT64_C(1)<<63); CODE(0x48,0x31,0xc8,0xe9); size_t done=ctx->text.n; word(ctx, 0);
    patch_word(ctx, ordinary,(uint32_t)(ctx->text.n-ordinary-4));
    byte(ctx, prefix); CODE(0x48,0x0f,0x2c,0xc0);
    patch_word(ctx, done,(uint32_t)(ctx->text.n-done-4));
  } else { byte(ctx, prefix); CODE(0x48,0x0f,0x2c,0xc0); }
}
/* f32 <-> f64 conversion of the floating bits in A. */
static void isa_float_convert(BackendContext *ctx, bool from32) {
  if (ctx->t32) { t32_float_convert(ctx, from32); return; }
  if (ctx->rv32) { r32_float_convert(ctx, from32); return; }
  if (ctx->rv64) { rv_fp_bits(ctx,true,from32,10,10);rv_r(ctx,0x53,10,10,from32?0:1,7,from32?0x21:0x20);rv_fp_bits(ctx,false,!from32,10,10); return; }
  if (ctx->a64) {
    if (from32) { a64_word(ctx, 0x1e270000); a64_word(ctx, 0x1e22c000); a64_word(ctx, 0x9e660000); }
    else { a64_word(ctx, 0x9e670000); a64_word(ctx, 0x1e624000); a64_word(ctx, 0x1e260000); }
    return;
  }
  CODE(0x66,0x48,0x0f,0x6e,0xc0); byte(ctx, from32?0xf3:0xf2);
  CODE(0x0f,0x5a,0xc0,0x66,0x48,0x0f,0x7e,0xc0);
}
/* A <- ~A, -A (setting overflow/borrow flags), or A ^ 1. */
static void isa_unary(BackendContext *ctx, int op) {
  if (ctx->t32) { t32_unary(ctx, op); return; }
  if (ctx->rv32) { r32_unary(ctx, op); return; }
  if (ctx->rv64) { if(op==0)rv_i(ctx,0x13,10,10,-1,4);else if(op==2)rv_i(ctx,0x13,10,10,1,4);else {rv_compare(ctx,0,10);rv_imm(ctx,6,UINT64_C(1)<<63);rv_r(ctx,0x33,28,10,6,4,0);rv_i(ctx,0x13,28,28,1,3);rv_r(ctx,0x33,10,0,10,0,32);} return; }
  if (ctx->a64) {
    a64_word(ctx, op == UNARY_NOT ? 0xaa2003e0 : op == UNARY_NEGATE ? 0xeb0003e0 : 0xd2400000);
    return;
  }
  if (op == UNARY_NOT) CODE(0x48, 0xf7, 0xd0);
  else if (op == UNARY_NEGATE) CODE(0x48, 0xf7, 0xd8);
  else CODE(0x48, 0x83, 0xf0, 1);
}
/* Floating operands: left bits in A, right bits in C, moved to the first two FP registers. */
static void isa_float_operands(BackendContext *ctx, bool f32) {
  if (ctx->t32) { t32_float_operands(ctx, f32); return; }
  if (ctx->rv32) { r32_float_operands(ctx, f32); return; }
  if (ctx->rv64) { rv_fp_bits(ctx,true,f32,10,10);rv_fp_bits(ctx,true,f32,11,5); return; }
  if (ctx->a64) {
    a64_word(ctx, (f32 ? 0x1e270000 : 0x9e670000) | a64_reg[R_A] << 5);
    a64_word(ctx, (f32 ? 0x1e270000 : 0x9e670000) | a64_reg[R_C] << 5 | 1);
    return;
  }
  CODE(0x66,0x48,0x0f,0x6e,0xc0,0x66,0x48,0x0f,0x6e,0xc9); /* xmm0=left,xmm1=right */
}
/* A <- floating result bits from the first FP register. */
static void isa_float_result(BackendContext *ctx, bool f32) {
  if (ctx->t32) { t32_float_result(ctx, f32); return; }
  if (ctx->rv32) { r32_float_result(ctx, f32); return; }
  if (ctx->rv64) { rv_fp_bits(ctx,false,f32,10,10); return; }
  if (ctx->a64) { a64_word(ctx, f32 ? 0x1e260000 : 0x9e660000); return; }
  CODE(0x66,0x48,0x0f,0x7e,0xc0);
}
/* Pure capability query shared by tree and SSA. Thumb hard FP is FPv5-D16
   (including double-precision VFMA); soft COPYSIGN uses only core integers. */
static bool isa_math_supported(BackendContext *ctx, DynMathIntrinsic kind, DynType type) {
  if (kind == DYN_MATH_INTRINSIC_COPYSIGN) return type == DYN_TYPE_F64;
  if (ctx->soft_float || (type != DYN_TYPE_F32 && type != DYN_TYPE_F64)) return false;
  /* f32 forms on the 64-bit targets: sqrtss, roundss, fsqrt and frint* on
     s registers, fsqrt.s. The 32-bit targets keep f32 in software. */
  bool f32_ok = type == DYN_TYPE_F64 || !(ctx->rv32 || ctx->t32);
  if (kind == DYN_MATH_INTRINSIC_SQRT) return f32_ok;
  if (kind == DYN_MATH_INTRINSIC_FMA) return ctx->a64 || ctx->rv32 || ctx->rv64 || ctx->t32 || ctx->fma;
  if (ctx->sse41 && (kind == DYN_MATH_INTRINSIC_FLOOR || kind == DYN_MATH_INTRINSIC_CEIL || kind == DYN_MATH_INTRINSIC_TRUNC))
    return true;
  /* RISC-V64: fcvt.l.d with a static rounding mode (rv_round). */
  return (ctx->a64 || ctx->rv64) &&
         (kind == DYN_MATH_INTRINSIC_FLOOR || kind == DYN_MATH_INTRINSIC_CEIL ||
          kind == DYN_MATH_INTRINSIC_TRUNC || kind == DYN_MATH_INTRINSIC_ROUND);
}
/* Raw arguments A, C, D; raw result A. Preserve every other model register,
   balance all temporary stack storage, and never cross an ABI boundary. */
static void isa_math(BackendContext *ctx, DynMathIntrinsic kind, DynType type) {
  if (!isa_math_supported(ctx, kind, type)) { ctx->text.failed = true; return; }
  if (kind == DYN_MATH_INTRINSIC_COPYSIGN) {
    if (ctx->t32) {
      t32_dp(ctx,T32_EOR,false,T32_T1,4,5,T32_LSL,0);
      t32_shift_imm(ctx,T32_LSR,T32_T1,T32_T1,31);
      t32_shift_imm(ctx,T32_LSL,T32_T1,T32_T1,31);
      t32_dp(ctx,T32_EOR,false,4,4,T32_T1,T32_LSL,0);
    } else if (ctx->rv32 || ctx->rv64) {
      unsigned a=ctx->rv32?18:10, c=ctx->rv32?19:5, shift=ctx->rv32?31:63;
      rv_r(ctx,0x33,6,a,c,4,0); rv_i(ctx,0x13,6,6,shift,5);
      rv_i(ctx,0x13,6,6,shift,1); rv_r(ctx,0x33,a,a,6,4,0);
    } else if (ctx->a64) {
      a64_word(ctx,0xca000000 | a64_reg[R_C]<<16 | a64_reg[R_A]<<5 | A64_SCRATCH);
      a64_word(ctx,0x92410000 | A64_SCRATCH<<5 | A64_SCRATCH); /* and x16,x16,#sign */
      a64_word(ctx,0xca000000 | A64_SCRATCH<<16 | a64_reg[R_A]<<5 | a64_reg[R_A]);
    } else {
      isa_push(ctx,R_C);
      CODE(0x48,0xc1,0xe9,63,0x48,0xc1,0xe1,63); /* isolate sign */
      CODE(0x48,0x0f,0xba,0xf0,63,0x48,0x09,0xc8); /* btr rax,63; or rax,rcx */
      isa_pop(ctx,R_C);
    }
    return;
  }
  bool f32=type == DYN_TYPE_F32;
  if (kind == DYN_MATH_INTRINSIC_FMA) {
    isa_float_operands(ctx,f32);
    if (ctx->t32) {
      if (f32) t32_to_s(ctx,2,1);
      else { t32_from_s(ctx,T32_T1,t32_hi[R_D]); t32_to_d(ctx,2,1,T32_T1); }
      t32w(ctx,0xeea0,f32?0x1a20:0x2b01); /* vfma s2,s0,s1 / d2,d0,d1 */
      t32w(ctx,0xeeb0,f32?0x0a41:0x0b42); /* move accumulator to result */
    } else if (ctx->rv32 || ctx->rv64) {
      if (ctx->rv32 && !f32) r32_pair_to_fp(ctx,12,r32_lo[R_D],r32_hi[R_D]);
      else rv_fp_bits(ctx,true,f32,12,ctx->rv32?r32_lo[R_D]:rv_reg[R_D]);
      word(ctx,f32?0x60b57543:0x62b57543); /* fmadd fa0,fa0,fa1,fa2,dyn */
    } else if (ctx->a64) {
      a64_word(ctx,(f32?0x1e270000:0x9e670000) | a64_reg[R_D]<<5 | 2);
      a64_word(ctx,f32?0x1f010800:0x1f410800);
    } else {
      CODE(0x66,0x48,0x0f,0x6e,0xd2); /* xmm2 <- raw R_D (rdx) */
      CODE(0xc4,0xe2); byte(ctx,f32?0x71:0xf1); CODE(0xa9,0xc2); /* vfmadd213s{s,d} xmm0,xmm1,xmm2 */
    }
    isa_float_result(ctx,f32);
    return;
  }
  /* An f32 (64-bit targets only) moves in as single precision: RISC-V
     NaN-boxes it; x86-64 and AArch64 use the low lanes. */
  if (f32 && ctx->rv64) rv_fp_bits(ctx,true,true,10,10);
  else if (f32 && ctx->a64) a64_word(ctx, 0x1e270000); /* fmov s0, w0 */
  else isa_a_to_float(ctx);
  if (ctx->t32) t32w(ctx, 0xeeb1, 0x0bc0);
  else if (ctx->rv64 && kind != DYN_MATH_INTRINSIC_SQRT) rv_round(ctx, f32, rv_round_mode(kind), 10, 10, 11, 12, 6);
  else if (ctx->rv32 || ctx->rv64) rv_r(ctx, 0x53, 10, 10, 0, 7, f32 ? 0x2c : 0x2d);
  else if (ctx->a64) {
    uint32_t op=0x1e61c000;
    if (kind == DYN_MATH_INTRINSIC_FLOOR) op=0x1e654000;
    else if (kind == DYN_MATH_INTRINSIC_CEIL) op=0x1e64c000;
    else if (kind == DYN_MATH_INTRINSIC_TRUNC) op=0x1e65c000;
    else if (kind == DYN_MATH_INTRINSIC_ROUND) op=0x1e664000; /* ties away */
    a64_word(ctx,op & ~(f32 ? 0x400000u : 0));
  } else if (kind == DYN_MATH_INTRINSIC_SQRT) { byte(ctx,f32?0xf3:0xf2); CODE(0x0f,0x51,0xc0); }
  else {
    CODE(0x66,0x0f,0x3a); byte(ctx,f32?0x0a:0x0b); byte(ctx,0xc0);
    byte(ctx,kind == DYN_MATH_INTRINSIC_FLOOR ? 9 : kind == DYN_MATH_INTRINSIC_CEIL ? 10 : 11);
  }
  isa_float_result(ctx, f32);
}
/* A <- 0/1 for an IEEE comparison; any NaN is unordered (only != holds). */
static void isa_float_compare(BackendContext *ctx, bool f32, unsigned op) {
  if (ctx->t32) { t32_float_compare(ctx, f32, op); return; }
  if (ctx->rv32) { r32_float_compare(ctx, f32, op); return; }
  if (ctx->rv64) { rv_float_compare(ctx,f32,op); return; }
  if (ctx->a64) {
    static const unsigned char conditions[] = {0, 1, 4, 9, 12, 10}; /* eq ne mi ls gt ge */
    a64_word(ctx, (f32 ? 0x1e202000 : 0x1e602000) | 1 << 16);
    a64_word(ctx, 0x9a9f07e0 | (unsigned)(conditions[op] ^ 1) << 12);
    return;
  }
  if (!f32) byte(ctx, 0x66);
  CODE(0x0f,0x2e,0xc1); /* unordered compare sets parity for NaN */
  const unsigned char predicates[]={0x94,0x95,0x92,0x96,0x97,0x93};
  byte(ctx, 0x0f); byte(ctx, predicates[op]); byte(ctx, 0xc0);
  CODE(0x0f); byte(ctx, op==1?0x9a:0x9b); byte(ctx, 0xc2);
  byte(ctx, op==1?0x08:0x20); byte(ctx, 0xd0); CODE(0x0f,0xb6,0xc0);
}
static void isa_float_arithmetic(BackendContext *ctx, bool f32, int op) {
  if (ctx->t32) { t32_float_arithmetic(ctx, f32, op); return; }
  if (ctx->rv32) { r32_float_arithmetic(ctx, f32, op); return; }
  if (ctx->rv64) { rv_r(ctx,0x53,10,10,11,7,(unsigned)op*4+(f32?0:1));rv_fp_bits(ctx,false,f32,10,10); return; }
  if (ctx->a64) {
    static const uint32_t ops[] = {0x1e602800, 0x1e603800, 0x1e600800, 0x1e601800};
    a64_word(ctx, (ops[op] & ~(f32 ? 0x400000u : 0)) | 1 << 16);
    isa_float_result(ctx, f32);
    return;
  }
  static const unsigned char opcodes[] = {0x58, 0x5c, 0x59, 0x5e};
  byte(ctx, f32?0xf3:0xf2); byte(ctx, 0x0f); byte(ctx, opcodes[op]); byte(ctx, 0xc1);
  CODE(0x66,0x48,0x0f,0x7e,0xc0);
}
/* A <- A * C. Checked forms leave flags for isa_overflow_condition. */
static void isa_multiply(BackendContext *ctx, bool checked, bool sign) {
  if (ctx->t32) { t32_multiply(ctx, checked, sign); return; }
  if (ctx->rv32) { r32_multiply(ctx, checked, sign); return; }
  if (ctx->rv64) { rv_multiply(ctx,checked,sign); return; }
  if (ctx->a64) {
    if (checked) a64_word(ctx, (sign ? 0x9b407c00 : 0x9bc07c00) | a64_reg[R_C] << 16 | a64_reg[R_A] << 5 | A64_SCRATCH);
    a64_word(ctx, 0x9b007c00 | a64_reg[R_C] << 16 | a64_reg[R_A] << 5 | a64_reg[R_A]);
    if (checked && sign) a64_word(ctx, 0xeb80fc1f | a64_reg[R_A] << 16 | A64_SCRATCH << 5); /* cmp x16, x0, asr #63 */
    else if (checked) a64_word(ctx, 0xf100001f | A64_SCRATCH << 5); /* cmp x16, #0 */
    return;
  }
  if (checked && !sign) CODE(0x48, 0xf7, 0xe1); /* mul rcx: rdx:rax */
  else CODE(0x48, 0x0f, 0xaf, 0xc1); /* imul rax, rcx */
}
/* Success condition after a checked add, subtract or multiply. */
static Cond isa_overflow_condition(BackendContext *ctx, int op, bool sign) {
  if (ctx->rv64 || ctx->rv32 || ctx->t32) { return op==ALU_ADD+16?CC_E:sign?CC_NO:op==ALU_ADD?CC_NO_CARRY:CC_AE; }
  if (op == ALU_ADD + 16) return ctx->a64 ? CC_E : sign ? CC_NO : CC_AE; /* multiply */
  if (sign) return CC_NO;
  return op == ALU_ADD ? CC_NO_CARRY : CC_AE; /* subtraction succeeds without a borrow */
}
/* [DI + offset] <- the low `bytes` bytes of R10, without touching later bytes. */
static void isa_store_chunk(BackendContext *ctx, unsigned offset, unsigned bytes) {
  if (ctx->t32) { t32_store_chunk(ctx, offset, bytes); return; }
  if (ctx->rv32) { r32_store_chunk(ctx, offset, bytes); return; }
  if (ctx->rv64) { rv_store_chunk(ctx,offset,bytes); return; }
  if (ctx->a64) {
    unsigned base = a64_reg[R_DI];
    if (offset) { a64_immediate(ctx, A64_SCRATCH, offset); a64_word(ctx, 0x8b000000 | A64_SCRATCH << 16 | base << 5 | A64_SCRATCH); base = A64_SCRATCH; }
    if (bytes == 8) { a64_word(ctx, 0xf9000000 | base << 5 | a64_reg[R_10]); return; }
    for (unsigned j = 0; j < bytes; ++j) {
      a64_word(ctx, 0x39000000 | j << 10 | base << 5 | a64_reg[R_10]); /* strb w11, [base, #j] */
      if (j + 1 < bytes) a64_word(ctx, 0xd348fc00 | a64_reg[R_10] << 5 | a64_reg[R_10]); /* lsr x11, x11, #8 */
    }
    return;
  }
  if (bytes==8) { CODE(0x4c,0x89); x86_address(ctx, 10, 7, offset); return; } /* mov [rdi+offset], r10 */
  for (unsigned j=0;j<bytes;++j) {
    CODE(0x44,0x88); x86_address(ctx, 10, 7, offset+j); /* mov [rdi+offset+j], r10b */
    if (j+1<bytes) CODE(0x49,0xc1,0xea,8);
  }
}
static void allocation_preserve(BackendContext *ctx, bool restore) {
  for (unsigned r = 0; r < 4; ++r) {
    if (!(ctx->allocator_used & (1u << r))) continue;
    unsigned reg = allocation_hardware(ctx, r);
    if (ctx->a64) a64_frame_raw(ctx, restore ? A64_LDR : A64_STR, reg, ctx->allocator_save[r]);
    else x86_memory(ctx, restore ? 0x8b : 0x89, reg, 5, ctx->allocator_save[r]);
  }
}
/* Function epilogue: restore the caller frame and return. */
static void isa_return(BackendContext *ctx) {
  if (ctx->t32) { t32_return(ctx); return; }
  if (ctx->rv32) { r32_return(ctx); return; }
  if (ctx->rv64) { rv_return(ctx); return; }
  allocation_preserve(ctx, true);
  if (ctx->has_canary) tree_record_canary_fail(ctx, canary_emit_check(ctx));
  if (ctx->dwarf && !backend_dwarf_epilogue(ctx->dwarf,ctx->text.n)) ctx->text.failed=true;
  if (ctx->a64) {
    if (ctx->winarm64) {
      if (!ctx->unwind_frame_count || ctx->arm_epilogue_count >= 8*ctx->symbol_capacity) ctx->text.failed=true;
      else { uint32_t *e=ctx->arm_epilogues[ctx->arm_epilogue_count++]; e[0]=ctx->unwind_frame_count-1; e[1]=(uint32_t)ctx->text.n; }
    }
    a64_word(ctx, 0x910003bf); /* mov sp, x29 */
    a64_word(ctx, 0xa8c17bfd); /* ldp x29, x30, [sp], #16 */
    a64_word(ctx, 0xd65f03c0); /* ret */
    return;
  }
  /* Microsoft x64 RSI/RDI are callee-saved; isa_enter kept them in the home area. */
  if (ctx->win64) CODE(0x48, 0x8b, 0x75, 16, 0x48, 0x8b, 0x7d, 24);
  CODE(0xc9, 0xc3); /* leave; ret */
}
/* Function prologue with a frame of ctx->frame_bytes below FP. */
static void isa_enter(BackendContext *ctx) {
  if (ctx->bare_stack_checks) {
    bare_stack_check(ctx,ctx->frame_bytes + (ctx->t32 ? T32_PUSHED + 64 + 128 : ctx->rv32 ? 16 + R32_SAVED + 128 : 16 + 128));
    if (ctx->dwarf && !backend_dwarf_prologue(ctx->dwarf,ctx->text.n)) ctx->text.failed=true;
  }
  if (ctx->t32) { t32_enter(ctx); return; }
  if (ctx->rv32) { r32_enter(ctx); return; }
  if (ctx->rv64) { rv_enter(ctx); return; }
  if (ctx->a64) {
    if (ctx->winarm64) {
      if (ctx->unwind_frame_count >= ctx->symbol_capacity) { ctx->text.failed=true; return; }
      uint32_t *f=ctx->unwind_frames[ctx->unwind_frame_count++];
      f[0]=(uint32_t)ctx->text.n; f[2]=ctx->frame_bytes; f[3]=0; f[4]=0;
    }
    a64_word(ctx, 0xa9bf7bfd); /* stp x29, x30, [sp, #-16]! */
    a64_word(ctx, 0x910003fd); /* mov x29, sp */
    if (ctx->winarm64) {
      /* Touch every allocated page without clobbering incoming arguments. */
      uint32_t left=ctx->frame_bytes;
      while (left) {
        uint32_t chunk=left>4080?4080:left;
        a64_word(ctx,0xd10003ffu | chunk<<10);
        a64_word(ctx,0xf90003ffu); /* str xzr,[sp] */
        left-=chunk;
      }
      ctx->unwind_frames[ctx->unwind_frame_count-1][1]=(uint32_t)ctx->text.n-ctx->unwind_frames[ctx->unwind_frame_count-1][0];
    } else {
      a64_unix_stack_alloc(ctx, ctx->frame_bytes);
      if (ctx->has_canary) canary_emit_prologue(ctx);
    }
    allocation_preserve(ctx, false);
    return;
  }
  if (ctx->win64) {
    size_t start = ctx->text.n;
    if (ctx->unwind_frame_count >= ctx->symbol_capacity) { ctx->text.failed = true; return; }
    ctx->unwind_frame_count++;
    CODE(0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0x75, 16, 0x48, 0x89, 0x7d, 24);
    uint32_t *frame = ctx->unwind_frames[ctx->unwind_frame_count - 1];
    frame[0] = (uint32_t)start; frame[2] = ctx->frame_bytes; frame[3] = 3; frame[4] = 0; /* RSI, RDI */
    /* Windows commits stack one guard page at a time: probe large frames. */
    if (ctx->frame_bytes >= 4096) {
      byte(ctx, 0xb8); word(ctx, ctx->frame_bytes); /* mov eax, frame */
      if (!ctx->runtime_index[RUNTIME_CHKSTK]) ctx->runtime_index[RUNTIME_CHKSTK] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
      byte(ctx, 0xe8); relocate(ctx, ctx->runtime_index[RUNTIME_CHKSTK], R_X86_64_PLT32, -4); word(ctx, 0);
      CODE(0x48, 0x29, 0xc4); /* sub rsp, rax */
    } else { CODE(0x48, 0x81, 0xec); word(ctx, ctx->frame_bytes); }
    frame[1] = (uint32_t)(ctx->text.n - start);
    return;
  }
  CODE(0x55, 0x48, 0x89, 0xe5);
  x86_unix_stack_alloc(ctx, ctx->frame_bytes);
  if (ctx->has_canary) canary_emit_prologue(ctx);
  allocation_preserve(ctx, false);
}
/* [A, A + size) <- 0. */
static void isa_zero_fill(BackendContext *ctx, uint32_t size) {
  if (ctx->t32) { t32_zero_fill(ctx, size); return; }
  if (ctx->rv32) { r32_zero_fill(ctx, size); return; }
  if (ctx->rv64) { rv_imm(ctx,17,size);rv_move(ctx,12,10);size_t loop=ctx->text.n;rv_compare(ctx,17,0);size_t done=rv_branch(ctx,CC_E);rv_memory(ctx,true,0,12,0,0,false);rv_i(ctx,0x13,12,12,1,0);rv_i(ctx,0x13,17,17,-1,0);size_t back=rv_branch(ctx,-1);rv_patch(ctx,back,loop);rv_patch(ctx,done,ctx->text.n); return; }
  if (ctx->a64) {
    a64_immediate(ctx, A64_SCRATCH, size);
    a64_word(ctx, 0xaa0003f1); /* mov x17, x0 */
    a64_word(ctx, 0xb4000090); /* loop: cbz x16, done */
    a64_word(ctx, 0x3800163f); /* strb wzr, [x17], #1 */
    a64_word(ctx, 0xd1000610); /* sub x16, x16, #1 */
    a64_word(ctx, 0x17fffffd); /* b loop */
    return;
  }
  /* Bound code growth while avoiding byte-string setup for small objects.
     Unaligned x86 word stores touch exactly the requested bytes and use only
     the existing A/RDI clobbers. */
  if (size <= 128) {
    if (!size) return;
    CODE(0x48,0x89,0xc7,0x31,0xc0); /* mov rdi, rax; xor eax, eax */
    uint32_t at = 0;
    while (at < size) {
      unsigned remaining = size - at;
      unsigned width = remaining >= 8 ? 8 : remaining >= 4 ? 4 : remaining >= 2 ? 2 : 1;
      if (width == 8) byte(ctx, 0x48);
      else if (width == 2) byte(ctx, 0x66);
      byte(ctx, width == 1 ? 0x88 : 0x89); /* mov [rdi+at], a */
      if (!at) byte(ctx, 0x07);
      else { byte(ctx, 0x47); byte(ctx, (unsigned char)at); }
      at += width;
    }
    return;
  }
  CODE(0x48,0x89,0xc7,0x31,0xc0,0xb9); word(ctx, size); CODE(0xfc,0xf3,0xaa);
}
/* Small constant memmoves use word loads/stores instead of the expensive
   direction-flag byte-string path. Only RCX is scratch, matching isa_copy's
   existing clobbers; directional order preserves even one-byte overlaps. */
/* [base+at] with RCX as the register operand, in its shortest form. */
static void x86_copy_operand(BackendContext *ctx, unsigned base, uint32_t at) {
  if (!at) byte(ctx, 0x08 | base);
  else if (at < 128) { byte(ctx, 0x48 | base); byte(ctx, (unsigned char)at); }
  else { byte(ctx, 0x88 | base); word(ctx, at); }
}
static void x86_copy_words(BackendContext *ctx, uint32_t size, bool backward) {
  uint32_t at = backward ? size : 0, remaining = size;
  while (remaining) {
    unsigned width = remaining >= 8 ? 8 : remaining >= 4 ? 4 : remaining >= 2 ? 2 : 1;
    if (backward) at -= width;
    if (width == 8) byte(ctx, 0x48);
    else if (width == 2) byte(ctx, 0x66);
    byte(ctx, width == 1 ? 0x8a : 0x8b); x86_copy_operand(ctx, 6, at); /* mov rcx, [rsi+at] */
    if (width == 8) byte(ctx, 0x48);
    else if (width == 2) byte(ctx, 0x66);
    byte(ctx, width == 1 ? 0x88 : 0x89); x86_copy_operand(ctx, 7, at); /* mov [rdi+at], rcx */
    if (!backward) at += width;
    remaining -= width;
  }
}
/* Copy size bytes from A to the popped destination, preserving overlap like memmove. */
static void isa_copy(BackendContext *ctx, uint32_t size) {
  if (ctx->t32) { t32_copy(ctx, size); return; }
  if (ctx->rv32) { r32_copy(ctx, size); return; }
  if (ctx->rv64) { rv_copy(ctx,size); return; }
  isa_move(ctx, R_SI, R_A); isa_pop(ctx, R_DI);
  if (ctx->a64) {
    unsigned s = a64_reg[R_SI], d = a64_reg[R_DI];
    a64_immediate(ctx, A64_SCRATCH, size);
    a64_word(ctx, 0xeb00001f | s << 16 | d << 5); /* cmp dst, src */
    a64_word(ctx, 0x540000c9); /* b.ls forward */
    a64_word(ctx, 0xb4000150); /* backward: cbz x16, done */
    a64_word(ctx, 0xd1000610); /* sub x16, x16, #1 */
    a64_word(ctx, 0x38706800 | s << 5 | A64_SCRATCH2); /* ldrb w17, [src, x16] */
    a64_word(ctx, 0x38306800 | d << 5 | A64_SCRATCH2); /* strb w17, [dst, x16] */
    a64_word(ctx, 0x17fffffc); /* b backward */
    a64_word(ctx, 0xb40000b0); /* forward: cbz x16, done */
    a64_word(ctx, 0x38401400 | s << 5 | A64_SCRATCH2); /* ldrb w17, [src], #1 */
    a64_word(ctx, 0x38001400 | d << 5 | A64_SCRATCH2); /* strb w17, [dst], #1 */
    a64_word(ctx, 0xd1000610); /* sub x16, x16, #1 */
    a64_word(ctx, 0x17fffffc); /* b forward */
    return;
  }
  if (size <= 64) {
    if (!size) return;
    CODE(0x48,0x39,0xf7,0x0f,0x86); size_t forward=ctx->text.n; word(ctx,0);
    x86_copy_words(ctx,size,true);
    byte(ctx,0xe9); size_t done=ctx->text.n; word(ctx,0);
    patch_word(ctx,forward,(uint32_t)(ctx->text.n-forward-4));
    x86_copy_words(ctx,size,false);
    patch_word(ctx,done,(uint32_t)(ctx->text.n-done-4));
    return;
  }
  CODE(0xb9); word(ctx, size);
  CODE(0x48,0x39,0xf7,0x0f,0x86); size_t forward=ctx->text.n; word(ctx, 0);
  /* A higher destination only needs backwards copying when ranges overlap. */
  CODE(0x48,0x8d,0x8e); word(ctx,size); /* lea rcx, [rsi+size] */
  CODE(0x48,0x39,0xcf,0xb9); word(ctx,size); /* cmp rdi, rcx; mov ecx, size */
  CODE(0x0f,0x83); size_t disjoint=ctx->text.n; word(ctx,0);
  if (size) { CODE(0x48,0x81,0xc6); word(ctx, size-1); CODE(0x48,0x81,0xc7); word(ctx, size-1); }
  CODE(0xfd,0xf3,0xa4,0xfc,0xe9); size_t done=ctx->text.n; word(ctx, 0);
  patch_word(ctx, forward,(uint32_t)(ctx->text.n-forward-4));
  patch_word(ctx, disjoint,(uint32_t)(ctx->text.n-disjoint-4)); CODE(0xfc,0xf3,0xa4);
  patch_word(ctx, done,(uint32_t)(ctx->text.n-done-4));
}
/* Copy size bytes from A to the popped destination when the two cannot
   overlap, as when A is constant data. */
static void isa_copy_disjoint(BackendContext *ctx, uint32_t size) {
  if (ctx->rv32 || ctx->t32) { isa_copy(ctx, size); return; }
  if (ctx->rv64 || ctx->a64 || size > 64) { isa_copy(ctx, size); return; }
  isa_move(ctx, R_SI, R_A); isa_pop(ctx, R_DI);
  x86_copy_words(ctx, size, false);
}
/* A <- A + delta (delta is 1 or -1); loop counters never overflow here. */
static void isa_step(BackendContext *ctx, int delta) {
  if (ctx->t32) { t32_step(ctx, delta); return; }
  if (ctx->rv32) { r32_step(ctx, delta); return; }
  if (ctx->rv64) { rv_i(ctx,0x13,10,10,delta,0); return; }
  if (ctx->a64) { a64_word(ctx, (delta > 0 ? 0x91000400 : 0xd1000400)); return; }
  CODE(0x48,0xff); byte(ctx, delta > 0 ? 0xc0 : 0xc8);
}
/* A <- A + [FP + offset]. */
static void isa_add_frame(BackendContext *ctx, uint32_t offset) {
  if (ctx->t32) { t32_add_frame(ctx, offset); return; }
  if (ctx->rv32) { r32_add_frame(ctx, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,false,6,8,(int32_t)offset,3,false);rv_r(ctx,0x33,10,10,6,0,0); return; }
  int assigned = allocation_register(ctx, offset);
  if (assigned >= 0) {
    unsigned reg = allocation_hardware(ctx, (unsigned)assigned);
    if (ctx->a64) a64_word(ctx, 0x8b000000 | reg << 16);
    else { CODE(0x4c, 0x01); byte(ctx, 0xc0 | (reg & 7) << 3); }
    return;
  }
  if (ctx->a64) { a64_frame_raw(ctx, A64_LDR, A64_SCRATCH, offset); a64_word(ctx, 0x8b100000); return; }
  CODE(0x48,0x03,0x85); word(ctx, offset);
}
/* Save the hidden result pointer register on entry. */
static void isa_store_result_pointer(BackendContext *ctx, uint32_t offset) {
  if (ctx->t32) { t32_store_result_pointer(ctx, offset); return; }
  if (ctx->rv32) { r32_store_result_pointer(ctx, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,true,10,8,(int32_t)offset,3,false); return; }
  if (ctx->a64) { a64_frame_raw(ctx, A64_STR, 8, offset); return; }
  x86_memory(ctx, 0x89, ctx->win64 ? 1 : 7, 5, offset);
}
/* [FP + offset] <- incoming argument register cls (GP index or 8 + FP index). */
static void isa_store_argument(BackendContext *ctx, int cls, uint32_t offset) {
  if (ctx->t32) { t32_store_argument(ctx, cls, offset); return; }
  if (ctx->rv32) { r32_store_argument(ctx, cls, offset); return; }
  if (ctx->rv64) { rv_memory(ctx,false,6,2,cls>=8?64+(cls%8)*8:cls*8,3,false);rv_memory(ctx,true,6,8,(int32_t)offset,3,false); return; }
  int assigned = allocation_register(ctx, offset);
  if (assigned >= 0) {
    if (cls >= 8) { ctx->text.failed = true; return; }
    allocation_move(ctx, allocation_hardware(ctx, (unsigned)assigned),
                    ctx->a64 ? (unsigned)cls : x86_argument_register(ctx, cls));
    return;
  }
  if (ctx->a64) {
    if (cls >= 8) { a64_word(ctx, 0x9e660000 | (unsigned)(cls - 8) << 5 | A64_SCRATCH); a64_frame_raw(ctx, A64_STR, A64_SCRATCH, offset); }
    else a64_frame_raw(ctx, A64_STR, (unsigned)cls, offset);
    return;
  }
  if (cls>=8) { CODE(0x66,0x48,0x0f,0x7e); byte(ctx, 0xc0+8*(unsigned)(cls-8)); CODE(0x48,0x89,0x85); word(ctx, offset); return; }
  x86_memory(ctx, 0x89, x86_argument_register(ctx, cls), 5, offset);
}
/* A <- incoming argument register cls. */
static void isa_argument_to_a(BackendContext *ctx, int cls) {
  if (ctx->t32) { t32_argument_to_a(ctx, cls); return; }
  if (ctx->rv32) { r32_argument_to_a(ctx, cls); return; }
  if (ctx->rv64) { rv_memory(ctx,false,10,2,cls>=8?64+(cls%8)*8:cls*8,cls>=16?6:3,false); return; }
  if (ctx->a64) {
    if (cls >= 8) a64_word(ctx, 0x9e660000 | (unsigned)(cls - 8) << 5);
    else a64_word(ctx, 0xaa0003e0 | (unsigned)cls << 16);
    return;
  }
  if (cls>=8) { CODE(0x66,0x48,0x0f,0x7e);byte(ctx, 0xc0+8*(unsigned)(cls-8)); return; }
  unsigned reg = x86_argument_register(ctx, cls); /* mov rax, reg */
  byte(ctx, 0x48 | (reg >= 8) << 2); byte(ctx, 0x89); byte(ctx, 0xc0 | (reg & 7) << 3);
}
/* Run-once flag at [A]: branch (returned slot) when already set, else set it. */
static size_t isa_once(BackendContext *ctx) {
  if (ctx->t32) return t32_once(ctx);
  if (ctx->rv32) return r32_once(ctx);
  if (ctx->rv64) { rv_memory(ctx,false,6,10,0,4,false);rv_compare(ctx,6,0);size_t done=rv_branch(ctx,CC_NE);rv_imm(ctx,6,1);rv_memory(ctx,true,6,10,0,0,false);return done; }
  if (ctx->a64) {
    a64_word(ctx, 0x39400010); /* ldrb w16, [x0] */
    a64_word(ctx, 0x7100021f); /* cmp w16, #0 */
    size_t done = a64_branch(ctx, CC_NE);
    a64_word(ctx, 0x52800030); /* mov w16, #1 */
    a64_word(ctx, 0x39000010); /* strb w16, [x0] */
    return done;
  }
  CODE(0x80,0x38,0,0x0f,0x85); size_t done=ctx->text.n; word(ctx,0); CODE(0xc6,0x00,1);
  return done;
}
