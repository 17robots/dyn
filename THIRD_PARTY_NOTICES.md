# Third-party notices

Dyn's license does not replace third-party terms.

## Unicode data

The SDK includes its Unicode notice at `heap/unicode/LICENSE-UNICODE.txt` in
source, or `share/dyn/heap/unicode/LICENSE-UNICODE.txt` in the SDK archive.

## Ported algorithms

- `heap/fmt/shortest.dyn` and `heap/fmt/ryu_tables.dyn` port Ryu's binary64
  shortest formatting (`d2s.c`, Copyright 2018 Ulf Adams), used under the
  Boost Software License 1.0 (`heap/fmt/LICENSE-Boost-Ryu.txt`). The tables are regenerated from Ryu's formulas
  and checked against its `d2s_full_table.h`.
- `core/crypto/aesgcm` follows BearSSL's constant-time AES and GHASH
  (`aes_ct64.c`, `ghash_ctmul64.c`, Copyright (c) 2016 Thomas Pornin), used
  under the MIT License (`core/crypto/aesgcm/LICENSE-BearSSL.txt`).
- `hash.wyhash` in `core/hash` ports wyhash final version 4.3 by Wang Yi,
  released into the public domain under The Unlicense.

- `core/crypto/curve25519` and `core/crypto/ed25519` adapt the public-domain
  [TweetNaCl](https://tweetnacl.cr.yp.to/) field/Ed25519 algorithms; source references
  the 2014-04-27 implementation. X25519 uses the same field arithmetic.

## Vendored source compiled into the compiler

- `vendor/dcf/dcf.h` is the DCF C SDK from
  [17robots/dcf](https://github.com/17robots/dcf) (revision
  `5ad9ab097f73a9e886f25a4006bd084029d451e4`, DCF 0.1.0), Copyright (c) 2026
  Matthew Dray, under the MIT License (`vendor/dcf/LICENSE`). The compiler
  reads board files with it. `vendor/dcf/README.md` records the revision.

## Bundled host dependencies

Current independent SDK builds do not bundle LLVM or LLD. The compiler does not
link their libraries. Linux uses the host's glibc and dynamic loader; macOS uses
system libraries. These operating-system libraries are not bundled.

Windows packaging checks imported DLLs and records any copied toolchain
runtime dependencies, their package versions, and their licenses under
`share/dyn/licenses/`. If libiconv is copied, its matching source, patches, and
MSYS2 build recipe are included under `share/dyn/sources/`. Windows system DLLs
are supplied by the operating system.

`manifest.json` records packaged file hashes and dependency details. The
`dyn-VERSION-runtime-sources.tar.gz` asset contains the matching Dyn runtime
sources and generator tools. Older LLVM-based SDK releases retain the bundled
dependency notices and corresponding-source assets shipped with those releases.

Native providers remain separately installed and subject to their own licenses.
Provider source revisions are recorded in the repository manifests.
