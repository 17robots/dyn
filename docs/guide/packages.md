# Packages

`dyn get` fetches a project's dependencies, pins each one to the exact bytes it
fetched, and copies them into the project, where they are imported like any
other directory. There are no version ranges and no solver: a dependency is a
git revision or an archive, and the lock file holds what that resolved to.

## The manifest: dyn.dcf

`dyn.dcf` sits in the project directory, beside `main.dyn` (or beside a
script). It is [DCF](https://github.com/17robots/dcf):

```dcf
dependencies {
  dynjson { git = "https://github.com/someone/dynjson", rev = v1.2.0 }
  tables { git = ../tables }
  shout {
    archive = "https://example.com/shout-1.0.tar.gz"
    sha256 = "9bbbc2473c33a7ebaaead80f0b54f09f7dd2bb589f089ac6f282a86e8c32da4f"
  }
  icons { git = "https://github.com/someone/assets", rev = main, dir = dyn/icons }
}
```

Words such as `main`, `v1.2.0` and `../tables` need no quotes. URLs do (they
hold `//`), and so does a hash that starts with a digit. The same
dependencies can be written with dotted keys, one line each:

```dcf
dependencies.tables.git = ../tables
dependencies.dynjson.git = "https://github.com/someone/dynjson"
dependencies.dynjson.rev = v1.2.0
```

Each member names a dependency: lowercase letters, digits and `_`. It has one
source:

- `git`: a repository URL, or a path (relative to the project). `rev` is a
  commit, tag or branch; without it, the repository's default branch.
- `archive`: a `.tar`, `.tar.gz` or `.tgz` file, as a path or a `file://`,
  `http://` or `https://` URL. `sha256` is the archive's own SHA-256, checked
  each time it is fetched. An archive whose members all sit in one top-level
  directory, as in `shout-1.0/`, has that directory as the package.
- `dir` takes one subdirectory of the repository or archive as the package.

[`dyn.schema.dcf`](dyn.schema.dcf) is the schema `dyn get` checks the manifest
with; `dyn get --schema` prints it. Like every DCF schema it is a list of type
lines, `key: type`, with `///` lines that document each key:

```dcf
dependencies?: map { {
  /// A git repository: a URL or a path. Give git or archive, not both.
  git?: string
  ...
} }
```

## The lock: dyn.lock

The first `dyn get` resolves every dependency and writes `dyn.lock`: the
source as the manifest gives it, the commit a git `rev` named, and `hash`, the
SHA-256 of the package's files. Commit `dyn.lock`. From then on `dyn get`
fetches exactly the locked commit, and refuses files whose hash differs from
the lock, so a moved tag, a force-pushed branch or a replaced archive cannot
change a build. Its schema is [`dyn.lock.schema.dcf`](dyn.lock.schema.dcf).

The hash covers every directory and regular file of the package in byte order
of their paths, each as `D path\0` or `F path\0size\0bytes`, without a `.git`
directory at the top. A symbolic link or any other kind of file in a package
is an error, so a package is plain files and nothing else.

## Using a dependency

`dyn get` places each package in `deps/NAME` in the project, and the project
imports it by that path:

```dyn
use json "deps/dynjson"
```

The compiler knows nothing of packages: `deps/dynjson` is an ordinary
directory of the project. Commit `deps/` too if builds must not need `dyn get`
at all, or ignore it and run `dyn get` first.

A package with its own `dyn.dcf` has its transitive dependencies resolved
automatically into `deps/` and pinned in `dyn.lock`. If two packages request the
same dependency name with conflicting sources or versions, `dyn get` reports the
conflict unless the root project's `dyn.dcf` declares an explicit override for
that name; dependency cycles are detected and rejected. Each name has one
version in a project.

## Commands

| Command | Does |
| --- | --- |
| `dyn get [DIR]` | Resolves what the lock lacks, writes the lock, fetches what the cache lacks and makes `deps/` match the lock |
| `dyn get -u` | Resolves every dependency again and moves the pins |
| `dyn get -u NAME` | Moves one pin |
| `dyn get --offline` | As `dyn get`, but fails instead of fetching: builds from the lock and the cache only |
| `dyn get --check` | Changes nothing; fails when `dyn.lock` does not match `dyn.dcf` or `deps/` does not hold the locked files |
| `dyn get --schema` | Prints the manifest's schema (`--lock-schema` the lock's) |

A dependency whose manifest entry changed is resolved again by a plain
`dyn get`; the others keep their pins. One that left the manifest leaves the
lock. `dyn get --check` belongs in CI beside `dyn fmt --check`.

## The cache

Fetched packages are kept under the Dyn cache directory (`DYN_CACHE_DIR`, or
`~/.cache/dyn/...`) in `packages/sha256-HASH`, shared by every project. A
package in the cache is never fetched again, which is how `--offline` builds
work; `dyn cache clean` empties it.

## What runs

`dyn get` runs `git clone` and `git checkout` for git dependencies, `curl` for
`http` and `https` archives, and `tar` to list and unpack archives. An archive
with a member outside the package (an absolute path or `..`) is refused before
it is unpacked. Nothing else uses the network, and nothing a package contains
runs: there are no install scripts.
