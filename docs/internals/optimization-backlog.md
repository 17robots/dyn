# Post-Stage 10 Compiler Optimization Backlog

Status: Reference backlog of deferred compiler optimization ideas recorded after Stage 10 (`ppwnozkr`).

## Guiding Policy

**Do not implement items from this list speculatively.** After Stages 1–10 and the WebAssembly SSA backend, the compiler already meets its native, WebAssembly, and compile-speed targets:

- **Native portable x86-64 (strict IEEE-754 default `--fp-contract=off`):** `0.562×` geomean vs Clang `-O3`, `0.660×` vs GCC `-O3`, with AArch64 NEON (3,372/3,372 differential cases) and RV64 parity.
- **WebAssembly (`--release` SSA backend):** matches Clang `-O3 --target=wasm32`, `3.7–4.8×` faster than the legacy tree emitter.
- **Compile speed:** 56k LOC cold release build in `83 ms` (~677k LOC/s release, 2.6M LOC/s check).

Only pick up an item below when a real Dyn workload's profile shows a clear bottleneck that justifies the added compiler complexity.

---

## 1. Loops & Auto-Vectorization

- **Outer-loop vectorization & cache tiling** (`src/backend/ssa_loop.c`)
  - Vectorize outer loops when inner loops have short or non-contiguous trips, and add cache blocking/tiling for large matrix/stencil nests beyond `ssa_interchange_axpy`.
  - *Trigger:* Scientific, ML, or image-processing kernels bottlenecked on L1/L2 cache misses.
- **Wider SLP (256/512-bit) & horizontal reduction trees** (`src/backend/ssa_loop.c`, `src/backend/ssa_simd_emit.c`)
  - Extend the 128-bit SLP vectorizer to 256-bit (AVX2) / 512-bit (AVX-512) straight-line trees and horizontal reductions (4/8-wide dot products, AoS-to-SoA shuffles).
  - *Trigger:* Dense math, physics, or shader-like code with 8-wide straight-line expressions.
- **Strided / gather-scatter, widening/narrowing, & scan `ssa_vloops`** (`src/backend/ssa_loop.c`)
  - Support non-unit-stride access (`vpgatherdd`, NEON `ld2`/`ld3`/`ld4`), mixed-width widening (`u8 → u32`, `i16 → i32`), and prefix-sum/scan recurrences.
  - *Trigger:* Image/audio/codec pipelines (RGBA pixel loops, SIMD UTF-8/Base64).
- **Loop unswitching & bit/byte idiom recognition** (`src/backend/ssa_loop.c`, `src/backend/ssa_opt.c`)
  - Hoist loop-invariant branches out of inner loops (cloning true/false loops) and recognize tight byte/bit-array idioms (`memchr`, `memcmp`, bit-sieve patterns — also closes the remaining ~12% gap on `sieve` vs GCC `-O3`).
  - *Trigger:* Hot loops with invariant mode/config flags or tight bitset/byte scanning.

---

## 2. Register Allocation, Scheduling & Code Layout

- **Global graph-coloring / SSA-based register allocation with coalescing** (`src/backend/ssa_regalloc.c`)
  - Augment or replace linear scan + live-range splitting with interference-graph coloring / iterated register coalescing and loop-depth-weighted spill costs.
  - *Trigger:* Register-heavy inner loops (crypto, interpreters, parsers) showing hot spill reloads in disassembly.
- **Local instruction scheduling** (`src/backend/ssa_emit_x86.c`, `src/backend/ssa_a64.c`, `src/backend/ssa_rv64.c`)
  - Basic-block list scheduling to hide load-use and FP/multiply latency, primarily benefiting in-order ARM and RISC-V cores.
  - *Trigger:* Pipeline stalls on in-order embedded AArch64 or RV64 hardware.
- **Profile-Guided Optimization (PGO) & `.text.unlikely` cold splitting** (`src/backend/ssa_emit_x86.c`, `src/backend/ssa_driver.c`)
  - Feed real edge/block profiles into `ssa_cold_layout`, inlining budgets, and cold-section splitting.
  - *Trigger:* Large long-running binaries (e.g., servers or a self-hosted compiler) showing I-cache / iTLB misses.

---

## 3. Interprocedural & Link-Time Optimizations

- **Cost-model cross-module inlining & IPA escape promotion** (`src/backend/ssa_ipa.c`, `src/native_opt.c`)
  - Broader call-site specialization on non-constant shape/alignment predicates and interprocedural escape analysis to promote short-lived heap/region allocations to the stack.
  - *Trigger:* Abstraction-heavy workloads with small cross-module wrappers or callback pipelines.
- **Identical Code Folding (ICF) in the built-in linker**
  - Deduplicate identical monomorphized generic instantiations (especially `array<T>` / `map<K, V>` over pointer-sized types) to shrink binary size and improve I-cache density.
  - *Trigger:* Large generic-heavy native or WebAssembly binaries where code size matters.

---

## 4. Target-Specific Backends

- **RISC-V Vector Extension (`RVV 1.0`)** (`src/backend/ssa_rv64.c`)
  - Lower `ssa_vloops` and `SO_FILLMEM` to length-agnostic `vsetvli` RVV instructions.
  - *Trigger:* Shipping performance-critical workloads on RVV-capable hardware.
- **AArch64 SVE/SVE2 & ARMv8.1+ LSE atomics** (`src/backend/ssa_a64.c`)
  - Wider-than-128-bit vector codegen and single-instruction LSE atomics (`ldadd`, `cas`).
  - *Trigger:* High-concurrency ARM server workloads (Graviton3/4, Apple Silicon).
- **AVX-512 opmask tail loops & BMI2** (`src/backend/ssa_emit_x86.c`, `src/backend/ssa_simd_emit.c`)
  - Use AVX-512 `k1`–`k7` opmasks to eliminate scalar epilogue loops on short-trip `ssa_vloops`, plus BMI2 (`shlx`/`mulx`/`pext`) on newer x86-64 CPUs.
  - *Trigger:* Short-trip-count vector loops on AVX-512 targets.

---

## 5. WebAssembly Backend

- **Wasm Tail-Call Proposal (`return_call` / `return_call_indirect`)** (`src/backend/ssa_wasm.c`, `src/codegen_wasm.c`)
  - Emit native Wasm tail calls for sibling tail calls once universally supported across target browsers, runtimes, and `wasm-tools`.
  - *Trigger:* Deeply recursive Wasm code or bytecode/state-machine interpreters.
- **Wasm Relaxed SIMD & Memory64** (`src/backend/ssa_wasm.c`, `src/codegen_wasm.c`)
  - Opt-in `--wasm-relaxed-simd` (fused `f32x4.relaxed_madd` under `--fp-contract=fast`) and `memory64` for >4 GiB linear memory.
  - *Trigger:* Browser ML/graphics kernels or large server-side Wasm workloads.
- **Wasm code-size pass** (`src/backend/ssa_wasm.c`)
  - Sort hot locals into indices `0..127` (1-byte LEB128), expand cross-block `local.tee` / stackification, and tighten dead-function GC.
  - *Trigger:* Download-size-sensitive browser applications.

---

## 6. Compile-Time Scaling & Self-Hosting

- **Parallel per-function SSA backend** (`src/backend/ssa_driver.c`)
  - Worker-thread pool for independent function optimization and codegen during `--release` builds.
  - *Trigger:* Codebases >200k LOC where current ~677k LOC/s single-threaded release builds become noticeable.
- **Self-host readiness gate** ([`selfhost-bootstrap.md`](selfhost-bootstrap.md))
  - Complete **2 consecutive previews with zero breaking syntax, semantic, or ABI changes** before starting the pure-Dyn self-hosted compiler port.
