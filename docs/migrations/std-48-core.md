# Preview 48: core std modules

The core part of the preview 48 std cleanup removes duplicate and unused
modules, moves two modules to better homes, and retires the forwards std/mem
kept for std/slice and std/bytes. Every old path and member is in the
compiler's tables, so `dyn check` names the replacement, and `dyn fix` applies
what is mechanical:

```sh
dyn fix .
dyn check .
```

Run `dyn fix` on each module directory; it rewrites `use` paths, renames, and
members that moved with the same arguments, and adds the new `use` line. What
it leaves is listed below with before and after.

## std/collections is gone

`std/collections` repeated `std/container/array`, `std/container/map` and a
generic ring. Use those modules. `dyn fix` rewrites the types and the calls
that keep their arguments (`col.push` → `array.push`, `col.map_get` →
`map.get`, `col.Map` → `map.Map`, `col.ring_pop` → `ring.pop`, and so on),
adds the `use` lines, and deletes `use "std/collections"` once nothing names
it. The constructors change by hand: the containers are set up in place.

```dyn
// Before
use col "std/collections"

tasks := col.array<Task>(arena)
col.push(&tasks, Task{ title: "ship" })
counts := col.map<str, u32>(arena)
col.map_upsert(&counts, "dyn", 0).* += 1
if col.map_contains(&counts, "dyn") { ... }
q := col.ring<u32>(arena, 16)
if !col.ring_push(&q, 42) { ... full ... }

// After
use array "std/container/array"
use map "std/container/map"
use ring "std/container/ring"

tasks: array.Array<Task>
array.init(&tasks, arena)
array.push(&tasks, Task{ title: "ship" })
counts: map.Map<str, u32>
map.init(&counts, arena)
map.upsert(&counts, "dyn", 0).* += 1
if map.get(&counts, "dyn") != nil { ... }
q := ring.init(mem.push_array<u32>(arena, 16))
ring.push(&q, 42) catch { ... full ... }
```

`col.map_seeded`, `map_with` and `map_seeded_with` become `map.init_seeded`,
`init_with` and `init_seeded_with` on a declared `map.Map<K, V>`. A map walk
works the same, except that `it.entry` now points at the entry instead of
holding a copy; `it.entry.key` and `it.entry.value` read as before.

## std/container/ring is generic

`ring.Ring<T>` holds values of any type over caller storage. The byte ring is
`Ring<u8>` and runs at the same speed; `init`, `length`, `push` and `pop` keep
their names, so calls need no change. Only a type written out changes:

```dyn
// Before
input: ring.Ring

// After
input: ring.Ring<u8>
```

## Removed modules

Nothing in std, the examples, the tests or DNA used these:

| Module | Instead |
| --- | --- |
| `std/progress` | a struct of your own with the counters |
| `std/debug` | `std/encoding/hex` for hex text; `slice.fill` for a fill pattern |
| `std/container/bit_set` | index a `[]u64`: `words[bit / 64] & (1 << (bit % 64))` |
| `std/os` (the root module only) | per-target files with `#target(kernel: ...)`, and `std/os/linux`, `macos`, `windows` or `wasi` |

`std/os/linux`, `std/os/macos`, `std/os/unix`, `std/os/windows` and
`std/os/wasi` are unchanged.

## Moved modules

`dyn fix` rewrites the `use`; the last path segment stays, so the name in the
file stays too.

| Before | After |
| --- | --- |
| `use "std/cache"` | `use "std/sync/cache"` |
| `use "std/mmio"` | `use "std/embedded/mmio"` |

The `dyn_mmio_*` runtime symbols behind `std/embedded/mmio` are unchanged.

## sort.stable_by takes scratch

`stable_by` sorts through caller scratch of at least `values.len` elements
instead of pushing a copy onto an arena, so `std/sort` no longer needs
`std/mem` and builds in the core layer. A shorter scratch panics.

```dyn
// Before
sort.stable_by(arena, records, by_key)

// After
scratch := mem.push_array<Record>(arena, records.len)
sort.stable_by(records, scratch, by_key)
```

To give the memory back, take `mem.arena_mark(arena)` before the push and
`mem.arena_rewind(arena, mark)` after the sort.

## std/testing

The typed `expect_equal_*` functions are one generic `expect_equal`, and
`dyn fix` renames them. Text compares by content, everything else with `==`.

```dyn
// Before
testing.expect_equal_usize(count, 3, "count")
testing.expect_equal_bytes(name, "dyn", "name")

// After
testing.expect_equal(count, 3, "count")
testing.expect_equal(name, "dyn", "name")
```

When one argument is a mutable slice (`[]u8`) and the other constant (a
literal), name the type: `testing.expect_equal<[]const u8>(buffer[..], "dyn",
"name")`.

`testing.Random`, `random`, `random_next` and `random_below` are no longer
public: they are the generator `fuzz` and `check_property` mutate with. Use
`std/rand` (`rand.seeded`, `rand.next_u64`, `rand.below`). It is a different
generator, so the values change.

## std/mem forwards

`mem.equal`, `mem.fill` and `mem.zero` forwarded to `std/slice`, and
`mem.compare` to `std/bytes`. `dyn fix` rewrites them and adds the `use`:

```dyn
// Before
if mem.equal(left, right) { mem.zero(buffer) }

// After
use "std/slice"

if slice.equal(left, right) { slice.zero(buffer) }
```

`mem.copy` and `mem.move`, which panic on a short destination where
`slice.copy` and `slice.move` truncate, stay in `std/mem`, as do `mem.clear`
and `mem.swap`. `slice.eql` is now `slice.equal`, matching `bytes.equal`
(`dyn fix` renames it).

## std/reflect

`reflect.same`, `is_number`, `is_aggregate`, `element_is` and `result_is`
are removed. Compare the ids, or test the category:

```dyn
// Before
if reflect.same(a, b) && reflect.is_number(a) { ... }

// After
kind := reflect.category(a)
if a.id == b.id && (kind == reflect.Kind.Integer || kind == reflect.Kind.Float) { ... }
```
