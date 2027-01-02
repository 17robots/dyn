#include "dyn.h"
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef DYN_VERSION
#define DYN_VERSION "0.1.0-dev"
#endif

void dyn_cli_usage_short(void) {
  fputs(
      "Dyn compiler (" DYN_VERSION ")\n\n"
      "Usage: dyn <command> [options] [directory|file.dyn]\n\n"
      "Common commands:\n"
      "  new <dir>    create a new starter Dyn project (alias of init <dir>)\n"
      "  init [dir]   initialize a Dyn project in [dir] (--lib or --web)\n"
      "  run          build and run the current project or FILE.dyn\n"
      "  build        compile an executable, object, or shared library\n"
      "  check        parse and type-check without building\n"
      "  test         run test_* functions (use ./... or -r for sub-modules)\n"
      "  fmt          format Dyn source files (--check, --diff, -r)\n"
      "  vet / fix    lint suspicious code or apply mechanical fixes\n"
      "  docs / doc   inspect or search module documentation\n"
      "  add / remove manage dependencies in dyn.dcf (and dyn get)\n\n"
      "Run 'dyn help' for all commands and flags, or 'dyn help <command>'.\n",
      stdout);
}

void dyn_cli_help(const char *command) {
  if (command && *command) {
    if (!strcmp(command, "init")) {
      puts("Usage: dyn init [--lib | --web] [directory]\n\n"
           "Create a starter Dyn project (dyn.dcf, main.dyn, main_test.dyn, .gitignore, .gitattributes).\n"
           "Options: --lib (library module with lib.dyn and lib_test.dyn)\n"
           "         --web (starter HTTP server using std/net/http and evented.listen_router)");
      return;
    }
    if (!strcmp(command, "new")) {
      puts("Usage: dyn new [--lib | --web] <directory>\n\n"
           "Create a new starter Dyn project in <directory> (alias of dyn init <directory>).\n"
           "Options: --lib (library module with lib.dyn and lib_test.dyn)\n"
           "         --web (starter HTTP server using std/net/http and evented.listen_router)");
      return;
    }
    if (!strcmp(command, "check")) {
      puts("Usage: dyn check [options] [directory|file.dyn]\n\n"
           "Parse and type-check a module (default '.'), including its *_test.dyn files, without building.\n"
           "Options: --strict  --watch  --overlay <target>=<file>  --overlay-dir <dir>\n"
           "         --target <t>  --targets <a,b>  --all-targets  --diagnostics json  --quiet  --timings\n\n"
           "--strict also runs dyn vet --raw: every finding fails.");
      return;
    }
    if (!strcmp(command, "fix")) {
      puts("Usage: dyn fix [options] [directory|file.dyn]\n\n"
           "Apply mechanical fixes reported by check (and vet with --vet), then re-check (default '.').\n"
           "Options: --vet  --dry-run  --target <t>  --targets <a,b>  --all-targets  --quiet");
      return;
    }
    if (!strcmp(command, "vet")) {
      puts("Usage: dyn vet [options] [directory|file.dyn]\n\n"
           "Check a module (default '.', including *_test.dyn) and report suspicious code.\n"
           "Options: --raw  --caps  --strict  --target <t>  --diagnostics json  --quiet\n\n"
           "--raw also lists raw code: #slice, pointer casts, untagged union fields.\n"
           "--caps prints the capability summary (fs, net, process, env, ffi, raw) of every dependency in deps/.\n"
           "--strict is --raw: every finding fails.");
      return;
    }
    if (!strcmp(command, "fmt")) {
      puts("Usage: dyn fmt [--check|--diff] [-r|--recursive] [directory|./...|file.dyn|-]\n\n"
           "Canonicalize Dyn source layout (including *_test.dyn and nested module directories, default '.').\n"
           "Pass '-' or '--stdin' to read source from stdin and write formatted output to stdout.\n"
           "Options: -r, --recursive  walk nested directories (default for directories; skips .*, deps, build, node_modules, target)\n"
           "         --stdin  --check (exit 1 if unformatted)  --diff (print unified diff without writing)");
      return;
    }
    if (!strcmp(command, "docs") || !strcmp(command, "doc")) {
      puts("Usage: dyn docs [--json] [--search <query>] [module|directory|file.dyn]\n"
           "       dyn doc  (alias of dyn docs)\n\n"
           "With no arguments, list all SDK modules. With --search <query>, search SDK modules and pub declarations.");
      return;
    }
    if (!strcmp(command, "query")) {
      puts("Usage: dyn query [options] [directory|file.dyn]\n\n"
           "Export semantic program index (including type references and sig/body hashes) as JSON (default '.').\n"
           "Options: --symbol <name>  --callers <fn>  --file <path-or-substring>  --body  --no-cache");
      return;
    }
    if (!strcmp(command, "rename")) {
      puts("Usage: dyn rename <old-name> <new-name> [directory|file.dyn] [options]\n\n"
           "Semantically rename a top-level symbol across all files in a Dyn project and format touched files.\n"
           "Options: --file <substr>  --dry-run  --quiet");
      return;
    }
    if (!strcmp(command, "build")) {
      puts("Usage: dyn build [options] [directory|file.dyn]\n\n"
           "Options: --debug  --release  -o, --output <path>  --watch  --target <t>  --no-cache\n"
           "         --no-check-overflow  --check-memory  --race  --strict  --no-float  --pie  --no-pie  --link <file>");
      return;
    }
    if (!strcmp(command, "run")) {
      puts("Usage: dyn run [options] [directory|file.dyn] [--] [program-args...]\n\n"
           "Options: --debug  --release  --watch  --target <t>  --no-cache  --link <file>\n"
           "         --no-check-overflow  --check-memory  --race  --strict  --no-float  --quiet  --verbose  --timings");
      return;
    }
    if (!strcmp(command, "test")) {
      puts("Usage: dyn test [options] [directory|./...|file_test.dyn]\n\n"
           "Discover and run test_* functions (including *_test.dyn; default '.').\n"
           "Use './...' or '-r'/'--recursive' to discover and run all test modules under a directory.\n"
           "Options: -r, --recursive  --filter <substring>  --jobs <1..256>  --nocapture  --verbose\n"
           "         --json  --cached (or DYN_TEST_CACHE=1)  --no-cache  --overlay <target>=<file>  --overlay-dir <dir>\n"
           "         --seed <n>  --watch  --update  --release  --check-memory  --race  --strict");
      return;
    }
    if (!strcmp(command, "bench")) {
      puts("Usage: dyn bench [options] [directory]\n\n"
           "Discover and run bench_* benchmarks in release mode (default '.').\n"
           "Options: --filter <substring>  --iterations <count>  --budget <file>  --update  --quiet  --verbose");
      return;
    }
    if (!strcmp(command, "fuzz")) {
      puts("Usage: dyn fuzz [options] [directory]\n\n"
           "Discover and run fuzz_* targets with mutation inputs (default '.').\n"
           "Options: --filter <substring>  --iterations <count>  --seed <n>  --release  --check-memory  --race");
      return;
    }
    if (!strcmp(command, "get")) {
      puts("Usage: dyn get [options] [directory]\n\n"
           "Fetch dyn.dcf's dependencies into deps/, pinned by content hash in dyn.lock.\n"
           "Options: -u, --update [name]  --offline  --check  --schema  --lock-schema");
      return;
    }
    if (!strcmp(command, "add")) {
      puts("Usage: dyn add <git-url|archive> [name] [--as <name>] [--rev <rev>] [--dir <dir>] [--sha256 <hex>] [--no-get]\n\n"
           "Add or update a git or archive dependency entry in dyn.dcf and run dyn get (unless --no-get).\n"
           "Options: --as, --name <name>  override the derived dependency name\n"
           "         --rev <rev>          pin a git tag, branch, or commit\n"
           "         --dir <dir>          subdirectory inside the repository or archive\n"
           "         --sha256 <hex>       expected SHA-256 hex digest (archives only)\n"
           "         --no-get             update dyn.dcf without fetching into deps/");
      return;
    }
    if (!strcmp(command, "remove") || !strcmp(command, "rm")) {
      puts("Usage: dyn remove <name>\n"
           "       dyn rm <name>  (alias of dyn remove)\n\n"
           "Remove a dependency entry from dyn.dcf (and delete deps/<name> if present).");
      return;
    }
    if (!strcmp(command, "doctor")) {
      puts("Usage: dyn doctor [--json]\n\n"
           "Check dyn binary, SDK/std libraries, C compiler, dcf, and git availability.\n"
           "Exits 0 if healthy, 1 otherwise.\n"
           "Options: --json  emit machine-readable JSON diagnostics");
      return;
    }
    if (!strcmp(command, "completions")) {
      puts("Usage: dyn completions <bash|zsh|fish>\n\n"
           "Print a shell completion script for dyn to stdout.");
      return;
    }
    if (!strcmp(command, "version")) {
      puts("Usage: dyn version | dyn -V | dyn --version\n\n"
           "Print the compiler version.");
      return;
    }
    if (!strcmp(command, "lsp")) {
      puts("Usage: dyn lsp [--target <t>]\n\n"
           "Run the Dyn Language Server Protocol (LSP) server over stdio.");
      return;
    }
    if (!strcmp(command, "cache")) {
      puts("Usage: dyn cache [stats | clean]\n\n"
           "Inspect or clean the shared compilation cache (default: stats).");
      return;
    }
    if (!strcmp(command, "guide")) {
      puts("Usage: dyn guide [--brief] [topic]\n\n"
           "Print the built-in Dyn language guide, a one-page --brief overview, or a specific topic.");
      return;
    }
    if (!strcmp(command, "bind")) {
      puts("Usage: dyn bind [options] <header.h>\n\n"
           "Generate Dyn FFI declarations from a C11 header.\n"
           "Options: -o, --output <path>  -I, --include <dir>  -D, --define <NAME[=VAL]>\n"
           "         --report <json>  --verify-layout <target>  --run-layout  --cc <cmd>  --dyn <path>");
      return;
    }
    if (!strcmp(command, "sandbox")) {
      puts("Usage: dyn sandbox [options] <file.dyn>\n\n"
           "Compile and run a Dyn source file in a Linux Bubblewrap + libseccomp sandbox (fail-closed).\n"
           "Options: --check  --fmt  --read <dir>  --write <dir>  --net  --env <NAME>  --run <bin>\n"
           "         --max-mem <MB>  --max-time <sec>  --dyn <path>  --sdk <dir>  --runtimes <dir>");
      return;
    }
    if (!strcmp(command, "merge-driver")) {
      puts("Usage: dyn merge-driver <base> <ours> <theirs> [-o <path>]\n\n"
           "AST-aware 3-way merge driver for Dyn source files (for Git and jj).\n"
           "Merges disjoint `use` imports, directives, and top-level declarations cleanly.\n"
           "Options: -o, --output <path>  --label-ours <L>  --label-theirs <L>");
      return;
    }
  }
  fputs(
      "Dyn compiler\n\n"
      "Usage: dyn <command> [options] [directory|file.dyn]\n\n"
      "Core Commands:\n"
      "  new      create a new starter Dyn project in <dir> (alias of init <dir>)\n"
      "  init     create a starter Dyn project (--lib or --web)\n"
      "  run      build and run an executable module (cached for fast re-runs)\n"
      "  FILE.dyn run a script directly (or via #!/usr/bin/env dyn)\n"
      "  build    compile an executable, object, or shared library\n"
      "  check    parse and type-check a module without building\n"
      "  fix      apply mechanical fixes reported by check (--vet for vet warnings), then re-check\n\n"
      "Testing & Quality:\n"
      "  test     discover and run test_* functions (./... or -r for sub-modules)\n"
      "  bench    discover and run bench_* benchmarks in release mode\n"
      "  fuzz     discover and run fuzz_* targets with mutation inputs\n"
      "  vet      check module and report suspicious code (--raw, --caps, --strict)\n"
      "  fmt      canonicalize source layout (--check, --diff, -r, --stdin / -)\n\n"
      "Docs & Tooling:\n"
      "  docs         print public declarations (Markdown or --json), or list/search SDK modules (alias: doc)\n"
      "  guide        print the built-in guide (--brief for one page, or a topic)\n"
      "  query        export semantic program index as JSON (--symbol, --callers, --file, --body)\n"
      "  rename       semantically rename a top-level symbol across a project\n"
      "  lsp          run the stdio Language Server Protocol (LSP) server\n"
      "  get          fetch dyn.dcf dependencies into deps/, pinned in dyn.lock (-u, --offline, --check)\n"
      "  add          add a git or archive dependency to dyn.dcf and fetch (--as, --rev, --dir, --no-get)\n"
      "  remove       remove a dependency from dyn.dcf and deps/ (alias: rm)\n"
      "  doctor       check compiler, SDK/std, optional C compiler, dcf, and git health (--json)\n"
      "  completions  print shell completions for bash, zsh, or fish\n"
      "  bind         generate Dyn FFI declarations from a C11 header (-I, -D, --report, --verify-layout)\n"
      "  sandbox      compile and run a source file in a Linux Bubblewrap + seccomp sandbox\n"
      "  merge-driver AST-aware 3-way merge driver for Git and jj (<base> <ours> <theirs>)\n"
      "  cache        inspect or clean the shared compilation cache\n"
      "  help         show help (dyn help <command>)\n"
      "  version      show compiler version (-V, --version)\n\n",
      stdout);
  fputs(
      "Common Build & Global Flags:\n"
      "  -o, --output <path>   write output binary/artifact to <path>\n"
      "  --debug | --release   select debug (default) or optimized release build\n"
      "  --debug-info          emit debug info (DWARF/PDB/dSYM)\n"
      "  --watch               re-run check/build/run/test when source files change\n"
      "  --strict              build/run/test: overflow + --check-memory + --race; check/vet: vet --raw\n"
      "  --no-cache            bypass the shared compilation cache\n"
      "  --overlay <dst>=<src> overlay an in-memory .dyn file without mutating the tree (repeatable)\n"
      "  --overlay-dir <dir>   overlay all .dyn files from <dir> onto matching relative paths\n"
      "  --diagnostics json    emit machine-readable JSON diagnostics\n"
      "  --quiet | --verbose   control diagnostic verbosity (--timings prints pass timings)\n\n"
      "Testing & Command Flags:\n"
      "  -r, --recursive       discover nested modules recursively (dyn test, dyn fmt)\n"
      "  --nocapture           print stdout/stderr of passing tests (dyn test)\n"
      "  --filter <substring>  filter test_*/bench_*/fuzz_* targets by name\n"
      "  --iterations <count>  iteration count for dyn bench / dyn fuzz\n"
      "  --seed <u64>          deterministic seed for dyn test / dyn fuzz (sets DYN_SEED)\n"
      "  --budget <file>       enforce per-op alloc/byte regression budget in dyn bench\n"
      "  --update              update test snapshots (dyn test) or bench budgets (dyn bench)\n"
      "  --check | --diff      verify or diff formatting (dyn fmt); --vet / --dry-run (dyn fix)\n"
      "  --json | --search     docs output/search (dyn docs); --symbol/--callers/--file (dyn query)\n\n"
      "Advanced & Target Flags:\n"
      "  --target <name>       cross-compile (e.g. x86_64-linux, aarch64-macos, x86_64-windows, wasm32-wasi, riscv64-none)\n"
      "  --targets <a,b,...>   check/fix across multiple targets (--all-targets checks every target)\n"
      "  --emit-object | --emit-asm | --emit-ir | --emit-c | --emit-header\n"
      "  --no-link | --shared | --pie | --no-pie | --strip\n"
      "  --jobs <1..256>       parallel compilation workers (--max-work <n> caps frontend work)\n"
      "  --cpu <generic|native>  --opt-level <1|2|3>  --fp-contract=<off|fast>  --opt-remarks\n"
      "  --no-check-overflow   allow wrapping arithmetic (overflow panics by default)\n"
      "  --check-memory        fault on use-after-rewind/return, poison freed memory, check affinity/leaks\n"
      "  --race                instrument shared memory for dynamic data-race detection\n"
      "  --no-float            reject floating-point code (uses no FP/SIMD registers)\n"
      "  --sample-profile <f>  --profile-generate <f>  --profile-use <f>  (release PGO)\n"
      "  --link <file>         explicit FFI link input (object, archive, .so, or .S/.s)\n"
      "  --board <file|name>   bare metal memory layout/runtime (--runtime <dyn|none>, --linker-script <f>)\n\n"
      "Run 'dyn help <command>' for command-specific details.\n", stdout);
}

static const char *const all_known_options[] = {
  "-h", "--help", "-o", "--output",
  "--target", "--targets", "--all-targets", "--link", "--diagnostics",
  "--jobs", "--max-work", "--cpu", "--opt-level", "--opt-remarks",
  "--fp-contract", "--fp-contract=fast", "--fp-contract=off",
  "--sample-profile", "--profile-generate", "--profile-use",
  "--filter", "--iterations", "--seed", "--budget", "-r", "--recursive", "--nocapture",
  "--board", "--runtime", "--linker-script",
  "--search", "--symbol", "--callers", "--file", "--body", "--cached",
  "--overlay", "--overlay-dir",
  "--no-check-overflow", "--no-float", "--check-memory",
  "--race", "--region-stats", "--debug", "--release", "--debug-info",
  "--raw", "--caps", "--strict", "--quiet", "--verbose", "--timings",
  "--no-cache", "--watch", "--update", "--json", "--check", "--diff",
  "--stdin", "--dry-run", "--vet", "--brief", "--runtime-support",
  "--emit-ir", "--emit-c", "--emit-header", "--emit-object", "--emit-asm",
  "--no-link", "--shared", "--pie", "--no-pie", "--strip"
};

static const char *strip_leading_dashes(const char *s) {
  while (*s == '-') ++s;
  return s;
}

void dyn_cli_unknown_option(const char *command, const char *option, const char *const *known, size_t count) {
  if (!known || !count) {
    known = all_known_options;
    count = sizeof(all_known_options) / sizeof(all_known_options[0]);
  }
  const char *opt_name = strip_leading_dashes(option);
  size_t opt_len = strlen(opt_name);
  const char *closest = NULL;
  unsigned best = 4;
  for (size_t i = 0; i < count; ++i) {
    const char *cand = known[i];
    if (!strcmp(option, cand)) continue;
    const char *cand_name = strip_leading_dashes(cand);
    size_t cand_len = strlen(cand_name);
    if (!opt_len || !cand_len) continue;
    size_t shorter = opt_len < cand_len ? opt_len : cand_len;
    unsigned max_dist = shorter <= 5 ? 1u : (shorter <= 9 ? 2u : 3u);
    unsigned d = dyn_edit_distance(opt_name, cand_name);
    if (d > 0 && d <= max_dist && d < best) {
      best = d;
      closest = cand;
    }
  }
  if (closest)
    fprintf(stderr, "error: unknown option '%s'; did you mean '%s'?\n", option, closest);
  else
    fprintf(stderr, "error: unknown option '%s'\n", option);
  if (command && *command && command[0] != '-')
    fprintf(stderr, "Run 'dyn help %s' for usage.\n", command);
  else
    fprintf(stderr, "Run 'dyn help' for usage.\n");
}

/* A first argument that is no command but a .dyn file, or a file that
   starts with #!: the script form of run. */
static bool dyn_cli_script(const char *word) {
  static const char *commands[] = {"check", "fix", "vet", "build", "run", "test", "bench", "fuzz", "fmt",
                                   "docs", "doc", "guide", "query", "lsp", "cache", "help", "version", "get", "add",
                                   "remove", "rm", "init", "new", "bind", "sandbox", "merge-driver", "rename", "doctor", "completions"};
  for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); ++i)
    if (!strcmp(word, commands[i])) return false;
  if (word[0] == '-') return false;
  size_t length = strlen(word);
  FILE *file = fopen(word, "rb");
  if (!file) return false;
  char start[2] = {0};
  bool shebang = fread(start, 1, 2, file) == 2 && start[0] == '#' && start[1] == '!';
  fclose(file);
  return shebang || (length > 4 && !strcmp(word + length - 4, ".dyn"));
}

static bool is_run_compiler_option(const char *a) {
  static const char *const opts[] = {
    "--target", "--link", "--overlay", "--overlay-dir", "--diagnostics", "--jobs", "--max-work",
    "--cpu", "--opt-level", "--fp-contract", "--fp-contract=fast", "--fp-contract=off",
    "--sample-profile", "--profile-generate", "--profile-use",
    "--board", "--runtime", "--linker-script", "--opt-remarks",
    "--emit-ir", "--emit-c", "--emit-header", "--emit-object", "--emit-asm", "--no-link", "--shared", "--pie", "--no-pie",
    "--no-check-overflow", "--no-float", "--check-memory",
    "--race", "--region-stats", "--strict", "--watch", "--debug", "--release", "--debug-info", "--quiet",
    "--verbose", "--timings", "--no-cache", "--"
  };
  for (size_t i = 0; i < sizeof(opts) / sizeof(*opts); ++i)
    if (!strcmp(a, opts[i])) return true;
  return false;
}

static bool cli_looks_like_run_input(const char *path) {
  if (!path || !*path) return false;
  size_t len = strlen(path);
  if (len >= 5 && !strcmp(path + len - 4, ".dyn")) return true;
  return dyn_path_is_directory(path);
}

int dyn_cli_parse(int argc, char **argv, DynOptions *o) {
  memset(o, 0, sizeof(*o));
  o->debug_info = true;
  o->target = DYN_HOST_TARGET;
  if (argc < 2) return 2;
  if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
    o->command = "help";
    if (argc >= 3 && argv[2][0] != '-') o->input = argv[2];
    return 0;
  }
  if (!strcmp(argv[1], "-V") || !strcmp(argv[1], "--version")) {
    if (argc > 2) {
      fprintf(stderr, "error: unexpected argument '%s' for version\n", argv[2]);
      fprintf(stderr, "Run 'dyn help version' for usage.\n");
      return 2;
    }
    o->command = "version";
    return 0;
  }
  if (argv[1][0] == '-') {
    static const char *const top_opts[] = {"-h", "--help", "-V", "--version"};
    dyn_cli_unknown_option(NULL, argv[1], top_opts, sizeof(top_opts) / sizeof(top_opts[0]));
    return 2;
  }
  o->command = argv[1];
  if (!strcmp(o->command, "doc")) o->command = "docs";
  /* `dyn script.dyn ARGS`, which a `#!/usr/bin/env dyn` line runs: every
     word after the script is the program's. */
  if (dyn_cli_script(argv[1])) {
    o->command = "run";
    o->input = argv[1];
    o->run_arguments = argv + 2;
    o->run_argument_count = (size_t)(argc - 2);
    return 0;
  }
  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    /* After a run's input, any non-option or unknown option starts the
       program's arguments (e.g. `dyn run script.dyn --foo`). */
    if (o->input && !strcmp(o->command, "run") &&
        (a[0] != '-' || !is_run_compiler_option(a))) {
      o->run_arguments = argv + i;
      o->run_argument_count = (size_t)(argc - i);
      break;
    }
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      o->input = strcmp(o->command, "help") ? o->command : o->input;
      o->command = "help";
      return 0;
    }
    if (strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0 || strcmp(a, "--target") == 0 || strcmp(a, "--targets") == 0 || strcmp(a, "--link") == 0 || strcmp(a, "--overlay") == 0 || strcmp(a, "--overlay-dir") == 0 || strcmp(a, "--diagnostics") == 0 || strcmp(a, "--jobs") == 0 || strcmp(a, "--max-work") == 0 || strcmp(a, "--cpu") == 0 || strcmp(a, "--opt-level") == 0 || strcmp(a, "--sample-profile") == 0 || strcmp(a, "--profile-generate") == 0 || strcmp(a, "--profile-use") == 0 || strcmp(a, "--filter") == 0 || strcmp(a, "--iterations") == 0 || strcmp(a, "--seed") == 0 || strcmp(a, "--budget") == 0 || strcmp(a, "--board") == 0 || strcmp(a, "--runtime") == 0 || strcmp(a, "--linker-script") == 0 || strcmp(a, "--search") == 0 || strcmp(a, "--symbol") == 0 || strcmp(a, "--callers") == 0 || strcmp(a, "--file") == 0) {
      if (++i >= argc) {
        fprintf(stderr, "error: %s requires a value\n", a);
        return 2;
      }
      if (strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0) o->output = argv[i];
      else if (strcmp(a, "--symbol") == 0) o->query_symbol = argv[i];
      else if (strcmp(a, "--callers") == 0) o->query_callers = argv[i];
      else if (strcmp(a, "--file") == 0) o->query_file = argv[i];
      else if (strcmp(a, "--overlay") == 0) {
        if (o->overlay_count >= sizeof(o->overlays) / sizeof(*o->overlays)) {
          fprintf(stderr, "error: too many --overlay entries (limit %zu)\n", sizeof(o->overlays) / sizeof(*o->overlays));
          return 2;
        }
        o->overlays[o->overlay_count++] = argv[i];
      } else if (strcmp(a, "--overlay-dir") == 0) o->overlay_dir = argv[i];
      else if (strcmp(a, "--target") == 0) {
        o->target = argv[i];
        o->target_set = true;
      } else if (strcmp(a, "--targets") == 0) o->targets = argv[i]; else if (strcmp(a, "--board") == 0) o->board_path = argv[i];
      else if (strcmp(a, "--linker-script") == 0) o->linker_script = argv[i];
      else if (strcmp(a, "--runtime") == 0) {
        if (strcmp(argv[i], "dyn") && strcmp(argv[i], "none")) {
          fprintf(stderr, "error: --runtime takes dyn or none\n");
          return 2;
        }
        o->runtime_mode = argv[i];
      }
      else if (strcmp(a, "--filter") == 0) o->filter = argv[i];
      else if (strcmp(a, "--budget") == 0) o->budget_path = argv[i];
      else if (strcmp(a, "--iterations") == 0) {
        char *end = NULL;
        errno = 0;
        unsigned long long value = strtoull(argv[i], &end, 10);
        if (errno || argv[i][0] < '0' || argv[i][0] > '9' || *end || !value) {
          fprintf(stderr, "error: --iterations requires a positive integer\n"); return 2;
        }
        o->iterations = value;
      } else if (strcmp(a, "--seed") == 0) {
        char *end = NULL;
        errno = 0;
        unsigned long long value = strtoull(argv[i], &end, 0);
        if (errno || argv[i][0] < '0' || argv[i][0] > '9' || *end) {
          fprintf(stderr, "error: --seed requires an unsigned integer\n"); return 2;
        }
        o->seed = value;
        o->has_seed = true;
      }
      else if (strcmp(a, "--cpu") == 0) {
        if (strcmp(argv[i], "generic") && strcmp(argv[i], "native")) {
          fprintf(stderr, "error: --cpu accepts generic or native\n"); return 2;
        }
        o->optimization.native_cpu = !strcmp(argv[i], "native");
      } else if (strcmp(a, "--opt-level") == 0) {
        if (strcmp(argv[i], "1") && strcmp(argv[i], "2") && strcmp(argv[i], "3")) {
          fprintf(stderr, "error: --opt-level accepts 1, 2 or 3\n");
          return 2;
        }
        o->optimization.level = (unsigned)(argv[i][0] - '0');
      } else if (strcmp(a, "--search") == 0) {
        o->docs_search = argv[i];
      } else if (strcmp(a, "--sample-profile") == 0) {
        o->optimization.sample_profile = argv[i];
      } else if (strcmp(a, "--profile-generate") == 0) {
        o->optimization.profile_generate = argv[i];
      } else if (strcmp(a, "--profile-use") == 0) {
        o->optimization.profile_use = argv[i];
      }
      else if (strcmp(a, "--diagnostics") == 0) {
        if (strcmp(argv[i], "json")) {
          fprintf(stderr, "error: --diagnostics accepts only 'json'\n");
          return 2;
        }
        o->json_diagnostics = true;
      } else if (strcmp(a, "--max-work") == 0) {
        char *end = NULL;
        errno = 0;
        unsigned long long value = strtoull(argv[i], &end, 10);
        if (errno || argv[i][0] < '0' || argv[i][0] > '9' || *end || !value) {
          fprintf(stderr, "error: --max-work requires a positive integer\n"); return 2;
        }
        o->max_work = value;
      } else if (strcmp(a, "--jobs") == 0) {
        char *end = NULL;
        unsigned long jobs = strtoul(argv[i], &end, 10);
        if (!argv[i][0] || *end || jobs == 0 || jobs > 256) {
          fprintf(stderr, "error: --jobs requires an integer from 1 to 256\n");
          return 2;
        }
        o->jobs = (unsigned)jobs;
      } else if (o->link_input_count == 64) {
        fprintf(stderr, "error: at most 64 --link inputs are supported\n");
        return 2;
      } else o->link_inputs[o->link_input_count++] = argv[i];
    } else if (strcmp(a, "--opt-remarks") == 0) {
      o->optimization.remarks = true;
    } else if (strcmp(a, "--fp-contract=fast") == 0) {
      o->optimization.fp_contract = true;
    } else if (strcmp(a, "--fp-contract=off") == 0) {
      o->optimization.fp_contract = false;
    } else if (strcmp(a, "--fp-contract") == 0) {
      if (++i >= argc || (strcmp(argv[i], "fast") && strcmp(argv[i], "off"))) {
        fprintf(stderr, "error: --fp-contract accepts off or fast\n");
        return 2;
      }
      o->optimization.fp_contract = !strcmp(argv[i], "fast");
    } else if (strcmp(a, "--no-check-overflow") == 0) {
      o->no_check_overflow = true;
    } else if (strcmp(a, "--all-targets") == 0) {
      o->all_targets = true;
    } else if (strcmp(a, "--no-float") == 0) {
      o->optimization.no_float = true;
    } else if (strcmp(a, "--check-memory") == 0) {
      o->optimization.check_memory = true;
    } else if (strcmp(a, "--check-lifetimes") == 0) {
      fprintf(stderr, "error: --check-lifetimes is now --check-memory\n");
      return 2;
    } else if (strcmp(a, "--race") == 0) {
      o->optimization.race = true;
    } else if (strcmp(a, "--region-stats") == 0) {
      o->optimization.region_stats = true;
    } else if (strcmp(a, "--debug") == 0) {
      o->release = false;
      if (!o->debug_info_set)
        o->debug_info = true;
    } else if (strcmp(a, "--release") == 0) {
      o->release = true;
      if (!o->debug_info_set)
        o->debug_info = false;
    } else if (strcmp(a, "--debug-info") == 0) {
      o->debug_info = true;
      o->debug_info_set = true;
    } else if (strcmp(a, "--unsafe") == 0) {
      fprintf(stderr, "error: --unsafe is now --raw\n");
      return 2;
    } else if (strcmp(a, "--raw") == 0)
      o->vet_raw = true;
    else if (strcmp(a, "--caps") == 0)
      o->vet_caps = true;
    else if (strcmp(a, "--strict") == 0)
      o->strict = true;
    else if (strcmp(a, "--quiet") == 0)
      o->quiet = true;
    else if (strcmp(a, "--verbose") == 0)
      o->verbose = true;
    else if (strcmp(a, "--timings") == 0)
      o->timings = true;
    else if (strcmp(a, "--no-cache") == 0)
      o->no_cache = true;
    else if (strcmp(a, "--watch") == 0)
      o->watch = true;
    else if (strcmp(a, "--update") == 0)
      o->update_snapshots = true;
    else if (strcmp(a, "-r") == 0 || strcmp(a, "--recursive") == 0)
      o->recursive = true;
    else if (strcmp(a, "--nocapture") == 0)
      o->nocapture = true;
    else if (strcmp(a, "--cached") == 0)
      o->test_cached = true;
    else if (strcmp(a, "--json") == 0)
      o->docs_json = true;
    else if (strcmp(a, "--check") == 0)
      o->format_check = true;
    else if (strcmp(a, "--diff") == 0)
      o->format_diff = true;
    else if (strcmp(a, "--stdin") == 0 && !strcmp(o->command, "fmt"))
      o->input = "-";
    else if (strcmp(a, "-") == 0 && !strcmp(o->command, "fmt") && !o->input)
      o->input = "-";
    else if (strcmp(a, "--dry-run") == 0)
      o->fix_dry_run = true;
    else if (strcmp(a, "--vet") == 0)
      o->fix_vet = true;
    else if (strcmp(a, "--brief") == 0 && !strcmp(o->command, "guide"))
      o->guide_brief = true;
    else if (strcmp(a, "--body") == 0)
      o->query_body = true;
    else if (strcmp(a, "--runtime-support") == 0)
      o->runtime_support = true;
    else if (strcmp(a, "--emit-ir") == 0) {
      o->emit_ir = true;
    }
    else if (strcmp(a, "--emit-c") == 0) {
      o->emit_c = true;
    }
    else if (strcmp(a, "--emit-header") == 0) {
      o->emit_header = true;
    }
    else if (strcmp(a, "--emit-object") == 0)
      o->emit_object = true;
    else if (strcmp(a, "--emit-asm") == 0)
      o->emit_asm = true;
    else if (strcmp(a, "--no-link") == 0)
      o->no_link = true;
    else if (strcmp(a, "--shared") == 0)
      o->shared = true;
    else if (strcmp(a, "--pie") == 0)
      o->no_pie = false;
    else if (strcmp(a, "--no-pie") == 0)
      o->no_pie = true;
    else if (strcmp(a, "--strip") == 0)
      o->strip = true;
    else if (strcmp(a, "--") == 0 && !strcmp(o->command, "run")) {
      /* `dyn run --release -- script.dyn ARGS`: treat the word after -- as the
         input only when none came before and it looks like a .dyn file or dir;
         otherwise default input to "." and forward everything after -- to the program. */
      if (!o->input && i + 1 < argc && cli_looks_like_run_input(argv[i + 1]))
        o->input = argv[++i];
      o->run_arguments = argv + i + 1;
      o->run_argument_count = (size_t)(argc - i - 1);
      break;
    }
    else if (a[0] == '-') {
      dyn_cli_unknown_option(o->command, a, NULL, 0);
      return 2;
    } else if (!o->input)
      o->input = a;
    else {
      fprintf(stderr, "error: unexpected argument '%s'\n", a);
      return 2;
    }
  }
  if (o->emit_ir && (strcmp(o->command, "build") || o->emit_object || o->emit_asm || o->emit_c || o->emit_header ||
      o->no_link || o->runtime_support || o->link_input_count || o->release || o->strip ||
      o->debug_info_set || o->optimization.level || o->optimization.native_cpu ||
      o->optimization.sample_profile || o->optimization.profile_generate || o->optimization.profile_use ||
      o->optimization.remarks)) {
    fprintf(stderr, "error: --emit-ir requires build without code-generation, link or optimization options\n");
    return 2;
  }
  if ((o->emit_c || o->emit_header) && (strcmp(o->command, "build") || (o->emit_c && o->emit_header) ||
      o->emit_object || o->emit_asm || o->runtime_support)) {
    fprintf(stderr, "error: --emit-c and --emit-header require build without object/assembly options\n");
    return 2;
  }
  /* --strict turns on every check the command has: the run-time checks for
     a program, vet's findings and raw code for check and vet. */
  if (o->strict) {
    if (!strcmp(o->command, "check") || !strcmp(o->command, "vet")) {
      o->vet_raw = true;
    } else if (!strcmp(o->command, "build") || !strcmp(o->command, "run") || !strcmp(o->command, "test")) {
      o->no_check_overflow = false;
      o->optimization.check_memory = true;
      o->optimization.race = true;
    } else {
      fprintf(stderr, "error: --strict is for check, vet, build, run and test\n");
      return 2;
    }
  }
  /* Integer overflow panics in every build, debug and release alike, so the
     two still behave the same; --no-check-overflow opts out, and
     #wrapping(...) marks arithmetic that wraps on purpose. */
  o->optimization.check_overflow = !o->no_check_overflow;
  if (o->optimization.fp_contract && !o->release) {
    fprintf(stderr, "error: --fp-contract=fast requires --release (use #fma(...) for explicit fused multiply-add in debug and release alike)\n");
    return 2;
  }
  if (o->fix_vet && strcmp(o->command, "fix")) {
    fprintf(stderr, "error: --vet is only supported by fix\n");
    return 2;
  }
  if (o->docs_json && strcmp(o->command, "docs") && strcmp(o->command, "test")) {
    fprintf(stderr, "error: --json is only supported by docs and test\n");
    return 2;
  }
  if ((o->query_symbol || o->query_callers || o->query_file || o->query_body) && strcmp(o->command, "query")) {
    fprintf(stderr, "error: --symbol, --callers, --file and --body are only supported by query\n");
    return 2;
  }
  if ((o->overlay_count || o->overlay_dir) &&
      strcmp(o->command, "check") && strcmp(o->command, "vet") &&
      strcmp(o->command, "build") && strcmp(o->command, "run") &&
      strcmp(o->command, "test") && strcmp(o->command, "query")) {
    fprintf(stderr, "error: --overlay and --overlay-dir are for check, vet, build, run, test and query\n");
    return 2;
  }
  if (o->test_cached && strcmp(o->command, "test")) {
    fprintf(stderr, "error: --cached is only supported by test\n");
    return 2;
  }
  if (o->budget_path && strcmp(o->command, "bench")) {
    fprintf(stderr, "error: --budget is only supported by bench\n");
    return 2;
  }
  if (o->update_snapshots && strcmp(o->command, "test") && strcmp(o->command, "bench")) {
    fprintf(stderr, "error: --update is only supported by test and bench\n");
    return 2;
  }
  if (o->update_snapshots && !strcmp(o->command, "bench") && !o->budget_path) {
    fprintf(stderr, "error: --update on bench requires --budget <file>\n");
    return 2;
  }
  if (o->watch && strcmp(o->command, "check") && strcmp(o->command, "vet") &&
      strcmp(o->command, "build") && strcmp(o->command, "run") && strcmp(o->command, "test")) {
    fprintf(stderr, "error: --watch is for check, vet, build, run and test\n");
    return 2;
  }
  if (o->targets || o->all_targets) {
    if (strcmp(o->command, "check") && strcmp(o->command, "fix")) {
      fprintf(stderr, "error: --targets and --all-targets are for check and fix\n");
      return 2;
    }
    if ((o->targets && o->all_targets) || o->target_set || o->board_path) {
      fprintf(stderr, "error: give one of --target, --targets, --all-targets or --board\n");
      return 2;
    }
  }
  if (o->recursive && strcmp(o->command, "fmt") && strcmp(o->command, "test")) {
    fprintf(stderr, "error: --recursive is only supported by fmt and test\n");
    return 2;
  }
  if (o->nocapture && strcmp(o->command, "test")) {
    fprintf(stderr, "error: --nocapture is only supported by test\n");
    return 2;
  }
  if (!o->input &&
      (!strcmp(o->command, "check") || !strcmp(o->command, "vet") || !strcmp(o->command, "fix") ||
       !strcmp(o->command, "build") || !strcmp(o->command, "run") || !strcmp(o->command, "fmt") ||
       !strcmp(o->command, "query") || !strcmp(o->command, "test") || !strcmp(o->command, "bench") ||
       !strcmp(o->command, "fuzz"))) {
    o->input = ".";
  }
  return 0;
}

static void emit_bash_completions(void) {
  fputs("# bash completion for dyn\n"
        "_dyn_completions() {\n"
        "  local cur prev cmd\n"
        "  cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
        "  prev=\"${COMP_WORDS[COMP_CWORD-1]}\"\n"
        "  cmd=\"${COMP_WORDS[1]}\"\n"
        "  local commands=\"new init run build check fix vet test bench fuzz fmt docs doc guide query rename lsp get add remove rm doctor completions bind sandbox merge-driver cache help version\"\n"
        "  if [[ ${COMP_CWORD} -eq 1 ]]; then\n"
        "    COMPREPLY=( $(compgen -W \"${commands} -h --help -V --version\" -- \"${cur}\") )\n"
        "    return 0\n"
        "  fi\n"
        "  case \"${cmd}\" in\n"
        "    init|new) COMPREPLY=( $(compgen -W \"--lib --web -h --help\" -- \"${cur}\") ) ;;\n"
        "    build) COMPREPLY=( $(compgen -W \"-o --output --debug --release --debug-info --watch --strict --no-cache --target --emit-object --emit-asm --emit-ir --emit-c --emit-header --no-link --shared --pie --no-pie --jobs --cpu --opt-level --no-check-overflow --check-memory --race --no-float --link --board --runtime --linker-script --diagnostics --quiet --verbose --timings -h --help\" -- \"${cur}\") ) ;;\n"
        "    run) COMPREPLY=( $(compgen -W \"--debug --release --debug-info --watch --strict --no-cache --target --no-check-overflow --check-memory --race --no-float --link --diagnostics --quiet --verbose --timings -h --help\" -- \"${cur}\") ) ;;\n",
        stdout);
  fputs("    check) COMPREPLY=( $(compgen -W \"--strict --watch --target --targets --all-targets --diagnostics --quiet --verbose --timings --no-cache -h --help\" -- \"${cur}\") ) ;;\n"
        "    fix) COMPREPLY=( $(compgen -W \"--vet --dry-run --target --targets --all-targets --quiet -h --help\" -- \"${cur}\") ) ;;\n"
        "    vet) COMPREPLY=( $(compgen -W \"--raw --caps --strict --watch --target --diagnostics --quiet -h --help\" -- \"${cur}\") ) ;;\n"
        "    test) COMPREPLY=( $(compgen -W \"-r --recursive --filter --jobs --nocapture --json --cached --seed --watch --update --release --check-memory --race --strict --quiet --verbose -h --help\" -- \"${cur}\") ) ;;\n"
        "    bench) COMPREPLY=( $(compgen -W \"--filter --iterations --budget --update --quiet --verbose -h --help\" -- \"${cur}\") ) ;;\n"
        "    fuzz) COMPREPLY=( $(compgen -W \"--filter --iterations --seed --release --check-memory --race --quiet --verbose -h --help\" -- \"${cur}\") ) ;;\n"
        "    fmt) COMPREPLY=( $(compgen -W \"-r --recursive --check --diff --stdin -h --help\" -- \"${cur}\") ) ;;\n"
        "    docs|doc) COMPREPLY=( $(compgen -W \"--json --search -h --help\" -- \"${cur}\") ) ;;\n"
        "    guide) COMPREPLY=( $(compgen -W \"--brief -h --help\" -- \"${cur}\") ) ;;\n"
        "    query) COMPREPLY=( $(compgen -W \"--symbol --callers --file -h --help\" -- \"${cur}\") ) ;;\n"
        "    lsp) COMPREPLY=( $(compgen -W \"--target -h --help\" -- \"${cur}\") ) ;;\n"
        "    get) COMPREPLY=( $(compgen -W \"-u --update --offline --check --schema --lock-schema -h --help\" -- \"${cur}\") ) ;;\n"
        "    add) COMPREPLY=( $(compgen -W \"--as --name --rev --dir --sha256 --no-get -h --help\" -- \"${cur}\") ) ;;\n"
        "    remove|rm) COMPREPLY=( $(compgen -W \"-h --help\" -- \"${cur}\") ) ;;\n"
        "    doctor) COMPREPLY=( $(compgen -W \"--json -h --help\" -- \"${cur}\") ) ;;\n"
        "    completions) COMPREPLY=( $(compgen -W \"bash zsh fish -h --help\" -- \"${cur}\") ) ;;\n"
        "    cache) COMPREPLY=( $(compgen -W \"stats clean -h --help\" -- \"${cur}\") ) ;;\n"
        "    bind) COMPREPLY=( $(compgen -W \"-o --output -I --include -D --define --report --verify-layout --run-layout --cc --dyn -h --help\" -- \"${cur}\") ) ;;\n"
        "    sandbox) COMPREPLY=( $(compgen -W \"--check --fmt --read --write --net --env --run --max-mem --max-time --dyn --sdk --runtimes -h --help\" -- \"${cur}\") ) ;;\n"
        "    help) COMPREPLY=( $(compgen -W \"${commands}\" -- \"${cur}\") ) ;;\n"
        "    *) COMPREPLY=( $(compgen -f -- \"${cur}\") ) ;;\n"
        "  esac\n"
        "  if [[ ${#COMPREPLY[@]} -eq 0 && \"${cur}\" != -* ]]; then\n"
        "    COMPREPLY=( $(compgen -f -- \"${cur}\") )\n"
        "  fi\n"
        "}\n"
        "complete -o default -F _dyn_completions dyn\n",
        stdout);
}

static void emit_zsh_completions(void) {
  fputs("#compdef dyn\n\n"
        "_dyn() {\n"
        "  local -a commands\n"
        "  commands=(\n"
        "    'new:Create a new starter Dyn project in <dir>'\n"
        "    'init:Create a starter Dyn project'\n"
        "    'run:Build and run an executable module'\n"
        "    'build:Compile an executable, object, or shared library'\n"
        "    'check:Parse and type-check a module without building'\n"
        "    'fix:Apply mechanical fixes reported by check or vet'\n"
        "    'vet:Check module and report suspicious code'\n"
        "    'test:Discover and run test_* functions'\n"
        "    'bench:Discover and run bench_* benchmarks'\n"
        "    'fuzz:Discover and run fuzz_* targets'\n"
        "    'fmt:Canonicalize Dyn source layout'\n"
        "    'docs:Print or search public module documentation'\n"
        "    'doc:Alias of docs'\n"
        "    'guide:Print the built-in Dyn language guide'\n"
        "    'query:Export semantic program index as JSON'\n"
        "    'lsp:Run the stdio Language Server Protocol server'\n"
        "    'get:Fetch dyn.dcf dependencies into deps/'\n"
        "    'add:Add a git or archive dependency to dyn.dcf'\n"
        "    'remove:Remove a dependency from dyn.dcf'\n"
        "    'rm:Alias of remove'\n"
        "    'doctor:Check dyn, SDK, C compiler, dcf, and git health'\n"
        "    'completions:Emit shell completion scripts'\n"
        "    'bind:Generate Dyn FFI declarations from a C11 header'\n"
        "    'sandbox:Compile and run in a Linux sandbox'\n"
        "    'cache:Inspect or clean the compilation cache'\n"
        "    'help:Show help for a command'\n"
        "    'version:Show compiler version'\n"
        "  )\n",
        stdout);
  fputs("  if (( CURRENT == 2 )); then\n"
        "    _describe -t commands 'dyn commands' commands\n"
        "    _arguments '(-h --help)'{-h,--help}'[Show help]' '(-V --version)'{-V,--version}'[Show version]'\n"
        "    return\n"
        "  fi\n"
        "  case \"$words[2]\" in\n"
        "    init|new) _arguments '--lib[Create a library module]' '--web[Create a web server starter]' '(-h --help)'{-h,--help}'[Show help]' '*:dir:_files -/' ;;\n"
        "    build) _arguments '(-o --output)'{-o,--output}'[Output path]:file:_files' '--debug[Debug build]' '--release[Release build]' '--debug-info[Emit debug info]' '--watch[Watch for changes]' '--strict[Enable all checks]' '--no-cache[Bypass cache]' '--target[Target triple]:target:' '--emit-object[Emit object]' '--emit-asm[Emit assembly]' '--emit-ir[Emit IR]' '--emit-c[Emit C]' '--emit-header[Emit C header]' '--no-link[Skip linking]' '--shared[Build shared library]' '--pie[Build PIE]' '--no-pie[Disable PIE]' '--no-check-overflow[Allow wrapping arithmetic]' '--check-memory[Enable memory checks]' '--race[Enable race detector]' '--no-float[Reject floats]' '--link[Link input]:file:_files' '--diagnostics[Diagnostics format]:format:(json)' '--quiet[Quiet output]' '--verbose[Verbose output]' '--timings[Print pass timings]' '*:path:_files' ;;\n"
        "    run) _arguments '--debug[Debug build]' '--release[Release build]' '--debug-info[Emit debug info]' '--watch[Watch for changes]' '--strict[Enable all checks]' '--no-cache[Bypass cache]' '--target[Target triple]:target:' '--check-memory[Enable memory checks]' '--race[Enable race detector]' '--no-check-overflow[Allow wrapping arithmetic]' '--no-float[Reject floats]' '--link[Link input]:file:_files' '--diagnostics[Diagnostics format]:format:(json)' '--quiet[Quiet output]' '--verbose[Verbose output]' '--timings[Print pass timings]' '*:path:_files' ;;\n"
        "    check) _arguments '--strict[Also run vet --raw]' '--watch[Watch for changes]' '--target[Target triple]:target:' '--targets[Check multiple targets]:targets:' '--all-targets[Check all targets]' '--diagnostics[Diagnostics format]:format:(json)' '--quiet[Quiet output]' '--timings[Print pass timings]' '*:path:_files' ;;\n"
        "    fix) _arguments '--vet[Also apply vet fixes]' '--dry-run[Show changes without writing]' '--target[Target triple]:target:' '--targets[Fix multiple targets]:targets:' '--all-targets[Fix all targets]' '--quiet[Quiet output]' '*:path:_files' ;;\n",
        stdout);
  fputs("    vet) _arguments '--raw[List raw code]' '--caps[Print dependency capabilities]' '--strict[Fail on all findings]' '--watch[Watch for changes]' '--target[Target triple]:target:' '--diagnostics[Diagnostics format]:format:(json)' '--quiet[Quiet output]' '*:path:_files' ;;\n"
        "    test) _arguments '(-r --recursive)'{-r,--recursive}'[Discover and run test modules recursively]' '--filter[Filter tests]:pattern:' '--jobs[Parallel workers]:count:' '--nocapture[Print output of passing tests]' '--seed[Random seed]:seed:' '--watch[Watch for changes]' '--update[Update snapshots]' '--release[Release mode]' '--check-memory[Enable memory checks]' '--race[Enable race detector]' '--strict[Enable strict checks]' '--quiet[Quiet output]' '--verbose[Verbose output]' '*:path:_files' ;;\n"
        "    bench) _arguments '--filter[Filter benchmarks]:pattern:' '--iterations[Iteration count]:count:' '--budget[Regression budget file]:file:_files' '--update[Update budgets]' '--quiet[Quiet output]' '--verbose[Verbose output]' '*:dir:_files -/' ;;\n"
        "    fuzz) _arguments '--filter[Filter fuzz targets]:pattern:' '--iterations[Iteration count]:count:' '--seed[Random seed]:seed:' '--release[Release mode]' '--check-memory[Enable memory checks]' '--race[Enable race detector]' '--quiet[Quiet output]' '--verbose[Verbose output]' '*:dir:_files -/' ;;\n"
        "    fmt) _arguments '(-r --recursive)'{-r,--recursive}'[Format nested directories recursively]' '--check[Exit 1 if unformatted]' '--diff[Print unified diff]' '--stdin[Read from stdin]' '*:path:_files' ;;\n"
        "    docs|doc) _arguments '--json[Emit JSON]' '--search[Search SDK modules]:query:' '*:module:' ;;\n"
        "    guide) _arguments '--brief[One-page overview]' '*:topic:' ;;\n"
        "    query) _arguments '--symbol[Filter by symbol]:name:' '--callers[Filter by callers]:fn:' '--file[Filter by file]:path:_files' '*:path:_files' ;;\n"
        "    lsp) _arguments '--target[Target triple]:target:' ;;\n"
        "    get) _arguments '(-u --update)'{-u,--update}'[Update locked dependencies]' '--offline[Do not fetch from network]' '--check[Verify dyn.lock and deps/]' '--schema[Print dyn.dcf schema]' '--lock-schema[Print dyn.lock schema]' '*:dir:_files -/' ;;\n"
        "    add) _arguments '--as[Override dependency name]:name:' '--name[Override dependency name]:name:' '--rev[Git tag, branch, or commit]:rev:' '--dir[Subdirectory inside repository]:dir:' '--sha256[Archive SHA-256 hex digest]:sha256:' '--no-get[Do not fetch into deps/]' '*:source:' ;;\n"
        "    remove|rm) _arguments '(-h --help)'{-h,--help}'[Show help]' '*:name:' ;;\n"
        "    doctor) _arguments '--json[Emit JSON diagnostics]' '(-h --help)'{-h,--help}'[Show help]' ;;\n"
        "    completions) _arguments '1:shell:(bash zsh fish)' ;;\n"
        "    bind) _arguments '(-o --output)'{-o,--output}'[Output path]:file:_files' '(-I --include)'{-I,--include}'[Include directory]:dir:_files -/' '(-D --define)'{-D,--define}'[Macro definition]:macro:' '--report[Write JSON report]:file:_files' '--verify-layout[Verify ABI layout for target]:target:' '--run-layout[Run ABI layout verifier]' '--cc[C compiler]:cmd:' '--dyn[Dyn binary]:file:_files' '*:header:_files -g \"*.h\"' ;;\n"
        "    sandbox) _arguments '--check[Check only]' '--fmt[Format only]' '--read[Mount read-only dir]:dir:_files -/' '--write[Mount read-write dir]:dir:_files -/' '--net[Allow network]' '--env[Pass env var]:var:' '--run[Run prebuilt binary]:file:_files' '--max-mem[Memory limit MB]:mb:' '--max-time[Time limit seconds]:sec:' '--dyn[Dyn binary]:file:_files' '--sdk[SDK directory]:dir:_files -/' '--runtimes[Runtimes directory]:dir:_files -/' '*:file:_files' ;;\n"
        "    cache) _arguments '1:action:(stats clean)' ;;\n"
        "    help) _describe -t commands 'dyn commands' commands ;;\n"
        "    *) _files ;;\n"
        "  esac\n"
        "}\n"
        "compdef _dyn dyn\n",
        stdout);
}

static void emit_fish_completions(void) {
  fputs("# fish completion for dyn\n"
        "complete -c dyn -n '__fish_use_subcommand' -f\n"
        "complete -c dyn -n '__fish_use_subcommand' -s h -l help -d 'Show help'\n"
        "complete -c dyn -n '__fish_use_subcommand' -s V -l version -d 'Show compiler version'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a new -d 'Create a new starter Dyn project in <dir>'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a init -d 'Create a starter Dyn project'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a run -d 'Build and run an executable module'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a build -d 'Compile an executable, object, or shared library'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a check -d 'Parse and type-check a module'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a fix -d 'Apply mechanical fixes'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a vet -d 'Report suspicious code'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a test -d 'Discover and run test_* functions'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a bench -d 'Discover and run bench_* benchmarks'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a fuzz -d 'Discover and run fuzz_* targets'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a fmt -d 'Canonicalize Dyn source layout'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a docs -d 'Print or search module docs'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a doc -d 'Alias of docs'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a guide -d 'Print the built-in Dyn guide'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a query -d 'Export semantic index as JSON'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a lsp -d 'Run the stdio LSP server'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a get -d 'Fetch dyn.dcf dependencies'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a add -d 'Add a git or archive dependency to dyn.dcf'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a remove -d 'Remove a dependency from dyn.dcf'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a rm -d 'Alias of remove'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a doctor -d 'Check toolchain and SDK health'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a completions -d 'Print shell completions'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a bind -d 'Generate FFI bindings from C headers'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a sandbox -d 'Run in a Linux sandbox'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a cache -d 'Inspect or clean compilation cache'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a help -d 'Show help'\n"
        "complete -c dyn -n '__fish_use_subcommand' -a version -d 'Show compiler version'\n",
        stdout);
  fputs("complete -c dyn -n '__fish_seen_subcommand_from init new' -l lib -d 'Create library module'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from init new' -l web -d 'Create web server starter'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build' -s o -l output -r -F -d 'Output path'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run test fuzz' -l release -d 'Release build'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run' -l debug -d 'Debug build'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check vet test' -l watch -d 'Watch for file changes'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check vet test' -l strict -d 'Enable strict checks'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check' -l no-cache -d 'Bypass compilation cache'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check fix vet lsp' -l target -r -d 'Target triple'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check vet' -l diagnostics -r -a 'json' -d 'Diagnostics format'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check fix vet test bench fuzz' -l quiet -d 'Quiet output'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check test bench fuzz' -l verbose -d 'Verbose output'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run check' -l timings -d 'Print pass timings'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run test fuzz' -l check-memory -d 'Enable memory checks'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build run test fuzz' -l race -d 'Enable race detector'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build' -l emit-object -d 'Emit object file'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build' -l emit-asm -d 'Emit assembly'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build' -l emit-ir -d 'Emit IR'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build' -l emit-c -d 'Emit C'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from build' -l emit-header -d 'Emit C header'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from check fix' -l targets -r -d 'Multiple targets'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from check fix' -l all-targets -d 'Check all targets'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from fix' -l vet -d 'Apply vet fixes'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from fix' -l dry-run -d 'Preview fixes'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from vet' -l raw -d 'Report raw code'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from vet' -l caps -d 'Print dependency capabilities'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from fmt test' -s r -l recursive -d 'Walk subdirectories recursively'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from test bench fuzz' -l filter -r -d 'Filter targets'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from test' -l nocapture -d 'Show output of passing tests'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from test' -l jobs -r -d 'Parallel test workers'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from test fuzz' -l seed -r -d 'Random seed'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from bench fuzz' -l iterations -r -d 'Iteration count'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from bench' -l budget -r -F -d 'Regression budget file'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from test bench' -l update -d 'Update snapshots or budgets'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from fmt' -l check -d 'Check formatting'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from fmt' -l diff -d 'Show formatting diff'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from fmt' -l stdin -d 'Format stdin'\n",
        stdout);
  fputs("complete -c dyn -n '__fish_seen_subcommand_from docs doc' -l json -d 'JSON output'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from docs doc' -l search -r -d 'Search query'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from guide' -l brief -d 'One-page overview'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from query' -l symbol -r -d 'Filter symbol'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from query' -l callers -r -d 'Filter callers'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from query' -l file -r -F -d 'Filter file'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from get' -s u -l update -d 'Update pins'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from get' -l offline -d 'Offline mode'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from get' -l check -d 'Check lock and deps'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from get' -l schema -d 'Print dyn.dcf schema'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from get' -l lock-schema -d 'Print dyn.lock schema'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from add' -l as -r -d 'Dependency name'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from add' -l name -r -d 'Dependency name'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from add' -l rev -r -d 'Git revision'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from add' -l dir -r -d 'Subdirectory'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from add' -l sha256 -r -d 'Archive SHA-256'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from add' -l no-get -d 'Skip dyn get'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from bind' -s o -l output -r -F -d 'Output path'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from bind' -s I -l include -r -d 'Include directory'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from bind' -s D -l define -r -d 'Macro definition'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from bind' -l report -r -F -d 'Report JSON path'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from bind' -l verify-layout -r -d 'Target triple'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from sandbox' -l check -d 'Check only'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from sandbox' -l fmt -d 'Format only'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from sandbox' -l net -d 'Allow network'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from doctor' -f -l json -d 'JSON output'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from completions' -f -a 'bash zsh fish' -d 'Target shell'\n"
        "complete -c dyn -n '__fish_seen_subcommand_from cache' -f -a 'stats clean' -d 'Cache action'\n",
        stdout);
}

int dyn_completions_command(int argc, char **argv) {
  const char *shell = NULL;
  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help("completions");
      return 0;
    }
    if (a[0] == '-') {
      static const char *const opts[] = {"-h", "--help"};
      dyn_cli_unknown_option("completions", a, opts, sizeof(opts) / sizeof(opts[0]));
      return 2;
    }
    if (!shell) shell = a;
    else {
      fprintf(stderr, "error: unexpected argument '%s' for completions\n", a);
      fprintf(stderr, "Run 'dyn help completions' for usage.\n");
      return 2;
    }
  }
  if (!shell) {
    fprintf(stderr, "error: completions requires a shell name (bash, zsh, or fish)\n");
    fprintf(stderr, "Run 'dyn help completions' for usage.\n");
    return 2;
  }
  if (!strcmp(shell, "bash")) { emit_bash_completions(); return 0; }
  if (!strcmp(shell, "zsh")) { emit_zsh_completions(); return 0; }
  if (!strcmp(shell, "fish")) { emit_fish_completions(); return 0; }
  fprintf(stderr, "error: unsupported shell '%s' (expected bash, zsh, or fish)\n", shell);
  fprintf(stderr, "Run 'dyn help completions' for usage.\n");
  return 2;
}

static bool doctor_is_executable_file(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
#ifdef _WIN32
  return true;
#else
  return access(path, X_OK) == 0;
#endif
}

static bool doctor_find_on_path(const char *tool, char *out, size_t cap) {
  if (!tool || !*tool) return false;
  if (strchr(tool, '/')
#ifdef _WIN32
      || strchr(tool, '\\')
#endif
  ) {
    if (doctor_is_executable_file(tool)) {
      snprintf(out, cap, "%s", tool);
      return true;
    }
#ifdef _WIN32
    int n = snprintf(out, cap, "%s.exe", tool);
    if (n > 0 && (size_t)n < cap && doctor_is_executable_file(out)) return true;
#endif
    return false;
  }
  const char *path_env = getenv("PATH");
  if (!path_env || !*path_env) return false;
  const char *p = path_env;
  while (*p) {
    const char *sep = strchr(p, DYN_PATH_SEPARATOR);
    const char *seg = p;
    size_t len = sep ? (size_t)(sep - p) : strlen(p);
#ifdef _WIN32
    if (len >= 2 && seg[0] == '"' && seg[len - 1] == '"') { ++seg; len -= 2; }
#endif
    if (len > 0) {
      int n = snprintf(out, cap, "%.*s/%s", (int)len, seg, tool);
      if (n > 0 && (size_t)n < cap && doctor_is_executable_file(out)) return true;
#ifdef _WIN32
      n = snprintf(out, cap, "%.*s/%s.exe", (int)len, seg, tool);
      if (n > 0 && (size_t)n < cap && doctor_is_executable_file(out)) return true;
#endif
    }
    if (!sep) break;
    p = sep + 1;
  }
  out[0] = 0;
  return false;
}

static void doctor_json_string(const char *s) {
  putchar('"');
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
    unsigned char c = *p;
    if (c == '"') fputs("\\\"", stdout);
    else if (c == '\\') fputs("\\\\", stdout);
    else if (c == '\b') fputs("\\b", stdout);
    else if (c == '\f') fputs("\\f", stdout);
    else if (c == '\n') fputs("\\n", stdout);
    else if (c == '\r') fputs("\\r", stdout);
    else if (c == '\t') fputs("\\t", stdout);
    else if (c < 0x20) printf("\\u%04x", (unsigned)c);
    else putchar((int)c);
  }
  putchar('"');
}

int dyn_doctor_command(int argc, char **argv) {
  bool as_json = false;
  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help("doctor");
      return 0;
    }
    if (!strcmp(a, "--json")) {
      as_json = true;
    } else if (a[0] == '-') {
      static const char *const opts[] = {"--json", "-h", "--help"};
      dyn_cli_unknown_option("doctor", a, opts, sizeof(opts) / sizeof(opts[0]));
      return 2;
    } else {
      fprintf(stderr, "error: unexpected argument '%s' for doctor\n", a);
      fprintf(stderr, "Run 'dyn help doctor' for usage.\n");
      return 2;
    }
  }

  char binary_path[4096] = {0};
  ssize_t bin_len = dyn_host_executable(binary_path, sizeof(binary_path) - 1);
  bool bin_ok = false;
  if (bin_len > 0 && bin_len < (ssize_t)sizeof(binary_path) - 1) {
    binary_path[bin_len] = 0;
    bin_ok = true;
  } else if (argv[0] && *argv[0]) {
    snprintf(binary_path, sizeof(binary_path), "%s", argv[0]);
    bin_ok = true;
  }

  bool oom = false;
  char *core_dir = dyn_sdk_resolve("core/", &oom);
  char *std_dir = dyn_sdk_resolve("std/", &oom);
  bool sdk_ok = core_dir != NULL && std_dir != NULL;

  char cc_path[4096] = {0};
  const char *cc_tool = NULL;
  char env_cc_buf[256] = {0};
  bool env_cc_missing = false;
  const char *env_cc = getenv("CC");
  if (env_cc && *env_cc) {
    while (*env_cc == ' ' || *env_cc == '\t') ++env_cc;
    size_t k = 0;
    while (env_cc[k] && env_cc[k] != ' ' && env_cc[k] != '\t' && k + 1 < sizeof(env_cc_buf)) {
      env_cc_buf[k] = env_cc[k];
      ++k;
    }
    env_cc_buf[k] = 0;
    if (env_cc_buf[0]) {
      if (doctor_find_on_path(env_cc_buf, cc_path, sizeof(cc_path))) {
        cc_tool = env_cc_buf;
      } else {
        env_cc_missing = true;
      }
    }
  }
  if (!cc_tool) {
    static const char *const cc_candidates[] = {
#ifdef _WIN32
      "clang", "gcc", "cc", "cl"
#else
      "cc", "clang", "gcc"
#endif
    };
    for (size_t i = 0; i < sizeof(cc_candidates) / sizeof(cc_candidates[0]); ++i) {
      if (doctor_find_on_path(cc_candidates[i], cc_path, sizeof(cc_path))) {
        cc_tool = cc_candidates[i];
        break;
      }
    }
  }
  bool cc_ok = cc_tool != NULL;

  char dcf_path[4096] = {0};
  bool dcf_ok = doctor_find_on_path("dcf", dcf_path, sizeof(dcf_path));

  char git_path[4096] = {0};
  bool git_ok = doctor_find_on_path("git", git_path, sizeof(git_path));

  bool healthy = bin_ok && sdk_ok && git_ok;

  if (as_json) {
    fputs("{\n  \"ok\": ", stdout);
    fputs(healthy ? "true" : "false", stdout);
    fputs(",\n  \"version\": ", stdout);
    doctor_json_string(DYN_VERSION);
    fputs(",\n  \"target\": ", stdout);
    doctor_json_string(DYN_HOST_TARGET);
    fputs(",\n  \"binary\": ", stdout);
    doctor_json_string(binary_path);
    fputs(",\n  \"checks\": [\n", stdout);

    fputs("    {\"name\": \"dyn\", \"status\": ", stdout);
    doctor_json_string(bin_ok ? "ok" : "error");
    fputs(", \"version\": ", stdout);
    doctor_json_string(DYN_VERSION);
    fputs(", \"path\": ", stdout);
    doctor_json_string(binary_path);
    fputs("},\n", stdout);

    fputs("    {\"name\": \"sdk\", \"status\": ", stdout);
    doctor_json_string(sdk_ok ? "ok" : "error");
    fputs(", \"core\": ", stdout);
    if (core_dir) doctor_json_string(core_dir); else fputs("null", stdout);
    fputs(", \"std\": ", stdout);
    if (std_dir) doctor_json_string(std_dir); else fputs("null", stdout);
    fputs("},\n", stdout);

    fputs("    {\"name\": \"cc\", \"status\": ", stdout);
    doctor_json_string((cc_ok && !env_cc_missing) ? "ok" : "warn");
    fputs(", \"tool\": ", stdout);
    if (cc_tool) doctor_json_string(cc_tool); else fputs("null", stdout);
    fputs(", \"path\": ", stdout);
    if (cc_ok) doctor_json_string(cc_path); else fputs("null", stdout);
    fputs("},\n", stdout);

    fputs("    {\"name\": \"dcf\", \"status\": ", stdout);
    doctor_json_string(dcf_ok ? "ok" : "warn");
    fputs(", \"path\": ", stdout);
    if (dcf_ok) doctor_json_string(dcf_path); else fputs("null", stdout);
    fputs("},\n", stdout);

    fputs("    {\"name\": \"git\", \"status\": ", stdout);
    doctor_json_string(git_ok ? "ok" : "error");
    fputs(", \"path\": ", stdout);
    if (git_ok) doctor_json_string(git_path); else fputs("null", stdout);
    fputs("}\n  ]\n}\n", stdout);
  } else {
    puts("dyn doctor");
    printf("  [%s] dyn   %s (%s)\n", bin_ok ? "ok" : "FAIL", DYN_VERSION, binary_path[0] ? binary_path : "unknown");
    if (sdk_ok)
      printf("  [ok] sdk   core=%s std=%s\n", core_dir, std_dir);
    else
      printf("  [FAIL] sdk   missing %s (set DYN_SDK or keep SDK alongside dyn)\n",
             !core_dir && !std_dir ? "core/ and std/" : (!core_dir ? "core/" : "std/"));
    if (cc_ok && !env_cc_missing)
      printf("  [ok] cc    %s (%s)\n", cc_tool, cc_path);
    else if (cc_ok && env_cc_missing)
      printf("  [warn] cc    CC='%s' not found; fell back to %s (%s)\n", env_cc_buf, cc_tool, cc_path);
    else
      puts("  [warn] cc    no C compiler found on PATH (optional; needed only for C FFI / dyn bind)");
    if (dcf_ok)
      printf("  [ok] dcf   %s\n", dcf_path);
    else
      puts("  [warn] dcf   not found on PATH (optional; recommended for dyn.dcf schema checking and LSP)");
    if (git_ok)
      printf("  [ok] git   %s\n", git_path);
    else
      puts("  [FAIL] git   not found on PATH (required for dyn get / dyn add)");
    printf("Status: %s\n", healthy ? "healthy" : "unhealthy");
  }

  free(core_dir);
  free(std_dir);
  return healthy ? 0 : 1;
}
