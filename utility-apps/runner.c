/*
 * zzwm-run — minimal app launcher.
 *
 * A plain X11 client -- zzwm manages it like any other window (parked,
 * centred on the viewport, canvas-scaled). Type to filter $PATH executables
 * by prefix; Tab accepts the top suggestion; Enter launches exactly what is
 * typed (never the suggestion -- otherwise a command whose name is a prefix
 * of another, e.g. `vi` next to `vim`, could not be run at all); Escape exits.
 *
 * If the input looks like a filesystem path (starts with ~ or contains a /),
 * it instead completes real directory entries, so arbitrary executables can
 * be launched by path -- e.g. ~/bin/foo, ./script.sh, /usr/local/bin/thing.
 * Directories complete with a trailing / so you can Tab down into them.
 *
 * `command@directory` runs command with directory as its working directory
 * (e.g. `make@~/src/zzwm`), completing directory entries after the @ the same
 * way. The split only happens when the text after the last @ really is a
 * directory, so an ordinary argument that contains one -- `ssh user@host` --
 * still runs verbatim.
 *
 * Build:  cc -O2 -o zzwm-run runner.c -lX11
 */

#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <regex.h>
#include <sys/stat.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include "../appearance.h"

#define BUF_MAX  256
#define MAXCAND  8
#define BOX_W    480

typedef struct {
    Display *dpy;
    Window   win;
    GC       gc;
    XFontStruct *font;
    unsigned long col_bg, col_fg, col_dim;
    char  buf[BUF_MAX];
    int   len;
    char  **bins;
    int   nbins;
    char  *cands[MAXCAND];
    int   ncand;
    int   cands_owned;    /* cands[] are heap strings to free (path mode) vs bins pointers */
    regex_t path_re;
    int   path_re_ok;
    const char *home;
} App;

// ~ or ~/... -> $HOME/...; anything else is copied through untouched
static void expand_home(App *a, const char *in, char *out, size_t outsz) {
    if (in[0] == '~' && (in[1] == 0 || in[1] == '/'))
        snprintf(out, outsz, "%s%s", a->home, in + 1);
    else
        snprintf(out, outsz, "%s", in);
}

// `command@directory` (see the header): the separator is the *last* @, and only counts as
// one if what follows it really is a directory -- otherwise `ssh user@host` would lose its
// argument. Returns the offset of that @ within buf, or -1. dir_out, when given, receives
// the directory with a leading ~ expanded, ready to chdir() into.
static int run_at(App *a, const char *buf, char *dir_out, size_t dirsz) {
    const char *at = strrchr(buf, '@');
    if (!at || at == buf) return -1;
    char dir[BUF_MAX * 2];
    expand_home(a, at + 1, dir, sizeof dir);
    struct stat st;
    if (dir[0] == 0 || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    if (dir_out) snprintf(dir_out, dirsz, "%s", dir);
    return (int)(at - buf);
}

static int has_bin(App *a, const char *name) {
    for (int i = 0; i < a->nbins; i++)
        if (!strcmp(a->bins[i], name)) return 1;
    return 0;
}

static void build_cache(App *a) {
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    char *p = strdup(path);
    size_t cap = 256;
    a->bins = malloc(cap * sizeof(char *));
    for (char *dir = strtok(p, ":"); dir; dir = strtok(NULL, ":")) {
        DIR *dp = opendir(dir);
        if (!dp) continue;
        struct dirent *de;
        char full[1024];
        while ((de = readdir(dp))) {
            if (de->d_name[0] == '.') continue;
            if (has_bin(a, de->d_name)) continue;
            snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
            if (access(full, X_OK) != 0) continue;
            if (a->nbins == (int)cap) { cap *= 2; a->bins = realloc(a->bins, cap * sizeof(char *)); }
            a->bins[a->nbins++] = strdup(de->d_name);
        }
        closedir(dp);
    }
    free(p);
}

static void free_cands(App *a) {
    if (a->cands_owned)
        for (int i = 0; i < a->ncand; i++) free(a->cands[i]);
    a->cands_owned = 0;
    a->ncand = 0;
}

// input is a path (rather than a bare command) if it starts with ~ or has a /
static int is_path(App *a) {
    if (!a->path_re_ok) return a->buf[0] == '~' || strchr(a->buf, '/') != NULL;
    return regexec(&a->path_re, a->buf, 0, NULL, 0) == 0;
}

static int cand_cmp(const void *x, const void *y) {
    return strcmp(*(const char *const *)x, *(const char *const *)y);
}

// complete filesystem entries: split the path segment into a directory and a partial
// basename, list the directory, and offer matches. Candidates keep the input's
// prefix verbatim (~ and all) so the ghost-text / Tab / Enter paths stay uniform.
// `pre` is text put back in front of every candidate: empty when the whole input is a
// path, `command@` when completing the directory half of a run-at (see run_at()).
static void filter_paths(App *a, const char *buf, const char *pre) {
    const char *slash = strrchr(buf, '/');
    char display[BUF_MAX], partial[BUF_MAX], realdir[BUF_MAX * 2];

    if (!slash && buf[0] == '~') {      // ~ with no / yet
        snprintf(display, sizeof display, "~/");
        snprintf(partial, sizeof partial, "%s", buf + 1);
        snprintf(realdir, sizeof realdir, "%s/", a->home);
    } else if (!slash) {                // bare name, only reachable after an @: complete
        display[0] = 0;                 // against the directory zzwm-run itself was started in
        snprintf(partial, sizeof partial, "%s", buf);
        snprintf(realdir, sizeof realdir, "./");
    } else {
        size_t dl = (size_t)(slash - buf) + 1;          // through the last /
        if (dl >= sizeof display) return;
        memcpy(display, buf, dl); display[dl] = 0;
        snprintf(partial, sizeof partial, "%s", slash + 1);
        if (buf[0] == '~')                              // ~/... -> $HOME/...
            snprintf(realdir, sizeof realdir, "%s%.*s", a->home, (int)(dl - 1), buf + 1);
        else
            snprintf(realdir, sizeof realdir, "%.*s", (int)dl, buf);
    }

    DIR *dp = opendir(realdir);
    if (!dp) return;
    size_t plen = strlen(partial);
    struct dirent *de;
    while ((de = readdir(dp)) && a->ncand < MAXCAND) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (plen == 0 && de->d_name[0] == '.') continue;   // hide dotfiles until a leading .
        if (strncmp(de->d_name, partial, plen)) continue;
        char realfull[BUF_MAX * 3];
        snprintf(realfull, sizeof realfull, "%s%s", realdir, de->d_name);
        struct stat st;
        int isdir = stat(realfull, &st) == 0 && S_ISDIR(st.st_mode);
        char cand[BUF_MAX * 3];
        snprintf(cand, sizeof cand, "%s%s%s%s", pre, display, de->d_name, isdir ? "/" : "");
        a->cands[a->ncand++] = strdup(cand);
    }
    closedir(dp);
    a->cands_owned = 1;
    qsort(a->cands, a->ncand, sizeof a->cands[0], cand_cmp);
}

static void filter(App *a) {
    free_cands(a);
    if (a->len == 0) return;
    // after an @ it is a directory being typed, whatever it looks like -- offer entries
    // even for a bare name, which in command position would have been a $PATH lookup
    const char *at = strrchr(a->buf, '@');
    if (at && at != a->buf) {
        char pre[BUF_MAX];
        snprintf(pre, sizeof pre, "%.*s", (int)(at - a->buf) + 1, a->buf);
        filter_paths(a, at + 1, pre);
        return;
    }
    if (is_path(a)) { filter_paths(a, a->buf, ""); return; }
    for (int i = 0; i < a->nbins && a->ncand < MAXCAND; i++)
        if (!strncmp(a->bins[i], a->buf, a->len))
            a->cands[a->ncand++] = a->bins[i];
}

// single-quote for the shell: ' becomes '\\'', everything else goes through verbatim
static void shquote(const char *in, char *out, size_t outsz) {
    size_t o = 0;
    if (o + 1 < outsz) out[o++] = '\'';
    for (const char *p = in; *p && o + 5 < outsz; p++) {
        if (*p == '\'') { memcpy(out + o, "'\\''", 4); o += 4; }
        else out[o++] = *p;
    }
    if (o + 1 < outsz) out[o++] = '\'';
    out[o < outsz ? o : outsz - 1] = 0;
}

// run the typed line -- as typed, never the suggestion (Tab is for that), so a command that
// is a prefix of another stays runnable. `command@directory` runs command from directory;
// anything else, including an @ that doesn't name one, is passed to the shell unchanged.
static void launch(App *a) {
    char dir[BUF_MAX * 2], cmd[BUF_MAX * 6];
    int at = run_at(a, a->buf, dir, sizeof dir);
    if (at > 0) {
        char what[BUF_MAX], qdir[BUF_MAX * 4];
        snprintf(what, sizeof what, "%.*s", at, a->buf);
        while (at > 0 && what[at - 1] == ' ') what[--at] = 0;   // `make @~/src` reads fine too
        if (what[0] == 0) return;
        shquote(dir, qdir, sizeof qdir);
        snprintf(cmd, sizeof cmd, "cd %s && %s &", qdir, what);
    } else {
        snprintf(cmd, sizeof cmd, "%s &", a->buf);
    }
    system(cmd);
}

static void redraw(App *a) {
    int lh = a->font ? a->font->ascent + a->font->descent + 4 : 18;
    int bh = lh + 12 + (a->ncand ? a->ncand * lh + 8 : 0);
    XResizeWindow(a->dpy, a->win, BOX_W, bh);

    XSetForeground(a->dpy, a->gc, a->col_bg);
    XFillRectangle(a->dpy, a->win, a->gc, 0, 0, BOX_W, bh);

    int tx = 8, ty = lh - 2;
    XSetForeground(a->dpy, a->gc, a->col_fg);
    XDrawString(a->dpy, a->win, a->gc, tx, ty, a->buf, a->len);

    if (a->ncand > 0) {
        int tw = a->font ? XTextWidth(a->font, a->buf, a->len) : 6 * a->len;
        const char *cand = a->cands[0];
        int tail = (int)strlen(cand) - a->len;
        if (tail > 0) {
            XSetForeground(a->dpy, a->gc, a->col_dim);
            XDrawString(a->dpy, a->win, a->gc, tx + tw, ty, cand + a->len, tail);
        }
        for (int i = 0; i < a->ncand; i++) {
            XSetForeground(a->dpy, a->gc, i == 0 ? a->col_fg : a->col_dim);
            XDrawString(a->dpy, a->win, a->gc, tx, ty + lh * (i + 1) + 8,
                        a->cands[i], (int)strlen(a->cands[i]));
        }
    }
    XFlush(a->dpy);
}

int main(void) {
    App a = {0};
    a.dpy = XOpenDisplay(NULL);
    if (!a.dpy) { fputs("zzwm-run: no display\n", stderr); return 1; }
    int scr = DefaultScreen(a.dpy);
    Window root = RootWindow(a.dpy, scr);
    Colormap cmap = DefaultColormap(a.dpy, scr);

    a.col_bg  = alloc_color(a.dpy, cmap, BG_R, BG_G, BG_B);
    a.col_fg  = alloc_color(a.dpy, cmap, FG_R, FG_G, FG_B);
    a.col_dim = alloc_color(a.dpy, cmap, DIM_R, DIM_G, DIM_B);

    XSetWindowAttributes wa = { .background_pixel = a.col_bg,
                                 .event_mask = KeyPressMask | ExposureMask };
    a.win = XCreateWindow(a.dpy, root, 0, 0, BOX_W, 40, 0, DefaultDepth(a.dpy, scr),
                           InputOutput, DefaultVisual(a.dpy, scr),
                           CWBackPixel | CWEventMask, &wa);
    XStoreName(a.dpy, a.win, "zzwm-run");

    a.gc = XCreateGC(a.dpy, a.win, 0, NULL);
    a.font = XLoadQueryFont(a.dpy, FONT_NAME);
    if (a.font) XSetFont(a.dpy, a.gc, a.font->fid);

    a.home = getenv("HOME");
    if (!a.home) a.home = "";
    a.path_re_ok = regcomp(&a.path_re, "^~|/", REG_EXTENDED | REG_NOSUB) == 0;

    build_cache(&a);
    XMapWindow(a.dpy, a.win);
    redraw(&a);

    XEvent ev;
    for (;;) {
        XNextEvent(a.dpy, &ev);
        if (ev.type == Expose) { redraw(&a); continue; }
        if (ev.type != KeyPress) continue;

        char buf[8];
        KeySym ks;
        XLookupString(&ev.xkey, buf, sizeof buf, &ks, NULL);

        if (ks == XK_Escape) break;
        if (ks == XK_Return) {
            if (a.len > 0) launch(&a);
            break;
        }
        if (ks == XK_BackSpace) {
            if (a.len > 0) a.buf[--a.len] = 0;
            filter(&a); redraw(&a); continue;
        }
        if (ks == XK_Tab && a.ncand > 0) {
            snprintf(a.buf, sizeof a.buf, "%s", a.cands[0]);
            a.len = (int)strlen(a.buf);
            filter(&a); redraw(&a); continue;
        }
        if (buf[0] >= 32 && buf[0] < 127 && a.len < BUF_MAX - 1) {
            a.buf[a.len++] = buf[0];
            a.buf[a.len] = 0;
            filter(&a); redraw(&a);
        }
    }
    XCloseDisplay(a.dpy);
    return 0;
}
