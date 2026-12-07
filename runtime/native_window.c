/*
 * The window library (lib/window.msr) for programs built by the native
 * backend (messer build --native): the system side (messer_window.c) and
 * msrn_lib_win_X, which wraps msr_win_X in the native calling convention as
 * runtime/native_rt.c wraps the rest of the library (txt arguments by
 * address). Compiled into a program only when it imports window, so others
 * need no window system's libraries.
 */
#include <stdbool.h>
#include "messer_window.c"

#ifdef _WIN32
#define MSRN
#else
#define MSRN __attribute__((ms_abi))
#endif

typedef struct { /* msr_txt (runtime/messer_rt.h) */
    const char *ptr;
    int32_t len;
    uint32_t back;
} msrnw_txt;

void msrn_window_failed(const char *msg); /* native_rt.c: window.open's error */

static char *msrnw_cstr(const msrnw_txt *t) {
    char *s = malloc((size_t)t->len + 1);
    if (!s) return NULL;
    if (t->len) memcpy(s, t->ptr, (size_t)t->len);
    s[t->len] = 0;
    return s;
}

MSRN int64_t msrn_lib_win_open(const msrnw_txt *title, int64_t w, int64_t h, int64_t scale) {
    char *t = msrnw_cstr(title), err[256], msg[300];
    int id = t ? msrw_open(t, (int)w, (int)h, (int)scale, err, (int)sizeof err) : -1;
    if (id < 0) {
        snprintf(msg, sizeof msg, "window: %s", t ? err : "out of memory");
        msrn_window_failed(msg);
    }
    free(t);
    return id;
}
MSRN bool msrn_lib_win_poll(int64_t id) { return msrw_poll((int)id) != 0; }
MSRN void msrn_lib_win_present(int64_t id, uint32_t *px, int64_t w, int64_t h) { msrw_present((int)id, px, (int)w, (int)h); }
MSRN void msrn_lib_win_set_title(int64_t id, const msrnw_txt *title) {
    char *t = msrnw_cstr(title);
    if (t) msrw_set_title((int)id, t);
    free(t);
}
MSRN void msrn_lib_win_close(int64_t id) { msrw_close((int)id); }
MSRN bool msrn_lib_win_key(int64_t id, int64_t k) { return msrw_key((int)id, (int)k) != 0; }
MSRN bool msrn_lib_win_key_hit(int64_t id, int64_t k) { return msrw_key_hit((int)id, (int)k) != 0; }
MSRN int64_t msrn_lib_win_mouse_x(int64_t id) { return msrw_mouse_x((int)id); }
MSRN int64_t msrn_lib_win_mouse_y(int64_t id) { return msrw_mouse_y((int)id); }
MSRN int64_t msrn_lib_win_mouse_buttons(int64_t id) { return msrw_mouse_buttons((int)id); }
