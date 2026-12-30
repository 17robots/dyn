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

struct PrecState {
  h0: u64,
  h1: u64,
  h2: u64,
  h3: u64,
  fallback_hits: u64,
  last_param: str,
}

fn prec_h0(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  _ = req
  st.h0 += 1
  try http.text(res, 200, "h0")
}

fn prec_h1(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  _ = req
  st.h1 += 1
  try http.text(res, 200, "h1")
}

fn prec_h2(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  _ = req
  st.h2 += 1
  try http.text(res, 200, "h2")
}

fn prec_param_h0(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  st.h0 += 1
  st.last_param = try http.param(req, "id")
  try http.text(res, 200, st.last_param)
}

fn prec_param_h1(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  st.h1 += 1
  st.last_param = try http.param(req, "id")
  try http.text(res, 200, st.last_param)
}

fn prec_param_x(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  st.h0 += 1
  st.last_param = try http.param(req, "x")
  try http.text(res, 200, st.last_param)
}

fn prec_mount_post(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  st.h3 += 1
  try http.text(res, 200, req.path)
}

fn prec_fallback(res: *http.Response, req: *const http.Request, st: *PrecState) !http.IoErr {
  _ = req
  st.fallback_hits += 1
  try http.text(res, 200, "fallback")
}

fn test_indexed_precedence_and_edge_cases() {
  out: [1024]u8

  // 1. GET /users/:id before GET /users/new (dynamic shadows static!)
  st1 := PrecState{}
  r1_routes := [
    http.get("/users/:id", prec_param_h0),
    http.get("/users/new", prec_h1),
  ]
  t1 := http.router(r1_routes[..], &st1)
  check(!t1.failed, "t1 valid")
  r := dispatch_req(&t1, "GET /users/new HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st1.h0 == 1 && st1.h1 == 0 && st1.last_param == "new", "param shadows static GET")
  r = dispatch_req(&t1, "HEAD /users/new HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st1.h0 == 2 && st1.h1 == 0, "param shadows static HEAD")
  r = dispatch_req(&t1, "POST /users/new HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: GET, GET\r\n"), "shadowed static still in Allow")

  // 2. GET /users/new before POST /users/:id
  st2 := PrecState{}
  r2_routes := [
    http.get("/users/new", prec_h0),
    http.post("/users/:id", prec_param_h1),
  ]
  t2 := http.router(r2_routes[..], &st2)
  r = dispatch_req(&t2, "GET /users/new HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st2.h0 == 1 && st2.h1 == 0, "static GET wins")
  r = dispatch_req(&t2, "POST /users/new HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st2.h1 == 1 && st2.last_param == "new", "POST falls through to dynamic")
  r = dispatch_req(&t2, "DELETE /users/new HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: GET, POST\r\n"), "405 Allow: GET, POST")
  r = dispatch_req(&t2, "GET /users/other HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: POST\r\n"), "405 Allow: POST for other id")
  r = dispatch_req(&t2, "GET /nope/other HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found"), "404 non-matching dynamic")

  // 3. GET /auth/login before mount("/auth", ...) and mount("/auth", ...) before GET /auth/login
  st3 := PrecState{}
  sub_routes := [
    http.post("/login", prec_mount_post),
    http.get("/login", prec_mount_post),
  ]
  sub_table := http.router(sub_routes[..], &st3)
  r3_routes := [
    http.get("/auth/login", prec_h0),
    http.mount<PrecState>("/auth", &sub_table),
  ]
  t3 := http.router(r3_routes[..], &st3)
  r = dispatch_req(&t3, "GET /auth/login HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st3.h0 == 1 && st3.h3 == 0, "GET hits static before mount")
  r = dispatch_req(&t3, "HEAD /auth/login HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st3.h0 == 2 && st3.h3 == 0, "HEAD hits static GET before mount")
  r = dispatch_req(&t3, "POST /auth/login HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "/login") && st3.h3 == 1, "POST hits mount")

  st3b := PrecState{}
  sub_table_b := http.router(sub_routes[..], &st3b)
  r3b_routes := [
    http.mount<PrecState>("/auth", &sub_table_b),
    http.get("/auth/login", prec_h0),
  ]
  t3b := http.router(r3b_routes[..], &st3b)
  r = dispatch_req(&t3b, "GET /auth/login HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st3b.h0 == 0 && st3b.h3 == 1, "mount shadows later static GET")

  // 4. HEAD vs GET precedence: HEAD /a before GET /a, GET /a before HEAD /a, HEAD /:x before GET /a
  st4a := PrecState{}
  r4a := [http.route("HEAD", "/a", prec_h0), http.get("/a", prec_h1)]
  t4a := http.router(r4a[..], &st4a)
  r = dispatch_req(&t4a, "HEAD /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4a.h0 == 1 && st4a.h1 == 0, "HEAD /a before GET /a -> HEAD hits h0")
  r = dispatch_req(&t4a, "GET /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4a.h0 == 1 && st4a.h1 == 1, "HEAD /a before GET /a -> GET hits h1")

  st4b := PrecState{}
  r4b := [http.get("/a", prec_h0), http.route("HEAD", "/a", prec_h1)]
  t4b := http.router(r4b[..], &st4b)
  r = dispatch_req(&t4b, "HEAD /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4b.h0 == 1 && st4b.h1 == 0, "GET /a before HEAD /a -> HEAD hits GET")
  r = dispatch_req(&t4b, "POST /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: GET, HEAD\r\n"), "GET+HEAD Allow order")

  st4c := PrecState{}
  r4c := [http.route("HEAD", "/:x", prec_param_x), http.get("/a", prec_h1)]
  t4c := http.router(r4c[..], &st4c)
  r = dispatch_req(&t4c, "HEAD /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4c.h0 == 1 && st4c.h1 == 0 && st4c.last_param == "a", "HEAD /:x before GET /a -> HEAD hits param")
  r = dispatch_req(&t4c, "GET /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4c.h0 == 1 && st4c.h1 == 1, "HEAD /:x before GET /a -> GET hits static")
  r = dispatch_req(&t4c, "POST /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: HEAD, GET\r\n"), "HEAD /:x + GET /a Allow")

  st4d := PrecState{}
  r4d := [http.post("/a", prec_h2), http.route("HEAD", "/:x", prec_param_x), http.get("/a", prec_h1)]
  t4d := http.router(r4d[..], &st4d)
  r = dispatch_req(&t4d, "POST /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4d.h2 == 1, "POST /a hits static")
  r = dispatch_req(&t4d, "HEAD /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4d.h0 == 1 && st4d.h1 == 0, "HEAD /a skips no_head static GET and hits param")
  r = dispatch_req(&t4d, "GET /a HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st4d.h1 == 1, "GET /a hits static")

  // 5. Duplicate static routes, custom HTTP method (PURGE), mid-segment : and * literals
  st5 := PrecState{}
  r5 := [
    http.get("/dup", prec_h0),
    http.get("/dup", prec_h1),
    http.route("PURGE", "/cache", prec_h2),
    http.route("PURGE", "/items/:id", prec_param_h1),
    http.get("/v1/foo:bar", prec_h0),
    http.get("/v1/a*b", prec_h1),
  ]
  t5 := http.router(r5[..], &st5)
  r = dispatch_req(&t5, "GET /dup HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st5.h0 == 1 && st5.h1 == 0, "duplicate static hits first")
  r = dispatch_req(&t5, "POST /dup HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: GET, GET\r\n"), "duplicate static Allow")
  r = dispatch_req(&t5, "PURGE /cache HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st5.h2 == 1, "custom PURGE static")
  r = dispatch_req(&t5, "GET /cache HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: PURGE\r\n"), "custom PURGE 405")
  r = dispatch_req(&t5, "PURGE /items/99 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st5.h1 == 1 && st5.last_param == "99", "custom PURGE dynamic")
  r = dispatch_req(&t5, "GET /items/99 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: PURGE\r\n"), "custom PURGE dynamic 405")
  r = dispatch_req(&t5, "GET /v1/foo:bar HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st5.h0 == 2, "mid-segment colon literal")
  r = dispatch_req(&t5, "GET /v1/a*b HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st5.h1 == 2, "mid-segment star literal")
  r = dispatch_req(&t5, "GET /v1/foo:baz HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found"), "mid-segment colon mismatch 404")

  // 6. Literal unindexed Router{} fallback scan
  st6 := PrecState{}
  sub6 := http.router(sub_routes[..], &st6)
  r6 := [
    http.get("/plain", prec_h0),
    http.route("PURGE", "/plain", prec_h2),
    http.get("/dyn/:id", prec_param_h1),
    http.mount<PrecState>("/m", &sub6),
  ]
  t6 := http.Router<PrecState>{ routes: r6[..], state: &st6 }
  r = dispatch_req(&t6, "GET /plain HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st6.h0 == 1, "unindexed static GET")
  r = dispatch_req(&t6, "HEAD /plain HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st6.h0 == 2, "unindexed static HEAD->GET")
  r = dispatch_req(&t6, "PURGE /plain HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st6.h2 == 1, "unindexed custom PURGE")
  r = dispatch_req(&t6, "GET /dyn/77 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st6.h1 == 1 && st6.last_param == "77", "unindexed param")
  r = dispatch_req(&t6, "POST /m/login HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && bytes.contains(r, "/login") && st6.h3 == 1, "unindexed mount")
  r = dispatch_req(&t6, "DELETE /plain HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: GET, PURGE\r\n"), "unindexed 405")
  r = dispatch_req(&t6, "GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found"), "unindexed 404")

  // 7. Overflow fallback (>192 distinct static routes -> index_ready == false)
  st7 := PrecState{}
  big_buf: [200 * 8]u8
  big_routes: [200]http.Route<PrecState>
  for i in 0..200 {
    w := fmt.buffer(big_buf[i * 8..(i + 1) * 8])
    fmt.print(&w, "/r{}", i)
    big_routes[i] = http.get(fmt.text(&w), prec_h0)
  }
  big_routes[199] = http.get("/r199", prec_h1)
  t7 := http.router(big_routes[..], &st7)
  check(!t7.failed, "200-route overflow table valid")
  r = dispatch_req(&t7, "GET /r0 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st7.h0 == 1, "overflow first route")
  r = dispatch_req(&t7, "GET /r199 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st7.h1 == 1, "overflow last route")
  r = dispatch_req(&t7, "POST /r199 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "405 Method Not Allowed") && bytes.contains(r, "Allow: GET\r\n"), "overflow 405")
  r = dispatch_req(&t7, "GET /r999 HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found"), "overflow 404")

  // 8. 128-byte Allow overflow falls through to fallback / 404
  st8 := PrecState{}
  crowded: [30]http.Route<PrecState>
  for i in 0..30 {
    crowded[i] = http.route("PURGE", "/crowded", prec_h0)
  }
  t8 := http.router(crowded[..], &st8)
  r = dispatch_req(&t8, "DELETE /crowded HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "404 Not Found"), "128-byte Allow overflow falls through to 404")
  t8.fallback = prec_fallback
  r = dispatch_req(&t8, "DELETE /crowded HTTP/1.1\r\nHost: localhost\r\n\r\n", out[..])
  check(bytes.contains(r, "200 OK") && st8.fallback_hits == 1, "128-byte Allow overflow falls through to fallback")
}

fn main() {
  test_default_type_params()
  test_wildcards_and_validation()
  test_query_as_and_param_as()
  test_io_err_preserved_without_on_error()
  test_unified_middleware_mount_and_errors()
  test_stateless_default_router()
  test_indexed_precedence_and_edge_cases()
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
