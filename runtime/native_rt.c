/*
 * The runtime for programs built by the native backend (messer build --native).
 * It's the same runtime the C backend embeds (messer_rt.h), compiled once
 * when the compiler is built, plus a few plain functions the generated
 * assembly calls (Windows x64 calling convention). Built twice: with overflow
 * checks (native_rt.o) and without (native_rt_release.o).
 */

static const char *msrn_source = "<program>";
#define MSR_SOURCE_FILE msrn_source
#include "messer_rt.h"

void msrn_start(int argc, char **argv, const char *source) {
    msrn_source = source;
    msr_rt_init(argc, argv);
}

int msrn_exit(int64_t code) { return msr_rt_exit((int)code); }

void msrn_panic(const char *msg, int64_t line) { msr_panic(msg, (int)line); }

/* print and text building: values are appended to one buffer, which is then
   written out (print) or becomes a txt (interpolation, txt(x)). Generated code
   computes every value first, so the buffer is never in use twice. */
static msr_sb msrn_line;

void msrn_put_i64(int64_t v) { msr_sb_i64(&msrn_line, v); }
void msrn_put_f64(double v) { msr_sb_f64(&msrn_line, v); }
void msrn_put_fixed(double v, int64_t precision) { msr_sb_fixed(&msrn_line, v, (int)precision); }
void msrn_put_bool(int64_t v) { msr_sb_bool(&msrn_line, v != 0); }
void msrn_put_str(const char *s, int64_t n) { msr_sb_putn(&msrn_line, s, n); }
int64_t msrn_mark(void) { return msrn_line.len; }
void msrn_pad(int64_t start, int64_t width, int64_t align, int64_t zero, int64_t numeric) {
    msr_sb_pad(&msrn_line, start, (int)width, (char)align, zero != 0, numeric != 0);
}
void msrn_println(void) {
    msr_sb_println(&msrn_line);
    msrn_line = msr_sb_new();
}

/* arithmetic that's too long to write inline */
int64_t msrn_pow_i64(int64_t base, int64_t exp, int64_t line) { return msr_pow_i64(base, exp, (int)line); }
int64_t msrn_i64_from_f64(double v, int64_t line) { return msr_i64_from_f64(v, (int)line); }
double msrn_floordiv_f64(double a, double b) { return msr_floordiv_f64(a, b); }
double msrn_mod_f64(double a, double b) { return msr_mod_f64(a, b); }

/* ---- txt ----
   Generated code keeps each txt in memory and passes its address. Every
   function that produces a txt writes an owned value (+1 reference) to *out. */

typedef msr_txt T;

void msrn_txt_retain(const T *s) { msr_txt_retain(*s); }
void msrn_txt_release(T *s) { msr_txt_release(*s); }
void msrn_put_txt(const T *s) { msr_sb_txt(&msrn_line, *s); }
/* s += "{...}" / s += txt(x): the buffer takes over s's memory when nobody
   else holds it, and msrn_finish(&s) hands it back: no copy */
void msrn_take(T *s) { msrn_line = msr_sb_take(s); }
void msrn_finish(T *out) {
    *out = msr_sb_finish(&msrn_line);
    msrn_line = msr_sb_new();
}

void msrn_txt_concat(T *out, const T *a, const T *b) { *out = msr_txt_concat(*a, *b); }
void msrn_txt_append(T *s, const T *b) { msr_txt_append(s, *b); }
int64_t msrn_txt_eq(const T *a, const T *b) { return msr_txt_eq(*a, *b); }
int64_t msrn_txt_cmp(const T *a, const T *b) { return msr_txt_cmp(*a, *b); }
int64_t msrn_txt_len(const T *s) { return msr_txt_len(*s); }
int64_t msrn_txt_contains(const T *s, const T *sub) { return msr_txt_contains(*s, *sub); }
int64_t msrn_txt_starts_with(const T *s, const T *p) { return msr_txt_starts_with(*s, *p); }
int64_t msrn_txt_ends_with(const T *s, const T *p) { return msr_txt_ends_with(*s, *p); }
void msrn_txt_upper(T *out, const T *s) { *out = msr_txt_upper(*s); }
void msrn_txt_lower(T *out, const T *s) { *out = msr_txt_lower(*s); }
void msrn_txt_trim(T *out, const T *s) { *out = msr_txt_trim(*s); }
void msrn_txt_replace(T *out, const T *s, const T *old, const T *with) { *out = msr_txt_replace(*s, *old, *with); }
void msrn_txt_repeat(T *out, const T *s, int64_t n, int64_t line) { *out = msr_txt_repeat(*s, n, (int)line); }
void msrn_txt_char_at(T *out, const T *s, int64_t i, int64_t line) { /* a view: +1 for the caller */
    *out = msr_txt_char_at(*s, i, (int)line);
    msr_txt_retain(*out);
}
void msrn_txt_slice(T *out, const T *s, int64_t a, int64_t b) {
    *out = msr_txt_slice(*s, a, b);
    msr_txt_retain(*out);
}
void msrn_input(T *out, const T *prompt) { *out = msr_input(*prompt); }
void msrn_assert_fail(const T *msg, int64_t line) {
    msr_panicf((int)line, "assertion failed: %.*s", (int)msg->len, msg->ptr);
}

/* for c in s: the next character after byte offset `off` goes to *c (the old
   one is released); returns the next offset, or -1 at the end */
int64_t msrn_txt_next(T *c, const T *s, int64_t off) {
    if (off >= s->len) return -1;
    int64_t n = msr_utf8_len((unsigned char)s->ptr[off]);
    if (off + n > s->len) n = s->len - off;
    msr_txt_release(*c);
    T v = {s->ptr + off, n, s->buf};
    msr_txt_retain(v);
    *c = v;
    return off + n;
}