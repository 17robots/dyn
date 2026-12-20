#!/usr/bin/env python3
"""Verify Mach-O STABS debug map emission (N_SO/N_OSO/N_BNSYM/N_FUN/N_ENSYM/N_GSYM/N_STSYM)
and end-to-end dsymutil + llvm-dwarfdump resolution without requiring a macOS host."""
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
clang = shutil.which(os.environ.get('CLANG', 'clang'))
if not clang:
    print('SKIP Mach-O STABS debug map: needs Clang')
    raise SystemExit(0)

llvm_ar = shutil.which(os.environ.get('LLVM_AR', 'llvm-ar'))
dsymutil = shutil.which(os.environ.get('DSYMUTIL', 'dsymutil'))
dwarfdump = shutil.which(os.environ.get('LLVM_DWARFDUMP', 'llvm-dwarfdump'))

N_STAB = 0xe0
N_GSYM = 0x20
N_FUN = 0x24
N_STSYM = 0x26
N_BNSYM = 0x2e
N_ENSYM = 0x4e
N_SO = 0x64
N_OSO = 0x66
INDIRECT_SYMBOL_LOCAL = 0x80000000


def parse_macho(path):
    data = path.read_bytes()
    magic, cpu, _, filetype, ncmds = struct.unpack_from('<IIIII', data, 0)
    assert magic == 0xfeedfacf, hex(magic)
    symtab = None
    dysymtab = None
    sections = []
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from('<I', data, at + 64)[0]
            for i in range(nsects):
                sec = at + 72 + i * 80
                sectname = data[sec:sec + 16].split(b'\0', 1)[0].decode()
                segname = data[sec + 16:sec + 32].split(b'\0', 1)[0].decode()
                addr, sec_size = struct.unpack_from('<QQ', data, sec + 32)
                sections.append((segname, sectname, addr, sec_size))
        elif cmd == 0x2:  # LC_SYMTAB
            symtab = struct.unpack_from('<IIII', data, at + 8)
        elif cmd == 0xb:  # LC_DYSYMTAB
            dysymtab = struct.unpack_from('<IIIIIIIIIIIIIIIIII', data, at + 8)
        at += size
    assert symtab is not None and dysymtab is not None
    symoff, nsyms, stroff, strsize = symtab
    ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym, nundefsym = dysymtab[:6]
    indirectsymoff, nindirectsyms = dysymtab[12], dysymtab[13]
    assert ilocalsym == 0
    assert iextdefsym == nlocalsym
    assert iundefsym == iextdefsym + nextdefsym
    assert nsyms == iundefsym + nundefsym

    entries = []
    for i in range(nsyms):
        strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
        assert strx < strsize, (i, strx, strsize)
        end = data.index(b'\0', stroff + strx)
        name = data[stroff + strx:end].decode()
        entries.append((strx, n_type, n_sect, n_desc, n_value, name))

    indirect = list(struct.unpack_from(f'<{nindirectsyms}I', data, indirectsymoff)) if nindirectsyms else []

    # Verify LC_DYSYMTAB invariants: STABS strictly inside 0..nlocalsym;
    # exports and imports are non-STABS and sorted by name.
    exports = entries[iextdefsym:iextdefsym + nextdefsym]
    imports = entries[iundefsym:iundefsym + nundefsym]
    for e in exports + imports:
        assert (e[1] & N_STAB) == 0, f'STABS leaked outside local range: {e}'
    export_names = [e[5] for e in exports]
    import_names = [e[5] for e in imports]
    assert export_names == sorted(export_names), export_names
    assert import_names == sorted(import_names), import_names
    for idx in indirect:
        if idx != INDIRECT_SYMBOL_LOCAL:
            assert iundefsym <= idx < nsyms, (idx, iundefsym, nsyms)

    return {
        'cpu': cpu,
        'filetype': filetype,
        'sections': sections,
        'entries': entries,
        'locals': entries[:nlocalsym],
        'exports': exports,
        'imports': imports,
        'indirect': indirect,
    }


def parse_stab_blocks(parsed):
    """Group STABS entries into per-object debug map blocks."""
    stabs = [e for e in parsed['locals'] if e[1] & N_STAB]
    blocks = []
    i = 0
    while i < len(stabs):
        assert stabs[i][1] == N_SO and stabs[i][5], f'expected non-empty opening N_SO at {i}: {stabs[i]}'
        so_names = []
        while i < len(stabs) and stabs[i][1] == N_SO and stabs[i][5]:
            so_names.append(stabs[i][5])
            i += 1
        assert i < len(stabs) and stabs[i][1] == N_OSO, f'expected N_OSO after N_SO: {stabs[i:i+2]}'
        oso = stabs[i]
        i += 1
        funs = {}
        gsyms = set()
        stsyms = {}
        while i < len(stabs) and not (stabs[i][1] == N_SO and stabs[i][5] == ''):
            kind = stabs[i][1]
            if kind == N_BNSYM:
                bnsym, fun_start, fun_end, ensym = stabs[i:i + 4]
                assert fun_start[1] == N_FUN and fun_start[5], fun_start
                assert fun_end[1] == N_FUN and fun_end[5] == '' and fun_end[2] == 0, fun_end
                assert ensym[1] == N_ENSYM and ensym[5] == '', ensym
                assert bnsym[2] == fun_start[2] == ensym[2] and bnsym[2] > 0
                assert bnsym[4] == fun_start[4]
                assert fun_end[4] == ensym[4] and fun_end[4] > 0
                funs[fun_start[5]] = (fun_start[4], fun_end[4], fun_start[2])
                i += 4
            elif kind == N_GSYM:
                assert stabs[i][2] == 0 and stabs[i][4] == 0, stabs[i]
                gsyms.add(stabs[i][5])
                i += 1
            elif kind == N_STSYM:
                assert stabs[i][2] > 0 and stabs[i][4] > 0, stabs[i]
                stsyms[stabs[i][5]] = (stabs[i][4], stabs[i][2])
                i += 1
            else:
                raise AssertionError(f'unexpected STABS entry {stabs[i]}')
        assert i < len(stabs) and stabs[i][1] == N_SO and stabs[i][5] == '' and stabs[i][2] == 1, stabs[i:]
        i += 1
        blocks.append({'so': so_names, 'oso': oso, 'funs': funs, 'gsyms': gsyms, 'stsyms': stsyms})
    return blocks


def verify_dsym(binary, expected_funs, expected_vars, forbidden_names, expected_line_files):
    if not (dsymutil and dwarfdump):
        return
    dsym = Path(str(binary) + '.dSYM')
    r = subprocess.run([dsymutil, '-o', str(dsym), str(binary)], text=True, capture_output=True)
    assert r.returncode == 0, f'dsymutil failed: {r.stderr}'
    assert not r.stderr.strip(), f'dsymutil emitted warnings/errors:\n{r.stderr}'
    dwarf_bin = dsym / 'Contents' / 'Resources' / 'DWARF' / binary.name
    assert dwarf_bin.is_file(), dwarf_bin

    ver = subprocess.run([dwarfdump, '--verify', str(dwarf_bin)], text=True, capture_output=True)
    assert ver.returncode == 0, f'llvm-dwarfdump --verify failed:\n{ver.stdout}\n{ver.stderr}'

    info = subprocess.check_output([dwarfdump, '--debug-info', str(dwarf_bin)], text=True)
    # Parse DW_TAG_subprogram low_pc/high_pc and DW_TAG_variable DW_OP_addr
    for fname, expected_addr in expected_funs.items():
        pat = re.compile(
            r'DW_TAG_subprogram\s*\n(?:(?!DW_TAG_).)*?DW_AT_low_pc\s*\(0x([0-9a-fA-F]+)\)'
            r'(?:(?!DW_TAG_).)*?DW_AT_high_pc\s*\(0x([0-9a-fA-F]+)\)'
            r'(?:(?!DW_TAG_).)*?DW_AT_name\s*\("' + re.escape(fname) + r'"\)',
            re.DOTALL,
        )
        m = pat.search(info)
        assert m, f'missing DW_TAG_subprogram for {fname} in dSYM'
        low_pc = int(m.group(1), 16)
        high_pc = int(m.group(2), 16)
        assert low_pc == expected_addr, (fname, hex(low_pc), hex(expected_addr))
        assert high_pc > low_pc, (fname, hex(low_pc), hex(high_pc))

    for vname, expected_addr in expected_vars.items():
        pat = re.compile(
            r'DW_TAG_variable\s*\n(?:(?!DW_TAG_).)*?DW_AT_name\s*\("' + re.escape(vname) + r'"\)'
            r'(?:(?!DW_TAG_).)*?DW_AT_location\s*\(DW_OP_addr 0x([0-9a-fA-F]+)\)',
            re.DOTALL,
        )
        m = pat.search(info)
        assert m, f'missing DW_TAG_variable DW_OP_addr for {vname} in dSYM'
        addr = int(m.group(1), 16)
        assert addr == expected_addr, (vname, hex(addr), hex(expected_addr))

    for name in forbidden_names:
        assert f'DW_AT_name\t("{name}")' not in info, f'unexpected debug info for {name}'

    lines = subprocess.check_output([dwarfdump, '--debug-line', str(dwarf_bin)], text=True)
    for src_name in expected_line_files:
        assert src_name in lines, f'missing {src_name} in .debug_line'


def archive_member_mtime(archive_path, member_name):
    """Read the ar_date decimal timestamp for a member directly from the archive."""
    data = archive_path.read_bytes()
    assert data[:8] == b'!<arch>\n'
    at = 8
    gnu_names = b''
    while at + 60 <= len(data):
        hdr = data[at:at + 60]
        raw_name = hdr[:16]
        mtime = int(hdr[16:28].strip() or b'0')
        size = int(hdr[48:58].strip())
        body = data[at + 60:at + 60 + size]
        if raw_name == b'//              ':
            gnu_names = body
        elif raw_name.startswith(b'#1/'):
            skip = int(raw_name[3:].strip())
            name = body[:skip].split(b'\0', 1)[0].decode()
            if name == member_name:
                return mtime
        elif raw_name.startswith(b'/') and raw_name[1:2].isdigit():
            off = int(raw_name[1:].strip())
            end = gnu_names.find(b'\n', off)
            name = gnu_names[off:end if end >= 0 else len(gnu_names)].rstrip(b'/').decode()
            if name == member_name:
                return mtime
        else:
            name = raw_name.decode().rstrip(' ').rstrip('/')
            if name == member_name:
                return mtime
        at += 60 + size + (size & 1)
    raise AssertionError(f'member {member_name} not found in {archive_path}')


with tempfile.TemporaryDirectory(prefix='dyn-macho-stabs-') as directory:
    work = Path(directory)
    (work / 'driver.c').write_text(
        '#include "link_macho.h"\n'
        '#include <string.h>\n'
        'int main(int argc, char **argv) {\n'
        '  int shared = argc > 1 && !strcmp(argv[1], "--shared");\n'
        '  DynMachOOptions o = {.shared = shared, .entry = shared ? NULL : "_main"};\n'
        '  int start = shared ? 3 : 2;\n'
        '  return dyn_link_macho((const char *const *)(argv + start), (size_t)(argc - start), argv[start - 1], &o);\n'
        '}\n'
    )
    cc = shlex.split(os.environ.get('CC', 'cc'))
    subprocess.run([*cc, '-std=c11', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                    '-I', str(ROOT / 'src'),
                    str(work / 'driver.c'), str(ROOT / 'src/link_macho.c'),
                    '-o', str(work / 'link')], check=True)

    (work / 'sub').mkdir()
    (work / 'sub/main.c').write_text(
        'extern int puts(const char *);\n'
        'extern int bsd_archive_func(int);\n'
        'extern int gnu_archive_func(int);\n'
        'extern int nodebug_func(int);\n'
        'int g_exported = 42;\n'
        'int g_bss;\n'
        'int g_common;\n'
        'const int g_const = 99;\n'
        '__attribute__((visibility("hidden"))) int g_hidden = 123;\n'
        'static int g_static_init = 7;\n'
        'static int g_static_bss;\n'
        'int weak_fn(void) { return 100; }\n'
        'static int local_helper(int x) {\n'
        '  g_static_bss += x;\n'
        '  return x + g_static_init + g_hidden;\n'
        '}\n'
        'int main(void) {\n'
        '  puts("ok");\n'
        '  return local_helper(g_exported + g_bss + g_common + g_const)\n'
        '       + bsd_archive_func(1) + gnu_archive_func(2)\n'
        '       + nodebug_func(3) + weak_fn();\n'
        '}\n'
    )
    (work / 'long_bsd_member_name.c').write_text(
        'int g_bsd_global = 11;\n'
        'static int g_bsd_static = 22;\n'
        'static int bsd_inner(int v) { return v * 2 + g_bsd_static; }\n'
        'int bsd_archive_func(int x) { return bsd_inner(x) + g_bsd_global; }\n'
    )
    (work / 'long_gnu_member_name.c').write_text(
        '__attribute__((weak)) int weak_fn(void) { return 1; }\n'
        'int g_gnu_global = 33;\n'
        'int gnu_archive_func(int x) { return x + g_gnu_global; }\n'
    )
    (work / 'nodebug.c').write_text(
        'int nodebug_global = 55;\n'
        'int nodebug_func(int x) { return x + nodebug_global; }\n'
    )
    (work / 'empty.c').write_text('typedef int empty_tu_t;\n')

    for triple, is_x64 in (('arm64-apple-macos15', False), ('x86_64-apple-macos15', True)):
        for dwarf_flag in ('-g', '-gdwarf-4'):
            sub = work / f'{triple}_{dwarf_flag.lstrip("-")}'
            sub.mkdir()
            main_o = sub / 'main.o'
            bsd_o = sub / 'long_bsd_member_name.o'
            gnu_o = sub / 'long_gnu_member_name.o'
            nodebug_o = sub / 'nodebug.o'
            empty_o = sub / 'empty.o'

            # Compile main.c with relative path so DW_AT_comp_dir + relative DW_AT_name are emitted.
            subprocess.run([clang, f'--target={triple}', dwarf_flag, '-fcommon', '-c',
                            'sub/main.c', '-o', str(main_o)], cwd=work, check=True)
            subprocess.run([clang, f'--target={triple}', dwarf_flag, '-c',
                            str(work / 'long_bsd_member_name.c'), '-o', str(bsd_o)], check=True)
            subprocess.run([clang, f'--target={triple}', dwarf_flag, '-c',
                            str(work / 'long_gnu_member_name.c'), '-o', str(gnu_o)], check=True)
            subprocess.run([clang, f'--target={triple}', '-g0', '-c',
                            str(work / 'nodebug.c'), '-o', str(nodebug_o)], check=True)
            subprocess.run([clang, f'--target={triple}', dwarf_flag, '-c',
                            str(work / 'empty.c'), '-o', str(empty_o)], check=True)

            inputs = [str(main_o), str(nodebug_o), str(empty_o)]
            if llvm_ar:
                bsd_a = sub / 'libbsd.a'
                gnu_a = sub / 'libgnu.a'
                subprocess.run([llvm_ar, '--format=darwin', 'rcsU', str(bsd_a), str(bsd_o)], check=True)
                subprocess.run([llvm_ar, '--format=gnu', 'rcsU', str(gnu_a), str(gnu_o)], check=True)
                inputs += [str(bsd_a), str(gnu_a)]
            else:
                inputs += [str(bsd_o), str(gnu_o)]
            inputs.append('-lSystem')

            exe = sub / 'app'
            subprocess.run([str(work / 'link'), str(exe), *inputs], check=True)
            parsed = parse_macho(exe)
            blocks = parse_stab_blocks(parsed)
            assert len(blocks) == 3, [b['oso'][5] for b in blocks]

            # Build address lookup from non-STABS symbols.
            sym_addr = {e[5]: e[4] for e in parsed['locals'] + parsed['exports'] if (e[1] & N_STAB) == 0}

            by_oso = {b['oso'][5]: b for b in blocks}
            expected_oso_sect = 3 if is_x64 else 0

            # 1. Check main.o block
            main_oso = os.path.realpath(main_o)
            assert main_oso in by_oso, by_oso.keys()
            mb = by_oso[main_oso]
            assert len(mb['so']) == 2 and mb['so'][0].endswith('/') and mb['so'][1] == 'sub/main.c', mb['so']
            assert mb['oso'][2] == expected_oso_sect and mb['oso'][3] == 1
            assert mb['oso'][4] == int(main_o.stat().st_mtime)
            for fn in ('_main', '_local_helper', '_weak_fn'):
                assert fn in mb['funs'], (fn, mb['funs'])
                assert mb['funs'][fn][0] == sym_addr[fn]
            for g in ('_g_exported', '_g_bss', '_g_common', '_g_const'):
                assert g in mb['gsyms'], (g, mb['gsyms'])
            for st in ('_g_hidden', '_g_static_init', '_g_static_bss'):
                assert st in mb['stsyms'], (st, mb['stsyms'])
                assert mb['stsyms'][st][0] == sym_addr[st]

            # 2. Check BSD and GNU archive blocks (or direct .o if llvm-ar unavailable)
            if llvm_ar:
                bsd_key = f'{os.path.realpath(bsd_a)}(long_bsd_member_name.o)'
                gnu_key = f'{os.path.realpath(gnu_a)}(long_gnu_member_name.o)'
                bsd_mtime = archive_member_mtime(bsd_a, 'long_bsd_member_name.o')
                gnu_mtime = archive_member_mtime(gnu_a, 'long_gnu_member_name.o')
            else:
                bsd_key = os.path.realpath(bsd_o)
                gnu_key = os.path.realpath(gnu_o)
                bsd_mtime = int(bsd_o.stat().st_mtime)
                gnu_mtime = int(gnu_o.stat().st_mtime)

            assert bsd_key in by_oso and gnu_key in by_oso, by_oso.keys()
            bb = by_oso[bsd_key]
            assert bb['oso'][2] == expected_oso_sect and bb['oso'][3] == 1 and bb['oso'][4] == bsd_mtime
            assert '_bsd_archive_func' in bb['funs'] and '_bsd_inner' in bb['funs']
            assert '_g_bsd_global' in bb['gsyms'] and '_g_bsd_static' in bb['stsyms']

            gb = by_oso[gnu_key]
            assert gb['oso'][2] == expected_oso_sect and gb['oso'][3] == 1 and gb['oso'][4] == gnu_mtime
            assert '_gnu_archive_func' in gb['funs'] and '_weak_fn' not in gb['funs']
            assert '_g_gnu_global' in gb['gsyms']

            # 3. Verify nodebug.o and empty.o emitted no STABS blocks
            for oso_name in by_oso:
                assert 'nodebug.o' not in oso_name and 'empty.o' not in oso_name

            # 4. Run dsymutil + llvm-dwarfdump verification
            verify_dsym(
                exe,
                expected_funs={
                    'main': sym_addr['_main'],
                    'local_helper': sym_addr['_local_helper'],
                    'weak_fn': sym_addr['_weak_fn'],
                    'bsd_archive_func': sym_addr['_bsd_archive_func'],
                    'bsd_inner': sym_addr['_bsd_inner'],
                    'gnu_archive_func': sym_addr['_gnu_archive_func'],
                },
                expected_vars={
                    'g_exported': sym_addr['_g_exported'],
                    'g_bss': sym_addr['_g_bss'],
                    'g_common': sym_addr['_g_common'],
                    'g_const': sym_addr['_g_const'],
                    'g_hidden': sym_addr['_g_hidden'],
                    'g_static_init': sym_addr['_g_static_init'],
                    'g_static_bss': sym_addr['_g_static_bss'],
                    'g_bsd_global': sym_addr['_g_bsd_global'],
                    'g_bsd_static': sym_addr['_g_bsd_static'],
                    'g_gnu_global': sym_addr['_g_gnu_global'],
                },
                forbidden_names=('nodebug_func', 'nodebug_global'),
                expected_line_files=('main.c', 'long_bsd_member_name.c', 'long_gnu_member_name.c'),
            )

            # 5. Also verify shared dylib output with dsymutil (once per arch)
            if dwarf_flag == '-g':
                dylib = sub / 'libbsd.dylib'
                subprocess.run([str(work / 'link'), '--shared', str(dylib), str(bsd_o)], check=True)
                dparsed = parse_macho(dylib)
                dblocks = parse_stab_blocks(dparsed)
                assert len(dblocks) == 1
                dsym_addr = {e[5]: e[4] for e in dparsed['locals'] + dparsed['exports'] if (e[1] & N_STAB) == 0}
                verify_dsym(
                    dylib,
                    expected_funs={'bsd_archive_func': dsym_addr['_bsd_archive_func'], 'bsd_inner': dsym_addr['_bsd_inner']},
                    expected_vars={'g_bsd_global': dsym_addr['_g_bsd_global'], 'g_bsd_static': dsym_addr['_g_bsd_static']},
                    forbidden_names=(),
                    expected_line_files=('long_bsd_member_name.c',),
                )

    # Optional Dyn-compiled macOS executable check when DYN is explicitly provided.
    dyn_bin = os.environ.get('DYN')
    if dyn_bin and Path(dyn_bin).is_file():
        dyn_src = work / 'hello.dyn'
        dyn_src.write_text('fn add(a: i32, b: i32) i32 { return a + b }\nfn main() i32 { return add(20, 22) }\n')
        dyn_out = work / 'hello-macos'
        subprocess.run([dyn_bin, 'build', '--target', 'aarch64-macos', '-o', str(dyn_out), str(dyn_src)], check=True)
        parsed = parse_macho(dyn_out)
        blocks = parse_stab_blocks(parsed)
        assert any(any('hello.dyn' in s for s in b['so']) for b in blocks), blocks
        if dsymutil and dwarfdump:
            dsym_dir = dyn_out.parent / f'{dyn_out.name}.dSYM'
            subprocess.run([dsymutil, str(dyn_out), '-o', str(dsym_dir)], check=True)
            dwarf_bin = dsym_dir / 'Contents/Resources/DWARF' / dyn_out.name
            subprocess.run([dwarfdump, '--verify', str(dwarf_bin)], check=True)

print('PASS Mach-O STABS debug map (arm64/x86_64, DWARF4/5, BSD/GNU archives, dsymutil)')
