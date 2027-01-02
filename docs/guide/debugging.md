# Debugging Dyn programs

Debug builds contain DWARF function and source-line information and retain Dyn's bounded runtime
stack trace. Release builds omit both to keep binaries small. `--debug` is the default.

```sh
dyn build --debug --output build/app path/to/project
gdb build/app
```

Useful GDB commands are `break main`, `break function_name`, `break file.dyn:line`, `run`, `next`,
`step`, `bt`, `frame N`, `info locals`, `print name`, and `disassemble /m function_name`.
Equivalent LLDB commands are `breakpoint set --name main`, `breakpoint set --file file.dyn
--line N`, `run`, `next`, `step`, `bt`, `frame select N`, `frame variable`, `expression name`, and
`disassemble --name function_name --mixed`.

For example:

```text
$ gdb build/app
(gdb) break worker
(gdb) run
(gdb) next
(gdb) info locals
(gdb) print count
```

Debug builds describe statement lines, parameters, source locals, globals, structs, enums, arrays,
pointers, strings, and slices. Payload enums expose a named tag and typed union, allowing
`print value.payload.Variant` instead of decoding raw bytes. Plain release builds omit metadata. `--release --debug-info` retains
DWARF while optimizing and prevents user-function inlining so breakpoints and backtraces remain
useful. Parameters and promoted scalar locals retain SSA value locations when the backend can describe them; values may still become optimized out after their last use. A variable becomes inspectable after execution reaches its declaration
and can become unavailable after leaving its lexical scope. Values are represented using their
native machine layout; slices and aggregates may be shown as debugger fields rather than Dyn
syntax.

GDB and LLDB otherwise print a slice's `data` as a C string and read past `len` until a NUL byte. The SDK ships
pretty-printers for both debuggers that bound strings and slices by `len`:

```text
(gdb) source <sdk>/share/gdb/dyn.py
(gdb) print name
$1 = "hey"
(gdb) print view
$2 = len 2 = {1, 2}
```

```text
(lldb) command script import <sdk>/share/lldb/dyn.py
(lldb) frame variable name
(str) name = "hey"
(lldb) frame variable view
([]i64) view = len 2 {
  [0] = 1
  [1] = 2
}
```

Add the `source` line to `~/.gdbinit` (or `command script import` to `~/.lldbinit`) to load them in every session. Fields stay available:
`print view.len`, `print view.data[1]`.

Dyn panic output needs no debugger. It lists the active functions, innermost first, each with the
line it was running: the failing statement for the first frame, and the call for each caller:

```text
message
stack trace:
  at fail (src/work.dyn:14)
  at main (src/main.dyn:9)
```

### Symbol names

Debuggers, profilers, `nm` and stack traces see the same names. A function of the main module
keeps its own name (`main`, `fail`). A function of any other module is named by the path the
program imports the module by, with `/` written as `.`: `std.console.println`, `core.math.min`, and
`drivers.uart.init` for the project module `./drivers/uart` (a module outside the project, such as
`../shared/log`, starts with `^` for each `..`: `^.shared.log.write`). Globals are named the same
way. An instance of a generic function appends each type argument: a plain type name after a dot
(`core.math.min.u32`), anything else in parentheses with its Dyn spelling
(`heap.container.array.push.([]const u8)`, `heap.container.array.push.(core.io.Writer)`). `extern fn` and `export fn`
use their link symbol. Names never depend on where the project or the SDK is on disk, so two
checkouts build identical objects.

A failed runtime check says what failed in plain words, with the check's name in parentheses
(`nil pointer dereference (pointer.nonnull.ok)`, `division by zero (divide.ok)`), then the
function, file and line; a failed index check also gives the index and the length it had to be
below:

```text
index out of bounds (index.ok) in get at src/main.dyn:6: index 9, length 4
```

Native FFI libraries remain visible through their own debug information. Debugger expression
parsers do not understand Dyn expressions, so use simple variable names, fields, addresses, and
the debugger's C-like casts when inspecting values.

## Overflow checks

Integer overflow panics in every build, debug and release alike: `+`, `-`, `*`, `<<` and
negation that overflow, in any module, panic with `overflow.ok` and a stack trace (release
builds name the function). Write `#wrapping(a + b)` where your code wraps on purpose, such as a
hash or a random number generator. `--no-check-overflow` turns the checks off, and the
arithmetic wraps.

## Memory faults

On Linux, macOS and Windows, a debug program that touches an invalid address prints `memory fault`
and its stack trace, then exits with status 101. On Linux and macOS it runs on a separate signal stack,
so it reports stack overflows too. On Windows a stack overflow, on a thread or in a `std/fiber`
fiber, prints `memory fault: stack overflow`: Windows raises it while the stack still has room for the
report. Release programs install no handler.

## Stale memory

A pointer or slice from a region goes stale when the region takes its memory back:
`#clear(&r)` or exiting its `region { ... }` scope (or overwriting/dropping a struct-owned `mem: region`).
A local's address goes stale when its call returns. The compiler rejects the direct cases,
returning a local's address or storing it in a global, and `dyn vet` flags one stored through a
parameter or into region memory. `--check-memory` finds the rest at run time; it changes no
normal build.

`--check-memory` (debug or release) makes stale use fault at run time on Linux, macOS and
Windows. Every region on OS pages then:

- fills what `#clear` or exit takes back with `0xDD`, and makes its whole pages inaccessible
  until a new allocation reaches them again (Linux and macOS `mprotect`, Windows decommits them);
- keeps each released block reserved with no access and its pages dropped, so a pointer into it
  faults even after the OS would have handed the address to a new region. The newest 256
  released blocks stay reserved; the oldest goes back to the OS as another comes in;
- checks region ownership and disables container free-list reuse so stale container views fault.

Each call of your own functions also keeps the locals whose address it takes in a frame of
fresh pages instead of on the stack, and gives the pages back when it returns without ever
handing their addresses out again. A pointer to a local used after its call returned faults at
that use, with the stack trace of the use, instead of reading whatever the stack holds next.
Std and vendor functions keep their locals on the stack. Each such call costs two system calls.

Bytes in the same page as live data are only poisoned, so a stale read there returns `0xDD`
(221) instead of faulting. Regions backed by caller stack buffers are poisoned only,
and bare-metal and WebAssembly targets have no page protection. Each clear and each allocation into
protected pages costs a system call, so use the flag to find bugs, not in production.
