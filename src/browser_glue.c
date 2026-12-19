/* A wasm32-browser application's JavaScript glue and page.

   `dyn build app --target wasm32-browser` (without --shared) links APP.wasm
   and writes APP.js and index.html beside it. APP.js is std/browser/glue.js
   cut down to the module's imports: the part before the first "//@import"
   line, the block of each browser_ import the linked module has, and the
   part after "//@end", with @WASM@ replaced by the .wasm file's name.
   index.html is the module directory's own index.html when it has one,
   else a page that loads APP.js and calls its start(). */
#include "dyn.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char **names;
  size_t count;
} ImportNames;

static char *read_file(const char *path, size_t *size) {
  FILE *file = fopen(path, "rb");
  if (!file) return NULL;
  size_t capacity = 65536, used = 0;
  char *data = malloc(capacity + 1);
  for (size_t n = 1; data && n;) {
    if (used == capacity) {
      char *grown = realloc(data, capacity * 2 + 1);
      if (!grown) {
        free(data);
        data = NULL;
        break;
      }
      data = grown;
      capacity *= 2;
    }
    n = fread(data + used, 1, capacity - used, file);
    used += n;
  }
  bool failed = ferror(file);
  fclose(file);
  if (!data || failed) {
    free(data);
    return NULL;
  }
  data[used] = 0;
  *size = used;
  return data;
}

static bool leb(const uint8_t *data, size_t size, size_t *at, uint32_t *value) {
  uint32_t result = 0;
  for (unsigned shift = 0; shift < 35; shift += 7) {
    if (*at >= size) return false;
    uint8_t byte = data[(*at)++];
    result |= (uint32_t)(byte & 0x7f) << shift;
    if (!(byte & 0x80)) {
      *value = result;
      return true;
    }
  }
  return false;
}

/* The function imports of module "env" in a linked module. */
static bool wasm_imports(const uint8_t *data, size_t size, ImportNames *out) {
  if (size < 8 || memcmp(data, "\0asm", 4)) return false;
  size_t at = 8;
  while (at < size) {
    uint8_t id = data[at++];
    uint32_t length;
    if (!leb(data, size, &at, &length) || length > size - at) return false;
    size_t end = at + length;
    if (id == 2) {
      uint32_t count;
      if (!leb(data, end, &at, &count)) return false;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t module_length, name_length, index;
        if (!leb(data, end, &at, &module_length) || module_length > end - at) return false;
        const uint8_t *module = data + at;
        at += module_length;
        if (!leb(data, end, &at, &name_length) || name_length > end - at) return false;
        const uint8_t *name = data + at;
        at += name_length;
        if (at >= end) return false;
        uint8_t kind = data[at++];
        if (kind == 0) {
          if (!leb(data, end, &at, &index)) return false;
        } else if (kind == 1) {
          if (at >= end) return false;
          at += 1;
          uint32_t flags, value;
          if (!leb(data, end, &at, &flags) || !leb(data, end, &at, &value)) return false;
          if ((flags & 1) && !leb(data, end, &at, &value)) return false;
        } else if (kind == 2) {
          uint32_t flags, value;
          if (!leb(data, end, &at, &flags) || !leb(data, end, &at, &value)) return false;
          if ((flags & 1) && !leb(data, end, &at, &value)) return false;
        } else if (kind == 3) {
          if (end - at < 2) return false;
          at += 2;
        } else return false;
        if (kind || module_length != 3 || memcmp(module, "env", 3)) continue;
        char **grown = realloc(out->names, (out->count + 1) * sizeof(*grown));
        if (!grown) return false;
        out->names = grown;
        out->names[out->count] = malloc(name_length + 1);
        if (!out->names[out->count]) return false;
        memcpy(out->names[out->count], name, name_length);
        out->names[out->count][name_length] = 0;
        out->count++;
      }
      return true;
    }
    at = end;
  }
  return true;
}

static bool imported(const ImportNames *names, const char *name, size_t length) {
  for (size_t i = 0; i < names->count; ++i)
    if (strlen(names->names[i]) == length && !memcmp(names->names[i], name, length)) return true;
  return false;
}

static bool write_file(const char *path, const char *data, size_t size) {
  FILE *file = fopen(path, "wb");
  bool ok = file && fwrite(data, 1, size, file) == size;
  if (file && fclose(file)) ok = false;
  if (!ok) fprintf(stderr, "error: cannot write %s\n", path);
  return ok;
}

typedef struct {
  char *data;
  size_t size, capacity;
} Text;

static bool append(Text *t, const char *data, size_t size) {
  if (t->size + size + 1 > t->capacity) {
    size_t capacity = (t->size + size + 1) * 2;
    char *grown = realloc(t->data, capacity);
    if (!grown) return false;
    t->data = grown;
    t->capacity = capacity;
  }
  memcpy(t->data + t->size, data, size);
  t->size += size;
  t->data[t->size] = 0;
  return true;
}

/* Appends a line of the template, with @WASM@ replaced by the module's file name. */
static bool append_line(Text *t, const char *line, size_t length, const char *wasm) {
  const char *mark = NULL;
  for (size_t i = 0; i + 6 <= length; ++i)
    if (!memcmp(line + i, "@WASM@", 6)) {
      mark = line + i;
      break;
    }
  if (!mark) return append(t, line, length);
  size_t before = (size_t)(mark - line);
  return append(t, line, before) && append(t, wasm, strlen(wasm)) && append(t, mark + 6, length - before - 6);
}

int dyn_browser_glue(const char *module_directory, const char *wasm_path, bool verbose) {
  bool oom = false;
  char *template_path = dyn_sdk_resolve("std/browser/glue.js", &oom);
  if (!template_path) {
    fprintf(stderr, "error: cannot find std/browser/glue.js in the SDK for the browser glue\n");
    return 2;
  }
  size_t template_size = 0, wasm_size = 0;
  char *template = read_file(template_path, &template_size);
  uint8_t *wasm = (uint8_t *)read_file(wasm_path, &wasm_size);
  ImportNames names = {0};
  int result = 2;
  Text out = {0};
  char *js_path = NULL, *page_path = NULL, *own_page = NULL;
  if (!template || !wasm) {
    fprintf(stderr, "error: cannot read %s\n", !template ? template_path : wasm_path);
    goto done;
  }
  if (!wasm_imports(wasm, wasm_size, &names)) {
    fprintf(stderr, "error: %s is not a WebAssembly module the glue can read\n", wasm_path);
    goto done;
  }
  const char *slash = strrchr(wasm_path, '/');
  const char *file = slash ? slash + 1 : wasm_path;
  size_t file_length = strlen(file), stem = file_length;
  if (stem > 5 && !strcmp(file + stem - 5, ".wasm")) stem -= 5;
  size_t directory = (size_t)(file - wasm_path);
  js_path = malloc(directory + stem + 4);
  page_path = malloc(directory + 11);
  if (!js_path || !page_path) goto done;
  memcpy(js_path, wasm_path, directory + stem);
  memcpy(js_path + directory + stem, ".js", 4);
  memcpy(page_path, wasm_path, directory);
  memcpy(page_path + directory, "index.html", 11);
  /* The template, by sections. */
  static const char header[] = "// Generated by dyn build from std/browser/glue.js: the imports this module uses.\n";
  bool ok = append(&out, header, sizeof(header) - 1);
  enum { PRELUDE, BLOCK, SKIP, END } state = PRELUDE;
  size_t used = 0;
  for (const char *line = template; ok && *line;) {
    const char *newline = strchr(line, '\n');
    size_t length = newline ? (size_t)(newline - line) + 1 : strlen(line);
    if (length >= 9 && !memcmp(line, "//@import", 9)) {
      const char *name = line + 9;
      while (*name == ' ') ++name;
      size_t name_length = 0;
      while (name + name_length < line + length && name[name_length] != '\n' && name[name_length] != '\r' &&
             name[name_length] != ' ')
        ++name_length;
      state = imported(&names, name, name_length) ? BLOCK : SKIP;
      used += state == BLOCK;
    } else if (length >= 6 && !memcmp(line, "//@end", 6)) {
      state = END;
    } else if (state != SKIP) {
      ok = append_line(&out, line, length, file);
    }
    line += length;
  }
  if (!ok) goto done;
  /* Imports neither the glue nor the page provides: the program's own
     extern fns, which start({ imports }) must supply. */
  for (size_t i = 0; i < names.count; ++i) {
    if (!strncmp(names.names[i], "browser_", 8)) {
      bool known = false;
      for (const char *at = strstr(template, "//@import "); at; at = strstr(at + 1, "//@import ")) {
        const char *name = at + 10;
        size_t name_length = strcspn(name, " \r\n");
        if (name_length == strlen(names.names[i]) && !memcmp(name, names.names[i], name_length)) known = true;
      }
      if (!known) {
        fprintf(stderr, "error: the browser glue has no import %s (std/browser/glue.js is older than std/browser?)\n",
                names.names[i]);
        goto done;
      }
    }
  }
  if (!write_file(js_path, out.data, out.size)) goto done;
  /* The page: the module's own index.html, else one that starts the glue. */
  char own_path[4096];
  size_t own_size = 0;
  if (module_directory && snprintf(own_path, sizeof(own_path), "%s/index.html", module_directory) < (int)sizeof(own_path))
    own_page = read_file(own_path, &own_size);
  if (own_page) {
    if (!write_file(page_path, own_page, own_size)) goto done;
  } else {
    char page[8192];
    int n = snprintf(page, sizeof(page),
                     "<!doctype html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
                     "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
                     "<title>%.*s</title>\n</head>\n<body>\n<script type=\"module\">\n"
                     "import { start } from './%.*s.js';\n"
                     "start().catch((error) => console.error(error));\n</script>\n</body>\n</html>\n",
                     (int)stem, file, (int)stem, file);
    if (n < 0 || (size_t)n >= sizeof(page) || !write_file(page_path, page, (size_t)n)) goto done;
  }
  if (verbose)
    fprintf(stderr, "+ browser glue %s (%zu of the module's %zu imports), %s%s\n", js_path, used, names.count,
            page_path, own_page ? " (the module's own)" : "");
  result = 0;
done:
  for (size_t i = 0; i < names.count; ++i) free(names.names[i]);
  free(names.names);
  free(out.data);
  free(template);
  free(template_path);
  free(wasm);
  free(js_path);
  free(page_path);
  free(own_page);
  return result;
}
