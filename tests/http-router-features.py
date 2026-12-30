#!/usr/bin/env python3
"""Exercise the unified HTTP router and default type parameters: wildcard *name
patterns, typed param_as/query_as helpers, zero-allocation middleware chains,
mounted sub-routers with independent state and error types (in both directions),
Router.on_error for both io.IoErr and custom error enums/unions, and
evented.listen_router."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

SOURCE = r'''use "core/bytes"
use "core/fmt"
use "core/io"
use "std/console"
use "std/net/http"
use "std/net/http/evented"

// --- Direct checks for default type parameters on structs, enums, functions ---

struct Pair<A, B = A> {
  first: A,
  second: B,
}

struct DefaultBox<T = i32> {
  value: T,
}

struct Thing<A = f32, B = f32> {
  a: A,
  b: B,
}

enum Outcome<T, E = u16> {
  Ok(T),
  Err(E),
}

fn make_pair<A, B = A>(a: A, b: B) Pair<A, B> {
  return Pair<A, B>{ first: a, second: b }
}

fn zero_of<T = i64>() T {
  v: T
  return v
}

fn tag_value<In, Out>(x: In) Out {
  _ = x
  out: Out
  return out
}

// --- Unified HTTP router tests ---

struct App {
  trace: [256]u8,
  trace_len: usize,
  allow_admin: bool,
  last_seen_path: str,
}

fn trace_append(app: *App, text: str) {
  raw := #cast([]const u8, text)
  for b in raw {
    if app.trace_len < app.trace.len {
      app.trace[app.trace_len] = b
      app.trace_len += 1
    }
  }
}

fn trace_reset(app: *App) {
  app.trace_len = 0
}

fn trace_str(app: *const App) str {
  return #cast(str, app.trace[..app.trace_len])
}

struct AuthState {
  realm: str,
  hits: u64,
}

struct ApiState {
  version: u32,
}

enum ApiErr {
  NotFound,
  BadRequest,
  Unauthorized,
}

fn check(ok: bool, message: str) {
  if !ok { #panic(message) }
}

fn dispatch_req<T, E>(table: *http.Router<T, E>, raw_req: []const u8, out_buf: []u8) []const u8 {
  in_cursor := io.cursor(raw_req)
  out_cursor := fmt.buffer(out_buf)
  storage: [2048]u8
  srv := http.server(io.cursor_reader(&in_cursor), io.buffer_writer(&out_cursor), storage[..])
  rec := http.receive(&srv) catch { #panic("receive failed") }
  http.dispatch(table, &rec.response, &rec.request) catch { #panic("dispatch failed") }
  return fmt.bytes(&out_cursor)
}

// --- Handlers & middlewares for App (default E = io.IoErr) ---

fn mw_outer(res: *http.Response, req: *const http.Request, app: *App, chain: *http.Chain<App>) !http.IoErr {
  app.last_seen_path = req.path
  trace_append(app, "outer>")
  try http.next(chain, res, req, app)
  trace_append(app, "<outer")
}

fn mw_inner(res: *http.Response, req: *const http.Request, app: *App, chain: *http.Chain<App>) !http.IoErr {
  trace_append(app, "inner>")
  try http.next(chain, res, req, app)
  trace_append(app, "<inner")
}

fn mw_admin(res: *http.Response, req: *const http.Request, app: *App, chain: *http.Chain<App>) !http.IoErr {
  trace_append(app, "admin>")
  if !app.allow_admin {
    try http.text(res, 401, "unauthorized")
    return
  }
  try http.next(chain, res, req, app)
  trace_append(app, "<admin")
}

fn handle_static(res: *http.Response, req: *const http.Request, app: *App) !http.IoErr {
  _ = app
  filepath := try http.param(req, "filepath")
  if filepath.len == 0 {
    try http.text(res, 200, "empty")
    return
  }
  try http.text(res, 200, filepath)
}

fn handle_item(res: *http.Response, req: *const http.Request, app: *App) !http.IoErr {
  trace_append(app, "item")
  id := try http.param_as<u64>(req, "id")
  limit := try http.query_as_or<u32>(req, "limit", 25)
  buf: [64]u8
  w := fmt.buffer(buf[..])
  fmt.print(&w, "id={} limit={}", id, limit)
  try http.text(res, 200, fmt.text(&w))
}

fn handle_admin(res: *http.Response, req: *const http.Request, app: *App) !http.IoErr {
  _ = req
  trace_append(app, "secret")
  try http.text(res, 200, "secret-data")
}

fn handle_author(res: *http.Response, req: *const http.Request, app: *App) !http.IoErr {
  _ = req
  _ = app
  try http.text(res, 200, "author-page")
}

fn handle_missing_err(res: *http.Response, req: *const http.Request, app: *App) !http.IoErr {
  _ = res
  _ = req
  _ = app
  fail .NotFound
}

fn handle_capacity_err(res: *http.Response, req: *const http.Request, app: *App) !http.IoErr {
  _ = res
  _ = req
  _ = app
  fail .Capacity
}

fn app_on_error(res: *http.Response, req: *const http.Request, app: *App, err: http.IoErr) !http.IoErr {
  _ = req
  _ = app
  case err {
    .NotFound => { try http.json(res, 404, "{\"err\":\"not_found\"}") }
    .InvalidInput => { try http.json(res, 400, "{\"err\":\"bad_input\"}") }
    _ => { try http.json(res, 500, "{\"err\":\"internal\"}") }
  }
}

// --- Handlers & middleware for mounted AuthState sub-router ---

fn auth_mw(res: *http.Response, req: *const http.Request, auth: *AuthState, chain: *http.Chain<AuthState>) !http.IoErr {
  auth.hits += 1
  try http.next(chain, res, req, auth)
}

fn auth_root(res: *http.Response, req: *const http.Request, auth: *AuthState) !http.IoErr {
  _ = req
  try http.text(res, 200, auth.realm)
}

fn auth_login(res: *http.Response, req: *const http.Request, auth: *AuthState) !http.IoErr {
  buf: [64]u8
  w := fmt.buffer(buf[..])
  fmt.print(&w, "{}:{}", auth.realm, req.path)
  try http.text(res, 200, fmt.text(&w))
}

// --- Handlers & error mapper for unified Router<ApiState, ApiErr | http.IoErr> ---

fn api_mw(res: *http.Response, req: *const http.Request, state: *ApiState,
  chain: *http.Chain<ApiState, ApiErr | http.IoErr>) !ApiErr | http.IoErr {
  if req.query == "deny=1" {
    fail ApiErr.Unauthorized
  }
  try http.next(chain, res, req, state)
}

fn api_user(res: *http.Response, req: *const http.Request, state: *ApiState) !ApiErr | http.IoErr {
  id := http.param_as<u64>(req, "id") catch { fail ApiErr.BadRequest }
  if id == 0 { fail ApiErr.NotFound }
  buf: [64]u8
  w := fmt.buffer(buf[..])
  fmt.print(&w, "v{}:user:{}", state.version, id)
  try http.text(res, 200, fmt.text(&w))
}

fn api_on_error(res: *http.Response, req: *const http.Request, state: *ApiState, err: ApiErr | http.IoErr) !http.IoErr {
  _ = req
  _ = state
  case err {
    ApiErr.NotFound => { try http.json(res, 404, "{\"api\":\"not_found\"}") }
    ApiErr.BadRequest => { try http.json(res, 400, "{\"api\":\"bad_request\"}") }
    ApiErr.Unauthorized => { try http.json(res, 401, "{\"api\":\"unauthorized\"}") }
    _ => { try http.json(res, 500, "{\"api\":\"internal\"}") }
  }
}

fn test_default_type_params() {
  // Struct with self-referential default: Pair<i32> == Pair<i32, i32>
  same: Pair<i32> = make_pair(3, 4)
  check(same.first == 3 && same.second == 4, "Pair<i32> default")

  // Overriding default: Pair<i32, str>
  mixed: Pair<i32, str> = make_pair(5, "hi")
  check(mixed.first == 5 && mixed.second == "hi", "Pair<i32, str>")

  // Struct whose only type param has a default: bare name works
  box: DefaultBox = DefaultBox{ value: 9 }
  box64: DefaultBox<i64> = DefaultBox<i64>{ value: 12 }
  check(box.value == 9 && box64.value == 12, "DefaultBox bare and explicit")

  // Enum with default type parameter
  ok_val: Outcome<str> = .Ok("good")
  err_val: Outcome<str> = .Err(404)
  case ok_val {
    .Ok(v) => { check(v == "good", "Outcome ok") }
    .Err(_) => { #panic("expected ok") }
  }
  case err_val {
    .Ok(_) => { #panic("expected err") }
    .Err(c) => { check(c == 404, "Outcome default err u16") }
  }

  // Generic function with default type parameter (inferred from default when omitted)
  z := zero_of()
  check(z == 0 && #typeof(z).size == 8, "zero_of default i64")
  z8 := zero_of<u8>()
  check(z8 == 0 && #typeof(z8).size == 1, "zero_of<u8>")

  // `_` placeholder in struct type args uses that parameter's default
  t_def: Thing = Thing{ a: 1.0, b: 2.0 }
  t_skip: Thing<_, f64> = Thing<_, f64>{ a: 1.5, b: 2.5 }
  da := t_def.a
  db := t_def.b
  sa := t_skip.a
  sb := t_skip.b
  check(#typeof(da).size == 4 && #typeof(db).size == 4, "Thing all defaults")
  check(#typeof(sa).size == 4 && #typeof(sb).size == 8, "Thing<_, f64>")

  // `_` placeholder in generic function call lets inference fill In while explicitly fixing Out
  tagged := tag_value<_, u16>("hello")
  check(tagged == 0 && #typeof(tagged).size == 2, "tag_value<_, u16>")
}

fn test_wildcards_and_validation() {
  app := App{}
  routes := [http.get("/static/*filepath", handle_static)]
  table := http.router(routes[..], &app)
  check(!table.failed, "wildcard route valid")

  out: [512]u8
  r1 := dispatch_req(&table, "GET /static/js/app.js HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r1, "200 OK") && bytes.contains(r1, "js/app.js"), "wildcard deep path")

  r2 := dispatch_req(&table, "GET /static/ HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r2, "200 OK") && bytes.contains(r2, "empty"), "wildcard empty remainder")

  r3 := dispatch_req(&table, "GET /static HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r3, "404 Not Found"), "wildcard requires slash")

  // Invalid route patterns rejected by router.
  bad_mid := [http.get("/static/*path/more", handle_static)]
  check(http.router(bad_mid[..], &app).failed, "mid wildcard rejected")

  bad_empty_star := [http.get("/static/*", handle_static)]
  check(http.router(bad_empty_star[..], &app).failed, "unnamed wildcard rejected")

  bad_empty_colon := [http.get("/users/:", handle_static)]
  check(http.router(bad_empty_colon[..], &app).failed, "unnamed param rejected")

  bad_many := [http.get("/:a/:b/:c/:d/:e", handle_static)]
  check(http.router(bad_many[..], &app).failed, "too many params rejected")
}

fn test_query_as_and_param_as() {
  req := http.Request{ query: "page=3&bad=xyz" }
  page := http.query_as<u32>(&req, "page") catch { #panic("query_as page") }
  check(page == 3, "query_as value")

  missing_ok := false
  for {
    _ = http.query_as<u32>(&req, "missing") catch err {
      case err {
        .NotFound => { missing_ok = true }
        _ => {}
      }
      break
    }
    break
  }
  check(missing_ok, "query_as missing -> NotFound")

  bad_ok := false
  for {
    _ = http.query_as<u32>(&req, "bad") catch err {
      case err {
        .InvalidInput => { bad_ok = true }
        _ => {}
      }
      break
    }
    break
  }
  check(bad_ok, "query_as bad -> InvalidInput")

  def := http.query_as_or<u32>(&req, "missing", 99) catch { #panic("query_as_or default") }
  check(def == 99, "query_as_or fallback")

  bad_or_ok := false
  for {
    _ = http.query_as_or<u32>(&req, "bad", 99) catch err {
      case err {
        .InvalidInput => { bad_or_ok = true }
        _ => {}
      }
      break
    }
    break
  }
  check(bad_or_ok, "query_as_or malformed still fails")
}

fn test_io_err_preserved_without_on_error() {
  app := App{}
  routes := [http.get("/cap", handle_capacity_err)]
  table := http.router(routes[..], &app)

  in_cursor := io.cursor("GET /cap HTTP/1.1\r\nHost: localhost\r\n\r\n")
  out_buf: [256]u8
  out_cursor := fmt.buffer(out_buf[..])
  storage: [1024]u8
  srv := http.server(io.cursor_reader(&in_cursor), io.buffer_writer(&out_cursor), storage[..])
  rec := http.receive(&srv) catch { #panic("receive failed") }
  got_capacity := false
  http.dispatch(&table, &rec.response, &rec.request) catch err {
    case err {
      .Capacity => { got_capacity = true }
      _ => {}
    }
  }
  check(got_capacity, "exact IoErr variant preserved when on_error is nil")
}

fn test_unified_middleware_mount_and_errors() {
  app := App{}
  auth := AuthState{ realm: "members" }
  api_state := ApiState{ version: 2 }

  auth_mws := [auth_mw]
  auth_routes := [
    http.get("/", auth_root),
    http.get("/login", auth_login),
  ]
  auth_table := http.router(auth_routes[..], &auth)
  auth_table.middlewares = auth_mws[..]
  check(!auth_table.failed, "auth router valid")

  // Same http.get / http.mount / http.router work for custom error union E!
  // Plus a custom-error router can also mount a standard IoErr child router!
  api_mws := [api_mw]
  api_routes := [
    http.get("/users/:id", api_user),
    http.mount<ApiState, ApiErr | http.IoErr>("/nested-auth", &auth_table),
  ]
  api_table := http.router(api_routes[..], &api_state)
  api_table.middlewares = api_mws[..]
  api_table.on_error = api_on_error
  check(!api_table.failed, "api router valid")

  admin_mws := [mw_admin]
  root_mws := [mw_outer, mw_inner]
  routes := [
    http.get("/items/:id", handle_item),
    http.wrap(http.get("/admin", handle_admin), admin_mws[..]),
    http.get("/missing", handle_missing_err),
    http.get("/author", handle_author),
    http.mount<App>("/auth", &auth_table),
    http.mount<App>("/api", &api_table),
  ]
  table := http.router(routes[..], &app)
  table.middlewares = root_mws[..]
  table.on_error = app_on_error
  check(!table.failed, "root router valid")

  out: [1024]u8

  // 1. Middleware order + param_as + query_as_or
  trace_reset(&app)
  r := dispatch_req(&table, "GET /items/42?limit=10 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "id=42 limit=10"), "item response")
  check(trace_str(&app) == "outer>inner>item<inner<outer", "middleware order")

  // 2. Per-route middleware short-circuits without running handler
  trace_reset(&app)
  app.allow_admin = false
  r = dispatch_req(&table, "GET /admin HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "401 Unauthorized") && bytes.contains(r, "unauthorized"), "admin blocked")
  check(trace_str(&app) == "outer>inner>admin><inner<outer", "short-circuit trace")

  // 3. Per-route middleware allows handler when authorized
  trace_reset(&app)
  app.allow_admin = true
  r = dispatch_req(&table, "GET /admin HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "secret-data"), "admin allowed")
  check(trace_str(&app) == "outer>inner>admin>secret<admin<inner<outer", "allowed trace")

  // 4. Router.on_error maps IoErr failures (NotFound and InvalidInput from param_as)
  r = dispatch_req(&table, "GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found") && bytes.contains(r, "not_found"), "on_error 404")

  r = dispatch_req(&table, "GET /items/notanumber HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "400 Bad Request") && bytes.contains(r, "bad_input"), "on_error 400")

  // 5. Router middlewares also run on 404
  trace_reset(&app)
  r = dispatch_req(&table, "GET /nope HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found"), "root 404")
  check(trace_str(&app) == "outer>inner><inner<outer", "mw ran on 404")

  // 6. Mounted IoErr sub-router: strips prefix, parent mw sees full path
  r = dispatch_req(&table, "GET /auth/login HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "members:/login"), "mounted child login")
  check(app.last_seen_path == "/auth/login", "parent mw saw full path")
  check(auth.hits == 1, "child mw ran once")

  r = dispatch_req(&table, "GET /auth HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "members"), "mounted child root")
  check(auth.hits == 2, "child mw ran twice")

  // /author must NOT match /auth mount!
  r = dispatch_req(&table, "GET /author HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "author-page"), "prefix boundary")
  check(auth.hits == 2, "auth untouched for /author")

  // 7. Mounted custom-error Router<ApiState, ApiErr | IoErr> at /api
  r = dispatch_req(&table, "GET /api/users/7 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "v2:user:7"), "mounted api ok")

  r = dispatch_req(&table, "GET /api/users/0 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found") && bytes.contains(r, "\"api\":\"not_found\""), "mounted api 404")

  r = dispatch_req(&table, "GET /api/users/abc HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "400 Bad Request") && bytes.contains(r, "\"api\":\"bad_request\""), "mounted api 400")

  r = dispatch_req(&table, "GET /api/users/7?deny=1 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "401 Unauthorized") && bytes.contains(r, "\"api\":\"unauthorized\""), "mounted api mw 401")

  // 8. Multi-level mount: Router<App> -> /api (Router<ApiState, ApiErr|IoErr>) -> /nested-auth (Router<AuthState>)
  r = dispatch_req(&table, "GET /api/nested-auth/login HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "members:/login"), "nested mount across error types")
  check(auth.hits == 3, "nested child mw ran")

  // Standalone dispatch on custom-error Router also works
  r = dispatch_req(&api_table, "GET /users/9 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "v2:user:9"), "standalone custom error dispatch")

  // Bad mount prefixes & failed child routers propagate failure
  bad_prefix := [http.mount<App>("/auth/", &auth_table)]
  check(http.router(bad_prefix[..], &app).failed, "trailing slash mount rejected")

  bad_child_routes := [http.get("missing-slash", auth_root)]
  bad_child := http.router(bad_child_routes[..], &auth)
  bad_mount := [http.mount<App>("/auth", &bad_child)]
  check(http.router(bad_mount[..], &app).failed, "failed child propagates to parent")

  // Unified evented.listen_router works with both IoErr and custom-error routers
  bad_listen_root := true
  evented.listen_router("bad-addr", &table, evented.ListenOptions{}) catch { bad_listen_root = false }
  check(!bad_listen_root, "listen_router rejected bad addr")

  bad_listen_api := true
  evented.listen_router("bad-addr", &api_table, evented.ListenOptions{}) catch { bad_listen_api = false }
  check(!bad_listen_api, "listen_router (custom error) rejected bad addr")
}

fn stateless_ping(res: *http.Response, req: *const http.Request, state: *http.Empty) !http.IoErr {
  _ = req
  _ = state
  try http.text(res, 200, "pong")
}

fn stateless_api(res: *http.Response, req: *const http.Request, state: *http.Empty) !ApiErr | http.IoErr {
  _ = state
  if req.query == "missing=1" { fail ApiErr.NotFound }
  try http.text(res, 200, "stateless-ok")
}

fn stateless_on_error(res: *http.Response, req: *const http.Request, state: *http.Empty,
  err: ApiErr | http.IoErr) !http.IoErr {
  _ = req
  _ = state
  case err {
    ApiErr.NotFound => { try http.json(res, 404, "{\"stateless\":\"not_found\"}") }
    _ => { try http.json(res, 500, "{\"stateless\":\"internal\"}") }
  }
}

fn test_stateless_default_router() {
  // Bare http.Route / http.Router default to <http.Empty, http.IoErr>, and nil state works.
  ping_routes: [1]http.Route = [http.get("/ping", stateless_ping)]
  ping_table: http.Router = http.router(ping_routes[..], nil)
  check(!ping_table.failed, "bare http.Router valid")

  // Stateless custom-error router written with `_` placeholder: http.Router<_, ApiErr | http.IoErr>
  api_routes: [2]http.Route<_, ApiErr | http.IoErr> = [
    http.get("/check", stateless_api),
    http.mount<_, ApiErr | http.IoErr>("/sub", &ping_table),
  ]
  api_table: http.Router<_, ApiErr | http.IoErr> = http.router(api_routes[..], nil)
  api_table.on_error = stateless_on_error
  check(!api_table.failed, "stateless custom-error router valid")

  // Mounting into a bare stateless http.Router needs zero type args on http.mount!
  top_routes: [1]http.Route = [http.mount("/v1", &api_table)]
  top_table: http.Router = http.router(top_routes[..], nil)
  check(!top_table.failed, "zero-type-arg mount into bare Router valid")

  out: [512]u8
  r := dispatch_req(&top_table, "GET /v1/check HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "stateless-ok"), "stateless ok")

  r = dispatch_req(&top_table, "GET /v1/check?missing=1 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found") && bytes.contains(r, "\"stateless\":\"not_found\""), "stateless 404")

  r = dispatch_req(&top_table, "GET /v1/sub/ping HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "pong"), "stateless nested mount")
}

fn main() {
  test_default_type_params()
  test_wildcards_and_validation()
  test_query_as_and_param_as()
  test_io_err_preserved_without_on_error()
  test_unified_middleware_mount_and_errors()
  test_stateless_default_router()
  console.println("ok")
}
'''

BAD_NON_TRAILING = r'''struct Bad<A = i32, B> {
  a: A,
  b: B,
}
fn main() {}
'''

BAD_PLACEHOLDER_NO_DEFAULT = r'''struct Pair<A, B = A> {
  a: A,
  b: B,
}
fn main() {
  p: Pair<_, i32>
  _ = p
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-router-features-') as temporary:
    work = Path(temporary) / 'router_features'
    work.mkdir()
    (work / 'main.dyn').write_text(SOURCE, encoding='utf-8')
    for mode in ('--debug', '--release'):
        ran = subprocess.run([DYN, 'run', '--quiet', mode, str(work)], capture_output=True, text=True, env=ENV, timeout=180)
        assert ran.returncode == 0 and ran.stdout == 'ok\n', (mode, ran.stdout, ran.stderr)

    bad = Path(temporary) / 'bad_default'
    bad.mkdir()
    (bad / 'main.dyn').write_text(BAD_NON_TRAILING, encoding='utf-8')
    chk = subprocess.run([DYN, 'check', str(bad)], capture_output=True, text=True, env=ENV, timeout=60)
    assert chk.returncode != 0 and 'cannot follow one with a default' in chk.stderr, (chk.returncode, chk.stderr)

    bad_ph = Path(temporary) / 'bad_placeholder'
    bad_ph.mkdir()
    (bad_ph / 'main.dyn').write_text(BAD_PLACEHOLDER_NO_DEFAULT, encoding='utf-8')
    chk2 = subprocess.run([DYN, 'check', str(bad_ph)], capture_output=True, text=True, env=ENV, timeout=60)
    assert chk2.returncode != 0, (chk2.returncode, chk2.stderr)

print('PASS unified http router + default type parameters + _ placeholders (debug/release)')
