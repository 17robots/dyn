/* std and vendor members removed before the freeze, with what replaces them.
   A use of one reports the hint instead of "no pub member". rename is set
   only when the replacement is the same module's member taking the same
   arguments, so `dyn fix` can swap the name and nothing else. module is
   the SDK path the alias was imported from. A member that moved to another
   module goes in moved_apis below instead. Whole modules that moved or went
   away are in removed_modules.inc. */
typedef struct RemovedApi {
  const char *module, *member, *rename, *hint;
} RemovedApi;
static const RemovedApi removed_apis[] = {
  /* std/mem: the lean arena core */
  {"std/mem", "push_bytes_uninit", "push_bytes", "use mem.push_bytes(arena, count)"},
  {"std/mem", "arena_remaining", "arena_room", "use mem.arena_room(arena), the largest push that cannot run out"},
  {"std/mem", "arena_push", NULL, "use mem.push(T, arena), mem.push_array(T, arena, count) or mem.push_bytes(arena, count)"},
  {"std/mem", "arena_push_uninit", NULL, "use mem.push_bytes(arena, count), or mem.push_array(T, arena, count) for typed storage"},
  {"std/mem", "arena_push_array", NULL, "use mem.push_array(T, arena, count)"},
  {"std/mem", "push_array_init", NULL, "use mem.push_array(T, arena, count) and set the fields"},
  {"std/mem", "try_push", NULL, "use mem.push(T, arena); running out panics, so size the arena for the work"},
  {"std/mem", "try_push_array", NULL, "use mem.push_array(T, arena, count); running out panics, so size the arena for the work"},
  {"std/mem", "arena_try_push", NULL, "use mem.push_bytes(arena, count) or a typed push; running out panics"},
  {"std/mem", "arena_try_push_uninit", NULL, "use mem.push_bytes(arena, count); running out panics"},
  {"std/mem", "arena_try_alloc", NULL, "use mem.arena_alloc(block_size); it panics when the OS refuses memory"},
  {"std/mem", "arena_try_alloc_bounded", NULL, "use source := mem.pages(limit), source.block_size = block, mem.arena_from_source(source)"},
  {"std/mem", "arena_alloc_bounded", NULL, "use source := mem.pages(limit), source.block_size = block, mem.arena_from_source(source)"},
  {"std/mem", "arena_sub", NULL, "use mem.arena_from_source(mem.within(parent, limit))"},
  {"std/mem", "arena_try_extend", NULL, "grow with std/bytes/builder or std/container/array"},
  {"std/mem", "arena_snapshot", NULL, "use mem.arena_used(arena)"},
  {"std/mem", "ArenaSnapshot", NULL, "use mem.arena_used(arena)"},
  {"std/mem", "arena_capacity", NULL, "use mem.arena_used(arena) and mem.arena_room(arena)"},
  {"std/mem", "arena_start", NULL, "an arena's first position is mem.ArenaHeader"},
  {"std/mem", "ErrorKind", NULL, "arena pushes panic when the arena runs out; there is no error kind"},
  {"std/mem", "Allocation", NULL, "arena pushes panic when the arena runs out; use mem.push_bytes(arena, count)"},
  {"std/mem", "ArenaAllocation", NULL, "use mem.arena_alloc(block_size)"},
  {"std/mem", "append_grow", NULL, "use std/container/array, or std/bytes/builder for bytes"},
  {"std/mem", "append_many_grow", NULL, "use std/container/array, or builder.append_grow for bytes"},
  {"std/mem", "try_append", NULL, "use std/container/array; running out panics"},
  {"std/mem", "scratch_begin", NULL, "take mem.arena_mark(scratch) and defer mem.arena_rewind(scratch, mark)"},
  {"std/mem", "scratch_end", NULL, "rewind the scratch arena to the mark taken on entry"},
  {"std/mem", "Scratch", NULL, "pass a second arena and rewind it to a mark"},
  {"std/mem", "Frames", NULL, "keep two arenas and swap them each frame, resetting the new current one"},
  {"std/mem", "frames_create", NULL, "keep two arenas and swap them each frame"},
  {"std/mem", "frame_current", NULL, "keep two arenas and swap them each frame"},
  {"std/mem", "frame_previous", NULL, "keep two arenas and swap them each frame"},
  {"std/mem", "frame_advance", NULL, "swap the two arenas and mem.arena_reset the new current one"},
  {"std/mem", "frames_release", NULL, "mem.arena_release both arenas"},
  {"std/mem", "trial_size", NULL, "cap a size guess with mem.arena_room(arena)"},
  {"std/mem", "trial_next", NULL, "double the size and cap it with mem.arena_room(arena)"},
  {"std/mem", "size_for", NULL, "mem.push_array(T, arena, count) checks the size itself"},
  {"std/mem", "SizeResult", NULL, "mem.push_array(T, arena, count) checks the size itself"},
  /* std/io: failure is a returned io.IoErr */
  {"std/io", "write_all", NULL, "use io.write(writer, bytes), which writes everything"},
  {"std/io", "Failure", NULL, "fallible calls return T!io.IoErr; catch err gives the io.IoErr"},
  {"std/io", "Result", NULL, "io calls return T!io.IoErr: use try or catch"},
  {"std/io", "Bytes", NULL, "io calls return T!io.IoErr: use try or catch"},
  {"std/io", "Count", NULL, "io calls return T!io.IoErr: use try or catch"},
  {"std/io", "Transfer", NULL, "io.read returns usize!io.IoErr and io.write !io.IoErr"},
  {"std/io", "Status", NULL, "io calls return T!io.IoErr"},
  {"std/io", "Kind", NULL, "match the io.IoErr variants with case"},
  {"std/io", "describe", NULL, "print the io.IoErr with {} or io.text(err)"},
  {"std/io", "kind_text", NULL, "use io.text(err)"},
  {"std/io", "failed", NULL, "use try or catch on the call"},
  {"std/io", "complete", NULL, "io calls return T!io.IoErr: use try or catch"},
  {"std/io", "failure_if", NULL, "fail with an io.IoErr: fail .InvalidInput"},
  {"std/io", "read_transfer", NULL, "use io.read(reader, buffer)"},
  {"std/io", "write_transfer", NULL, "use io.write(writer, bytes)"},
  {"std/io", "read_exact_transfer", NULL, "use io.read_exact(reader, buffer)"},
  {"std/io", "from_transfer", NULL, "pass the failure up with try"},
  /* std/parse and std/encoding */
  {"std/parse", "Result", NULL, "decoders return T!parse.ParseErr"},
  {"std/parse", "malformed", NULL, "fail with parse.ParseErr.Invalid(offset)"},
  {"std/parse", "failed_at", NULL, "fail with a parse.ParseErr variant and the offset"},
  /* std/fs */
  {"std/fs", "Result", NULL, "fs functions return T!io.IoErr: the value, or why it failed"},
  {"std/fs", "Mapping", NULL, "fs.map returns the bytes"},
  {"std/fs", "DirectoryResult", NULL, "fs functions return T!io.IoErr: the value, or why it failed"},
  {"std/fs", "PathResult", NULL, "fs functions return T!io.IoErr: the path, or why it failed"},
  {"std/fs", "AtomicResult", NULL, "fs functions return T!io.IoErr: the value, or why it failed"},
  /* std/net, std/net/http, std/time */
  {"std/net", "Result", NULL, "net functions return T!io.IoErr"},
  {"std/net", "ConnectionResult", NULL, "net.tcp_connect_ipv4 returns Connection!io.IoErr"},
  {"std/net", "ListenerResult", NULL, "net.tcp_listen_ipv4 returns Listener!io.IoErr"},
  {"std/net/http", "Result", NULL, "http functions return T!io.IoErr"},
  {"std/net/http", "ErrorKind", NULL, "match the io.IoErr variants with case"},
  {"std/net/http", "ReceiveResult", NULL, "http.receive(&server) returns Received!io.IoErr"},
  {"std/net/http", "BodyResult", NULL, "http.respond_stream(response, options) returns Body!io.IoErr"},
  {"std/net/http", "TextResult", NULL, "http functions return []const u8!io.IoErr"},
  {"std/net/http", "DateValue", NULL, "http.parse_date returns i64!parse.ParseErr"},
  {"std/net/http", "Router", NULL, "use http.Routes(App) with http.typed_routes and http.add"},
  {"std/net/http", "router", NULL, "use http.typed_routes(storage, app) and http.add"},
  {"std/net/http", "route", NULL, "use http.add(&routes, method, pattern, handler)"},
  {"std/net/http", "dispatch", NULL, "use http.bind_routes(&routes) with std/net/http/evented"},
  {"std/net/http", "accept", NULL, "serve with std/net/http/evented"},
  {"std/net/http", "close", NULL, "serve with std/net/http/evented"},
  {"std/net/http", "Listener", NULL, "serve with std/net/http/evented"},
  {"std/time", "ClockResult", NULL, "clocks return an Instant directly"},
  {"std/time", "SleepResult", NULL, "time.sleep returns nothing"},
  {"std/time", "DurationResult", NULL, "time.elapsed returns nanoseconds"},
  {"std/time", "DeadlineResult", NULL, "deadline functions return their values"},
  {"std/time", "ExpiredResult", NULL, "deadline functions return their values"},
};

/* Members that moved to another module: module.member is now
   to_module's to_member. The message names the new module and member.
   same_arguments says the new member takes the same arguments and means
   the same, so `dyn fix` rewrites `old.member` to `new.to_member` and adds
   `use "to_module"` when the file does not import it yet; without it the
   hint says how the use changes and nothing is applied. module may be a
   removed module (removed_modules.inc): a removed module's members still
   get these. */
typedef struct MovedApi {
  const char *module, *member, *to_module, *to_member;
  bool same_arguments;
  const char *hint;
} MovedApi;
static const MovedApi moved_apis[] = {
  /* std/strings: byte searches live in std/bytes */
  {"std/strings", "equal", "std/bytes", "equal", true, NULL},
  {"std/strings", "compare", "std/bytes", "compare", true, NULL},
  {"std/strings", "find", "std/bytes", "find", true, NULL},
  {"std/strings", "find_byte", "std/bytes", "find_byte", true, NULL},
  {"std/strings", "contains", "std/bytes", "contains", true, NULL},
  {"std/strings", "starts_with", "std/bytes", "starts_with", true, NULL},
  {"std/strings", "ends_with", "std/bytes", "ends_with", true, NULL},
  /* std/bytes */
  {"std/bytes", "Builder", "std/bytes/builder", "Builder", false,
   "make one with builder.from_buffer(storage) and grow it with builder.append_grow(arena, &b, bytes)"},
  /* std/mem: growable arrays live in std/container/array */
  {"std/mem", "append", "std/container/array", "push", false, "array.init(&items, arena), then array.push(&items, value)"},
  {"std/mem", "append_many", "std/container/array", "push_all", false, "array.push_all(&items, values)"},
};

/* Names other languages use for std functions, and the Dyn function to use
   instead. A use reports the hint, and a suggestion (never applied by dyn
   fix: arguments usually differ) when a same-module function replaces it. */
static const RemovedApi foreign_names[] = {
  {"std/fs", "list_dir", "list", "Dyn calls it fs.list(arena, path), which returns the entries"},
  {"std/fs", "read_dir", "list", "Dyn calls it fs.list(arena, path), which returns the entries"},
  {"std/fs", "readdir", "list", "Dyn calls it fs.list(arena, path), which returns the entries"},
  {"std/fs", "list_directory", "list", "Dyn calls it fs.list(arena, path), which returns the entries"},
  {"std/fs", "create_dir", "make_directory", "Dyn calls it fs.make_directory(path); an existing directory is fine"},
  {"std/fs", "create_dir_all", "make_directory", "Dyn calls it fs.make_directory(path); an existing directory is fine"},
  {"std/fs", "mkdir", "make_directory", "Dyn calls it fs.make_directory(path); an existing directory is fine"},
  {"std/fs", "mkdir_all", "make_directory", "Dyn calls it fs.make_directory(path); an existing directory is fine"},
  {"std/fs", "make_dir", "make_directory", "Dyn calls it fs.make_directory(path); an existing directory is fine"},
  {"std/fs", "remove_file", "remove", "Dyn calls it fs.remove(path)"},
  {"std/fs", "unlink", "remove", "Dyn calls it fs.remove(path)"},
  {"std/fs", "delete", "remove", "Dyn calls it fs.remove(path)"},
  {"std/fs", "remove_dir_all", "remove_tree", "Dyn calls it fs.remove_tree(path, frames, scratch)"},
  {"std/fs", "exists", "metadata", "use fs.metadata(path): a missing path fails with io.IoErr.NotFound"},
  {"std/fs", "stat", "metadata", "Dyn calls it fs.metadata(path)"},
  {"std/fs", "read_file", "read_all", "Dyn calls it fs.read_all(arena, path, maximum)"},
  {"std/fs", "read_to_string", "read_all", "Dyn calls it fs.read_all(arena, path, maximum)"},
  {"std/fs", "read_to_end", "read_all", "Dyn calls it fs.read_all(arena, path, maximum)"},
  {"std/fs", "write_file", "write_all", "Dyn calls it fs.write_all(path, bytes)"},
  {"std/fs", "copy", "copy_file", "Dyn calls it fs.copy_file(from, to, scratch)"},
  {"std/fs", "move", "rename", "Dyn calls it fs.rename(from, to)"},
  {"std/fs", "open_file", "open", "Dyn calls it fs.open(path)"},
  {"std/fs", "create_file", "create", "Dyn calls it fs.create(path)"},
  {"std/fs", "stdin", NULL, "standard input is io.stdin() in std/io; read lines with bufio.reader(io.stdin(), storage)"},
  {"std/fs", "borrow_handle", NULL, "standard input is io.stdin() in std/io; read lines with bufio.reader(io.stdin(), storage)"},
  {"std/io", "read_line", NULL, "use bufio.read_line(&reader) with reader := bufio.reader(io.stdin(), storage)"},
  {"std/io", "readline", NULL, "use bufio.read_line(&reader) with reader := bufio.reader(io.stdin(), storage)"},
  {"std/io", "printf", "print", "Dyn calls it io.print(\"{} items\", count); templates use {}"},
  {"std/strings", "lines", NULL, "use strings.split(arena, text, \"\\n\")"},
  {"std/strings", "split_lines", NULL, "use strings.split(arena, text, \"\\n\")"},
  {"std/strings", "to_lower", "ascii_to_lower", "Dyn calls it strings.ascii_to_lower"},
  {"std/strings", "to_upper", "ascii_to_upper", "Dyn calls it strings.ascii_to_upper"},
  {"std/strings", "concat", "format", "use strings.format(arena, \"{}{}\", a, b) or strings.join"},
  {"std/process", "args", NULL, "use process.start().args"},
  {"std/process", "argv", NULL, "use process.start().args"},
  {"std/process", "exit", NULL, "return the exit status from fn main() i32"},
  {"std/encoding/json", "decode", "parse", "Dyn calls it json.parse(arena, text)"},
  {"std/encoding/json", "loads", "parse", "Dyn calls it json.parse(arena, text)"},
  {"std/encoding/json", "unmarshal", "parse", "Dyn calls it json.parse(arena, text)"},
};

