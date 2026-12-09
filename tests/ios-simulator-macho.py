#!/usr/bin/env python3
"""x86_64-ios-simulator (and aarch64-ios-simulator) executables, checked
statically against what the iOS simulator's dyld takes. No simulator runs
here, so the Mach-O is read field by field:

1. Header: MH_MAGIC_64, the CPU (x86_64 subtype ALL, or arm64), MH_EXECUTE,
   and the flags dyld needs (NOUNDEFS, DYLDLINK, TWOLEVEL, PIE) and nothing
   that would refuse the load (no executable stack, no flat namespace).
2. Load commands: only kinds a simulator executable may carry. Exactly one
   LC_BUILD_VERSION, platform 7 (PLATFORM_IOSSIMULATOR), minos 13.0 and an
   SDK no older than minos; none of the older LC_VERSION_MIN_* commands, no
   LC_UNIXTHREAD or LC_THREAD (LC_MAIN starts it), no encryption info (App
   Store device builds only), no LC_ID_DYLIB, no 32-bit segments. dyld is
   /usr/lib/dyld, the one library /usr/lib/libSystem.B.dylib, and LC_MAIN's
   entry is in __TEXT.
3. Segments: __PAGEZERO first (4 GiB, no access), __TEXT at 4 GiB from file
   offset 0 and r-x, data segments rw- and never executable, __LINKEDIT last
   and read-only, every one page aligned and inside the file.
4. Dynamic imports: the binds in LC_DYLD_INFO_ONLY (bind, weak and lazy
   opcodes) name undefined symbols of the symbol table, all from library
   ordinal 1, and each of those symbols is in the export list of Dyn's
   runtime/libSystem.tbd for the target. The simulator's own libSystem is
   not available offline (it ships only in Xcode's iPhoneSimulator SDK), so
   the imports are also checked against the MacOSX SDK's libSystem.tbd that
   Zig bundles (x86_64-macos exports of libSystem and the libraries it
   re-exports), whose POSIX and libdispatch exports the simulator's libSystem
   shares; set DYN_SIMULATOR_TBD to a simulator .tbd to check against that
   instead. Without either the check prints SKIP for that part."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
env = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

LC_SEGMENT, LC_SYMTAB, LC_THREAD, LC_UNIXTHREAD, LC_DYSYMTAB = 0x1, 0x2, 0x4, 0x5, 0xb
LC_LOAD_DYLIB, LC_ID_DYLIB, LC_LOAD_DYLINKER, LC_SEGMENT_64, LC_UUID = 0xc, 0xd, 0xe, 0x19, 0x1b
LC_CODE_SIGNATURE, LC_ENCRYPTION_INFO, LC_DYLD_INFO, LC_VERSION_MIN_MACOSX = 0x1d, 0x21, 0x22, 0x24
LC_VERSION_MIN_IPHONEOS, LC_FUNCTION_STARTS, LC_DATA_IN_CODE, LC_SOURCE_VERSION = 0x25, 0x26, 0x29, 0x2a
LC_ENCRYPTION_INFO_64, LC_LINKER_OPTION, LC_VERSION_MIN_TVOS, LC_VERSION_MIN_WATCHOS = 0x2c, 0x2d, 0x2f, 0x30
LC_BUILD_VERSION = 0x32
LC_DYLD_EXPORTS_TRIE, LC_DYLD_CHAINED_FIXUPS = 0x80000033, 0x80000034
LC_DYLD_INFO_ONLY, LC_RPATH, LC_MAIN = 0x80000022, 0x8000001c, 0x80000028
ALLOWED = {LC_SEGMENT_64, LC_SYMTAB, LC_DYSYMTAB, LC_LOAD_DYLIB, LC_LOAD_DYLINKER, LC_UUID, LC_CODE_SIGNATURE,
           LC_FUNCTION_STARTS, LC_DATA_IN_CODE, LC_SOURCE_VERSION, LC_BUILD_VERSION, LC_DYLD_INFO_ONLY,
           LC_DYLD_EXPORTS_TRIE, LC_DYLD_CHAINED_FIXUPS, LC_RPATH, LC_MAIN}
FORBIDDEN = {LC_SEGMENT: 'LC_SEGMENT', LC_THREAD: 'LC_THREAD', LC_UNIXTHREAD: 'LC_UNIXTHREAD',
             LC_ID_DYLIB: 'LC_ID_DYLIB', LC_ENCRYPTION_INFO: 'LC_ENCRYPTION_INFO', LC_DYLD_INFO: 'LC_DYLD_INFO',
             LC_VERSION_MIN_MACOSX: 'LC_VERSION_MIN_MACOSX', LC_VERSION_MIN_IPHONEOS: 'LC_VERSION_MIN_IPHONEOS',
             LC_ENCRYPTION_INFO_64: 'LC_ENCRYPTION_INFO_64', LC_LINKER_OPTION: 'LC_LINKER_OPTION',
             LC_VERSION_MIN_TVOS: 'LC_VERSION_MIN_TVOS', LC_VERSION_MIN_WATCHOS: 'LC_VERSION_MIN_WATCHOS'}
MH_NOUNDEFS, MH_DYLDLINK, MH_TWOLEVEL, MH_FORCE_FLAT, MH_PIE = 0x1, 0x4, 0x80, 0x100, 0x200000
MH_ALLOW_STACK_EXECUTION, MH_NO_HEAP_EXECUTION = 0x20000, 0x1000000

# Programs whose imports cover the runtime and the std a simulator app
# uses: printing, arenas, files, fibers (signals, alternate stacks),
# threads and their synchronization, time, the environment, entropy and
# dynamic libraries.
PROGRAMS = {
    'fiber': ROOT / 'tests/phase5-fiber',
    'std': '''use "std/console"
use mem "heap/mem"
use fs "std/fs"
use thread "std/thread"
use sync "std/sync"
use time "std/time"
use process "std/process"
use random "std/crypto/random"
use dynlib "std/dynlib"

struct Shared { lock: sync.Mutex, total: u64 }

fn add(shared: *Shared) {
  sync.lock(&shared.lock)
  shared.total += 1
  sync.unlock(&shared.lock)
}

fn main() {
  arena := mem.arena_alloc(1 << 20)
  shared := Shared{}
  worker := thread.spawn(arena, add, &shared, thread.SpawnOptions{ stack_size: 65536 }) catch { return }
  thread.join(worker) catch { return }
  console.println("{} {}", shared.total, time.monotonic_ns() > 0)
  text := fs.read_all(arena, "missing", 16) catch { return }
  console.println("{}", text.len)
  console.println("{}", process.environment_or(arena, "HOME", ""))
  bytes: [8]u8
  random.fill(bytes[..]) catch { return }
  library := dynlib.open("/usr/lib/libSystem.B.dylib", 0) catch { return }
  dynlib.close(&library)
}
''',
}


def read_cstring(data, at):
    return data[at:data.index(b'\0', at)].decode()


def parse(path):
    data = path.read_bytes()
    magic, cpu, subtype, filetype, count, size, flags, _ = struct.unpack_from('<IiiIIIII', data, 0)
    commands = []
    at = 32
    for _ in range(count):
        kind, length = struct.unpack_from('<II', data, at)
        commands.append((kind, data[at:at + length]))
        at += length
    assert at <= 32 + size, 'load commands overrun sizeofcmds'
    return {'data': data, 'magic': magic, 'cpu': cpu, 'subtype': subtype, 'filetype': filetype, 'flags': flags,
            'commands': commands}


def segments(image):
    found = []
    for kind, body in image['commands']:
        if kind == LC_SEGMENT_64:
            name = body[8:24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, flags = struct.unpack_from('<QQQQiiII',
                                                                                                  body, 24)
            found.append({'name': name, 'vmaddr': vmaddr, 'vmsize': vmsize, 'fileoff': fileoff,
                          'filesize': filesize, 'maxprot': maxprot, 'initprot': initprot})
    return found


def uleb(data, at):
    value = shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7f) << shift
        shift += 7
        if byte < 0x80:
            return value, at


def binds(data, start, size):
    """(ordinal, name) for every symbol a bind opcode stream names."""
    names = set()
    at, end, ordinal = start, start + size, 0
    while at < end:
        byte = data[at]
        at += 1
        opcode, immediate = byte & 0xf0, byte & 0x0f
        if opcode == 0x00:  # DONE: lazy binds continue after it
            continue
        if opcode == 0x10:
            ordinal = immediate
        elif opcode == 0x20:
            ordinal, at = uleb(data, at)
        elif opcode == 0x30:
            ordinal = -immediate if immediate else 0
        elif opcode == 0x40:
            name_end = data.index(b'\0', at)
            names.add((ordinal, data[at:name_end].decode()))
            at = name_end + 1
        elif opcode in (0x50,):
            pass
        elif opcode in (0x60, 0x80, 0xa0):  # SET_ADDEND (sleb), ADD_ADDR, DO_BIND_ADD_ADDR_ULEB
            _, at = uleb(data, at)
        elif opcode == 0x70:  # SET_SEGMENT_AND_OFFSET_ULEB
            _, at = uleb(data, at)
        elif opcode in (0x90, 0xb0):
            pass
        elif opcode == 0xc0:  # DO_BIND_ULEB_TIMES_SKIPPING_ULEB
            _, at = uleb(data, at)
            _, at = uleb(data, at)
        else:
            raise AssertionError(f'unknown bind opcode {byte:#x}')
    return names


def undefined_symbols(image):
    data = image['data']
    body = next(b for k, b in image['commands'] if k == LC_SYMTAB)
    symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', body, 8)
    found = set()
    for i in range(nsyms):
        strx, kind, section, desc, value = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
        if kind & 0xe0:  # debugging entries
            continue
        if kind & 0x0e == 0 and kind & 0x01:  # N_UNDF | N_EXT
            found.add((desc >> 8, read_cstring(data, stroff + strx)))
    return found


def tbd_exports(path, target):
    """Symbols exported for target by every document of a text stub."""
    text = Path(path).read_text()
    symbols = set()
    for document in re.split(r'^--- !tapi-tbd', text, flags=re.M)[1:]:
        for block in re.finditer(r'-\s+targets:\s*\[([^\]]*)\]\s*\n((?:\s+[a-z-]+:\s*\[[^\]]*\]\s*\n?)+)', document):
            targets = [t.strip() for t in block.group(1).split(',')]
            if target not in targets:
                continue
            for field in re.finditer(r'(symbols|weak-symbols|thread-local-symbols):\s*\[([^\]]*)\]', block.group(2)):
                symbols |= {s.strip().strip("'") for s in field.group(2).split(',') if s.strip()}
        # Only export and re-export lists, not the re-exported library names.
    return symbols


def zig_tbd():
    zig = shutil.which('zig')
    candidates = []
    if zig:
        root = Path(zig).resolve().parent
        candidates += [root / 'lib/libc/darwin/libSystem.tbd', root.parent / 'lib/zig/libc/darwin/libSystem.tbd']
    candidates += list(Path.home().glob('.local/share/mise/installs/zig/*/lib/libc/darwin/libSystem.tbd'))
    return next((c for c in candidates if c.is_file()), None)


failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def check(path, label, arm):
    image = parse(path)
    flags = image['flags']
    expect(image['magic'] == 0xfeedfacf and image['filetype'] == 2, f'{label}: MH_MAGIC_64 MH_EXECUTE')
    expect((image['cpu'], image['subtype'] & 0xffffff) == ((0x0100000c, 0) if arm else (0x01000007, 3)),
           f'{label}: CPU {image["cpu"]:#x}/{image["subtype"]:#x}')
    needed = MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_PIE
    expect(flags & needed == needed and not flags & (MH_FORCE_FLAT | MH_ALLOW_STACK_EXECUTION),
           f'{label}: header flags {flags:#x}')
    kinds = [k for k, _ in image['commands']]
    for kind in kinds:
        expect(kind in ALLOWED, f'{label}: load command {FORBIDDEN.get(kind, hex(kind))} is not one a simulator '
               'executable may carry')
    for kind in (LC_BUILD_VERSION, LC_MAIN, LC_LOAD_DYLINKER, LC_SYMTAB, LC_DYSYMTAB, LC_UUID):
        expect(kinds.count(kind) == 1, f'{label}: {kinds.count(kind)} of command {kind:#x}')
    expect((LC_DYLD_INFO_ONLY in kinds) != (LC_DYLD_CHAINED_FIXUPS in kinds), f'{label}: one kind of fixups')
    build = next(b for k, b in image['commands'] if k == LC_BUILD_VERSION)
    platform, minos, sdk, ntools = struct.unpack_from('<IIII', build, 8)
    expect(platform == 7, f'{label}: platform {platform}, not 7 (PLATFORM_IOSSIMULATOR)')
    expect(minos == 0x000d0000 and sdk >= minos, f'{label}: minos {minos:#x} sdk {sdk:#x}')
    expect(len(build) == 24 + 8 * ntools, f'{label}: LC_BUILD_VERSION size {len(build)} for {ntools} tools')
    dylinker = next(b for k, b in image['commands'] if k == LC_LOAD_DYLINKER)
    expect(read_cstring(dylinker, struct.unpack_from('<I', dylinker, 8)[0]) == '/usr/lib/dyld', f'{label}: dyld')
    dylibs = [read_cstring(b, struct.unpack_from('<I', b, 8)[0]) for k, b in image['commands'] if k == LC_LOAD_DYLIB]
    expect(dylibs == ['/usr/lib/libSystem.B.dylib'], f'{label}: libraries {dylibs}')
    found = segments(image)
    names = [s['name'] for s in found]
    expect(names[0] == '__PAGEZERO' and names[1] == '__TEXT' and names[-1] == '__LINKEDIT', f'{label}: {names}')
    page = 0x4000 if arm else 0x1000
    size = len(image['data'])
    for s in found:
        name = s['name']
        expect(s['vmaddr'] % page == 0 and s['fileoff'] % page == 0, f'{label}: {name} not page aligned')
        expect(s['fileoff'] + s['filesize'] <= size and s['filesize'] <= s['vmsize'] or name == '__LINKEDIT',
               f'{label}: {name} outside the file')
        expect(not (s['initprot'] & 2 and s['initprot'] & 4) and not (s['maxprot'] & 2 and s['maxprot'] & 4),
               f'{label}: {name} writable and executable')
        if name == '__PAGEZERO':
            expect((s['vmaddr'], s['vmsize'], s['filesize'], s['maxprot'], s['initprot']) == (0, 1 << 32, 0, 0, 0),
                   f'{label}: __PAGEZERO {s}')
        elif name == '__TEXT':
            expect(s['vmaddr'] == 1 << 32 and s['fileoff'] == 0 and s['initprot'] == 5 and s['maxprot'] == 5,
                   f'{label}: __TEXT {s}')
        elif name == '__LINKEDIT':
            expect(s['initprot'] == 1 and s['fileoff'] + s['filesize'] == size, f'{label}: __LINKEDIT {s}')
        else:
            expect(s['initprot'] == 3 and name.startswith('__DATA'), f'{label}: {name} {s}')
    text = found[1]
    entry = struct.unpack_from('<Q', next(b for k, b in image['commands'] if k == LC_MAIN), 8)[0]
    expect(0 < entry < text['filesize'], f'{label}: entry {entry:#x} outside __TEXT')
    data = image['data']
    imports = set()
    if LC_DYLD_INFO_ONLY in kinds:
        info = next(b for k, b in image['commands'] if k == LC_DYLD_INFO_ONLY)
        _, _, bind_off, bind_size, weak_off, weak_size, lazy_off, lazy_size, _, _ = struct.unpack_from('<10I', info, 8)
        for start, length in ((bind_off, bind_size), (weak_off, weak_size), (lazy_off, lazy_size)):
            if length:
                imports |= binds(data, start, length)
    # Every bound symbol is an undefined symbol of the table. The table may
    # list more (references of runtime code the link dropped), which dyld
    # never resolves; they are checked against the exports all the same.
    undefined = undefined_symbols(image)
    expect(imports and imports <= undefined, f'{label}: binds {sorted(imports - undefined)} not in the symbol table')
    ordinals = {o for o, _ in imports | undefined}
    expect(ordinals == {1}, f'{label}: imports from library ordinals {sorted(ordinals)}')
    return {name for _, name in imports | undefined}


with tempfile.TemporaryDirectory(prefix='dyn-ios-simulator-') as scratch:
    work = Path(scratch)
    imported = {}
    for target in ('x86_64-ios-simulator', 'aarch64-ios-simulator'):
        names = set()
        for program, source in PROGRAMS.items():
            if isinstance(source, str):
                (work / program).mkdir(exist_ok=True)
                (work / program / 'main.dyn').write_text(source)
                source = work / program
            for mode in ([], ['--release']):
                output = work / f'{program}-{target}-{len(mode)}'
                subprocess.run([DYN, 'build', str(source), '--target', target, '--no-cache', '--quiet', '--output',
                                str(output), *mode], check=True, timeout=300, env=env)
                names |= check(output, f'{target} {program}{" release" if mode else ""}', target.startswith('aarch64'))
        imported[target] = names
        declared = tbd_exports(ROOT / 'runtime/libSystem.tbd', target.replace('aarch64', 'arm64'))
        expect(names <= declared, f'{target}: imports {sorted(names - declared)} are not in runtime/libSystem.tbd')
    simulator = os.environ.get('DYN_SIMULATOR_TBD')
    reference = Path(simulator) if simulator else zig_tbd()
    if reference:
        exports = tbd_exports(reference, 'x86_64-ios-simulator' if simulator else 'x86_64-macos')
        expect(len(exports) > 1000, f'{reference}: {len(exports)} exports')
        missing = sorted(imported['x86_64-ios-simulator'] - exports)
        expect(not missing, f'x86_64-ios-simulator imports missing from {reference}: {missing}')
        checked = f'{len(imported["x86_64-ios-simulator"])} imports in {reference.name} ' + (
            '(simulator)' if simulator else '(MacOSX SDK, from Zig)')
    else:
        checked = 'SKIP the SDK export list: no Zig and no DYN_SIMULATOR_TBD'

if failures:
    sys.exit(1)
print(f'PASS iOS simulator Mach-O: header, load commands, LC_BUILD_VERSION platform 7 minos 13.0, segments, binds; '
      f'{checked}')
