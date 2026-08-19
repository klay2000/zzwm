/*
 * ZZWM (Zoe's Zooming Window Manager)
 *
 * Main Controls
 * -------------
 *   Super+scroll        zoom in / out (centred on cursor)
 *   Super+middle-drag   pan the canvas
 *   left/right-click    focus + raise, then forwarded to the window (click
 *                        buttons, links, etc. -- see Architecture)
 *   Super+left-drag     move window on canvas (snaps to other windows'
 *                       edges, see SNAP_* in config.h)
 *   Super+right-drag    resize window (also snaps)
 *
 * See config.h for keybindings and the SNAP_* edge-snapping settings.
 *
 * Build:  cc -O2 -o zzwm zzwm.c -lX11 -lXrender -lXcomposite -lXdamage -lXfixes -lXi -lXpresent -lXrandr -lm
 * Test:   Xephyr :1 -screen 1280x800 && DISPLAY=:1 ./zzwm
 */

#define _DEFAULT_SOURCE
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/select.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/Xpresent.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/Xrender.h>

#include "appearance.h"

#define GESTURE_MOD   Mod4Mask   // held to turn a click/scroll into a WM gesture (Super)
#define MAX_CLIENTS   64
#define MAX_MONITORS  16

typedef enum { ACT_SPAWN, ACT_CLOSE, ACT_RESTART,
               ACT_VIEW_FOCUSED, ACT_VIEW_ALL, ACT_ZOOM_FULL,
               ACT_GROW, ACT_SHRINK } Action;
typedef struct {
    unsigned int mod;
    KeySym       keysym;
    Action       action;
    const char  *arg;
    KeyCode      keycode;   /* resolved at startup */
} Binding;
#define BIND(mod, key, act, arg) { mod, key, act, arg, 0 },
static Binding bindings[] = {
#include "config.h"
};
#undef BIND
#define NBINDINGS (int)(sizeof(bindings) / sizeof(bindings[0]))

/* ZOOM_* live in config.h; these keep an older config.h that predates them building */
#ifndef ZOOM_SPEED
#define ZOOM_SPEED 1.1
#endif
#ifndef ZOOM_MIN
#define ZOOM_MIN   0.05
#endif
#ifndef ZOOM_MAX
#define ZOOM_MAX   20.0
#endif
/* likewise for the size detents, so a config.h predating them still builds */
#ifndef SIZE_DETENT_ENABLED
#define SIZE_DETENT_ENABLED 0
#endif
#ifndef SIZE_DETENT_DIST
#define SIZE_DETENT_DIST    16
#endif
#ifndef SIZE_DETENT_LEVELS
#define SIZE_DETENT_LEVELS  5
#endif

typedef struct {
    Window window;
    double cx, cy;
    int cw, ch, depth;
    int anchor;   /* base window (ANCHOR_NAME, set in config.h) -- can't be closed or moved */
    int restored; /* placement came from a saved _ZZWM_CANVAS_GEOM, not from a fresh guess */
    Window transient_for;   /* WM_TRANSIENT_FOR: the window this dialog belongs to, else None */
} Client;
typedef struct {
    int sw, sh;
    double cx, cy, zoom;
} Viewport;
/* Each physical monitor gets its own independent Viewport (pan + zoom) onto
 * the single shared canvas that holds all Clients. mx/my/mw/mh are the
 * monitor's position and size within the root window (as reported by
 * XRandR); Viewport.sw/sh mirror mw/mh so to_screen()/to_canvas() treat the
 * monitor's own center as the origin for pan/zoom math. */
typedef struct {
    int      mx, my, mw, mh;
    Viewport vp;
    char     name[64];   /* RandR output name, used to keep a monitor's
                             viewport stable across reconfiguration */
} Monitor;
typedef struct {
    Display  *dpy;
    Window    root, overlay;
    Pixmap    backbuf[2];
    Picture   backbuf_pic[2];
    int       buf_busy[2];   /* server may still be presenting/reading this buffer */
    int       cur_buf;       /* buffer to draw into next */
    int       buf_w, buf_h;  /* size the backbuffers were allocated at */
    int       dirty;         /* a redraw is pending */
    uint32_t  present_serial;
    int       present_pending;   /* a present is queued but its flip hasn't completed yet */
    int       sw, sh;        /* full root bounding size, all monitors */
    Monitor   monitors[MAX_MONITORS];
    int       nmonitors;
    int       randr_event;
    XRenderPictFormat *fmt32, *fmt24;
    Client    clients[MAX_CLIENTS];
    int       nclients;
    Window    overrides[MAX_CLIENTS];
    int       noverride;
    Window    focused;
    int       damage_event;
    int       xi_opcode;
    int       present_opcode;
    Window    hover_win;   /* client currently parked under the real cursor */
    int    panning, pan_sx, pan_sy, pan_mon;
    double pan_vx, pan_vy;
    int    moving, move_sx, move_sy, move_mon;
    double move_cx, move_cy;
    Window move_win;
    int    resizing, resize_sx, resize_sy, resize_cw0, resize_ch0, resize_mon;
    double resize_cx0, resize_cy0;
    int    resize_left, resize_top;   /* which edges this drag moves (else right/bottom), by start quadrant */
    Window resize_win;
    double last_input;   /* CLOCK_MONOTONIC seconds, updated on any input event */
    int    idle_fired;   /* IDLE_LOCK_CMD already run for the current idle period */
    int    mod_grab;     /* we hold the pointer because GESTURE_MOD is down (sync_gesture_grab()) */
    Atom   wm_protocols, wm_delete;   /* ICCCM window-close handshake, see close_client() */
} ZWM;

static int g_other_wm;
static int xerr(Display *d, XErrorEvent *e) { (void)d; if (e->error_code == BadAccess) g_other_wm = 1; return 0; }

static double now_secs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- hot restart -----------------------------------------------------------
 * zzwm never reparents, so every client survives the WM exiting: re-exec'ing
 * ourselves picks up a new binary (or a new config.h, which is compile-time)
 * without a single window closing. The only thing lost across exec is our own
 * bookkeeping -- where each window sits on the canvas and where the viewport
 * is -- so stash that in a root-window property first and read it back on
 * startup. The property lives on the root, not on our connection, so it
 * outlives the process; restore_state() deletes it once consumed.
 *
 * Layout (CARDINAL/32): version, vp.cx*256, vp.cy*256, zoom*65536, focused,
 * nclients, then 5 words per client (window, cx*256, cy*256, cw, ch) in
 * bottom-to-top stacking order. Fixed-point because X properties are integers.
 */
#define STATE_PROP    "_ZZWM_STATE"
#define STATE_VERSION 2   /* v1 stored one viewport; v2 stores one per monitor */
#define STATE_HDR     4   /* version, focused, nclients, nmonitors */
#define STATE_VPSTRIDE 3  /* cx, cy, zoom -- one per monitor, right after the header */
#define STATE_STRIDE  5

typedef struct {
    int    valid;
    Window focused;
    int    nvp;
    struct { double cx, cy, zoom; } vp[MAX_MONITORS];
    int    n;
    struct { Window w; double cx, cy; } c[MAX_CLIENTS];
} SavedState;

static SavedState g_saved;
static char **g_argv;
static volatile sig_atomic_t g_restart_req;

static void on_sigusr1(int sig) { (void)sig; g_restart_req = 1; }

#define STATE_MAX (STATE_HDR + MAX_MONITORS * STATE_VPSTRIDE + MAX_CLIENTS * STATE_STRIDE)

static void save_state(ZWM *z) {
    long buf[STATE_MAX];
    int n = 0;
    buf[n++] = STATE_VERSION;
    buf[n++] = (long)z->focused;
    buf[n++] = z->nclients;
    buf[n++] = z->nmonitors;
    // viewports go out in monitor-list order; a restart re-detects the same layout, so
    // index matching is enough here (detect_monitors() matches by output name instead,
    // for the live-reconfiguration case where the list itself changes)
    for (int i = 0; i < z->nmonitors; i++) {
        Viewport *v = &z->monitors[i].vp;
        buf[n++] = lround(v->cx * 256.0);
        buf[n++] = lround(v->cy * 256.0);
        buf[n++] = lround(v->zoom * 65536.0);
    }
    for (int i = 0; i < z->nclients; i++) {
        Client *c = &z->clients[i];
        buf[n++] = (long)c->window;
        buf[n++] = lround(c->cx * 256.0);
        buf[n++] = lround(c->cy * 256.0);
        buf[n++] = c->cw;
        buf[n++] = c->ch;
    }
    XChangeProperty(z->dpy, z->root, XInternAtom(z->dpy, STATE_PROP, False),
                    XA_CARDINAL, 32, PropModeReplace, (unsigned char *)buf, n);
}

// reads (without deleting -- main() needs to know a restart is in progress before it
// can take over the root, see the redirect retry loop) whatever the previous instance left
static void load_state(Display *dpy, Window root, SavedState *s) {
    Atom prop = XInternAtom(dpy, STATE_PROP, True), type;
    int fmt; unsigned long nitems, after; unsigned char *data = NULL;
    s->valid = 0;
    if (prop == None) return;
    if (XGetWindowProperty(dpy, root, prop, 0, STATE_MAX,
                           False, XA_CARDINAL, &type, &fmt, &nitems, &after, &data)
            != Success)
        return;
    long *v = (long *)data;
    // format 32 arrives as long[], zero-extended: sign-extend back through int32_t
    if (data && fmt == 32 && nitems >= STATE_HDR && (int32_t)(uint32_t)v[0] == STATE_VERSION) {
        s->focused = (Window)(uint32_t)v[1];
        s->n       = (int32_t)(uint32_t)v[2];
        s->nvp     = (int32_t)(uint32_t)v[3];
        if (s->n < 0) s->n = 0;
        if (s->n > MAX_CLIENTS) s->n = MAX_CLIENTS;
        if (s->nvp < 0) s->nvp = 0;
        if (s->nvp > MAX_MONITORS) s->nvp = MAX_MONITORS;
        // the viewport block sits between the header and the clients, so a truncated
        // property has to invalidate it before the client offsets are computed from it
        if ((unsigned long)(STATE_HDR + s->nvp * STATE_VPSTRIDE) > nitems) s->nvp = 0;
        int cbase = STATE_HDR + s->nvp * STATE_VPSTRIDE;
        if ((unsigned long)(cbase + s->n * STATE_STRIDE) > nitems) s->n = 0;
        for (int i = 0; i < s->nvp; i++) {
            long *e = v + STATE_HDR + i * STATE_VPSTRIDE;
            s->vp[i].cx   = (int32_t)(uint32_t)e[0] / 256.0;
            s->vp[i].cy   = (int32_t)(uint32_t)e[1] / 256.0;
            s->vp[i].zoom = (int32_t)(uint32_t)e[2] / 65536.0;
            if (s->vp[i].zoom < ZOOM_MIN || s->vp[i].zoom > ZOOM_MAX) s->vp[i].zoom = 1.0;
        }
        for (int i = 0; i < s->n; i++) {
            long *e = v + cbase + i * STATE_STRIDE;
            s->c[i].w  = (Window)(uint32_t)e[0];
            s->c[i].cx = (int32_t)(uint32_t)e[1] / 256.0;
            s->c[i].cy = (int32_t)(uint32_t)e[2] / 256.0;
        }
        s->valid = 1;
    }
    if (data) XFree(data);
}

/* ---- durable per-window placement ------------------------------------------
 * save_state() above only runs on a *graceful* restart, so a crash, a kill, or
 * a build without the SIGUSR1 handler loses every position: the next instance
 * adopts each window at its real X geometry, which is the off-screen spot
 * park() left it in, so the canvas comes up empty. Mirror each window's canvas
 * placement onto the window itself as a property, updated whenever it changes.
 * Properties belong to the window rather than to our connection, so they
 * outlive the WM however it dies, and any later instance can put the window
 * back. The viewport goes on the root for the same reason.
 */
#define GEOM_PROP "_ZZWM_CANVAS_GEOM"   /* per client: cx*256, cy*256, cw, ch */
#define VIEW_PROP "_ZZWM_VIEWPORT"      /* on root:    cx*256, cy*256, zoom*65536 */

static void save_client_geom(ZWM *z, Client *c) {
    long g[4] = { lround(c->cx * 256.0), lround(c->cy * 256.0), c->cw, c->ch };
    XChangeProperty(z->dpy, c->window, XInternAtom(z->dpy, GEOM_PROP, False),
                    XA_CARDINAL, 32, PropModeReplace, (unsigned char *)g, 4);
}

static int load_client_geom(ZWM *z, Window w, double *cx, double *cy) {
    Atom prop = XInternAtom(z->dpy, GEOM_PROP, True), type;
    int fmt; unsigned long nitems, after; unsigned char *data = NULL;
    if (prop == None) return 0;
    if (XGetWindowProperty(z->dpy, w, prop, 0, 4, False, XA_CARDINAL,
                           &type, &fmt, &nitems, &after, &data) != Success)
        return 0;
    int ok = 0;
    if (data && fmt == 32 && nitems >= 2) {
        long *v = (long *)data;
        *cx = (int32_t)(uint32_t)v[0] / 256.0;
        *cy = (int32_t)(uint32_t)v[1] / 256.0;
        ok = 1;
    }
    if (data) XFree(data);
    return ok;
}

// one viewport per monitor, in monitor-list order, prefixed by the count so a
// layout that changed between runs is detected rather than silently misapplied
static void save_viewport(ZWM *z) {
    long v[1 + MAX_MONITORS * 3];
    int n = 0;
    v[n++] = z->nmonitors;
    for (int i = 0; i < z->nmonitors; i++) {
        Viewport *vp = &z->monitors[i].vp;
        v[n++] = lround(vp->cx * 256.0);
        v[n++] = lround(vp->cy * 256.0);
        v[n++] = lround(vp->zoom * 65536.0);
    }
    XChangeProperty(z->dpy, z->root, XInternAtom(z->dpy, VIEW_PROP, False),
                    XA_CARDINAL, 32, PropModeReplace, (unsigned char *)v, n);
}

// applies the saved viewports to the current monitor list by index. Only takes effect
// when the counts agree -- a different monitor count means the indices no longer refer
// to the same screens, and the fresh defaults from detect_monitors() are the safer answer
static int load_viewports(Display *dpy, Window root, Monitor *mons, int nmon) {
    Atom prop = XInternAtom(dpy, VIEW_PROP, True), type;
    int fmt; unsigned long nitems, after; unsigned char *data = NULL;
    if (prop == None) return 0;
    if (XGetWindowProperty(dpy, root, prop, 0, 1 + MAX_MONITORS * 3, False, XA_CARDINAL,
                           &type, &fmt, &nitems, &after, &data) != Success)
        return 0;
    int ok = 0;
    if (data && fmt == 32 && nitems >= 1) {
        long *v = (long *)data;
        int saved = (int32_t)(uint32_t)v[0];
        if (saved == nmon && nitems >= (unsigned long)(1 + saved * 3)) {
            for (int i = 0; i < saved; i++) {
                long *e = v + 1 + i * 3;
                double zoom = (int32_t)(uint32_t)e[2] / 65536.0;
                if (zoom < ZOOM_MIN || zoom > ZOOM_MAX) continue;
                mons[i].vp.cx   = (int32_t)(uint32_t)e[0] / 256.0;
                mons[i].vp.cy   = (int32_t)(uint32_t)e[1] / 256.0;
                mons[i].vp.zoom = zoom;
            }
            ok = 1;
        }
    }
    if (data) XFree(data);
    return ok;
}

// stash the canvas, drop the connection (which un-redirects the root and releases the
// overlay for the incoming instance), then exec. execvp() re-resolves the path, so a
// `make install` that replaced the binary is picked up -- /proc/self/exe would re-run
// the old, deleted inode.
static void restart(ZWM *z) {
    save_state(z);
    XUngrabPointer(z->dpy, CurrentTime);
    XUngrabKeyboard(z->dpy, CurrentTime);
    XSync(z->dpy, False);
    XCloseDisplay(z->dpy);
    execvp(g_argv[0], g_argv);
    char *fallback[] = { (char *)"zzwm", NULL };
    execvp(fallback[0], fallback);
    fputs("zzwm: restart failed to exec\n", stderr);
    _exit(1);
}

// called on any real input (key, button, motion) to reset the idle-lock countdown
static void mark_activity(ZWM *z) {
    z->last_input = now_secs();
    z->idle_fired = 0;
}

static void to_screen(Viewport *v, double cx, double cy, double *sx, double *sy) {
    *sx = (cx - v->cx) * v->zoom + v->sw / 2.0;
    *sy = (cy - v->cy) * v->zoom + v->sh / 2.0;
}

static void to_canvas(Viewport *v, double sx, double sy, double *cx, double *cy) {
    *cx = (sx - v->sw / 2.0) / v->zoom + v->cx;
    *cy = (sy - v->sh / 2.0) / v->zoom + v->cy;
}

static void zoom_at(Viewport *v, double sx, double sy, double f) {
    double cx, cy, zoom = v->zoom * f;
    to_canvas(v, sx, sy, &cx, &cy); // canvas point currently under the cursor
    v->zoom = zoom < ZOOM_MIN ? ZOOM_MIN : zoom > ZOOM_MAX ? ZOOM_MAX : zoom;
    // re-center the viewport so that same canvas point stays under the cursor at the new zoom
    v->cx = cx - (sx - v->sw / 2.0) / v->zoom;
    v->cy = cy - (sy - v->sh / 2.0) / v->zoom;
}

// screen-space rect for a client; minimum 1px so zoomed-out windows stay hit-testable
static void srect(Client *c, Viewport *v, int *x, int *y, int *w, int *h) {
    double sx, sy;
    to_screen(v, c->cx, c->cy, &sx, &sy);
    *x = (int)sx; *y = (int)sy;
    *w = (int)(c->cw * v->zoom); if (*w < 1) *w = 1;
    *h = (int)(c->ch * v->zoom); if (*h < 1) *h = 1;
}

static Client *find(ZWM *z, Window w) {
    for (int i = 0; i < z->nclients; i++)
        if (z->clients[i].window == w) return &z->clients[i];
    return NULL;
}

// resolves a root-relative point to the Monitor it falls within; falls back to the first
// monitor for points outside every monitor's bounds (e.g. a drag briefly crossing a gap)
static Monitor *find_monitor(ZWM *z, int x_root, int y_root) {
    for (int i = 0; i < z->nmonitors; i++) {
        Monitor *m = &z->monitors[i];
        if (x_root >= m->mx && x_root < m->mx + m->mw &&
            y_root >= m->my && y_root < m->my + m->mh) return m;
    }
    return &z->monitors[0];
}

// sx/sy are monitor-local (relative to m->mx/m->my)
static Client *hit(ZWM *z, Monitor *m, int sx, int sy) {
    for (int i = z->nclients - 1; i >= 0; i--) {
        int x, y, w, h;
        srect(&z->clients[i], &m->vp, &x, &y, &w, &h);
        if (sx >= x && sx < x+w && sy >= y && sy < y+h) return &z->clients[i];
    }
    return NULL;
}

// override-redirect windows sit at real screen coords, so this is an unscaled rect test
static Window hit_override(ZWM *z, int sx, int sy, XWindowAttributes *out) {
    for (int i = z->noverride - 1; i >= 0; i--) {
        Window w = z->overrides[i];
        XWindowAttributes a;
        if (!XGetWindowAttributes(z->dpy, w, &a) || a.map_state != IsViewable) continue;
        if (sx >= a.x && sx < a.x + a.width && sy >= a.y && sy < a.y + a.height) {
            *out = a;
            return w;
        }
    }
    return None;
}

// invert the canvas transform, then subtract the window's canvas-space origin -> window-local pixel
static void to_client_local(Client *c, Viewport *v, int sx, int sy, int *wx, int *wy) {
    double cx, cy;
    to_canvas(v, sx, sy, &cx, &cy);
    *wx = (int)(cx - c->cx);
    *wy = (int)(cy - c->cy);
}

// draw/hit-test order follows the array; moving c to the end raises it
static void raise_client(ZWM *z, Client *c) {
    int idx = (int)(c - z->clients);
    if (idx < 0 || idx >= z->nclients - 1) return;
    Client tmp = *c;
    for (int i = idx; i < z->nclients - 1; i++) z->clients[i] = z->clients[i + 1];
    z->clients[z->nclients - 1] = tmp;
}

// CapsLock and NumLock are ordinary bits in a key event's modifier state and a passive grab only
// fires on an *exact* match, so a keybinding registered bare stops working the moment either is
// latched. Grab all four combinations instead. (The button grabs dodge this with AnyModifier +
// a sync grab, which keys can't use -- AnyModifier on a key would grab the whole keyboard.)
static unsigned int numlockmask = 0;

static void update_numlockmask(Display *dpy) {
    numlockmask = 0;
    KeyCode nl = XKeysymToKeycode(dpy, XK_Num_Lock);
    if (!nl) return; // no NumLock key mapped at all: nothing to ignore, mask stays 0
    XModifierKeymap *m = XGetModifierMapping(dpy);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < m->max_keypermod; j++)
            if (m->modifiermap[i * m->max_keypermod + j] == nl) numlockmask = 1 << i;
    XFreeModifiermap(m);
}

static void grab_key(Display *dpy, KeyCode code, unsigned int mod, Window w) {
    unsigned int locks[] = { 0, LockMask, numlockmask, numlockmask|LockMask };
    for (int i = 0; i < 4; i++)
        XGrabKey(dpy, code, mod|locks[i], w, True, GrabModeAsync, GrabModeAsync);
}

// the anchor is the canvas landmark: it sits centred on the origin whatever its size, so
// every path that can change its size or placement re-derives its position from the size
// rather than trusting whatever geometry the window arrived with. Adopting an already-running
// bar at startup used to take its real X geometry (0,0 at that point, which lands the bar in
// the top-left corner of the screen instead of the middle), and a bar that resized itself to
// fit new BAR_CMD output drifted off-centre by half the size change.
static void place_anchor(Client *c) {
    c->cx = -c->cw / 2.0;
    c->cy = -c->ch / 2.0;
}

// moves the real window off-screen at native size; on_hover() repositions it under the cursor
static void park(ZWM *z, Client *c) {
    XMoveResizeWindow(z->dpy, c->window, -(c->cw+32), -(c->ch+32), c->cw, c->ch);
}

/* ---- view and size hotkeys (see config.h bindings) -------------------------
 *
 * Every monitor is an independent viewport onto one shared canvas, so a keyboard
 * action has to pick which viewport it retargets. All of these act on the monitor
 * under the pointer, matching the mouse gestures, which are pointer-scoped already. */

// the monitor the cursor is currently on; monitors[0] if the pointer is on another
// screen entirely (multi-screen X display) and the query fails
static Monitor *pointer_monitor(ZWM *z) {
    Window r, child;
    int rx, ry, wx, wy;
    unsigned int mask;
    if (!XQueryPointer(z->dpy, z->root, &r, &child, &rx, &ry, &wx, &wy, &mask))
        return &z->monitors[0];
    return find_monitor(z, rx, ry);
}

// centre m's viewport on a canvas rect and pick the zoom that just fits it,
// VIEW_MARGIN leaving a little air around the edges
static void view_rect(Monitor *m, double l, double t, double w, double h) {
    if (w <= 0 || h <= 0) return;
    double zx = m->mw / (w * VIEW_MARGIN), zy = m->mh / (h * VIEW_MARGIN);
    double zoom = zx < zy ? zx : zy;
    m->vp.zoom = zoom < ZOOM_MIN ? ZOOM_MIN : zoom > ZOOM_MAX ? ZOOM_MAX : zoom;
    m->vp.cx = l + w / 2.0;
    m->vp.cy = t + h / 2.0;
}

static void view_focused(ZWM *z) {
    Client *c = find(z, z->focused);
    if (!c) return;
    view_rect(pointer_monitor(z), c->cx, c->cy, c->cw, c->ch);
}

static void view_all(ZWM *z) {
    if (!z->nclients) return;
    double l = z->clients[0].cx, t = z->clients[0].cy;
    double r = l + z->clients[0].cw, b = t + z->clients[0].ch;
    for (int i = 1; i < z->nclients; i++) {
        Client *c = &z->clients[i];
        if (c->cx < l) l = c->cx;
        if (c->cy < t) t = c->cy;
        if (c->cx + c->cw > r) r = c->cx + c->cw;
        if (c->cy + c->ch > b) b = c->cy + c->ch;
    }
    view_rect(pointer_monitor(z), l, t, r - l, b - t);
}

// which screen/2^n step a size currently sits on (nearest one, so a hand-resized
// window still steps sensibly rather than refusing to move)
static int detent_level(double size, double screen) {
    if (size <= 0) return SIZE_DETENT_LEVELS - 1;
    int n = (int)lround(log2(screen / size));
    if (n < 0) n = 0;
    if (n > SIZE_DETENT_LEVELS - 1) n = SIZE_DETENT_LEVELS - 1;
    return n;
}

// step the focused window one detent bigger (dir -1) or smaller (dir +1), each axis
// against its own screen dimension. The top-left corner stays put.
static void resize_step(ZWM *z, int dir) {
    Client *c = find(z, z->focused);
    if (!c || c->anchor) return;   // the anchor sizes itself to its contents
    Monitor *m = pointer_monitor(z);
    int nw = detent_level(c->cw, m->mw) + dir;
    int nh = detent_level(c->ch, m->mh) + dir;
    if (nw < 0) nw = 0;
    if (nh < 0) nh = 0;
    if (nw > SIZE_DETENT_LEVELS - 1) nw = SIZE_DETENT_LEVELS - 1;
    if (nh > SIZE_DETENT_LEVELS - 1) nh = SIZE_DETENT_LEVELS - 1;
    c->cw = (int)(m->mw / (double)(1 << nw) + 0.5);
    c->ch = (int)(m->mh / (double)(1 << nh) + 0.5);
    park(z, c);
}

static Client *manage(ZWM *z, Window w) {
    if (z->nclients == MAX_CLIENTS) return NULL;
    XWindowAttributes a;
    if (!XGetWindowAttributes(z->dpy, w, &a)) return NULL;
    Client *c = &z->clients[z->nclients++];
    c->window = w;
    // a placement saved by a previous instance wins: the window's real geometry is
    // wherever park() left it, which is off-screen and meaningless as a canvas position
    c->restored = load_client_geom(z, w, &c->cx, &c->cy);
    if (!c->restored) {
        Monitor *m = find_monitor(z, a.x, a.y);
        to_canvas(&m->vp, a.x - m->mx, a.y - m->my, &c->cx, &c->cy);
    }
    c->cw = a.width; c->ch = a.height; c->depth = a.depth;
    if (!XGetTransientForHint(z->dpy, w, &c->transient_for)) c->transient_for = None;
    char *name = NULL;
    c->anchor = XFetchName(z->dpy, w, &name) && name && !strcmp(name, ANCHOR_NAME);
    if (name) XFree(name);
    if (c->anchor) place_anchor(c);   // fixed at the origin, not wherever it was found
    if (a.border_width) XSetWindowBorderWidth(z->dpy, w, 0); // border would otherwise get baked into the composited pixmap
    park(z, c);
    // passive sync grab: on_hover() parks the client under the cursor, then on_button() replays
    // the press through so X delivers it (and the rest of the drag) straight to the client
    // AnyModifier because a passive grab matches the modifier state *exactly*, so an 0-modifier
    // grab misses as soon as CapsLock is latched and click-to-focus stops working
    XGrabButton(z->dpy, Button1, AnyModifier, w, False, ButtonPressMask,
                GrabModeSync, GrabModeAsync, None, None);
    XGrabButton(z->dpy, Button3, AnyModifier, w, False, ButtonPressMask,
                GrabModeSync, GrabModeAsync, None, None);
    XDamageCreate(z->dpy, w, XDamageReportNonEmpty);
    return c;
}

// menus/tooltips/dropdowns skip WM negotiation but still get composited, at native screen position
static void manage_override(ZWM *z, Window w) {
    for (int i = 0; i < z->noverride; i++) if (z->overrides[i] == w) return;
    if (z->noverride == MAX_CLIENTS) return;
    z->overrides[z->noverride++] = w;
    XWindowAttributes a;
    if (XGetWindowAttributes(z->dpy, w, &a) && a.border_width)
        XSetWindowBorderWidth(z->dpy, w, 0);
    XDamageCreate(z->dpy, w, XDamageReportNonEmpty);
}

static void unmanage_override(ZWM *z, Window w) {
    for (int i = 0; i < z->noverride; i++)
        if (z->overrides[i] == w) { z->overrides[i] = z->overrides[--z->noverride]; return; }
}

// A passive button grab cannot stop a scroll from reaching the client: since XI 2.1 the server
// reports scrolling as valuator motion and only *emulates* the button 4/5 press afterwards
// (dix/getevents.c queues the motion first), so by the time a grab on button 4 could activate,
// every XI2-aware client -- Qt, Chromium, i.e. OpenSCAD and VSCode -- has already scrolled. Only
// an *active* grab, in place before the scroll arrives, keeps it away from them, so hold one for
// as long as GESTURE_MOD is down and let every gesture (and the drag it starts) ride on it. Raw
// key events say when that is without stealing the key from the focused client the way a passive
// grab on Super would; they carry no modifier state, hence the XQueryPointer.
static void sync_gesture_grab(ZWM *z) {
    Window r, ch; int rx, ry, wx, wy; unsigned int mask;
    if (!XQueryPointer(z->dpy, z->root, &r, &ch, &rx, &ry, &wx, &wy, &mask)) return;
    if (!!(mask & GESTURE_MOD) == z->mod_grab) return;
    if (mask & GESTURE_MOD) // failure (someone else's grab, e.g. an open menu) just means no gesture
        z->mod_grab = XGrabPointer(z->dpy, z->overlay, False,
                                   ButtonPressMask|ButtonReleaseMask|PointerMotionMask,
                                   GrabModeAsync, GrabModeAsync, None, None, CurrentTime) == GrabSuccess;
    else {
        z->mod_grab = 0;
        // a drag started under the mod keeps running on this same grab; on_release() drops it
        if (!z->moving && !z->resizing && !z->panning) XUngrabPointer(z->dpy, CurrentTime);
    }
}

// ICCCM close: ask the client to shut the window down itself. XDestroyWindow() would yank it
// out from under the toolkit, which then makes a request against a window it still believes it
// owns; the resulting BadWindow hits Xlib's default error handler, which exits the process --
// so closing one dialog took down every *other* window that app had open too.
// Clients that don't advertise WM_DELETE_WINDOW get XKillClient(), the fallback ICCCM prescribes.
static void close_client(ZWM *z, Window w) {
    Atom *protos = NULL;
    int n = 0, supported = 0;
    if (XGetWMProtocols(z->dpy, w, &protos, &n)) {
        for (int i = 0; i < n; i++) if (protos[i] == z->wm_delete) supported = 1;
        if (protos) XFree(protos);
    }
    if (!supported) { XKillClient(z->dpy, w); return; }
    XEvent ev = { .xclient = { .type = ClientMessage, .window = w,
                                .message_type = z->wm_protocols, .format = 32 } };
    ev.xclient.data.l[0] = (long)z->wm_delete;
    ev.xclient.data.l[1] = CurrentTime;
    XSendEvent(z->dpy, w, False, NoEventMask, &ev);
}

static void unmanage(ZWM *z, Window w) {
    int i;
    for (i = 0; i < z->nclients; i++) if (z->clients[i].window == w) break;
    if (i == z->nclients) return;
    Window parent = z->clients[i].transient_for;
    z->clients[i] = z->clients[--z->nclients];
    // a window vanishing mid-drag ends the gesture; drop the pointer grab it was riding too,
    // else on_release() (which keys off moving/resizing) never ungrabs and the dead drag
    // leaves all pointer input frozen
    if (z->move_win == w || z->resize_win == w) {
        z->moving = z->resizing = 0; z->move_win = z->resize_win = 0;
        XUngrabPointer(z->dpy, CurrentTime);
        z->mod_grab = 0; sync_gesture_grab(z); // still ours if the mod is down
    }
    if (z->hover_win == w)  z->hover_win = 0;
    if (z->focused == w) {
        // a dialog hands focus back to the window it belongs to, not to whatever happens to be
        // on top -- closing a dialog shouldn't move you to an unrelated app
        Client *back = parent ? find(z, parent) : NULL;
        z->focused = back ? back->window : z->nclients ? z->clients[z->nclients-1].window : 0;
        if (z->focused) XSetInputFocus(z->dpy, z->focused, RevertToPointerRoot, CurrentTime);
    }
}

// shared tail of both redraw() loops; zoom <= 0 skips the transform (override-redirect popups
// always draw at native scale)
static void composite_window(ZWM *z, Window w, int depth, double zoom, int op,
                              Picture dst, int sx, int sy, int sw, int sh) {
    Pixmap pix = XCompositeNameWindowPixmap(z->dpy, w);
    if (!pix) return;
    Picture src = XRenderCreatePicture(z->dpy, pix,
        depth == 32 ? z->fmt32 : z->fmt24, 0, NULL);
    if (zoom > 0 && zoom != 1.0) {
        XFixed inv = XDoubleToFixed(1.0 / zoom);
        XTransform xf = {{{ inv, 0, 0 }, { 0, inv, 0 }, { 0, 0, XDoubleToFixed(1.0) }}};
        const char *filt = zoom > 1.0 ? FilterNearest : FilterBilinear; // bilinear blurs when magnifying
        XRenderSetPictureFilter(z->dpy, src, filt, NULL, 0);
        XRenderSetPictureTransform(z->dpy, src, &xf);
    }
    XRenderComposite(z->dpy, op, src, None, dst, 0, 0, 0, 0, sx, sy, sw, sh);
    XRenderFreePicture(z->dpy, src);
    XFreePixmap(z->dpy, pix);
}

// (Re)allocates the two Present backbuffers at the current root size, which grows and
// shrinks as monitors come and go -- so this runs again on every RRScreenChangeNotify.
// Compositing into a buffer smaller than the root would silently clip the frame.
static void alloc_backbufs(ZWM *z) {
    if (z->backbuf[0] && z->buf_w == z->sw && z->buf_h == z->sh) return;

    XWindowAttributes oa;
    if (!XGetWindowAttributes(z->dpy, z->overlay, &oa)) return;
    XRenderPictFormat *ofmt = XRenderFindVisualFormat(z->dpy, oa.visual);
    if (!ofmt) return;   // keep the old buffers rather than ending up with none at all

    for (int i = 0; i < 2; i++) {
        if (z->backbuf_pic[i]) XRenderFreePicture(z->dpy, z->backbuf_pic[i]);
        if (z->backbuf[i])     XFreePixmap(z->dpy, z->backbuf[i]);
        z->backbuf[i] = XCreatePixmap(z->dpy, z->root, z->sw, z->sh, oa.depth);
        z->backbuf_pic[i] = XRenderCreatePicture(z->dpy, z->backbuf[i], ofmt, 0, NULL);
        // a PresentIdleNotify for the pixmap just freed may still be in flight, and it no
        // longer matches either backbuf[] entry, so on_present_idle() will drop it. Clearing
        // the busy flags here is therefore the only thing that frees these buffers for use --
        // waiting for that notify would wedge redrawing permanently.
        z->buf_busy[i] = 0;
    }
    z->cur_buf = 0;
    // same reasoning as the busy flags: the CompleteNotify we were waiting on refers to a
    // pixmap that no longer exists, so nothing else will ever clear this
    z->present_pending = 0;
    z->buf_w = z->sw; z->buf_h = z->sh;
}

// builds one full frame into the backbuffer that isn't currently owned by the X server
static void composite_frame(ZWM *z) {
    Picture dst = z->backbuf_pic[z->cur_buf];
    XRenderColor bg = { CANVAS_BG_R * 257, CANVAS_BG_G * 257, CANVAS_BG_B * 257, 0xffff };
    XRectangle full = { 0, 0, (unsigned short)z->sw, (unsigned short)z->sh };
    XRenderFillRectangles(z->dpy, PictOpSrc, dst, &bg, &full, 1);
    XRenderColor border_col = { BORDER_R * 257, BORDER_G * 257, BORDER_B * 257, 0xffff };

    // each monitor composites the same shared canvas through its own Viewport, clipped to
    // its own screen rect so a window panned into view on one monitor doesn't bleed onto a
    // neighbor that happens to be showing the same overlay coordinates
    for (int mi = 0; mi < z->nmonitors; mi++) {
        Monitor *m = &z->monitors[mi];
        XRectangle clip = { (short)m->mx, (short)m->my,
                             (unsigned short)m->mw, (unsigned short)m->mh };
        XRenderSetPictureClipRectangles(z->dpy, dst, 0, 0, &clip, 1);

        for (int i = 0; i < z->nclients; i++) {
            Client *c = &z->clients[i];
            int sx, sy, sw, sh;
            srect(c, &m->vp, &sx, &sy, &sw, &sh);
            if (sx >= m->mw || sy >= m->mh || sx+sw <= 0 || sy+sh <= 0) continue;
            sx += m->mx; sy += m->my;
            int bw = (int)(BORDER_THICKNESS * m->vp.zoom + 0.5); // scales with zoom, like the window
            int bx = sx - bw, by = sy - bw, bsw = sw + 2*bw, bsh = sh + 2*bw;
            if (bw > 0) {
                XRectangle brect = { (short)bx, (short)by,
                                      (unsigned short)bsw, (unsigned short)bsh };
                XRenderFillRectangles(z->dpy, PictOpSrc, dst, &border_col, &brect, 1);
            }
            composite_window(z, c->window, c->depth, m->vp.zoom, PictOpSrc, dst, sx, sy, sw, sh);
        }
    }
    XRenderSetPictureClipRectangles(z->dpy, dst, 0, 0, &full, 1);

    for (int i = 0; i < z->noverride; i++) {
        Window w = z->overrides[i];
        XWindowAttributes a;
        if (!XGetWindowAttributes(z->dpy, w, &a) || a.map_state != IsViewable) continue;
        if (a.x >= z->sw || a.y >= z->sh || a.x+a.width <= 0 || a.y+a.height <= 0) continue;
        composite_window(z, w, a.depth, 0, PictOpOver, dst, a.x, a.y, a.width, a.height);
    }
}

// Hands the just-built backbuffer to the Present extension, synced to the next vblank
// (no PresentOptionAsync) -- this is what kills the tearing.
//
// PresentOptionCopy is required, not a preference: left to itself the server page-flips a
// pixmap that covers the whole window, and a flip swaps the scanout buffer of a *single*
// CRTC. Our overlay spans every monitor, so a flip updates only whichever CRTC the server
// picked while the rest keep scanning their stale front buffers -- monitors that simply
// stop redrawing. Forcing a copy updates the whole overlay across all CRTCs.
static void present(ZWM *z) {
    int i = z->cur_buf;
    XPresentPixmap(z->dpy, z->overlay, z->backbuf[i], ++z->present_serial,
                   None, None, 0, 0, None, None, None,
                   PresentOptionCopy, 0, 0, 0, NULL, 0);
    XFlush(z->dpy);
    z->buf_busy[i] = 1;
    z->present_pending = 1;
    z->cur_buf = 1 - i;
    z->dirty = 0;
}

// Draws+presents only when the next buffer is free *and* the previous present has actually
// completed. Waiting on IdleNotify alone is not enough: it only means the server has finished
// reading our pixmap, which happens well before the flip lands. Queuing the next present in
// that gap makes the driver try to flip while a flip is already in flight -- on a multi-CRTC
// overlay it rejects it ("queue flip during flip ... Device or resource busy") and the CRTC
// that missed keeps scanning out a stale buffer, which reads as flicker and dead monitors.
// Gating on CompleteNotify paces us to one present per vblank, which is the most a flip
// can deliver anyway. Either way dirty stays set, so the retry comes from whichever
// notification arrives last.
static void pump_redraw(ZWM *z) {
    if (!z->dirty || z->present_pending || z->buf_busy[z->cur_buf]) return;
    composite_frame(z);
    present(z);
}

static void request_redraw(ZWM *z) {
    z->dirty = 1;
    pump_redraw(z);
}

static void on_present_idle(ZWM *z, XPresentIdleNotifyEvent *e) {
    for (int i = 0; i < 2; i++)
        if (z->backbuf[i] == e->pixmap) z->buf_busy[i] = 0;
    pump_redraw(z);
}

static void on_present_complete(ZWM *z, XPresentCompleteNotifyEvent *e) {
    // serial_number is the value we passed to XPresentPixmap (e->serial is Xlib's own event
    // serial, which is unrelated). Ignore completions for presents older than the one we are
    // waiting on, so a late notification from a superseded frame can't unblock the pump early.
    if (e->serial_number >= z->present_serial) z->present_pending = 0;
    pump_redraw(z);
}

static void on_map(ZWM *z, XMapRequestEvent *ev) {
    XWindowAttributes a;
    if (!XGetWindowAttributes(z->dpy, ev->window, &a)) return;
    if (a.override_redirect) { XMapWindow(z->dpy, ev->window); return; }
    Client *c = find(z, ev->window);
    if (!c && (c = manage(z, ev->window))) {
        if (c->anchor) {
            place_anchor(c); // fixed at the canvas origin, not wherever the viewport is
        } else {
            // center on whichever monitor's viewport the pointer is over, so the new
            // window lands where the user is looking rather than always on one monitor
            Monitor *m = pointer_monitor(z);
            c->cx = m->vp.cx - c->cw / 2.0;
            c->cy = m->vp.cy - c->ch / 2.0;
        }
        save_client_geom(z, c);
    }
    XMapWindow(z->dpy, ev->window);
    if (c) { z->focused = c->window; XSetInputFocus(z->dpy, c->window, RevertToPointerRoot, CurrentTime); }
    request_redraw(z);
}

static void on_unmap(ZWM *z, XUnmapEvent *ev) {
    if (!ev->send_event) {
        unmanage(z, ev->window); unmanage_override(z, ev->window); request_redraw(z);
    }
}

static void on_destroy(ZWM *z, XDestroyWindowEvent *ev) {
    unmanage(z, ev->window); unmanage_override(z, ev->window); request_redraw(z);
}

// override-redirect windows map themselves directly, so we only see them via MapNotify
static void on_mapnotify(ZWM *z, XMapEvent *ev) {
    if (ev->window == z->overlay) return;
    XWindowAttributes a;
    if (!XGetWindowAttributes(z->dpy, ev->window, &a)) return;
    if (a.override_redirect) { manage_override(z, ev->window); request_redraw(z); }
}

static void on_configure(ZWM *z, XConfigureRequestEvent *ev) {
    Client *c = find(z, ev->window);
    if (c) {
        // size only; canvas position (c->cx/cy) is ours to manage, not the client's to request
        if (ev->value_mask & CWWidth)  c->cw = ev->width;
        if (ev->value_mask & CWHeight) c->ch = ev->height;
        if (c->anchor) place_anchor(c);   // stays centred on the origin as it grows/shrinks
        park(z, c);
    } else {
        // not yet managed (e.g. still override-redirect): honor the request as-is
        XWindowChanges wc = { .x = ev->x, .y = ev->y,
            .width = ev->width, .height = ev->height,
            .border_width = ev->border_width, .sibling = ev->above, .stack_mode = ev->detail };
        XConfigureWindow(z->dpy, ev->window, ev->value_mask, &wc);
    }
}

static Client *focus_raise(ZWM *z, Client *c) {
    raise_client(z, c);
    c = &z->clients[z->nclients - 1]; // raise_client() shuffled the array; re-fetch c
    z->focused = c->window;
    XRaiseWindow(z->dpy, c->window); // real stacking only needs to move on click, not on every hover tick --
                                      // otherwise it keeps clobbering the stacking of open menus/popups
    XSetInputFocus(z->dpy, c->window, RevertToPointerRoot, CurrentTime);
    request_redraw(z);
    return c;
}

static void on_button(ZWM *z, XButtonEvent *ev) {
    Monitor *m = find_monitor(z, ev->x_root, ev->y_root);
    int lx = ev->x_root - m->mx, ly = ev->y_root - m->my;

    if (ev->state & GESTURE_MOD) { // a WM gesture, not a client click
        // the mod grab delivers this and leaves the pointer running, but if that grab failed the
        // per-client *sync* grab from manage() caught it instead and input stays frozen until
        // this thaws it. Harmless in the first case, essential in the second.
        XAllowEvents(z->dpy, AsyncPointer, ev->time);
        if (ev->button == 4)      { zoom_at(&m->vp, lx, ly, ZOOM_SPEED);     save_viewport(z); request_redraw(z); }
        else if (ev->button == 5) { zoom_at(&m->vp, lx, ly, 1.0/ZOOM_SPEED); save_viewport(z); request_redraw(z); }
        else if (ev->button == 2) {
            z->panning = 1; z->pan_sx = ev->x_root; z->pan_sy = ev->y_root;
            z->pan_mon = (int)(m - z->monitors);
            z->pan_vx = m->vp.cx; z->pan_vy = m->vp.cy;
        } else if (ev->button == 1 || ev->button == 3) {
            Client *c = hit(z, m, lx, ly);
            if (!c) return;
            c = focus_raise(z, c);
            if (ev->button == 1 && !c->anchor) {
                z->moving = 1; z->move_win = c->window;
                z->move_sx = ev->x_root; z->move_sy = ev->y_root;
                z->move_cx = c->cx;      z->move_cy = c->cy;
                z->move_mon = (int)(m - z->monitors);
            } else if (ev->button == 3 && !c->anchor) {
                z->resizing = 1; z->resize_win = c->window;
                z->resize_sx = ev->x_root; z->resize_sy = ev->y_root;
                z->resize_cw0 = c->cw;     z->resize_ch0 = c->ch;
                z->resize_cx0 = c->cx;     z->resize_cy0 = c->cy;
                z->resize_mon = (int)(m - z->monitors);
                // the drag moves the edges of whichever quadrant it started in (top-left drag
                // moves the top+left edges, etc.), so any corner can be grabbed
                int wx, wy;
                to_client_local(c, &m->vp, lx, ly, &wx, &wy);
                z->resize_left = wx < c->cw / 2;
                z->resize_top  = wy < c->ch / 2;
            } // else: Super+drag on the anchor window, which neither moves nor resizes
        }
        return;
    }

    // not a gesture: the per-client sync grab from manage() fired. focus+raise, then replay so X
    // re-hit-tests and delivers the press (and the rest of the drag) to the client for real.
    Client *c = find(z, ev->window);
    if (c) focus_raise(z, c);
    XAllowEvents(z->dpy, ReplayPointer, ev->time);
}

static void on_release(ZWM *z, XButtonEvent *ev) {
    if ((ev->button == 2 && z->panning) || (ev->button == 1 && z->moving) ||
        (ev->button == 3 && z->resizing)) {
        // persist what the drag changed, once, at the end -- not on every motion event
        if (z->panning) save_viewport(z);
        Client *c = find(z, z->moving ? z->move_win : z->resize_win);
        if (c) save_client_geom(z, c);
        z->panning = z->moving = z->resizing = 0;
        z->move_win = z->resize_win = 0;
        XUngrabPointer(z->dpy, CurrentTime);
        z->mod_grab = 0;        // the drag was riding the mod grab: take it back if the mod is
        sync_gesture_grab(z);   // still down, so the next scroll is still ours
    }
}

// edge snapping, see SNAP_* in config.h
static void snap_translate(ZWM *z, Client *c, double basex, double basey, double *dx, double *dy) {
    if (!SNAP_ENABLED) return;
    double l = basex + *dx, r = l + c->cw, t = basey + *dy, b = t + c->ch;
    double bestx = SNAP_DIST, besty = SNAP_DIST;
    Client *ox = NULL, *oy = NULL;
    for (int i = 0; i < z->nclients; i++) {
        Client *o = &z->clients[i];
        if (o == c) continue;
        double ol = o->cx, orr = o->cx + o->cw, ot = o->cy, ob = o->cy + o->ch;
        // each window offers up to 4 candidates (flush or SNAP_GAP apart, each edge); smallest under
        // SNAP_DIST wins. Require overlap on the other axis so windows don't snap on a coincidence.
        if (t < ob && b > ot) {
            double xc[4] = { ol - l, (orr + SNAP_GAP) - l, orr - r, (ol - SNAP_GAP) - r };
            for (int k = 0; k < 4; k++) if (fabs(xc[k]) < fabs(bestx)) { bestx = xc[k]; ox = o; }
        }
        if (l < orr && r > ol) {
            double yc[4] = { ot - t, (ob + SNAP_GAP) - t, ob - b, (ot - SNAP_GAP) - b };
            for (int k = 0; k < 4; k++) if (fabs(yc[k]) < fabs(besty)) { besty = yc[k]; oy = o; }
        }
    }
    // a window that already won one axis is retried on the other axis without the overlap
    // requirement, so corners can snap to corners
    if (ox && !oy) {
        double ot = ox->cy, ob = ox->cy + ox->ch;
        double yc[4] = { ot - t, (ob + SNAP_GAP) - t, ob - b, (ot - SNAP_GAP) - b };
        for (int k = 0; k < 4; k++) if (fabs(yc[k]) < fabs(besty)) { besty = yc[k]; oy = ox; }
    } else if (oy && !ox) {
        double ol = oy->cx, orr = oy->cx + oy->cw;
        double xc[4] = { ol - l, (orr + SNAP_GAP) - l, orr - r, (ol - SNAP_GAP) - r };
        for (int k = 0; k < 4; k++) if (fabs(xc[k]) < fabs(bestx)) { bestx = xc[k]; ox = oy; }
    }
    if (ox) *dx += bestx;
    if (oy) *dy += besty;
}

// same idea as snap_translate(), but only the two edges this drag moves (see resize_left/
// resize_top) shift. l/t/r/b are the in-progress canvas rect; the fixed edges stay put.
// reports through got_x/got_y which axes it claimed, so size_detent() can leave those alone
static void snap_resize(ZWM *z, Client *c, int move_left, int move_top,
                        double *l, double *t, double *r, double *b,
                        int *got_x, int *got_y) {
    *got_x = *got_y = 0;
    if (!SNAP_ENABLED) return;
    double bestx = SNAP_DIST, besty = SNAP_DIST;
    int gotx = 0, goty = 0;
    for (int i = 0; i < z->nclients; i++) {
        Client *o = &z->clients[i];
        if (o == c) continue;
        double ol = o->cx, orr = o->cx + o->cw, ot = o->cy, ob = o->cy + o->ch;
        // moving horizontal edge snaps to another window's vertical edges (flush or SNAP_GAP
        // apart); require vertical overlap so windows don't snap on a coincidence
        if (*t < ob && *b > ot) {
            double edge = move_left ? *l : *r;
            double cand[2];
            if (move_left) { cand[0] = ol  - edge; cand[1] = (orr + SNAP_GAP) - edge; }
            else           { cand[0] = orr - edge; cand[1] = (ol  - SNAP_GAP) - edge; }
            for (int k = 0; k < 2; k++) if (fabs(cand[k]) < fabs(bestx)) { bestx = cand[k]; gotx = 1; }
        }
        if (*l < orr && *r > ol) {
            double edge = move_top ? *t : *b;
            double cand[2];
            if (move_top) { cand[0] = ot - edge; cand[1] = (ob + SNAP_GAP) - edge; }
            else          { cand[0] = ob - edge; cand[1] = (ot - SNAP_GAP) - edge; }
            for (int k = 0; k < 2; k++) if (fabs(cand[k]) < fabs(besty)) { besty = cand[k]; goty = 1; }
        }
    }
    if (gotx) { if (move_left) *l += bestx; else *r += bestx; }
    if (goty) { if (move_top)  *t += besty; else *b += besty; }
    *got_x = gotx; *got_y = goty;
}

// Size detents: a resize drag clicks into widths/heights that are the screen divided by a
// power of two (full, half, quarter, ...), so windows land on sizes that tile the monitor
// without measuring. Only the edges this drag moves shift, same as snap_resize(). Axes that
// already snapped to another window's edge are skipped -- that alignment is the more
// specific intent, and fighting over one axis would make both feel unreliable.
// m is the monitor the drag started on: detents divide that monitor, not the whole
// multi-monitor root, so "half screen" still means half of the screen you're working on
static void size_detent(Monitor *m, int move_left, int move_top,
                        double *l, double *t, double *r, double *b,
                        int got_x, int got_y) {
    if (!SIZE_DETENT_ENABLED) return;
    if (!got_x) {
        double w = *r - *l, best = SIZE_DETENT_DIST, target = 0;
        for (int n = 0; n < SIZE_DETENT_LEVELS; n++) {
            double cand = m->mw / (double)(1 << n);
            if (fabs(w - cand) < best) { best = fabs(w - cand); target = cand; }
        }
        if (target > 0) { if (move_left) *l = *r - target; else *r = *l + target; }
    }
    if (!got_y) {
        double h = *b - *t, best = SIZE_DETENT_DIST, target = 0;
        for (int n = 0; n < SIZE_DETENT_LEVELS; n++) {
            double cand = m->mh / (double)(1 << n);
            if (fabs(h - cand) < best) { best = fabs(h - cand); target = cand; }
        }
        if (target > 0) { if (move_top) *t = *b - target; else *b = *t + target; }
    }
}

static void on_motion(ZWM *z, XMotionEvent *ev) {
    XEvent next;
    while (XCheckTypedEvent(z->dpy, MotionNotify, &next)) *ev = next.xmotion;
    if (z->moving) {
        Client *c = find(z, z->move_win);
        if (c) {
            Monitor *m = &z->monitors[z->move_mon];
            double dx = (ev->x_root - z->move_sx) / m->vp.zoom;
            double dy = (ev->y_root - z->move_sy) / m->vp.zoom;
            snap_translate(z, c, z->move_cx, z->move_cy, &dx, &dy);
            c->cx = z->move_cx + dx;
            c->cy = z->move_cy + dy;
            request_redraw(z);
        }
    } else if (z->resizing) {
        Client *c = find(z, z->resize_win);
        if (c) {
            Monitor *m = &z->monitors[z->resize_mon];
            double dx = (ev->x_root - z->resize_sx) / m->vp.zoom;
            double dy = (ev->y_root - z->resize_sy) / m->vp.zoom;
            double l = z->resize_cx0, t = z->resize_cy0;
            double r = l + z->resize_cw0, b = t + z->resize_ch0;
            if (z->resize_left) l += dx; else r += dx;
            if (z->resize_top)  t += dy; else b += dy;
            int got_x, got_y;
            snap_resize(z, c, z->resize_left, z->resize_top, &l, &t, &r, &b, &got_x, &got_y);
            size_detent(m, z->resize_left, z->resize_top, &l, &t, &r, &b, got_x, got_y);
            // enforce the 20px minimum by pushing the moving edge back, never the fixed one
            if (r - l < 20) { if (z->resize_left) l = r - 20; else r = l + 20; }
            if (b - t < 20) { if (z->resize_top)  t = b - 20; else b = t + 20; }
            c->cx = l; c->cy = t;
            c->cw = (int)(r - l); c->ch = (int)(b - t);
            park(z, c);
            request_redraw(z);
        }
    } else if (z->panning) {
        Monitor *m = &z->monitors[z->pan_mon];
        m->vp.cx = z->pan_vx - (ev->x_root - z->pan_sx) / m->vp.zoom;
        m->vp.cy = z->pan_vy - (ev->y_root - z->pan_sy) / m->vp.zoom;
        request_redraw(z);
    }
}

// driven by XI_RawMotion (global on the root), which fires on every pointer move regardless of
// which window owns a grab, so it never disturbs the gesture grab a drag runs on.
// Parks whichever client is under the cursor at the matching real screen position so plain
// X routing delivers input to the right native pixel (real stacking is untouched here).
static void on_hover(ZWM *z) {
    Window root_ret, child_ret;
    int root_x, root_y, win_x, win_y;
    unsigned int mask;
    if (!XQueryPointer(z->dpy, z->root, &root_ret, &child_ret,
                        &root_x, &root_y, &win_x, &win_y, &mask))
        return;

    Monitor *m = find_monitor(z, root_x, root_y);
    int lx = root_x - m->mx, ly = root_y - m->my;

    XWindowAttributes a;
    Window ov = hit_override(z, root_x, root_y, &a);
    Client *c = ov ? NULL : hit(z, m, lx, ly);
    if (c && z->hover_win && c->window != z->hover_win) {
        Client *prev = find(z, z->hover_win);
        if (prev) park(z, prev);
    }
    if (!c) {
        // hovering an open menu/dropdown: leave its parent's real window exactly where it
        // is -- popups that track their anchor's screen position (e.g. GTK) will visibly
        // jump if we park it, since parking moves the real window away
        if (!ov && z->hover_win) {
            Client *prev = find(z, z->hover_win);
            if (prev) park(z, prev);
            z->hover_win = 0;
        }
        return;
    }

    int wx, wy;
    to_client_local(c, &m->vp, lx, ly, &wx, &wy);
    // reposition only -- real stacking is left alone here so hovering never bumps an
    // open menu/dropdown's popup out from under itself (see focus_raise() for the raise)
    XMoveWindow(z->dpy, c->window, root_x - wx, root_y - wy);
    z->hover_win = c->window;
}

static void on_key(ZWM *z, XKeyEvent *ev) {
    for (int i = 0; i < NBINDINGS; i++) {
        Binding *b = &bindings[i];
        if (ev->keycode != b->keycode || (ev->state & b->mod) != b->mod) continue;
        switch (b->action) {
        case ACT_SPAWN: system(b->arg); break;
        case ACT_CLOSE: {
            Client *c = find(z, z->focused);
            if (z->focused && (!c || !c->anchor)) close_client(z, z->focused);
            break;
        }
        case ACT_RESTART: restart(z); break;   /* never returns */
        case ACT_VIEW_FOCUSED: view_focused(z); save_viewport(z); break;
        case ACT_VIEW_ALL:     view_all(z);     save_viewport(z); break;
        case ACT_ZOOM_FULL: {
            double zoom = 1.0;   // native scale, if the configured limits allow it
            Monitor *m = pointer_monitor(z);
            m->vp.zoom = zoom < ZOOM_MIN ? ZOOM_MIN : zoom > ZOOM_MAX ? ZOOM_MAX : zoom;
            save_viewport(z);
            break;
        }
        case ACT_GROW:
        case ACT_SHRINK: {
            resize_step(z, b->action == ACT_GROW ? -1 : 1);
            Client *c = find(z, z->focused);
            if (c) save_client_geom(z, c);
            break;
        }
        }
        return;
    }
}

// (re)builds the monitor list from XRandR. A monitor that matches an existing one by output
// name keeps its current pan/zoom; a newly connected monitor starts centered at the canvas
// origin, unzoomed. Falls back to a single monitor spanning the whole root if XRandR reports
// none (e.g. a plain Xephyr session with no monitors configured)
static void detect_monitors(ZWM *z) {
    XWindowAttributes ra;
    if (XGetWindowAttributes(z->dpy, z->root, &ra)) { z->sw = ra.width; z->sh = ra.height; }

    Monitor old[MAX_MONITORS];
    int nold = z->nmonitors;
    memcpy(old, z->monitors, sizeof(old));
    int old_used[MAX_MONITORS] = {0}; // each previous monitor's viewport can be claimed at most once

    XRRMonitorInfo *info = NULL;
    int n = 0;
    {
        int got = 0;
        XRRMonitorInfo *r = XRRGetMonitors(z->dpy, z->root, True, &got);
        if (r && got > 0) { info = r; n = got; }
        else if (r) XRRFreeMonitors(r);
    }
    if (n <= 0) n = 1;
    if (n > MAX_MONITORS) n = MAX_MONITORS;
    z->nmonitors = n;

    for (int i = 0; i < n; i++) {
        Monitor *m = &z->monitors[i];
        if (info) {
            m->mx = info[i].x; m->my = info[i].y;
            m->mw = info[i].width; m->mh = info[i].height;
            char *aname = XGetAtomName(z->dpy, info[i].name);
            snprintf(m->name, sizeof(m->name), "%s", aname ? aname : "");
            if (aname) XFree(aname);
        } else {
            m->mx = 0; m->my = 0; m->mw = z->sw; m->mh = z->sh;
            snprintf(m->name, sizeof(m->name), "default");
        }
        m->vp.sw = m->mw; m->vp.sh = m->mh;

        // an empty name can't be trusted to identify a unique output (and would otherwise let
        // two distinct monitors both claim the same stale viewport), so only match on names
        // we actually got from XRandR, and only once per previous monitor
        int matched = 0;
        if (m->name[0]) {
            for (int j = 0; j < nold; j++) {
                if (!old_used[j] && !strcmp(old[j].name, m->name)) {
                    m->vp.cx = old[j].vp.cx; m->vp.cy = old[j].vp.cy; m->vp.zoom = old[j].vp.zoom;
                    old_used[j] = 1;
                    matched = 1; break;
                }
            }
        }
        if (!matched) { m->vp.cx = 0; m->vp.cy = 0; m->vp.zoom = 1.0; }
    }
    if (info) XRRFreeMonitors(info);

    if (getenv("ZZWM_DEBUG")) {
        fprintf(stderr, "zzwm: detected %d monitor(s)\n", z->nmonitors);
        for (int i = 0; i < z->nmonitors; i++) {
            Monitor *m = &z->monitors[i];
            fprintf(stderr, "  [%d] name=%s x=%d y=%d w=%d h=%d\n",
                    i, m->name, m->mx, m->my, m->mw, m->mh);
        }
    }
}

int main(int argc, char **argv) {
    (void)argc;
    g_argv = argv;
    ZWM z = {0};

    if (!(z.dpy = XOpenDisplay(NULL))) { fputs("zzwm: no display\n", stderr); return 1; }
    int scr = DefaultScreen(z.dpy);
    z.root = RootWindow(z.dpy, scr);
    z.sw = DisplayWidth(z.dpy, scr);
    z.sh = DisplayHeight(z.dpy, scr);

    XSetErrorHandler(xerr);
    load_state(z.dpy, z.root, &g_saved);   // viewports can only be applied once the monitor
                                           // list exists -- see after detect_monitors() below

    // mid-restart the outgoing instance may not have been reaped by the server yet, and only one
    // client at a time may hold SubstructureRedirect on the root -- so wait it out rather than
    // bailing out and leaving the session with no WM at all
    for (int try = 0; ; try++) {
        g_other_wm = 0;
        XSelectInput(z.dpy, z.root, SubstructureRedirectMask|SubstructureNotifyMask);
        XSync(z.dpy, False);
        if (!g_other_wm) break;
        if (!g_saved.valid || try >= 40) { fputs("zzwm: another WM running\n", stderr); return 1; }
        usleep(50000);
    }

    struct sigaction sa = { .sa_handler = on_sigusr1 };   // no SA_RESTART: the wait in the
    sigemptyset(&sa.sa_mask);                             // main loop must break out on EINTR
    sigaction(SIGUSR1, &sa, NULL);

    int eb, ee;
    if (!XCompositeQueryExtension(z.dpy, &eb, &ee)) { fputs("zzwm: no XComposite\n", stderr); return 1; }
    if (!XDamageQueryExtension(z.dpy, &z.damage_event, &ee)) { fputs("zzwm: no XDamage\n", stderr); return 1; }
    if (!XRenderQueryExtension(z.dpy, &eb, &ee))    { fputs("zzwm: no XRender\n",    stderr); return 1; }
    if (!XFixesQueryExtension(z.dpy, &eb, &ee))     { fputs("zzwm: no XFixes\n",     stderr); return 1; }
    if (!XQueryExtension(z.dpy, "XInputExtension", &z.xi_opcode, &eb, &ee)) {
        fputs("zzwm: no XInput2\n", stderr); return 1;
    }
    { int maj = 2, min = 2; XIQueryVersion(z.dpy, &maj, &min); }
    if (!XPresentQueryExtension(z.dpy, &z.present_opcode, &eb, &ee)) {
        fputs("zzwm: no XPresent\n", stderr); return 1;
    }
    if (!XRRQueryExtension(z.dpy, &z.randr_event, &ee)) { fputs("zzwm: no XRandR\n", stderr); return 1; }
    XRRSelectInput(z.dpy, z.root, RRScreenChangeNotifyMask);
    detect_monitors(&z);

    // now that the monitors exist, restore their viewports: the graceful handover first,
    // else whatever the last instance left on the root. Both match by index and only apply
    // when the monitor count agrees, so detect_monitors()' fresh defaults stand otherwise.
    if (g_saved.valid && g_saved.nvp == z.nmonitors) {
        for (int i = 0; i < z.nmonitors; i++) {
            z.monitors[i].vp.cx   = g_saved.vp[i].cx;
            z.monitors[i].vp.cy   = g_saved.vp[i].cy;
            z.monitors[i].vp.zoom = g_saved.vp[i].zoom;
        }
    } else {
        load_viewports(z.dpy, z.root, z.monitors, z.nmonitors);
    }

    z.wm_protocols = XInternAtom(z.dpy, "WM_PROTOCOLS", False);
    z.wm_delete    = XInternAtom(z.dpy, "WM_DELETE_WINDOW", False);

    update_numlockmask(z.dpy);

    for (int i = 0; i < NBINDINGS; i++) {
        Binding *b = &bindings[i];
        b->keycode = XKeysymToKeycode(z.dpy, b->keysym);
        grab_key(z.dpy, b->keycode, b->mod, z.root);
    }

    unsigned char ximask[(XI_LASTEVENT + 7) / 8] = {0};
    XISetMask(ximask, XI_RawMotion);
    XISetMask(ximask, XI_RawKeyPress);
    XISetMask(ximask, XI_RawKeyRelease);
    XIEventMask evmask = { XIAllMasterDevices, sizeof(ximask), ximask };
    XISelectEvents(z.dpy, z.root, &evmask, 1);

    XCompositeRedirectSubwindows(z.dpy, z.root, CompositeRedirectAutomatic);
    z.overlay = XCompositeGetOverlayWindow(z.dpy, z.root);
    XSelectInput(z.dpy, z.overlay, ButtonPressMask|ButtonReleaseMask|PointerMotionMask|KeyPressMask);
    Cursor cur = XCreateFontCursor(z.dpy, XC_left_ptr);
    // set on the root, not the overlay: the overlay's input shape is empty (below), so cursor
    // lookup falls through to the root or to a client (which inherits from root, non-reparenting)
    XDefineCursor(z.dpy, z.root, cur); XFreeCursor(z.dpy, cur);
    // empty input shape makes the overlay click-through, so clicks reach whatever client
    // on_hover() has parked under the cursor; WM gestures don't need it, they arrive through
    // the active grab sync_gesture_grab() holds while GESTURE_MOD is down
    XserverRegion empty = XFixesCreateRegion(z.dpy, NULL, 0);
    XFixesSetWindowShapeRegion(z.dpy, z.overlay, ShapeInput, 0, 0, empty);
    XFixesDestroyRegion(z.dpy, empty);

    z.fmt32 = XRenderFindStandardFormat(z.dpy, PictStandardARGB32);
    z.fmt24 = XRenderFindStandardFormat(z.dpy, PictStandardRGB24);
    alloc_backbufs(&z);
    if (!z.backbuf[0]) { fputs("zzwm: cannot allocate backbuffers\n", stderr); return 1; }
    XPresentSelectInput(z.dpy, z.overlay,
                        PresentIdleNotifyMask | PresentCompleteNotifyMask);

    Window dummy, *ch; unsigned int n;
    XQueryTree(z.dpy, z.root, &dummy, &dummy, &ch, &n);
    for (unsigned i = 0; i < n; i++) {
        XWindowAttributes a;
        if (ch[i] != z.overlay && XGetWindowAttributes(z.dpy, ch[i], &a)
                && a.map_state == IsViewable) {
            if (a.override_redirect) manage_override(&z, ch[i]);
            else                      manage(&z, ch[i]);
        }
    }
    if (ch) XFree(ch);

    // put the adopted windows back where the previous instance had them (see save_state())
    if (g_saved.valid) {
        for (int i = 0; i < z.nclients; i++) {
            Client *c = &z.clients[i];
            if (c->anchor) continue;   // pinned to the canvas origin by manage()
            int found = 0;
            for (int k = 0; k < g_saved.n && !found; k++)
                if (g_saved.c[k].w == c->window) {
                    c->cx = g_saved.c[k].cx; c->cy = g_saved.c[k].cy; found = 1;
                }
            // mapped in the gap between the save and this restore: keep whatever the
            // window's own saved placement says, else treat it as a brand-new window
            if (!found && !c->restored) {
                Viewport *vp = &pointer_monitor(&z)->vp;
                c->cx = vp->cx - c->cw / 2.0; c->cy = vp->cy - c->ch / 2.0;
            }
        }
        // and restack them: the saved list is in bottom-to-top order, which is the array order
        Client ordered[MAX_CLIENTS];
        int n = 0;
        for (int k = 0; k < g_saved.n; k++)
            for (int i = 0; i < z.nclients; i++)
                if (z.clients[i].window == g_saved.c[k].w) { ordered[n++] = z.clients[i]; break; }
        for (int i = 0; i < z.nclients; i++) {
            int seen = 0;
            for (int k = 0; k < n && !seen; k++) seen = ordered[k].window == z.clients[i].window;
            if (!seen) ordered[n++] = z.clients[i];
        }
        memcpy(z.clients, ordered, n * sizeof *ordered);
        for (int i = 0; i < n; i++) XRaiseWindow(z.dpy, z.clients[i].window);
        if (g_saved.focused && find(&z, g_saved.focused)) {
            z.focused = g_saved.focused;
            XSetInputFocus(z.dpy, z.focused, RevertToPointerRoot, CurrentTime);
        }
        XDeleteProperty(z.dpy, z.root, XInternAtom(z.dpy, STATE_PROP, False));
    }
    request_redraw(&z);
    z.last_input = now_secs();

    XEvent ev;
    for (;;) {
        // wait for an X event on the connection rather than blocking in XNextEvent, so a
        // SIGUSR1 restart is noticed (select() returns EINTR) and so the idle-lock timer
        // still fires while nothing else is happening
        int fd = ConnectionNumber(z.dpy);
        while (!XPending(z.dpy)) {
            if (g_restart_req) restart(&z);   // never returns
            double wait = 60.0;
            if (IDLE_LOCK_TIMEOUT > 0) {
                double idle = now_secs() - z.last_input;
                if (!z.idle_fired && idle >= IDLE_LOCK_TIMEOUT) {
                    system(IDLE_LOCK_CMD);
                    z.idle_fired = 1;
                }
                if (!z.idle_fired) wait = IDLE_LOCK_TIMEOUT - idle;
                if (wait < 0) wait = 0;
            }
            struct timeval tv = { (long)wait, (long)((wait - (long)wait) * 1e6) };
            fd_set fds; FD_ZERO(&fds); FD_SET(fd, &fds);
            select(fd + 1, &fds, NULL, NULL, &tv);
        }
        XNextEvent(z.dpy, &ev);
        if (ev.type == z.damage_event + XDamageNotify) {
            XDamageSubtract(z.dpy, ((XDamageNotifyEvent *)&ev)->damage, None, None);
            request_redraw(&z);
            continue;
        }
        if (ev.type == z.randr_event + RRScreenChangeNotify) {
            if (getenv("ZZWM_DEBUG")) fputs("zzwm: RRScreenChangeNotify\n", stderr);
            XRRUpdateConfiguration(&ev);
            detect_monitors(&z);   // also refreshes z.sw/z.sh from the resized root
            alloc_backbufs(&z);
            request_redraw(&z);
            continue;
        }
        switch (ev.type) {
        case MapRequest:       on_map(&z, &ev.xmaprequest);             break;
        case MapNotify:        on_mapnotify(&z, &ev.xmap);              break;
        case UnmapNotify:      on_unmap(&z, &ev.xunmap);                break;
        case DestroyNotify:    on_destroy(&z, &ev.xdestroywindow);      break;
        case ConfigureRequest: on_configure(&z, &ev.xconfigurerequest); break;
        case ButtonPress:      mark_activity(&z); on_button(&z, &ev.xbutton);   break;
        case ButtonRelease:    mark_activity(&z); on_release(&z, &ev.xbutton);  break;
        case MotionNotify:     mark_activity(&z); on_motion(&z, &ev.xmotion);   break;
        case KeyPress:         mark_activity(&z); on_key(&z, &ev.xkey); request_redraw(&z); break;
        case GenericEvent:
            if (ev.xcookie.extension == z.xi_opcode && XGetEventData(z.dpy, &ev.xcookie)) {
                if (ev.xcookie.evtype == XI_RawMotion) { mark_activity(&z); on_hover(&z); }
                else if (ev.xcookie.evtype == XI_RawKeyPress || ev.xcookie.evtype == XI_RawKeyRelease)
                    { mark_activity(&z); sync_gesture_grab(&z); }
                XFreeEventData(z.dpy, &ev.xcookie);
            } else if (ev.xcookie.extension == z.present_opcode && XGetEventData(z.dpy, &ev.xcookie)) {
                if (ev.xcookie.evtype == PresentIdleNotify)
                    on_present_idle(&z, (XPresentIdleNotifyEvent *)ev.xcookie.data);
                else if (ev.xcookie.evtype == PresentCompleteNotify)
                    on_present_complete(&z, (XPresentCompleteNotifyEvent *)ev.xcookie.data);
                XFreeEventData(z.dpy, &ev.xcookie);
            }
            break;
        }
    }
}
