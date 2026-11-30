# Pre-freeze cleanup

The last breaking release before the language and std freeze. It removes
second spellings, duplicate APIs and mixed result shapes, so each thing is
written one way when the freeze starts. The audit behind it is
`projects/prefreeze-audit/AUDIT.md` in the workspace.

Run `dyn fix` on every source directory, then work through what `dyn check`
still reports. Each section below says what `dyn fix` does and what needs a
person.

## Tooling

- `dyn fix` rewrites renamed struct fields and enum variants, calls whose
  shape changed (from a template), and deletes `try`, `catch` and `_ = ` on
  calls that no longer fail or return a value.
- `dyn fix` writes `Enum.Variant` as `.Variant` wherever exactly that enum is
  expected, and `_ = f()` of a call that returns nothing as `f()`. Both
  spellings compile; the fix keeps code to one.

## Language

- `str` is removed. `dyn fix` writes `[]const u8` in its place, in types,
  generic arguments and compile-time `case` patterns.
- `pub fn main` is an error; `dyn fix` deletes the `pub`.
- A `use` imports one module; `dyn fix` splits `use a "x", "y"` into one line
  per import.
- `#step(first..last, n)` is removed. Rewrite each loop by hand as
  `i := first` then `for i < last { ...; i += n }` (`<=` for `..=`).
- `TypeInfo`: read `info.signed` instead of guessing from `info.name`;
  `member_count` is `fields.len` or `variants.len`, `parameter_count` is
  `arguments.len`, and `result_id` is `element_id`. A `case` on `TypeKind`
  that lists every variant needs `.Rawptr` and `.Any`.

## Library

- `mem.copy`, `mem.move`, `mem.swap` → `slice.copy`, `slice.move`,
  `slice.swap` (`dyn fix`). `core/slice`'s `copy` and `move` now panic on a
  short destination: a call that relied on copying only what fits must slice
  its source. `mem.clear(p)` → `#init(p)`, or `slice.zero(items)`.
- `math.sqrt64(x)` and the other `*64` / `*_64` float functions →
  `math.sqrt(x)` (`dyn fix`). An integer argument to a `core/math` float
  function is an error; write `#cast(f64, n)`.
- `math.wrapping_add(a, b)` → `#wrapping(a + b)` (and `sub`, `mul`);
  `math.max_value<T>()` → `#max(T)`, `math.min_value<T>()` → `#min(T)`
  (`dyn fix`).
- Constants: `math.pi` → `math.Pi` (and `Tau`, `E`, `Ln2`, `Ln10`, `Sqrt2`,
  `Epsilon64`, `Epsilon32`), `edit.context_limit` → `edit.ContextLimit`,
  `ui.default_style` → `ui.DefaultStyle` (`dyn fix`).
- Nil stubs: `json.nil_value`, `toml.nil_value`, `xml.nil_node`,
  `mdesk.nil_node` → `json.Nil` …; `xml.is_nil` / `mdesk.is_nil` →
  `is_missing`; `mdesk.Kind.Nil` → `.Missing`; `mdesk.empty()` → `&mdesk.Nil`
  (`dyn fix`).
- `heap/encoding/json/read` is removed; use `heap/encoding/json`.
  `json.array_get` → `json.at`, `json.array_length` → `json.count` (`dyn fix`);
  `json.length(v)` → `json.count(v)` for arrays and objects, `v.text.len` for
  a string (by hand).
- `parse.u64_decimal(t)` / `i64_decimal(t)` → `parse.value<u64>(t)` /
  `value<i64>(t)`; `parse.parse<T>(t)` → `(parse.value<T>(t) catch 0)`;
  `parse.parse_base<T>(t, b)` → `(parse.value_base<T>(t, b) catch 0)`
  (`dyn fix`). Replace `if parse.valid<T>(t) { x := parse.parse<T>(t) }` with
  one `parse.value<T>(t)` and a `catch` (by hand).
- Codecs: `deflate.deflate` → `compress_to`, `deflate_bound` →
  `compress_bound`, `inflate` → `decompress`, `deflate.gunzip` →
  `gzip.decompress`, `resume_gzip`/`GzipState` → `gzip.resume`/`gzip.State`,
  `gzip.write` → `gzip.compress_to`, `deflate.Result` → `Progress` with
  `done` → `ended` (`dyn fix`). `deflate.resume` and `gzip.resume` now fail
  with `parse.ParseErr` instead of setting `state.error`: add `catch` or
  `try`, and read `progress.full` for "give me more room". Levels are `i32`.
- `use "std/compress/zstd"` → `use zstd "vendor/zstd"` (`dyn fix`);
  `zstd.decompress` fails with `parse.ParseErr`. The binding's
  `zstd.compress(destination, ...)`/`decompress(destination, ...)` and
  `lz4.compress`/`decompress` are `compress_to`/`decompress_to`, returning
  the written slice (by hand for zstd, `dyn fix` for lz4).
- Web: replace `app.router = http.typed_routes(storage, app)` and the
  `try http.add(...)` lines with a module-level
  `routes: [N]http.Route<App> = [http.get("/", index), ...]` and
  `router := http.router(routes[..], app)`; serve it with
  `evented.serve_router(arena, workers, address, config, &router)`, or call
  `http.dispatch(&router, response, request)` from a handler of your own.
  `evented.serve/start/start_shared(..., binding.handler, binding.context)`
  become `(..., handler, state)`. `http.form_value` → `http.form`,
  `query_value` → `query` (`dyn fix`); an optional value is
  `http.form_or(request, name, storage, "")`. By hand: the table, the serve
  call, and `query_has`.
- Renames, all `dyn fix`: `fiber.create`/`destroy` → `alloc`/`release`,
  `heap.free` → `release`, `tls.*_create` → `*_alloc`, `http.make_asset` →
  `push_asset`, `ring.length` → `count`, `sync.channel_len` →
  `channel_count`, `*.encoded_size` → `encoded_len`, `binary.uleb128_size` →
  `uleb128_len`, `hpack.huffman_length` → `huffman_len`, `bytes.split_next`
  → `next_split`, `path.component_next` → `next_component`,
  `fs.directory_next` → `next_entry`, `json.token_next` → `next_token`,
  `sync.ChanErr` → `ChannelErr`, `sync.recv` → `receive`, `fmt.u64_decimal`
  → `format_u64` (and the other `fmt` number formatters).
- `sqlite.close(db) catch {}` and `dynlib.close(&h) catch {}` → no handler
  (`dyn fix`). `if !json.add(parent, child) { ... }` → `json.add(parent,
  child)` (by hand; a failure now panics). `reflect.category(info)` →
  `info.kind`.
- `hash.hash64` → `hash.fnv1a64`; `hash.wyhash(source, seed)` →
  `hash.wyhash(seed, source)` (by hand); `use hash "heap/container/hash"` →
  `use chain "heap/container/chain"` with `use hash "core/hash"`, and
  `hash.hash_bytes(seed, key)` → `hash.siphash13(seed, key)`;
  `map.text_equal` → `bytes.equal`.
- `bufio.read_until` returns `[]u8`: replace `result.status == .End` with
  `reader.ended`, `.More` with a `Capacity` failure, and
  `destination[..result.transferred]` with the returned slice (by hand).
- Durations: `socket.poll(items, 100)` → `socket.poll(items, 100 * time.Millisecond)`,
  and the same for `socket.wait`, `socket.receive_timeout`, `socket.send_timeout`,
  `event.wait`, `http.limiter(..., period)`, `session.start(arena,
  duration)` (seconds → `n * time.Second`), `dns.resolve_ipv4`/`ipv6`,
  `pty.readable` and `process.CaptureOptions{ timeout: ... }` (was
  `timeout_milliseconds`). Evented `config.idle_timeout_milliseconds = 500`
  → `config.idle_timeout = 500 * time.Millisecond`, and the same for
  `write_timeout` and `evict_idle_after` (was `evict_idle_milliseconds`).
  `time.monotonic_milliseconds()` → `time.monotonic() / time.Millisecond`
  or, better, nanoseconds throughout; `time.deadline_remaining_milliseconds(&d)`
  → `socket.poll_milliseconds(time.deadline_remaining(&d))`. By hand: the
  types still match.
- Fixed-storage writing is `fmt.Buffer`. `io.buffer_writer(storage)` →
  `fmt.buffer(storage)` (by hand), then `io.buffer_writer_adapter(&b)` →
  `io.buffer_writer(&b)`, `io.buffer_writer_bytes` → `fmt.bytes`,
  `io.buffer_writer_reset` → `fmt.clear` and `io.BufferWriter` →
  `fmt.Buffer` (`dyn fix`). A write that does not fit now writes nothing
  instead of a prefix. `builder.append_grow(arena, &b, x)` →
  `builder.append(arena, &b, x)` and `builder.from_buffer(s)` →
  `builder.Builder{ storage: s }` (`dyn fix`); a fixed
  `builder.append(&b, x) catch ...` becomes a `fmt.Buffer` by hand.
- Sockets: `net.socket` → `socket.open`, `net.socket_error` →
  `socket.pending_error`, and every other descriptor call, constant and
  address (`net.ipv4`, `net.Address`, `net.poll`, `net.close`, …) →
  `socket.<same name>` in `std/net/socket` (`dyn fix`, which adds the
  `use`). `net.tcp_listen_ipv4` → `net.listen_tcp_ipv4`, `tcp_connect_ipv4`
  → `connect_tcp_ipv4` (and the `ipv6` and `_shared` forms), `unix_listen`
  → `listen_unix`, `unix_connect` → `connect_unix` (`dyn fix`). By hand: a
  raw `net.connect_unix(descriptor, &address)` → `socket.connect_unix`, a
  file with a local named `socket` (rename the local, then run `dyn fix`
  again), `net.ipv4_address` → `socket.ipv4`, and a `use "std/net"` left
  with no `net.` use.
- `use html "heap/html/template"` → `use "heap/text/template"`, and
  `html.render` → `template.render_html` (`dyn fix`, unless the file already
  binds `template`). `evented.respond_compressed` → `evented.respond_gzip`
  (`dyn fix`).
- `use "core/crypto/sha2"` → `core/crypto/sha256` and `core/crypto/sha512`:
  `sha2.sum256` → `sha256.sum`, `sha2.Sha256` → `sha256.State`,
  `compress256` → `sha256.compress`, `sha2.init512`/`update512`/
  `finish512`/`sum512`/`Sha512` → `sha512.init`/`update`/`finish`/`sum`/
  `State` (`dyn fix`; by hand where the file declares its own `sha256`).
- Constructors fill storage: `r := ring.init(backing)` → `r: ring.Ring<T>`
  then `ring.init(&r, backing)`; the same for `blake2b.init(&state, length,
  key)` and `poly1305.init(&state, key)`, which still fails on a bad key (by
  hand). `map.init_seeded(&m, arena, seed)` → `map.init_with(&m, arena,
  seed, map.default_hash, map.default_equal)` and `map.init_seeded_with` →
  `map.init_with` (`dyn fix`); `map.init_with(&m, arena, hash, equal)` →
  `map.init_with(&m, arena, map.DefaultSeed, hash, equal)` (by hand).
- `x509.Reason` → `x509.CertErr` (`dyn fix`). By hand: `result :=
  x509.validate(...)` then `if !result.valid { ... result.reason ... }` →
  `trusted := x509.validate(...) catch err { ... err ... }`, and drop
  comparisons with `.None`. A failure no longer says which certificate
  (`index`) was at fault.
- ASCII case: first rename each in-place `bytes.ascii_lower(text)` to
  `bytes.ascii_lower_in_place(text)` by hand, then `dyn fix` renames
  `bytes.ascii_to_lower(b)` → `bytes.ascii_lower(b)` and `ascii_to_upper` →
  `ascii_upper`.
- Decoders fail: `d := binary.uleb128_decode(b)` then `if !d.valid` →
  `d := binary.uleb128_decode(b) catch { ... }`; the same for
  `hpack.read_integer` and `read_string`. `hpack.huffman_decode(s, d).length`
  → `try hpack.huffman_decode(s, d)`, `qpack.decode_prefix(s).consumed` →
  `try qpack.decode_prefix(s)`, and `font.table(data, tag)` needs a `catch`;
  test `table.offset != 0` instead of `table.ok`. Drop reads of
  `regex.Program.valid` and `.error` (by hand).
- `framed := http.frame_request(input, capacity)` and a check of
  `framed.status == .Invalid` / `.Capacity` → `framed := http.frame_request(
  input, capacity) catch err { ... }` (`TooLarge` for capacity); `.Ready` and
  `.Incomplete` stay. A custom evented `Transport` returns
  `TransportIo!io.IoErr` and fails instead of returning `.Failed`; the same
  for `Quic.read`/`write` and `QuicIo` (by hand).
- Sticky failures: `reader.error` → `reader.failure` for cbor, msgpack,
  protobuf and `watch.Watcher`, and `scanner.error_line` → `scanner.line`
  for INI (`dyn fix`). `state.error_offset` → `parse.offset(state.failure)`,
  and `state.too_large` → `case state.failure { .TooLarge(_) => ... }`
  (by hand).
- End of input: `step.done` of `http.chunk_step` → `step.ended`,
  `csv` scanners' `finished` → `final_returned`, `http.Parts.done` →
  `closing_seen` (`dyn fix`).
- `try json.finish(&out)` in a function failing with `io.IoErr` →
  `json.finish(&out) catch { fail .Capacity }`; a `case` on its error is
  gone. `poly.finish(&state) catch ...` and `try poly.finish(&state)` →
  `poly.finish(&state)` (by hand).
- Channels: `sync.try_send(c, v) catch err { ... .Full ... }` → `if !(try
  sync.try_send(c, v)) { ... }`; `v := sync.try_receive(c) catch err { ...
  .Empty ... }` → `v: T` then `if try sync.try_receive(c, &v) { ... }`. A
  `case` on `ChannelErr` loses its `.Full` and `.Empty` arms (by hand).
