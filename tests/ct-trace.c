/* A QEMU TCG plugin for constant-time checks. Between two marker system
   calls (getpid with 0xC7000000 + n, then getpid with 0xC7E00000 + n) it
   hashes the address of every instruction run and the address, size and
   direction of every memory access, and at the end marker writes one line:
   "n instructions pc-hash memory-hash". Code whose branches and memory
   addresses do not depend on a secret gives the same line for every secret.
   With dump=FILE it also writes the instruction addresses of each window,
   one per line, so the first divergence can be found.

   Arguments: getpid=NUMBER (the guest's getpid system call), out=FILE,
   dump=FILE (optional). Build: cc -shared -fPIC $(pkg-config --cflags
   glib-2.0) ct-trace.c -o ct-trace.so */
#include <qemu-plugin.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

static int64_t getpid_number = -1;
static FILE *out, *dump;
static int active;
static uint64_t window, instructions, pc_hash, memory_hash;

static uint64_t mix(uint64_t hash, uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    hash ^= (value >> (i * 8)) & 255;
    hash *= UINT64_C(1099511628211);
  }
  return hash;
}

static void executed(unsigned int vcpu, void *data) {
  (void)vcpu;
  if (!active) return;
  uint64_t pc = (uint64_t)(uintptr_t)data;
  ++instructions;
  pc_hash = mix(pc_hash, pc);
  if (dump) fprintf(dump, "%" PRIx64 "\n", pc);
}

static void accessed(unsigned int vcpu, qemu_plugin_meminfo_t info, uint64_t address, void *data) {
  (void)vcpu;
  (void)data;
  if (!active) return;
  uint64_t shape = ((uint64_t)qemu_plugin_mem_size_shift(info) << 1) | (qemu_plugin_mem_is_store(info) ? 1 : 0);
  memory_hash = mix(mix(memory_hash, address), shape);
}

static void translated(struct qemu_plugin_tb *tb, void *data) {
  (void)data;
  size_t count = qemu_plugin_tb_n_insns(tb);
  for (size_t i = 0; i < count; ++i) {
    struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
    uint64_t pc = qemu_plugin_insn_vaddr(insn);
    qemu_plugin_register_vcpu_insn_exec_cb(insn, executed, QEMU_PLUGIN_CB_NO_REGS, (void *)(uintptr_t)pc);
    qemu_plugin_register_vcpu_mem_cb(insn, accessed, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW, NULL);
  }
}

static void system_call(unsigned int vcpu, int64_t number, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8, void *data) {
  (void)vcpu; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7; (void)a8; (void)data;
  if (number != getpid_number) return;
  if ((a1 & 0xfff00000) == 0xc7000000) {
    active = 1;
    window = a1 & 0xfffff;
    instructions = 0;
    pc_hash = memory_hash = UINT64_C(1469598103934665603);
    if (dump) fprintf(dump, "begin %" PRIu64 "\n", window);
  } else if ((a1 & 0xfff00000) == 0xc7e00000 && active) {
    active = 0;
    fprintf(out, "%" PRIu64 " %" PRIu64 " %016" PRIx64 " %016" PRIx64 "\n", window, instructions, pc_hash,
            memory_hash);
    fflush(out);
  }
}

static void finished(void *data) {
  (void)data;
  if (out) fclose(out);
  if (dump) fclose(dump);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
  (void)info;
  const char *out_path = NULL, *dump_path = NULL;
  for (int i = 0; i < argc; ++i) {
    if (!strncmp(argv[i], "getpid=", 7)) getpid_number = strtoll(argv[i] + 7, NULL, 0);
    else if (!strncmp(argv[i], "out=", 4)) out_path = argv[i] + 4;
    else if (!strncmp(argv[i], "dump=", 5)) dump_path = argv[i] + 5;
  }
  if (getpid_number < 0 || !out_path) return 1;
  out = fopen(out_path, "w");
  if (!out) return 1;
  if (dump_path) dump = fopen(dump_path, "w");
  qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
  qemu_plugin_register_vcpu_syscall_cb(id, system_call, NULL);
  qemu_plugin_register_atexit_cb(id, finished, NULL);
  return 0;
}
