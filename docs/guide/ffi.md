# Foreign-function interface

The bootstrap compiler supports explicit native declarations:

```dyn
extern fn add "library_add"(left: u64, right: u64) u64
```

The local name participates in Dyn module visibility and qualification. The string is the exact
native linker symbol. It must be non-empty and contain only linker-symbol characters. Duplicate
native symbols in one build are rejected. Parameters and results require concrete types; argument
counts and Dyn-side types are checked at compile time.

`dyn build app --link native.o --link support.a` passes explicit application FFI inputs to the linker.
Packages declare native dependencies directly in Dyn source with `#link("SDL3")`. Importing that
package automatically locates and links the declared native library. Put `#link` in a target-gated
source file when dependencies differ by platform. `DYN_LIBRARY_PATH` adds colon-separated search
directories; an explicit matching `--link` input overrides discovery.
On Linux and Android the built-in linker also takes an import stub in place of a shared library it
cannot read: a text file `libNAME.so` whose first line is `dyn-elf-stub 1`, then `soname NAME`, then
one function name per line (`#` starts a comment). The output's `DT_NEEDED` names the soname and the
functions it calls are imported unversioned. Android links use the stubs that come with Dyn
(`libandroid.so`, `liblog.so`) and never a host library.
An explicit `.so` input enables the x86-64 Linux dynamic loader. No library search, implicit libc,
automatic ownership conversion is performed. `dyn-bind` (`tools/dyn-bind.py` in a source checkout)
is a conservative header-text translator (not a complete C preprocessor or Clang AST frontend) generating declarations for representable scalar,
pointer, function-pointer, simple struct/record typedef, function, and variadic declarations.
The translator does not preprocess conditional headers or implement arbitrary C declarators.
Unsupported C constructs are omitted instead of guessed and are listed with reasons at the end of
the generated file. By-value unions, bitfields, anonymous fields, expression/function-like macros,
and functions exposing an unrepresentable type require explicit bindings or a small C adapter.
Pointers to unions are emitted as opaque `rawptr` values. Generated aggregate bindings still need
ABI size/alignment tests against their C library. C variadics use trailing `...`;
small integers and `f32` receive C default promotions. The foreign implementation
must obey the selected platform ABI and Dyn's documented layouts. `cstr` is the built-in
NUL-terminated C string pointer (`const char*`, ABI-identical to `*const u8`); string literals
without embedded NUL bytes adapt directly to `cstr`, and `heap/c` provides `cstr_length`,
`bytes_from_cstr`, `cstr_to` and `cstr_from_bytes`. `heap/c` selects LP64 versus
Windows LLP64 scalar aliases through target-gated sources; generated C `long` uses those aliases.
Generated plain `char` uses `c.char`: unsigned on AArch64 Linux, signed on the
other supported targets with their default C compiler settings. Flags such as
`-fsigned-char`/`-funsigned-char` require explicit binding overrides. Explicit
`signed char`/`unsigned char` always map to `i8`/`u8`.
Enum generation requires literal signed 32-bit values and the default C enum ABI
(no `-fshort-enums`). Integer literals support decimal, hex and C octal; unsupported
enum expressions are reported without inventing subsequent values. Pointers carry no ownership
transfer unless the API contract says so. Foreign C-variadic functions may be called through
function pointers; fixed arguments and promoted trailing arguments remain checked.

C-compiler tests cover integer/float C variadics, struct/array storage layouts,
aggregate size/alignment/field offsets,
C-to-Dyn callbacks, nullable pointers, direct foreign mutable storage and storage through an accessor,
raw objects, static archives, and shared objects. Dyn can declare foreign data
symbols with `extern local_name "link_symbol": Type`; such declarations never initialize or own storage.

## Exporting Dyn functions

`export fn` defines a Dyn function under an exact linker symbol, so C, assembly, a
trap vector or a loader can call it:

```dyn
export fn parse "dcf_parse"(data: *const u8, length: usize) i32 {
  return 0
}
```

The local name (`parse`) is what Dyn code calls. The string is the symbol, with the same
character rule as `extern`. The function uses the C calling convention, as every Dyn function
does, and is a root: it is always emitted with global binding, even if no Dyn code calls it or
every Dyn call to it is inlined. Its parameters and result are limited to what `extern fn`
accepts at a C boundary: no slices, `str`, `any`, direct arrays, `!E` failure results, Dyn
variadics or type parameters. Pass a pointer and a length instead of a slice.

The compiler rejects, showing both declarations where there are two: a second export of the
same symbol in a build, an export whose symbol an `extern fn` or `extern` data declaration in
the same build also names, symbols starting with `dyn_` (the runtime's), symbols containing
`.` (Dyn names its own functions `module.path.name`), and `main` or `_start`. A shared library cannot see the symbols of the program that loads it, and the
program cannot see the library's, so the compiler cannot catch a clash between them: prefix
exported names with the library's name, as C libraries do (`dcf_parse`, not `parse`).

An imported module whose only job is to provide exports (a trap handler, say) counts as used
by `dyn vet`.

Assembly and objects given with `--link` can also call any Dyn function by its symbol
([debugging](debugging.md) lists the rules: `drivers.uart.init` for `init` in `./drivers/uart`).
GNU assemblers need the dotted name quoted, `call "drivers.uart.init"`. A function such an object
references is kept and given global binding even when no Dyn code calls it and it is not `pub`
(ELF objects and archives). Use `export fn` instead for a name C code spells, a stable ABI, or a
library other programs link against.

## Aggregate ABI boundary

C-compatible nonempty structs now use one target ABI lowering path for direct
calls, returns, function pointers, and C-to-Dyn callbacks. This same lowering is
used by native Dyn functions so taking a function address cannot silently change
its convention. Supported targets are SysV x86-64 Linux, Windows x64, and AAPCS64
Linux/macOS. The implementation classifies integer/SSE eightbytes and register
exhaustion on SysV, integer-sized versus indirect records on Windows, and small
records/homogeneous floating aggregates on AArch64. Larger records use indirect
storage and hidden result pointers as required by the target.

Struct fields may contain C scalars, pointers, supported enums, nested structs,
and fixed nonempty arrays. Packed storage must match the C declaration exactly.
Slices, strings, `any`, direct array parameters/results, empty
structs and aggregate C varargs are not supported C boundaries. These are rejected
when a foreign function is called or its address is taken. Unsupported C unions,
bitfields, vectors, extended floating types and special calling conventions still
need explicit adapters. Casting an arbitrary raw address does not validate it.

`tests/aggregate-abi.py` checks 16 shapes, register exhaustion, direct/indirect
calls, returns and callbacks against GCC and Clang in debug/release. `--cross`
builds probes for native CI; cross-linking alone is not execution evidence.
Platform rules follow [SysV AMD64](https://gitlab.com/x86-psABIs/x86-64-ABI),
[Microsoft x64](https://learn.microsoft.com/en-us/cpp/build/x64-calling-convention?view=msvc-170),
and [AAPCS64](https://github.com/ARM-software/abi-aa/blob/main/aapcs64/aapcs64.rst).

A foreign function may invoke a Dyn callback that panics. The panic ends the
process like any other: no Dyn defers and no C cleanup run, so a foreign resource
that needs releasing before exit belongs in the panic handler.

## Binding reports and layout verification

```sh
dyn-bind api.h -o bindings.dyn --report bindings.json \
  --verify-layout x86_64-linux --cc cc --dyn build/dyn-release --run-layout
```

The JSON report lists any omitted declarations with kind, name, reason and source line.
`tools/dyn-bind.py` includes a pure-Python C11 preprocessor (`#include`, `-I`, `-D`,
object and function-like `#define` macros with `#` stringification and `##` token pasting,
`#ifdef`/`#ifndef`/`#if`/`#elif`/`#else`/`#endif`, `#pragma once`/`pack`) and recursive-descent
C11 parser translating `struct`, `packed`, `align(N)`, bitfields, `union`, `enum` expressions,
`typedef`, function pointers, and `__int128`/`_Float16`. Ordinary UTF-8 source string literals
are translated byte-for-byte, including C octal/hex/simple escapes; wide/universal
escapes and out-of-byte-range escapes are reported instead of guessed. Comment
markers inside literals remain data. Nested pointer `const` stays on its original
level. Empty `()` C declarations and callback types are treated as non-prototypes
under the C11 baseline and omitted; write `(void)` for a no-argument prototype.

Layout verification compiles C `sizeof`, `_Alignof`, and `offsetof` oracle functions
from the actual header, links them against the generated Dyn records, and compares
all generated fields. Supply the target compiler and matching flags with `--cc`,
for example `--cc 'zig cc -target aarch64-linux-musl'`. Without `--run-layout` the
report says `cross-linked-only`; with it, the host must be able to execute the
selected target. A mismatch fails generation and records failure. Verify calls
with a provider integration test too: matching storage alone cannot prove a
function signature or an ownership contract correct.
