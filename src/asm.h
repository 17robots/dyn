#ifndef DYN_ASM_H
#define DYN_ASM_H
/* The built-in assembler: a text parser over an instruction table for each
   architecture (x86-64 in Intel syntax, AArch64, RV64, RV32 and Thumb-2).
   Each table entry gives the mnemonic, its operand forms, what it reads and
   writes (operands and fixed registers), its memory effect and whether it
   ends control flow; #asm takes those facts from here, and .S files and
   --emit-asm use the same tables. Plain C, no compiler state. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { ASM_X86_64, ASM_AARCH64, ASM_RISCV64, ASM_RISCV32, ASM_THUMB, ASM_ARCH_COUNT } AsmArch;

/* Register classes. Numbers are the architecture's own encodings. */
enum { ASM_CLASS_NONE, ASM_CLASS_GPR, ASM_CLASS_FPR, ASM_CLASS_CONTROL, ASM_CLASS_SYSTEM };
/* Operand kinds after parsing. A hole is a "{}" the compiler fills. */
enum { ASM_OPERAND_NONE, ASM_OPERAND_REG, ASM_OPERAND_IMM, ASM_OPERAND_MEM, ASM_OPERAND_SYMBOL,
       ASM_OPERAND_LABEL, ASM_OPERAND_HOLE, ASM_OPERAND_SPECIAL,
       /* Pseudo instructions of a .S file (entry NULL): bytes (imm: offset in
          the block's data, addend: size; or a symbol's address with
          operands[1].imm its addend), a fill (imm: byte, addend: size) and an
          alignment (imm: bytes, reg: 1 for code, addend: fill byte). */
       ASM_OPERAND_DATA, ASM_OPERAND_FILL, ASM_OPERAND_ALIGN };
/* What an operand position does: read, write or both. */
enum { ASM_ACCESS_NONE = 0, ASM_ACCESS_READ = 1, ASM_ACCESS_WRITE = 2, ASM_ACCESS_READ_WRITE = 3 };
/* Memory effect of an instruction. */
enum { ASM_MEMORY_NONE = 0, ASM_MEMORY_READ = 1, ASM_MEMORY_WRITE = 2, ASM_MEMORY_READ_WRITE = 3 };
/* Control flow: falls through, ends it (ret, mret, jmp), jumps to a label
   or falls through (conditional), calls. */
enum { ASM_FLOW_NEXT, ASM_FLOW_END, ASM_FLOW_BRANCH, ASM_FLOW_JUMP, ASM_FLOW_CALL };
/* Relocation kinds the encoder asks for (mapped to ELF types per target). */
enum { ASM_RELOC_NONE, ASM_RELOC_X86_PC32, ASM_RELOC_X86_PLT32, ASM_RELOC_X86_64, ASM_RELOC_X86_32,
       ASM_RELOC_A64_CALL26, ASM_RELOC_A64_JUMP26, ASM_RELOC_A64_ADR_PAGE21, ASM_RELOC_A64_ADD_LO12,
       ASM_RELOC_A64_ABS64, ASM_RELOC_A64_ABS32,
       ASM_RELOC_RV_CALL, ASM_RELOC_RV_JAL, ASM_RELOC_RV_BRANCH, ASM_RELOC_RV_PCREL_HI20,
       ASM_RELOC_RV_PCREL_LO12_I, ASM_RELOC_RV_PCREL_LO12_S, ASM_RELOC_RV_HI20, ASM_RELOC_RV_LO12_I,
       ASM_RELOC_RV_64, ASM_RELOC_RV_32,
       ASM_RELOC_ARM_THM_CALL, ASM_RELOC_ARM_THM_JUMP24, ASM_RELOC_ARM_ABS32, ASM_RELOC_ARM_THM_MOVW,
       ASM_RELOC_ARM_THM_MOVT };

typedef struct {
  uint8_t kind, cls, width;
  int16_t reg;          /* REG, MEM base; -1 none */
  int16_t index;        /* MEM index register (x86), -1 none */
  uint8_t scale;        /* MEM scale (x86) */
  uint8_t mem_width;    /* x86 "dword ptr": access width in bits, 0 unknown */
  int16_t hole;         /* HOLE, or the hole in a MEM base / index / displacement */
  int16_t index_hole, disp_hole;
  int64_t imm;          /* IMM, MEM displacement, SPECIAL value (CSR, system register, fence set) */
  int32_t label;        /* LABEL: GNU local number */
  char direction;       /* LABEL: 'f' or 'b' */
  bool writeback;       /* a64 pre-index [x0, #8]!, thumb ldm writeback */
  bool post;            /* a64 post-index [x0], #8 */
  char symbol[96];      /* SYMBOL */
  int64_t addend;
} AsmOperand;

/* One table entry: the mnemonic, its operand pattern and its effects.
   `pattern` uses one letter per operand (see each architecture's table);
   `access` one of r w x (read-write) or - per operand. */
typedef struct {
  const char *mnemonic;
  const char *pattern;
  const char *access;
  uint8_t format;       /* encoder routine */
  uint32_t opcode;      /* fixed bits or opcode bytes */
  uint32_t extra;       /* format-specific: x86 ModRM reg digit / prefix flags, widths */
  uint8_t memory, flow;
  uint64_t reads, writes; /* fixed registers (bit = register number) */
  uint8_t width;        /* operand width in bits for register operands; 0 = from the operands */
  bool sets_sp;         /* writes the stack pointer as an implicit effect */
} AsmEntry;

typedef struct {
  const AsmEntry *entry;
  AsmOperand operands[6];
  uint8_t count;
  bool lock;            /* x86 lock prefix */
  bool wide;            /* Thumb .w: the 32-bit encoding */
  bool file;            /* from a .S file: a jump may name a symbol */
  uint32_t line;        /* 1-based line in the block or file */
} AsmInstruction;

/* What the compiler knows about each hole before choosing registers. */
enum { ASM_HOLE_VALUE, ASM_HOLE_CONSTANT, ASM_HOLE_FUNCTION };
typedef struct {
  uint8_t kind;
  uint8_t width;        /* bits of the Dyn value: 8, 16, 32 or 64 */
  int64_t value;        /* CONSTANT */
  bool assignable;      /* the operand is a place an output can go to */
  uint8_t constant;     /* CONSTANT: how asm_parse's first tries may place it */
} AsmHoleInfo;
enum { ASM_CONSTANT_ANY, ASM_CONSTANT_EXACT /* a register of its width */, ASM_CONSTANT_IMMEDIATE };

/* The facts #asm needs about a hole after matching. */
typedef struct {
  uint8_t access;       /* ASM_ACCESS_* over every use */
  uint8_t as;           /* ASM_OPERAND_REG, _IMM or _SYMBOL */
  uint8_t width;        /* register width the instruction uses */
  int16_t fixed;        /* the register the instruction requires, -1 any */
  uint8_t cls;
  uint32_t instruction; /* index in AsmBlock.instructions of the one it is in */
} AsmHoleUse;

typedef struct {
  AsmArch arch;
  AsmInstruction *instructions;
  size_t count, capacity;
  AsmHoleUse holes[32];
  size_t hole_count;
  uint64_t reads, writes;   /* fixed registers read and written, every instruction */
  uint8_t memory;
  bool ends_flow;           /* the last instruction ends control flow */
  bool has_call, writes_sp, jumps_out;
  const unsigned char *data; /* A .S section's bytes for its DATA items. */
  char error[256];
  uint32_t error_line;
  /* A width mismatch: the hole, the width the instruction needs, its mnemonic. */
  int error_hole;
  uint8_t error_width;
  char error_mnemonic[32];
} AsmBlock;

/* A concrete value for each hole when encoding. */
typedef struct {
  uint8_t as;           /* ASM_OPERAND_REG, _IMM or _SYMBOL */
  int16_t reg;
  int64_t imm;
  const char *symbol;
} AsmHoleValue;

typedef struct {
  uint32_t offset;      /* within the encoded bytes */
  uint8_t kind;         /* ASM_RELOC_* */
  char symbol[96];
  int64_t addend;
} AsmFixup;

typedef struct {
  unsigned char *bytes;
  size_t count, capacity;
  AsmFixup *fixups;
  size_t fixup_count, fixup_capacity;
  bool failed;
  bool borrowed;
} AsmOutput;

AsmArch asm_arch_for(const char *target_arch);
/* The kernel a system call instruction enters (a target's kernel field). */
typedef enum { ASM_KERNEL_LINUX, ASM_KERNEL_DARWIN, ASM_KERNEL_WINDOWS, ASM_KERNEL_NONE } AsmKernel;
AsmKernel asm_kernel_for(const char *target_kernel);
/* Registers the block's system calls write beyond their table entries,
   which hold Linux's (x86-64 syscall rax, rcx, r11; AArch64 svc x0;
   RISC-V ecall a0): macOS returns a second word in rdx or x1, SBI firmware
   and an unknown bare-metal kernel in a1, x1 or rdx, and Windows, which
   documents no system call interface, may change every volatile register. */
uint64_t asm_kernel_writes(const AsmBlock *block, AsmKernel kernel);
const char *asm_arch_name(AsmArch arch);
/* Parses and matches a block of lines; holes refer to infos[0..hole_count).
   On failure returns false with block->error and block->error_line. */
bool asm_parse(AsmArch arch, const char *const *lines, const size_t *lengths, size_t line_count,
               const AsmHoleInfo *infos, size_t hole_count, AsmBlock *block);
/* Encodes a parsed block with concrete hole values; local labels resolve
   inside the block. Appends to out. */
bool asm_encode(const AsmBlock *block, const AsmHoleValue *values, AsmOutput *out, char *error, size_t capacity);
void asm_block_free(AsmBlock *block);
/* Whether the value a place holds before the block is used, given the holes
   (bit h for hole h) that name it: some path from the block's start reaches
   a read of it, or the block's end when the block writes it, without
   passing an instruction that writes it. An instruction reads its operands
   before it writes them (`add {}, {}, {}` with x, x, y reads x), and a
   write a branch can skip leaves the old value as the result. */
bool asm_old_value_needed(const AsmBlock *block, uint32_t holes);
void asm_output_free(AsmOutput *out);
/* A register's name for the given width (x86: rax/eax/ax/al), or NULL. */
const char *asm_register_name(AsmArch arch, int reg, unsigned width);
/* Which architecture a mnemonic belongs to, for "instruction from another
   architecture" errors; ASM_ARCH_COUNT when none. */
AsmArch asm_mnemonic_arch(const char *mnemonic, AsmArch except);
/* Disassembles one instruction at bytes for --emit-asm; returns its size and
   writes its text, or 0 when the table has no match. */
size_t asm_disassemble(AsmArch arch, const unsigned char *bytes, size_t size, uint64_t address, char *text,
                       size_t capacity);
/* Table access for tests and coverage reports. */
size_t asm_table_size(AsmArch arch);
const AsmEntry *asm_table_entry(AsmArch arch, size_t index);
/* The stack pointer's register number. */
int asm_stack_pointer(AsmArch arch);
/* Assembles a .S file (docs/guide/bare-metal.md "Assembly files"): labels,
   instructions and the common directives, no C preprocessor and no macros.
   Writes an ELF relocatable object (ELF32 for riscv32 and Thumb) with the
   given e_flags to *object (free() it). On failure returns false with
   "path:line: error: message" in error. .incbin names are relative to the
   file's directory. */
bool asm_assemble_file(AsmArch arch, uint32_t elf_flags, const char *path, const char *text, size_t length,
                       unsigned char **object, size_t *object_size, char *error, size_t capacity);
#endif
