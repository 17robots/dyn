# Releasing

Pushing a `v*` tag publishes a release. Everything before the tag is ordinary
review; the tag is the only step that ships.

## Steps

1. Rename the changelog's `## Unreleased` section to the version, for example
   `## 0.1.0-preview.21`, and merge that change. Breaking releases also add a
   guide under `docs/migrations/` and link it from the changelog.
2. Refresh the Book and generated docs (`just sync-book`, check `just book-drift`,
   update chapters for any new language/std surface or run `just release-book`,
   then `python3 tools/book-drift.py --update` and `just book-check`), and
   rebuild the compiler if `src/guide.inc` changed.
3. Tag the merged commit on `main` with `v<version>` and push the tag.
4. `.github/workflows/release.yml` runs and publishes only when every job passes:
   - `linux`: the C compiler suite, sanitizers and the relocated SDK
     (`c-compiler.yml`);
   - `native`: runtime and std tests on native Linux AArch64, macOS and Windows
     runners (`native-targets.yml`);
   - `compiler-hosts`: the compiler built and tested on macOS and Windows hosts
     (`compiler-hosts.yml`);
   - `vendors`: vendor bindings against native libraries (`vendor-native.yml`);
   - `book`: Book samples, verified outputs, generated reference, drift check
     and HTML site (`book.yml`; publishes GitHub Pages once the release is live);
   - `bundle`: `tools/prepare-release.py` checks every job's evidence and
     checksums, assembles the archives and creates the GitHub release.
5. Point the README and `mise.example.toml` at the new version and its
   checksums, then update `dyn-editors` (`scripts/update-release.py <version>`)
   and downstream projects.

Running the workflow by hand (`workflow_dispatch`) validates a version without
publishing.

## Checking locally

| Command | Checks |
| --- | --- |
| `just test` | Smoke programs and the full regression suite (`tests/run.py`) |
| `just release-check` | The standalone release gate and a relocated SDK package |
| `just bench-scale` | Compile-speed floors and linear growth on generated programs |
| `just test-vendors` | Vendor ABI bindings and the Tree-sitter provider binding |
| `just artifact dyn-sanitize` | A compiler built with ASan and UBSan; run tests with `DYN=build/dyn-sanitize` |

Tests never see your desktop display. `tests/private_display.py` removes
`DISPLAY`, `WAYLAND_DISPLAY`, `WAYLAND_SOCKET` and `NIRI_SOCKET` before a test
starts, so window, clipboard and Wine checks print SKIP instead of opening
windows on your session. Test windows and Wine clipboard traffic on a live
Wayland session have crashed `xwayland-satellite` and closed every X
application with it. To run those checks, start private servers (for example
Xvfb and `weston --backend=headless`), point the variables at them and set
`DYN_TEST_DISPLAY=private`. `tests/window-clipboard-large.py` starts its own
Xvfb when one is installed.

Syntax changes land in the compiler's parser and in `tree-sitter-dyn` (editor
highlighting) together. `grammar.lock.json` pins only the grammar that
`just test-vendors` parses with to qualify the `vendor/tree_sitter` binding;
`tools/fetch-grammar.py` fetches it.

## Support scope

| Surface | Status |
| --- | --- |
| Compiler host | Linux x86-64; macOS and Windows hosts are built and tested in CI |
| Linux x86-64 output | Primary target |
| Linux AArch64, macOS AArch64, Windows x86-64 output | Run on native CI runners (`native-targets.yml`): runtime, panic and C ABI probes and the value corpus compared with x86-64 Linux; on every pull request (macOS AArch64 on `main`) and every release |
| `aarch64-windows`, `x86_64-macos` output | Experimental; the same probes run on native CI runners (Windows ARM64 on every pull request, Intel macOS on `main` and releases), plus SSA release builds on Windows ARM64. Fibers on Windows ARM64 run here only in a unit harness under `qemu-aarch64` (`tests/windows-arm64-fibers.py`) |
| `riscv64-linux` output | Experimental; runs under `qemu-riscv64` in the suite and in a CI job, not on hardware |
| `wasm32-browser`, `wasm32-wasi` | Experimental; run under Node (and the browser app checks under Firefox when installed) |
| `riscv64-none` (bare metal, QEMU virt board; machine mode, or supervisor mode under OpenSBI) | Experimental; run under `qemu-system-riscv64` when installed, as an ELF and as a position-independent Linux RISC-V Image that the start runtime relocates (also loaded away from its link address). See [bare metal](../guide/bare-metal.md) |
| `riscv32-none`, `riscv32-none-soft` (bare metal, QEMU virt board, RV32GC; soft float RV32IMAC) | Experimental; run under `qemu-system-riscv32` when installed. `tools/backend/bare-differential.py` compares the value corpus with x86-64 Linux |
| `thumbv7em-none`, `thumbv7em-none-soft` (bare metal, QEMU mps2-an500 board, Cortex-M7) | Experimental; run under `qemu-system-arm` when installed. `tools/backend/bare-differential.py --target thumbv7em-none` compares the value corpus with x86-64 Linux |
| `thumbv7em-none-nucleo-h753zi` (NUCLEO-H753ZI flash profile) | Experimental; the flash and RAM layout and vectors are checked, and startup runs under Unicorn when the module is installed; not run on the board |
| `aarch64-none` (bare metal, QEMU virt board, EL1; UEFI applications) | Experimental; run under `qemu-system-aarch64` when found (`tests/qemu_find.py`), as an ELF, as a relocatable Linux arm64 Image (also loaded away from its link address) and as an EFI application under EDK2's firmware. See [bare metal](../guide/bare-metal.md#aarch64-none) |
| `x86_64-none` (UEFI applications; kernels with runtime `"none"`, such as Limine's) | Experimental; EFI applications on the UEFI start runtime and with runtime `"none"` run under QEMU with OVMF when installed; `tests/limine` boots under Limine when installed |
| `aarch64-android`, `x86_64-android` | Experimental; executables run here (aarch64 under `qemu-aarch64`); JNI and NativeActivity libraries run in a test loader with fake system libraries, not on a device. See [mobile](../guide/mobile.md) |
| `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator` | Experimental; the Mach-O files are checked, not run on a device or simulator. The simulator executables' load commands, platform, segments and imports are checked in full (`tests/ios-simulator-macho.py`); their imports against the MacOSX SDK's libSystem export list, since the simulator SDK's is not available offline |
| Vendor packages | Optional; full matrix qualified on Linux x86-64, with `vendor/tree_sitter` and `vendor/openssl/{tls,crypto}` also qualified on native macOS ARM64 and Windows x64 CI hosts |
| Crypto and TLS | Pure-Dyn `core/crypto` and `std/net/tls`: known-answer, constant-time, Wycheproof/adversarial, fuzz, and OpenSSL interop tests; **no independent audit**. Use `vendor/openssl/tls` (canonical `std/net/tls.Dialer` for `std/net/http`, `std/db/postgres`, `std/db/redis`; plus `vendor/openssl/http` for evented HTTP/2 & HTTP/3) and `vendor/openssl/crypto` for audited OpenSSL 3 on Linux, macOS, and Windows |
| SDK scope | See [stdlib scope audit](stdlib-scope-audit.md) for Tier 1/2/3 package boundaries |

Dyn is pre-1.0. See [stability](../guide/stability.md) for what may change
between releases.
