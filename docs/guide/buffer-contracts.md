# Buffer and region contracts

The SDK (`core/` and `std/`) has one way to produce data whose size depends on the input: the function
declares `in region` and returns the result in the caller's active `region`. There are
no caller-buffer duplicates and no size-query companions (`_size`, `_count`),
except for codecs whose exact size follows from the input (below), which add a
`_to` form that writes into caller storage. Both `core/` (OS-free, bare-metal ready)
and `std/` (OS/browser) follow this rule; there is no separate `heap/` layer.
To produce into fixed storage with zero OS calls, enter a fixed-buffer `region`:

```dyn
storage: [256]u8
region scratch(storage[..]) {
  text := strings.format_u64(42)
  _ = text
}
```

Running out of a region panics, like any allocation failure. Producers that cannot know
their output size in advance (inflate, case folding) build into a temporary inner region
and copy or adopt only the final output into the caller's region. JSON encoding counts its
output in a first pass and allocates exactly that much. A fixed-buffer region that cannot
hold the output panics.

The hex, Base32 and Base64 codecs, and the CBOR, MessagePack and protobuf
encoders, also write into caller storage: `encoded_len`/`decoded_len` (or
`encoded_size`) give the exact size, `encode_to`/`decode_to` write it at
the start of a destination at least that long (`url.percent_decode_to` follows
the same rule). A shorter or overlapping
destination panics; malformed input fails with `Invalid` before anything is
written. Their `in region` functions allocate exactly that size.

Caller storage remains at fixed-size, streaming, and raw ABI boundaries:

- Fixed-size results: hashes and keys (`sha256.finish`, `hmac.sha256`,
  `x25519`), `binary.store_*`, `utf8.encode`, socket addresses.
- Raw C ABI scratch: `c.string_into` and `c.cstr_to` (`core/c`) validate and write a NUL-terminated
  string into borrowed caller storage without allocation. Vendor adapters use
  this bounded primitive to preserve their existing scratch-buffer capacities;
  ordinary retained C strings use `c.string_from_bytes` or `c.cstr_from_str`.
- Streaming: `io.read`, `fs.read` (0 bytes read signals EOF), socket and TLS reads,
  `bufio`, CSV and TAR stream readers (iterators returning `bool!E` with the current
  element in `it.item`), and `deflate.resume`. These fill the caller's buffer and report
  how much they transferred. OS stream handles (`fs.File`, `net.Connection`, etc.) are
  `nocopy struct` values passed by `&h`, moved with `#take(&h)`, and closed with `defer`.

Failure of an `in region` producer leaves scratch reclaimed. Input that is not valid
(bad UTF-8, a malformed escape, a corrupt stream) fails with plain `T!E` errors—typically
`parse.ParseErr` with the byte offset, or a union such as `T!io.IoErr | parse.ParseErr`
(small `T!E` results up to 24 bytes on 64-bit targets return in registers); size never fails.

| Producer (`in region`) | Result |
| --- | --- |
| `strings.join`, `split`, `replace`, `format`, `concat` | Slice in active region; `split` elements borrow the source (use `mem.clone(s)` to copy a string) |
| `strings.format_u64`, `format_i64`, `format_f64`, `format_u64_base` | Text in active region |
| Hex/Base32/Base64 `encode`, `decode` | Bytes in active region; `decode` fails with `Invalid` at the offending byte |
| JSON `encode`, `encode_pretty`, `write_string` | Text in active region; empty when the value is not encodable |
| `path.join`, `clean`, `safe_join`, `relative`, `url.percent_encode`, `percent_decode`, `file_uri_from_path`, `path_from_file_uri` | Text in active region |
| `diff.lines` | Hunks in active region; temporary work in an inner scratch region |
| `c.string_from_bytes`, `c.cstr_from_str` (`core/c`) | NUL-terminated copy in active region; embedded NUL is invalid input |
| `deflate.decompress`, `gzip.decompress`, `zip.extract` (`core/`); `zstd.compress`, `decompress` (`vendor/zstd`) | Bytes in active region |
| `png`, `qoi` `encode`, `decode` | Bytes or pixels in active region |
| Unicode `case_fold`, `normalize` | Text in active region; invalid UTF-8 fails with `parse.ParseErr` |
| HTTP and WebSocket writers, DNS queries, `time.format_iso8601`, `flags.usage` | Bytes in active region |
| `process.environment`, `fs.read_link`, `fs.app_directory` | Text in active region |

Region functions in this table panic when the active region is exhausted, with a
message that says whether a fixed buffer was full, a `limit:` was reached or the OS
refused memory. Size the region from the input.

What each retained result points into is listed in [memory](memory.md#what-each-result-borrows).

### Transport-owned HTTP response bodies

`http.body_buffer(response, capacity)` optionally borrows exclusive writable body
storage from the response transport. An empty result means unavailable; use the
ordinary `respond` path with caller storage. Evented HTTP supplies this storage
when the connection has no queued output and its base buffer or an overflow
block can hold the requested capacity plus an 8 KiB header prefix.

Initialize the body prefix and pass its length to `http.respond_buffered`.
It validates response headers before publishing bytes, then queues header and
body without copying the body. The view expires on any response operation or
handler return; never retain it or mutate it after commit. Invalid buffered
length/options leave the reservation available for correction. Ordinary
`respond` cancels an unpublished reservation. Callback failures remain sticky,
including native error zero. Custom response backends must implement both
reservation callbacks and keep queued storage alive until transmission ends.

Evented `Config.overflow_send_size` and `overflow_send_count` enable a fixed,
per-worker pool; both default to zero. A connection leases at most one block,
which returns after output drains or the connection closes. Pending transport
writes retain the same backing for TLS retries. `storage_size` includes the
pool; no request allocates memory. When the pool is exhausted, ordinary writes
retain the existing synchronous-flush behavior and body reservation fails.
To avoid adding pool-exhaustion stalls for bounded responses, provide one block
per connection slot and enough room for the largest body plus header prefix.
