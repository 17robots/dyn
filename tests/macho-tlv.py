#!/usr/bin/env python3
"""Verify Mach-O TLV object emission ($tlv$init local symbols, zero in-place
addends for Apple ld-prime compatibility), built-in linker layout
(MH_HAS_TLV_DESCRIPTORS, contiguous tdata/tbss, descriptor binds/offsets)
across aarch64-macos and x86_64-macos, live multi-threaded thread_local +
std/net/http runtime on the host, and external Apple cc/ld-prime linking on
macOS."""
import os
from pathlib import Path
import platform
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build' / ('dyn-release.exe' if os.name == 'nt' else 'dyn-release'))).resolve())

MH_MAGIC_64 = 0xfeedfacf
MH_OBJECT = 1
MH_HAS_TLV_DESCRIPTORS = 0x00800000
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xb
LC_SEGMENT_64 = 0x19
LC_DYLD_INFO_ONLY = 0x80000022
N_EXT = 0x01
N_TYPE = 0x0e
N_SECT = 0x0e
S_ZEROFILL = 0x1
S_GB_ZEROFILL = 0xc
S_THREAD_LOCAL_REGULAR = 0x11
S_THREAD_LOCAL_ZEROFILL = 0x12
S_THREAD_LOCAL_VARIABLES = 0x13

CASE_BOTH = r'''#file(raw)
thread_local tl_init: u64 = 0x123456789abcdef0
thread_local tl_init2: u64 = 0x0fedcba987654321
thread_local tl_tag: []const u8 = "dyn-tlv"
thread_local tl_zero: u64
thread_local tl_zero2: u64
align(64) thread_local tl_aligned: [8]u64
fn main() {
  if tl_init == 0 || tl_init2 == 0 || tl_tag.len != 7 || tl_zero != 0 || tl_zero2 != 0 || tl_aligned[0] != 0 {
    #panic("bad")
  }
}
'''

CASE_TBSS_ONLY = r'''#file(raw)
struct ErrSlot {
  code: i32,
  buf: [64]u8,
  len: usize,
  active: bool,
}
thread_local last_err: ErrSlot
thread_local second_err: u64
align(32) thread_local third_err: [4]u64
fn main() {
  if last_err.active || last_err.code != 0 || last_err.len != 0 || second_err != 0 || third_err[0] != 0 {
    #panic("not zero")
  }
  if #cast(usize, &last_err) == #cast(usize, &second_err) || #cast(usize, &second_err) == #cast(usize, &third_err) {
    #panic("alias")
  }
  last_err.code = 42
  last_err.buf[0] = 'x'
  last_err.len = 1
  last_err.active = true
  second_err = 0x55aa55aa
  third_err[3] = 0x99887766
  if !last_err.active || last_err.code != 42 || last_err.buf[0] != 'x' || second_err != 0x55aa55aa || third_err[3] != 0x99887766 {
    #panic("write")
  }
}
'''

CASE_TDATA_ONLY = r'''#file(raw)
thread_local tl_init: u64 = 0xdeadbeefcafebabe
thread_local tl_init2: u64 = 0x1122334455667788
thread_local tl_init3: u64 = 0x0102030405060708
fn main() {
  if tl_init != 0xdeadbeefcafebabe || tl_init2 != 0x1122334455667788 || tl_init3 != 0x0102030405060708 {
    #panic("bad")
  }
  if #cast(usize, &tl_init) == #cast(usize, &tl_init2) || #cast(usize, &tl_init2) == #cast(usize, &tl_init3) {
    #panic("alias")
  }
}
'''

CASE_NO_TLS = r'''#file(raw)
fn main() {}
'''

RUNTIME_TBSS_ONLY = r'''#file(raw)
use "std/thread"

struct ErrSlot {
  code: i32,
  buf: [64]u8,
  len: usize,
  active: bool,
}

thread_local last_err: ErrSlot
thread_local second_counter: u64
align(32) thread_local third_words: [4]u64

struct WorkerResult {
  saw_zero: bool,
  distinct_locals: bool,
  final_code: i32,
  final_counter: u64,
  final_word: u64,
  addr: usize,
}

fn worker(res: *WorkerResult) {
  res.saw_zero = !last_err.active && last_err.code == 0 && last_err.len == 0 && last_err.buf[63] == 0 &&
                 second_counter == 0 && third_words[0] == 0 && third_words[3] == 0
  a0 := #cast(usize, &last_err)
  a1 := #cast(usize, &second_counter)
  a2 := #cast(usize, &third_words)
  res.distinct_locals = a0 != a1 && a1 != a2 && a0 != a2
  res.addr = a0
  last_err.code = 99
  last_err.buf[0] = 'w'
  last_err.len = 1
  last_err.active = true
  second_counter = 0xabcdef01
  third_words[3] = 0x13579bdf
  thread.yield_now()
  res.final_code = last_err.code
  res.final_counter = second_counter
  res.final_word = third_words[3]
}

fn main() {
  if last_err.active || last_err.code != 0 || last_err.len != 0 || second_counter != 0 || third_words[3] != 0 {
    #panic("main initial tbss")
  }
  if #cast(usize, &last_err) == #cast(usize, &second_counter) ||
     #cast(usize, &second_counter) == #cast(usize, &third_words) ||
     #cast(usize, &last_err) == #cast(usize, &third_words) {
    #panic("main tbss locals alias")
  }
  last_err.code = 7
  last_err.active = true
  second_counter = 4242
  third_words[3] = 8484
  region {
    res: WorkerResult
    h := thread.spawn_raw(#cast(fn(rawptr), worker), &res, thread.SpawnOptions{ stack_size: 131072 }) catch {
      #panic("spawn")
    }
    thread.join(h) catch { #panic("join") }
    if !res.saw_zero { #panic("worker initial tbss") }
    if !res.distinct_locals { #panic("worker tbss locals alias") }
    if res.final_code != 99 || res.final_counter != 0xabcdef01 || res.final_word != 0x13579bdf {
      #panic("worker final tbss")
    }
    if res.addr == #cast(usize, &last_err) { #panic("tbss alias") }
    if last_err.code != 7 || !last_err.active || second_counter != 4242 || third_words[3] != 8484 {
      #panic("main tbss clobbered")
    }
  }
}
'''

RUNTIME_FULL = r'''#file(raw)
use "core/bytes"
use "core/fmt"
use "std/net"
use "std/net/http"
use "std/net/socket"
use "std/thread"
use "std/time"

struct LocalSlot {
  code: u32,
  payload: [48]u8,
  used: usize,
  set: bool,
}

thread_local tl_init: u64 = 0x123456789abcdef0
thread_local tl_init2: u64 = 0x0fedcba987654321
thread_local tl_tag: []const u8 = "dyn-tlv"
thread_local tl_zero: u64
thread_local tl_slot: LocalSlot
align(64) thread_local tl_aligned: [8]u64

struct WorkerCtx {
  id: u64,
  saw_init: u64,
  saw_init2: u64,
  saw_tag_ok: bool,
  saw_zero: u64,
  saw_slot_zero: bool,
  saw_aligned_zero: bool,
  distinct_addrs: bool,
  final_sum: u64,
  addr: usize,
}

fn worker(ctx: *WorkerCtx) {
  ctx.saw_init = tl_init
  ctx.saw_init2 = tl_init2
  ctx.saw_tag_ok = bytes.equal(tl_tag, "dyn-tlv")
  ctx.saw_zero = tl_zero
  ctx.saw_slot_zero = !tl_slot.set && tl_slot.code == 0 && tl_slot.used == 0 && tl_slot.payload[47] == 0
  ctx.saw_aligned_zero = tl_aligned[0] == 0 && tl_aligned[7] == 0
  ctx.addr = #cast(usize, &tl_init)
  ctx.distinct_addrs = #cast(usize, &tl_init) != #cast(usize, &tl_init2) &&
                       #cast(usize, &tl_init2) != #cast(usize, &tl_tag) &&
                       #cast(usize, &tl_zero) != #cast(usize, &tl_slot) &&
                       #cast(usize, &tl_slot) != #cast(usize, &tl_aligned)

  tl_init = 1000 + ctx.id
  tl_init2 = 4000 + ctx.id
  tl_zero = 2000 + ctx.id
  tl_slot.code = #cast(u32, 50 + ctx.id)
  tl_slot.set = true
  tl_aligned[7] = 3000 + ctx.id
  for i in 0..64 {
    tl_zero += 1
    if (i & 15) == 0 {
      thread.yield_now()
    }
  }
  ctx.final_sum = tl_init + tl_init2 + tl_zero + #cast(u64, tl_slot.code) + tl_aligned[7]
}

fn fetch_fails(pool: *http.ClientPool, url: str) bool in region {
  no_headers: []const http.Header
  _ = http.client_fetch(pool, url, "GET", no_headers, "", 0) catch {
    return true
  }
  return false
}

fn main() {
  if tl_init != 0x123456789abcdef0 { #panic("main tdata init") }
  if tl_init2 != 0x0fedcba987654321 { #panic("main tdata init2") }
  if !bytes.equal(tl_tag, "dyn-tlv") { #panic("main tdata slice") }
  if tl_zero != 0 { #panic("main tbss zero") }
  if tl_slot.set || tl_slot.code != 0 || tl_slot.used != 0 { #panic("main tbss struct") }
  if tl_aligned[0] != 0 || tl_aligned[7] != 0 { #panic("main tbss aligned") }
  if #cast(usize, &tl_init) == #cast(usize, &tl_init2) || #cast(usize, &tl_zero) == #cast(usize, &tl_slot) ||
     #cast(usize, &tl_slot) == #cast(usize, &tl_aligned) {
    #panic("main tls locals alias")
  }

  tl_init = 777
  tl_init2 = 666
  tl_zero = 888
  tl_slot.code = 999
  tl_slot.set = true
  tl_aligned[7] = 1111

  region {
    ctxs: [4]WorkerCtx
    handles: [4]*thread.Thread
    for i in 0..4 {
      ctxs[i].id = #cast(u64, i + 1)
      handles[i] = thread.spawn_raw(#cast(fn(rawptr), worker), &ctxs[i], thread.SpawnOptions{ stack_size: 131072 }) catch {
        #panic("spawn")
      }
    }
    for i in 0..4 {
      thread.join(handles[i]) catch { #panic("join") }
    }

    if tl_init != 777 || tl_init2 != 666 || tl_zero != 888 || tl_slot.code != 999 || !tl_slot.set || tl_aligned[7] != 1111 {
      #panic("main tls clobbered")
    }
    main_addr := #cast(usize, &tl_init)
    for i in 0..4 {
      id := #cast(u64, i + 1)
      if ctxs[i].saw_init != 0x123456789abcdef0 { #panic("worker tdata init") }
      if ctxs[i].saw_init2 != 0x0fedcba987654321 { #panic("worker tdata init2") }
      if !ctxs[i].saw_tag_ok { #panic("worker tdata slice") }
      if ctxs[i].saw_zero != 0 { #panic("worker tbss zero") }
      if !ctxs[i].saw_slot_zero { #panic("worker tbss struct") }
      if !ctxs[i].saw_aligned_zero { #panic("worker tbss aligned") }
      if !ctxs[i].distinct_addrs { #panic("worker tls locals alias") }
      if ctxs[i].addr == main_addr { #panic("worker tls alias") }
      expected := (1000 + id) + (4000 + id) + (2000 + id + 64) + (50 + id) + (3000 + id)
      if ctxs[i].final_sum != expected { #panic("worker tls sum") }
    }

    // Exercise std/net/http's thread_local http_client_last_error path directly.
    addr := socket.ipv4(127, 0, 0, 1, 0)
    listener := net.listen_tcp_ipv4(&addr, 1) catch { #panic("listen") }
    local := socket.Address{}
    socket.local_address(listener.descriptor, &local) catch { #panic("local_address") }
    port := (#cast(u16, local.bytes[2]) << 8) | #cast(u16, local.bytes[3])
    net.listener_close(&listener)

    url_buf: [64]u8
    url := fmt.format_to(url_buf[..], "http://127.0.0.1:{}/probe", port) catch { #panic("fmt url") }
    http.client_clear_last_error()
    pool := http.ClientPool{ timeout_ns: 2 * time.Second }
    defer http.pool_close(&pool)
    if !fetch_fails(&pool, url) { #panic("expected connect failure") }
    detail := http.client_last_error()
    if !bytes.equal(#cast([]const u8, detail.op), "http.connect") { #panic("client_last_error op") }
    if !bytes.equal(#cast([]const u8, detail.host), "127.0.0.1") { #panic("client_last_error host") }
    http.client_clear_last_error()
    cleared := http.client_last_error()
    if cleared.op.len != 0 { #panic("client_clear_last_error") }
  }
}
'''

APPLE_LD_BOTH = r'''#file(raw)
thread_local tl_init_a: u64 = 0x123456789abcdef0
thread_local tl_init_b: u64 = 0x0fedcba987654321
thread_local tl_bss_a: u64
thread_local tl_bss_b: [4]u64
thread_local tl_bss_c: u64

export fn check_tlv "check_tlv_both"(tid: u64) i32 {
  if tl_init_a != 0x123456789abcdef0 { return 1 }
  if tl_init_b != 0x0fedcba987654321 { return 2 }
  if tl_bss_a != 0 || tl_bss_b[0] != 0 || tl_bss_b[3] != 0 || tl_bss_c != 0 { return 3 }
  a0 := #cast(usize, &tl_init_a)
  a1 := #cast(usize, &tl_init_b)
  b0 := #cast(usize, &tl_bss_a)
  b1 := #cast(usize, &tl_bss_b)
  b2 := #cast(usize, &tl_bss_c)
  if a0 == a1 || b0 == b1 || b1 == b2 || b0 == b2 || a0 == b0 { return 4 }
  tl_init_a = 100 + tid
  tl_init_b = 200 + tid
  tl_bss_a = 300 + tid
  tl_bss_b[0] = 400 + tid
  tl_bss_b[3] = 500 + tid
  tl_bss_c = 600 + tid
  if tl_init_a != 100 + tid || tl_init_b != 200 + tid { return 5 }
  if tl_bss_a != 300 + tid || tl_bss_b[0] != 400 + tid || tl_bss_b[3] != 500 + tid || tl_bss_c != 600 + tid { return 6 }
  return 0
}
'''

APPLE_LD_TBSS = r'''#file(raw)
thread_local bss_first: [8]u64
thread_local bss_second: u64
align(64) thread_local bss_third: [4]u64

export fn check_tlv "check_tlv_tbss"(tid: u64) i32 {
  if bss_first[0] != 0 || bss_first[7] != 0 || bss_second != 0 || bss_third[0] != 0 || bss_third[3] != 0 {
    return 1
  }
  p0 := #cast(usize, &bss_first)
  p1 := #cast(usize, &bss_second)
  p2 := #cast(usize, &bss_third)
  if p0 == p1 || p1 == p2 || p0 == p2 { return 2 }
  bss_first[0] = 10 + tid
  bss_first[7] = 20 + tid
  bss_second = 30 + tid
  bss_third[0] = 40 + tid
  bss_third[3] = 50 + tid
  if bss_first[0] != 10 + tid || bss_first[7] != 20 + tid || bss_second != 30 + tid ||
     bss_third[0] != 40 + tid || bss_third[3] != 50 + tid {
    return 3
  }
  return 0
}
'''

APPLE_LD_HARNESS = r'''
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern int check_tlv_both(uint64_t tid);
extern int check_tlv_tbss(uint64_t tid);

void dyn_check_failed(void) {
  fprintf(stderr, "dyn_check_failed\n");
  abort();
}

static void *worker(void *arg) {
  uint64_t tid = (uint64_t)(uintptr_t)arg;
  int rc1 = check_tlv_both(tid);
  if (rc1 != 0) return (void *)(intptr_t)(100 + rc1);
  int rc2 = check_tlv_tbss(tid);
  if (rc2 != 0) return (void *)(intptr_t)(200 + rc2);
  return NULL;
}

int main(void) {
  if (check_tlv_both(1) != 0) { fprintf(stderr, "main both failed\n"); return 1; }
  if (check_tlv_tbss(1) != 0) { fprintf(stderr, "main tbss failed\n"); return 2; }
  pthread_t th[3];
  for (int i = 0; i < 3; ++i) {
    if (pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)(i + 2)) != 0) return 3;
  }
  for (int i = 0; i < 3; ++i) {
    void *ret = NULL;
    if (pthread_join(th[i], &ret) != 0 || ret != NULL) {
      fprintf(stderr, "worker %d failed: %ld\n", i, (long)(intptr_t)ret);
      return 4;
    }
  }
  return 0;
}
'''


def align_up(value, alignment):
    return (value + alignment - 1) & ~(alignment - 1) if alignment > 1 else value


def read_uleb(data, at, end):
    val, shift = 0, 0
    while at < end:
        b = data[at]
        at += 1
        val |= (b & 0x7f) << shift
        if not (b & 0x80):
            return val, at
        shift += 7
    raise AssertionError('truncated ULEB128')


def read_sleb(data, at, end):
    val, shift = 0, 0
    while at < end:
        b = data[at]
        at += 1
        val |= (b & 0x7f) << shift
        shift += 7
        if not (b & 0x80):
            if b & 0x40:
                val -= 1 << shift
            return val, at
    raise AssertionError('truncated SLEB128')


def parse_macho_object(path):
    data = path.read_bytes()
    magic, cpu, subtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<IiiIIIII', data, 0)
    assert magic == MH_MAGIC_64, hex(magic)
    assert filetype == MH_OBJECT, filetype
    sections = []
    symtab = None
    dysymtab = None
    at = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, at)
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from('<I', data, at + 64)[0]
            for i in range(nsects):
                s = at + 72 + i * 80
                sectname = data[s:s + 16].split(b'\0', 1)[0].decode()
                ssegname = data[s + 16:s + 32].split(b'\0', 1)[0].decode()
                addr, size, offset, align_pow, reloff, nreloc, sflags = struct.unpack_from('<QQIIIII', data, s + 32)
                relocs = []
                for r in range(nreloc):
                    raddr, rinfo = struct.unpack_from('<II', data, reloff + r * 8)
                    relocs.append({
                        'offset': raddr,
                        'sym': rinfo & 0xffffff,
                        'pcrel': (rinfo >> 24) & 1,
                        'length': (rinfo >> 25) & 3,
                        'extern': (rinfo >> 27) & 1,
                        'type': (rinfo >> 28) & 0xf,
                    })
                sections.append({
                    'sectname': sectname,
                    'segname': ssegname,
                    'addr': addr,
                    'size': size,
                    'offset': offset,
                    'align': 1 << align_pow,
                    'flags': sflags,
                    'type': sflags & 0xff,
                    'relocs': relocs,
                })
        elif cmd == LC_SYMTAB:
            symtab = struct.unpack_from('<IIII', data, at + 8)
        elif cmd == LC_DYSYMTAB:
            dysymtab = struct.unpack_from('<IIIIII', data, at + 8)
        at += cmdsize
    assert symtab is not None and dysymtab is not None
    symoff, nsyms, stroff, strsize = symtab
    ilocalsym, nlocalsym = dysymtab[0], dysymtab[1]
    assert ilocalsym == 0
    symbols = []
    for i in range(nsyms):
        strx, ntype, nsect, ndesc, nval = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
        nul = data.index(b'\0', stroff + strx)
        name = data[stroff + strx:nul].decode()
        symbols.append({'name': name, 'type': ntype, 'sect': nsect, 'desc': ndesc, 'value': nval})
    return {'data': data, 'sections': sections, 'symbols': symbols, 'nlocalsym': nlocalsym}


def verify_macho_object(path, case_name):
    obj = parse_macho_object(path)
    secs = obj['sections']
    syms = obj['symbols']
    nlocalsym = obj['nlocalsym']
    by_type = {s['type']: (idx, s) for idx, s in enumerate(secs)}

    for idx in range(nlocalsym):
        assert (syms[idx]['type'] & N_EXT) == 0, (case_name, idx, syms[idx])
    for sym in syms:
        assert sym['name'] not in ('ltmp_tdata', 'ltmp_tbss'), (case_name, sym)

    if case_name == 'no_tls':
        assert S_THREAD_LOCAL_VARIABLES not in by_type
        assert S_THREAD_LOCAL_REGULAR not in by_type
        assert S_THREAD_LOCAL_ZEROFILL not in by_type
        assert not any(sym['name'].endswith('$tlv$init') for sym in syms)
        return

    assert S_THREAD_LOCAL_VARIABLES in by_type, f'{case_name}: object missing __thread_vars'
    _, tvars = by_type[S_THREAD_LOCAL_VARIABLES]
    assert tvars['size'] > 0 and tvars['size'] % 24 == 0, tvars
    n_desc = tvars['size'] // 24
    relocs_by_off = {r['offset']: r for r in tvars['relocs']}
    assert len(relocs_by_off) == len(tvars['relocs'])

    seen_init_syms = set()
    seen_targets = []
    for i in range(n_desc):
        base = i * 24
        r0 = relocs_by_off[base]
        assert r0['extern'] == 1 and r0['pcrel'] == 0 and r0['length'] == 3 and r0['type'] == 0, (case_name, r0)
        assert syms[r0['sym']]['name'] == '__tlv_bootstrap', (case_name, syms[r0['sym']])
        assert struct.unpack_from('<Q', obj['data'], tvars['offset'] + base)[0] == 0

        r16 = relocs_by_off[base + 16]
        assert r16['extern'] == 1 and r16['pcrel'] == 0 and r16['length'] == 3 and r16['type'] == 0, (case_name, r16)
        # Apple ld-prime drops in-place addends on __thread_vars +16 relocations:
        # the in-place qword MUST be 0 and the target MUST be a per-variable local
        # `_<sym>$tlv$init` symbol at that variable's exact offset in __thread_data/__thread_bss.
        inplace = struct.unpack_from('<Q', obj['data'], tvars['offset'] + base + 16)[0]
        assert inplace == 0, f'{case_name}: non-zero in-place addend {inplace} at __thread_vars+{base + 16}'
        assert r16['sym'] < nlocalsym, f'{case_name}: $tlv$init symbol must be local: {syms[r16["sym"]]}'
        tsym = syms[r16['sym']]
        assert (tsym['type'] & N_EXT) == 0 and (tsym['type'] & N_TYPE) == N_SECT, (case_name, tsym)
        assert tsym['name'].startswith('_') and tsym['name'].endswith('$tlv$init'), (case_name, tsym)
        assert r16['sym'] not in seen_init_syms, f'{case_name}: duplicate $tlv$init target {tsym}'
        seen_init_syms.add(r16['sym'])
        tsec = secs[tsym['sect'] - 1]
        assert tsec['type'] in (S_THREAD_LOCAL_REGULAR, S_THREAD_LOCAL_ZEROFILL), (case_name, tsym, tsec)
        sec_off = tsym['value'] - tsec['addr']
        assert 0 <= sec_off < tsec['size'], (case_name, tsym, tsec)
        seen_targets.append((tsec['type'], sec_off))

    assert len(set(seen_targets)) == len(seen_targets), (case_name, seen_targets)
    if case_name == 'tbss_only':
        assert all(t == S_THREAD_LOCAL_ZEROFILL for t, _ in seen_targets), seen_targets
        assert len(seen_targets) >= 3 and any(off > 0 for _, off in seen_targets), seen_targets
    elif case_name == 'tdata_only':
        assert all(t == S_THREAD_LOCAL_REGULAR for t, _ in seen_targets), seen_targets
        assert len(seen_targets) >= 3 and any(off > 0 for _, off in seen_targets), seen_targets
    elif case_name == 'both':
        tdata_offs = [off for t, off in seen_targets if t == S_THREAD_LOCAL_REGULAR]
        tbss_offs = [off for t, off in seen_targets if t == S_THREAD_LOCAL_ZEROFILL]
        assert len(tdata_offs) >= 2 and any(off > 0 for off in tdata_offs), tdata_offs
        assert len(tbss_offs) >= 2 and any(off > 0 for off in tbss_offs), tbss_offs


def parse_macho(path):
    data = path.read_bytes()
    magic, cpu, subtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<IiiIIIII', data, 0)
    assert magic == MH_MAGIC_64, hex(magic)
    segments = []
    dyld_info = None
    at = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, at)
        if cmd == LC_SEGMENT_64:
            segname = data[at + 8:at + 24].split(b'\0', 1)[0].decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, at + 24)
            nsects = struct.unpack_from('<I', data, at + 64)[0]
            sections = []
            for i in range(nsects):
                s = at + 72 + i * 80
                sectname = data[s:s + 16].split(b'\0', 1)[0].decode()
                ssegname = data[s + 16:s + 32].split(b'\0', 1)[0].decode()
                addr, size, offset, align_pow, reloff, nreloc, sflags = struct.unpack_from('<QQIIIII', data, s + 32)
                sections.append({
                    'sectname': sectname,
                    'segname': ssegname,
                    'addr': addr,
                    'size': size,
                    'offset': offset,
                    'align': 1 << align_pow,
                    'flags': sflags,
                    'type': sflags & 0xff,
                })
            segments.append({
                'name': segname,
                'vmaddr': vmaddr,
                'vmsize': vmsize,
                'fileoff': fileoff,
                'filesize': filesize,
                'sections': sections,
            })
        elif cmd == LC_DYLD_INFO_ONLY:
            dyld_info = struct.unpack_from('<IIIIIIIIII', data, at + 8)
        at += cmdsize
    assert dyld_info is not None, 'missing LC_DYLD_INFO_ONLY'

    # Decode rebase addresses
    rebases = []
    rebase_off, rebase_size, bind_off, bind_size = dyld_info[0], dyld_info[1], dyld_info[2], dyld_info[3]
    p, end = rebase_off, rebase_off + rebase_size
    seg_idx, seg_off = 0, 0
    while p < end:
        op = data[p]
        p += 1
        kind, imm = op & 0xf0, op & 0x0f
        if kind == 0x00:
            break
        elif kind == 0x10:
            pass
        elif kind == 0x20:
            seg_idx = imm
            seg_off, p = read_uleb(data, p, end)
        elif kind == 0x30:
            delta, p = read_uleb(data, p, end)
            seg_off += delta
        elif kind == 0x50:
            for _ in range(imm):
                rebases.append(segments[seg_idx]['vmaddr'] + seg_off)
                seg_off += 8
        else:
            raise AssertionError(f'unexpected rebase opcode {hex(op)}')

    # Decode bind (address -> symbol)
    binds = {}
    p, end = bind_off, bind_off + bind_size
    seg_idx, seg_off, sym = 0, 0, ''
    while p < end:
        op = data[p]
        p += 1
        kind, imm = op & 0xf0, op & 0x0f
        if kind == 0x00:
            break
        elif kind == 0x10:
            pass
        elif kind == 0x20:
            _, p = read_uleb(data, p, end)
        elif kind == 0x40:
            nul = data.index(b'\0', p)
            sym = data[p:nul].decode()
            p = nul + 1
        elif kind == 0x50:
            pass
        elif kind == 0x60:
            _, p = read_sleb(data, p, end)
        elif kind == 0x70:
            seg_idx = imm
            seg_off, p = read_uleb(data, p, end)
        elif kind == 0x80:
            delta, p = read_uleb(data, p, end)
            seg_off += delta
        elif kind == 0x90:
            binds[segments[seg_idx]['vmaddr'] + seg_off] = sym
            seg_off += 8
        else:
            raise AssertionError(f'unexpected bind opcode {hex(op)}')

    return {'data': data, 'flags': flags, 'segments': segments, 'rebases': rebases, 'binds': binds}


def is_zerofill(sec):
    return sec['type'] in (S_ZEROFILL, S_GB_ZEROFILL, S_THREAD_LOCAL_ZEROFILL)


def verify_macho_case(path, case_name):
    img = parse_macho(path)
    data_seg = next(s for s in img['segments'] if s['name'] == '__DATA')
    sects = data_seg['sections']
    by_type = {s['type']: (idx, s) for idx, s in enumerate(sects)}

    if case_name == 'no_tls':
        assert (img['flags'] & MH_HAS_TLV_DESCRIPTORS) == 0, f'{case_name}: unexpected MH_HAS_TLV_DESCRIPTORS'
        assert S_THREAD_LOCAL_VARIABLES not in by_type
        assert S_THREAD_LOCAL_REGULAR not in by_type
        assert S_THREAD_LOCAL_ZEROFILL not in by_type
        return

    assert (img['flags'] & MH_HAS_TLV_DESCRIPTORS) != 0, f'{case_name}: missing MH_HAS_TLV_DESCRIPTORS'
    assert S_THREAD_LOCAL_VARIABLES in by_type, f'{case_name}: missing __thread_vars'
    tvars_idx, tvars = by_type[S_THREAD_LOCAL_VARIABLES]
    assert tvars['size'] > 0 and tvars['size'] % 24 == 0, tvars

    # Verify non-zerofill sections precede zerofill sections, __thread_data is last
    # non-zerofill, and __thread_bss is first zerofill.
    first_zero = next((i for i, s in enumerate(sects) if is_zerofill(s)), len(sects))
    for i, s in enumerate(sects):
        assert is_zerofill(s) == (i >= first_zero), f'{case_name}: mixed zerofill order {[x["sectname"] for x in sects]}'

    if case_name == 'both':
        assert S_THREAD_LOCAL_REGULAR in by_type and S_THREAD_LOCAL_ZEROFILL in by_type
        tdata_idx, tdata = by_type[S_THREAD_LOCAL_REGULAR]
        tbss_idx, tbss = by_type[S_THREAD_LOCAL_ZEROFILL]
        assert tdata_idx == first_zero - 1, f'{case_name}: __thread_data not last non-zerofill: {[x["sectname"] for x in sects]}'
        assert tbss_idx == first_zero, f'{case_name}: __thread_bss not first zerofill: {[x["sectname"] for x in sects]}'
        assert tbss_idx == tdata_idx + 1, f'{case_name}: __thread_data and __thread_bss not contiguous'
        assert tvars_idx < tdata_idx, f'{case_name}: __thread_vars placed after __thread_data'
        assert tdata['align'] >= tbss['align'], (tdata['align'], tbss['align'])
        assert tbss['addr'] == align_up(tdata['addr'] + tdata['size'], tbss['align']), (hex(tdata['addr']), tdata['size'], tbss['align'], hex(tbss['addr']))
        template_size = (tbss['addr'] + tbss['size']) - tdata['addr']
        # Pointer-in-tdata (tl_tag) must carry a rebase inside __thread_data.
        tdata_rebases = [a for a in img['rebases'] if tdata['addr'] <= a < tdata['addr'] + tdata['size']]
        assert len(tdata_rebases) >= 1, f'{case_name}: expected rebase for slice pointer in __thread_data'
    elif case_name == 'tbss_only':
        assert S_THREAD_LOCAL_REGULAR not in by_type, f'{case_name}: empty __thread_data must be omitted'
        assert S_THREAD_LOCAL_ZEROFILL in by_type
        tbss_idx, tbss = by_type[S_THREAD_LOCAL_ZEROFILL]
        assert tbss_idx == first_zero, f'{case_name}: __thread_bss not first zerofill: {[x["sectname"] for x in sects]}'
        template_size = tbss['size']
    elif case_name == 'tdata_only':
        assert S_THREAD_LOCAL_REGULAR in by_type
        assert S_THREAD_LOCAL_ZEROFILL not in by_type, f'{case_name}: empty __thread_bss must be omitted'
        tdata_idx, tdata = by_type[S_THREAD_LOCAL_REGULAR]
        assert tdata_idx == first_zero - 1, f'{case_name}: __thread_data not last non-zerofill: {[x["sectname"] for x in sects]}'
        template_size = tdata['size']
    else:
        raise AssertionError(case_name)

    # Every TLV descriptor must bind __tlv_bootstrap at +0, have no rebases inside
    # __thread_vars, and hold a distinct valid template-relative offset at +16.
    for addr in img['rebases']:
        assert not (tvars['addr'] <= addr < tvars['addr'] + tvars['size']), f'{case_name}: unexpected rebase in __thread_vars at {hex(addr)}'
    n_desc = tvars['size'] // 24
    offsets = []
    for i in range(n_desc):
        desc_addr = tvars['addr'] + i * 24
        assert img['binds'].get(desc_addr) == '__tlv_bootstrap', (case_name, i, hex(desc_addr), img['binds'].get(desc_addr))
        off_val = struct.unpack_from('<Q', img['data'], tvars['offset'] + i * 24 + 16)[0]
        assert off_val < template_size, (case_name, i, off_val, template_size)
        offsets.append(off_val)
    assert len(offsets) >= 3, (case_name, offsets)
    assert len(set(offsets)) == len(offsets), (case_name, offsets)
    assert 0 in offsets and any(o > 0 for o in offsets), (case_name, offsets)


with tempfile.TemporaryDirectory(prefix='dyn-macho-tlv-') as tmp:
    work = Path(tmp)
    # 1. Cross-compiled Mach-O object (.o) and built-in linked binary verification (runs on all hosts).
    for target in ('aarch64-macos', 'x86_64-macos'):
        for mode in ('--debug', '--release'):
            for name, src in (
                ('both', CASE_BOTH),
                ('tbss_only', CASE_TBSS_ONLY),
                ('tdata_only', CASE_TDATA_ONLY),
                ('no_tls', CASE_NO_TLS),
            ):
                proj = work / 'cross' / target / mode.lstrip('-') / name
                proj.mkdir(parents=True)
                (proj / 'main.dyn').write_text(src)
                obj = proj / 'mod.o'
                subprocess.run(
                    [DYN, 'build', str(proj), '--target', target, mode, '--emit-object', '--no-link', '--no-cache', '--quiet', '--output', str(obj)],
                    check=True,
                    timeout=180,
                )
                verify_macho_object(obj, name)
                out = proj / 'bin'
                subprocess.run(
                    [DYN, 'build', str(proj), '--target', target, mode, '--no-cache', '--quiet', '--output', str(out)],
                    check=True,
                    timeout=180,
                )
                verify_macho_case(out, name)

    # 2. Live host execution (including macOS ARM64 CI and Linux CI).
    if platform.system() in ('Darwin', 'Linux'):
        for name, src in (('tbss_only', RUNTIME_TBSS_ONLY), ('full', RUNTIME_FULL)):
            proj = work / 'native' / name
            proj.mkdir(parents=True)
            (proj / 'main.dyn').write_text(src)
            for mode in ('--debug', '--release'):
                out = proj / f'bin-{mode.lstrip("-")}'
                subprocess.run(
                    [DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                    check=True,
                    timeout=180,
                )
                if platform.system() == 'Darwin' and name == 'tbss_only':
                    verify_macho_case(out, 'tbss_only')
                res = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
                assert res.returncode == 0, f'{name} {mode} failed (rc={res.returncode}):\n{res.stdout}\n{res.stderr}'

    # 3. External Apple cc / ld-prime linking on macOS CI.
    if platform.system() == 'Darwin':
        ld_dir = work / 'apple-ld'
        ld_dir.mkdir()
        (ld_dir / 'harness.c').write_text(APPLE_LD_HARNESS)
        for mode in ('--debug', '--release'):
            objs = []
            for label, src in (('both', APPLE_LD_BOTH), ('tbss', APPLE_LD_TBSS)):
                p = ld_dir / f'{label}-{mode.lstrip("-")}'
                p.mkdir()
                (p / 'lib.dyn').write_text(src)
                obj = p / f'{label}.o'
                subprocess.run(
                    [DYN, 'build', str(p), mode, '--shared', '--emit-object', '--no-link', '--no-cache', '--quiet', '--output', str(obj)],
                    check=True,
                    timeout=180,
                )
                verify_macho_object(obj, 'both' if label == 'both' else 'tbss_only')
                objs.append(str(obj))
            exe = ld_dir / f'apple-ld-{mode.lstrip("-")}'
            subprocess.run(['cc', str(ld_dir / 'harness.c'), *objs, '-pthread', '-o', str(exe)], check=True, timeout=60)
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            assert res.returncode == 0, f'Apple ld-prime {mode} failed (rc={res.returncode}):\n{res.stdout}\n{res.stderr}'

print('PASS Mach-O TLV objects ($tlv$init), built-in linker layout, live thread_local runtime, and Apple ld-prime')
