# DCF C SDK

`dcf.h` is the single-file DCF 0.1 reader and schema checker from
[17robots/dcf](https://github.com/17robots/dcf), used unmodified. The compiler
reads board files (`dyn build --board FILE.dcf`, see
`docs/guide/bare-metal.md`) with it and checks them against
`boards/board.schema.dcf` with `dcf_resolve`.

| | |
| --- | --- |
| Upstream | https://github.com/17robots/dcf |
| Revision | `5ad9ab097f73a9e886f25a4006bd084029d451e4` |
| Version | 0.1.0 (`DCF_VERSION`) |
| File | `c/dcf.h` |
| License | MIT (`LICENSE`, also at the end of `dcf.h`) |

To update, copy `c/dcf.h` and `LICENSE` from a new upstream revision and
change the revision above.
