# Operation cost guide

This table states the language/library cost model, not a cycle guarantee. Optimizers may remove
work only when semantics remain unchanged.

| Operation | Allocation | Expected cost |
|---|---|---|
| scalar/struct assignment | none | value copy; proportional to aggregate size |
| array assignment | none | copy proportional to array byte size |
| slice/string assignment | none | two machine words; underlying data borrowed |
| slice index | none | bounds check plus access unless proven safe |
| pointer dereference | none | nil/alignment checks plus access unless proven safe |
| integer arithmetic | none | modular operation; division keeps its zero check |
| float to integer `#cast` | none | two float compares and a branch, then the conversion |
| `#alloc(T)`, `#alloc_many(T, n)` | active region | O(1) bump in the current block plus zeroing proportional to bytes; growth adds a backing block (panics on exhaustion; `#try_alloc`/`#try_alloc_many` return `!`) |
| `mem.clone(val)` (`core/mem`) | active region | allocation + copy (`slice.copy` / `memcpy` for flat slices) proportional to value size (`mem.try_clone` returns `!`) |
| `region { ... }` enter / exit | stack header + recycled OS block | ~5 ns via the thread-local block recycle cache; extra blocks released on exit |
| `region scratch(buf[..])` | caller buffer | constant-time stack header init; zero OS calls |
| `#clear(&r)` | none | releases extra blocks and resets primary block cursor; panics if pinned |
| `[..]T` `#push` / `map[K]V` insert | active region | amortized O(1); small tables reuse 8-bucket free list, >16 KiB graduates to a 64 MiB virtual lane on 64-bit OS (0 copies/syscalls) |
| `...any` call | caller stack | descriptor/value packing proportional to argument count |
| typed call | none | native call; commonly inlined in release |
| generic call | none | one compiled instance per distinct type argument set |
| `fmt` construction | caller buffer | proportional to produced bytes; no writer dispatch |
| descriptor I/O | none | syscall(s); full writes may retry partial writes/EINTR |
| file/JSON/CLI retained data | active region | proportional to retained data |
| `#typeof` | static metadata | constant-time value construction; no operand evaluation |

A thread's first protected call (a call in a function with `defer`) takes a slot
from runtime-owned pages. The first such call in a program reserves one block of
64 slots (about 264 KiB of address space; only touched pages use memory). Slots
are reused when threads finish, and further blocks are added past 64 concurrent
threads. Programs without cleanup frames reserve nothing. Bare-metal targets use
one fixed slot instead. Debug tracing uses the same scheme.

Release omits diagnostic function tracing. It does not disable division, bounds, nil or
alignment checks, nor integer overflow checks (`--no-check-overflow` and `#wrapping(...)` drop
those; shift counts are masked, not checked). Benchmark matched algorithms, ownership, and I/O strategies before
attributing a difference to the language.

