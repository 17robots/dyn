#ifndef DYN_BIND_INTERNAL_H
#define DYN_BIND_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Portable signed 128-bit integer (two's complement) for UB-free C11 constant
   expression evaluation under -std=c11 -Wpedantic -Werror. */
typedef struct {
  int64_t hi;
  uint64_t lo;
} BindI128;

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} BindBuf;

typedef struct {
  char *name;
  char **params; /* NULL => object-like macro */
  size_t param_count;
  bool is_fn;
  char *body;
} BindMacro;

typedef struct {
  char *name;
  char *body;
} BindStrPair;

typedef struct {
  char *name;
  BindI128 val;
} BindConstEntry;

typedef struct {
  char **items;
  size_t count;
  size_t cap;
} BindStrList;

typedef struct {
  BindStrList include_dirs;
  BindMacro *macros;
  size_t macro_count, macro_cap;
  BindStrList pragma_once;
  BindStrPair *const_macros;
  size_t const_macro_count, const_macro_cap;
  BindStrList unsupported_macros;
  int *pack_stack;
  size_t pack_count, pack_cap;
  int current_pack;
  char *error;
} BindPP;

/* Dynamic buffer helpers */
void bind_buf_init(BindBuf *b);
void bind_buf_free(BindBuf *b);
bool bind_buf_reserve(BindBuf *b, size_t extra);
bool bind_buf_push(BindBuf *b, char c);
bool bind_buf_append(BindBuf *b, const char *s, size_t n);
bool bind_buf_puts(BindBuf *b, const char *s);
bool bind_buf_printf(BindBuf *b, const char *fmt, ...);
char *bind_buf_take(BindBuf *b);

/* String helpers & lists */
char *bind_strdup(const char *s);
char *bind_strndup(const char *s, size_t n);
void bind_strlist_free(BindStrList *l);
bool bind_strlist_push(BindStrList *l, const char *s);
bool bind_strlist_push_owned(BindStrList *l, char *s);
bool bind_strlist_contains(const BindStrList *l, const char *s);
bool bind_strlist_add_unique(BindStrList *l, const char *s);

/* 128-bit integer helpers */
BindI128 bind_i128_from_i64(int64_t v);
BindI128 bind_i128_from_u64(uint64_t v);
bool bind_i128_is_zero(BindI128 a);
bool bind_i128_is_neg(BindI128 a);
int bind_i128_cmp(BindI128 a, BindI128 b);
bool bind_i128_fits_u64(BindI128 a);
bool bind_i128_fits_i64(BindI128 a);
bool bind_i128_fits_i32(BindI128 a);
BindI128 bind_i128_add(BindI128 a, BindI128 b);
BindI128 bind_i128_sub(BindI128 a, BindI128 b);
BindI128 bind_i128_neg(BindI128 a);

/* Const environment */
typedef struct {
  BindConstEntry *items;
  size_t count, cap;
} BindConstEnv;

void bind_const_env_free(BindConstEnv *env);
bool bind_const_env_set(BindConstEnv *env, const char *name, BindI128 val);
bool bind_const_env_get(const BindConstEnv *env, const char *name, BindI128 *out);

/* Literal & expression evaluation */
bool bind_is_keyword(const char *name);
char *bind_safe_name(const char *name);
bool bind_parse_c_int(const char *tok, size_t len, BindI128 *out);
bool bind_parse_c_char(const char *tok, size_t len, BindI128 *out);
bool bind_translate_string_literal(const char *value, size_t len, char **out, char **err);
bool bind_eval_const_expr(const char *expr, const BindConstEnv *env, bool undefined_zero, BindI128 *out);

/* Preprocessor */
void bind_pp_init(BindPP *pp);
void bind_pp_free(BindPP *pp);
bool bind_pp_define_obj(BindPP *pp, const char *name, const char *body);
char *bind_pp_strip_comments(const char *text);
char *bind_pp_expand(BindPP *pp, const char *text);
char *bind_pp_preprocess(BindPP *pp, const char *text, const char *current_file, int depth);

/* File & JSON helpers */
char *bind_read_file(const char *path, size_t *out_len);
bool bind_write_file(const char *path, const char *data, size_t len);
void bind_json_escape(BindBuf *b, const char *s);

#endif
