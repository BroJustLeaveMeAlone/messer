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

/* print: values are appended to one line buffer, then written together */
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
