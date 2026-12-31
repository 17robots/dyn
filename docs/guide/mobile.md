# Android and iOS

Dyn builds for Android and iOS, both experimental. Nothing here needs the
Android NDK or an Apple SDK: Dyn's own linkers write the files. What runs
where is listed under [Evidence](#evidence).

## Android

`--target aarch64-android` (phones and tablets) and `--target
x86_64-android` (the emulator) are the Linux targets with Android's
conventions. Dyn links no C library on Linux, and Android's kernel is
Linux, so a Dyn program makes the same system calls there. bionic, Android's
C library, is what the processes a shared library is loaded into use;
`#file(target(libc: bionic))` selects code for Android, and `std/os/android/jni`
is such a module.

A command-line program is a static executable with no interpreter, like a
static busybox, so it runs from `adb shell`:

```sh
dyn build tool --target aarch64-android --output tool
adb push tool /data/local/tmp/ && adb shell /data/local/tmp/tool
```

`--shared` builds a library an app loads with `System.loadLibrary`. It
has a `DT_SONAME` (the file name), no `DT_NEEDED` (it uses no other
library), no text relocations, `DT_HASH`, a non-executable stack, only the
relocations bionic applies, and on aarch64 64 KiB-aligned segments, which
devices with 16 KiB pages need. Put it in the app's `jniLibs/arm64-v8a`
(`x86_64` for the emulator) as `libNAME.so`. Its native methods are
`export fn`s with their JNI names:

```dyn
use jni "std/os/android/jni"
use fmt "core/fmt"

export fn load "JNI_OnLoad"(vm: rawptr, reserved: rawptr) i32 {
  return jni.Version16
}

export fn add "Java_com_example_Native_add"(env: jni.Env, class: jni.Object, a: i32, b: i32) i32 {
  return a + b
}

export fn greet "Java_com_example_Native_greet"(env: jni.Env, class: jni.Object, name: jni.Object) jni.Object {
  storage: [128]u8
  text := jni.string_bytes(env, name, storage[..]) catch { return jni.Object{} }
  line_storage: [256]u8
  line := fmt.buffer(line_storage[..])
  fmt.print(&line, "hello {}", text)
  return jni.new_string(env, fmt.bytes(&line)) catch { return jni.Object{} }
}
```

`std/os/android/jni` calls the `JNIEnv` function table by the slots
`jni.h` gives: `version`, `new_string`, `string_bytes`, `find_class`,
`delete_local` and `exception_pending`. Strings cross as modified UTF-8 in
buffers the caller gives, so it allocates nothing. `Env` is valid on its
thread for the one call; `Object` references are local references, valid
until the method returns.

Every Android executable and library carries `.note.android.ident` (a
`PT_NOTE` with owner `Android`, type 1 and API level 21, Android 5.0, the
first with 64-bit ABIs), the note the NDK's startup objects add and tools
read to tell Android binaries apart.

A whole app can be native: an activity that is
`android.app.NativeActivity`, with `android.app.lib_name` naming the
library, loads it and calls its `ANativeActivity_onCreate` on the app's
main thread. `std/os/android/activity` has the activity, its callbacks,
the window buffer and the `libandroid.so` and `liblog.so` functions a
NativeActivity calls (windows, input queues, the looper, logcat):

```dyn
use activity "std/os/android/activity"
use c "core/c"

export fn create "ANativeActivity_onCreate"(a: *activity.Activity, saved: rawptr, size: usize) {
  a.callbacks.on_native_window_created = draw
  a.callbacks.on_input_queue_created = attach
}

fn draw(a: *activity.Activity, window: rawptr) {
  _ = activity.set_buffers_geometry(window, 0, 0, activity.FormatRgba8888)
  buffer: activity.WindowBuffer
  if activity.lock(window, &buffer, nil) != 0 { return }
  pixels := c.array_mut(#cast(*u32, buffer.bits), #cast(usize, buffer.height * buffer.stride))
  for *pixel in pixels {
    pixel.* = 0xff808000
  }
  _ = activity.unlock_and_post(window)
}
```

The callbacks all run on the main thread, so the app needs no thread of
its own: it draws in the window callbacks and attaches its input queue to
the main thread's looper (`attach_looper` with `looper_for_thread()`),
whose callback reads the events. `tests/android/activity` is a complete
one. The module's `#file(link("android"))` and `#file(link("log"))` link against
import stubs that come with Dyn (`lib/dyn/android/libandroid.so` and
`liblog.so`, text files that list each library's functions), so no NDK is
needed: the library's `DT_NEEDED` names both and the device's libraries
provide the code. For another system library, point `DYN_LIBRARY_PATH` at
the NDK's stub libraries (`sysroot/usr/lib/aarch64-linux-android/21`); a
host's own libraries are never used for an Android link.

Dyn's runtime in a library uses raw system calls; a panic ends the whole
app process, as an uncaught native crash would.

Every app process runs under bionic's app seccomp filter, which kills the
process (`SIGSYS`) at a system call outside it. The runtime and the
standard library make only calls inside it on both architectures: on
x86_64 too, `dup2` and `epoll_wait` are made as `dup3` and `epoll_pwait`,
as bionic makes them. `fs.Root` uses `openat2` only on `#file(target(os: linux))` and
falls back to portable directory checks on Android so `openat2` is never called
under the filter. `tools/android-seccomp.tsv`
lists the filter's calls (from AOSP's bionic), and
`tests/android-seccomp.py` checks every call the runtime and std can make
against it and runs a program that uses files, sockets, threads, an event
queue, a fiber and a child process under such a filter.

## iOS

`--target aarch64-ios` (devices), `--target aarch64-ios-simulator` (the
simulator on Apple silicon) and `--target x86_64-ios-simulator` (the
simulator on Intel Macs) are the macOS targets' code and runtime,
linked against libSystem as on macOS, in a Mach-O whose `LC_BUILD_VERSION`
says iOS (platform 2) or the iOS simulator (7), minimum iOS 13.0.
Executables are position-independent with `LC_MAIN`, dyld and an ad-hoc
code signature; `--shared` builds a dylib named `@rpath/FILE`, the name an
app's embedded `Frameworks` directory resolves.

```sh
dyn build tool --target aarch64-ios-simulator --output tool
xcrun simctl spawn booted ./tool          # a plain executable in the simulator
dyn build core --target aarch64-ios --shared --output libcore.dylib
```

A device runs only code signed with a real identity: sign the dylib (or
the app that embeds it) with `codesign` or Xcode. An app's UI is UIKit or
SwiftUI in Swift or Objective-C, which calls the dylib's `export fn`s
through a C header; Dyn has no Objective-C runtime binding. Both are
`kernel: darwin`, `libc: system`, so the standard library's Darwin files
serve iOS as they serve macOS; `#file(target(os: ios))` selects a file for iOS
only (devices and the simulator) and `#file(target(os: macos))` one for macOS
only. On Android, `#file(target(os: android))` is the same as `libc: bionic`.

An iOS app's sandbox starts no processes, so iOS has `processes: no`:
`process.spawn`, `capture`, `wait` and the other child-process parts of
`std/process`, `std/process/pty` and `std/os/unix`'s `spawn` are build
errors there, naming the targets that have them, and an iOS binary
imports no `fork`. The environment, the arguments (`process.start`,
`process.environment`) and pipes work as on macOS.

## Evidence

`tests/mobile.py` builds every target in debug and release:

- Android command-line programs run here: x86_64 natively, aarch64 under
  `qemu-aarch64` (user mode). Both are static, so no bionic is needed.
- The JNI library's dynamic section, symbols, relocations and segments
  are checked in the file, and every Android output's
  `.note.android.ident`. `tests/android/loader`, a small ELF loader in
  Dyn, maps the library, applies its relocations and calls `JNI_OnLoad`
  and both methods with a fake `JNIEnv`, on x86_64 and on aarch64 under
  `qemu-aarch64`; with a JDK the x86_64 library also runs in a real JVM
  (`System.load`), whose JNI is the interface ART implements.
- The NativeActivity library's `DT_NEEDED` and relocations are checked, and
  the loader calls its `ANativeActivity_onCreate` and callbacks against
  fake `libandroid.so` and `liblog.so` functions (a 3x2 window, one touch),
  on x86_64 and on aarch64 under `qemu-aarch64`.
- Every system call the runtime and std make on Android is inside bionic's
  app seccomp filter (listed per architecture), and an x86_64 program
  using files, sockets, threads, `std/event`, a fiber and a child process
  runs under a seccomp filter built from it (`tests/android-seccomp.py`).
- iOS: the Mach-O header, `LC_BUILD_VERSION`, `LC_MAIN`, dyld, libSystem,
  the code signature and the dylib's `LC_ID_DYLIB` are checked in the
  files. For the simulators (`tests/ios-simulator-macho.py`) the check is
  exhaustive: only load commands a simulator executable may carry (no
  `LC_VERSION_MIN_*`, `LC_UNIXTHREAD` or encryption info), one
  `LC_BUILD_VERSION` with platform 7, minimum 13.0 and an SDK no older,
  `__PAGEZERO`, `__TEXT` and `__LINKEDIT` where dyld expects them, no
  segment both writable and executable, and every bound import in the
  symbol table and in `runtime/libSystem.tbd`'s simulator exports. The
  simulator's own libSystem export list ships only in Xcode's
  iPhoneSimulator SDK, so the imports are checked against the MacOSX SDK's
  `libSystem.tbd` that Zig bundles instead (the same POSIX, pthread,
  libdispatch and `os_sync` symbols), when Zig is installed;
  `DYN_SIMULATOR_TBD` names the simulator's own `.tbd` where one is at
  hand.

Not verified: an Android device or emulator (no adb, no NDK), Android's
own dynamic loader and ART, a NativeActivity in a real app (an APK needs
the SDK's packaging and signing tools, which Dyn does not provide), an iOS device or simulator, and Apple's dyld
and code-signing checks.
