# Buffer and arena contracts

Std has one way to produce data whose size depends on the input: the function
takes `arena: *mem.Arena` first and returns the result in that arena. There are
no caller-buffer duplicates and no size-query companions (`_size`, `_count`),
except for codecs whose exact size follows from the input (below), which add a
`_to` form that writes into caller storage.
To produce into fixed storage, wrap it in an arena:

```dyn
storage: [64 + mem.ArenaBufferOverhead]u8
arena := mem.arena_from_buffer(storage[..])
text := strings.format_u64(arena, 42)
```

Running out of arena panics, like every arena push. Producers that cannot know
their output size in advance (inflate, case folding) write into a trial block
and retry with a bigger one, rewinding between attempts, so the arena keeps
only the final output. JSON encoding counts its output in a first pass and
pushes exactly that much. A fixed-buffer arena that cannot hold the output
panics.

The hex, Base32 and Base64 codecs, and the CBOR, MessagePack and protobuf
encoders, also write into caller storage: `encoded_len`/`decoded_len` (or
`encoded_size`) give the exact size, `encode_to`/`decode_to` write it at
the start of a destination at least that long (`url.percent_decode_to` follows
the same rule). A shorter or overlapping
destination panics; malformed input fails with `Invalid` before anything is
written. Their arena functions push exactly that size.

Caller storage remains at fixed-size, streaming, and raw ABI boundaries:

- Fixed-size results: hashes and keys (`sha256.finish`, `hmac.sha256`,
  `x25519`), `binary.store_*`, `utf8.encode`, socket addresses.
- Raw C ABI scratch: `c.string_into` validates and writes a NUL-terminated
  string into borrowed caller storage without allocation. Vendor adapters use
  this bounded primitive to preserve their existing scratch-buffer capacities;
  ordinary retained C strings use `c.string_from_bytes`.
- Streaming: `io.read`, `fs.read`, socket and TLS reads, `bufio`, CSV and TAR
  stream readers, `deflate.resume`. These fill the caller's buffer and report
  how much they transferred.

Failure of an arena producer pushes nothing: the arena is rewound to where it
was. Input that is not valid (bad UTF-8, a malformed escape, a corrupt stream)
fails with `parse.ParseErr` and the byte offset; size never fails.

| Producer | Result |
| --- | --- |
| `strings.clone`, `join`, `split`, `replace`, `format` | Slice in arena; `split` elements borrow the source |
| `strings.format_u64`, `format_i64`, `format_f64`, `format_u64_base` | Text in arena |
| Hex/Base32/Base64 `encode`, `decode` | Bytes in arena; `decode` fails with `Invalid` at the offending byte |
| JSON `encode`, `encode_pretty`, `write_string` | Text in arena; empty when the value is not encodable |
| `path.join`, `clean`, `safe_join`, `relative`, `url.percent_encode`, `percent_decode`, `file_uri_from_path`, `path_from_file_uri` | Text in arena |
| `diff.lines` | Hunks in arena; temporary work in a scratch arena, rewound |
| `c.string_from_bytes` | NUL-terminated copy in arena; embedded NUL is invalid input |
| `deflate.decompress`, `gzip.decompress`, `zstd.compress`, `decompress`, `zip.extract` | Bytes in arena |
| `png`, `qoi` `encode`, `decode` | Bytes or pixels in arena |
| Unicode `case_fold`, `normalize` | Text in arena; invalid UTF-8 fails with `parse.ParseErr` |
| HTTP and WebSocket writers, DNS queries, `time.format_iso8601`, `debug.hexdump`, `flags.usage` | Bytes in arena |
| `process.environment`, `fs.read_link`, `fs.app_directory` | Text in arena |

Arena functions in this table panic when the arena is exhausted, with a
message that says whether a buffer was full, a limit was reached or the OS
refused memory. Size the arena from the input.

What each retained result points into is listed in [memory](memory.md#what-each-result-borrows).
A numeric mark is not a generation-checked token: do not reuse marks across
reset or release, or with another arena.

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
