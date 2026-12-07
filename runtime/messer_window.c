/* The window library's system side (lib/window.msr): one window showing a
   picture, with the keyboard and the mouse. Compiled into a program that
   imports window, next to the C the compiler makes.

   Windows: Win32 and GDI (part of every Windows). Linux: X11, loaded when the
   window opens (libX11.so.6), so building needs no X11 headers or libraries.
   WebAssembly: a page in the browser, through Messer's runner. macOS: not yet.

   Keys are numbered by msrw_key: letters as their capitals ('A'..'Z'),
   digits '0'..'9', space 32, and the MSRW_* codes below for the rest. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MSRW_LEFT = 256, MSRW_RIGHT, MSRW_UP, MSRW_DOWN, MSRW_ESCAPE, MSRW_ENTER, MSRW_SHIFT,
       MSRW_CTRL, MSRW_TAB, MSRW_BACKSPACE, MSRW_KEYS = 512 };

static unsigned char msrw_down[MSRW_KEYS], msrw_hit[MSRW_KEYS];
static int msrw_mx, msrw_my, msrw_mb, msrw_open_, msrw_w, msrw_h, msrw_scale = 1;
static uint32_t *msrw_last; /* the last picture shown, 0x00RRGGBB, at its size */

static void msrw_press(int k, int down) {
    if (k < 0 || k >= MSRW_KEYS) return;
    if (down && !msrw_down[k]) msrw_hit[k] = 1;
    msrw_down[k] = (unsigned char)down;
}

static void msrw_keep(const uint32_t *px, int w, int h) {
    if (!msrw_last) msrw_last = malloc((size_t)w * (size_t)h * 4);
    if (msrw_last) memcpy(msrw_last, px, (size_t)w * (size_t)h * 4);
}

#if defined(_WIN32)
#include <windows.h>

static HWND msrw_hwnd;
static BITMAPINFO msrw_bmi;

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

static void msrw_blit(HDC dc) {
    if (!msrw_last) return;
    StretchDIBits(dc, 0, 0, msrw_w * msrw_scale, msrw_h * msrw_scale, 0, 0, msrw_w, msrw_h, msrw_last, &msrw_bmi,
                  DIB_RGB_COLORS, SRCCOPY);
}

static LRESULT CALLBACK msrw_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CLOSE:
    case WM_DESTROY:
        msrw_open_ = 0;
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        msrw_press(msrw_map(w), 1);
        return 0;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        msrw_press(msrw_map(w), 0);
        return 0;
    case WM_KILLFOCUS:
        memset(msrw_down, 0, sizeof msrw_down);
        return 0;
    case WM_MOUSEMOVE:
        msrw_mx = (int)(short)LOWORD(l) / msrw_scale;
        msrw_my = (int)(short)HIWORD(l) / msrw_scale;
        return 0;
    case WM_LBUTTONDOWN: msrw_mb |= 1; SetCapture(h); return 0;
    case WM_LBUTTONUP: msrw_mb &= ~1; ReleaseCapture(); return 0;
    case WM_RBUTTONDOWN: msrw_mb |= 2; return 0;
    case WM_RBUTTONUP: msrw_mb &= ~2; return 0;
    case WM_MBUTTONDOWN: msrw_mb |= 4; return 0;
    case WM_MBUTTONUP: msrw_mb &= ~4; return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        msrw_blit(dc);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

int msrw_open(const char *title, int w, int h, int scale, char *err, int errn) {
    if (msrw_open_ || msrw_hwnd) {
        snprintf(err, (size_t)errn, "a window is already open (one at a time for now)");
        return 0;
    }
    msrw_w = w;
    msrw_h = h;
    msrw_scale = scale;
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
    RECT r = {0, 0, w * scale, h * scale};
    AdjustWindowRect(&r, style, FALSE);
    msrw_hwnd = CreateWindowExW(0, L"MesserWindow", wtitle, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                                r.bottom - r.top, NULL, NULL, inst, NULL);
    if (!msrw_hwnd) {
        snprintf(err, (size_t)errn, "couldn't make a window (error %lu)", (unsigned long)GetLastError());
        return 0;
    }
    memset(&msrw_bmi, 0, sizeof msrw_bmi);
    msrw_bmi.bmiHeader.biSize = sizeof msrw_bmi.bmiHeader;
    msrw_bmi.bmiHeader.biWidth = w;
    msrw_bmi.bmiHeader.biHeight = -h; /* top row first */
    msrw_bmi.bmiHeader.biPlanes = 1;
    msrw_bmi.bmiHeader.biBitCount = 32;
    msrw_bmi.bmiHeader.biCompression = BI_RGB;
    ShowWindow(msrw_hwnd, SW_SHOW);
    UpdateWindow(msrw_hwnd);
    msrw_open_ = 1;
    return 1;
}

int msrw_poll(void) {
    memset(msrw_hit, 0, sizeof msrw_hit);
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return msrw_open_;
}

void msrw_present(const uint32_t *px, int w, int h) {
    if (!msrw_open_ || w != msrw_w || h != msrw_h) return;
    msrw_keep(px, w, h);
    HDC dc = GetDC(msrw_hwnd);
    msrw_blit(dc);
    ReleaseDC(msrw_hwnd, dc);
}

void msrw_set_title(const char *title) {
    wchar_t wtitle[512];
    if (msrw_hwnd && MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 512)) SetWindowTextW(msrw_hwnd, wtitle);
}

void msrw_close(void) {
    if (msrw_hwnd) DestroyWindow(msrw_hwnd);
    msrw_hwnd = NULL;
    msrw_open_ = 0;
    free(msrw_last);
    msrw_last = NULL;
}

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
static void *msrw_dpy;
static XID msrw_win;
static unsigned long msrw_del;
static uint32_t *msrw_big; /* the picture scaled up */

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

static void msrw_blit(void) {
    if (!msrw_last || !msrw_open_) return;
    int s = msrw_scale, bw = msrw_w * s, bh = msrw_h * s;
    if (!msrw_big) msrw_big = malloc((size_t)bw * (size_t)bh * 4);
    if (!msrw_big) return;
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) msrw_big[(size_t)y * bw + x] = msrw_last[(size_t)(y / s) * msrw_w + x / s];
    int scr = X.DefaultScreen(msrw_dpy);
    XImagePart *img = X.CreateImage(msrw_dpy, X.DefaultVisual(msrw_dpy, scr), (unsigned)X.DefaultDepth(msrw_dpy, scr),
                                    2 /* ZPixmap */, 0, (char *)msrw_big, (unsigned)bw, (unsigned)bh, 32, 0);
    if (!img) return;
    X.PutImage(msrw_dpy, msrw_win, X.DefaultGC(msrw_dpy, scr), img, 0, 0, 0, 0, (unsigned)bw, (unsigned)bh);
    img->data = NULL; /* ours */
    X.Free(img);
    X.Flush(msrw_dpy);
}

int msrw_open(const char *title, int w, int h, int scale, char *err, int errn) {
    if (msrw_open_) {
        snprintf(err, (size_t)errn, "a window is already open (one at a time for now)");
        return 0;
    }
    if (!msrw_load(err, errn)) return 0;
    msrw_dpy = X.OpenDisplay(NULL);
    if (!msrw_dpy) {
        snprintf(err, (size_t)errn, "can't reach the display (is DISPLAY set?)");
        return 0;
    }
    msrw_w = w;
    msrw_h = h;
    msrw_scale = scale;
    int scr = X.DefaultScreen(msrw_dpy);
    msrw_win = X.CreateSimpleWindow(msrw_dpy, X.RootWindow(msrw_dpy, scr), 0, 0, (unsigned)(w * scale),
                                    (unsigned)(h * scale), 0, 0, 0);
    X.StoreName(msrw_dpy, msrw_win, title);
    /* KeyPress, KeyRelease, ButtonPress, ButtonRelease, PointerMotion, Exposure, FocusChange */
    X.SelectInput(msrw_dpy, msrw_win, (1L << 0) | (1L << 1) | (1L << 2) | (1L << 3) | (1L << 6) | (1L << 15) | (1L << 21));
    msrw_del = X.InternAtom(msrw_dpy, "WM_DELETE_WINDOW", 0);
    X.SetWMProtocols(msrw_dpy, msrw_win, &msrw_del, 1);
    X.MapWindow(msrw_dpy, msrw_win);
    X.Flush(msrw_dpy);
    msrw_open_ = 1;
    return 1;
}

int msrw_poll(void) {
    memset(msrw_hit, 0, sizeof msrw_hit);
    if (!msrw_open_) return 0;
    while (X.Pending(msrw_dpy)) {
        XEvent e;
        X.NextEvent(msrw_dpy, &e);
        char *p = (char *)&e;
        switch (e.type) {
        case 2: /* KeyPress */
        case 3: /* KeyRelease */
            msrw_press(msrw_map(X.LookupKeysym(&e, 0)), e.type == 2);
            break;
        case 4: /* ButtonPress */
        case 5: { /* ButtonRelease */
            unsigned b = *(unsigned *)(p + 84);
            int bit = b == 1 ? 1 : b == 3 ? 2 : b == 2 ? 4 : 0;
            if (e.type == 4) msrw_mb |= bit; else msrw_mb &= ~bit;
            break;
        }
        case 6: /* MotionNotify */
            msrw_mx = *(int *)(p + 64) / msrw_scale;
            msrw_my = *(int *)(p + 68) / msrw_scale;
            break;
        case 10: /* FocusOut */
            memset(msrw_down, 0, sizeof msrw_down);
            break;
        case 12: /* Expose */
            msrw_blit();
            break;
        case 33: /* ClientMessage: the close button */
            if ((unsigned long)*(long *)(p + 56) == msrw_del) msrw_open_ = 0;
            break;
        }
    }
    return msrw_open_;
}

void msrw_present(const uint32_t *px, int w, int h) {
    if (!msrw_open_ || w != msrw_w || h != msrw_h) return;
    msrw_keep(px, w, h);
    msrw_blit();
}

void msrw_set_title(const char *title) {
    if (msrw_open_) X.StoreName(msrw_dpy, msrw_win, title);
}

void msrw_close(void) {
    if (msrw_dpy) {
        X.DestroyWindow(msrw_dpy, msrw_win);
        X.CloseDisplay(msrw_dpy);
    }
    msrw_dpy = NULL;
    msrw_open_ = 0;
    free(msrw_last);
    free(msrw_big);
    msrw_last = msrw_big = NULL;
}

#elif defined(__wasi__)
/* WebAssembly: the window is a browser page that Messer's runner
   (runtime/messer_wasi.mjs) serves on this machine and opens; the pictures
   go to it, the keys and the mouse come back, through messer.win. */
__attribute__((import_module("messer"), import_name("win"))) int32_t msrw_host(int32_t op, int32_t a, int32_t b, int32_t c,
                                                                                 const void *in, int32_t inlen, void *out,
                                                                                 int32_t outcap);
enum { MSRW_OPEN = 1, MSRW_POLL, MSRW_PRESENT, MSRW_TITLE, MSRW_CLOSE, MSRW_EVENTS = 256 };

int msrw_open(const char *title, int w, int h, int scale, char *err, int errn) {
    if (msrw_open_) {
        snprintf(err, (size_t)errn, "a window is already open (one at a time for now)");
        return 0;
    }
    int32_t r = msrw_host(MSRW_OPEN, w, h, scale, title, (int32_t)strlen(title), err, errn - 1);
    if (r < 0) {
        err[-r < errn ? -r : errn - 1] = 0;
        return 0;
    }
    msrw_w = w;
    msrw_h = h;
    msrw_scale = scale;
    msrw_open_ = 1;
    return 1;
}

int msrw_poll(void) {
    memset(msrw_hit, 0, sizeof msrw_hit);
    if (!msrw_open_) return 0;
    /* what happened: open, mouse x, y, buttons, a key count, then each key and 1 (down) or 0 */
    int32_t ev[5 + 2 * MSRW_EVENTS];
    msrw_host(MSRW_POLL, MSRW_EVENTS, 0, 0, NULL, 0, ev, (int32_t)sizeof ev);
    msrw_open_ = ev[0];
    msrw_mx = ev[1];
    msrw_my = ev[2];
    msrw_mb = ev[3];
    for (int i = 0; i < ev[4] && i < MSRW_EVENTS; i++) {
        if (ev[5 + 2 * i] == -1) memset(msrw_down, 0, sizeof msrw_down); /* the page lost the focus */
        else msrw_press(ev[5 + 2 * i], ev[6 + 2 * i]);
    }
    return msrw_open_;
}

void msrw_present(const uint32_t *px, int w, int h) {
    if (!msrw_open_ || w != msrw_w || h != msrw_h) return;
    msrw_host(MSRW_PRESENT, w, h, 0, px, w * h * 4, NULL, 0);
}

void msrw_set_title(const char *title) {
    if (msrw_open_) msrw_host(MSRW_TITLE, 0, 0, 0, title, (int32_t)strlen(title), NULL, 0);
}

void msrw_close(void) {
    if (msrw_open_) msrw_host(MSRW_CLOSE, 0, 0, 0, NULL, 0, NULL, 0);
    msrw_open_ = 0;
}

#else
int msrw_open(const char *title, int w, int h, int scale, char *err, int errn) {
    (void)title; (void)w; (void)h; (void)scale;
    snprintf(err, (size_t)errn, "windows aren't available on this system yet (Windows and Linux only)");
    return 0;
}
int msrw_poll(void) { return 0; }
void msrw_present(const uint32_t *px, int w, int h) { (void)px; (void)w; (void)h; }
void msrw_set_title(const char *title) { (void)title; }
void msrw_close(void) {}
#endif

int msrw_key(int k) { return k >= 0 && k < MSRW_KEYS && msrw_down[k]; }
int msrw_key_hit(int k) { return k >= 0 && k < MSRW_KEYS && msrw_hit[k]; }
int msrw_mouse_x(void) { return msrw_mx; }
int msrw_mouse_y(void) { return msrw_my; }
int msrw_mouse_buttons(void) { return msrw_mb; }
