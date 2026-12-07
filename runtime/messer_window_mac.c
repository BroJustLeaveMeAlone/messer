/* The window library's macOS side: Cocoa (AppKit), included by messer_window.c.

   Plain C: AppKit, Core Graphics and Quartz Core are loaded when the first
   window opens (dlopen), and Objective-C is spoken through the runtime's C
   functions (objc_msgSend, cast to the exact type of each call, as arm64
   needs). So building needs no SDK headers, no Objective-C and no link flags.

   Everything runs on the main thread, when the program calls in: open starts
   the application the first time, pump takes the waiting events. Each window
   shows its last picture as the contents of a layer, scaled up with the
   nearest-neighbour filter so pixels stay sharp. */

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *msrw_id;  /* an Objective-C object (or class) */
typedef void *msrw_sel; /* a selector */

/* BOOL is a signed char on Intel and a bool on Apple silicon. */
#if defined(__aarch64__) || defined(__arm64__)
typedef _Bool msrw_bool;
#define MSRW_BOOL_TYPE "B"
#else
typedef signed char msrw_bool;
#define MSRW_BOOL_TYPE "c"
#endif

typedef struct { double x, y; } msrw_point;                  /* NSPoint (CGFloat is a double) */
typedef struct { double x, y, w, h; } msrw_rect;             /* NSRect: origin, then size */

/* The objc_msgSend shapes used, one per kind of call. */
typedef msrw_id (*msrw_m_id)(msrw_id, msrw_sel);
typedef msrw_id (*msrw_m_id_str)(msrw_id, msrw_sel, const char *);
typedef void (*msrw_m_v)(msrw_id, msrw_sel);
typedef void (*msrw_m_v_id)(msrw_id, msrw_sel, msrw_id);
typedef void (*msrw_m_v_bool)(msrw_id, msrw_sel, msrw_bool);
typedef msrw_bool (*msrw_m_bool_long)(msrw_id, msrw_sel, long);
typedef msrw_bool (*msrw_m_bool)(msrw_id, msrw_sel);
typedef unsigned long (*msrw_m_ulong)(msrw_id, msrw_sel);
typedef unsigned short (*msrw_m_ushort)(msrw_id, msrw_sel);
typedef long (*msrw_m_long)(msrw_id, msrw_sel);
typedef msrw_point (*msrw_m_point)(msrw_id, msrw_sel);
typedef msrw_id (*msrw_m_initwin)(msrw_id, msrw_sel, msrw_rect, unsigned long, unsigned long, msrw_bool);
typedef msrw_id (*msrw_m_next)(msrw_id, msrw_sel, unsigned long long, msrw_id, msrw_id, msrw_bool);

static struct {
    int tried, ok;
    char why[160];
    /* the Objective-C runtime */
    msrw_id (*getClass)(const char *);
    msrw_sel (*sel)(const char *);
    void *send; /* objc_msgSend: always cast before calling */
    msrw_id (*allocPair)(msrw_id, const char *, size_t);
    msrw_bool (*addMethod)(msrw_id, msrw_sel, void *, const char *);
    void (*registerPair)(msrw_id);
    void *(*poolPush)(void);
    void (*poolPop)(void *);
    /* Core Graphics */
    void *(*CreateDeviceRGB)(void);
    void *(*ProviderCreate)(void *, const void *, size_t, void (*)(void *, const void *, size_t));
    void *(*ImageCreate)(size_t, size_t, size_t, size_t, size_t, void *, uint32_t, void *, const double *, _Bool,
                         int32_t);
    void (*ImageRelease)(void *);
    void (*ProviderRelease)(void *);
    /* ours, made once */
    msrw_id app, delegate, nearest, mode;
    void *rgb;
} M;

/* The backend's own part of a window. */
typedef struct {
    msrw_id win;         /* the NSWindow */
    msrw_id layer;       /* the CALayer showing the picture */
    unsigned long flags; /* the modifier flags last seen */
    int key;             /* 1 while it was the key window */
} msrw_mac;

#define MSRW_SEL(s) M.sel(s)

static msrw_id msrw_send(msrw_id o, const char *s) { return ((msrw_m_id)M.send)(o, MSRW_SEL(s)); }
static void msrw_call(msrw_id o, const char *s) { ((msrw_m_v)M.send)(o, MSRW_SEL(s)); }
static void msrw_call_id(msrw_id o, const char *s, msrw_id a) { ((msrw_m_v_id)M.send)(o, MSRW_SEL(s), a); }
static void msrw_call_bool(msrw_id o, const char *s, int b) { ((msrw_m_v_bool)M.send)(o, MSRW_SEL(s), (msrw_bool)(b != 0)); }
static int msrw_ask(msrw_id o, const char *s) { return ((msrw_m_bool)M.send)(o, MSRW_SEL(s)) != 0; }

/* An NSString from UTF-8 (autoreleased), or NULL if it isn't valid. */
static msrw_id msrw_str(const char *s) {
    return ((msrw_m_id_str)M.send)(M.getClass("NSString"), MSRW_SEL("stringWithUTF8String:"), s ? s : "");
}

/* An NSString constant a framework exports, or one made from its value. */
static msrw_id msrw_const(void *lib, const char *name, const char *value) {
    msrw_id *p = lib ? (msrw_id *)dlsym(lib, name) : NULL;
    if (p && *p) return *p;
    msrw_id s = msrw_str(value);
    return s ? msrw_send(s, "retain") : NULL;
}

static msrw_mac *msrw_mac_of(msrw_win *wd) { return (msrw_mac *)wd->sys; }

/* The slot whose window is w, or NULL. */
static msrw_win *msrw_find(msrw_id w) {
    if (!w) return NULL;
    for (int i = 0; i < MSRW_MAX; i++) {
        msrw_mac *m = msrw_mac_of(&msrw_wins[i]);
        if (m && m->win == w) return &msrw_wins[i];
    }
    return NULL;
}

/* The close button: mark the slot closed and keep the window (the program closes it). */
static msrw_bool msrw_should_close(msrw_id self, msrw_sel cmd, msrw_id sender) {
    (void)self; (void)cmd;
    msrw_win *wd = msrw_find(sender);
    if (wd) wd->open = 0;
    return 0;
}

#define MSRW_NEED(lib, f, name) \
    if (!(*(void **)&M.f = dlsym(lib, name))) { snprintf(M.why, sizeof M.why, "the system has no %s", name); return 0; }

/* Load the libraries, start the application and make the delegate class: once. */
static int msrw_start(void) {
    if (M.tried) return M.ok;
    M.tried = 1;
    void *objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_NOW);
    void *appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW);
    void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
    void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
    void *fnd = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_NOW);
    if (!objc || !appkit || !cg || !qc) {
        snprintf(M.why, sizeof M.why, "can't reach the display (%s didn't load)",
                 !objc ? "the Objective-C runtime" : !appkit ? "AppKit" : !cg ? "Core Graphics" : "Quartz Core");
        return 0;
    }
    MSRW_NEED(objc, getClass, "objc_getClass")
    MSRW_NEED(objc, sel, "sel_registerName")
    MSRW_NEED(objc, send, "objc_msgSend")
    MSRW_NEED(objc, allocPair, "objc_allocateClassPair")
    MSRW_NEED(objc, addMethod, "class_addMethod")
    MSRW_NEED(objc, registerPair, "objc_registerClassPair")
    MSRW_NEED(objc, poolPush, "objc_autoreleasePoolPush")
    MSRW_NEED(objc, poolPop, "objc_autoreleasePoolPop")
    MSRW_NEED(cg, CreateDeviceRGB, "CGColorSpaceCreateDeviceRGB")
    MSRW_NEED(cg, ProviderCreate, "CGDataProviderCreateWithData")
    MSRW_NEED(cg, ImageCreate, "CGImageCreate")
    MSRW_NEED(cg, ImageRelease, "CGImageRelease")
    MSRW_NEED(cg, ProviderRelease, "CGDataProviderRelease")
    if (!M.getClass("NSApplication") || !M.getClass("NSWindow") || !M.getClass("CALayer")) {
        snprintf(M.why, sizeof M.why, "can't reach the display (AppKit didn't load)");
        return 0;
    }
    void *pool = M.poolPush();
    M.app = msrw_send(M.getClass("NSApplication"), "sharedApplication");
    if (!M.app) {
        M.poolPop(pool);
        snprintf(M.why, sizeof M.why, "can't reach the display (no application)");
        return 0;
    }
    /* a regular app: in the Dock, and able to take the keyboard */
    ((msrw_m_bool_long)M.send)(M.app, MSRW_SEL("setActivationPolicy:"), 0);
    msrw_call(M.app, "finishLaunching");
    M.nearest = msrw_const(qc, "kCAFilterNearest", "nearest");
    M.mode = msrw_const(fnd ? fnd : appkit, "NSDefaultRunLoopMode", "kCFRunLoopDefaultMode");
    M.rgb = M.CreateDeviceRGB();
    /* the delegate: one for every window, it finds the slot by the window */
    msrw_id cls = M.allocPair(M.getClass("NSObject"), "MesserWindowDelegate", 0);
    if (cls) {
        M.addMethod(cls, MSRW_SEL("windowShouldClose:"), (void *)msrw_should_close, MSRW_BOOL_TYPE "@:@");
        M.registerPair(cls);
    } else {
        cls = M.getClass("MesserWindowDelegate"); /* made already (by another copy of this code) */
    }
    if (cls) M.delegate = msrw_send(msrw_send(cls, "alloc"), "init");
    M.poolPop(pool);
    M.ok = 1;
    return 1;
}

/* macOS virtual key codes (kVK_ANSI_*) 0x00..0x2F: the letters and digits, 0 for the rest. */
static const char msrw_mac_keys[0x30] = {
    'A', 'S', 'D', 'F', 'H', 'G', 'Z', 'X', 'C', 'V', 0,   'B', 'Q', 'W', 'E', 'R', /* 0x00 */
    'Y', 'T', '1', '2', '3', '4', '6', '5', 0,   '9', '7', 0,   '8', '0', 0,   'O', /* 0x10 */
    'U', 0,   'I', 'P', 0,   'L', 'J', 0,   'K', 0,   0,   0,   0,   'N', 'M', 0,   /* 0x20 */
};

static int msrw_map(unsigned short code) {
    if (code < 0x30 && msrw_mac_keys[code]) return msrw_mac_keys[code];
    switch (code) {
    case 0x31: return 32;
    case 0x7B: return MSRW_LEFT;
    case 0x7C: return MSRW_RIGHT;
    case 0x7D: return MSRW_DOWN;
    case 0x7E: return MSRW_UP;
    case 0x35: return MSRW_ESCAPE;
    case 0x24: case 0x4C: return MSRW_ENTER; /* return, and the keypad's enter */
    case 0x30: return MSRW_TAB;
    case 0x33: return MSRW_BACKSPACE; /* the delete key above return */
    }
    return -1;
}

/* Whole picture pixels, rounding down (also left of and above the window). */
static int msrw_cell(double v, int scale) {
    double c = v / scale;
    int i = (int)c;
    return c < i ? i - 1 : i;
}

static int msrw_sys_open(msrw_win *wd, const char *title, char *err, int errn) {
    if (!msrw_start()) {
        snprintf(err, (size_t)errn, "%s", M.why);
        return 0;
    }
    msrw_mac *m = calloc(1, sizeof *m);
    if (!m) {
        snprintf(err, (size_t)errn, "out of memory");
        return 0;
    }
    void *pool = M.poolPush();
    msrw_rect r = {0, 0, (double)wd->w * wd->scale, (double)wd->h * wd->scale};
    unsigned long style = 1 | 2 | 4; /* titled, closable, miniaturizable */
    m->win = ((msrw_m_initwin)M.send)(msrw_send(M.getClass("NSWindow"), "alloc"),
                                       MSRW_SEL("initWithContentRect:styleMask:backing:defer:"), r, style,
                                       2 /* buffered */, 0);
    if (!m->win) {
        M.poolPop(pool);
        free(m);
        snprintf(err, (size_t)errn, "couldn't make a window");
        return 0;
    }
    msrw_call_bool(m->win, "setReleasedWhenClosed:", 0); /* ours to release */
    msrw_id t = msrw_str(title);
    if (t) msrw_call_id(m->win, "setTitle:", t);
    if (M.delegate) msrw_call_id(m->win, "setDelegate:", M.delegate);
    msrw_call_bool(m->win, "setAcceptsMouseMovedEvents:", 1);
    /* the content view hosts our layer (set before wantsLayer, so AppKit leaves its contents alone) */
    msrw_id view = msrw_send(m->win, "contentView");
    m->layer = msrw_send(msrw_send(M.getClass("CALayer"), "alloc"), "init");
    if (m->layer) {
        if (M.nearest) {
            msrw_call_id(m->layer, "setMagnificationFilter:", M.nearest);
            msrw_call_id(m->layer, "setMinificationFilter:", M.nearest);
        }
        msrw_call_id(view, "setLayer:", m->layer);
    }
    msrw_call_bool(view, "setWantsLayer:", 1);
    msrw_call(m->win, "center");
    msrw_call_id(m->win, "makeKeyAndOrderFront:", NULL);
    msrw_call_bool(M.app, "activateIgnoringOtherApps:", 1);
    M.poolPop(pool);
    wd->sys = m;
    return 1;
}

/* Mouse position and buttons from a mouse event of wd's window. */
static void msrw_mouse(msrw_win *wd, msrw_id ev, unsigned long type) {
    msrw_point p = ((msrw_m_point)M.send)(ev, MSRW_SEL("locationInWindow"));
    wd->mx = msrw_cell(p.x, wd->scale);
    wd->my = msrw_cell((double)wd->h * wd->scale - p.y, wd->scale); /* Cocoa counts up from the bottom */
    int bit = 0, down = 0;
    switch (type) {
    case 1: bit = 1; down = 1; break;  /* left down */
    case 2: bit = 1; break;            /* left up */
    case 3: bit = 2; down = 1; break;  /* right down */
    case 4: bit = 2; break;            /* right up */
    case 25: case 26: {                /* other down, other up */
        long n = ((msrw_m_long)M.send)(ev, MSRW_SEL("buttonNumber"));
        if (n == 2) bit = 4;           /* the middle button */
        down = type == 25;
        break;
    }
    }
    if (bit) {
        if (down) wd->mb |= bit;
        else wd->mb &= ~bit;
    }
}

static void msrw_sys_pump(void) {
    if (!M.ok) return;
    void *pool = M.poolPush();
    for (;;) {
        msrw_id ev = ((msrw_m_next)M.send)(M.app, MSRW_SEL("nextEventMatchingMask:untilDate:inMode:dequeue:"),
                                           ~0ULL /* any */, msrw_send(M.getClass("NSDate"), "distantPast"), M.mode,
                                           1);
        if (!ev) break;
        unsigned long type = ((msrw_m_ulong)M.send)(ev, MSRW_SEL("type"));
        msrw_win *wd = msrw_find(msrw_send(ev, "window"));
        msrw_mac *m = wd ? msrw_mac_of(wd) : NULL;
        switch (type) {
        case 10: /* key down */
        case 11: /* key up */
            /* kept from AppKit, which would beep at keys nothing takes */
            if (wd) msrw_press(wd, msrw_map(((msrw_m_ushort)M.send)(ev, MSRW_SEL("keyCode"))), type == 10);
            continue;
        case 12: /* flags changed: shift and control go down and up here */
            if (m) {
                unsigned long f = ((msrw_m_ulong)M.send)(ev, MSRW_SEL("modifierFlags"));
                unsigned long ch = f ^ m->flags;
                if (ch & (1UL << 17)) msrw_press(wd, MSRW_SHIFT, (f >> 17) & 1);
                if (ch & (1UL << 18)) msrw_press(wd, MSRW_CTRL, (f >> 18) & 1);
                m->flags = f;
            }
            break;
        case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 25: case 26: case 27:
            /* buttons down and up, moved, dragged */
            if (wd) msrw_mouse(wd, ev, type);
            break;
        }
        msrw_call_id(M.app, "sendEvent:", ev);
    }
    msrw_call(M.app, "updateWindows");
    /* a window that stopped being the key window has lost the keyboard: every key up */
    for (int i = 0; i < MSRW_MAX; i++) {
        msrw_mac *m = msrw_mac_of(&msrw_wins[i]);
        if (!m) continue;
        int key = msrw_ask(m->win, "isKeyWindow");
        if (m->key && !key) {
            msrw_release_all(&msrw_wins[i]);
            m->flags = 0;
        }
        m->key = key;
    }
    M.poolPop(pool);
}

static void msrw_free_px(void *info, const void *data, size_t size) {
    (void)info; (void)size;
    free((void *)data);
}

static void msrw_sys_present(msrw_win *wd, const uint32_t *px) {
    msrw_mac *m = msrw_mac_of(wd);
    if (!M.ok || !m || !m->layer) return;
    size_t n = (size_t)wd->w * (size_t)wd->h * 4;
    void *copy = malloc(n); /* the image keeps it until the layer lets go */
    if (!copy) return;
    memcpy(copy, px, n);
    void *prov = M.ProviderCreate(NULL, copy, n, msrw_free_px);
    if (!prov) {
        free(copy);
        return;
    }
    /* 0x00RRGGBB words, little-endian: the first byte of each is blue, the top one skipped */
    uint32_t info = 6 /* kCGImageAlphaNoneSkipFirst */ | (2u << 12) /* kCGBitmapByteOrder32Little */;
    void *img = M.ImageCreate((size_t)wd->w, (size_t)wd->h, 8, 32, (size_t)wd->w * 4, M.rgb, info, prov, NULL, 0, 0);
    M.ProviderRelease(prov);
    if (!img) return;
    void *pool = M.poolPush();
    msrw_id tx = M.getClass("CATransaction");
    msrw_call(tx, "begin");
    msrw_call_bool(tx, "setDisableActions:", 1); /* no fade from the last picture */
    msrw_call_id(m->layer, "setContents:", img);
    msrw_call(tx, "commit");
    msrw_call(tx, "flush"); /* show it now, not when a run loop would */
    M.poolPop(pool);
    M.ImageRelease(img); /* the layer holds its own */
}

static void msrw_sys_title(msrw_win *wd, const char *title) {
    msrw_mac *m = msrw_mac_of(wd);
    if (!M.ok || !m) return;
    void *pool = M.poolPush();
    msrw_id t = msrw_str(title);
    if (t) msrw_call_id(m->win, "setTitle:", t);
    M.poolPop(pool);
}

static void msrw_sys_close(msrw_win *wd) {
    msrw_mac *m = msrw_mac_of(wd);
    if (!m) return;
    if (M.ok) {
        void *pool = M.poolPush();
        msrw_call_id(m->win, "setDelegate:", NULL);
        msrw_call_id(m->win, "orderOut:", NULL);
        msrw_call(m->win, "close");
        msrw_call(m->win, "release");
        if (m->layer) msrw_call(m->layer, "release");
        M.poolPop(pool);
    }
    free(m);
    wd->sys = NULL;
    wd->open = 0;
}
