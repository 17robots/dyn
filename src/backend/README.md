# Native backend

The native backend is the compiler's only code generator for native targets. It
reads the checked `DynIrProgram` from `dyn_ir_lower` (after `src/native_opt.c` in
release builds) and writes relocatable objects directly, with no assembler:

- ELF64 for x86-64, AArch64 and RISC-V64 Linux, and RISC-V64 bare metal
- ELF32 for RISC-V32 bare metal (written as ELF64, then narrowed by
  `src/elf_class.h`)
- Mach-O for x86-64 and AArch64 macOS
- COFF for x86-64 and ARM64 Windows

Wasm output is written by `src/codegen_wasm.c`, not by this backend.

## Files

| File | Contents |
| --- | --- |
| `compiler.c` | Entry point used by the compiler (`dyn_native_object`) |
| `driver.c` | Object layout, ELF/COFF/Mach-O emission, ABI/frame layout, DWARF/trace wiring, runtime helpers |
| `backend_internal.h` | Shared native backend context, target macros, and internal declarations |
| `ssa_internal.h` | SSA IR structures (32-byte `SsaValue`, `SsaOpInfo`, `SsaValLink`, `SsaTarget`), arena helpers, and cross-phase declarations |
| `ssa_build.c` | SSA construction from `DynIrProgram` (Braun et al.) |
| `ssa_opt.c` | `SsaOpInfo` table, core SSA optimization passes (folding, dominators, CSE, range prover), and `ssa_verify` (`DYN_VERIFY_SSA=1`) |
| `ssa_mem.c` | Memory/alias passes: store forwarding, load reuse, dead zero-fill, load/store combining, frame compaction |
| `ssa_loop.c` | Loop passes: LICM hoisting, unswitching, strength reduction, zero-loops, vector loops, loop jamming |
| `ssa_regalloc.c` | Target descriptors (`SsaTarget`), linear-scan and debug block-local register allocation |
| `ssa_emit_x86.c` | x86-64 SSA machine-code emission |
| `ssa_driver.c` | SSA pipeline orchestration, CFG cleanup, and parallel shard emission |
| `ssa_wide.c`, `ssa_simd.c`, `ssa_simd_promote.c`, `ssa_simd_emit.c`, `ssa_cache.c` | Wide integer ops, 128-bit SIMD lowering/promotion/emission, and function object cache |
| `ssa_a64.c` | AArch64 emission for SSA code generation |
| `ssa_rv64.c` | RISC-V64 emission for SSA code generation |
| `isa.c` | x86-64 encodings |
| `a64.c` | AArch64 encodings |
| `rv64.c` | RISC-V64 encodings |
| `rv32.c` | RISC-V32: the 64-bit register model as register pairs, ILP32D calls |
| `t32.c` | Thumb-2 (ARMv7E-M with FPv5-D16): the same 32-bit model, AAPCS-VFP calls |
| `ssa_32.c` | Paired-register 32-bit SSA lowering (RV32 / Thumb-2) |
| `coff.c`, `macho.c` | Translation of the ELF-form symbols and relocations |
| `dwarf.c`, `dwarf.h` | Line, frame and variable debug information |
| `elf64.h` | ELF definitions, so the backend never needs host headers |
| `output.h` | Atomic publication of output files |
| `reentrant-unit.c`, `output-unit.c` | Unit tests for repeated emission and publication |

## Code generation

All native targets (x86-64, AArch64, RISC-V64, RISC-V32, and Thumb-2) across
debug, `-O1`, `-O2`, and `-O3` builds use the unified
SSA code generation pipeline (`ssa_*.c`, orchestrated by `ssa_driver.c`), modeled on Go's compiler. Each function is
built into SSA form while walking the IR (Braun et al.), then optimized:
constant folding, dominator-based CSE that also removes repeated checks, a
local load reuse pass that shares identical typed reads within one block until
a store, call, copy, or other memory effect invalidates them (a block whose
only predecessor came earlier continues that block's reads, and a loop header
whose loop writes no memory continues the reads of the block entering it), a
range prover that removes bounds and overflow checks it can prove (including
`xs[h % xs.len]`, and a probe index `(i + 1) % xs.len`, below the length once
the remainder ran, and
a counter counting down from an index already checked, `for at > used { at
-= 1; line[at] = ... }`, and `whole[b..b + n]`, whose length folds to `n`), division
by constants through multiplication (a dividend below 2^32 takes a 32-bit
magic number, `ssa_magic32`: one `imul` and a shift; an even divisor
whose 64-bit magic number needs 65 bits shifts the dividend first,
`x / 100` as `mulhi(x >> 2, m) >> 2`, `ssa_magic_unsigned`), and loop-invariant
code motion. In a loop that writes no memory (no store, call, copy, asm or
volatile access), a load whose address comes from outside the loop moves to
the block entering it when that adds no memory access: the entering block
already reads the same place, or the load runs on every entry before anything
that can fail (`ssa_hoist_loads`). A hash-table probe `for { slot :=
&t.slots[i] ... i = (i + 1) & t.mask }` then reads `t.slots` and `t.mask`
once. Its index check stays, since nothing relates `t.mask` to the length;
with `& (t.slots.len - 1)` it becomes one `len != 0` check before the loop. A range test on one local with constant ends,
`c >= 'a' && c <= 'z'`, is one unsigned compare, `c - 'a' <=u 25`
(`ssa_range_test`), and in a value `a || b` or `a && b` whose right side
cannot trap, call or read memory or-s or and-s the two bools instead of
branching. Small
structs in frame memory that never escape (literals, call results, by-value
parameters) are forwarded: loads take the stored values, copies out of them
become plain stores, and stores nothing reads are removed. A `case` on a call's result, which `try` and `catch` lower to, reads the
tag and payload from the temporary the call stored its result registers in,
without a second copy. A load that covers several such stores and
zeroed bytes, as a struct built field by field and then read as words for a
return or an argument, takes a value built from them in registers
(`ssa_compose_load`) instead of reloading memory the CPU cannot forward
from. On x86-64 Linux a by-value struct of up to 64 bytes passed on the
stack goes as eight-byte words read where the argument is evaluated, and
`p.* = T{...}` over 64 bytes with scalar and slice fields evaluates the
fields, then zeroes the destination and stores them, with no temporary and
no block copy (`ssa_literal_in_place`). Constants stored in
one block reach loads in the blocks it dominates. The prover also removes
null and alignment checks on addresses of globals and frame memory, and
folds a branch whose comparison, or its negation, a dominating branch
decided (`ssa_decided`, through the indexed branch facts). Loop
nests whose inner loop carries a floating accumulator, such as matrix
multiply, are unrolled by two and jammed: two independent sums run side by
side, each adding the same terms in the same order. A function that returns
`f(...) + x` with checked unsigned 64-bit addition, or with wrapping 64-bit
addition when overflow is not checked, and has no effects or checks other
than overflow checks, keeps the sum in an accumulator and jumps back to its
start instead of making the last call. Element
copy loops, `for i in 0..n { d[i] = s[i] }` as `mem.copy` has them, become
one forward copy on x86-64 when `n` fits both slices; one of a known
length up to eight bytes is byte loads and stores in the loop's order
(`ssa_small_copies`). Dense
`case` statements become jump tables; a jump table on a phi of its own
block sends each predecessor whose incoming value is a constant straight
to the arm it selects (`ssa_thread_switch`, before the optimization rounds),
so `case kind(value)` with `kind` testing for nil reaches every arm but
`.Missing` past that test. On x86-64 System V, a recursive
function whose first pure unsigned guard returns an argument can bypass frame
setup on that path. Calls in a
`for condition` loop's condition expand like any statement's (`src/native_opt.c`
treats the loop as `for { if condition {} else { break } ... }`). A call on the right of `&&`
or `||` expands too: the inliner rebuilds `L && R` as `t := L; if t { t = R }`
on a new bool local (`inline_value`), and `ssa_thread_conditions` sends each
edge whose branch already tested `t`, or a lone empty block on one, straight
to the side the final test on `t` would take. A `case` on a call that
expands, as `try` and `catch` lower, dispatches (`inline_dispatch_shape`):
each return of the inlined body is an enum literal, so it binds the arm it
selects and runs it in place, and no tagged union reaches the code
generator. A callee no larger than its call costs the caller no inlining
budget (`inline_growth`), and a function that tests for
its slow path first expands only the test and its fast path, calling
itself on the slow one (`inline_partial`). Small leaf
functions inside loops are inlined under a separate size budget at O2; their
arguments are captured once, and constant subtrees are shared. Runtime checks retain their originating callee through inlining and cleanup. Linear-scan register allocation runs over all values, with clobber-aware live intervals and hints that coalesce
moves. Before allocation, an extension whose uses read only the bits it
keeps is dropped (`ssa_drop_extensions`), and on x86-64 an `and` with a
32-bit mask tested against zero becomes one `test` (`ssa_fuse`). A value
spilled for its whole interval gets a register through a loop
that uses it when one is free there; a phi of the loop's header, such as a
counter that later calls push out of registers, is carried in it and stored
to its slot at each exit. Emission runs twice so the second pass can use short branches.

`#asm` (`src/asm.c` parses and encodes) is `SO_ASM` in SSA: its list holds
the input values, `aux` indexes `Ssa.asm_blocks` (operand registers,
clobbers, memory effect) and each output is an `SO_ASM_OUT` right after it.
A place listed in several `{}` (a variable, global, field or dereference)
is one register, the fixed one if any of its `{}` needs one, and its value
goes in when a read of it, or the block's end where the block writes it, is
reachable without passing a write (`asm_old_value_needed`, on the block's
branches and labels). The builder picks registers from a pool of the
caller-saved registers, then the callee-saved ones the allocator uses; `ssa_asm_assign`
chooses again once the function is simplified, so an input stays in the
register it is already in (a parameter's) and a returned output takes the
result register. A cloned `SO_ASM` (unswitching, self-inlining) copies its
list and its record. A call of an asm-only function whose block ends in `ret` (the system call
stubs) becomes such an `SO_ASM` too (`ssa_asm_call`): its inputs are fixed
to the argument registers, its output is the result register, and the
encoder leaves out the `ret` (`SsaAsm.lines`). `core/sync/atomic`,
`core/arch` and the RISC-V mmio fences are
`#asm` in the library; no code generator knows them by name.

RISC-V32 lowers SSA functions through `ssa_32.c` and `rv32.c`. Each model register is a pair of
32-bit registers (low words where RV64 keeps the value, high words in s2-s9),
so every operation keeps its 64-bit meaning; `usize` and pointers are 32 bits
in memory and are normalized like `u32`. Division, checked multiplication and
64-bit integer/float conversion call helpers in the start runtime.

Thumb-2 (`thumbv7em-none`) uses the same 32-bit SSA model (`ssa_32.c` + `t32.c`). ARMv7-M has twelve free core registers, too few for sixteen
words, so the low words and the high words of A and C stay in core registers
and the other high words in callee-saved VFP registers (s16-s21). The frame
pointer r11 is biased by 4092 so one 12-bit offset reaches most locals.
Comparisons store their operands in s24-s27 and each branch evaluates its
condition from them, as RV32 does; add, subtract and negate keep their flags
in s28 for overflow checks. Calls follow AAPCS-VFP, except that structs over
64 bytes pass as a pointer to a copy. Aligned aggregate copies and zero fills
use word accesses, with byte prefixes and tails; copies preserve overlap
semantics. Both 32-bit targets emit DWARF with target-sized addresses and
frame rules, including the biased Thumb frame pointer.

`--profile-generate` (see `src/profile.h`) numbers the points of every
emitted function (its entry, each `if` arm, loop body and `case` arm) in a
preorder walk of the IR before inlining, which it skips. SSA code adds one
to the point's word in the zero-fill symbol `__dyn_profile_counters`
(`ssa_profile_count`) and runs loops without the pattern lowerings, so
every body counts. `main` calls `dyn_profile_write`
(`runtime/support/profile.dyn`) as it returns, with a header in the
constants that points at the counters, the profile's text with a 0x01 byte
for each count, and the file's path. With `--profile-use`, `src/native_opt.c`
reads the counts for the same walk: they set the inliner's budgets and site
weights, and mark statements and case arms that never ran
(`DynIrStmt.profile_hint`, `DynIrCaseArm.profile_cold`), whose blocks
`ssa_mark_cold` makes cold along with everything they dominate.

Debug stack traces cost nothing per call. Every target keeps a frame-pointer
chain, and debug objects carry a table in their constants: function ranges,
pc-to-line rows and `function (path:` labels, with the target's frame layout
(see `trace_table_write` in `driver.c`). `main` passes its header to
`dyn_trace_start` once. A panic walks the frames from `dyn_panic`'s caller
before cleanups unwind them (`runtime/support/trace.dyn`), and a memory fault
walks from the faulting instruction in the signal or exception context.

Debug builds across all native targets use the same SSA pipeline without the
optimizing passes: locals and synthetic control-flow temporaries stay in frame
slots (emitting zero `SO_PHI` values), each statement gets a line row, a fast
block-local allocator (`ssa_debug_allocate`) replaces global linear-scan
allocation on 64-bit targets, and emission runs once with long branches. `-O1`
runs a lightweight SSA pass subset; `-O2`/`-O3` run the full optimization
pipeline. Parallel preparation/emission workers use per-worker shards and arena
pools (`ssa_pipeline_*`), then merge deterministically into the object on the
driver thread. Windows ARM64 SSA reserves callee-saved GP registers and spills
values that cross calls, so it can reuse the canonical Windows unwind records
and stack probing. SSA code keeps runtime checks, their order, and their
messages consistent across debug and optimized builds; `tests/native-ssa.py`
checks that across targets.

`driver.c` owns object layout, constant/global placement, ELF/COFF/Mach-O
serialization, DWARF/trace wiring, ABI layout helpers, and shared target
instruction primitives from the target `.c` files.

Runtime-check failures share one failure path per check kind and originating
function; later checks with the same origin branch to it. In release code a
leaf function whose only calls are those failure paths (no calls, no stack
use) has no frame setup: each failure path sets the frame up itself before
calling `dyn_check_failed`. Paths that run pending defers and then panic, keep
unwinding or return share one cleanup ladder per defer stack.

Code generation records symbols and relocations in ELF form. `coff.c` and
`macho.c` translate them: COFF and Mach-O keep addends in the relocated bytes,
Mach-O page references take a preceding `ARM64_RELOC_ADDEND`, and every Darwin
symbol gains a leading underscore. Mach-O objects lay sections out from address
zero, so their DWARF needs no relocations; macOS builds keep the object beside
the output (`<output>.dynnative.o`), where the executable's debug map finds it.
Windows objects carry DWARF in COFF sections (GDB and LLDB read it; Visual
Studio and WinDbg need CodeView, which is not written), plus `.pdata`/`.xdata`
unwind tables describing the fixed prologue. In every object format, a
mutable global whose initializer is constant (literals, constant aggregates,
addresses of functions and globals, string literals) starts in the data
section (ELF and COFF `.data`, Mach-O `__DATA,__data`) with its bytes and
relocations, as a C compiler places it, so a loader or the CPU sees the
value before any code runs. Other initializers run from `main` on every
target (only ELF also lists them in `.init_array`) into zero-fill storage.

## SSA IR Architecture & Pass Boundaries

- **Interprocedural vs. intraprocedural boundary:** `src/native_opt.c` runs once
  over the whole `DynIrProgram` for cross-function/const-global constant
  folding, pre-inline branch pruning, PGO profile attachment, ranked/partial
  inlining, uniform-parameter propagation, and call-graph summaries
  (`readonly_fn`, `nonnull_params`, non-null/aligned struct fields). All
  per-function scalar, memory/SROA, loop, CSE/GVN, range-proving, register
  allocation, and target lowering passes live in `src/backend/ssa_*.c`.
- **Opcode metadata (`SsaOpInfo`):** `ssa_op_info[SO_COUNT]` in `ssa_opt.c` is
  the single source of truth for operand kinds (`ARG_NONE`, `ARG_ABC`,
  `ARG_LIST`, `ARG_CALL`) and side-effect/purity/commutativity/clobber flags,
  queried via inline helpers in `ssa_internal.h`.
- **Compact 32-byte `SsaValue` + cold side tables:** `SsaValue` is statically
  asserted to 32 bytes (2 values per 64-byte cache line; index arithmetic
  compiles to a shift). Small signed 32-bit `aux`/`aux2` live inline; 64-bit
  constants and list headers spill lazily into a pooled `SsaExtra` side table
  (`has_extra`). Phase-local fields (`val_uses`, `val_check_origin`, `val_reg`,
  `val_slot`) live in separate arrays on `Ssa` allocated only when needed.
- **Intrusive block value lists (`SsaValLink`):** Each `SsaBlock` stores
  `first_val`/`last_val`/`val_count` indexing `Ssa.val_links[]` (pooled in
  lockstep with `values[]`), giving O(1) prepend, append, insert-before/after,
  unlink, and splice across all SSA passes without `memmove` or per-block list
  allocations.
- **Target descriptors (`SsaTarget`):** Register allocation orders, precomputed
  64-bit allocatable/caller-saved/callee-saved bitmasks, ABI location/result
  mappings, and fixed-register op clobber hooks are encapsulated in static
  `SsaTarget` tables (`ssa_target_desc(s)` in `ssa_regalloc.c`) rather than
  scattering target conditionals or x86 register IDs across generic SSA code.
- **Optimization & layout passes (Stage 3):**
  - Dominator-tree scoped GVN (`ssa_cse` in `ssa_opt.c`) walks the dominator
    tree in DFS preorder with a LIFO-scoped chained hash table, canonicalizing
    commutative integer ops, swapped comparisons/checks, scale-1 LEAs, and
    identical same-block phis.
  - Wegman-Zadeck Sparse Conditional Constant Propagation (`ssa_sccp` in
    `ssa_opt.c`) propagates conditional constants over executable CFG and SSA
    def-use edges before the optimization rounds, folding constant phis,
    branches, switches, and proven checks.
  - Register allocation (`ssa_regalloc.c`) coalesces commutative second
    operands, `SO_SELECT` arms, and floating-point two-address phi chains, and
    searches `SsaTarget` register orders in local splits and loop caches to
    prefer caller-saved registers before callee-saved ones.
  - x86-64 lowering (`ssa_emit_x86.c`, `ssa_loop.c`, `ssa_driver.c`) uses
    3-address `lea` for `SO_SUB` by immediate and `SO_SHL` by 1, shift+test
    overflow checks for unsigned power-of-2 `SO_MULO`, SIB shift-scale folding
    (`[base + (idx << k)*scale]`), 64B/iter SSE2 `movdqu` bulk fills for
    `SO_FILLMEM`, loop-top latch rotation (`ssa_cold_layout`), and alignment of
    actual rotated loop jump targets (`ssa_loop_alignment`).
- **IR verifier (`ssa_verify`):** Setting `DYN_VERIFY_SSA=1` checks value/block
  invariants, operand bounds, intrusive list integrity, and `SsaExtra`
  anti-aliasing after SSA build and optimization.

## Calling conventions

x86-64 Linux and macOS follow System V.

AArch64 follows AAPCS64 for C-visible types: eight GP and eight FP argument
registers, HFAs in consecutive FP registers, other composites up to 16 bytes in
GP pairs, larger composites through a pointer to a caller-owned copy, and X8 for
indirect results. Dyn-only arrays and payload enums are passed as flattened
leaves and returned through memory, since every function in a build is emitted
by the same backend. Apple's variant packs stack arguments narrower than eight
bytes at their natural size and passes every C variadic argument on the stack.

Windows follows the Microsoft x64 convention: the first four arguments take
RCX, RDX, R8 and R9 or XMM0-3 by position, structs of 1, 2, 4 or 8 bytes travel
as integers and other structs through a pointer to a caller-owned copy, RCX
carries the hidden result pointer, and variadic floating arguments are copied
into the matching integer register. Every call reserves the 32-byte home area,
where functions also save the callee-saved RSI and RDI. Frames of 4 KiB or more
call `__chkstk` to touch each guard page in order.

## Failure behavior and limits

Every function is validated while generating an in-memory buffer. Unsupported
IR fails before the output file is opened, even when earlier functions were
valid, and an existing output is never replaced. Objects are published through
a private sibling temporary file and an atomic rename.

Bounds: 16 MiB each for machine code, read-only data, symbol names, and
relocation storage; 32,768 functions and 32,768 globals; 4096 locals per
function (including parameters) and 16 MiB of frame storage; 16 MiB per
aggregate type; 512 parameters and 512 argument eightbytes per call; 4,194,304
IR expressions/statements; 1024 recursive expression edges and 1024 nested
statement blocks; 4096 defers per function. Each emission owns a zeroed,
heap-allocated context, so repeated and concurrent emission is safe.

## Tests

From the compiler directory:

- `just test-backend` builds the standalone `build/scalar-backend` and the unit
  tests, then runs `tools/backend/test.py`. It checks ELF sections, symbols and
  relocations, compares 57,353 values and 518 panics against the compiler's own
  debug and release output and a mathematical model, and checks rejection of
  unsupported input.
- `just test-native-debug` runs `tools/backend/check-compiler.py`: routing,
  frontend, cache and runtime contracts of the built compiler.
- `just test-native-a64`, `test-native-windows` and `test-native-macos` run
  `tools/backend/native-differential.py`. It builds a 3,300-case corpus for the
  target and for x86-64 Linux, runs every case on both (under `qemu-aarch64`,
  `qemu-riscv64`, wine or a matching host), and compares status, stdout and
  stderr. CI builds the corpora with `--stage` on Linux, where it also records
  the x86-64 Linux results, and runs them on native runners with `--run`.
- `tools/backend/feature-contracts.py` and `global-contracts.py` cover enums,
  `any`, variadics, globals, initializers and shared constructors.
- `tests/native-ssa.py` checks division by constants against hardware
  division and compares optimized and debug SSA output on x86-64 and AArch64.
- `tools/bench/run.py` times five kernels against `cc -O2` and Go.
- `tools/backend/object-hashes.py --compare` checks that a refactor leaves
  emitted objects byte-identical.

To run a sanitized frontend and backend build without replacing the normal
binary:

```sh
BUILD=/tmp/dyn-backend-sanitize \
  CFLAGS='-O1 -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie' \
  python3 tools/backend/build.py
BUILD=/tmp/dyn-backend-sanitize DYN="$PWD/build/dyn-release" \
  python3 tools/backend/test.py
```

Runtime 64-bit SSA quotient/remainder reuse (x86-64, AArch64, and RISC-V64) is
integrated into constant-division lowering. A 64-entry direct-mapped cache,
64-step dominance/search limits, and 32 rewrites per function keep analysis and
insertion work bounded. Matching operands and signedness are required. Original
division checks stay in place; remainder-first pairs also require an
unconditional plain-block path to the later quotient. Remainders are
reconstructed as unchecked internal `x - q*d`. 32-bit targets retain their
existing runtime division lowering.

The native IR optimizer can propagate uniform, cheap integer-like arguments
through private direct calls on the 64-bit SSA paths (x86-64, AArch64, and
RISC-V64). Existing call
and function-reference scans collect facts; assigned/addressed parameters and
public, foreign, generic, variadic or escaped functions are excluded. Analysis
inspects at most eight arguments per call and stores four bytes per IR local
plus one byte per function. Constants must fit sign-extended 32-bit immediates;
a measured regression from repeatedly rematerializing a 64-bit mask motivated
this restriction. Calls/signatures stay unchanged and no functions are cloned.
The current whole-object cache hashes all project source files; any future
chunk-cache reactivation must preserve these caller-to-callee dependencies.
