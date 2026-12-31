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
  {"#typeof", DYN_BUILTIN_EXPRESSION, "#typeof(type_or_value) -> TypeInfo", "#typeof(${1:type_or_value})",
   "Returns reflection metadata for a type or value."},
  {"#type", DYN_BUILTIN_EXPRESSION, "#type(type_id) -> type", "#type(${1:type_id})",
   "Resolves a compile-time TypeInfo u64 type_id (such as info.element_id, info.key_id, or f.type_id) back into a type."},
  {"#field", DYN_BUILTIN_EXPRESSION, "#field(value, member) -> field lvalue", "#field(${1:value}, ${2:f})",
   "Accesses the struct field named by a compile-time TypeMember from #for f in info.fields."},
  {"#variant", DYN_BUILTIN_EXPRESSION, "#variant(Enum, member) -> Enum", "#variant(${1:Enum}, ${2:v})",
   "Constructs the enum variant named by a compile-time TypeMember from #for v in info.variants."},
  {"#meta", DYN_BUILTIN_STATEMENT, "#meta(const_value, ...)", "#meta(${1:Tag})",
   "Attaches compile-time constant metadata to a declaration, field, parameter, type alias, type parameter, or file."},
  {"#has_meta", DYN_BUILTIN_EXPRESSION, "#has_meta(type_or_member, MetaType) -> bool", "#has_meta(${1:T}, ${2:MetaType})",
   "Compile-time bool checking whether a type, value, field, variant, or type alias has attached #meta(MetaType); also constrains generic type parameters (<T: #has_meta(Tag)>)."},
  {"#metaof", DYN_BUILTIN_EXPRESSION, "#metaof(type_or_member, MetaType) -> MetaType", "#metaof(${1:T}, ${2:MetaType})",
   "Reads an attached compile-time #meta constant of MetaType from a struct, enum, field, or variant (folds at compile time)."},
  {"#if", DYN_BUILTIN_STATEMENT, "#if condition { ... } else { ... }", "#if ${1:condition} {\n  $0\n}",
   "Compile-time branch: evaluates a constant bool and lowers only the taken branch."},
  {"#for", DYN_BUILTIN_STATEMENT, "#for x in range_or_sequence { ... }", "#for ${1:f} in ${2:#typeof(T).fields} {\n  $0\n}",
   "Compile-time unroll over a constant range, #typeof(T).fields, #typeof(E).variants, or constant array."},
  {"#case", DYN_BUILTIN_STATEMENT, "#case Type_or_enum_value { ... }", "#case ${1:value} {\n  _(${2:p}, ${3:v}) => {\n    $0\n  }\n}",
   "Compile-time expanded case: selects one arm for a type or compile-time constant, or unrolls enum payload arms per variant into an O(1) runtime jump table."},
  {"#slice", DYN_BUILTIN_EXPRESSION, "#slice(pointer, count) -> []T", "#slice(${1:pointer}, ${2:count})",
   "Makes a slice from a pointer and a count you vouch for; indexing it is checked against the count."},
  {"#take", DYN_BUILTIN_EXPRESSION, "#take(&value) -> value", "#take(&${1:value})",
   "Moves a nocopy value out and resets value to a fresh value (zero, then any struct field defaults)."},
  {"#alloc", DYN_BUILTIN_EXPRESSION, "#alloc(T) -> *T", "#alloc(${1:T})",
   "Allocates a fresh T in the active region (zeroed, then any struct field defaults); panics on OOM or region limit (use #try_alloc to handle failure)."},
  {"#alloc_many", DYN_BUILTIN_EXPRESSION, "#alloc_many(T, count) -> []T", "#alloc_many(${1:T}, ${2:count})",
   "Allocates a zeroed slice of count elements of type T in the active region; panics on OOM, region limit, or size overflow (use #try_alloc_many to handle failure)."},
  {"#try_alloc", DYN_BUILTIN_EXPRESSION, "#try_alloc(T) -> *T!", "#try_alloc(${1:T})",
   "Fallibly allocates a fresh T in the active region (zeroed, then any struct field defaults), failing on OOM or region limit."},
  {"#try_alloc_many", DYN_BUILTIN_EXPRESSION, "#try_alloc_many(T, count) -> []T!", "#try_alloc_many(${1:T}, ${2:count})",
   "Fallibly allocates a zeroed slice of count elements of type T in the active region, failing on OOM, region limit, or size overflow."},
  {"#clear", DYN_BUILTIN_EXPRESSION, "#clear(&target)", "#clear(&${1:target})",
   "Resets a region or empties a dynamic container, keeping its backing storage."},
  {"#push", DYN_BUILTIN_EXPRESSION, "#push(&array, value)", "#push(&${1:xs}, ${2:value})",
   "Appends value to a dynamic array [..]T, growing in its region; panics on OOM or region limit (use #try_reserve first to handle failure)."},
  {"#pop", DYN_BUILTIN_EXPRESSION, "#pop(&array) -> T!", "#pop(&${1:xs})",
   "Removes and returns the last element of [..]T, or fails if empty."},
  {"#delete", DYN_BUILTIN_EXPRESSION, "#delete(&map, key) -> V!", "#delete(&${1:m}, ${2:key})",
   "Removes key from map[K]V and returns the removed value, or fails if absent."},
  {"#remove", DYN_BUILTIN_EXPRESSION, "#remove(&array, index) -> T", "#remove(&${1:xs}, ${2:index})",
   "Removes and returns the element at index from dynamic array [..]T, shifting later elements left."},
  {"#get", DYN_BUILTIN_EXPRESSION, "#get(&map, key) -> *V! | *const V!", "#get(&${1:m}, ${2:key})",
   "Looks up key in map[K]V and returns a fallible pointer to the stored value (mutable for *map, const for *const map)."},
  {"#set", DYN_BUILTIN_EXPRESSION, "#set(&map, key, value) -> *V", "#set(&${1:m}, ${2:key}, ${3:value})",
   "Inserts or replaces the entry for key in map[K]V without cloning keys and returns a pointer to the stored value; grows in the map's region and panics on OOM or region limit (use #try_reserve first to handle failure)."},
  {"#reserve", DYN_BUILTIN_EXPRESSION, "#reserve(&collection, capacity)", "#reserve(&${1:c}, ${2:cap})",
   "Reserves capacity for [..]T or map[K]V in its region; panics on OOM or region limit (use #try_reserve to handle failure)."},
  {"#try_reserve", DYN_BUILTIN_EXPRESSION, "#try_reserve(&collection, capacity) -> !", "#try_reserve(&${1:c}, ${2:cap})",
   "Fallibly reserves capacity for [..]T or map[K]V in its region, failing on OOM, region limit, or size overflow."},
  {"#assert", DYN_BUILTIN_STATEMENT, "#assert(condition, message)", "#assert(${1:condition}, \"${2:message}\")",
   "A compile-time check: the build fails when the constant condition is false."},
  {"#panic", DYN_BUILTIN_STATEMENT, "#panic(message: []const u8) -> never", "#panic(${1:message})",
   "Prints the message and a stack trace, runs the panic handler and ends the program; defers do not run."},
  {"#load", DYN_BUILTIN_EXPRESSION, "#load(\"file\") -> []const u8", "#load(\"${1:file}\")",
   "The bytes of a file, read at compile time; the path is relative to the module directory."},
  {"#sqrt", DYN_BUILTIN_EXPRESSION, "#sqrt(x: f32, f64, f32x4 or f64x2) -> same type", "#sqrt(${1:x})",
   "Correctly rounded square root: one instruction where the target has it."},
  {"#floor", DYN_BUILTIN_EXPRESSION, "#floor(x: f32, f64, f32x4 or f64x2) -> same type", "#floor(${1:x})",
   "Rounds toward negative infinity."},
  {"#ceil", DYN_BUILTIN_EXPRESSION, "#ceil(x: f32, f64, f32x4 or f64x2) -> same type", "#ceil(${1:x})",
   "Rounds toward positive infinity."},
  {"#trunc", DYN_BUILTIN_EXPRESSION, "#trunc(x: f32, f64, f32x4 or f64x2) -> same type", "#trunc(${1:x})",
   "Rounds toward zero."},
  {"#round", DYN_BUILTIN_EXPRESSION, "#round(x: f32, f64, f32x4 or f64x2) -> same type", "#round(${1:x})",
   "Rounds to the nearest integer, halves away from zero."},
  {"#fma", DYN_BUILTIN_EXPRESSION, "#fma(x, y, z: f32, f64, f32x4 or f64x2) -> same type", "#fma(${1:x}, ${2:y}, ${3:z})",
   "x * y + z with one rounding."},
  {"#clz", DYN_BUILTIN_EXPRESSION, "#clz(x: int) -> u32", "#clz(${1:x})",
   "Count leading zero bits within x's bit width (returns width on zero; hardware clz/bsr where available)."},
  {"#ctz", DYN_BUILTIN_EXPRESSION, "#ctz(x: int) -> u32", "#ctz(${1:x})",
   "Count trailing zero bits within x's bit width (returns width on zero; hardware ctz/bsf/rbit+clz where available)."},
  {"#popcnt", DYN_BUILTIN_EXPRESSION, "#popcnt(x: int) -> u32", "#popcnt(${1:x})",
   "Count set 1-bits within x's bit width (hardware popcnt/cnt where available)."},
  {"#simd", DYN_BUILTIN_EXPRESSION, "#simd(.op, args...) -> simd | u32", "#simd(.${1:min}, ${2:a}, ${3:b})",
   "Portable 128-bit SIMD operation: .min(a, b), .max(a, b), .shuffle(a, b, i0, i1, i2, i3), .lookup(table, idx), .movemask(mask), .eq(a, b), or .lt(a, b)."},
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
  {"#target", DYN_BUILTIN_EXPRESSION, "#target(key: value, ...) -> bool", "#target(${1:key}: ${2:value})",
   "Evaluates to a compile-time bool inside expressions such as #if. For file-level target gating, use #file(target(...))."},
  {"#file", DYN_BUILTIN_DIRECTIVE, "#file(target(...), raw, link(\"...\"), no_race_check)", "#file(${1:raw})",
   "File-level header directive: target(key: value, ...) gates compilation by build target; raw opts into low-level memory/FFI ops; link(\"lib\") links a native library; no_race_check exempts a raw file from --race instrumentation."},
};

#endif
