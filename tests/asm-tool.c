/* Assembles lines from stdin with the built-in assembler (tests/assembler.py):
     asm-tool ARCH          one instruction per line -> "hex bytes" or "error: ..."
     asm-tool ARCH -d       hex bytes per line -> disassembly, or "?" when unknown
     asm-tool ARCH -l       prints every table entry: mnemonic pattern access
     asm-tool ARCH -w KERNEL  stdin is one block (no operands); prints the
                            fixed registers it writes on KERNEL (linux,
                            darwin, windows or none) as hex, and its memory effect
     asm-tool ARCH -f IN.S OUT.o [FLAGS]   assembles a .S file into an object */
#include "asm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  AsmArch arch = asm_arch_for(argv[1]);
  if (arch == ASM_ARCH_COUNT) return 2;
  bool decode = argc > 2 && !strcmp(argv[2], "-d"), list = argc > 2 && !strcmp(argv[2], "-l");
  if (argc > 4 && !strcmp(argv[2], "-f")) {
    FILE *in = fopen(argv[3], "rb");
    if (!in) return 2;
    static char text[1 << 22];
    size_t length = fread(text, 1, sizeof(text), in);
    fclose(in);
    unsigned char *object;
    size_t size;
    char error[512];
    uint32_t flags = argc > 5 ? (uint32_t)strtoul(argv[5], NULL, 0) : 0;
    if (!asm_assemble_file(arch, flags, argv[3], text, length, &object, &size, error, sizeof(error))) {
      fprintf(stderr, "%s\n", error);
      return 1;
    }
    FILE *out = fopen(argv[4], "wb");
    if (!out || fwrite(object, 1, size, out) != size) return 2;
    fclose(out);
    free(object);
    return 0;
  }
  if (argc > 3 && !strcmp(argv[2], "-w")) {
    static char text[1 << 16];
    size_t length = fread(text, 1, sizeof(text) - 1, stdin);
    text[length] = 0;
    const char *lines[256];
    size_t count = 0;
    for (char *p = text; *p && count < 256;) {
      lines[count++] = p;
      char *end = strchr(p, '\n');
      if (!end) break;
      *end = 0;
      p = end + 1;
    }
    AsmBlock block;
    if (!asm_parse(arch, lines, NULL, count, NULL, 0, &block)) {
      printf("error: %s\n", block.error);
      asm_block_free(&block);
      return 1;
    }
    uint64_t writes = block.writes | asm_kernel_writes(&block, asm_kernel_for(argv[3]));
    printf("%llx %u\n", (unsigned long long)writes, (unsigned)block.memory);
    asm_block_free(&block);
    return 0;
  }
  if (list) {
    for (size_t i = 0; i < asm_table_size(arch); ++i) {
      const AsmEntry *e = asm_table_entry(arch, i);
      printf("%s\t%s\t%s\t%u\t%u\t%u\n", e->mnemonic, e->pattern, e->access, e->extra, e->width, e->format);
    }
    return 0;
  }
  char line[4096];
  while (fgets(line, sizeof(line), stdin)) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (decode) {
      unsigned char bytes[16];
      size_t count = 0;
      for (char *p = line; *p && count < sizeof(bytes);) {
        while (*p == ' ') ++p;
        if (!*p) break;
        bytes[count++] = (unsigned char)strtoul(p, &p, 16);
      }
      char text[256], all[1024] = "";
      size_t at = 0, written = 0;
      while (at < count) {
        size_t used = asm_disassemble(arch, bytes + at, count - at, at, text, sizeof(text));
        if (!used) break;
        written += (size_t)snprintf(all + written, sizeof(all) - written, "%s%s", at ? " ; " : "", text);
        at += used;
      }
      if (at == count && count) printf("%s\n", all);
      else printf("?\n");
      fflush(stdout);
      continue;
    }
    /* "a ; b" lines are blocks (labels work inside one line). */
    const char *lines[1] = {line};
    AsmBlock block;
    if (!asm_parse(arch, lines, NULL, 1, NULL, 0, &block)) {
      printf("error: %s\n", block.error);
      asm_block_free(&block);
      fflush(stdout);
      continue;
    }
    AsmOutput out = {0};
    char error[256];
    if (!asm_encode(&block, NULL, &out, error, sizeof(error))) printf("error: %s\n", error);
    else {
      for (size_t i = 0; i < out.count; ++i) printf("%s%02x", i ? " " : "", out.bytes[i]);
      for (size_t i = 0; i < out.fixup_count; ++i)
        printf(" | reloc %u %s%+lld @%u", out.fixups[i].kind, out.fixups[i].symbol, (long long)out.fixups[i].addend,
               out.fixups[i].offset);
      printf("\n");
    }
    asm_output_free(&out);
    asm_block_free(&block);
    fflush(stdout);
  }
  return 0;
}
