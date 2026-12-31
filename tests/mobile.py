#!/usr/bin/env python3
"""Android and iOS targets. No Android NDK or device and no Apple SDK is
installed here, so what can run runs and the rest is checked in the files.

Android (aarch64-android, x86_64-android):
1. A command-line program is a static PIE ELF executable with no interpreter
   (it runs from adb shell like any static binary): x86_64 runs here,
   aarch64 under qemu-aarch64 when installed. aarch64 segments are 64 KiB
   aligned, which 16 KiB-page devices need.
2. A JNI library (tests/android/jni, --shared) has a DT_SONAME, no
   DT_NEEDED, no text relocations, DT_HASH, a non-executable stack, only
   the relocations bionic applies, and exports JNI_OnLoad and the
   Java_dyn_example_Native_* methods.
3. tests/android/loader, a small ELF loader in Dyn, maps each library,
   applies its relocations and calls the methods with a fake JNIEnv: x86_64
   natively, aarch64 under qemu-aarch64. With a JDK, the x86_64 library also
   runs in a real JVM (System.load), whose JNI is the one ART implements.
4. std/os/android/jni is #file(target(libc: bionic)): an error on aarch64-linux.
5. Executables and libraries carry .note.android.ident (PT_NOTE, owner
   "Android", type 1, API level 21), as the NDK's crtbegin objects add.
6. tests/android/activity, a NativeActivity library on
   std/os/android/activity, links against Dyn's libandroid.so and liblog.so
   import stubs: DT_NEEDED names both, its imports are JUMP_SLOT
   relocations, and the loader runs ANativeActivity_onCreate and the
   callbacks against fake libandroid/liblog functions (x86_64 natively,
   aarch64 under qemu-aarch64).

iOS (aarch64-ios, aarch64-ios-simulator, x86_64-ios-simulator):
7. Executables are arm64 (x86_64 for the Intel simulator) MH_EXECUTE with MH_PIE, LC_BUILD_VERSION platform
   iOS (2) or the simulator (7) with minos 13.0, dyld, libSystem, LC_MAIN
   and an ad-hoc code signature; dylibs are MH_DYLIB named @rpath/FILE.
   aarch64-macos output still says macOS.
8. #file(target(os: ...)) tells iOS (device and simulator) from macOS and Android
   from Linux; files for kernel: darwin serve both macOS and iOS.
9. iOS has no processes (#target(processes: yes) is false): a program using
   process.spawn, std/process/pty or std/os/unix spawn fails to build with
   one error naming the targets that have them, while the environment,
   the arguments and pipes build, and the binary imports no fork (macOS
   still does, and spawns there build)."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
QEMU = shutil.which('qemu-aarch64')
JAVA, JAVAC = shutil.which('java'), shutil.which('javac')
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def run(*command, check=True, timeout=120):
    result = subprocess.run([str(c) for c in command], env=ENV, capture_output=True, text=True, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}{result.stderr}')
    return result


def elf(path):
    data = Path(path).read_bytes()
    kind, machine = struct.unpack_from('<HH', data, 16)
    phoff, shoff = struct.unpack_from('<QQ', data, 32)
    phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from('<HHHHH', data, 54)
    segments = [struct.unpack_from('<IIQQQQQQ', data, phoff + i * phentsize) for i in range(phnum)]
    dynamic, relocations, symbols = {}, [], {}
    for seg in segments:
        if seg[0] == 2:
            at = seg[2]
            while True:
                tag, value = struct.unpack_from('<qQ', data, at)
                if tag == 0:
                    break
                dynamic.setdefault(tag, []).append(value)
                at += 16
    sections = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
    for sec in sections:
        if sec[1] == 4:
            for k in range(sec[5] // 24):
                relocations.append(struct.unpack_from('<QQq', data, sec[4] + k * 24)[1] & 0xffffffff)
        if sec[1] == 11:
            strings = sections[sec[6]]
            for k in range(sec[5] // 24):
                name, info, other, index, value, size = struct.unpack_from('<IBBHQQ', data, sec[4] + k * 24)
                text = data[strings[4] + name:data.index(b'\0', strings[4] + name)].decode()
                if index:
                    symbols[text] = value
    def string(offset):
        table = dynamic[5][0]
        for seg in segments:
            if seg[0] == 1 and seg[3] <= table < seg[3] + seg[5]:
                at = table - seg[3] + seg[2] + offset
                return data[at:data.index(b'\0', at)].decode()
    notes = []
    for seg in segments:
        if seg[0] == 4:
            at, end = seg[2], seg[2] + seg[5]
            while at + 12 <= end:
                namesz, descsz, kind_ = struct.unpack_from('<III', data, at)
                name = data[at + 12:at + 12 + namesz].rstrip(b'\0').decode()
                desc_at = at + 12 + (namesz + 3) // 4 * 4
                notes.append((name, kind_, data[desc_at:desc_at + descsz]))
                at = desc_at + (descsz + 3) // 4 * 4
    return dict(kind=kind, machine=machine, segments=segments, dynamic=dynamic, relocations=relocations,
                symbols=symbols, string=string, notes=notes)


def android_note(image, label):
    expect(('Android', 1, struct.pack('<I', 21)) in image['notes'], f'{label}: .note.android.ident {image["notes"]}')


def macho(path):
    data = Path(path).read_bytes()
    magic, cpu, sub, filetype, ncmds, size, flags = struct.unpack_from('<IiiIIII', data, 0)
    commands, at = [], 32
    for _ in range(ncmds):
        cmd, length = struct.unpack_from('<II', data, at)
        commands.append((cmd, data[at:at + length]))
        at += length
    return dict(magic=magic, cpu=cpu, filetype=filetype, flags=flags, commands=commands)


def command(image, number):
    return [body for cmd, body in image['commands'] if cmd == number]


def dylib_name(body):
    offset, = struct.unpack_from('<I', body, 8)
    return body[offset:body.index(b'\0', offset)].decode()


with tempfile.TemporaryDirectory(prefix='dyn-mobile-') as directory:
    work = Path(directory)
    android = ROOT / 'tests/android'
    for arch, machine, relocation_types in (('x86_64', 62, {1, 6, 7, 8}), ('aarch64', 183, {257, 1025, 1026, 1027})):
        target = f'{arch}-android'
        for mode in ([], ['--release']):
            label = f'{target}{" release" if mode else ""}'
            cli = work / f'cli-{arch}{len(mode)}'
            run(DYN, 'build', android / 'cli', '--target', target, '--output', cli, *mode)
            image = elf(cli)
            expect(image['kind'] == 3 and image['machine'] == machine, f'{label}: ELF PIE type/machine')
            expect(not any(s[0] == 3 for s in image['segments']), f'{label}: no PT_INTERP')
            expect(any(s[0] == 0x6474e552 for s in image['segments']), f'{label}: PT_GNU_RELRO')
            if arch == 'aarch64':
                expect(all(s[7] >= 0x4000 for s in image['segments'] if s[0] == 1), f'{label}: 16 KiB alignment')
            android_note(image, label)
            runner = [] if arch == 'x86_64' else [QEMU] if QEMU else None
            if runner is not None:
                out = run(*runner, cli, 'one', 'two').stdout
                expect(out == 'hello from Dyn on Android, 3 arguments, last two\n', f'{label}: {out!r}')
            library = work / f'libdynjni-{arch}{len(mode)}.so'
            run(DYN, 'build', android / 'jni', '--target', target, '--shared', '--output', library, *mode)
            lib = elf(library)
            dynamic = lib['dynamic']
            expect(lib['kind'] == 3 and lib['machine'] == machine, f'{label}: ELF shared object')
            expect(14 in dynamic and lib['string'](dynamic[14][0]) == library.name, f'{label}: DT_SONAME')
            expect(1 not in dynamic and 22 not in dynamic and 4 in dynamic, f'{label}: no NEEDED/TEXTREL, has HASH')
            stack = [s for s in lib['segments'] if s[0] == 0x6474e551]
            expect(stack and not (stack[0][1] & 1), f'{label}: non-executable stack')
            expect(not any(s[0] == 7 for s in lib['segments']), f'{label}: no PT_TLS')
            expect(set(lib['relocations']) <= relocation_types, f'{label}: relocations {set(lib["relocations"])}')
            for name in ('JNI_OnLoad', 'Java_dyn_example_Native_add', 'Java_dyn_example_Native_greet'):
                expect(name in lib['symbols'], f'{label}: exports {name}')
            android_note(lib, f'{label} library')
            # NativeActivity: imports from the libandroid and liblog stubs.
            app = work / f'libdynactivity-{arch}{len(mode)}.so'
            run(DYN, 'build', android / 'activity', '--target', target, '--shared', '--output', app, *mode)
            act = elf(app)
            needed = sorted(act['string'](n) for n in act['dynamic'].get(1, []))
            expect(needed == ['libandroid.so', 'liblog.so'], f'{label}: activity DT_NEEDED {needed}')
            expect(22 not in act['dynamic'] and set(act['relocations']) <= relocation_types,
                   f'{label}: activity relocations {set(act["relocations"])}')
            expect('ANativeActivity_onCreate' in act['symbols'], f'{label}: exports ANativeActivity_onCreate')
            android_note(act, f'{label} activity')
            loader = work / f'loader-{arch}{len(mode)}'
            run(DYN, 'build', android / 'loader', '--target', f'{arch}-linux', '--output', loader, *mode)
            if runner is not None:
                out = run(*runner, loader, library).stdout
                expect(out == 'JNI_OnLoad 0x10006\nadd 42\ngreet hello Android from Dyn (JNI 10006)\n',
                       f'{label}: loader {out!r}')
                out = run(*runner, loader, app, 'activity').stdout
                expect(out == 'log 4 dyn: created on SDK 33\nlog 4 dyn: started\n'
                       'window format 1 posted 1 pixels ff808000 ff808000 0 ff808000 ff808000\n'
                       'log 4 dyn: touch 12 34\nlooper 1 handled 1 finished 1\nlog 4 dyn: destroyed\n',
                       f'{label}: activity loader {out!r}')
            if arch == 'x86_64' and JAVA and JAVAC:
                classes = work / 'classes'
                run(JAVAC, '-d', classes, android / 'Native.java')
                out = run(JAVA, '--enable-native-access=ALL-UNNAMED', '-cp', classes, 'dyn.example.Native',
                          library).stdout
                lines = out.splitlines()
                expect(lines[0] == '42' and lines[1].startswith('hello Android from Dyn (JNI '), f'{label}: JVM {out!r}')
    (work / 'linux').mkdir()
    (work / 'linux' / 'main.dyn').write_text('use jni "std/os/android/jni"\n\nfn main() {\n  _ = jni.Version16\n}\n')
    result = run(DYN, 'build', work / 'linux', '--target', 'aarch64-linux', '--output', work / 'x', check=False)
    expect(result.returncode and 'is for' in result.stdout + result.stderr, f'jni on aarch64-linux: {result.stderr}')
    (work / 'linux' / 'main.dyn').write_text('use activity "std/os/android/activity"\n\nfn main() {\n  _ = activity.EventKey\n}\n')
    result = run(DYN, 'build', work / 'linux', '--target', 'aarch64-linux', '--output', work / 'x', check=False)
    expect(result.returncode and 'is for' in result.stdout + result.stderr, f'activity on aarch64-linux: {result.stderr}')
    # Plain Linux output has no Android note.
    plain = work / 'plain'
    run(DYN, 'build', android / 'cli', '--target', 'x86_64-linux', '--output', plain)
    expect(not elf(plain)['notes'], 'x86_64-linux: no Android note')
    # An import stub stands for any library the link cannot read.
    stubs = work / 'stubs'
    stubs.mkdir()
    (stubs / 'libdemo.so').write_text('dyn-elf-stub 1\n# demo\nsoname libdemo.so.2\ndemo_call\n')
    (work / 'stubbed').mkdir()
    (work / 'stubbed' / 'main.dyn').write_text('#file(raw)\n#file(link("demo"))\nextern fn demo "demo_call"() i32\n\nfn main() {\n  _ = demo()\n}\n')
    ENV['DYN_LIBRARY_PATH'] = str(stubs)
    run(DYN, 'build', work / 'stubbed', '--target', 'x86_64-linux', '--output', work / 'stubbed.out')
    stubbed = elf(work / 'stubbed.out')
    expect([stubbed['string'](n) for n in stubbed['dynamic'].get(1, [])] == ['libdemo.so.2'], 'stub: DT_NEEDED')
    (stubs / 'libdemo.so').write_text('dyn-elf-stub 1\ndemo_call\n')
    result = run(DYN, 'build', work / 'stubbed', '--target', 'x86_64-linux', '--output', work / 'stubbed.out', check=False)
    expect(result.returncode and 'a stub needs a soname line' in result.stderr, f'stub without soname: {result.stderr}')
    del ENV['DYN_LIBRARY_PATH']

    # iOS.
    for target, platform in (('aarch64-ios', 2), ('aarch64-ios-simulator', 7), ('x86_64-ios-simulator', 7),
                             ('aarch64-macos', 1)):
        for mode in ([], ['--release']):
            label = f'{target}{" release" if mode else ""}'
            exe = work / f'{target}{len(mode)}'
            run(DYN, 'build', android / 'cli', '--target', target, '--output', exe, *mode)
            image = macho(exe)
            cpu = 0x01000007 if target.startswith('x86_64') else 0x0100000c
            expect(image['magic'] == 0xfeedfacf and image['cpu'] == cpu and image['filetype'] == 2,
                   f'{label}: {"x86_64" if cpu == 0x01000007 else "arm64"} MH_EXECUTE')
            expect(image['flags'] & 0x200000, f'{label}: MH_PIE')
            build = command(image, 0x32)
            expect(build and struct.unpack_from('<III', build[0], 8) ==
                   (platform, 0x000d0000 if platform != 1 else 0x000f0000, 0x000d0000 if platform != 1 else 0x000f0000),
                   f'{label}: LC_BUILD_VERSION {build and build[0][8:20].hex()}')
            expect(command(image, 0x80000028) and command(image, 0x1d), f'{label}: LC_MAIN and LC_CODE_SIGNATURE')
            expect(b'/usr/lib/dyld' in command(image, 0xe)[0], f'{label}: dyld')
            expect([dylib_name(b) for b in command(image, 0xc)] == ['/usr/lib/libSystem.B.dylib'], f'{label}: libSystem')
            if target == 'aarch64-macos':
                continue
            library = work / f'libdyn{len(mode)}.dylib'
            (work / 'lib').mkdir(exist_ok=True)
            (work / 'lib' / 'main.dyn').write_text('#file(raw)\nexport fn add "mobile_add"(a: i32, b: i32) i32 {\n  return a + b\n}\n')
            run(DYN, 'build', work / 'lib', '--target', target, '--shared', '--output', library, *mode)
            lib = macho(library)
            expect(lib['filetype'] == 6 and command(lib, 0xd) and dylib_name(command(lib, 0xd)[0]) ==
                   f'@rpath/{library.name}', f'{label}: MH_DYLIB @rpath/{library.name}')
            expect(struct.unpack_from('<I', command(lib, 0x32)[0], 8)[0] == platform, f'{label}: dylib platform')

    # #file(target(os: ...)): one file per operating system, one for all of Darwin.
    oses = work / 'oses'
    oses.mkdir()
    (oses / 'main.dyn').write_text('use "std/console"\n\nfn main() {\n  console.println("{} {}", OsName, Family)\n}\n')
    for name in ('ios', 'macos', 'android', 'linux'):
        (oses / f'{name}.dyn').write_text(f'#file(target(os: {name}))\nconst OsName: []const u8 = "dyn-os-{name}"\n')
    (oses / 'darwin.dyn').write_text('#file(target(kernel: darwin))\nconst Family: []const u8 = "dyn-darwin"\n')
    (oses / 'other.dyn').write_text('#file(target(kernel: linux))\nconst Family: []const u8 = "dyn-linux"\n')
    for target, name, family in (('aarch64-ios', 'ios', 'darwin'), ('aarch64-ios-simulator', 'ios', 'darwin'),
                                 ('x86_64-ios-simulator', 'ios', 'darwin'),
                                 ('aarch64-macos', 'macos', 'darwin'), ('x86_64-macos', 'macos', 'darwin'),
                                 ('x86_64-android', 'android', 'linux'), ('aarch64-android', 'android', 'linux'),
                                 ('x86_64-linux', 'linux', 'linux')):
        exe = work / f'os-{target}'
        run(DYN, 'build', oses, '--target', target, '--output', exe)
        data = exe.read_bytes()
        found = [n for n in ('ios', 'macos', 'android', 'linux') if f'dyn-os-{n}'.encode() in data]
        expect(found == [name] and f'dyn-{family}'.encode() in data, f'{target}: #file(target(os)) chose {found}')
        if target in ('x86_64-android', 'x86_64-linux'):
            out = run(exe).stdout
            expect(out == f'dyn-os-{name} dyn-{family}\n', f'{target}: os run {out!r}')

    # 9. No processes on iOS.
    programs = {
        'env': 'use "std/console"\nuse process "std/process"\n\nfn main() {\n'
               '  program := process.start()\n  region {\n    home := process.environment_or("HOME", "?")\n'
               '    pipe := process.open_pipe(process.PipeOptions{}) catch { return }\n'
               '    process.close_pipe(pipe.input)\n    process.close_pipe(pipe.output)\n'
               '    console.println("{} {}", program.args.len, home)\n  }\n}\n',
        'spawn': 'use process "std/process"\n\nfn main() {\n  region {\n'
                 '    argv: [1]str = ["/bin/true"]\n'
                 '    child := process.spawn("/bin/true", argv[..], process.Options{}) catch { return }\n'
                 '    _ = process.wait(child, false) catch { return }\n  }\n}\n',
        'pty': 'use pty "std/process/pty"\n\nfn main() {\n  region {\n'
               '    argv: [1]str = ["/bin/sh"]\n'
               '    t := pty.spawn("/bin/sh", argv[..], pty.Options{}) catch { return }\n'
               '    pty.close(t)\n  }\n}\n',
        'unix': 'use unix "std/os/unix"\n\nfn main() {\n'
                '  argv: [1]str = ["/bin/true"]\n'
                '  _ = unix.spawn("/bin/true", argv[..], argv[..0], unix.StartOptions{}) catch { return }\n}\n',
    }
    for name, text in programs.items():
        (work / f'proc-{name}').mkdir()
        (work / f'proc-{name}' / 'main.dyn').write_text(text)
    errors = {'spawn': "'process.spawn' is for ", 'pty': 'std/process/pty is for ', 'unix': "'unix.spawn' is for "}
    for target in ('aarch64-ios', 'aarch64-ios-simulator', 'x86_64-ios-simulator'):
        for mode in ([], ['--release']):
            exe = work / f'proc-env-{target}{len(mode)}'
            run(DYN, 'build', work / 'proc-env', '--target', target, '--output', exe, *mode)
            expect(b'_fork\x00' not in exe.read_bytes(), f'{target}: the environment program imports fork')
        for name, message in errors.items():
            result = run(DYN, 'build', work / f'proc-{name}', '--target', target, '--output', work / 'x', check=False)
            text = result.stderr + result.stdout
            expect(result.returncode != 0 and text.count(' error: ') == 1 and message in text and
                   'aarch64-macos' in text and f'this build targets {target}' in text, f'{target} {name}: {text!r}')
    for name in ('env', 'spawn', 'pty', 'unix'):
        exe = work / f'proc-{name}-macos'
        run(DYN, 'build', work / f'proc-{name}', '--target', 'aarch64-macos', '--output', exe)
        expect(name == 'env' or b'_fork\x00' in exe.read_bytes(), f'aarch64-macos {name}: no fork import')

if failures:
    sys.exit(1)
print('PASS mobile: Android executables and JNI libraries (x86_64 run here' +
      (', aarch64 under qemu-aarch64' if QEMU else '') + (', a real JVM' if JAVA and JAVAC else '') +
      ', NativeActivity against libandroid stubs), iOS and simulator Mach-O load commands, structure only (no NDK, device or Apple SDK), #file(target(os)), no processes on iOS')
