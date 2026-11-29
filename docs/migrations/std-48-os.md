# Preview 48: os, net and process cleanups

Preview 48 removes the second readiness API in `std/net`, the forwards
`std/os/linux` kept for `std/os/unix`, `std/os/wasi/raw` and `process.pipe()`.
Every removed name is a compiler error that names its replacement. `dyn fix`
rewrites the ones that keep their arguments and adds the `use` they need; the
rest need the hand edits below.

## 1. `std/net` epoll calls: use `std/event`

`std/event` is the readiness queue on Linux, macOS and Windows; `std/net` no
longer has the Linux-only epoll layer under it.

`dyn fix` rewrites the readiness bits, which keep their values:

| Before | After |
| --- | --- |
| `net.EventReadable` | `event.Readable` |
| `net.EventWritable` | `event.Writable` |
| `net.EventError` | `event.Error` |
| `net.EventHangup` | `event.Hangup` |

The queue calls change shape: the queue is an `event.Queue` that owns its
storage in an arena, the token you register comes back in each `event.Event`,
and `wait` returns the ready events instead of filling your array.

```dyn
// Before
queue := try net.event_queue()
defer net.close(queue)
try net.event_add(queue, descriptor, net.EventReadable, 42)
events: [16]net.Event
count := try net.event_wait(queue, events[..], 1000)
for i in 0..count {
  if net.event_data(&events[i]) == 42 && (net.event_events(&events[i]) & net.EventReadable) != 0 {
    handle()
  }
}

// After
queue := try event.open(arena, 16)
defer event.close(&queue)
try event.add(&queue, descriptor, event.Readable, 42)
ready := try event.wait(scratch, &queue, 1000)
for item in ready {
  if item.token == 42 && (item.events & event.Readable) != 0 {
    handle()
  }
}
```

`event.modify(&queue, descriptor, events, token)` and
`event.remove(&queue, descriptor)` replace `net.event_modify` and
`net.event_remove`. `net.event`, `event_events`, `event_data`,
`event_control`, `net.Event`, `EventAdd`, `EventModify` and `EventRemove` are
gone with nothing to replace them. `net.EventEdgeTriggered` is gone too:
`std/event` is level-triggered, so read until `WouldBlock` or wait again.
Give `event.wait` a scratch arena separate from the queue's and rewind it
between batches.

## 2. `std/os/wasi/raw`: use `std/os/wasi`

`dyn fix` rewrites `raw.read` to `wasi.read_raw` and `raw.write` to
`wasi.write_raw` (the same arguments), adds `use "std/os/wasi"` and deletes the
old `use`:

```dyn
// Before
use raw "std/os/wasi/raw"
_ = raw.write(1, #cast(rawptr, &text[0]), text.len, &count)

// After
use "std/os/wasi"
_ = wasi.write_raw(1, #cast(rawptr, &text[0]), text.len, &count)
```

`wasi.write(fd, bytes)` and `wasi.read(fd, bytes)` take slices and return
`usize!io.IoErr`; prefer them, or `std/io`.

## 3. `std/os/linux` process calls: use `std/os/unix` or `std/process`

The process start and wait calls Linux and macOS share live in `std/os/unix`.
`dyn fix` rewrites `wait`, `exited`, `exit_status`, `signaled`,
`termination_signal`, `send_signal`, `Waited` and `SpawnOptions` (now
`unix.StartOptions`, which adds `session`):

```dyn
// Before
use os "std/os/linux"
waited := try os.wait(child, false)
if os.exited(waited.wait_status) { code = os.exit_status(waited.wait_status) }

// After
use "std/os/unix"
waited := try unix.wait(child, false)
if unix.exited(waited.wait_status) { code = unix.exit_status(waited.wait_status) }
```

By hand:

- `os.spawn_environment(arena, path, arguments, environment, options)` and
  `os.spawn(arena, path, arguments, options)` become
  `unix.spawn(arena, path, arguments, environment, unix.StartOptions{...})`
  (pass an empty slice for no environment). `process.spawn` is the portable
  call and usually the better one.
- `try os.close_descriptor(descriptor)` becomes
  `unix.close_descriptor(descriptor)`, which returns nothing: a failed close
  cannot be retried safely, so there is nothing to handle. Drop the `try` or
  `catch`.

`dyn fix` leaves the `use os "std/os/linux"` line; delete it when nothing else
in the file uses it.

## 4. `process.pipe()`: use `process.open_pipe`

`pipe()` chose different ends per platform (the read end nonblocking on Linux
and macOS, both blocking on Windows). Say which you want:

```dyn
// Before
pipe := try process.pipe()

// After: what pipe() gave on Linux and macOS
pipe := try process.open_pipe(process.PipeOptions{ nonblocking_input: true })
// After: both ends block, what pipe() gave on Windows
pipe := try process.open_pipe(process.PipeOptions{})
```

`close_pipe`, `read_pipe` and `write_pipe` are unchanged.

## 5. Smaller removals

- `std/os/macos` and `std/os/windows` `has_native_threads`: removed;
  `std/thread` starts threads on every target that has them.
- `std/os/windows` `job_create_raw`, `job_limit_raw`, `environment_raw` and
  `set_last_error_raw` are private now. Use `job_kill_on_close()`,
  `environment_get(name, destination)` or `std/process`, or declare the
  import in your own module.

## 6. New, no migration needed

- `time.monotonic_milliseconds()`: the monotonic clock in whole milliseconds.
- `time.deadline_remaining_milliseconds(deadline)`: what is left of a deadline,
  rounded up, as an i32 poll timeout; `net.poll` and `event.wait` resume
  interrupted waits with it.
- `fmt.write_u64_hex(&buffer, value)`: lowercase hexadecimal into a
  `fmt.Buffer`, no arena.
- `std/os/windows` `process_id()`.
- On Windows, `fs.directory_next` returns names with an unpaired surrogate as
  WTF-8 (the surrogate's three-byte form) instead of cutting them short.
  Such a name cannot be passed back to `std/fs` yet: its paths must be UTF-8.
