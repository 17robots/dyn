#ifndef DYN_ASM_INTERNAL_H
#define DYN_ASM_INTERNAL_H

#include "asm.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct ArchOps {
  bool (*operand)(AsmBlock *, uint32_t line, const char *text, size_t length, AsmOperand *out, int *next_hole);
  bool (*match)(const AsmEntry *, AsmInstruction *, const AsmHoleInfo *, size_t, AsmHoleUse *);
  size_t (*size)(const AsmInstruction *, const AsmHoleValue *, int64_t distance, bool known);
  bool (*encode)(const AsmInstruction *, const AsmHoleValue *, int64_t label_offset, bool label_known, AsmOutput *,
                 char *error, size_t capacity);
  const AsmEntry *table;
  size_t table_size;
  const char comment;
  int stack_pointer;
} ArchOps;

typedef struct {
  bool (*find)(void *context, const char *name, int32_t *number, char *direction);
  void *context;
} AsmFileLabels;

bool asm_fail(AsmBlock *b, uint32_t line, const char *format, ...);
bool asm_emit_byte(AsmOutput *o, unsigned value);
void asm_emit16(AsmOutput *o, uint32_t value);
void asm_emit32(AsmOutput *o, uint32_t value);
bool asm_fixup(AsmOutput *o, uint32_t offset, uint8_t kind, const char *symbol, int64_t addend);
size_t asm_lower_word(const char *text, size_t length, char *out, size_t capacity);
bool asm_word_is(const char *text, size_t length, const char *word);
void asm_trim(const char **text, size_t *length);
bool asm_parse_integer(const char *text, size_t length, int64_t *value);
bool asm_parse_local_label(const char *text, size_t length, int32_t *label, char *direction);
bool asm_parse_symbol(const char *text, size_t length, char *out, size_t capacity, int64_t *addend);
size_t asm_split_operands(const char *text, size_t length, const char **starts, size_t *lengths, size_t max);
bool asm_parse_hole(const char *text, size_t length, int *next_hole, int16_t *hole);
const ArchOps *asm_ops_for(AsmArch arch);
bool asm_add_instruction(AsmBlock *b, AsmInstruction *in);
bool asm_add_label(AsmBlock *b, int32_t number, uint32_t line);
bool asm_parse_piece(AsmBlock *b, const ArchOps *o, const char *piece, size_t n, uint32_t line,
                     const AsmHoleInfo *infos, size_t hole_count, int *next_hole, const AsmFileLabels *labels);
bool asm_check_jumps(AsmBlock *b, const char *where);
uint8_t asm_data_relocation(AsmArch arch, unsigned bytes);
bool asm_encode_layout(const AsmBlock *b, const AsmHoleValue *values, AsmOutput *out, char *error, size_t capacity,
                       int64_t **offsets_out);

extern const ArchOps asm_rv64_ops;
extern const ArchOps asm_rv32_ops;
extern const ArchOps asm_a64_ops;
extern const ArchOps asm_x86_ops;
extern const ArchOps asm_t32_ops;

extern const char *const asm_rv_names[32];
extern const char *const asm_t32_names[16];

size_t asm_rv_disassemble(bool rv32, const unsigned char *bytes, size_t size, uint64_t address, char *text, size_t capacity);
size_t asm_a64_disassemble(const unsigned char *bytes, size_t size, uint64_t address, char *text, size_t capacity);
size_t asm_x86_disassemble(const unsigned char *bytes, size_t size, uint64_t address, char *text, size_t capacity);
size_t asm_t32_disassemble(const unsigned char *bytes, size_t size, uint64_t address, char *text, size_t capacity);

const char *asm_a64_register_name(int reg, unsigned width);
const char *asm_x86_register_name(int reg, unsigned width);

static inline bool hole_as_register(const AsmHoleInfo *infos, size_t count, int16_t hole, uint8_t width, uint8_t cls,
                                    AsmHoleUse *uses, uint8_t access) {
  if (hole < 0 || (size_t)hole >= count) return false;
  const AsmHoleInfo *info = &infos[hole];
  if (info->kind == ASM_HOLE_FUNCTION || info->constant == ASM_CONSTANT_IMMEDIATE) return false;
  if (width && info->width && (info->kind == ASM_HOLE_VALUE || info->constant == ASM_CONSTANT_EXACT) && info->width != width)
    return false;
  uses[hole].as = ASM_OPERAND_REG;
  uses[hole].access |= access;
  uses[hole].cls = cls;
  if (width) uses[hole].width = width;
  return true;
}

static inline bool hole_as_immediate(const AsmHoleInfo *infos, size_t count, int16_t hole, int64_t low, int64_t high,
                                     AsmHoleUse *uses) {
  if (hole < 0 || (size_t)hole >= count) return false;
  const AsmHoleInfo *info = &infos[hole];
  if (info->kind != ASM_HOLE_CONSTANT || info->value < low || info->value > high) return false;
  uses[hole].as = ASM_OPERAND_IMM;
  uses[hole].access |= ASM_ACCESS_READ;
  return true;
}

static inline uint8_t access_of(const AsmEntry *e, size_t k) {
  char c = e->access[k];
  return c == 'r' ? ASM_ACCESS_READ : c == 'w' ? ASM_ACCESS_WRITE : c == 'x' ? ASM_ACCESS_READ_WRITE : 0;
}

#endif
