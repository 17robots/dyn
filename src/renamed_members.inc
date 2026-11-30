/* Struct fields and enum variants a library renamed, for sema.c: a use of
   the old name reports the new one, and `dyn fix` writes it. module is the
   SDK path of the module that declares type (a struct or enum), and variant
   says which kind of member old is. Add a row in the change that renames
   the member. See docs/guide/stability.md#moving-std-modules.

   Tests add rows through DYN_TEST_MOVES, as for removed_modules.inc:
     field|MODULE|TYPE|OLD|NEW
     variant|MODULE|TYPE|OLD|NEW
   The first row is a placeholder. */
typedef struct RenamedMember {
  const char *module, *type, *old, *renamed;
  bool variant;
} RenamedMember;
static const RenamedMember renamed_members[] = {
  {NULL, NULL, NULL, NULL, false},
  {"heap/encoding/mdesk", "Kind", "Nil", "Missing", true},
  {"heap/compress/deflate", "Progress", "done", "ended", false},
  /* Sticky failures are failed plus failure */
  {"heap/encoding/cbor", "Reader", "error", "failure", false},
  {"heap/encoding/msgpack", "Reader", "error", "failure", false},
  {"heap/encoding/protobuf", "Reader", "error", "failure", false},
  {"std/fs/watch", "Watcher", "error", "failure", false},
  {"heap/encoding/ini", "Scanner", "error_line", "line", false},
  /* ended is the one end-of-input flag */
  {"std/net/http", "ChunkStep", "done", "ended", false},
  {"std/net/http", "Parts", "done", "closing_seen", false},
  {"heap/encoding/csv", "Scanner", "finished", "final_returned", false},
  {"heap/encoding/csv", "StreamScanner", "finished", "final_returned", false},
};
