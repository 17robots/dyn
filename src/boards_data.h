#ifndef DYN_BOARDS_DATA_H
#define DYN_BOARDS_DATA_H

#include <stddef.h>

typedef struct {
  const char *name;
  const char *const lines[64];
} DynBoardDefault;

extern const char *const dyn_board_schema_lines[];
extern const DynBoardDefault dyn_board_defaults[];
extern const size_t dyn_board_default_count;

#endif
