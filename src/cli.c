#include "dyn.h"
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

void dyn_cli_help(const char *command) {
  if (command && *command) {
    if (!strcmp(command, "init")) {
      puts("Usage: dyn init [--lib | --web] [directory]\n\n"
           "Create a starter Dyn project (dyn.dcf, main.dyn, main_test.dyn, .gitignore).\n"
           "Options: --lib (library module with lib.dyn and lib_test.dyn)\n"
           "         --web (starter HTTP server using std/net/http and evented.listen_router)");
      return;
    }
    if (!strcmp(command, "check")) {
      puts("Usage: dyn check [options] <directory|file.dyn>\n\n"
           "Parse and type-check a module, including its *_test.dyn files, without building.\n"
           "Options: --strict  --watch  --target <t>  --targets <a,b>  --all-targets  --diagnostics json  --quiet  --timings\n\n"
           "--strict also runs dyn vet --raw: every finding fails.");
      return;
    }
    if (!strcmp(command, "fix")) {
      puts("Usage: dyn fix [options] <directory|file.dyn>\n\n"
           "Apply mechanical fixes reported by check (and vet with --vet), then re-check.\n"
           "Options: --vet  --dry-run  --target <t>  --targets <a,b>  --all-targets  --quiet");
      return;
    }
    if (!strcmp(command, "vet")) {
      puts("Usage: dyn vet [options] <directory|file.dyn>\n\n"
           "Check a module (including *_test.dyn) and report suspicious code.\n"
           "Options: --raw  --caps  --strict  --target <t>  --diagnostics json  --quiet\n\n"
           "--raw also lists raw code: #slice, pointer casts, untagged union fields.\n"
           "--caps prints the capability summary (fs, net, process, env, ffi, raw) of every dependency in deps/.\n"
           "--strict is --raw: every finding fails.");
      return;
    }
    if (!strcmp(command, "fmt")) {
      puts("Usage: dyn fmt [--check|--diff] <directory|file.dyn|->\n\n"
           "Canonicalize Dyn source layout (including *_test.dyn).\n"
           "Pass '-' or '--stdin' to read source from stdin and write formatted output to stdout.\n"
           "Options: --stdin  --check (exit 1 if unformatted)  --diff (print unified diff without writing)");
      return;
    }
    if (!strcmp(command, "docs")) {
      puts("Usage: dyn docs [--json] [--search <query>] [module|directory|file.dyn]\n\n"
           "With no arguments, list all SDK modules. With --search <query>, search SDK modules and pub declarations.");
      return;
    }
    if (!strcmp(command, "query")) {
      puts("Usage: dyn query [options] <directory|file.dyn>\n\n"
           "Export semantic program index (including type references) as JSON.\n"
           "Options: --symbol <name>  --callers <fn>  --file <path-or-substring>");
      return;
    }
    if (!strcmp(command, "build") || !strcmp(command, "run")) {
      printf("Usage: dyn %s [options] <directory|file.dyn>%s\n\n"
             "Options: --debug  --release  -o, --output <path>  --watch  --target <t>  --no-cache\n"
             "         --no-check-overflow  --check-memory  --race  --strict  --no-float  --pie  --no-pie  --link <file>\n",
             command, !strcmp(command, "run") ? " [program-args...]" : "");
      return;
    }
    if (!strcmp(command, "test") || !strcmp(command, "bench") || !strcmp(command, "fuzz")) {
      printf("Usage: dyn %s [options] [directory]\n\n"
             "Discover and run %s_* functions (including *_test.dyn).\n"
             "Options: --filter <substring>  --iterations <count>  --seed <n>  --budget <file>  --watch  --update  --release  --check-memory  --race  --strict\n",
             command, command);
      return;
    }
    if (!strcmp(command, "get")) {
      puts("Usage: dyn get [options] [directory]\n\n"
           "Fetch dyn.dcf's dependencies into deps/, pinned by content hash in dyn.lock.\n"
           "Options: -u, --update [name]  --offline  --check  --schema  --lock-schema");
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
  }
  printf(
      "Dyn compiler\n\n"
      "Usage: dyn <command> [options] <directory|file.dyn>\n\n"
      "Core Commands:\n"
      "  init     create a starter Dyn project (--lib or --web)\n"
      "  run      build and run an executable module (cached for fast re-runs)\n"
      "  FILE.dyn run a script directly (or via #!/usr/bin/env dyn)\n"
      "  build    compile an executable, object, or shared library\n"
      "  check    parse and type-check a module without building\n"
      "  fix      apply mechanical fixes reported by check (--vet for vet warnings), then re-check\n\n"
      "Testing & Quality:\n"
      "  test     discover and run test_* functions (including *_test.dyn)\n"
      "  bench    discover and run bench_* benchmarks in release mode\n"
      "  fuzz     discover and run fuzz_* targets with mutation inputs\n"
      "  vet      check module and report suspicious code (--raw, --caps, --strict)\n"
      "  fmt      canonicalize source layout (--check, --diff, --stdin / -)\n\n"
      "Docs & Tooling:\n"
      "  docs     print public declarations (Markdown or --json), or list/search SDK modules\n"
      "  guide    print the built-in guide (--brief for one page, or a topic)\n"
      "  query    export semantic program index as JSON (--symbol, --callers, --file)\n"
      "  lsp      run the stdio Language Server Protocol (LSP) server\n"
      "  get      fetch dyn.dcf dependencies into deps/, pinned in dyn.lock (-u, --offline, --check)\n"
      "  bind     generate Dyn FFI declarations from a C11 header (-I, -D, --report, --verify-layout)\n"
      "  sandbox  compile and run a source file in a Linux Bubblewrap + seccomp sandbox\n"
      "  cache    inspect or clean the shared compilation cache\n"
      "  help     show help (dyn help <command>)\n"
      "  version  show compiler version\n\n"
      "Common Build & Global Flags:\n"
      "  -o, --output <path>   write output binary/artifact to <path>\n"
      "  --debug | --release   select debug (default) or optimized release build\n"
      "  --debug-info          emit debug info (DWARF/PDB/dSYM)\n"
      "  --watch               re-run check/build/run/test when source files change\n"
      "  --strict              build/run/test: overflow + --check-memory + --race; check/vet: vet --raw\n"
      "  --no-cache            bypass the shared compilation cache\n"
      "  --diagnostics json    emit machine-readable JSON diagnostics\n"
      "  --quiet | --verbose   control diagnostic verbosity (--timings prints pass timings)\n\n"
      "Testing & Command Flags:\n"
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
      "  --no-link | --shared | --pie | --no-pie\n"
      "  --jobs <1..256>       parallel compilation workers (--max-work <n> caps frontend work)\n"
      "  --cpu <generic|native>  --opt-level <1|2|3>  --fp-contract=<off|fast>  --opt-remarks\n"
      "  --no-check-overflow   allow wrapping arithmetic (overflow panics by default)\n"
      "  --check-memory        fault on use-after-rewind/return, poison freed memory, check affinity/leaks\n"
      "  --race                instrument shared memory for dynamic data-race detection\n"
      "  --no-float            reject floating-point code (uses no FP/SIMD registers)\n"
      "  --sample-profile <f>  --profile-generate <f>  --profile-use <f>  (release PGO)\n"
      "  --link <file>         explicit FFI link input (object, archive, .so, or .S/.s)\n"
      "  --board <file|name>   bare metal memory layout/runtime (--runtime <dyn|none>, --linker-script <f>)\n\n"
      "Run 'dyn help <command>' for command-specific details.\n");
}

/* A first argument that is no command but a .dyn file, or a file that
   starts with #!: the script form of run. */
static bool dyn_cli_script(const char *word) {
  static const char *commands[] = {"check", "fix", "vet", "build", "run", "test", "bench", "fuzz", "fmt",
                                   "docs", "guide", "query", "lsp", "cache", "help", "version", "get", "init", "bind", "sandbox"};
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
    "--target", "--link", "--diagnostics", "--jobs", "--max-work",
    "--cpu", "--opt-level", "--fp-contract", "--fp-contract=fast", "--fp-contract=off",
    "--sample-profile", "--profile-generate", "--profile-use",
    "--board", "--runtime", "--linker-script", "--opt-remarks",
    "--emit-ir", "--emit-c", "--emit-header", "--emit-object", "--emit-asm", "--no-link", "--shared", "--pie", "--no-pie",
    "--no-check-overflow", "--no-float", "--check-memory",
    "--race", "--strict", "--debug", "--release", "--debug-info", "--quiet",
    "--verbose", "--timings", "--no-cache", "--"
  };
  for (size_t i = 0; i < sizeof(opts) / sizeof(*opts); ++i)
    if (!strcmp(a, opts[i])) return true;
  return false;
}

int dyn_cli_parse(int argc, char **argv, DynOptions *o) {
  memset(o, 0, sizeof(*o));
  o->debug_info = true;
  o->target = DYN_HOST_TARGET;
  if (argc < 2) return 2;
  if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
    o->command = "help";
    return 0;
  }
  o->command = argv[1];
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
    if (strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0 || strcmp(a, "--target") == 0 || strcmp(a, "--targets") == 0 || strcmp(a, "--link") == 0 || strcmp(a, "--diagnostics") == 0 || strcmp(a, "--jobs") == 0 || strcmp(a, "--max-work") == 0 || strcmp(a, "--cpu") == 0 || strcmp(a, "--opt-level") == 0 || strcmp(a, "--sample-profile") == 0 || strcmp(a, "--profile-generate") == 0 || strcmp(a, "--profile-use") == 0 || strcmp(a, "--filter") == 0 || strcmp(a, "--iterations") == 0 || strcmp(a, "--seed") == 0 || strcmp(a, "--budget") == 0 || strcmp(a, "--board") == 0 || strcmp(a, "--runtime") == 0 || strcmp(a, "--linker-script") == 0 || strcmp(a, "--search") == 0 || strcmp(a, "--symbol") == 0 || strcmp(a, "--callers") == 0 || strcmp(a, "--file") == 0) {
      if (++i >= argc) {
        fprintf(stderr, "error: %s requires a value\n", a);
        return 2;
      }
      if (strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0) o->output = argv[i];
      else if (strcmp(a, "--symbol") == 0) o->query_symbol = argv[i];
      else if (strcmp(a, "--callers") == 0) o->query_callers = argv[i];
      else if (strcmp(a, "--file") == 0) o->query_file = argv[i];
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
    else if (strcmp(a, "--") == 0 && !strcmp(o->command, "run")) {
      /* `dyn run --release -- script.dyn ARGS`: the word after -- is the
         input when none came before. */
      if (!o->input && i + 1 < argc) o->input = argv[++i];
      o->run_arguments = argv + i + 1;
      o->run_argument_count = (size_t)(argc - i - 1);
      break;
    }
    else if (a[0] == '-') {
      fprintf(stderr, "error: unknown option '%s'\n", a);
      return 2;
    } else if (!o->input)
      o->input = a;
    else {
      fprintf(stderr, "error: unexpected argument '%s'\n", a);
      return 2;
    }
  }
  if (o->emit_ir && (strcmp(o->command, "build") || o->emit_object || o->emit_asm || o->emit_c || o->emit_header ||
      o->no_link || o->runtime_support || o->link_input_count || o->release ||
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
  if (o->docs_json && strcmp(o->command, "docs")) {
    fprintf(stderr, "error: --json is only supported by docs\n");
    return 2;
  }
  if ((o->query_symbol || o->query_callers || o->query_file) && strcmp(o->command, "query")) {
    fprintf(stderr, "error: --symbol, --callers and --file are only supported by query\n");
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
  return 0;
}
