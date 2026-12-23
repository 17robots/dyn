#ifndef DYN_BUILTINS_H
#define DYN_BUILTINS_H

/* Every # builtin and file directive, in one table. The parser recognizes
   the expression builtins from it, the language server's completion
   (lsp_completion.c) and hover (lsp_navigation.c) read every entry, and
   docs/guide/rules.md rule 29 and docs/guide/language.md list the same
   names (tests/builtin-table.py checks that they agree). Removed builtins
   are not here: the parser reports each with its replacement.

   kind: an expression (#cast), a statement (#assert, #panic) or a file
   directive (#target, #link). signature and doc are plain text (the server
   escapes them); snippet is an LSP snippet. */
typedef enum { DYN_BUILTIN_EXPRESSION, DYN_BUILTIN_STATEMENT, DYN_BUILTIN_DIRECTIVE } DynBuiltinKind;
typedef struct {
  const char *name;
  DynBuiltinKind kind;
  const char *signature, *snippet, *doc;
} DynBuiltin;
static const DynBuiltin dyn_builtins[] = {
  {"#cast", DYN_BUILTIN_EXPRESSION, "#cast(type, value) -> type", "#cast(${1:type}, ${2:value})",
   "Explicitly converts compatible numeric, integer, or pointer values."},
  {"#bitcast", DYN_BUILTIN_EXPRESSION, "#bitcast(type, value) -> type", "#bitcast(${1:type}, ${2:value})",
   "Reinterprets equal-sized compatible scalar bits without numeric conversion."},
  {"#wrapping", DYN_BUILTIN_EXPRESSION, "#wrapping(expression) -> same type", "#wrapping(${1:expression})",
   "Integer arithmetic inside wraps instead of panicking on overflow; for hashes, rotations and other code that means "
   "to wrap."},
  {"#sizeof", DYN_BUILTIN_EXPRESSION, "#sizeof(type_or_value) -> usize", "#sizeof(${1:type_or_value})",
   "Returns the compile-time size in bytes."},
  {"#alignof", DYN_BUILTIN_EXPRESSION, "#alignof(type_or_value) -> usize", "#alignof(${1:type_or_value})",
   "Returns the compile-time alignment in bytes."},
  {"#offsetof", DYN_BUILTIN_EXPRESSION, "#offsetof(Struct, field) -> usize", "#offsetof(${1:Struct}, ${2:field})",
   "Returns a field's byte offset, a constant (an #asm immediate too)."},
  {"#typeof", DYN_BUILTIN_EXPRESSION, "#typeof(type_or_value) -> TypeInfo", "#typeof(${1:type_or_value})",
   "Returns reflection metadata for a type or value."},
  {"#variants", DYN_BUILTIN_EXPRESSION, "#variants(Enum) -> []const Enum", "#variants(${1:Enum})",
   "Every variant of an enum without payloads, in declaration order, in read-only data."},
  {"#slice", DYN_BUILTIN_EXPRESSION, "#slice(pointer, count) -> []T", "#slice(${1:pointer}, ${2:count})",
   "Makes a slice from a pointer and a count you vouch for; indexing it is checked against the count."},
  {"#init", DYN_BUILTIN_EXPRESSION, "#init(pointer)", "#init(${1:pointer})",
   "Sets *pointer to a fresh value: zero, then the struct's field defaults."},
  {"#take", DYN_BUILTIN_EXPRESSION, "#take(&value) -> value", "#take(&${1:value})",
   "Moves a nocopy value out and leaves value fresh."},
  {"#alloc", DYN_BUILTIN_EXPRESSION, "#alloc(T) -> *T | #alloc(val) -> *T | #alloc([]T, count) -> []T",
   "#alloc(${1:T})",
   "Allocates a zeroed item, initialized item, or slice in the active region."},
  {"#try_alloc", DYN_BUILTIN_EXPRESSION, "#try_alloc(T) -> *T! | #try_alloc(val) -> *T! | #try_alloc([]T, count) -> []T!",
   "#try_alloc(${1:T})",
   "Fallibly allocates storage in the active region, failing on OOM or region limit."},
  {"#clear", DYN_BUILTIN_EXPRESSION, "#clear(&target)", "#clear(&${1:target})",
   "Resets a region or empties a dynamic container, keeping its backing storage."},
  {"#clone", DYN_BUILTIN_EXPRESSION, "#clone(value) -> same type", "#clone(${1:value})",
   "Copies a value's heap data into the active region."},
  {"#push", DYN_BUILTIN_EXPRESSION, "#push(&array, value)", "#push(&${1:xs}, ${2:value})",
   "Appends value to a dynamic array [..]T, growing in its region."},
  {"#pop", DYN_BUILTIN_EXPRESSION, "#pop(&array) -> T!", "#pop(&${1:xs})",
   "Removes and returns the last element of [..]T, or fails if empty."},
  {"#delete", DYN_BUILTIN_EXPRESSION, "#delete(&collection, index_or_key)", "#delete(&${1:c}, ${2:key})",
   "Deletes an element from [..]T (by index) or map[K]V (by key, returning bool)."},
  {"#reserve", DYN_BUILTIN_EXPRESSION, "#reserve(&collection, capacity)", "#reserve(&${1:c}, ${2:cap})",
   "Reserves capacity for [..]T or map[K]V in its region."},
  {"#upsert", DYN_BUILTIN_EXPRESSION, "#upsert(&map, key, default_value) -> *V", "#upsert(&${1:m}, ${2:key}, ${3:init})",
   "Returns a mutable pointer to the value for key in map[K]V, inserting default_value if absent."},
  {"#assert", DYN_BUILTIN_STATEMENT, "#assert(condition, message)", "#assert(${1:condition}, \"${2:message}\")",
   "A compile-time check: the build fails when the constant condition is false."},
  {"#panic", DYN_BUILTIN_STATEMENT, "#panic(message: []const u8) -> never", "#panic(${1:message})",
   "Prints the message and a stack trace, runs the panic handler and ends the program; defers do not run."},
  {"#max", DYN_BUILTIN_EXPRESSION, "#max(integer_type) -> integer_type", "#max(${1:integer_type})",
   "Returns the largest value of the type, for this target's usize and isize."},
  {"#min", DYN_BUILTIN_EXPRESSION, "#min(integer_type) -> integer_type", "#min(${1:integer_type})",
   "Returns the smallest value of the type, for this target's usize and isize."},
  {"#load", DYN_BUILTIN_EXPRESSION, "#load(\"file\") -> []const u8", "#load(\"${1:file}\")",
   "The bytes of a file, read at compile time; the path is relative to the module directory."},
  {"#sqrt", DYN_BUILTIN_EXPRESSION, "#sqrt(x: f32 or f64) -> same type", "#sqrt(${1:x})",
   "Correctly rounded square root: one instruction where the target has it."},
  {"#floor", DYN_BUILTIN_EXPRESSION, "#floor(x: f32 or f64) -> same type", "#floor(${1:x})",
   "Rounds toward negative infinity."},
  {"#ceil", DYN_BUILTIN_EXPRESSION, "#ceil(x: f32 or f64) -> same type", "#ceil(${1:x})",
   "Rounds toward positive infinity."},
  {"#trunc", DYN_BUILTIN_EXPRESSION, "#trunc(x: f32 or f64) -> same type", "#trunc(${1:x})",
   "Rounds toward zero."},
  {"#round", DYN_BUILTIN_EXPRESSION, "#round(x: f32 or f64) -> same type", "#round(${1:x})",
   "Rounds to the nearest integer, halves away from zero."},
  {"#fma", DYN_BUILTIN_EXPRESSION, "#fma(x, y, z: f32 or f64) -> same type", "#fma(${1:x}, ${2:y}, ${3:z})",
   "x * y + z with one rounding."},
  {"#volatile_load", DYN_BUILTIN_EXPRESSION, "#volatile_load(T, address: usize) -> T",
   "#volatile_load(${1:T}, ${2:address})",
   "Exactly one access of an integer T (1, 2, 4 or 8 bytes), never removed, merged or reordered."},
  {"#volatile_store", DYN_BUILTIN_EXPRESSION, "#volatile_store(T, address: usize, value: T)",
   "#volatile_store(${1:T}, ${2:address}, ${3:value})",
   "Exactly one store of an integer T (1, 2, 4 or 8 bytes), never removed, merged or reordered."},
  {"#asm", DYN_BUILTIN_EXPRESSION, "#asm(\"text {}\", operands...) or #asm({ \"line\" \"line\" }, operands...)",
   "#asm(\"${1:instruction} {}\", ${2:operand})",
   "Instructions of the build target; each {} takes the next operand. Registers, widths, clobbers and memory "
   "effects come from the instruction table; never removed or reordered."},
  {"#tie", DYN_BUILTIN_STATEMENT, "#tie(owner, dep) | #tie(return, dep) | #tie(dep)",
   "#tie(${1:owner}, ${2:dep})",
   "Declares a compile-time lifetime dependency between a retained argument and an owner, return value, or global lifetime."},
  {"#race_sync", DYN_BUILTIN_STATEMENT, "#race_sync()",
   "#race_sync()",
   "Signals a synchronization edge to the --race detector; zero-cost no-op otherwise."},
  {"#target", DYN_BUILTIN_DIRECTIVE, "#target(key: value)", "#target(${1:key}: ${2:value})",
   "Includes a source file only when its target condition matches."},
  {"#link", DYN_BUILTIN_DIRECTIVE, "#link(\"library\")", "#link(\"${1:library}\")",
   "Declares a native library required when this source file is included."},
  {"#no_race_check", DYN_BUILTIN_DIRECTIVE, "#no_race_check", "#no_race_check",
   "Opts this file out of --race read/write instrumentation for low-level synchronization or OS code."},
};

#endif
