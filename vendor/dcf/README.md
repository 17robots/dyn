# DCF C SDK

`dcf.h` is the single-file DCF 0.3 reader and schema checker from
[17robots/dcf](https://github.com/17robots/dcf), used unmodified. The compiler
reads board files (`dyn build --board FILE.dcf`, see
`docs/guide/bare-metal.md`) with it and checks them against
`boards/board.schema.dcf` with `dcf_resolve`; `dyn get` reads `dyn.dcf` and
`dyn.lock` with it against `docs/guide/dyn.schema.dcf` and
`docs/guide/dyn.lock.schema.dcf` (see `docs/guide/packages.md`).

| | |
| --- | --- |
| Upstream | https://github.com/17robots/dcf |
| Revision | `2d2d42da170bc7325835778bfbaaa35d14c35ce2` |
| Version | 0.3.0 (`DCF_VERSION`) |
| File | `c/dcf.h` |
| License | MIT (`LICENSE`, also at the end of `dcf.h`) |

To update, copy `c/dcf.h` and `LICENSE` from a new upstream revision and
change the revision above.
