# Pluggable Type Checkers

Dyn's core type system checks memory layout, ABI, generics, errors, and region structure. Domain-specific
static analyses—taint tracking, effect restrictions (`NoAlloc`/`NoPanic`/`NoIO`), dimensional units,
`Send`/`Sync` thread safety, format strings, region escape & `#tie` checking, and custom architectural
rules—run as **pluggable type checkers** (`*_checker.dyn`) written in pure safe Dyn.

Every `#meta(...)` tag and every checker is **100% erased before codegen**: pluggable checkers add
zero bytes and zero runtime cost to compiled binaries, and cannot mutate the AST or alter semantics.

## Built-in SDK checkers (pre-linked, 0 ms cold start)

- **`std/region_check`** — region escape & active-region `#clear`/`#take` checks plus interprocedural `#tie` inference.
- **`std/sync_check`** — structural `<T #meta(sync_check.Send)>` / `<T #meta(sync_check.Sync)>` thread-safety checks and multi-threaded global safety.
- **`core/fmt`** — compile-time format-string validation for `fmt.format_to` and wrappers tagged `#meta(fmt.TemplateWalker)`.
- **`std/vet`** — `dyn vet` lints (blocking I/O under locks, lock leaks, assertion discipline, etc.).
- **`std/taint`** — flow-sensitive SQLi & XSS taint tracking (`Untrusted`, `Sanitized`, `SqlSink`, `HtmlSink`). `std/db/postgres` and `vendor/sqlite` SQL parameters are pre-tagged `#meta(taint.SqlSink)`: tag untrusted inputs with `#meta(taint.Untrusted)` to get automatic SQL injection protection with zero cost when unused.
- **`std/effects`** — transitive `#meta(effects.NoPanic)`, `#meta(effects.NoAlloc)`, and `#meta(effects.NoIO)` enforcement across call graphs and indirect calls (`MayPanic`, `MayAlloc`, `MayIO`, plus `vet.BlockingIO` and `std/fs`/`std/net`/`std/process`/`std/console`).
- **`std/units`** — compile-time SI dimensional analysis (`Meters`, `Seconds`, `MetersPerSecond`, etc.).

## Writing your own checker

Place `*_checker.dyn` inside the module defining your `#meta(...)` tags (or list a checker directory under
`checkers = ["./rules"]` in `dyn.dcf` for project-wide rules that need no `#meta` tags):

```text
my_app/
├── main.dyn
└── auth/
    ├── auth.dyn          # tag structs + runtime helpers
    └── auth_checker.dyn  # auto-discovered when main.dyn imports "./auth"
```

### 1. Define tags (`auth/auth.dyn`)

```dyn
pub struct Endpoint {}
pub struct AuthCheck {}

pub fn require_session(token: str) bool #meta(AuthCheck) {
  return token.len > 0
}
```

### 2. Write the checker (`auth/auth_checker.dyn`)

```dyn
use "std/checker"

struct Scan {
  auth_tag: u32,
  verified: bool,
}

fn on_stmt(s: *Scan, ctx: *const checker.Context, sid: u32, st: *const checker.StmtInfo) bool {
  _ = s
  _ = ctx
  _ = sid
  _ = st
  return true
}

fn on_expr(s: *Scan, ctx: *const checker.Context, eid: u32, e: *const checker.ExprInfo) bool {
  _ = eid
  if checker.expr_kind(e.kind) == .Call {
    callee := checker.call_callee(e)
    if callee != checker.NO_EXPR && checker.fn_has_meta(ctx, callee, s.auth_tag) {
      s.verified = true
    }
  }
  return true
}

pub fn check(ctx: *const checker.Context) {
  endpoint_tag := checker.tag(ctx, "Endpoint")
  auth_tag := checker.tag(ctx, "AuthCheck")
  if endpoint_tag == 0 || auth_tag == 0 { return }

  count := checker.tagged_fn_count(ctx, endpoint_tag)
  for i in 0..count {
    fid := checker.tagged_fn(ctx, endpoint_tag, i)
    finfo := checker.fn_info(ctx, fid)
    scan := Scan{ auth_tag: auth_tag, verified: false }
    checker.walk_fn(ctx, fid, &scan, on_stmt, on_expr)
    if !scan.verified {
      d := checker.error_at(ctx, finfo.span,
        "auth: endpoint handler does not call an #meta(auth.AuthCheck) guard")
      checker.diag_note(ctx, d, finfo.span,
        "call auth.require_session(...) before accessing protected state")
    }
  }
}
```

## Entry points & triggers

A `*_checker.dyn` must export at least one of (checked strictly at compile time):
- `pub fn check(ctx: *const checker.Context)` — runs on `dyn check`, `dyn build`, `dyn run`, `dyn vet`, and `dyn lsp`.
- `pub fn vet(ctx: *const checker.Context)` — runs only on `dyn vet`.
- Optional `pub fn triggers() u32` — returns a bitmask of `checker.TRIG_*` (default `TRIG_META`; use `TRIG_ALWAYS` for zero-tag architectural checkers in `dyn.dcf`, `TRIG_VET` for vet-only checks).

## Scaling & dataflow (`std/checker`)

- **Tag-indexed fast paths:** `checker.tagged_fn_count`, `checker.tagged_type_count`, and `checker.touching_fn_count` (O(1) short-circuit for unused tags) avoid scanning unrelated functions.
- **Zero-copy flat views:** `checker.ast_view(ctx)` returns flat read-only slices (`fns`, `locals`, `stmts`, `exprs`, `children`, `item_exprs`) built lazily once per compilation and shared across threads.
- **Parallelism:** `checker.parallel_for(ctx, count, &state, worker)` fans out deterministically across worker threads; emitted diagnostics are buffered and sorted by source order.
- **CFG dataflow:** `checker.build_cfg_with` + `checker.cfg_run_forward` (with indexed `join_slot`) handle branches, loops, `defer`, and early returns cleanly.
- **Project policy (`dyn.dcf`):** read custom namespaced capabilities (`"caps:payments"`) via `checker.module_has_allow(ctx, mod_path, cap)` and `checker.dep_has_allow(ctx, dep, cap)`.

## Security & purity rules

- **Pure safe Dyn only:** checkers may import only `std/checker`, pure `core/` modules (excluding `core/c`, `core/arch`, `core/embedded`), and local helpers inside their own directory. `#file(raw)`, `extern fn`, `export fn`, `extern` globals, `#asm`, and ambient OS/FFI modules (`std/fs`, `std/net`, `std/process`, `std/console`) are rejected at compile time.
- **Third-party trust gate:** dependencies under `deps/` cannot run a compile-time checker unless the root project adds `"check"` to that dependency's `allow` list in `dyn.dcf`.
- **LSP & cache hardening:** `dyn lsp` blocks untrusted workspace-local checkers unless `DYN_LSP_ALLOW_LOCAL_CHECKERS=1` is set. Compiled user checkers live in a strict `0700` user-owned cache directory with symlink checks and content hashing over the checker directory and `std/checker`.

## Designing clean checker APIs

- Prefer **one** config struct with defaulted fields (`#meta(Entity{ table: "users", soft_delete: true })`) or a named `const` policy (`#meta(REALTIME)`) over a pile of empty marker tags.
- Use file-level `#meta(...)` at the top of a file for whole-file rules (e.g. a real-time or bare-metal module), and transparent `type` aliases (`type Meters = f64 #meta(units.Meters)`) for value-level qualifiers.
- Infer from boundaries (call-graph propagation, dataflow, structural field walks) so application structs stay plain and tag-free.
