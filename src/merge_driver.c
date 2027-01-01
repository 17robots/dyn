#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "syntax_tree.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
  char *data;
  size_t len, cap;
  bool oom;
} MergeBuf;

static void mb_reserve(MergeBuf *b, size_t extra) {
  if (b->oom) return;
  if (b->len + extra + 1 <= b->cap) return;
  size_t cap = b->cap ? b->cap * 2 : 1024;
  while (cap < b->len + extra + 1) cap *= 2;
  char *p = realloc(b->data, cap);
  if (!p) {
    b->oom = true;
    return;
  }
  b->data = p;
  b->cap = cap;
}

static void mb_append(MergeBuf *b, const char *s, size_t n) {
  if (!n || b->oom) return;
  mb_reserve(b, n);
  if (b->oom) return;
  memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
}

static void mb_puts(MergeBuf *b, const char *s) {
  mb_append(b, s, strlen(s));
}

static void mb_putc(MergeBuf *b, char c) {
  mb_append(b, &c, 1);
}

static char *read_file_all(const char *path, size_t *out_len) {
  *out_len = 0;
  FILE *f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "error: cannot open '%s': %s\n", path, strerror(errno));
    return NULL;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return NULL;
  }
  long sz = ftell(f);
  if (sz < 0) {
    fclose(f);
    return NULL;
  }
  if (fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return NULL;
  }
  char *buf = malloc((size_t)sz + 1);
  if (!buf) {
    fclose(f);
    return NULL;
  }
  size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
  bool err = ferror(f) != 0;
  fclose(f);
  if (err || got != (size_t)sz) {
    free(buf);
    fprintf(stderr, "error: failed reading '%s'\n", path);
    return NULL;
  }
  buf[got] = '\0';
  *out_len = got;
  return buf;
}

static bool write_file_atomic(const char *path, const char *data, size_t len) {
  if (!strcmp(path, "-")) {
    size_t wrote = len ? fwrite(data, 1, len, stdout) : 0;
    return wrote == len && fflush(stdout) == 0;
  }
  struct stat st;
  bool have_stat = stat(path, &st) == 0;
  size_t plen = strlen(path);
  char *tmp = malloc(plen + 16);
  if (!tmp) return false;
  snprintf(tmp, plen + 16, "%s.tmp.XXXXXX", path);
  int fd = mkstemp(tmp);
  if (fd < 0) {
    fprintf(stderr, "error: cannot create temp file for '%s': %s\n", path, strerror(errno));
    free(tmp);
    return false;
  }
  size_t done = 0;
  while (done < len) {
    ssize_t w = write(fd, data + done, len - done);
    if (w < 0) {
      if (errno == EINTR) continue;
      close(fd);
      unlink(tmp);
      free(tmp);
      return false;
    }
    if (w == 0) {
      close(fd);
      unlink(tmp);
      free(tmp);
      return false;
    }
    done += (size_t)w;
  }
  int fail = 0;
  if (have_stat) fail |= fchmod(fd, st.st_mode & 07777);
  fail |= close(fd);
  if (!fail) fail |= rename(tmp, path);
  if (fail) {
    fprintf(stderr, "error: failed writing '%s': %s\n", path, strerror(errno));
    unlink(tmp);
  }
  free(tmp);
  return !fail;
}

typedef enum {
  MITEM_DIRECTIVE,
  MITEM_IMPORT,
  MITEM_DECL,
  MITEM_OPAQUE
} MergeItemKind;

typedef struct {
  MergeItemKind kind;
  unsigned decl_kind; /* DynDeclarationKind for MITEM_DECL */
  char *key;          /* Canonical key for matching/sorting */
  char *text;         /* Full item text including attached leading comments */
  size_t text_len;
  char *norm;         /* Whitespace-normalized text for equality */
  bool duplicate_key; /* True if same key appears >1 time in this file */
} MergeItem;

typedef struct {
  char *header;
  size_t header_len;
  char *footer;
  size_t footer_len;
  MergeItem *items;
  size_t count, cap;
  bool has_opaque;
  bool has_duplicate_decl;
} MergeFile;

static void merge_file_free(MergeFile *mf) {
  free(mf->header);
  free(mf->footer);
  for (size_t i = 0; i < mf->count; ++i) {
    free(mf->items[i].key);
    free(mf->items[i].text);
    free(mf->items[i].norm);
  }
  free(mf->items);
  memset(mf, 0, sizeof(*mf));
}

/* Collapse horizontal whitespace outside string/char literals and strip trailing spaces. */
static char *canonical_text(const char *s, size_t n) {
  MergeBuf b = {0};
  bool in_str = false, in_chr = false, in_line_comment = false;
  bool prev_space = false;
  size_t i = 0;
  while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
  while (n > i && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) --n;
  for (; i < n; ++i) {
    char c = s[i];
    if (c == '\r') continue;
    if (in_line_comment) {
      if (c == '\n') {
        in_line_comment = false;
        while (b.len && (b.data[b.len - 1] == ' ' || b.data[b.len - 1] == '\t')) --b.len;
        mb_putc(&b, '\n');
        prev_space = false;
      } else {
        mb_putc(&b, c);
      }
      continue;
    }
    if (in_str) {
      mb_putc(&b, c);
      if (c == '\\' && i + 1 < n) mb_putc(&b, s[++i]);
      else if (c == '"') in_str = false;
      prev_space = false;
      continue;
    }
    if (in_chr) {
      mb_putc(&b, c);
      if (c == '\\' && i + 1 < n) mb_putc(&b, s[++i]);
      else if (c == '\'') in_chr = false;
      prev_space = false;
      continue;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '/') {
      in_line_comment = true;
      mb_append(&b, "//", 2);
      ++i;
      prev_space = false;
      continue;
    }
    if (c == '"') {
      in_str = true;
      mb_putc(&b, c);
      prev_space = false;
      continue;
    }
    if (c == '\'') {
      in_chr = true;
      mb_putc(&b, c);
      prev_space = false;
      continue;
    }
    if (c == ' ' || c == '\t') {
      if (!prev_space && b.len && b.data[b.len - 1] != '\n') {
        mb_putc(&b, ' ');
        prev_space = true;
      }
      continue;
    }
    if (c == '\n') {
      while (b.len && b.data[b.len - 1] == ' ') --b.len;
      mb_putc(&b, '\n');
      prev_space = false;
      continue;
    }
    mb_putc(&b, c);
    prev_space = false;
  }
  while (b.len && (b.data[b.len - 1] == ' ' || b.data[b.len - 1] == '\n')) --b.len;
  if (b.data) b.data[b.len] = '\0';
  else return strdup("");
  return b.data;
}

static size_t line_start_of(const char *text, size_t off) {
  while (off > 0 && text[off - 1] != '\n') --off;
  return off;
}

static size_t line_end_of(const char *text, size_t len, size_t off) {
  while (off < len && text[off] != '\n') ++off;
  if (off < len && text[off] == '\n') ++off;
  return off;
}

/* Scan backward from node's line start for contiguous `//` comment lines above it,
   stopping at `floor_off` or any blank/non-comment line. */
static size_t attached_comment_start(const char *text, size_t node_start, size_t floor_off) {
  size_t ls = line_start_of(text, node_start);
  if (ls <= floor_off) return node_start;
  size_t start = ls;
  while (start > floor_off) {
    size_t prev_end = start;
    size_t prev_start = line_start_of(text, prev_end - 1);
    if (prev_start < floor_off) break;
    size_t p = prev_start;
    while (p < prev_end && (text[p] == ' ' || text[p] == '\t')) ++p;
    if (p + 2 <= prev_end && text[p] == '/' && text[p + 1] == '/') {
      start = prev_start;
    } else {
      break;
    }
  }
  return start;
}

static bool trim_slice_nonempty(const char *s, size_t start, size_t end,
                                size_t *out_start, size_t *out_end) {
  while (start < end && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
    ++start;
  while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
    --end;
  *out_start = start;
  *out_end = end;
  return end > start;
}

static char *dup_slice(const char *s, size_t start, size_t end) {
  size_t n = end > start ? end - start : 0;
  char *out = malloc(n + 1);
  if (!out) return NULL;
  if (n) memcpy(out, s + start, n);
  out[n] = '\0';
  return out;
}

static bool merge_file_push(MergeFile *mf, MergeItem item) {
  if (mf->count == mf->cap) {
    size_t ncap = mf->cap ? mf->cap * 2 : 16;
    MergeItem *grown = realloc(mf->items, ncap * sizeof(*grown));
    if (!grown) return false;
    mf->items = grown;
    mf->cap = ncap;
  }
  mf->items[mf->count++] = item;
  return true;
}

static bool parse_merge_file(const char *text, size_t len, MergeFile *out) {
  memset(out, 0, sizeof(*out));
  ExpSnapshotError err = {0};
  ExpSnapshot *snap = exp_snapshot_create(text, len, NULL, &err);
  if (!snap) return false;
  const ExpSnapshotTree *tree = exp_snapshot_tree(snap);
  DynNode root = dyn_node_root(tree);
  if (dyn_node_null(root) || !dyn_node_is(root, SRC_FILE)) {
    exp_snapshot_release(snap);
    return false;
  }

  size_t prev_end = 0;
  bool first_node = true;
  for (DynNode c = dyn_node_first(root); !dyn_node_null(c); c = dyn_node_next(c)) {
    size_t cstart = dyn_node_start(c);
    size_t cend = dyn_node_end(c);
    /* Include any trailing inline comment on the same line as the node end. */
    size_t line_end = line_end_of(text, len, cend);
    size_t scan = cend;
    while (scan < line_end && (text[scan] == ' ' || text[scan] == '\t' || text[scan] == '\r'))
      ++scan;
    if (scan + 2 <= line_end && text[scan] == '/' && text[scan + 1] == '/') {
      cend = line_end;
      if (cend > 0 && text[cend - 1] == '\n') --cend;
      if (cend > 0 && text[cend - 1] == '\r') --cend;
    }

    size_t item_start = attached_comment_start(text, cstart, prev_end);
    if (first_node) {
      size_t hs, he;
      if (trim_slice_nonempty(text, 0, item_start, &hs, &he)) {
        out->header = dup_slice(text, hs, he);
        out->header_len = he - hs;
      }
      first_node = false;
    } else if (item_start > prev_end) {
      /* Preserve unattached comments between two nodes by attaching them to this item. */
      size_t gs, ge;
      if (trim_slice_nonempty(text, prev_end, item_start, &gs, &ge)) {
        item_start = line_start_of(text, gs);
      }
    }

    MergeItem item = {0};
    unsigned kind = dyn_node_kind(c);
    DynNode inner = (kind == SRC_DECLARATION) ? dyn_node_first(c) : c;
    unsigned inner_kind = dyn_node_kind(inner);
    DynDeclaration decl = {0};
    if (kind == SRC_USE || kind == SRC_IMPORT || inner_kind == SRC_USE || inner_kind == SRC_IMPORT) {
      item.kind = MITEM_IMPORT;
      item.key = canonical_text(text + cstart, cend - cstart);
    } else if (kind == SRC_TARGET || kind == SRC_LINK || kind == SRC_NO_RACE_CHECK ||
               kind == SRC_RAW || kind == SRC_FILE_DIRECTIVE || kind == SRC_ALIGN ||
               kind == EXP_META || inner_kind == SRC_ASSERT) {
      item.kind = MITEM_DIRECTIVE;
      item.key = canonical_text(text + cstart, cend - cstart);
    } else if (dyn_node_declaration(c, &decl)) {
      item.kind = MITEM_DECL;
      item.decl_kind = (unsigned)decl.kind;
      uint32_t ns = dyn_node_start(decl.name), ne = dyn_node_end(decl.name);
      size_t nlen = ne > ns ? (size_t)(ne - ns) : 0;
      item.key = malloc(nlen + 8);
      if (item.key) snprintf(item.key, nlen + 8, "%u:%.*s", (unsigned)decl.kind, (int)nlen, text + ns);
    } else {
      item.kind = MITEM_OPAQUE;
      item.key = canonical_text(text + cstart, cend - cstart);
      out->has_opaque = true;
    }

    size_t ts, te;
    if (!trim_slice_nonempty(text, item_start, cend, &ts, &te)) {
      ts = cstart;
      te = cend;
    }
    item.text = dup_slice(text, ts, te);
    item.text_len = te - ts;
    item.norm = canonical_text(text + ts, te - ts);
    if (!item.key || !item.text || !item.norm || !merge_file_push(out, item)) {
      free(item.key);
      free(item.text);
      free(item.norm);
      exp_snapshot_release(snap);
      merge_file_free(out);
      return false;
    }
    prev_end = cend;
  }

  if (first_node) {
    size_t hs, he;
    if (trim_slice_nonempty(text, 0, len, &hs, &he)) {
      out->header = dup_slice(text, hs, he);
      out->header_len = he - hs;
    }
  } else {
    size_t fs, fe;
    if (trim_slice_nonempty(text, prev_end, len, &fs, &fe)) {
      out->footer = dup_slice(text, fs, fe);
      out->footer_len = fe - fs;
    }
  }

  /* Detect duplicate declaration keys in the same file (e.g. #target conditional defs). */
  for (size_t i = 0; i < out->count; ++i) {
    if (out->items[i].kind != MITEM_DECL) continue;
    for (size_t j = i + 1; j < out->count; ++j) {
      if (out->items[j].kind == MITEM_DECL && !strcmp(out->items[i].key, out->items[j].key)) {
        out->items[i].duplicate_key = true;
        out->items[j].duplicate_key = true;
        out->has_duplicate_decl = true;
      }
    }
  }

  exp_snapshot_release(snap);
  return true;
}

static const MergeItem *find_item(const MergeFile *mf, MergeItemKind kind, const char *key) {
  for (size_t i = 0; i < mf->count; ++i)
    if (mf->items[i].kind == kind && !strcmp(mf->items[i].key, key))
      return &mf->items[i];
  return NULL;
}

static bool text_eq(const char *a, const char *b) {
  if (!a) a = "";
  if (!b) b = "";
  return strcmp(a, b) == 0;
}

static bool item_eq(const MergeItem *a, const MergeItem *b) {
  if (!a && !b) return true;
  if (!a || !b) return false;
  return strcmp(a->norm, b->norm) == 0;
}

static void emit_conflict(MergeBuf *out, const char *label_ours, const char *label_theirs,
                          const char *ours_text, size_t ours_len,
                          const char *theirs_text, size_t theirs_len) {
  mb_puts(out, "<<<<<<< ");
  mb_puts(out, label_ours);
  mb_putc(out, '\n');
  if (ours_text && ours_len) {
    mb_append(out, ours_text, ours_len);
    if (ours_text[ours_len - 1] != '\n') mb_putc(out, '\n');
  }
  mb_puts(out, "=======\n");
  if (theirs_text && theirs_len) {
    mb_append(out, theirs_text, theirs_len);
    if (theirs_text[theirs_len - 1] != '\n') mb_putc(out, '\n');
  }
  mb_puts(out, ">>>>>>> ");
  mb_puts(out, label_theirs);
  mb_putc(out, '\n');
}

static void merge_text_block(MergeBuf *out, const char *base, size_t base_len,
                             const char *ours, size_t ours_len,
                             const char *theirs, size_t theirs_len,
                             const char *label_ours, const char *label_theirs,
                             bool *has_conflict) {
  char *bn = canonical_text(base ? base : "", base_len);
  char *on = canonical_text(ours ? ours : "", ours_len);
  char *tn = canonical_text(theirs ? theirs : "", theirs_len);
  const char *chosen = NULL;
  size_t chosen_len = 0;
  bool conflict = false;
  if (text_eq(on, tn)) {
    chosen = ours; chosen_len = ours_len;
  } else if (text_eq(on, bn)) {
    chosen = theirs; chosen_len = theirs_len;
  } else if (text_eq(tn, bn)) {
    chosen = ours; chosen_len = ours_len;
  } else {
    conflict = true;
  }
  free(bn);
  free(on);
  free(tn);

  if (conflict) {
    *has_conflict = true;
    emit_conflict(out, label_ours, label_theirs, ours, ours_len, theirs, theirs_len);
    mb_putc(out, '\n');
  } else if (chosen && chosen_len) {
    mb_append(out, chosen, chosen_len);
    mb_puts(out, "\n\n");
  }
}

typedef struct {
  const MergeItem *item;
} ItemPtr;

static int cmp_item_ptr(const void *a, const void *b) {
  const ItemPtr *pa = (const ItemPtr *)a;
  const ItemPtr *pb = (const ItemPtr *)b;
  return strcmp(pa->item->key, pb->item->key);
}

static void merge_set_section(MergeBuf *out, const MergeFile *base,
                              const MergeFile *ours, const MergeFile *theirs,
                              MergeItemKind kind, bool sort_items) {
  ItemPtr *kept = NULL;
  size_t kept_count = 0, kept_cap = 0;

  /* Keep items from ours unless deleted in theirs (present in base, absent in theirs). */
  for (size_t i = 0; i < ours->count; ++i) {
    if (ours->items[i].kind != kind) continue;
    const char *k = ours->items[i].key;
    bool already = false;
    for (size_t j = 0; j < kept_count; ++j)
      if (!strcmp(kept[j].item->key, k)) { already = true; break; }
    if (already) continue;
    bool in_base = find_item(base, kind, k) != NULL;
    bool in_theirs = find_item(theirs, kind, k) != NULL;
    if (in_base && !in_theirs) continue;
    if (kept_count == kept_cap) {
      size_t ncap = kept_cap ? kept_cap * 2 : 16;
      ItemPtr *g = realloc(kept, ncap * sizeof(*g));
      if (!g) { free(kept); return; }
      kept = g; kept_cap = ncap;
    }
    kept[kept_count++].item = &ours->items[i];
  }

  /* Add items newly added in theirs (absent in base and ours). */
  for (size_t i = 0; i < theirs->count; ++i) {
    if (theirs->items[i].kind != kind) continue;
    const char *k = theirs->items[i].key;
    bool already = false;
    for (size_t j = 0; j < kept_count; ++j)
      if (!strcmp(kept[j].item->key, k)) { already = true; break; }
    if (already) continue;
    if (find_item(base, kind, k) != NULL) continue; /* deleted by ours */
    if (kept_count == kept_cap) {
      size_t ncap = kept_cap ? kept_cap * 2 : 16;
      ItemPtr *g = realloc(kept, ncap * sizeof(*g));
      if (!g) { free(kept); return; }
      kept = g; kept_cap = ncap;
    }
    kept[kept_count++].item = &theirs->items[i];
  }

  if (sort_items && kept_count > 1)
    qsort(kept, kept_count, sizeof(*kept), cmp_item_ptr);

  for (size_t i = 0; i < kept_count; ++i) {
    mb_append(out, kept[i].item->text, kept[i].item->text_len);
    mb_putc(out, '\n');
  }
  if (kept_count) mb_putc(out, '\n');
  free(kept);
}

static void merge_driver_usage(void) {
  puts("Usage: dyn merge-driver <base> <ours> <theirs> [options]\n\n"
       "AST-aware 3-way merge driver for Dyn source files (for Git and jj).\n"
       "Merges disjoint `use` imports, file directives, and top-level declarations cleanly,\n"
       "emitting localized conflict markers only on declarations edited differently by both sides.\n\n"
       "Options:\n"
       "  -o, --output <path>     Write result to <path> ('-' for stdout; default: overwrite <ours>)\n"
       "  --label-ours <label>    Conflict marker label for ours (default: 'ours')\n"
       "  --label-theirs <label>  Conflict marker label for theirs (default: 'theirs')\n\n"
       "Exit codes: 0 = clean merge, 1 = conflict markers written, 2 = error.\n\n"
       "Git setup:\n"
       "  git config merge.dyn.name \"Dyn AST merge driver\"\n"
       "  git config merge.dyn.driver \"dyn merge-driver %O %A %B\"\n"
       "  echo \"*.dyn merge=dyn\" >> .gitattributes");
}

int dyn_merge_driver_command(int argc, char **argv) {
  const char *paths[3] = {NULL, NULL, NULL};
  size_t path_count = 0;
  const char *output = NULL;
  const char *label_ours = "ours";
  const char *label_theirs = "theirs";

  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      merge_driver_usage();
      return 0;
    } else if (!strcmp(a, "-o") || !strcmp(a, "--output")) {
      if (++i >= argc) {
        fprintf(stderr, "error: %s requires a value\n", a);
        return 2;
      }
      output = argv[i];
    } else if (!strcmp(a, "--label-ours")) {
      if (++i >= argc) {
        fprintf(stderr, "error: %s requires a value\n", a);
        return 2;
      }
      label_ours = argv[i];
    } else if (!strcmp(a, "--label-theirs")) {
      if (++i >= argc) {
        fprintf(stderr, "error: %s requires a value\n", a);
        return 2;
      }
      label_theirs = argv[i];
    } else if (!strcmp(a, "--label-base")) {
      if (++i >= argc) {
        fprintf(stderr, "error: %s requires a value\n", a);
        return 2;
      }
      /* Accepted for compatibility with Git/jj driver flags. */
    } else if (a[0] == '-') {
      fprintf(stderr, "error: unknown option '%s' for merge-driver\n", a);
      return 2;
    } else if (path_count < 3) {
      paths[path_count++] = a;
    } else {
      fprintf(stderr, "error: unexpected argument '%s'\n", a);
      return 2;
    }
  }

  if (path_count != 3) {
    fprintf(stderr, "error: merge-driver requires 3 file arguments: <base> <ours> <theirs>\n");
    return 2;
  }
  if (!output) output = paths[1]; /* Git %O %A %B convention: write merged output to %A */

  size_t base_len = 0, ours_len = 0, theirs_len = 0;
  char *base_text = read_file_all(paths[0], &base_len);
  char *ours_text = base_text ? read_file_all(paths[1], &ours_len) : NULL;
  char *theirs_text = ours_text ? read_file_all(paths[2], &theirs_len) : NULL;
  if (!base_text || !ours_text || !theirs_text) {
    free(base_text);
    free(ours_text);
    free(theirs_text);
    return 2;
  }

  /* Fast paths for byte-identical revisions. */
  if (ours_len == theirs_len && (ours_len == 0 || !memcmp(ours_text, theirs_text, ours_len))) {
    bool ok = write_file_atomic(output, ours_text, ours_len);
    free(base_text); free(ours_text); free(theirs_text);
    return ok ? 0 : 2;
  }
  if (ours_len == base_len && (ours_len == 0 || !memcmp(ours_text, base_text, ours_len))) {
    bool ok = write_file_atomic(output, theirs_text, theirs_len);
    free(base_text); free(ours_text); free(theirs_text);
    return ok ? 0 : 2;
  }
  if (theirs_len == base_len && (theirs_len == 0 || !memcmp(theirs_text, base_text, theirs_len))) {
    bool ok = write_file_atomic(output, ours_text, ours_len);
    free(base_text); free(ours_text); free(theirs_text);
    return ok ? 0 : 2;
  }

  MergeFile base_f = {0}, ours_f = {0}, theirs_f = {0};
  bool parsed = parse_merge_file(base_text, base_len, &base_f) &&
                parse_merge_file(ours_text, ours_len, &ours_f) &&
                parse_merge_file(theirs_text, theirs_len, &theirs_f);

  /* Fall back safely to a whole-file conflict if any side fails to parse or contains
     opaque/duplicate conditional top-level items we cannot unambiguously key. */
  if (!parsed || base_f.has_opaque || ours_f.has_opaque || theirs_f.has_opaque ||
      base_f.has_duplicate_decl || ours_f.has_duplicate_decl || theirs_f.has_duplicate_decl) {
    MergeBuf fallback = {0};
    emit_conflict(&fallback, label_ours, label_theirs, ours_text, ours_len, theirs_text, theirs_len);
    bool ok = !fallback.oom && write_file_atomic(output, fallback.data ? fallback.data : "", fallback.len);
    free(fallback.data);
    merge_file_free(&base_f); merge_file_free(&ours_f); merge_file_free(&theirs_f);
    free(base_text); free(ours_text); free(theirs_text);
    return ok ? 1 : 2;
  }

  MergeBuf out = {0};
  bool has_conflict = false;

  /* 1. Leading file header comments. */
  merge_text_block(&out, base_f.header, base_f.header_len,
                   ours_f.header, ours_f.header_len,
                   theirs_f.header, theirs_f.header_len,
                   label_ours, label_theirs, &has_conflict);

  /* 2. File-level directives (#raw, #target, #link, #no_race_check, ...). */
  merge_set_section(&out, &base_f, &ours_f, &theirs_f, MITEM_DIRECTIVE, false);

  /* 3. Imports (`use` / `import`) — 3-way set merge, sorted canonically. */
  merge_set_section(&out, &base_f, &ours_f, &theirs_f, MITEM_IMPORT, true);

  /* 4. Named top-level declarations in ours order. */
  for (size_t i = 0; i < ours_f.count; ++i) {
    const MergeItem *o = &ours_f.items[i];
    if (o->kind != MITEM_DECL) continue;
    const MergeItem *b = find_item(&base_f, MITEM_DECL, o->key);
    const MergeItem *t = find_item(&theirs_f, MITEM_DECL, o->key);
    if (b && t) {
      if (item_eq(o, t) || item_eq(t, b)) {
        mb_append(&out, o->text, o->text_len);
        mb_puts(&out, "\n\n");
      } else if (item_eq(o, b)) {
        mb_append(&out, t->text, t->text_len);
        mb_puts(&out, "\n\n");
      } else {
        has_conflict = true;
        emit_conflict(&out, label_ours, label_theirs, o->text, o->text_len, t->text, t->text_len);
        mb_putc(&out, '\n');
      }
    } else if (b && !t) {
      /* Deleted by theirs. */
      if (!item_eq(o, b)) {
        has_conflict = true;
        emit_conflict(&out, label_ours, label_theirs, o->text, o->text_len, "", 0);
        mb_putc(&out, '\n');
      }
    } else if (!b && t) {
      /* Added by both sides with the same name. */
      if (item_eq(o, t)) {
        mb_append(&out, o->text, o->text_len);
        mb_puts(&out, "\n\n");
      } else {
        has_conflict = true;
        emit_conflict(&out, label_ours, label_theirs, o->text, o->text_len, t->text, t->text_len);
        mb_putc(&out, '\n');
      }
    } else {
      /* Added only by ours. */
      mb_append(&out, o->text, o->text_len);
      mb_puts(&out, "\n\n");
    }
  }

  /* 5. Declarations present in theirs but absent from ours. */
  for (size_t i = 0; i < theirs_f.count; ++i) {
    const MergeItem *t = &theirs_f.items[i];
    if (t->kind != MITEM_DECL) continue;
    if (find_item(&ours_f, MITEM_DECL, t->key)) continue;
    const MergeItem *b = find_item(&base_f, MITEM_DECL, t->key);
    if (!b) {
      /* Added only by theirs. */
      mb_append(&out, t->text, t->text_len);
      mb_puts(&out, "\n\n");
    } else if (!item_eq(t, b)) {
      /* Deleted by ours, modified by theirs. */
      has_conflict = true;
      emit_conflict(&out, label_ours, label_theirs, "", 0, t->text, t->text_len);
      mb_putc(&out, '\n');
    }
  }

  /* 6. Trailing footer comments. */
  merge_text_block(&out, base_f.footer, base_f.footer_len,
                   ours_f.footer, ours_f.footer_len,
                   theirs_f.footer, theirs_f.footer_len,
                   label_ours, label_theirs, &has_conflict);

  /* Trim extra trailing blank lines to a single newline. */
  while (out.len > 1 && out.data[out.len - 1] == '\n' && out.data[out.len - 2] == '\n')
    --out.len;
  if (out.data) out.data[out.len] = '\0';

  if (out.oom) {
    free(out.data);
    merge_file_free(&base_f); merge_file_free(&ours_f); merge_file_free(&theirs_f);
    free(base_text); free(ours_text); free(theirs_text);
    return 2;
  }

  const char *final_text = out.data ? out.data : "";
  size_t final_len = out.len;
  char *formatted = NULL;
  size_t formatted_len = 0;

  /* Canonically format clean merges with dyn fmt. */
  if (!has_conflict && final_len > 0) {
    DynSource src = {0};
    src.path = (char *)paths[1];
    src.text = (char *)final_text;
    src.length = final_len;
    if (dyn_format_syntax_ok(&src, false) && dyn_format_source(&src, &formatted, &formatted_len)) {
      final_text = formatted;
      final_len = formatted_len;
    }
  }

  bool ok = write_file_atomic(output, final_text, final_len);
  free(formatted);
  free(out.data);
  merge_file_free(&base_f); merge_file_free(&ours_f); merge_file_free(&theirs_f);
  free(base_text); free(ours_text); free(theirs_text);
  if (!ok) return 2;
  return has_conflict ? 1 : 0;
}
