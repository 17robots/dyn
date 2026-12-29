# Collections

Everyday dynamic lists, hash maps, and sets are built into Dyn (`[..]T` and `map[K]V`) and
allocate in the active `region`. Specialized containers live in `core/container` (OS-free; functions
that allocate declare `in region`).

| Need | Use | Moves items | Allocates on add |
| --- | --- | --- | --- |
| Everyday growing list | `[..]T` (built-in) | Yes, when it grows | Yes |
| Lookup by key | `map[K]V` (built-in) | Yes, when it grows | Yes |
| Membership (set) | `map[K]bool` (built-in) | Yes, when it grows | Yes |
| Bytes or text builder | `strings.Builder` (`core/strings`) | Yes, when it grows | Yes |
| Long list with stable items | Chunk list (`core/container/chunk`) | Never | One chunk at a time |
| Links through your own nodes | Intrusive list or tree (`core/container/list`) | Never | No |
| Smallest (or most urgent) first | `pqueue.Queue<T>` (`core/container/pqueue`) | Yes, when it grows | Yes |
| Lookup through your own nodes | `core/container/chain` | Never | No, only the slots |
| Objects deleted one by one, behind stale checks | `pool.Pool<T>` (`core/container/pool`) | Never | No, slots come at init |
| Stale checks on your own slot array | Generation handles (`core/container/slot_map`) | Never | No |
| First in, first out over fixed storage | `ring.Ring<T>` (`core/container/ring`) | Never | No |

Pops and lookups that can miss in `core/container/{list,chain,slot_map,chunk}` return `*T!`
(failing when empty or absent—handled with `try`, `catch fallback`, or `catch { ... }`), with no
sentinel stub needed. Small `T!E` results (<= 24 bytes on 64-bit targets) return in registers.

## Dynamic arrays: `[..]T`

`[..]T` is the built-in growable dynamic array. It is `nocopy`, starts empty with zero allocation
(`xs: [..]T`), and binds to the active `region` on its first `#push` or `#reserve`. Everything it
allocates is reclaimed automatically when its region ends.

```dyn
use "std/console"

struct Enemy {
  hp: i32,
}

fn main() {
  region {
    enemies: [..]Enemy
    #reserve(&enemies, 4)
    #push(&enemies, Enemy{ hp: 10 })
    #push(&enemies, Enemy{ hp: 300 })
    enemies[1].hp -= 50
    for *e in enemies {
      e.hp += 1
    }
    for e, i in enemies {
      console.println("{}: hp={}", i, e.hp)
    }
    last := #pop(&enemies) catch (Enemy{})
    console.println("popped hp={}, {} left", last.hp, enemies.len)
  }
}
```

- **Operations:**
  - `#push(&xs, value)` appends `value`, growing in its region and panicking safely on OOM/limit (use `#push(&xs, #take(&item))` for `nocopy` elements).
  - `#pop(&xs)` removes and returns the last element as `T!`, failing when empty (`#pop(&xs) catch fallback`).
  - `#remove(&xs, index)` removes and returns the element at `index` as `T` (panics out of bounds; discarding a `region`-owning element auto-releases its region; use `slice.swap_remove(&xs, index) -> T` for O(1) unordered removal).
  - `#reserve(&xs, count)` ensures capacity for at least `count` elements up front (panicking on OOM/limit; use `#try_reserve(&xs, count) -> !` to handle exhaustion).
  - `#clear(&xs)` empties the array while keeping capacity (auto-releases elements owning a `region`).
  - `mem.clone_array(&xs)` (`core/mem`) deep-copies `xs` into the active region (`[..]T`, or `mem.try_clone_array(&xs)` for `[..]T!`).
- **Indexing, slicing, and iteration:** `xs[i]` indexes with bounds checking, `xs[..]` / `xs[a..b]`
  produces a `[]T` slice view, and `xs.len` / `xs.cap` are read-only `usize` fields. `for x in xs`,
  `for *x in xs` and `for x, i in xs` work directly on `[..]T`.
- **Borrow invalidation:** within a function, mutating `xs` (`#push`, `#pop`, `#remove`, `#clear`,
  `#reserve`, or passing `&xs` mutably) invalidates local borrows (`p := &xs[i]`, `s := xs[..]`);
  using an invalidated borrow is a compile error.
- **Growth:** small tables reuse an 8-bucket power-of-two free list inside the region; on 64-bit OS
  targets, arrays crossing 16 KiB graduate to a 64 MiB virtual lane inside the region's single
  virtual mapping so further growth takes zero copies and zero syscalls. Call `#reserve(&xs, count)`
  before a bounded `#push` loop (`dyn vet` flags loops that forget it).

## Hash maps and sets: `map[K]V`

`map[K]V` is the built-in open-addressed hash map with 7-bit hash tags and inlined keyed hashing.
Like `[..]T`, it is `nocopy`, starts empty with zero allocation (`m: map[K]V`), and allocates in the
active `region`.

```dyn
use "std/console"

fn main() {
  region {
    ages: map[str]i32
    #set(&ages, "ada", 36)
    p := #get(&ages, "ada") catch nil
    age: i32 = 0
    if p != nil { age = p.* }
    console.println("ada: {}", age)

    visits: map[str]u64
    v := #get(&visits, "ada") catch nil
    if v != nil { v.* += 1 } else { #set(&visits, "ada", 1) }
    for k, count in visits {
      console.println("{}: {}", k, count)
    }
    _ = #delete(&visits, "ada") catch {}
  }
}
```

- **Key types:** integers, enums, `bool`, pointers, `str`, and plain structs or fixed arrays of
  hashable fields work out of the box—including structs with padding bytes (hashed and compared
  field-by-field so padding never affects lookup). Keys are stored without silent cloning; when
  inserting a `str` key from an inner scratch region, explicitly `mem.clone(key)` into the map's
  region. For custom equivalence or hashing, supply named functions or non-capturing inline `fn`
  literals in the type: `map[K, hash_fn, eq_fn]V` with `fn(K) u64` and `fn(K, K) bool`.
- **Operations:**
  - `#set(&m, k, v)` inserts or overwrites `v` and returns `*V` to the stored slot, growing in its region and panicking safely on OOM/limit (auto-releases an overwritten value owning a `region`; use `#try_reserve` first to handle exhaustion).
  - `#get(&m, k)` returns `*V!` (or `*const V!` on a `*const` map), failing when `k` is absent.
  - `k in m` returns `bool` membership. Avoid `if k in m { p := #get(&m, k) catch ... }` (which hashes
    twice; `dyn vet` warns and suggests `#get(&m, k) catch ...`).
  - `#delete(&m, k)` removes `k` and returns `V!`, moving out the stored value or failing if absent (discarding with `_ = #delete(&m, k) catch {}` auto-releases a removed value owning a `region`).
  - `#reserve(&m, count)` pre-sizes the table (panics on OOM/limit; use `#try_reserve(&m, count) -> !` to handle exhaustion); `#clear(&m)` empties it;
    `mem.clone_map(&m)` (`core/mem`) deep-copies it into the active region (`map[K]V`, or `mem.try_clone_map(&m)` for `map[K]V!`).
    `m.len` and `m.cap` are read-only `usize` fields.
- **Iteration:** `for k in m`, `for k, v in m`, and `for k, *v in m` visit every entry in
  unspecified order. For `nocopy` value types (such as structs
  owning `mem: region`), bind by pointer (`for k, *doc in docs`).
- **Borrow invalidation:** mutating `m` invalidates local `#get(&m, k)` pointers within the
  function at compile time.
- **Sets:** represent a set as `map[K]bool` (or `map[K]Empty` with `struct Empty {}`):

```dyn
struct Point { x: i32, y: i32 }

fn main() {
  region {
    visited: map[Point]bool
    p := Point{ x: 1, y: 2 }
    if !(p in visited) {
      #set(&visited, p, true)
    }
    for pt in visited {
      _ = pt.x
    }
  }
}
```

## Byte/string builder

`strings.Builder` in `core/strings` is a byte-oriented builder backed by `[..]u8` in the active
region, usable for UTF-8 strings without imposing text validation. `text: strings.Builder` starts
empty; `strings.make_builder(cap)` preallocates. For fixed storage that must never grow, write into
a `fmt.Buffer` (`core/fmt`) instead.

```dyn
use "core/strings"

fn main() {
  storage: [256]u8
  region scratch(storage[..]) {
    text: strings.Builder
    strings.push(&text, "hello")
    _ = strings.bytes(&text)
  }
}
```

- `push(&builder, str)`, `push_bytes`, `push_byte`, and `push_format` grow geometrically in the
  active region; `reserve` preallocates capacity.
- Appending bytes borrowed from the same builder is supported, including during growth.
- `clear` retains capacity. Reacquire `strings.bytes(&text)` / `strings.text(&text)` views after
  mutation.
- A builder is `nocopy`: pass it by pointer. No internal locking.

## Chunk lists

`core/container/chunk` grows a list in fixed-size chunks in the active region, so nothing is ever
copied and element addresses never change. For a different chunk size, declare your own structs with
the same field names (`first`, `last`, `total` and `next`, `count`, `items`):

```dyn
use "core/container/chunk"

fn spawn(enemies: *chunk.List<Enemy>) in region {
  enemy := chunk.push(enemies, Enemy{ hp: 10 })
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

- `chunk.push(&list, value)` returns the stored element's stable `*E`.
- `chunk.at<Enemy>(&list, index)` walks to one element and returns `*Enemy!`, failing when `index`
  is past the end; `chunk.to_slice<Enemy>(&list)` copies the whole list into one contiguous slice
  in the active region.

## Intrusive lists and trees

`core/container/list` links nodes through fields on your own struct: `next`, `prev`, `first`,
`last`, `parent`, and `free_next`. A struct missing a field the function needs is a compile error at
the call (`Node has no field 'prev'`). Pop operations (`sll_stack_pop`, `sll_queue_pop`,
`free_pop`) return `*T!` and fail when empty:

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

fn reuse(first_free: **Node, root: *Node) *Node in region {
  node := list.free_pop(first_free) catch {
    fresh := #alloc(Node)
    list.tree_push_child(root, fresh)
    return fresh
  }
  node.* = .{}
  list.tree_push_child(root, node)
  return node
}
```

- Stacks and queues use `next`: `sll_stack_push`/`sll_stack_pop` (`*T!`),
  `sll_queue_push`/`sll_queue_pop` (`*T!`).
- Doubly linked lists use `next` and `prev`: `dll_push_back`, `dll_push_front`, `dll_insert_after`,
  `dll_remove`.
- Trees add `parent`, `first`, and `last`: `tree_push_child`, `tree_remove`.
- Free lists use their own link, `free_next`, so freeing a node cannot corrupt another list. Unlink
  a node before freeing it.

## Intrusive chained hash tables

`core/container/chain` allocates nothing after its fixed slot slice (`[]*T`) and never moves nodes.
Nodes chain through `key`, `hash`, and `hash_next`, and `chain.find` returns `*T!`:

```dyn
use "core/hash"
use "core/container/chain"

struct Symbol { key: []const u8, hash: u64, hash_next: *Symbol, kind: u32 }

fn define(table: []*Symbol, symbol: *Symbol, seed: u64) {
  symbol.hash = hash.siphash13(seed, symbol.key)
  chain.insert(table, symbol)
}

fn lookup(table: []*Symbol, name: []const u8, seed: u64) *Symbol! {
  return chain.find(table, hash.siphash13(seed, name), name)
}
```

- `chain.slots<Symbol>(count)` allocates the slot slice in the active region. The slot count is
  fixed; choose it for the expected size.
- `hash.siphash13(seed, key)` (`core/hash`) resists hash-flooding collisions when seeded from
  `std/crypto/random`.
- `insert` does not check for an existing key. `remove` returns whether the node was in the table.

## Pools

`core/container/pool` keeps up to a fixed number of values of one type in the active region and
hands out a generation-checked `Handle` for each. Removing a value frees its slot for reuse, and
every copy of the old handle stops resolving (`PoolErr.Missing`).

```dyn
use "core/container/pool"

struct Enemy {
  hp: i32,
}

fn hit(enemies: *pool.Pool<Enemy>, target: pool.Handle) !pool.PoolErr {
  enemy := try pool.get_ref(enemies, target)
  enemy.hp -= 10
}

fn main() {
  region {
    enemies := pool.make<Enemy>(1024)
    boss := pool.add(&enemies, .{ hp: 300 }) catch { #panic("no room") }
    hit(&enemies, boss) catch {}
    pool.remove(&enemies, boss)
    hit(&enemies, boss) catch {} // Missing: the boss is gone
  }
}
```

- `pool.make<T>(capacity)` allocates all slots at once in the active region (`add` fails with
  `.Full` when every slot is live).
- `get` returns a copy and `get_ref` the value's address. Both fail with `.Missing` for a removed,
  reused, zero, or out-of-range handle; `is_live` returns `bool`.
- Pooled structs that need independently reclaimed dynamic storage can own a `mem: region` field,
  which auto-releases when `pool.remove` or `pool.clear` resets the slot.
- `remove` zeroes the value and puts the slot at the back of the free list. `walk` and `next` visit
  live values in slot order (`it := pool.walk(&enemies); for pool.next(&it) { ... }` reads
  `it.handle` and `it.value`).
- Values never move, so an address from `get_ref` stays valid until its slot is removed. Keep the
  handle, not the address, across code that may remove. Handles are process-local, not serializable
  IDs or security capabilities.

## Generation handles

`core/container/slot_map` gives generation-checked handles into a caller-laid-out slot array with
zero allocation. The slot struct carries `generation: u32`; an odd generation means live, and
`slots.resolve` returns `*T!`:

```dyn
use slots "core/container/slot_map"

struct Enemy { generation: u32, free_next: *Enemy, hp: i32 }

fn damage(enemies: []Enemy, target: slots.Handle) {
  enemy := slots.resolve(enemies, target) catch { return }
  enemy.hp -= 10
}
```

- `reset(node)` zeroes the other fields and marks the slot live. `retire(node)` frees it so
  outstanding handles fail to resolve.
- `handle_of(slots, node)` makes a handle; `resolve` returns `*T!`, failing for a stale, zero, or
  out-of-range handle. A zero `Handle{}` never resolves.

## Priority queues

`core/container/pqueue` is a binary heap backed by a built-in `[..]T` in the active region. `pop`
returns the value that sorts first under the `less` function:

```dyn
use "core/container/pqueue"

struct Step {
  cost: u32,
  node: u32,
}

fn cheaper(a: Step, b: Step) bool {
  return a.cost < b.cost
}

fn main() {
  region {
    frontier := pqueue.make<Step>(cheaper)
    pqueue.push(&frontier, .{ cost: 0, node: 0 })
    for !pqueue.is_empty(&frontier) {
      step := pqueue.pop(&frontier) catch { break }
      _ = step.node
    }
  }
}
```

- `less(a, b)` is true when `a` comes out first; flip it (`a.cost > b.cost`) for largest first.
- `push` and `pop` cost O(log n); `pop` and `peek` fail with `QueueErr.Empty` on an empty queue.
- Call `pqueue.reserve(&frontier, n)` to preallocate capacity in the active region.
- The queue holds no index of its values; to lower priority, push the value again with its new cost
  and skip stale entries when they come out.
