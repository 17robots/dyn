#include "board.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define DCF_IMPLEMENTATION
#include "../vendor/dcf/dcf.h"
#include "boards.inc"

void dyn_runtime_objects(const char *target, const char *kernel, const char *arch, const DynBoard *board,
                         bool release, DynRuntimeObjects *o) {
  memset(o, 0, sizeof(*o));
  bool a64 = !strcmp(arch, "aarch64"), x64 = !strcmp(arch, "x86_64"), rv64 = !strcmp(arch, "riscv64");
  if (!strcmp(kernel, "windows")) {
    snprintf(o->start, sizeof(o->start), "dynrt_windows%s_start.o", a64 ? "_arm64" : "");
    snprintf(o->support, sizeof(o->support), "dynrt_windows%s_support.o", a64 ? "_arm64" : "");
    return;
  }
  if (!strcmp(kernel, "darwin")) {
    snprintf(o->start, sizeof(o->start), "dynrt_macos%s_start.o", x64 ? "_x64" : "");
    snprintf(o->support, sizeof(o->support), "dynrt_macos%s_support.o", x64 ? "_x64" : "");
    return;
  }
  const char *mode = release ? "_release" : "_start";
  if (strcmp(kernel, "none")) {
    /* Linux and Android: x86-64's objects have no architecture in the name. */
    const char *name = a64 ? "_aarch64" : rv64 ? "_riscv64" : "";
    snprintf(o->start, sizeof(o->start), "dynrt%s%s.o", name, mode);
    snprintf(o->support, sizeof(o->support), "dynrt%s_support.o", name);
    return;
  }
  /* Bare metal: dynrt_<target>[_sbi]{_start,_release,_hooks,_hooks_release}.o,
     with the support object of the architecture or of a soft-float or
     board-specific target. NUCLEO-H753ZI has its own runtime whatever the
     board says. */
  bool nucleo = !strcmp(target, "thumbv7em-none-nucleo-h753zi");
  bool soft = strstr(target, "-soft") != NULL;
  char base[64];
  if (nucleo) snprintf(base, sizeof(base), "dynrt_nucleo_h753zi");
  else snprintf(base, sizeof(base), "dynrt_%s%s", target, board && board->supervisor ? "_sbi" : "");
  for (char *c = base; *c; ++c)
    if (*c == '-') *c = '_';
  bool hooks = board && !nucleo && board->runtime_none;
  snprintf(o->start, sizeof(o->start), "%s%s.o", base, hooks ? (release ? "_hooks_release" : "_hooks") : mode);
  if (nucleo) snprintf(o->support, sizeof(o->support), "dynrt_nucleo_h753zi_support.o");
  else if (soft) snprintf(o->support, sizeof(o->support), "dynrt_%.40s_support.o", target);
  else snprintf(o->support, sizeof(o->support), "dynrt_%.40s_none_support.o", arch);
  for (char *c = o->support; *c; ++c)
    if (*c == '-') *c = '_';
  /* An EFI image with runtime "dyn" starts with the UEFI start runtime and
     links its firmware calls. */
  if (board && !nucleo && board->efi_image && !board->runtime_none) {
    snprintf(o->start, sizeof(o->start), "dynrt_%s_uefi%s.o", a64 ? "aarch64" : "x86_64", mode);
    snprintf(o->firmware, sizeof(o->firmware), "dynrt_%s_uefi_support.o", a64 ? "aarch64" : "x86_64");
  }
}

static char *join_lines(const char *const *lines, size_t *length) {
  size_t total = 0;
  for (size_t i = 0; lines[i]; ++i) total += strlen(lines[i]);
  char *text = malloc(total + 1);
  if (!text) return NULL;
  size_t at = 0;
  for (size_t i = 0; lines[i]; ++i) {
    size_t n = strlen(lines[i]);
    memcpy(text + at, lines[i], n);
    at += n;
  }
  text[at] = 0;
  *length = at;
  return text;
}
static bool board_error(const char *path, unsigned line, unsigned column, const char *format, ...) {
  char message[512];
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(message, sizeof(message), format, arguments);
  va_end(arguments);
  if (line) fprintf(stderr, "%s:%u:%u: error: %s\n", path, line, column, message);
  else fprintf(stderr, "%s: error: %s\n", path, message);
  return false;
}
static char *copy_string(const dcf_value *value) {
  size_t length = 0;
  const char *text = dcf_string(value, &length);
  char *copy = malloc(length + 1);
  if (copy) {
    memcpy(copy, text, length);
    copy[length] = 0;
  }
  return copy;
}
static bool is(const dcf_value *value, const char *text) {
  size_t length = 0;
  const char *s = dcf_string(value, &length);
  return length == strlen(text) && !memcmp(s, text, length);
}
static uint64_t text_hash(const char *text, size_t length) {
  uint64_t hash = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < length; ++i) hash = (hash ^ (unsigned char)text[i]) * UINT64_C(1099511628211);
  return hash;
}
/* The region a value names, or -1 after reporting it. */
static int region_named(const char *path, const DynBoard *board, const dcf_value *value, const char *key) {
  for (size_t i = 0; i < board->region_count; ++i)
    if (is(value, board->regions[i].name)) return (int)i;
  board_error(path, value->line, value->column, "%s: no memory region is named \"%s\"", key, dcf_string(value, NULL));
  return -1;
}
static bool names(const char *path, const dcf_value *list, DynBoardName **out, size_t *count) {
  *count = dcf_length(list);
  *out = *count ? calloc(*count, sizeof(**out)) : NULL;
  if (*count && !*out) return board_error(path, 0, 0, "out of memory");
  size_t i = 0;
  for (const dcf_value *item = list->kind == DCF_LIST ? list->first : NULL; item; item = item->next, ++i) {
    if (!item->length) return board_error(path, item->line, item->column, "an empty name");
    (*out)[i] = (DynBoardName){copy_string(item), item->line, item->column};
    if (!(*out)[i].text) return board_error(path, 0, 0, "out of memory");
  }
  return true;
}
static bool target_known(const char *target) {
  static const char *const known[] = {"riscv64-none", "riscv32-none", "riscv32-none-soft", "thumbv7em-none",
                                      "thumbv7em-none-soft", "x86_64-none", "aarch64-none"};
  for (size_t i = 0; i < sizeof(known) / sizeof(*known); ++i)
    if (!strcmp(target, known[i])) return true;
  return false;
}
static bool board_read(const char *path, const dcf_value *root, DynBoard *b) {
  const dcf_value *target = dcf_get(root, "target");
  b->target = copy_string(target);
  b->entry = copy_string(dcf_get(root, "entry"));
  if (!b->target || !b->entry) return board_error(path, 0, 0, "out of memory");
  b->supervisor = is(dcf_get(root, "privilege"), "supervisor");
  b->runtime_none = is(dcf_get(root, "runtime"), "none");
  b->no_float = is(dcf_get(root, "float"), "none");
  if (b->supervisor && strcmp(b->target, "riscv64-none")) {
    const dcf_value *v = dcf_get(root, "privilege");
    return board_error(path, v->line, v->column, "privilege: supervisor needs target riscv64-none");
  }
  if (!b->runtime_none && strcmp(b->entry, "_start")) {
    const dcf_value *v = dcf_get(root, "entry");
    return board_error(path, v->line, v->column, "entry: runtime \"dyn\" starts at its own _start");
  }
  const dcf_value *memory = dcf_get(root, "memory");
  b->region_count = dcf_length(memory);
  b->regions = calloc(b->region_count, sizeof(*b->regions));
  if (!b->regions) return board_error(path, 0, 0, "out of memory");
  size_t r = 0;
  for (const dcf_value *item = memory->first; item; item = item->next, ++r) {
    DynBoardRegion *region = &b->regions[r];
    const dcf_value *name = dcf_get(item, "name"), *access = dcf_get(item, "access");
    region->name = copy_string(name);
    if (!region->name) return board_error(path, 0, 0, "out of memory");
    region->origin = dcf_uint64(dcf_get(item, "origin"));
    region->length = dcf_uint64(dcf_get(item, "length"));
    if (region->length > UINT64_MAX - region->origin)
      return board_error(path, item->line, item->column, "memory[%zu]: the region passes the end of the address space", r);
    for (size_t k = 0; k < access->length; ++k) {
      char c = access->text[k];
      unsigned bit = c == 'r' ? DYN_BOARD_READ : c == 'w' ? DYN_BOARD_WRITE : c == 'x' ? DYN_BOARD_EXECUTE : 0;
      if (!bit || region->access & bit)
        return board_error(path, access->line, access->column, "memory[%zu].access: use each of r, w and x at most once", r);
      region->access |= bit;
    }
    for (size_t k = 0; k < r; ++k) {
      const DynBoardRegion *other = &b->regions[k];
      if (!strcmp(other->name, region->name))
        return board_error(path, name->line, name->column, "memory[%zu].name: \"%s\" names two regions", r, region->name);
      if (region->origin < other->origin + other->length && other->origin < region->origin + region->length)
        return board_error(path, item->line, item->column, "memory[%zu]: \"%s\" overlaps \"%s\"", r, region->name, other->name);
    }
  }
  const dcf_value *image = dcf_get(root, "image");
  if ((b->image_region = region_named(path, b, dcf_get(image, "region"), "image.region")) < 0) return false;
  const DynBoardRegion *code = &b->regions[b->image_region];
  if (!(code->access & DYN_BOARD_EXECUTE)) {
    const dcf_value *v = dcf_get(image, "region");
    return board_error(path, v->line, v->column, "image.region: \"%s\" is not executable (access has no x)", code->name);
  }
  const dcf_value *address = dcf_get(image, "address");
  b->image_address = address->kind == DCF_INTEGER ? dcf_uint64(address) : code->origin;
  if (b->image_address < code->origin || b->image_address - code->origin >= code->length)
    return board_error(path, address->line, address->column, "image.address: outside region \"%s\"", code->name);
  b->data_region = -1;
  const dcf_value *data = dcf_get(image, "data_region");
  if (data->kind == DCF_STRING) {
    if ((b->data_region = region_named(path, b, data, "image.data_region")) < 0) return false;
    if (strncmp(b->target, "thumbv7em", 9))
      return board_error(path, data->line, data->column, "image.data_region: only thumbv7em targets copy data from ROM");
  }
  const dcf_value *format = dcf_get(image, "format");
  b->linux_image = is(format, "linux");
  b->efi_image = is(format, "efi");
  if (b->efi_image && strcmp(b->target, "x86_64-none") && strcmp(b->target, "aarch64-none"))
    return board_error(path, format->line, format->column,
                       "image.format: an EFI application is for x86_64-none or aarch64-none");
  /* x86_64-none's only start runtime is UEFI's. */
  if (!b->runtime_none && !strcmp(b->target, "x86_64-none") && !b->efi_image)
    return board_error(path, target->line, target->column,
                       "x86_64-none's Dyn start runtime is UEFI's (image.format = \"efi\"): set runtime = \"none\" and an entry");
  if (b->linux_image && strcmp(b->target, "riscv64-none") && strcmp(b->target, "aarch64-none"))
    return board_error(path, format->line, format->column, "image.format: a Linux Image is for riscv64-none or aarch64-none");
  if (b->linux_image && b->data_region >= 0)
    return board_error(path, format->line, format->column, "image.format: a Linux Image keeps its data in the image");
  const dcf_value *stack = dcf_get(root, "stack");
  b->stack_size = dcf_uint64(dcf_get(stack, "size"));
  b->stack_check = is(dcf_get(stack, "check"), "global");
  b->stack_region = -1;
  const dcf_value *stack_region = dcf_get(stack, "region");
  if (stack_region->kind == DCF_STRING) {
    if ((b->stack_region = region_named(path, b, stack_region, "stack.region")) < 0) return false;
    const DynBoardRegion *s = &b->regions[b->stack_region];
    if (!(s->access & DYN_BOARD_WRITE))
      return board_error(path, stack_region->line, stack_region->column, "stack.region: \"%s\" is not writable", s->name);
    if (b->stack_size > s->length) {
      const dcf_value *v = dcf_get(stack, "size");
      return board_error(path, v->line, v->column, "stack.size: larger than region \"%s\"", s->name);
    }
  }
  if (b->stack_size % 16) {
    const dcf_value *v = dcf_get(stack, "size");
    return board_error(path, v->line, v->column, "stack.size: not a multiple of 16");
  }
  const dcf_value *heap = dcf_get(root, "heap");
  b->has_heap = heap->kind == DCF_TABLE;
  b->heap_region = -1;
  if (b->has_heap) {
    const dcf_value *heap_region = dcf_get(heap, "region"), *size = dcf_get(heap, "size");
    b->heap_size = dcf_uint64(size);
    b->heap_boot = dcf_bool(dcf_get(heap, "boot"));
    if (b->heap_boot) {
      if (heap_region->kind == DCF_STRING || size->kind != DCF_MISSING)
        return board_error(path, heap->line, heap->column,
                           "heap: boot = true finds the memory at boot; it takes no region or size");
    } else if (heap_region->kind == DCF_STRING) {
      if ((b->heap_region = region_named(path, b, heap_region, "heap.region")) < 0) return false;
      if (!(b->regions[b->heap_region].access & DYN_BOARD_WRITE))
        return board_error(path, heap_region->line, heap_region->column, "heap.region: \"%s\" is not writable",
                           b->regions[b->heap_region].name);
    } else if (!b->heap_size)
      return board_error(path, heap->line, heap->column, "heap: give a region or a size");
  }
  /* A Linux Image relocates itself, so what it uses moves with it: the
     stack and heap are reserved in the image or found at boot. */
  if (b->linux_image && !b->runtime_none) {
    if (b->stack_region >= 0) {
      const dcf_value *v = dcf_get(stack, "region");
      return board_error(path, v->line, v->column,
                         "stack.region: a Linux Image runs where the loader puts it; reserve its stack in the image (no region)");
    }
    if (b->heap_region >= 0) {
      const dcf_value *v = dcf_get(heap, "region");
      return board_error(path, v->line, v->column,
                         "heap.region: a Linux Image runs where the loader puts it; use heap { boot = true } or a size");
    }
  }
  const dcf_value *sections = dcf_get(root, "sections");
  b->section_count = dcf_length(sections);
  b->sections = b->section_count ? calloc(b->section_count, sizeof(*b->sections)) : NULL;
  if (b->section_count && !b->sections) return board_error(path, 0, 0, "out of memory");
  size_t s = 0;
  for (const dcf_value *item = sections->kind == DCF_LIST ? sections->first : NULL; item; item = item->next, ++s) {
    DynBoardSection *section = &b->sections[s];
    const dcf_value *name = dcf_get(item, "name"), *align = dcf_get(item, "align"), *region = dcf_get(item, "region");
    section->name = copy_string(name);
    section->line = item->line;
    section->column = item->column;
    if (!section->name) return board_error(path, 0, 0, "out of memory");
    static const char *const reserved[] = {".text", ".rodata", ".data", ".bss", ".data.rel.ro", ".init_array",
                                           ".fini_array", ".eh_frame", ".got", ".dyn_stack", ".dyn_heap"};
    for (size_t k = 0; k < sizeof(reserved) / sizeof(*reserved); ++k)
      if (!strcmp(section->name, reserved[k]))
        return board_error(path, name->line, name->column, "sections[%zu].name: %s is the image's own section", s,
                           section->name);
    if (section->name[0] != '.')
      return board_error(path, name->line, name->column, "sections[%zu].name: start a section name with '.'", s);
    for (size_t k = 0; k < s; ++k)
      if (!strcmp(b->sections[k].name, section->name))
        return board_error(path, name->line, name->column, "sections[%zu].name: %s is placed twice", s, section->name);
    section->align = dcf_uint64(align);
    if (section->align & (section->align - 1))
      return board_error(path, align->line, align->column, "sections[%zu].align: not a power of two", s);
    section->region = b->image_region;
    if (region->kind == DCF_STRING && (section->region = region_named(path, b, region, "sections.region")) < 0)
      return false;
    section->before = is(dcf_get(item, "position"), "before");
    if (section->before && section->region != b->image_region) {
      const dcf_value *v = dcf_get(item, "position");
      return board_error(path, v->line, v->column, "sections[%zu].position: before is for the image's region", s);
    }
    if (section->region == b->data_region || (b->heap_region >= 0 && section->region == b->heap_region &&
                                              b->heap_region != b->image_region)) {
      return board_error(path, region->line, region->column,
                         "sections[%zu].region: the image's data and the heap start at that region's origin", s);
    }
    if (!names(path, dcf_get(item, "globals"), &section->globals, &section->global_count) ||
        !names(path, dcf_get(item, "functions"), &section->functions, &section->function_count))
      return false;
    if (section->function_count)
      return board_error(path, section->functions[0].line, section->functions[0].column,
                         "sections[%zu].functions: placing export fn functions is not supported yet", s);
    if (!section->global_count)
      return board_error(path, item->line, item->column, "sections[%zu]: name the globals to place", s);
  }
  return true;
}
bool dyn_board_parse(const char *path, const char *text, size_t length, DynBoard *board) {
  memset(board, 0, sizeof(*board));
  board->path = strdup(path);
  board->hash = text_hash(text, length);
  if (!board->path) return board_error(path, 0, 0, "out of memory");
  size_t schema_length = 0;
  char *schema_text = join_lines(board_schema_lines, &schema_length);
  if (!schema_text) return board_error(path, 0, 0, "out of memory");
  dcf_problem problem;
  dcf_schema *schema = NULL;
  dcf_document *document = NULL;
  bool ok = false;
  if (dcf_schema_parse(schema_text, schema_length, &schema, &problem) != DCF_OK) {
    board_error("<board schema>", problem.line, problem.column, "%s", problem.message);
  } else if (dcf_parse(text, length, &document, &problem) != DCF_OK) {
    board_error(path, problem.line, problem.column, "%s", problem.message);
  } else if (dcf_resolve(document, schema, &problem) != DCF_OK) {
    if (problem.path[0]) board_error(path, problem.line, problem.column, "%s: %s", problem.path, problem.message);
    else board_error(path, problem.line, problem.column, "%s", problem.message);
  } else {
    ok = board_read(path, dcf_root(document), board);
  }
  dcf_free(document);
  dcf_schema_free(schema);
  free(schema_text);
  if (ok && !target_known(board->target)) ok = board_error(path, 0, 0, "unknown target %s", board->target);
  if (!ok) dyn_board_free(board);
  return ok;
}
/* A shipped board by name (boards/NAME.dcf, embedded), with the error
   listing the names when there is none. */
static bool board_named(const char *name, DynBoard *board) {
  for (size_t i = 0; i < sizeof(board_defaults) / sizeof(*board_defaults); ++i) {
    if (strcmp(board_defaults[i].name, name)) continue;
    size_t length = 0;
    char *text = join_lines(board_defaults[i].lines, &length);
    char path[128];
    snprintf(path, sizeof(path), "<built-in %s>", name);
    bool ok = text && dyn_board_parse(path, text, length, board);
    free(text);
    return ok;
  }
  fprintf(stderr, "error: no shipped board is named '%s'; the boards are", name);
  for (size_t i = 0; i < sizeof(board_defaults) / sizeof(*board_defaults); ++i)
    fprintf(stderr, "%s %s", i ? "," : "", board_defaults[i].name);
  fprintf(stderr, " (a file needs a / or the .dcf suffix)\n");
  return false;
}
bool dyn_board_load(const char *path, DynBoard *board) {
  memset(board, 0, sizeof(*board));
  /* --board NAME: a word without / and without .dcf names a shipped board. */
  size_t length = strlen(path);
  if (!strchr(path, '/') && !(length > 4 && !strcmp(path + length - 4, ".dcf"))) return board_named(path, board);
  FILE *file = fopen(path, "rb");
  if (!file) {
    fprintf(stderr, "error: cannot read board file %s\n", path);
    return false;
  }
  size_t capacity = 4096, used = 0;
  char *text = malloc(capacity);
  for (size_t n = 1; text && n;) {
    if (used == capacity) {
      char *grown = realloc(text, capacity * 2);
      if (!grown) {
        free(text);
        text = NULL;
        break;
      }
      text = grown;
      capacity *= 2;
    }
    n = fread(text + used, 1, capacity - used, file);
    used += n;
  }
  bool failed = ferror(file);
  fclose(file);
  if (!text || failed) {
    free(text);
    fprintf(stderr, "error: cannot read board file %s\n", path);
    return false;
  }
  bool ok = dyn_board_parse(path, text, used, board);
  free(text);
  return ok;
}
const char *dyn_board_default_name(const char *target) {
  if (!strcmp(target, "riscv64-none")) return "qemu-virt-riscv64";
  if (!strcmp(target, "aarch64-none")) return "qemu-virt-aarch64";
  if (!strcmp(target, "riscv32-none") || !strcmp(target, "riscv32-none-soft")) return "qemu-virt-riscv32";
  if (!strcmp(target, "thumbv7em-none") || !strcmp(target, "thumbv7em-none-soft")) return "qemu-mps2-an500";
  return NULL;
}
bool dyn_board_default(const char *target, DynBoard *board) {
  memset(board, 0, sizeof(*board));
  const char *name = dyn_board_default_name(target);
  for (size_t i = 0; name && i < sizeof(board_defaults) / sizeof(*board_defaults); ++i) {
    if (strcmp(board_defaults[i].name, name)) continue;
    size_t length = 0;
    char *text = join_lines(board_defaults[i].lines, &length);
    char path[128];
    snprintf(path, sizeof(path), "<built-in %s>", name);
    bool ok = text && dyn_board_parse(path, text, length, board);
    free(text);
    if (!ok) return false;
    /* The soft-float targets share their hard-float board's layout. */
    char *own = strdup(target);
    if (!own) {
      dyn_board_free(board);
      return false;
    }
    free(board->target);
    board->target = own;
    return true;
  }
  return false;
}
void dyn_board_free(DynBoard *board) {
  for (size_t i = 0; i < board->region_count; ++i) free(board->regions[i].name);
  for (size_t i = 0; i < board->section_count; ++i) {
    DynBoardSection *s = &board->sections[i];
    for (size_t k = 0; k < s->global_count; ++k) free(s->globals[k].text);
    for (size_t k = 0; k < s->function_count; ++k) free(s->functions[k].text);
    free(s->globals);
    free(s->functions);
    free(s->name);
  }
  free(board->sections);
  free(board->regions);
  free(board->path);
  free(board->target);
  free(board->entry);
  memset(board, 0, sizeof(*board));
}
