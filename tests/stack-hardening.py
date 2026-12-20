#!/usr/bin/env python3
"""Unix stack-clash probing and stack canaries across x86_64, aarch64, riscv64
Linux and macOS targets:
1. Stack-clash probing:
   - Disassembly checks for 8 KiB (unrolled) and 64 KiB (loop) stack frames on
     x86_64-linux, aarch64-linux, riscv64-linux, x86_64-macos, aarch64-macos,
     plus zero negative %rsp (red-zone) accesses on x86_64.
   - Live runtime guard-page test on x86_64 Linux: runs a 64 KiB-frame Dyn
     function on an mmap'd stack with PROT_NONE guard pages and proves every
     intervening 4 KiB page is probed sequentially (never jumping past a guard
     page into adjacent writable memory).
2. Stack canaries (-fstack-protector-strong style):
   - Pure scalar functions emit NO canary (0% overhead).
   - Functions with fixed-size arrays, structs containing arrays, or
     address-taken locals emit [FP - 8] canary setup, epilogue verification,
     and cold __stack_chk_fail stubs across all Unix 64-bit targets (both SSA
     and tree emitter, ELF and Mach-O).
   - Live runtime tests (x86_64 freestanding static PIE, x86_64 #link("c")
     dynamic PIE, multi-threaded std/thread, plus aarch64-linux and
     riscv64-linux under QEMU): normal execution passes cleanly; deliberate
     stack buffer overwrite up to [FP - 8] aborts via __stack_chk_fail instead
     of returning."""
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
CC = shlex.split(os.environ.get('CC', 'cc'))

DISASM_SRC = '''
struct Wrapper {
  tag: u32,
  data: [16]u8,
}

pub fn pure_add(a: i64, b: i64) i64 {
  return a + b
}

pub fn touch_ptr(p: *i64) i64 {
  p.* += 1
  return p.*
}

sink_fn: fn(*i64) i64 = touch_ptr

pub fn addr_taken(x: i64) i64 {
  local := x
  return sink_fn(&local)
}

pub fn struct_arr(i: usize, v: u8) u8 {
  w := Wrapper{ tag: 1 }
  w.data[i] = v
  return w.data[0]
}

pub fn small_buf(i: usize, v: u8) u8 {
  buf: [64]u8
  buf[i] = v
  return buf[0]
}

pub fn probe_8k(i: usize, v: u8) u8 {
  buf: [8192]u8
  buf[i] = v
  return buf[0]
}

pub fn probe_64k(i: usize, v: u8) u8 {
  buf: [65536]u8
  buf[i] = v
  return buf[0]
}

fn main() {
  _ = pure_add(1, 2)
  _ = addr_taken(3)
  _ = struct_arr(0, 4)
  _ = small_buf(0, 5)
  _ = probe_8k(0, 6)
  _ = probe_64k(0, 7)
}
'''

PROBE_DYN_SRC = '''
pub fn big_frame(seed: i64) i64 {
  buf: [65536]u8
  buf[0] = #cast(u8, seed & 0xff)
  buf[65535] = #cast(u8, (seed >> 8) & 0xff)
  return #cast(i64, buf[0]) + (#cast(i64, buf[65535]) << 8)
}
'''

PROBE_HARNESS_C = r'''
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern int64_t big_frame(int64_t seed);
void dyn_check_failed(void) { _exit(99); }

/* Switch RSP to `stack_top`, call big_frame(seed), restore RSP, return result. */
static int64_t call_on_stack(void *stack_top, int64_t seed) {
  int64_t result;
  __asm__ volatile(
    "movq %%rsp, %%r12\n\t"
    "movq %[top], %%rsp\n\t"
    "movq %[arg], %%rdi\n\t"
    "call big_frame\n\t"
    "movq %%r12, %%rsp\n\t"
    : "=a"(result)
    : [top] "r"(stack_top), [arg] "r"(seed)
    : "rdi", "rsi", "rdx", "rcx", "r8", "r9", "r10", "r11", "r12", "memory", "cc"
  );
  return result;
}

static unsigned char *mapping;
static volatile uint32_t touched_mask;
static volatile int fault_order[32];
static volatile int fault_count;
static volatile int hard_guard_page = -1;
static unsigned char alt_stack[65536];

static void segv_handler(int sig, siginfo_t *info, void *uctx) {
  (void)sig; (void)uctx;
  uintptr_t addr = (uintptr_t)info->si_addr;
  uintptr_t base = (uintptr_t)mapping;
  if (addr < base || addr >= base + 20 * 4096) _exit(2);
  int page = (int)((addr - base) / 4096);
  if (page == hard_guard_page) {
    /* Guard page hit deterministically instead of jumping over it! */
    _exit(77);
  }
  if (fault_count < 32) fault_order[fault_count++] = page;
  touched_mask |= (1u << page);
  if (mprotect(mapping + (size_t)page * 4096, 4096, PROT_READ | PROT_WRITE)) _exit(3);
}

int main(int argc, char **argv) {
  assert(sysconf(_SC_PAGESIZE) == 4096);
  stack_t ss = { .ss_sp = alt_stack, .ss_size = sizeof(alt_stack) };
  assert(!sigaltstack(&ss, NULL));
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  assert(!sigaction(SIGSEGV, &sa, NULL));

  /* 20 pages: page 19 is initial stack; pages 3..18 are 16 PROT_NONE pages
     covered by a 64 KiB frame; pages 0..2 are adjacent writable memory below. */
  mapping = mmap(NULL, 20 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mapping != MAP_FAILED);
  assert(!mprotect(mapping + 19 * 4096, 4096, PROT_READ | PROT_WRITE));
  void *stack_top = mapping + 20 * 4096 - 128; /* 16-byte aligned */

  if (argc > 1 && strcmp(argv[1], "guard") == 0) {
    /* Make page 0..10 writable and leave page 14 as an impassable guard page.
       Without probing, big_frame would jump straight over page 14 into the
       writable pages below; with probing it MUST fault on page 14 (exit 77). */
    assert(!mprotect(mapping, 14 * 4096, PROT_READ | PROT_WRITE));
    assert(!mprotect(mapping + 15 * 4096, 4 * 4096, PROT_READ | PROT_WRITE));
    hard_guard_page = 14;
    (void)call_on_stack(stack_top, 0x1234);
    fprintf(stderr, "ERROR: jumped past guard page!\n");
    return 1;
  }

  /* Mode 1: every page 3..18 must be faulted in strictly descending order! */
  int64_t r = call_on_stack(stack_top, 0x5a3c);
  assert(r == 0x5a3c);
  assert(fault_count >= 16);
  for (int i = 0; i < 16; ++i) {
    int expected_page = 18 - i;
    if (fault_order[i] != expected_page) {
      fprintf(stderr, "ERROR: fault %d hit page %d, expected %d\n", i, fault_order[i], expected_page);
      return 4;
    }
  }
  assert(!munmap(mapping, 20 * 4096));
  return 0;
}
'''

CANARY_RUNTIME_SRC_TEMPLATE = '''{link_line}
use "core/panic"
use "std/console"
use "std/thread"

fn worker_ok(out: *i64) {{
  buf: [32]u8
  for i in 0..32 {{
    buf[i] = #cast(u8, i + 1)
  }}
  sum: i64 = 0
  for i in 0..32 {{
    sum += #cast(i64, buf[i])
  }}
  out.* = sum
}}

enum ThreeErr {{ Fail }}

fn three_reg_return(flag: bool) []u8!ThreeErr in region {{
  buf: [16]u8
  buf[0] = 7
  if flag {{ fail ThreeErr.Fail }}
  data := #alloc([]u8, 5)
  for i in 0..5 {{ data[i] = #cast(u8, 65 + i) }}
  return data
}}

fn smash_stack_ok() i64 {{
  buf: [16]u8
  for i in 0..16 {{
    buf[i] = #cast(u8, i)
  }}
  return #cast(i64, buf[0] + buf[15])
}}

recurse_guard: i64 = 1

fn smash_stack_corrupt() i64 {{
  buf: [16]u8
  if recurse_guard > 0 {{
    recurse_guard -= 1
    return smash_stack_corrupt() + 1
  }}
  for i in 0..16 {{
    buf[i] = #cast(u8, i)
  }}
  // Overwrite past end of local 0 buf[16] ([FP - 24 .. FP - 8)) into [FP - 8] (canary slot).
  p := #cast(usize, &buf[0])
  for off in 16..24 {{
    #cast(*u8, p + off).* = 0x41
  }}
  return #cast(i64, buf[0] + buf[15])
}}

fn main() {{
  region {{
    // 1. Normal execution in main and spawned threads must succeed cleanly.
    r0: i64 = 0
    r1: i64 = 0
    t0 := thread.spawn(worker_ok, &r0, thread.SpawnOptions{{ stack_size: 65536 }}) catch {{ #panic("spawn0") }}
    t1 := thread.spawn(worker_ok, &r1, thread.SpawnOptions{{ stack_size: 65536 }}) catch {{ #panic("spawn1") }}
    thread.join(t0) catch {{ #panic("join0") }}
    thread.join(t1) catch {{ #panic("join1") }}
    panic.assert(r0 == 528 && r1 == 528, "thread canary worker sum")
    ok := smash_stack_ok()
    panic.assert(ok == 15, "normal canary function")
    slice := three_reg_return(false) catch {{ #panic("three_reg_return") }}
    panic.assert(slice.len == 5 && slice[0] == 65 && slice[4] == 69, "3-reg return preserved across canary epilogue")
    {smash_block}
  }}
}}
'''


def split_functions(disasm):
    funcs = {}
    cur = None
    for line in disasm.splitlines():
        m = re.match(r'^[0-9a-f]+\s+<_?([^>]+)>:', line)
        if m:
            cur = m.group(1)
            funcs[cur] = []
        elif cur is not None:
            funcs[cur].append(line)
    return {k: '\n'.join(v) for k, v in funcs.items()}


def check_disassembly(work):
    src_dir = work / 'disasm'
    src_dir.mkdir()
    (src_dir / 'main.dyn').write_text(DISASM_SRC)

    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'x86_64-macos', 'aarch64-macos'):
        for mode_name, extra_flags, extra_env in (
            ('ssa-release', ['--release'], {}),
            ('tree', [], {'DYN_NO_SSA': '1'}),
        ):
            out = work / f'obj_{target}_{mode_name}'
            env = {**ENV, **extra_env}
            subprocess.run(
                [DYN, 'build', str(src_dir), '--target', target, '--no-cache',
                 '--emit-object', '--no-link', '--quiet', '--output', str(out), *extra_flags],
                env=env, check=True, timeout=120,
            )
            dis = subprocess.run(
                ['llvm-objdump', '-d', '-r', str(out) + '.o'],
                capture_output=True, text=True, check=True,
            ).stdout
            funcs = split_functions(dis)
            for fn in ('pure_add', 'addr_taken', 'struct_arr', 'small_buf', 'probe_8k', 'probe_64k'):
                assert fn in funcs, (target, mode_name, fn, list(funcs.keys()))

            # Zero red-zone invariant on x86_64
            if target.startswith('x86_64'):
                below = [ln for ln in dis.splitlines() if re.search(r'-0x[0-9a-f]+\(%rsp\)', ln)]
                assert not below, (target, mode_name, 'negative %rsp access:', below[:5])

            # Pure scalar function: NO canary, NO probing
            pure = funcs['pure_add']
            assert '__stack_chk_fail' not in pure, (target, mode_name, 'canary in pure_add:', pure)
            assert '__stack_chk_guard' not in pure, (target, mode_name, 'guard in pure_add:', pure)
            assert '%fs:0x28' not in pure, (target, mode_name, 'fs:0x28 in pure_add:', pure)

            # Protected functions: MUST have canary prologue, epilogue, cold __stack_chk_fail
            for fn in ('addr_taken', 'struct_arr', 'small_buf', 'probe_8k', 'probe_64k'):
                body = funcs[fn]
                assert '__stack_chk_fail' in body, (target, mode_name, fn, 'missing __stack_chk_fail')
                if target == 'x86_64-linux':
                    assert '%fs:0x28' in body, (target, mode_name, fn, 'missing %fs:0x28')
                    assert '-0x8(%rbp)' in body, (target, mode_name, fn, 'missing -0x8(%rbp)')
                elif target == 'x86_64-macos':
                    assert '___stack_chk_guard' in body, (target, mode_name, fn, 'missing ___stack_chk_guard')
                    assert '-0x8(%rbp)' in body, (target, mode_name, fn, 'missing -0x8(%rbp)')
                elif target.startswith('aarch64'):
                    assert '__stack_chk_guard' in body, (target, mode_name, fn, 'missing __stack_chk_guard')
                    assert '[x29, #-0x8]' in body, (target, mode_name, fn, 'missing [x29, #-0x8]')
                elif target == 'riscv64-linux':
                    assert '__stack_chk_guard' in body, (target, mode_name, fn, 'missing __stack_chk_guard')
                    assert '-0x8(s0)' in body, (target, mode_name, fn, 'missing -0x8(s0)')

            # Stack-clash probing checks
            p8 = funcs['probe_8k']
            p64 = funcs['probe_64k']
            if target.startswith('x86_64'):
                assert p8.count('orq\t$0x0, (%rsp)') >= 2, (target, mode_name, 'probe_8k missing unrolled probes', p8)
                assert 'subq\t$0x1000, %rsp' in p64 and 'cmpq\t%r11, %rsp' in p64 and 'orq\t$0x0, (%rsp)' in p64, (
                    target, mode_name, 'probe_64k missing loop probe', p64)
            elif target.startswith('aarch64'):
                assert p8.count('str\txzr, [sp]') >= 2, (target, mode_name, 'probe_8k missing unrolled probes', p8)
                assert 'cmp\tsp, x17' in p64 and 'str\txzr, [sp]' in p64, (
                    target, mode_name, 'probe_64k missing loop probe', p64)
            elif target == 'riscv64-linux':
                assert 'lui\tt0, 0x1' in p8 and 'sd\tzero, 0x0(sp)' in p8 and 'bne\tsp, t1' in p8, (
                    target, mode_name, 'probe_8k missing probe', p8)
                assert 'lui\tt0, 0x1' in p64 and 'sd\tzero, 0x0(sp)' in p64 and 'bne\tsp, t1' in p64, (
                    target, mode_name, 'probe_64k missing probe', p64)

    # Verify macOS Mach-O binaries link cleanly with libSystem.tbd
    for mac_target in ('aarch64-macos', 'x86_64-macos'):
        mac_bin = work / f'bin_{mac_target}'
        subprocess.run(
            [DYN, 'build', str(src_dir), '--target', mac_target, '--release', '--no-cache',
             '--quiet', '--output', str(mac_bin)],
            env=ENV, check=True, timeout=120,
        )
        assert mac_bin.exists() and mac_bin.stat().st_size > 0
    print('PASS disassembly & linking checks across x86_64/aarch64/riscv64 Linux and x86_64/aarch64 macOS')


def check_live_probe(work):
    if platform.machine() != 'x86_64' or sys.platform != 'linux':
        print('SKIP live x86_64 guard-page probe test (host is not x86_64 Linux)')
        return
    probe_dir = work / 'probe_mod'
    probe_dir.mkdir()
    (probe_dir / 'main.dyn').write_text(PROBE_DYN_SRC)
    harness_c = work / 'probe_harness.c'
    harness_c.write_text(PROBE_HARNESS_C)

    for mode_name, extra_flags, extra_env in (
        ('ssa-release', ['--release'], {}),
        ('ssa-debug', [], {}),
        ('tree', [], {'DYN_NO_SSA': '1'}),
    ):
        obj = work / f'probe_{mode_name}'
        subprocess.run(
            [DYN, 'build', str(probe_dir), '--shared', '--emit-object', '--no-link',
             '--no-cache', '--quiet', '--output', str(obj), *extra_flags],
            env={**ENV, **extra_env}, check=True, timeout=120,
        )
        exe = work / f'probe_exe_{mode_name}'
        subprocess.run(
            [*CC, '-O2', str(harness_c), str(obj) + '.o', '-o', str(exe)],
            check=True, timeout=60,
        )
        # Mode 1: verify all 16 intervening pages are faulted in descending order
        r1 = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        assert r1.returncode == 0, (mode_name, 'sequential probe', r1.returncode, r1.stdout, r1.stderr)
        # Mode 2: verify impassable guard page is hit (exit 77) instead of skipped
        r2 = subprocess.run([str(exe), 'guard'], capture_output=True, text=True, timeout=30)
        assert r2.returncode == 77, (mode_name, 'guard page hit', r2.returncode, r2.stdout, r2.stderr)
    print('PASS live x86_64 stack-clash guard-page probe test (SSA debug/release + tree)')


def run_canary_case(work, name, target, link_c, release, tree=False, runner=None):
    for smash in (False, True):
        case_dir = work / f'{name}_{"smash" if smash else "ok"}'
        case_dir.mkdir()
        link_line = '#link("c")' if link_c else ''
        smash_block = (
            '_ = smash_stack_corrupt()\n    console.println("ESCAPED")'
            if smash else
            'console.println("CANARY_OK")'
        )
        (case_dir / 'main.dyn').write_text(
            CANARY_RUNTIME_SRC_TEMPLATE.format(link_line=link_line, smash_block=smash_block)
        )
        exe = work / f'exe_{name}_{"smash" if smash else "ok"}'
        cmd = [DYN, 'build', str(case_dir), '--target', target, '--no-cache', '--quiet', '--output', str(exe)]
        if release:
            cmd.append('--release')
        env = {**ENV, **({'DYN_NO_SSA': '1'} if tree else {})}
        subprocess.run(cmd, env=env, check=True, timeout=120)
        run_cmd = [*runner, str(exe)] if runner else [str(exe)]
        res = subprocess.run(run_cmd, capture_output=True, text=True, timeout=30)
        if not smash:
            assert res.returncode == 0 and 'CANARY_OK' in res.stdout, (
                name, 'normal run failed:', res.returncode, res.stdout, res.stderr)
        else:
            assert 'ESCAPED' not in res.stdout, (name, 'canary failed to catch overflow!', res.stdout, res.stderr)
            assert res.returncode != 0, (name, 'expected non-zero exit on stack smash', res.returncode, res.stderr)
            combined = (res.stdout + res.stderr).lower()
            assert 'stack smashing detected' in combined or res.returncode < 0 or res.returncode == 134, (
                name, 'unexpected smash output:', res.returncode, res.stdout, res.stderr)


def check_live_canaries(work):
    if platform.machine() == 'x86_64' and sys.platform == 'linux':
        # Freestanding static PIE (debug, release, tree)
        run_canary_case(work, 'x64_static_debug', 'x86_64-linux', link_c=False, release=False)
        run_canary_case(work, 'x64_static_release', 'x86_64-linux', link_c=False, release=True)
        run_canary_case(work, 'x64_static_tree', 'x86_64-linux', link_c=False, release=False, tree=True)
        # Dynamic PIE with glibc (#link("c"))
        run_canary_case(work, 'x64_libc_debug', 'x86_64-linux', link_c=True, release=False)
        run_canary_case(work, 'x64_libc_release', 'x86_64-linux', link_c=True, release=True)
        print('PASS live x86_64 stack canaries (static PIE, dynamic PIE/glibc, threads, SSA + tree)')

    if shutil.which('qemu-aarch64'):
        run_canary_case(work, 'a64_static_debug', 'aarch64-linux', link_c=False, release=False, runner=['qemu-aarch64'])
        run_canary_case(work, 'a64_static_release', 'aarch64-linux', link_c=False, release=True, runner=['qemu-aarch64'])
        print('PASS live aarch64-linux stack canaries under qemu-aarch64 (debug + release + threads)')
    else:
        print('SKIP qemu-aarch64 live canary run (qemu-aarch64 not installed)')

    if shutil.which('qemu-riscv64'):
        run_canary_case(work, 'rv64_static_debug', 'riscv64-linux', link_c=False, release=False, runner=['qemu-riscv64'])
        run_canary_case(work, 'rv64_static_release', 'riscv64-linux', link_c=False, release=True, runner=['qemu-riscv64'])
        print('PASS live riscv64-linux stack canaries under qemu-riscv64 (debug + release + threads)')
    else:
        print('SKIP qemu-riscv64 live canary run (qemu-riscv64 not installed)')


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-stack-hardening-') as d:
        work = Path(d)
        check_disassembly(work)
        check_live_probe(work)
        check_live_canaries(work)
    print('PASS stack-hardening: Unix stack-clash probing & stack canaries verified')


if __name__ == '__main__':
    main()
