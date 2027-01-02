#ifndef DYN_LINK_MACHO_H
#define DYN_LINK_MACHO_H
#include <stdbool.h>
#include <stddef.h>
typedef struct {
  bool shared; /* A dylib instead of an executable. */
  bool strip; /* Omit local symbols and STABS debug records. */
  const char *entry; /* Executable entry symbol, such as "_dyn_start". */
  const char *install_name; /* Dylib install name; defaults to the output path. */
  /* LC_BUILD_VERSION: the platform (0 or 1 macOS, 2 iOS, 7 the iOS
     simulator) and the minimum OS version, major << 16 | minor << 8 (0:
     macOS 15.0). */
  unsigned platform, minimum;
} DynMachOOptions;
/* Links arm64 Mach-O objects, archives, dylibs, .tbd stubs and "-lName"
   libraries into a signed macOS or iOS executable or dylib at output. Prints a
   diagnostic and returns nonzero on failure. */
int dyn_link_macho(const char *const *inputs, size_t input_count, const char *output, const DynMachOOptions *options);
/* Whether the built-in Mach-O linker reads this input. */
bool dyn_link_macho_supported(const char *path);
#endif
