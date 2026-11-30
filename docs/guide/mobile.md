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
`#target(libc: bionic)` selects code for Android, and `std/os/android/jni`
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
use fmt "heap/fmt"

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
  buffer: [260]u8
  return jni.new_string(env, fmt.bytes(&line), buffer[..]) catch { return jni.Object{} }
}
```

`std/os/android/jni` calls the `JNIEnv` function table by the slots
`jni.h` gives: `version`, `new_string`, `string_bytes`, `find_class`,
`delete_local` and `exception_pending`. Strings cross as modified UTF-8 in
buffers the caller gives, so it allocates nothing. `Env` is valid on its
thread for the one call; `Object` references are local references, valid
until the method returns.

A `NativeActivity` needs `ANativeActivity_onCreate` and the
`libandroid.so` and `liblog.so` functions it calls; Dyn cannot link
against those without the NDK's stub libraries, so the JNI entry is the
supported way in. Dyn's runtime in a library uses raw system calls; a panic
ends the whole app process, as an uncaught native crash would.

## iOS

`--target aarch64-ios` (devices) and `--target aarch64-ios-simulator` (the
simulator on Apple silicon) are the macOS target's code and runtime,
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
serve iOS as they serve macOS; `#target(os: ios)` selects a file for iOS
only (devices and the simulator) and `#target(os: macos)` one for macOS
only. On Android, `#target(os: android)` is the same as `libc: bionic`.

## Evidence

`tests/mobile.py` builds every target in debug and release:

- Android command-line programs run here: x86_64 natively, aarch64 under
  `qemu-aarch64` (user mode). Both are static, so no bionic is needed.
- The JNI library's dynamic section, symbols, relocations and segments
  are checked in the file. `tests/android/loader`, a small ELF loader in
  Dyn, maps the library, applies its relocations and calls `JNI_OnLoad`
  and both methods with a fake `JNIEnv`, on x86_64 and on aarch64 under
  `qemu-aarch64`; with a JDK the x86_64 library also runs in a real JVM
  (`System.load`), whose JNI is the interface ART implements.
- iOS: the Mach-O header, `LC_BUILD_VERSION`, `LC_MAIN`, dyld, libSystem,
  the code signature and the dylib's `LC_ID_DYLIB` are checked in the
  files.

Not verified: an Android device or emulator (no adb, no NDK), Android's
own dynamic loader and ART, an iOS device or simulator, and Apple's dyld
and code-signing checks.
