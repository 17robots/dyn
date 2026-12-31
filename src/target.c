#include "dyn.h"
#include <stdint.h>
#include <string.h>

static const DynTarget targets[] = {
    {"wasm32-wasi", "wasm32-unknown-wasi", NULL, "wasm32", "wasi",
     "wasm", "none", "little", "32", true, false, false, false},
    {"wasm32-browser", "wasm32-unknown-unknown", NULL, "wasm32", "browser",
     "wasm", "none", "little", "32", true, false, false, false},
    {"x86_64-linux", "x86_64-unknown-linux-gnu", "/lib64/ld-linux-x86-64.so.2",
     "x86_64", "linux", "sysv", "none", "little", "64", true, false, false, false},
    {"aarch64-linux", "aarch64-unknown-linux-gnu", "/lib/ld-linux-aarch64.so.1",
     "aarch64", "linux", "sysv", "none", "little", "64", true, false, false, false},
    {"riscv64-linux", "riscv64-unknown-linux-gnu", "/lib/ld-linux-riscv64-lp64d.so.1",
     "riscv64", "linux", "lp64d", "none", "little", "64", true, false, false, false},
    /* Bare metal, x86-64 ring 0: no start runtime and no built-in board (a
       board file gives the layout and hooks), no FP or SIMD registers. */
    {"x86_64-none", "x86_64-unknown-none-elf", NULL, "x86_64", "none", "sysv",
     "none", "little", "64", true, false, false, false},
    /* Bare metal, AArch64 EL1: the QEMU virt board, no operating system. */
    {"aarch64-none", "aarch64-unknown-none-elf", NULL, "aarch64", "none", "sysv",
     "none", "little", "64", true, false, false, false},
    /* Bare metal: the QEMU virt board, machine mode, no operating system. */
    {"riscv64-none", "riscv64-unknown-none-elf", NULL, "riscv64", "none", "lp64d",
     "none", "little", "64", true, false, false, false},
    /* Bare metal, 32-bit: the QEMU virt board with RV32GC, machine mode. */
    {"riscv32-none", "riscv32-unknown-none-elf", NULL, "riscv32", "none", "ilp32d",
     "none", "little", "32", true, false, false, false},
    {"riscv32-none-soft", "riscv32-unknown-none-elf", NULL, "riscv32", "none", "ilp32",
     "none", "little", "32", true, false, false, false},
    /* Bare metal, 32-bit Arm: the QEMU mps2-an500 board, Cortex-M7 with a
       double-precision FPU. */
    {"thumbv7em-none", "thumbv7em-none-eabihf", NULL, "thumbv7em", "none", "aapcs",
     "none", "little", "32", true, false, false, false},
    {"thumbv7em-none-soft", "thumbv7em-none-eabi", NULL, "thumbv7em", "none", "aapcs-soft",
     "none", "little", "32", true, false, false, false},
    /* NUCLEO-H753ZI: Cortex-M7, flash boot, AXI SRAM data and DTCM stack. */
    {"thumbv7em-none-nucleo-h753zi", "thumbv7em-none-eabihf", NULL, "thumbv7em", "none", "aapcs",
     "none", "little", "32", true, false, false, false},
    /* Android: the Linux kernel's system calls, as on the Linux targets
       (Dyn links no libc); bionic is the libc of the processes a shared
       library is loaded into, and #target(libc: bionic) selects Android
       code. x86_64 is for the emulator. */
    {"aarch64-android", "aarch64-linux-android", "/system/bin/linker64", "aarch64", "linux", "sysv",
     "bionic", "little", "64", true, false, false, false},
    {"x86_64-android", "x86_64-linux-android", "/system/bin/linker64", "x86_64", "linux", "sysv",
     "bionic", "little", "64", true, false, false, false},
    /* iOS devices and the simulators: Darwin and libSystem,
       as on macOS, in a Mach-O whose LC_BUILD_VERSION names the platform. */
    {"aarch64-ios", "arm64-apple-ios", NULL, "aarch64", "darwin", "aapcs",
     "system", "little", "64", true, false, false, false},
    {"aarch64-ios-simulator", "arm64-apple-ios-simulator", NULL, "aarch64", "darwin", "aapcs",
     "system", "little", "64", true, false, false, false},
    /* The iOS simulator on Intel Macs: the x86_64 macOS code and runtime. */
    {"x86_64-ios-simulator", "x86_64-apple-ios-simulator", NULL, "x86_64", "darwin", "sysv",
     "system", "little", "64", true, false, false, false},
    {"x86_64-macos", "x86_64-apple-macosx", NULL, "x86_64", "darwin", "sysv",
     "system", "little", "64", true, false, false, false},
    {"aarch64-macos", "arm64-apple-macosx", NULL, "aarch64", "darwin", "aapcs",
     "system", "little", "64", true, false, false, false},
    {"aarch64-windows", "aarch64-pc-windows-msvc", NULL, "aarch64", "windows",
     "aapcs", "system", "little", "64", true, false, false, false},
    {"x86_64-windows", "x86_64-pc-windows-msvc", NULL, "x86_64", "windows",
     "win64", "system", "little", "64", true, false, false, false}};

const DynTarget *dyn_target_find(const char *name) {
  for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i)
    if (!strcmp(name, targets[i].name))
      return &targets[i];
  return NULL;
}

const DynTarget *dyn_target_at(size_t index) {
  return index < sizeof(targets) / sizeof(targets[0]) ? &targets[index] : NULL;
}

const char *dyn_target_property(const DynTarget *target, const char *key) {
  if (!strcmp(key, "arch"))
    return target->arch;
  if (!strcmp(key, "kernel"))
    return target->kernel;
  if (!strcmp(key, "abi"))
    return target->abi;
  if (!strcmp(key, "libc"))
    return target->libc;
  if (!strcmp(key, "endian"))
    return target->endian;
  if (!strcmp(key, "pointer_bits"))
    return target->pointer_bits;
  /* Floating point in software: the soft-float ABIs, whose code calls the
     dyn_soft_* helpers. Everything else has a hardware FPU. */
  if (!strcmp(key, "float"))
    return target->no_float ? "none" : !strcmp(target->abi, "ilp32") || !strcmp(target->abi, "aapcs-soft") ? "soft" : "hard";
  /* Linux and macOS share POSIX code: one #target(family: unix) file serves
     both. Every other kernel is its own family. */
  if (!strcmp(key, "family"))
    return !strcmp(target->kernel, "linux") || !strcmp(target->kernel, "darwin") ? "unix" : target->kernel;
  /* The CPU mode code runs in: user on hosted targets; bare-metal RISC-V
     and Thumb machine (M-mode, handler/thread mode) unless the board says
     supervisor; x86_64-none ring 0 and aarch64-none EL1, both supervisor. */
  if (!strcmp(key, "privilege"))
    return strcmp(target->kernel, "none") ? "user"
           : target->supervisor || !strcmp(target->arch, "x86_64") || !strcmp(target->arch, "aarch64") ? "supervisor"
                                                                                                         : "machine";
  /* The operating system: the kernel's name, except that Darwin is macos or
     ios (devices and the simulator) and Linux with bionic is android. Code
     shared by macOS and iOS stays kernel: darwin. */
  if (!strcmp(key, "os")) {
    if (!strcmp(target->kernel, "darwin"))
      return strstr(target->name, "-ios") ? "ios" : "macos";
    if (!strcmp(target->kernel, "linux") && !strcmp(target->libc, "bionic"))
      return "android";
    return target->kernel;
  }
  /* Starting other processes (std/process spawn, std/os/unix): every
     hosted target but iOS, whose app sandbox has none, and the
     browser and WASI. */
  if (!strcmp(key, "processes"))
    return !strcmp(target->kernel, "linux") || !strcmp(target->kernel, "windows") ||
                   (!strcmp(target->kernel, "darwin") && !strstr(target->name, "-ios"))
               ? "yes"
               : "no";
  /* Standard input, output and error: every target but the browser. */
  if (!strcmp(key, "streams"))
    return strcmp(target->kernel, "browser") ? "yes" : "no";
  /* Runtime data-race detector (`--race`). */
  if (!strcmp(key, "race"))
    return target->race ? "yes" : "no";
  return NULL;
}

unsigned dyn_target_pointer_bytes(const DynTarget *target) {
  return !strcmp(target->pointer_bits, "32") ? 4 : 8;
}
