# Arena-backed collections

| Need | Use | Moves items | Allocates on add |
| --- | --- | --- | --- |
| Bytes or text | `strings.Builder` (`heap/strings`) | Yes, when it grows | Yes |
| Everyday growing list | `array.Array<T>` (`heap/container/array`), owns its memory | Yes, when it grows | Yes |
| Long list with stable items | Chunk list | Never | One chunk at a time |
| Links through your own nodes | Intrusive list or tree | Never | No |
| Lookup by key | `map.Map<K, V>` (`heap/container/map`), owns its memory | Yes, when it grows | Yes |
| Membership | `set.Set<K>` (`heap/container/set`), owns its memory | Yes, when it grows | Yes |
| Smallest (or most urgent) first | `pqueue.Queue<T>` (`heap/container/pqueue`), owns its memory | Yes, when it grows | Yes |
| Lookup through your own nodes | `heap/container/chain` | Never | No, only the slots |
| Objects deleted one by one, behind stale checks | `pool.Pool<T>` (`heap/container/pool`) | Never | No, slots come at init |
| Stale checks on your own slot array | Generation handles | Never | No |

## Byte/string builder

`strings.Builder` in `heap/strings` is a byte-oriented builder usable for UTF-8 strings
without imposing text validation. `strings.Builder{ arena: arena }` starts empty;
`strings.make_builder(arena, cap)` preallocates; `strings.Builder{ storage: bytes, arena: arena }`
uses borrowed stack or arena storage first. The builder grows only in the arena it holds and
never obtains heap memory implicitly. For fixed storage that must
never grow, write into a `fmt.Buffer` instead.

```dyn
use "heap/mem"
use "heap/strings"

fn main() {
  storage: [256]u8
  arena := mem.arena_from_buffer(storage[..])
  text := strings.Builder{ arena: arena }
  strings.push(&text, "hello")
  _ = strings.bytes(&text)
}
```

- `push(&builder, bytes)`, `push_byte` and `push_format` grow geometrically; `reserve`
  reserves exact capacity. Both use the builder's arena. Both panic when the arena runs out, like any arena push; they cannot
  fail otherwise.
- Appending bytes borrowed from the same builder is supported, including during growth.
- `clear` retains capacity.
- Reacquire byte views after mutation. Old arena buffers remain allocated; growth cannot
  reclaim them without invalidating other arena allocations. Reset/release the owning arena
  only after all builder uses and borrowed views have ended.
- A builder is `nocopy`: pass it by pointer. No internal locking.

Most collections are slices and plain structs that you declare, and std supplies
generic functions that work on them. `array.Array<T>`, `chunk.List<T>`,
`map.Map<K, V>`, `set.Set<K>`, `pqueue.Queue<T>` and `ring.Ring<T>` are the generic types. Each job has one
shape:

| Job | Shape |
| --- | --- |
| Fixed list | a slice from `mem.push_array<T>(arena, n)` |
| Growing list | `array.Array<T>` with `array.make<T>()` (`heap/container/array`) |
| Growing list on a shared arena | a chunk list (`heap/container/chunk`) |
| Trees, free lists, an item in several lists | intrusive links (`core/container/list`) |
| Lookup by key | `map.Map<K, V>` with `map.make<K, V>()` (`heap/container/map`) |
| Membership, such as cells already visited | `set.Set<K>` with `set.make<K>()` (`heap/container/set`) |
| Take the smallest next, as in Dijkstra's search | `pqueue.Queue<T>` with `pqueue.make<T>(less)` (`heap/container/pqueue`) |
| Lookup through your own nodes | hash slots chained through `hash_next` (`heap/container/chain`) |
| Objects deleted one by one, referred to by handle | `pool.Pool<T>` with `pool.make<T>(arena, capacity)` (`heap/container/pool`) |
| References into slots you lay out yourself | generation handles (`core/container/slot_map`) |
| First in, first out over fixed storage | `ring.Ring<T>` from `ring.make<T>(storage)` (`core/container/ring`) |

Lookups that can miss take a stub and return it instead of nil. A stub is a
constant, so reading it is safe and writing through it is a compile error:

```dyn
const nil_entity: Entity = Entity{}
```

## Arrays

`heap/container/array` is the everyday growing list. An array owns its memory:
an arena of its own, made at the first push and given back by `release`.

```dyn
use "heap/container/array"

struct Enemy {
  hp: i32,
}

fn main() {
  enemies := array.make<Enemy>()
  defer array.release(&enemies)
  array.push(&enemies, Enemy{ hp: 10 })
  boss := array.push_ref(&enemies, Enemy{ hp: 300 })
  boss.hp -= 50
  first := array.get(&enemies, 0) catch (Enemy{})
  _ = first.hp
  for *e in enemies.items {
    e.hp += 1
  }
}
```

- `array.make<T>()` takes OS pages. `array.make_in<T>(arena)` takes its blocks
  from `arena`, a few KiB at a time, for many small arrays; `release` gives them
  back to `arena` for the next array.
- Elements must not hold pointers, apart from text (`[]u8`, `[]const u8`),
  which `push` copies into the array. An element type that points elsewhere,
  such as a struct with a text field, is a compile error at `make`; use
  `array.make_borrowing<T>(arena)`, which copies nothing, and keep what the
  elements point to alive while the array uses it.
- An `Array` is `nocopy`: pass `&enemies`. A struct holding one is `nocopy` too.
  Arrays, maps, rings and chunk lists can hold `nocopy` values: move one in
  with `array.push(&squads, #take(&squad))`, and `remove`, `swap_remove` and
  `pop` move it back out. `get` copies, so use `get_ref` for them.
- `items` is an ordinary slice: index it, walk it, pass it on. An `Array`
  itself is not iterable, so `for e in enemies` is an error; loop over
  `enemies.items`.
- `push` adds to the end; `push_ref` also returns the new element. `push_all`
  adds a slice, `pop` removes and returns the last element and fails with
  `OutOfRange` when the array is empty, and `clear` empties the array.
- `get` and `last` return a copy, or fail with `OutOfRange`. `get_ref` and
  `last_ref` return the element's address.
- A full array grows to twice the size. Copies of text elements live in a
  second arena, so the storage usually grows in place. When it cannot, the
  elements move to new storage and the old storage stays, untouched, until
  `release`: an element address or a copy of `items` from before the push
  reads an old copy, never memory something else now uses.
  `array.reserve(&a, n)` takes room for `n` elements up front.

Walking an array uses the ordinary `for` forms on `items`: a copy of each
element, a pointer to change it in place, and the index when the body needs it:

```dyn
use "heap/container/array"
use "heap/mem"
use "std/console"

fn main() {
  scores := array.make<i32>()
  defer array.release(&scores)
  array.push(&scores, 90)
  array.push(&scores, 85)
  for score, i in scores.items {
    console.println("{}: {}", i, score)
  }
  for *score in scores.items {
    score.* += 1
  }
  last := array.pop(&scores) catch 0 // pop fails when the array is empty
  console.println("last {}, {} left", last, array.len(&scores))
}
```

## Chunk lists

A chunk list grows on any arena, including one shared with other data. For a
different chunk size, declare your own structs with the same field names:

```dyn
use "heap/container/chunk"

fn spawn(arena: *mem.Arena, enemies: *chunk.List<Enemy>) {
  enemy := chunk.push(arena, enemies, Enemy{hp: 10})
  enemy.hp += 1
  it := enemies.first
  for it != nil {
    for i in 0..it.count {
      it.items[i].hp -= 1
    }
    it = it.next
  }
}
```

- `push` returns the stored element; its address never changes.
- `at(&list, index, &nil_enemy)` walks to one element; `to_slice(T, &arena, &list)`
  copies the whole list into one contiguous slice.

## Intrusive lists and trees

`core/container/list` links nodes through fields on your own struct: `next`,
`prev`, `first`, `last`, `parent` and `free_next`. A struct missing a field the
function needs is a compile error at the call (`Node has no field 'prev'`).

```dyn
use "core/container/list"

struct Node {
  parent: *Node,
  first: *Node,
  last: *Node,
  next: *Node,
  prev: *Node,
  free_next: *Node,
}

const nil_node: Node = Node{}

fn reuse(first_free: **Node, root: *Node, arena: *mem.Arena) *Node {
  node := list.free_pop(first_free, &nil_node)
  if node == &nil_node {
    node = mem.push<Node>(arena)
  } else {
    #init(node)
  }
  list.tree_push_child(root, node)
  return node
}
```

- Stacks and queues use `next`: `sll_stack_push/pop`, `sll_queue_push/pop`.
- Doubly linked lists use `next` and `prev`: `dll_push_back`, `dll_push_front`,
  `dll_insert_after`, `dll_remove`.
- Trees add `parent`, `first` and `last`: `tree_push_child`, `tree_remove`.
- Free lists use their own link, `free_next`, so freeing a node cannot corrupt
  another list. Unlink a node before freeing it.

## Hash tables

`heap/container/map` is the everyday map. Like an array, it owns its memory and
needs no node struct:

```dyn
use "heap/container/map"

fn main() {
  ages := map.make<[]const u8, i32>()
  defer map.release(&ages)
  map.insert(&ages, "ada", 36)
  age := map.get(&ages, "ada") catch 0
  _ = age
  visits := map.make<[]const u8, u64>()
  defer map.release(&visits)
  map.upsert_ref(&visits, "ada", 0).* += 1
  for entry in map.walk(&visits) {
    _ = entry.value
  }
}
```

`map.make<K, V>()` and `map.make_in<K, V>(arena)` work for keys that are integers, enums,
bools, pointers or text (`[]u8`, `[]const u8`): they hash and compare by value, text by
content. Structs and arrays of integers, enums and bools work too when they have no padding
bytes (`TypeInfo.unique_bytes`), so `struct Point { x: i32, y: i32 }` is a key as it is: they
hash and compare as their bytes. Give a struct with a gap, such as `{ a: u8, b: u32 }`, an
explicit `pad: [3]u8` field. Any other key type, such as a struct holding a float or text, is a
compile error at that `make`; give
`map.make_with<K, V>(arena, map.DefaultSeed, hash, equal)` a pair instead:
`fn(seed: u64, key: K) u64` and `fn(a: K, b: K) bool`. A nil arena means OS pages.

Text keys and values are copied into the map, so a key can come from a buffer that
changes next. Keys or values that hold other pointers are a compile error at `make`; use
`map.make_borrowing<K, V>(arena)` (or `make_borrowing_with`), which copies nothing. For
keys an attacker chooses, pass a seed from `std/crypto/random` to
`map.make_with<K, V>(arena, seed, map.default_hash, map.default_equal)`.

`get` returns a copy of the value, or fails with `NotFound`; `contains` and `get_or`
answer without a catch. `get_ref` returns the value's address. `insert` sets a value.
`upsert_ref(&m, key, initial)` returns the value's address, adding `initial` first when it is
absent, so counting takes one lookup. `for entry in map.walk(&m)` visits every entry, in no useful
order; `entry` points at it. (`walk` and `next` are the iterator underneath: `it.item` is
the entry.) A map is `nocopy`: pass `&ages`.

Each entry has a one-byte tag beside its key and value. A lookup reads tags first and
only reads an entry whose tag matches, so large maps touch less memory.

A full map doubles its tables in place while no address from `get_ref`, `upsert_ref`
or a walk is out, so a map that only inserts and gets keeps one table's worth of memory.
After an address is handed out, growth moves the entries to new tables instead. The old
tables keep their addresses but give their pages back to the OS, so an old address reads
zeros or an old copy, never another key's value or memory something else now uses, and
faults under `--check-memory`. A `make_in` map keeps the old tables until `release`.
`map.reserve(&m, n)` takes tables for `n` entries up front.

The intrusive table below allocates nothing after its slots and never moves nodes.
A table is a slot slice, `[]*T`, and nodes chain through `key`, `hash` and
`hash_next`. Nothing is allocated after the slots:

```dyn
use "core/hash"
use "heap/container/chain"

struct Symbol { key: []const u8, hash: u64, hash_next: *Symbol, kind: u32 }
const nil_symbol: Symbol = Symbol{}

fn define(table: []*Symbol, symbol: *Symbol, seed: u64) {
  symbol.hash = hash.siphash13(seed, symbol.key)
  chain.insert(table, symbol)
}

fn lookup(table: []*Symbol, name: []const u8, seed: u64) *Symbol {
  return chain.find(table, hash.siphash13(seed, name), name, &nil_symbol)
}
```

- `slots(T, &arena, count)` makes the table. The slot count is fixed; choose it
  for the expected size.
- `hash.siphash13(seed, key)` (core/hash) is SipHash-1-3. With a seed the input cannot predict
  (from `std/crypto/random`), keys cannot be built to collide.
- `insert` does not check for an existing key. `remove` returns whether the
  node was in the table.
- Keys of other types use the same `hash` and `hash_next` fields and a
  hand-written loop over the chain.

## Pools

`heap/container/pool` keeps up to a fixed number of values of one type and
hands out a `Handle` for each. Removing a value frees its slot for reuse, and
every copy of the old handle stops resolving: `get` fails with
`PoolErr.Missing` instead of returning the next value.

```dyn
use pool "heap/container/pool"

struct Enemy {
  hp: i32,
}

fn hit(enemies: *pool.Pool<Enemy>, target: pool.Handle) !pool.PoolErr {
  enemy := try pool.get_ref(enemies, target)
  enemy.hp -= 10
}

fn main() {
  enemies := pool.make<Enemy>(1024)
  defer pool.release(&enemies)
  boss := pool.add(&enemies, Enemy{ hp: 300 }) catch { #panic("no room") }
  hit(&enemies, boss) catch {}
  pool.remove(&enemies, boss)
  hit(&enemies, boss) catch {}  // Missing: the boss is gone
}
```

- `pool.make<T>(capacity)` takes all the slots at once on OS pages of the
  pool's own, `capacity * (#sizeof(T) + 8)` bytes, and `release` gives them
  back. `pool.make_in<T>(arena, capacity)` takes them from `arena` instead,
  where they stay until the arena goes. `add` fails with `Full` when every
  slot is live.
- `get` returns a copy and `get_ref` the value's address. Both fail with
  `Missing` for a removed, reused, zero or out-of-range handle. `is_live`
  asks the same question as a `bool`.
- `arena(&pool, handle)` lazily creates a per-slot `mem.sub_arena` inside the
  pool's arena for text, arrays or maps owned by that slot. `remove`, `clear`
  and `release` release the slot's sub-arena and recycle its blocks. Flat
  pools that never call `arena` pay no sub-arena cost.
- `remove` zeroes the value, releases any per-slot sub-arena, and puts the
  slot at the back of the free list, so a stale address reads zeros for as
  long as possible. Removing a stale handle does nothing.
- `walk` and `next` visit the live values in slot order, with each one's
  handle in `it.handle` and its address in `it.value`. Removing the value
  just visited is fine.
- Values never move, so the address from `get_ref` is good until its slot
  is removed. Keep the handle, not the address, across code that may remove.
- The check is the whole cost: one compare with the capacity and one with
  the slot's generation.
- A slot's generation grows by one at each add and remove. A slot that
  reaches the last generation is retired instead of reused, so an old
  handle can never match a newer value. Handles are process-local; they
  are not IDs to save or a security capability.

## Generation handles

`core/container/slot_map` gives references into your slot array that stop
resolving once the slot is freed, even after it is reused. The slot struct
carries `generation: u32`; an odd generation means live:

```dyn
use slots "core/container/slot_map"

struct Enemy { generation: u32, free_next: *Enemy, hp: i32 }
const nil_enemy: Enemy = Enemy{}

fn damage(enemies: []Enemy, target: slots.Handle) {
  enemy := slots.resolve(enemies, target, &nil_enemy)
  if enemy != &nil_enemy {
    enemy.hp -= 10
  }
}
```

- `reset(node)` prepares a fresh or reused slot: it zeroes the other fields and
  marks the slot live. `retire(node)` frees it; outstanding handles then
  resolve to the stub.
- `handle_of(slots, node)` makes a handle; `resolve` returns the slot or the
  stub. A zero `Handle{}` never resolves.
- Handles are process-local; they are not IDs to serialize or a security
  capability.

## Sets

`heap/container/set` is a map without values. Its keys are the map's keys, struct
keys without padding included, and it owns its memory the same way:

```dyn
use "heap/container/set"

struct Point {
  x: i32,
  y: i32,
}

fn main() {
  visited := set.make<Point>()
  defer set.release(&visited)
  if set.insert(&visited, Point{ x: 1, y: 2 }) {
    // first visit
  }
  _ = set.contains(&visited, Point{ x: 1, y: 2 })
  for key in set.walk(&visited) {
    _ = key.x
  }
}
```

- `insert` returns true when the key was new, so "visit once" takes one lookup.
  `contains`, `remove` (false when absent), `len`, `is_empty` and `clear` work as
  for maps.
- `make_in`, `make_with` and `make_borrowing` mirror the map's constructors.
- `for key in set.walk(&s)` visits every key, in no useful order, as a copy (`walk`
  and `next` underneath, with the key in `it.item`).

## Priority queues

`heap/container/pqueue` is a binary heap in an array of its own. `pop` returns the
value that sorts first under the `less` function the queue was made with:

```dyn
use "heap/container/pqueue"

struct Step {
  cost: u32,
  node: u32,
}

fn cheaper(a: Step, b: Step) bool {
  return a.cost < b.cost
}

fn main() {
  frontier := pqueue.make<Step>(cheaper)
  defer pqueue.release(&frontier)
  pqueue.push(&frontier, Step{ cost: 0, node: 0 })
  for !pqueue.is_empty(&frontier) {
    step := pqueue.pop(&frontier) catch { break }
    _ = step.node
  }
}
```

- `less(a, b)` is true when `a` comes out first; flip it (`a.cost > b.cost`) for
  the largest first. Values that compare equal come out in no particular order.
- `push` and `pop` cost O(log n). `pop` and `peek` (a copy, without removing)
  fail with `QueueErr.Empty` on an empty queue.
- Values follow the array's rules: no pointers apart from text values, which are
  copied in; `make_borrowing` takes values that point elsewhere. `make_in` takes
  blocks from an arena.
- The queue holds no index of its values, so it cannot lower a value's
  priority in place. Push the value again with its new cost and skip stale ones
  when they come out, as Dijkstra's search does with a set of settled nodes.
