# DCF C SDK

`dcf.h` is the single-file DCF 0.2 reader and schema checker from
[17robots/dcf](https://github.com/17robots/dcf), used unmodified. The compiler
reads board files (`dyn build --board FILE.dcf`, see
`docs/guide/bare-metal.md`) with it and checks them against
`boards/board.schema.dcf` with `dcf_resolve`; `dyn get` reads `dyn.dcf` and
`dyn.lock` with it against `docs/guide/dyn.schema.dcf` and
`docs/guide/dyn.lock.schema.dcf` (see `docs/guide/packages.md`).

| | |
| --- | --- |
| Upstream | https://github.com/17robots/dcf |
| Revision | `306337faf09525a7d0c8c2f1fc606ad53a097df3` |
| Version | 0.2.0 (`DCF_VERSION`) |
| File | `c/dcf.h` |
| License | MIT (`LICENSE`, also at the end of `dcf.h`) |

To update, copy `c/dcf.h` and `LICENSE` from a new upstream revision and
change the revision above.
