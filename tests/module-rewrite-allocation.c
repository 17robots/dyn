#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned copies, fail_copy, live, allocations, fail_allocation;
static void *strings[256];
static void *rewrite_test_calloc(size_t count, size_t size) {
  return ++allocations == fail_allocation ? NULL : calloc(count, size);
}
static void *rewrite_test_realloc(void *pointer, size_t size) {
  return ++allocations == fail_allocation ? NULL : realloc(pointer, size);
}
static char *rewrite_test_copy(const char *text) {
  ++copies;
  ++allocations;
  if (copies == fail_copy || allocations == fail_allocation) return NULL;
  char *copy = strdup(text);
  assert(copy);
  assert(live < sizeof(strings) / sizeof(*strings));
  strings[live++] = copy;
  return copy;
}
static void rewrite_test_free(void *pointer) {
  for (unsigned i = 0; i < live; ++i)
    if (strings[i] == pointer) {
      strings[i] = strings[--live];
      break;
    }
  free(pointer);
}
#define calloc rewrite_test_calloc
#define realloc rewrite_test_realloc
#define strdup rewrite_test_copy
#define free rewrite_test_free
#include "../src/module_rewrite.c"
#undef calloc
#undef realloc
#undef strdup
#undef free

static unsigned module_index_growth(unsigned failure) {
  enum { N = 64 };
  Module *modules = calloc(N, sizeof(*modules));
  assert(modules);
  char dirs[N][32];
  for (unsigned i = 0; i < N; ++i) {
    snprintf(dirs[i], sizeof(dirs[i]), "/mod/dir_%u", i);
    modules[i].dir = dirs[i];
  }
  ModuleIndex index = {0};
  allocations = copies = 0;
  fail_copy = 0;
  fail_allocation = failure;
  bool failed = false;
  assert(!module_index_find(&index, modules, "/mod/missing"));
  for (unsigned i = 0; i < N; ++i) {
    if (!module_index_add(&index, modules, i)) {
      assert(failure && allocations == failure);
      assert(!module_index_find(&index, modules, dirs[i]));
      /* A failed rehash leaves the index usable for retry. */
      fail_allocation = 0;
      assert(module_index_add(&index, modules, i));
      assert(module_index_find(&index, modules, dirs[i]) == &modules[i]);
      failed = true;
      break;
    }
    assert(module_index_find(&index, modules, dirs[i]) == &modules[i]);
  }
  assert(failed == (failure != 0));
  assert(!module_index_find(&index, modules, "/mod/absent"));
  unsigned count = allocations;
  free(index.slots);
  free(modules);
  assert(live == 0);
  return count;
}

static unsigned alias_growth(unsigned failure) {
  Module *module = calloc(1, sizeof(*module));
  assert(module);
  allocations = copies = 0;
  fail_copy = 0;
  fail_allocation = failure;
  bool failed = false;
  for (unsigned i = 0; i < 40; ++i) {
    char name[32], target[32], path[32];
    snprintf(name, sizeof(name), "a_%u", i);
    snprintf(target, sizeof(target), "/t_%u", i);
    snprintf(path, sizeof(path), "./t_%u", i);
    if (!add_alias(module, name, target, path)) {
      assert(failure && allocations >= failure);
      assert(module->alias_count == i);
      fail_allocation = 0;
      assert(add_alias(module, name, target, path));
      assert(module->alias_count == i + 1);
      failed = true;
      break;
    }
    unsigned before = allocations;
    assert(add_alias(module, name, target, path));
    assert(allocations == before);
    assert(module->alias_count == i + 1);
  }
  assert(failed == (failure != 0));
  unsigned count = allocations;
  free_modules(module, 1);
  assert(live == 0);
  return count;
}

int main(void) {
  for (fail_copy = 1; fail_copy <= 3; ++fail_copy) {
    copies = 0;
    allocations = 0;
    fail_allocation = 0;
    Module module = {0};
    assert(!add_alias(&module, "alias", "target", "./target"));
    assert(module.alias_count == 0);
    free(module.aliases);
    assert(live == 0);
  }
  unsigned idx_count = module_index_growth(0);
  for (unsigned failure = 1; failure <= idx_count; ++failure)
    module_index_growth(failure);
  unsigned alias_count = alias_growth(0);
  for (unsigned failure = 1; failure <= alias_count; ++failure)
    alias_growth(failure);
  return 0;
}
