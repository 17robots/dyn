#!/usr/bin/env python3
"""ELF ET_DYN / PIE executables (static PIE and dynamic PIE) across x86_64,
aarch64 and riscv64 Linux targets:
1. Default static executables are static PIE (ET_DYN, DF_1_PIE, PT_PHDR,
   PT_GNU_RELRO, no PT_INTERP, R_*_RELATIVE relocations only, no GLOB_DAT).
   At runtime, _start self-relocates .data/.data.rel.ro/.got and marks
   PT_GNU_RELRO read-only (verified via /proc/self/maps), and ASLR randomizes
   code/data addresses across runs when enabled by the kernel.
2. Dynamic executables (#file(link("c"))) are dynamic PIE (ET_DYN, DF_1_PIE, PT_PHDR,
   PT_INTERP, PT_GNU_RELRO, DT_DEBUG) and run cleanly.
3. --no-pie emits fixed-base ET_EXEC (both static and dynamic), runs cleanly,
   and keys the build cache separately from --pie.
4. Cross-target aarch64-linux and riscv64-linux PIE and --no-pie binaries carry
   valid headers/relocations and execute under qemu-aarch64 / qemu-riscv64.
5. Absolute relocations and textrels in read-only sections are rejected in PIE
   mode with a clear diagnostic and accepted under --no-pie."""
import os
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

PT_LOAD = 1
PT_DYNAMIC = 2
PT_INTERP = 3
PT_PHDR = 6
PT_GNU_STACK = 0x6474e551
PT_GNU_RELRO = 0x6474e552

DT_NEEDED = 1
DT_RELA = 7
DT_RELASZ = 8
DT_DEBUG = 21
DT_FLAGS = 30
DT_RELACOUNT = 0x6ffffff9
DT_FLAGS_1 = 0x6ffffffb

DF_BIND_NOW = 0x8
DF_1_NOW = 0x1
DF_1_PIE = 0x08000000

STATIC_SRC = '''use "std/console"
use "std/fs"

fn add_ten(x: i64) i64 { return x + 10 }
fn add_twenty(x: i64) i64 { return x + 20 }

// Lives in .data.rel.ro: requires R_*_RELATIVE and becomes read-only via PT_GNU_RELRO.
const Table: [2]fn(i64) i64 = [add_ten, add_twenty]

// Lives in .data: mutable pointer requiring R_*_RELATIVE.
active_fn: fn(i64) i64 = add_ten
greeting: str = "pie-ok"

// Exercises Local-Exec TLS in static PIE.
thread_local tls_val: i64 = 12

fn find_map(maps: str, addr: usize) str {
  at: usize = 0
  for at < maps.len {
    end := at
    for end < maps.len && maps[end] != 10 { end += 1 }
    line := maps[at..end]
    dash: usize = 0
    for dash < line.len && line[dash] != 45 { dash += 1 }
    space := dash + 1
    for space < line.len && line[space] != 32 { space += 1 }
    if dash < line.len && space + 5 <= line.len {
      lo := parse_hex(line[0..dash])
      hi := parse_hex(line[dash + 1..space])
      if addr >= lo && addr < hi {
        return line[0..space + 5]
      }
    }
    at = end + 1
  }
  return "0-0 none"
}

fn parse_hex(s: str) usize {
  val: usize = 0
  for c in s {
    d: usize = 0
    if c >= 48 && c <= 57 { d = #cast(usize, c - 48) }
    else if c >= 97 && c <= 102 { d = #cast(usize, c - 87) }
    else if c >= 65 && c <= 70 { d = #cast(usize, c - 55) }
    val = (val << 4) | d
  }
  return val
}

fn main() {
  a := Table[0](5)
  b := Table[1](7)
  c := active_fn(3)
  tls_val += 5
  code_addr := #cast(usize, #cast(rawptr, add_ten))
  data_addr := #cast(usize, &active_fn)
  relro_addr := #cast(usize, &Table[0])
  region {
    maps := fs.read_text("/proc/self/maps") catch ""
    mapping := find_map(maps, relro_addr)
    console.println("sum={} tls={} msg={} code={x} data={x} relro={x} map={}",
                    a + b + c, tls_val, greeting, code_addr, data_addr, relro_addr, mapping)
  }
}
'''

DYNAMIC_SRC = '''#file(raw)
#file(link("c"))
use "std/console"
use "std/fs"

extern fn c_getpid "getpid"() i32

fn bump(x: i64) i64 { return x + 40 }
const Table: [1]fn(i64) i64 = [bump]
mut_fn: fn(i64) i64 = bump

fn parse_hex(s: str) usize {
  val: usize = 0
  for c in s {
    d: usize = 0
    if c >= 48 && c <= 57 { d = #cast(usize, c - 48) }
    else if c >= 97 && c <= 102 { d = #cast(usize, c - 87) }
    else if c >= 65 && c <= 70 { d = #cast(usize, c - 55) }
    val = (val << 4) | d
  }
  return val
}

fn find_map(maps: str, addr: usize) str {
  at: usize = 0
  for at < maps.len {
    end := at
    for end < maps.len && maps[end] != 10 { end += 1 }
    line := maps[at..end]
    dash: usize = 0
    for dash < line.len && line[dash] != 45 { dash += 1 }
    space := dash + 1
    for space < line.len && line[space] != 32 { space += 1 }
    if dash < line.len && space + 5 <= line.len {
      lo := parse_hex(line[0..dash])
      hi := parse_hex(line[dash + 1..space])
      if addr >= lo && addr < hi {
        return line[0..space + 5]
      }
    }
    at = end + 1
  }
  return "0-0 none"
}

fn main() {
  pid := c_getpid()
  val := Table[0](2) + mut_fn(0)
  relro_addr := #cast(usize, &Table[0])
  region {
    maps := fs.read_text("/proc/self/maps") catch ""
    mapping := find_map(maps, relro_addr)
    console.println("pid={} val={} map={}", pid, val, mapping)
  }
}
'''


def run(*cmd, check=True, env=None):
    result = subprocess.run([str(c) for c in cmd], env=env or ENV,
                            capture_output=True, text=True, timeout=120)
    if check and result.returncode != 0:
        raise AssertionError(f'command failed ({result.returncode}): {cmd}\n{result.stdout}{result.stderr}')
    return result


def parse_elf(path: Path):
    data = path.read_bytes()
    assert data[:4] == b'\x7fELF' and data[4] == 2 and data[5] == 1, f'{path}: not ELF64 LE'
    kind, machine = struct.unpack_from('<HH', data, 16)
    entry, phoff, shoff = struct.unpack_from('<QQQ', data, 24)
    phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from('<HHHHH', data, 54)
    phdrs = []
    for i in range(phnum):
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            '<IIQQQQQQ', data, phoff + i * phentsize)
        phdrs.append(dict(type=p_type, flags=p_flags, offset=p_offset, vaddr=p_vaddr,
                          filesz=p_filesz, memsz=p_memsz, align=p_align))
    sections = {}
    sh_raw = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
    shstr_off = sh_raw[shstrndx][4]
    for s in sh_raw:
        name_off = shstr_off + s[0]
        name = data[name_off:data.index(b'\0', name_off)].decode()
        sections[name] = dict(type=s[1], flags=s[2], addr=s[3], offset=s[4], size=s[5],
                              link=s[6], info=s[7], align=s[8], entsize=s[9])
    dynamic = {}
    for p in phdrs:
        if p['type'] == PT_DYNAMIC:
            at = p['offset']
            while at + 16 <= p['offset'] + p['filesz']:
                tag, val = struct.unpack_from('<qQ', data, at)
                if tag == 0:
                    break
                dynamic.setdefault(tag, []).append(val)
                at += 16
    relocs = []
    if '.rela.dyn' in sections:
        sec = sections['.rela.dyn']
        for k in range(sec['size'] // 24):
            r_offset, r_info, r_addend = struct.unpack_from('<QQq', data, sec['offset'] + k * 24)
            relocs.append((r_offset, r_info & 0xffffffff, r_info >> 32, r_addend))
    return dict(kind=kind, machine=machine, entry=entry, phdrs=phdrs, sections=sections,
                dynamic=dynamic, relocs=relocs)


def assert_relro_covers(info, label):
    relros = [p for p in info['phdrs'] if p['type'] == PT_GNU_RELRO]
    assert len(relros) == 1, f'{label}: missing PT_GNU_RELRO'
    r_lo = relros[0]['vaddr']
    r_hi = r_lo + relros[0]['memsz']
    for name in ('.dynamic', '.data.rel.ro', '.got'):
        if name in info['sections'] and info['sections'][name]['size'] > 0:
            s = info['sections'][name]
            assert r_lo <= s['addr'] and s['addr'] + s['size'] <= r_hi, \
                f'{label}: {name} [{hex(s["addr"])}, {hex(s["addr"]+s["size"])}) outside RELRO [{hex(r_lo)}, {hex(r_hi)})'


def assert_static_pie(info, machine, rel_type, label):
    assert info['kind'] == 3 and info['machine'] == machine, f'{label}: expected ET_DYN/{machine}, got {info["kind"]}/{info["machine"]}'
    types = [p['type'] for p in info['phdrs']]
    assert PT_PHDR in types, f'{label}: missing PT_PHDR'
    assert PT_DYNAMIC in types, f'{label}: missing PT_DYNAMIC'
    assert PT_GNU_RELRO in types, f'{label}: missing PT_GNU_RELRO'
    assert PT_INTERP not in types, f'{label}: unexpected PT_INTERP in static PIE'
    stack = [p for p in info['phdrs'] if p['type'] == PT_GNU_STACK]
    assert stack and not (stack[0]['flags'] & 1), f'{label}: executable stack'
    dyn = info['dynamic']
    assert DT_NEEDED not in dyn, f'{label}: unexpected DT_NEEDED'
    assert DT_DEBUG not in dyn, f'{label}: unexpected DT_DEBUG in static PIE'
    assert (dyn.get(DT_FLAGS, [0])[0] & DF_BIND_NOW) == DF_BIND_NOW, f'{label}: missing DF_BIND_NOW'
    flags1 = dyn.get(DT_FLAGS_1, [0])[0]
    assert (flags1 & DF_1_NOW) and (flags1 & DF_1_PIE), f'{label}: missing DF_1_NOW|DF_1_PIE ({hex(flags1)})'
    assert info['relocs'], f'{label}: expected RELATIVE relocations'
    assert all(rtype == rel_type and sym == 0 for _, rtype, sym, _ in info['relocs']), \
        f'{label}: non-RELATIVE relocs in static PIE: {[(r, s) for _, r, s, _ in info["relocs"] if r != rel_type or s != 0]}'
    assert dyn.get(DT_RELACOUNT, [0])[0] == len(info['relocs']), f'{label}: DT_RELACOUNT mismatch'
    # Verify relocations hit .data.rel.ro, .data, and .got.
    for sec_name in ('.data.rel.ro', '.data'):
        s = info['sections'].get(sec_name)
        assert s and s['size'] > 0, f'{label}: expected non-empty {sec_name}'
        assert any(s['addr'] <= off < s['addr'] + s['size'] for off, _, _, _ in info['relocs']), \
            f'{label}: no RELATIVE relocation targeting {sec_name}'
    assert_relro_covers(info, label)


def parse_kv(line):
    result = {}
    parts = line.strip().split()
    i = 0
    while i < len(parts):
        k, v = parts[i].split('=', 1)
        if k == 'map' and i + 1 < len(parts) and '=' not in parts[i + 1]:
            result['map_range'] = v
            result['perms'] = parts[i + 1]
            i += 2
        else:
            result[k] = v
            i += 1
    return result


with tempfile.TemporaryDirectory(prefix='dyn-elf-pie-') as directory:
    work = Path(directory)
    static_dir = work / 'static_app'
    static_dir.mkdir()
    (static_dir / 'main.dyn').write_text(STATIC_SRC)

    dynamic_dir = work / 'dynamic_app'
    dynamic_dir.mkdir()
    (dynamic_dir / 'main.dyn').write_text(DYNAMIC_SRC)

    on_x64_linux = sys.platform.startswith('linux') and platform.machine() == 'x86_64'
    aslr_active = False
    if on_x64_linux:
        try:
            aslr_active = int(Path('/proc/sys/kernel/randomize_va_space').read_text().strip()) > 0
        except OSError:
            pass

    # 1. Default x86_64-linux static PIE (debug, release, and explicit --pie).
    for label, extra in (('x86_64 debug', []), ('x86_64 release', ['--release']), ('x86_64 explicit --pie', ['--pie'])):
        exe = work / label.replace(' ', '_')
        run(DYN, 'build', static_dir, '--target', 'x86_64-linux', '--no-cache', '--output', exe, *extra)
        info = parse_elf(exe)
        assert_static_pie(info, 62, 8, label)
        if on_x64_linux:
            codes, datas = set(), set()
            runs = 6 if aslr_active and label == 'x86_64 debug' else 1
            for _ in range(runs):
                out = parse_kv(run(exe).stdout)
                assert out['sum'] == '55' and out['tls'] == '17' and out['msg'] == 'pie-ok', (label, out)
                assert out['perms'] == 'r--p', f'{label}: RELRO mapping not read-only: {out}'
                # Verify both .data.rel.ro and .got fall within this exact read-only VMA.
                lo_s, hi_s = out['map_range'].split('-')
                vma_lo, vma_hi = int(lo_s, 16), int(hi_s, 16)
                relro_phdr = next(p for p in info['phdrs'] if p['type'] == PT_GNU_RELRO)
                rt_base = vma_lo - (relro_phdr['vaddr'] & ~0xfff)
                for sec_name in ('.dynamic', '.data.rel.ro', '.got'):
                    sec = info['sections'].get(sec_name)
                    if sec and sec['size'] > 0:
                        sec_rt = rt_base + sec['addr']
                        assert vma_lo <= sec_rt and sec_rt + sec['size'] <= vma_hi, \
                            f'{label}: {sec_name} [{hex(sec_rt)}, {hex(sec_rt + sec["size"])}) outside RO VMA [{hex(vma_lo)}, {hex(vma_hi)})'
                codes.add(out['code'])
                datas.add(out['data'])
            if runs > 1:
                assert len(codes) > 1 and len(datas) > 1, f'{label}: expected ASLR randomization, got {codes} / {datas}'

    # 2. Dynamic PIE (#file(link("c"))) on x86_64-linux.
    if on_x64_linux:
        for label, extra in (('x86_64 dynamic debug', []), ('x86_64 dynamic release', ['--release'])):
            exe = work / label.replace(' ', '_')
            run(DYN, 'build', dynamic_dir, '--target', 'x86_64-linux', '--no-cache', '--output', exe, *extra)
            info = parse_elf(exe)
            assert info['kind'] == 3 and info['machine'] == 62, label
            types = [p['type'] for p in info['phdrs']]
            assert PT_PHDR in types and PT_INTERP in types and PT_DYNAMIC in types and PT_GNU_RELRO in types, (label, types)
            dyn = info['dynamic']
            assert DT_DEBUG in dyn, f'{label}: dynamic PIE missing DT_DEBUG'
            assert (dyn.get(DT_FLAGS_1, [0])[0] & (DF_1_NOW | DF_1_PIE)) == (DF_1_NOW | DF_1_PIE), label
            assert_relro_covers(info, label)
            out = parse_kv(run(exe).stdout)
            assert int(out['pid']) > 0 and out['val'] == '82' and out['perms'] == 'r--p', (label, out)

    # 3. --no-pie emits ET_EXEC (static and dynamic) and keys build cache separately.
    nopie_static = work / 'nopie_static'
    run(DYN, 'build', static_dir, '--target', 'x86_64-linux', '--no-pie', '--no-cache', '--output', nopie_static)
    info = parse_elf(nopie_static)
    assert info['kind'] == 2 and info['machine'] == 62, f'static --no-pie: got {info["kind"]}'
    assert not any(p['type'] in (PT_INTERP, PT_DYNAMIC) for p in info['phdrs'])
    if on_x64_linux:
        r1 = parse_kv(run(nopie_static).stdout)
        r2 = parse_kv(run(nopie_static).stdout)
        assert r1['sum'] == '55' and r1['tls'] == '17' and r1['code'] == r2['code'] and r1['data'] == r2['data'], (r1, r2)

        nopie_dyn = work / 'nopie_dyn'
        run(DYN, 'build', dynamic_dir, '--target', 'x86_64-linux', '--no-pie', '--no-cache', '--output', nopie_dyn)
        dinfo = parse_elf(nopie_dyn)
        assert dinfo['kind'] == 2 and any(p['type'] == PT_INTERP for p in dinfo['phdrs'])
        assert not (dinfo['dynamic'].get(DT_FLAGS_1, [0])[0] & DF_1_PIE), 'dynamic --no-pie must not set DF_1_PIE'
        dout = parse_kv(run(nopie_dyn).stdout)
        assert int(dout['pid']) > 0 and dout['val'] == '82', dout

    # Cache isolation between --pie and --no-pie on the same output path.
    cached_env = dict(ENV, DYN_CACHE_DIR=str(work / 'cache'))
    cached_exe = work / 'cached_exe'
    run(DYN, 'build', static_dir, '--target', 'x86_64-linux', '--output', cached_exe, env=cached_env)
    assert parse_elf(cached_exe)['kind'] == 3
    run(DYN, 'build', static_dir, '--target', 'x86_64-linux', '--no-pie', '--output', cached_exe, env=cached_env)
    assert parse_elf(cached_exe)['kind'] == 2
    run(DYN, 'build', static_dir, '--target', 'x86_64-linux', '--pie', '--output', cached_exe, env=cached_env)
    assert parse_elf(cached_exe)['kind'] == 3

    # 4. Cross-target aarch64-linux and riscv64-linux PIE & --no-pie binaries.
    ran_cross = []
    for target, machine, rel_type, qemu_name in (
        ('aarch64-linux', 183, 1027, 'qemu-aarch64'),
        ('riscv64-linux', 243, 3, 'qemu-riscv64'),
    ):
        qemu = shutil.which(qemu_name)
        for mode in ([], ['--release']):
            label = f'{target}{" release" if mode else ""}'
            exe = work / f'{target}-{len(mode)}'
            run(DYN, 'build', static_dir, '--target', target, '--no-cache', '--output', exe, *mode)
            info = parse_elf(exe)
            assert_static_pie(info, machine, rel_type, label)
            if qemu:
                out = parse_kv(run(qemu, exe).stdout)
                assert out['sum'] == '55' and out['tls'] == '17' and out['msg'] == 'pie-ok', (label, out)
                ran_cross.append(label)
        nopie = work / f'{target}-nopie'
        run(DYN, 'build', static_dir, '--target', target, '--no-pie', '--no-cache', '--output', nopie)
        ninfo = parse_elf(nopie)
        assert ninfo['kind'] == 2 and ninfo['machine'] == machine, f'{target} --no-pie: {ninfo["kind"]}'
        if qemu:
            out = parse_kv(run(qemu, nopie).stdout)
            assert out['sum'] == '55' and out['tls'] == '17' and out['msg'] == 'pie-ok', (target, out)

    # 5. Reject absolute relocations and textrels in PIE, accept with --no-pie.
    cc = shutil.which(os.environ.get('CC', 'cc'))
    if on_x64_linux and cc:
        bad_dir = work / 'bad_pie'
        bad_dir.mkdir()
        (bad_dir / 'main.dyn').write_text('#file(raw)\nextern fn get_val "bad_abs_val"() i64\nfn main() { if get_val() == 0 { #panic("bad") } }\n')
        # Absolute 32-bit relocation (R_X86_64_32) in .text.
        (work / 'abs.S').write_text(
            '.text\n.global bad_abs_val\nbad_abs_val:\n    mov $bad_abs_target, %eax\n    ret\n'
            '.data\nbad_abs_target:\n    .quad 1\n'
        )
        run(cc, '-c', work / 'abs.S', '-o', work / 'abs.o')
        res = run(DYN, 'build', bad_dir, '--link', work / 'abs.o', '--no-cache', '--output', work / 'abs_pie', check=False)
        assert res.returncode != 0 and 'position-independent executable' in res.stderr, res.stderr
        run(DYN, 'build', bad_dir, '--link', work / 'abs.o', '--no-pie', '--no-cache', '--output', work / 'abs_nopie')
        run(work / 'abs_nopie')

        # Textrel: 64-bit pointer relocation in read-only .rodata.
        (work / 'textrel.S').write_text(
            '.text\n.global bad_abs_val\nbad_abs_val:\n    lea bad_ro_ptr(%rip), %rax\n    mov (%rax), %rax\n    ret\n'
            '.section .rodata,"a",@progbits\nbad_ro_ptr:\n    .quad bad_abs_val\n'
        )
        run(cc, '-c', work / 'textrel.S', '-o', work / 'textrel.o')
        res = run(DYN, 'build', bad_dir, '--link', work / 'textrel.o', '--no-cache', '--output', work / 'tr_pie', check=False)
        assert res.returncode != 0 and 'text relocation' in res.stderr, res.stderr
        run(DYN, 'build', bad_dir, '--link', work / 'textrel.o', '--no-pie', '--no-cache', '--output', work / 'tr_nopie')
        run(work / 'tr_nopie')

print('PASS elf-pie: static PIE (ET_DYN, DF_1_PIE, PT_PHDR, PT_GNU_RELRO, R_*_RELATIVE, ASLR, RO /proc/self/maps), '
      'dynamic PIE, --no-pie ET_EXEC, cache key separation, absolute/textrel rejection, '
      f'cross-target aarch64/riscv64 ({", ".join(ran_cross) if ran_cross else "headers only"})')
