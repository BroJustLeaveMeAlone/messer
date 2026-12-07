/* The window library's system side (lib/window.msr): windows showing a
   picture each, with the keyboard and the mouse. Compiled into a program that
   imports window, next to the C the compiler makes.

   Windows: Win32 and GDI (part of every Windows). Linux: X11, loaded when the
   first window opens (libX11.so.6), so building needs no X11 headers or
   libraries. macOS: AppKit, loaded the same way (messer_window_mac.c).
   WebAssembly: a page in the browser for each window, through Messer's runner.

   Up to MSRW_MAX windows are open at once; each is a slot, and the program
   names it by the slot's number. Every system side gives the same five
   functions, msrw_sys_open/pump/present/title/close; the rest is shared.

   Keys are numbered by msrw_key: letters as their capitals ('A'..'Z'),
   digits '0'..'9', space 32, and the MSRW_* codes below for the rest. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MSRW_LEFT = 256, MSRW_RIGHT, MSRW_UP, MSRW_DOWN, MSRW_ESCAPE, MSRW_ENTER, MSRW_SHIFT,
       MSRW_CTRL, MSRW_TAB, MSRW_BACKSPACE, MSRW_KEYS = 512 };
#define MSRW_MAX 16

typedef struct {
    int open;            /* 1 while shown */
    int w, h, scale;     /* picture size, and screen pixels per picture pixel */
    int mx, my, mb;      /* mouse in picture pixels, buttons (1 left, 2 right, 4 middle) */
    unsigned char down[MSRW_KEYS], hit[MSRW_KEYS];
    void *sys;           /* the system side's own */
    int used;            /* the slot is taken (until msrw_close) */
    unsigned char fresh[MSRW_KEYS]; /* keys pressed since this window's last poll */
} msrw_win;

static msrw_win msrw_wins[MSRW_MAX];

/* a key of wd went down (1) or up (0) */
static void msrw_press(msrw_win *wd, int k, int down) {
    if (k < 0 || k >= MSRW_KEYS) return;
    if (down && !wd->down[k]) wd->fresh[k] = 1;
    wd->down[k] = (unsigned char)down;
}

/* wd lost the focus: every key up */
static void msrw_release_all(msrw_win *wd) { memset(wd->down, 0, sizeof wd->down); }

static msrw_win *msrw_at(int id) { return id >= 0 && id < MSRW_MAX && msrw_wins[id].used ? &msrw_wins[id] : NULL; }

#if defined(_WIN32)
#include <windows.h>

typedef struct {
    HWND hwnd;
    BITMAPINFO bmi;
    uint32_t *last; /* the last picture shown */
} msrw_w32;

static int msrw_map(WPARAM vk) {
    if (vk >= 'A' && vk <= 'Z') return (int)vk;
    if (vk >= '0' && vk <= '9') return (int)vk;
    switch (vk) {
    case VK_SPACE: return 32;
    case VK_LEFT: return MSRW_LEFT;
    case VK_RIGHT: return MSRW_RIGHT;
    case VK_UP: return MSRW_UP;
    case VK_DOWN: return MSRW_DOWN;
    case VK_ESCAPE: return MSRW_ESCAPE;
    case VK_RETURN: return MSRW_ENTER;
    case VK_SHIFT: return MSRW_SHIFT;
    case VK_CONTROL: return MSRW_CTRL;
    case VK_TAB: return MSRW_TAB;
    case VK_BACK: return MSRW_BACKSPACE;
    }
    return -1;
}

static void msrw_blit(msrw_win *wd, HDC dc) {
    msrw_w32 *s = wd->sys;
    if (!s->last) return;
    StretchDIBits(dc, 0, 0, wd->w * wd->scale, wd->h * wd->scale, 0, 0, wd->w, wd->h, s->last, &s->bmi,
                  DIB_RGB_COLORS, SRCCOPY);
}

static LRESULT CALLBACK msrw_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    msrw_win *wd = (msrw_win *)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!wd) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_CLOSE:
        wd->open = 0; /* msrw_close destroys it */
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        msrw_press(wd, msrw_map(w), 1);
        return 0;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        msrw_press(wd, msrw_map(w), 0);
        return 0;
    case WM_KILLFOCUS:
        msrw_release_all(wd);
        return 0;
    case WM_MOUSEMOVE:
        wd->mx = (int)(short)LOWORD(l) / wd->scale;
        wd->my = (int)(short)HIWORD(l) / wd->scale;
        return 0;
    case WM_LBUTTONDOWN: wd->mb |= 1; SetCapture(h); return 0;
    case WM_LBUTTONUP: wd->mb &= ~1; ReleaseCapture(); return 0;
    case WM_RBUTTONDOWN: wd->mb |= 2; return 0;
    case WM_RBUTTONUP: wd->mb &= ~2; return 0;
    case WM_MBUTTONDOWN: wd->mb |= 4; return 0;
    case WM_MBUTTONUP: wd->mb &= ~4; return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        msrw_blit(wd, dc);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

static int msrw_sys_open(msrw_win *wd, const char *title, char *err, int errn) {
    msrw_w32 *s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, (size_t)errn, "out of memory");
        return 0;
    }
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = msrw_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"MesserWindow";
    RegisterClassExW(&wc); /* (already registered after a first window: fine) */
    wchar_t wtitle[512];
    if (!MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 512)) wtitle[0] = 0;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = {0, 0, wd->w * wd->scale, wd->h * wd->scale};
    AdjustWindowRect(&r, style, FALSE);
    s->hwnd = CreateWindowExW(0, L"MesserWindow", wtitle, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                              r.bottom - r.top, NULL, NULL, inst, NULL);
    if (!s->hwnd) {
        snprintf(err, (size_t)errn, "couldn't make a window (error %lu)", (unsigned long)GetLastError());
        free(s);
        return 0;
    }
    s->bmi.bmiHeader.biSize = sizeof s->bmi.bmiHeader;
    s->bmi.bmiHeader.biWidth = wd->w;
    s->bmi.bmiHeader.biHeight = -wd->h; /* top row first */
    s->bmi.bmiHeader.biPlanes = 1;
    s->bmi.bmiHeader.biBitCount = 32;
    s->bmi.bmiHeader.biCompression = BI_RGB;
    wd->sys = s;
    SetWindowLongPtrW(s->hwnd, GWLP_USERDATA, (LONG_PTR)wd);
    ShowWindow(s->hwnd, SW_SHOW);
    UpdateWindow(s->hwnd);
    return 1;
}

static void msrw_sys_pump(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static void msrw_sys_present(msrw_win *wd, const uint32_t *px) {
    msrw_w32 *s = wd->sys;
    size_t n = (size_t)wd->w * (size_t)wd->h * 4;
    if (!s->last) s->last = malloc(n);
    if (!s->last) return;
    memcpy(s->last, px, n);
    HDC dc = GetDC(s->hwnd);
    msrw_blit(wd, dc);
    ReleaseDC(s->hwnd, dc);
}

static void msrw_sys_title(msrw_win *wd, const char *title) {
    msrw_w32 *s = wd->sys;
    wchar_t wtitle[512];
    if (MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 512)) SetWindowTextW(s->hwnd, wtitle);
}

static void msrw_sys_close(msrw_win *wd) {
    msrw_w32 *s = wd->sys;
    SetWindowLongPtrW(s->hwnd, GWLP_USERDATA, 0);
    DestroyWindow(s->hwnd);
    free(s->last);
    free(s);
}

#elif defined(__APPLE__)
#include "messer_window_mac.c"

#elif defined(__linux__) || defined(__FreeBSD__)
#include <dlfcn.h>

/* Just enough of Xlib, by hand (the layouts of LP64 systems). */
typedef unsigned long XID;
typedef struct {
    int width, height, xoffset, format;
    char *data;
} XImagePart; /* the start of XImage: data is set to NULL before XFree */
typedef union {
    int type;
    long pad[24];
} XEvent;

static struct {
    void *(*OpenDisplay)(const char *);
    int (*DefaultScreen)(void *);
    XID (*RootWindow)(void *, int);
    XID (*CreateSimpleWindow)(void *, XID, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long);
    int (*StoreName)(void *, XID, const char *);
    int (*SelectInput)(void *, XID, long);
    int (*MapWindow)(void *, XID);
    unsigned long (*InternAtom)(void *, const char *, int);
    int (*SetWMProtocols)(void *, XID, unsigned long *, int);
    int (*Pending)(void *);
    int (*NextEvent)(void *, XEvent *);
    unsigned long (*LookupKeysym)(void *, int);
    void *(*DefaultVisual)(void *, int);
    int (*DefaultDepth)(void *, int);
    void *(*DefaultGC)(void *, int);
    void *(*CreateImage)(void *, void *, unsigned, int, int, char *, unsigned, unsigned, int, int);
    int (*PutImage)(void *, XID, void *, void *, int, int, int, int, unsigned, unsigned);
    int (*Flush)(void *);
    int (*DestroyWindow)(void *, XID);
    int (*CloseDisplay)(void *);
    int (*Free)(void *);
} X;
static void *msrw_dpy; /* open while any window is */

static int msrw_count(void) {
    int n = 0;
    for (int i = 0; i < MSRW_MAX; i++) n += msrw_wins[i].used;
    return n;
}
static unsigned long msrw_del;

typedef struct {
    XID win;
    uint32_t *last, *big; /* the last picture shown, and it scaled up */
} msrw_x11;

static int msrw_load(char *err, int errn) {
    static void *lib;
    if (lib) return 1;
    lib = dlopen("libX11.so.6", RTLD_NOW);
    if (!lib) lib = dlopen("libX11.so", RTLD_NOW);
    if (!lib) {
        snprintf(err, (size_t)errn, "windows need X11 (libX11.so.6 wasn't found)");
        return 0;
    }
#define MSRW_SYM(f) *(void **)&X.f = dlsym(lib, "X" #f); if (!X.f) { snprintf(err, (size_t)errn, "libX11 has no X" #f); return 0; }
    MSRW_SYM(OpenDisplay) MSRW_SYM(DefaultScreen) MSRW_SYM(RootWindow) MSRW_SYM(CreateSimpleWindow)
    MSRW_SYM(StoreName) MSRW_SYM(SelectInput) MSRW_SYM(MapWindow) MSRW_SYM(InternAtom) MSRW_SYM(SetWMProtocols)
    MSRW_SYM(Pending) MSRW_SYM(NextEvent) MSRW_SYM(LookupKeysym) MSRW_SYM(DefaultVisual) MSRW_SYM(DefaultDepth)
    MSRW_SYM(DefaultGC) MSRW_SYM(CreateImage) MSRW_SYM(PutImage) MSRW_SYM(Flush) MSRW_SYM(DestroyWindow)
    MSRW_SYM(CloseDisplay) MSRW_SYM(Free)
#undef MSRW_SYM
    return 1;
}

static int msrw_map(unsigned long ks) {
    if (ks >= 'a' && ks <= 'z') return (int)(ks - 'a' + 'A');
    if (ks >= 'A' && ks <= 'Z') return (int)ks;
    if (ks >= '0' && ks <= '9') return (int)ks;
    switch (ks) {
    case 0x20: return 32;
    case 0xff51: return MSRW_LEFT;
    case 0xff52: return MSRW_UP;
    case 0xff53: return MSRW_RIGHT;
    case 0xff54: return MSRW_DOWN;
    case 0xff1b: return MSRW_ESCAPE;
    case 0xff0d: return MSRW_ENTER;
    case 0xffe1: case 0xffe2: return MSRW_SHIFT;
    case 0xffe3: case 0xffe4: return MSRW_CTRL;
    case 0xff09: return MSRW_TAB;
    case 0xff08: return MSRW_BACKSPACE;
    }
    return -1;
}

static void msrw_blit(msrw_win *wd) {
    msrw_x11 *s = wd->sys;
    if (!s->last || !wd->open) return;
    int k = wd->scale, bw = wd->w * k, bh = wd->h * k;
    if (!s->big) s->big = malloc((size_t)bw * (size_t)bh * 4);
    if (!s->big) return;
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) s->big[(size_t)y * bw + x] = s->last[(size_t)(y / k) * wd->w + x / k];
    int scr = X.DefaultScreen(msrw_dpy);
    XImagePart *img = X.CreateImage(msrw_dpy, X.DefaultVisual(msrw_dpy, scr), (unsigned)X.DefaultDepth(msrw_dpy, scr),
                                    2 /* ZPixmap */, 0, (char *)s->big, (unsigned)bw, (unsigned)bh, 32, 0);
    if (!img) return;
    X.PutImage(msrw_dpy, s->win, X.DefaultGC(msrw_dpy, scr), img, 0, 0, 0, 0, (unsigned)bw, (unsigned)bh);
    img->data = NULL; /* ours */
    X.Free(img);
    X.Flush(msrw_dpy);
}

static int msrw_sys_open(msrw_win *wd, const char *title, char *err, int errn) {
    if (!msrw_load(err, errn)) return 0;
    if (!msrw_dpy) {
        msrw_dpy = X.OpenDisplay(NULL);
        if (!msrw_dpy) {
            snprintf(err, (size_t)errn, "can't reach the display (is DISPLAY set?)");
            return 0;
        }
        msrw_del = X.InternAtom(msrw_dpy, "WM_DELETE_WINDOW", 0);
    }
    msrw_x11 *s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, (size_t)errn, "out of memory");
        return 0;
    }
    int scr = X.DefaultScreen(msrw_dpy);
    s->win = X.CreateSimpleWindow(msrw_dpy, X.RootWindow(msrw_dpy, scr), 0, 0, (unsigned)(wd->w * wd->scale),
                                  (unsigned)(wd->h * wd->scale), 0, 0, 0);
    X.StoreName(msrw_dpy, s->win, title);
    /* KeyPress, KeyRelease, ButtonPress, ButtonRelease, PointerMotion, Exposure, FocusChange */
    X.SelectInput(msrw_dpy, s->win, (1L << 0) | (1L << 1) | (1L << 2) | (1L << 3) | (1L << 6) | (1L << 15) | (1L << 21));
    X.SetWMProtocols(msrw_dpy, s->win, &msrw_del, 1);
    X.MapWindow(msrw_dpy, s->win);
    X.Flush(msrw_dpy);
    wd->sys = s;
    return 1;
}

static void msrw_sys_pump(void) {
    if (!msrw_dpy) return;
    while (X.Pending(msrw_dpy)) {
        XEvent e;
        X.NextEvent(msrw_dpy, &e);
        char *p = (char *)&e;
        XID xw = *(XID *)(p + 32); /* XAnyEvent's window */
        msrw_win *wd = NULL;
        for (int i = 0; i < MSRW_MAX; i++)
            if (msrw_wins[i].used && ((msrw_x11 *)msrw_wins[i].sys)->win == xw) wd = &msrw_wins[i];
        if (!wd) continue;
        switch (e.type) {
        case 2: /* KeyPress */
        case 3: /* KeyRelease */
            msrw_press(wd, msrw_map(X.LookupKeysym(&e, 0)), e.type == 2);
            break;
        case 4: /* ButtonPress */
        case 5: { /* ButtonRelease */
            unsigned b = *(unsigned *)(p + 84);
            int bit = b == 1 ? 1 : b == 3 ? 2 : b == 2 ? 4 : 0;
            if (e.type == 4) wd->mb |= bit; else wd->mb &= ~bit;
            break;
        }
        case 6: /* MotionNotify */
            wd->mx = *(int *)(p + 64) / wd->scale;
            wd->my = *(int *)(p + 68) / wd->scale;
            break;
        case 10: /* FocusOut */
            msrw_release_all(wd);
            break;
        case 12: /* Expose */
            msrw_blit(wd);
            break;
        case 33: /* ClientMessage: the close button */
            if ((unsigned long)*(long *)(p + 56) == msrw_del) wd->open = 0;
            break;
        }
    }
}

static void msrw_sys_present(msrw_win *wd, const uint32_t *px) {
    msrw_x11 *s = wd->sys;
    size_t n = (size_t)wd->w * (size_t)wd->h * 4;
    if (!s->last) s->last = malloc(n);
    if (!s->last) return;
    memcpy(s->last, px, n);
    msrw_blit(wd);
}

static void msrw_sys_title(msrw_win *wd, const char *title) {
    X.StoreName(msrw_dpy, ((msrw_x11 *)wd->sys)->win, title);
    X.Flush(msrw_dpy);
}

static void msrw_sys_close(msrw_win *wd) {
    msrw_x11 *s = wd->sys;
    X.DestroyWindow(msrw_dpy, s->win);
    free(s->last);
    free(s->big);
    free(s);
    wd->sys = NULL;
    if (msrw_count() == 1) { /* this was the last one */
        X.CloseDisplay(msrw_dpy);
        msrw_dpy = NULL;
    } else {
        X.Flush(msrw_dpy);
    }
}

#elif defined(__wasi__)
/* WebAssembly: each window is a browser page that Messer's runner
   (runtime/messer_wasi.mjs) serves on this machine and opens; the pictures
   go to it, the keys and the mouse come back, through messer.win. Every call
   names its window in the bits of op above the first 8. */
__attribute__((import_module("messer"), import_name("win"))) int32_t msrw_host(int32_t op, int32_t a, int32_t b, int32_t c,
                                                                                 const void *in, int32_t inlen, void *out,
                                                                                 int32_t outcap);
enum { MSRW_OPEN = 1, MSRW_POLL, MSRW_PRESENT, MSRW_TITLE, MSRW_CLOSE, MSRW_EVENTS = 256 };

static int32_t msrw_op(msrw_win *wd, int op) { return op | (int32_t)(wd - msrw_wins) << 8; }

static int msrw_sys_open(msrw_win *wd, const char *title, char *err, int errn) {
    int32_t r = msrw_host(msrw_op(wd, MSRW_OPEN), wd->w, wd->h, wd->scale, title, (int32_t)strlen(title), err, errn - 1);
    if (r < 0) {
        err[-r < errn ? -r : errn - 1] = 0;
        return 0;
    }
    return 1;
}

static void msrw_sys_pump(void) {
    for (int i = 0; i < MSRW_MAX; i++) {
        msrw_win *wd = &msrw_wins[i];
        if (!wd->used || !wd->open) continue;
        /* what happened: open, mouse x, y, buttons, a key count, then each key and 1 (down) or 0 */
        int32_t ev[5 + 2 * MSRW_EVENTS];
        msrw_host(msrw_op(wd, MSRW_POLL), MSRW_EVENTS, 0, 0, NULL, 0, ev, (int32_t)sizeof ev);
        wd->open = ev[0];
        wd->mx = ev[1];
        wd->my = ev[2];
        wd->mb = ev[3];
        for (int k = 0; k < ev[4] && k < MSRW_EVENTS; k++) {
            if (ev[5 + 2 * k] == -1) msrw_release_all(wd); /* the page lost the focus */
            else msrw_press(wd, ev[5 + 2 * k], ev[6 + 2 * k]);
        }
    }
}

static void msrw_sys_present(msrw_win *wd, const uint32_t *px) {
    msrw_host(msrw_op(wd, MSRW_PRESENT), wd->w, wd->h, 0, px, wd->w * wd->h * 4, NULL, 0);
}

static void msrw_sys_title(msrw_win *wd, const char *title) {
    msrw_host(msrw_op(wd, MSRW_TITLE), 0, 0, 0, title, (int32_t)strlen(title), NULL, 0);
}

static void msrw_sys_close(msrw_win *wd) { msrw_host(msrw_op(wd, MSRW_CLOSE), 0, 0, 0, NULL, 0, NULL, 0); }

#else
static int msrw_sys_open(msrw_win *wd, const char *title, char *err, int errn) {
    (void)wd; (void)title;
    snprintf(err, (size_t)errn, "windows aren't available on this system yet (Windows, Linux and macOS only)");
    return 0;
}
static void msrw_sys_pump(void) {}
static void msrw_sys_present(msrw_win *wd, const uint32_t *px) { (void)wd; (void)px; }
static void msrw_sys_title(msrw_win *wd, const char *title) { (void)wd; (void)title; }
static void msrw_sys_close(msrw_win *wd) { (void)wd; }
#endif

/* a new window: its number, or -1 with err filled */
int msrw_open(const char *title, int w, int h, int scale, char *err, int errn) {
    int id = 0;
    while (id < MSRW_MAX && msrw_wins[id].used) id++;
    if (id == MSRW_MAX) {
        snprintf(err, (size_t)errn, "%d windows are open already, the most there can be", MSRW_MAX);
        return -1;
    }
    msrw_win *wd = &msrw_wins[id];
    memset(wd, 0, sizeof *wd);
    wd->w = w;
    wd->h = h;
    wd->scale = scale;
    wd->used = 1; /* (taken while the system side opens it) */
    wd->open = 1;
    if (!msrw_sys_open(wd, title, err, errn)) {
        memset(wd, 0, sizeof *wd);
        return -1;
    }
    return id;
}

/* reads what happened to every window; the keys pressed on window id since
   its last poll become its hits. Whether it's still open. */
int msrw_poll(int id) {
    msrw_sys_pump();
    msrw_win *wd = msrw_at(id);
    if (!wd) return 0;
    memcpy(wd->hit, wd->fresh, sizeof wd->hit);
    memset(wd->fresh, 0, sizeof wd->fresh);
    return wd->open;
}

void msrw_present(int id, const uint32_t *px, int w, int h) {
    msrw_win *wd = msrw_at(id);
    if (wd && wd->open && w == wd->w && h == wd->h) msrw_sys_present(wd, px);
}

void msrw_set_title(int id, const char *title) {
    msrw_win *wd = msrw_at(id);
    if (wd && wd->open) msrw_sys_title(wd, title);
}

void msrw_close(int id) {
    msrw_win *wd = msrw_at(id);
    if (!wd) return;
    msrw_sys_close(wd);
    memset(wd, 0, sizeof *wd);
}

int msrw_key(int id, int k) {
    msrw_win *wd = msrw_at(id);
    return wd && k >= 0 && k < MSRW_KEYS && wd->down[k];
}
int msrw_key_hit(int id, int k) {
    msrw_win *wd = msrw_at(id);
    return wd && k >= 0 && k < MSRW_KEYS && wd->hit[k];
}
int msrw_mouse_x(int id) { msrw_win *wd = msrw_at(id); return wd ? wd->mx : 0; }
int msrw_mouse_y(int id) { msrw_win *wd = msrw_at(id); return wd ? wd->my : 0; }
int msrw_mouse_buttons(int id) { msrw_win *wd = msrw_at(id); return wd ? wd->mb : 0; }
