#!/usr/bin/env python3
"""core/container/pool: generation-checked handles find stale use (debug and release)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

PROGRAM = '''use bytes "core/bytes"
use pool "core/container/pool"
use strings "core/strings"

struct Enemy {
  hp: i32,
  name: str,
}

struct Room {
  name: str,
  // Text in the entity's owned region. Room owns mem: region, which
  // auto-releases when pool.remove or pool.clear overwrites the slot.
  messages: [..]str,
  mem: region,
}

use "core/mem"
fn check(ok: bool, what: str) {
  if !ok { #panic(what) }
}

fn missing_room(rooms: *pool.Pool<Room>, handle: pool.Handle) bool {
  _ = pool.get_ref(rooms, handle) catch err {
    return err == .Missing
  }
  return false
}

fn missing(enemies: *pool.Pool<Enemy>, handle: pool.Handle) bool {
  _ = pool.get(enemies, handle) catch err {
    case err {
      .Missing => { return true }
      .Full => { return false }
    }
  }
  return false
}

fn is_full(enemies: *pool.Pool<Enemy>) bool {
  _ = pool.add(enemies, Enemy{ hp: 40 }) catch err {
    case err {
      .Full => { return true }
      .Missing => { return false }
    }
  }
  return false
}

fn worn_full(worn: *pool.Pool<u64>) bool {
  _ = pool.add(worn, 6) catch err {
    return err == .Full
  }
  return false
}

fn main() {
  region {
    enemies := pool.make<Enemy>(3)
    check(pool.capacity(&enemies) == 3 && pool.len(&enemies) == 0, "empty")
    check(missing(&enemies, pool.Handle{}), "zero handle")
    a := pool.add(&enemies, Enemy{ hp: 10, name: "a" }) catch { #panic("add a") }
    b := pool.add(&enemies, Enemy{ hp: 20, name: "b" }) catch { #panic("add b") }
    c := pool.add(&enemies, Enemy{ hp: 30, name: "c" }) catch { #panic("add c") }
    check(pool.len(&enemies) == 3, "len 3")
    check(is_full(&enemies), "full")
    eb := pool.get_ref(&enemies, b) catch { #panic("get_ref b") }
    eb.hp -= 5
    check((pool.get(&enemies, b) catch { #panic("get b") }).hp == 15, "write through get_ref")
    copy := pool.get(&enemies, b) catch { #panic("get b copy") }
    copy.hp = 1
    check((pool.get(&enemies, b) catch { #panic("get b again") }).hp == 15, "get is a copy")
    // Remove, then the handle is stale, before and after the slot is reused.
    pool.remove(&enemies, b)
    check(!pool.is_live(&enemies, b) && missing(&enemies, b), "stale after remove")
    check(eb.hp == 0, "removed value is zeroed")
    check(pool.len(&enemies) == 2, "len after remove")
    pool.remove(&enemies, b)
    check(pool.len(&enemies) == 2, "double remove does nothing")
    d := pool.add(&enemies, Enemy{ hp: 99, name: "d" }) catch { #panic("add d") }
    check(d.index == b.index && d.generation != b.generation, "slot reused")
    check(missing(&enemies, b), "stale after reuse")
    check((pool.get(&enemies, d) catch { #panic("get d") }).hp == 99, "new value")
    // A handle out of range, or with a free (even) generation, never resolves.
    check(missing(&enemies, pool.Handle{ index: 7, generation: 1 }), "out of range")
    check(missing(&enemies, pool.Handle{ index: a.index, generation: a.generation + 1 }), "even generation")
    // Walk the live values; removing the current one is fine.
    pool.remove(&enemies, a)
    total: i32 = 0
    seen: usize = 0
    it := pool.walk(&enemies)
    for pool.next(&it) {
      total += it.value.hp
      seen += 1
      check(pool.is_live(&enemies, it.handle), "walk handle")
      pool.remove(&enemies, it.handle)
    }
    check(seen == 2 && total == 129 && pool.len(&enemies) == 0, "walk")
    check(missing(&enemies, c) && missing(&enemies, d), "removed by walk")

    // Removed slots go to the back of the free list: the oldest free slot is
    // reused first, so a stale address stays zero for as long as possible.
    queue := pool.make<u64>(3)
    q0 := pool.add(&queue, 1) catch { #panic("q0") }
    q1 := pool.add(&queue, 2) catch { #panic("q1") }
    pool.remove(&queue, q0)
    q2 := pool.add(&queue, 3) catch { #panic("q2") }
    check(q2.index == 2, "fresh slot before the removed one")
    q3 := pool.add(&queue, 4) catch { #panic("q3") }
    check(q3.index == q0.index, "removed slot reused last")
    _ = q1

    // A slot whose generation would wrap is retired, never reused.
    worn := pool.make<u64>(1)
    worn.generations[0] = 4294967292
    h := pool.add(&worn, 5) catch { #panic("add worn") }
    check(h.generation == 4294967293, "worn generation")
    pool.remove(&worn, h)
    check(worn_full(&worn) && pool.len(&worn) == 0, "retired slot")
    check(!pool.is_live(&worn, h), "retired handle")
    // A zero-capacity pool is always full.
    none := pool.make<u8>(0)
    check(!pool.is_live(&none, pool.Handle{ generation: 1 }), "empty pool")

    // Entities with owned `mem: region`: auto-released on pool.remove and pool.clear.
    rooms := pool.make<Room>(8)
    check(missing_room(&rooms, pool.Handle{}), "zero handle room Missing")
    lobby := pool.add(&rooms, Room{}) catch { #panic("add lobby") }
    games := pool.add(&rooms, Room{}) catch { #panic("add games") }

    r_lobby := pool.get_ref(&rooms, lobby) catch { #panic("get lobby") }
    in r_lobby.mem {
      r_lobby.name = mem.clone("lobby")
      #push(&r_lobby.messages, strings.format("hi {}", 1))
    }

    r_games := pool.get_ref(&rooms, games) catch { #panic("get games") }
    in r_games.mem {
      r_games.name = mem.clone("games")
      #push(&r_games.messages, strings.format("chess"))
    }

    // Removing lobby auto-releases its owned region; reopening gets a fresh slot.
    pool.remove(&rooms, lobby)
    check(missing_room(&rooms, lobby), "stale handle room Missing")
    music := pool.add(&rooms, Room{}) catch { #panic("add music") }
    r_music := pool.get_ref(&rooms, music) catch { #panic("get music") }
    in r_music.mem {
      r_music.name = mem.clone("music")
    }
    in r_games.mem {
      check(r_games.name == "games" && r_games.messages[0] == "chess", "sibling intact")
    }
    in r_music.mem {
      check(r_music.name == "music", "reopened room intact")
    }

    // pool.clear removes every live slot and releases each entity's region.
    pool.clear(&rooms)
    check(pool.is_empty(&rooms), "clear emptied rooms")
    check(missing_room(&rooms, games) && missing_room(&rooms, music), "cleared handles Missing")
    for _ in 0..5 {
      h1 := pool.add(&rooms, Room{}) catch { #panic("loop h1") }
      h2 := pool.add(&rooms, Room{}) catch { #panic("loop h2") }
      r1 := pool.get_ref(&rooms, h1) catch { #panic("loop r1") }
      in r1.mem { r1.name = mem.clone("one") }
      r2 := pool.get_ref(&rooms, h2) catch { #panic("loop r2") }
      in r2.mem { r2.name = mem.clone("two") }
      pool.clear(&rooms)
    }

    // pool.reserve grows capacity explicitly while preserving live/stale handles
    // and moving nocopy elements (including owned regions).
    grow_rooms := pool.make<Room>(2)
    g0 := pool.add(&grow_rooms, Room{}) catch { #panic("add g0") }
    g1 := pool.add(&grow_rooms, Room{}) catch { #panic("add g1") }
    rg0 := pool.get_ref(&grow_rooms, g0) catch { #panic("get g0") }
    in rg0.mem { rg0.name = mem.clone("alpha") }
    rg1 := pool.get_ref(&grow_rooms, g1) catch { #panic("get g1") }
    in rg1.mem { rg1.name = mem.clone("beta") }
    pool.remove(&grow_rooms, g0)
    pool.reserve(&grow_rooms, 5)
    check(pool.capacity(&grow_rooms) == 5 && pool.len(&grow_rooms) == 1, "reserve grew to 5")
    check(missing_room(&grow_rooms, g0), "removed handle stays stale after reserve")
    rg1_after := pool.get_ref(&grow_rooms, g1) catch { #panic("g1 after reserve") }
    check(rg1_after.name == "beta", "live nocopy room survived reserve")
    // Fill all 4 remaining slots (reused slot 0 + 3 new slots).
    for _ in 0..4 {
      _ = pool.add(&grow_rooms, Room{}) catch { #panic("fill after reserve") }
    }
    check(pool.len(&grow_rooms) == 5, "all 5 slots filled")
    // Reserve from empty (capacity 0) also works.
    z := pool.make<i32>(0)
    pool.reserve(&z, 3)
    check(pool.capacity(&z) == 3, "reserve from zero")
    z0 := pool.add(&z, 42) catch { #panic("z0") }
    check((pool.get(&z, z0) catch { #panic("get z0") }) == 42, "get after zero reserve")
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-pool-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(PROGRAM)
    output = project / 'program'
    for release in (False, True):
        subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output),
                        *(['--release'] if release else [])], check=True, timeout=90)
        subprocess.run([str(output)], check=True, timeout=10)
    # A get through a stale handle that is not handled is a compile error.
    (project / 'main.dyn').write_text('use pool "core/container/pool"\n\nfn main() {\n  region {\n    p := pool.make<i32>(1)\n    x := pool.get(&p, pool.Handle{})\n    _ = x\n  }\n}\n')
    result = subprocess.run([DYN, 'check', str(project), '--no-cache'], capture_output=True, text=True, timeout=30)
    assert result.returncode != 0, result.stderr
print('PASS pool: add/get/get_ref/remove/clear, stale and reused handles Missing, Full, walk, retired generations (debug/release)')
