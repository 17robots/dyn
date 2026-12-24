#ifndef DYN_EMIT_C_H
#define DYN_EMIT_C_H

#include <stdio.h>
#include "ir.h"

/* Emits portable C11 source lowered from DynIrProgram. Returns 0 on success. */
int dyn_emit_c(FILE *out, const DynIrProgram *ir);

/* Emits a C11/C++ header declaring all `export fn` entry points and their C-compatible types. */
int dyn_emit_header(FILE *out, const DynIrProgram *ir);

#endif
