/* ZZWM configuration. #included into an array initializer (for bindings),
 * not compiled standalone -- but #define lines work fine anywhere in it.
 */

/* Window named this (via XStoreName/WM_NAME) is anchored at the canvas
 * origin instead of the viewport, and can't be closed or moved. Default
 * matches zzwm-bar (utility-apps/statusbar.c). */
#define ANCHOR_NAME "zzwm-bar"

/* Keybindings: BIND(modifier, keysym, action, arg). modifier is an X11 mask
 * (Mod4Mask = Super, Mod1Mask = Alt, ShiftMask, ControlMask, ...); OR several
 * together (e.g. Mod4Mask|Mod1Mask) to require holding multiple keys at
 * once. keysym from <X11/keysym.h>; action is ACT_SPAWN (run arg as a shell
 * command), ACT_CLOSE (close the focused window, arg ignored), ACT_RESTART
 * (re-exec zzwm in place, arg ignored -- picks up a rebuilt binary/config
 * without closing any windows; see "Hot restart" in the README), or one of
 * the view/size actions (all ignore arg): ACT_VIEW_FOCUSED (centre and fit
 * the viewport on the focused window), ACT_VIEW_ALL (fit every window on
 * screen at once), ACT_ZOOM_FULL (jump back to native scale), ACT_GROW /
 * ACT_SHRINK (step the focused window one screen/2^n size detent bigger or
 * smaller, keeping its top-left corner). Below are some example bindings --
 * edit, add, or remove as you like.
 *   Super+Return        spawn xterm
 *   Super+Space         spawn zzwm-run (app launcher, included in utility-apps/)
 *   Super+H             spawn zzwm-help (keybinding reference, included in utility-apps/)
 *   Super+Q             close focused window
 *   Super+Shift+R       restart zzwm in place, keeping all windows
 *   Super+F             centre + fit the view on the focused window
 *   Super+A             fit all windows on screen
 *   Super+0             back to native scale (zoom 1.0)
 *   Super+= / Super+-   grow / shrink the focused window by one detent
 *   Super+Alt+L         logout (multi-key bind example)
*/
BIND(Mod4Mask, XK_Return, ACT_SPAWN, "xterm &")
BIND(Mod4Mask, XK_space,  ACT_SPAWN, "zzwm-run &")
BIND(Mod4Mask, XK_h,      ACT_SPAWN, "zzwm-help &")
BIND(Mod4Mask, XK_q,      ACT_CLOSE, NULL)
BIND(Mod4Mask|ShiftMask, XK_r, ACT_RESTART, NULL)
BIND(Mod4Mask, XK_f,      ACT_VIEW_FOCUSED, NULL)
BIND(Mod4Mask, XK_a,      ACT_VIEW_ALL,     NULL)
BIND(Mod4Mask, XK_0,      ACT_ZOOM_FULL,    NULL)
BIND(Mod4Mask, XK_equal,  ACT_GROW,         NULL)
BIND(Mod4Mask, XK_minus,  ACT_SHRINK,       NULL)
BIND(Mod4Mask|Mod1Mask, XK_l, ACT_SPAWN, "pkill -x zzwm &")

/* Zoom limits and step. ZOOM_MIN/ZOOM_MAX are the furthest out and furthest
 * in Super+scroll will go, as a scale factor: 1.0 is native size, 0.05 is
 * 1/20th (a wide view of the canvas). ZOOM_MAX defaults to 1.0 -- windows
 * are sharpest at native scale and magnifying past it just interpolates --
 * but raise it if you want to zoom in past full size. ZOOM_SPEED is the
 * factor one scroll click multiplies the zoom by, so bigger means coarser
 * steps -- 1.1 takes ~7 clicks to halve. Setting ZOOM_MIN and ZOOM_MAX both
 * to 1.0 pins the canvas at native scale. */
#define ZOOM_MIN   0.05
#define ZOOM_MAX   1.0
#define ZOOM_SPEED 1.1

/* Edge snapping during Super-drag move/resize: an edge within SNAP_DIST
 * canvas units (zoom-independent, like window width/height) of another
 * window's edge locks onto it, leaving SNAP_GAP units between them when
 * snapped side-by-side. SNAP_ENABLED 0 disables it. */
#define SNAP_ENABLED 1
#define SNAP_DIST    12
#define SNAP_GAP     10

/* Size detents during a Super+right-drag resize: a width or height within
 * SIZE_DETENT_DIST canvas units of the screen divided by a power of two
 * (full, 1/2, 1/4, ... down to SIZE_DETENT_LEVELS steps) locks onto it, so
 * windows land on sizes that tile the monitor without measuring. An axis
 * that snapped to another window's edge (SNAP_* above) keeps that snap
 * instead. SIZE_DETENT_ENABLED 0 disables detents entirely. */
#define SIZE_DETENT_ENABLED 1
#define SIZE_DETENT_DIST    16
#define SIZE_DETENT_LEVELS  5

/* How much air ACT_VIEW_FOCUSED/ACT_VIEW_ALL leave around what they fit:
 * 1.0 is edge to edge, 1.06 leaves a 6% margin. Default 1.0, so a window
 * that is exactly screen-sized fills the screen rather than sitting a few
 * percent short of it; raise it if you prefer a little air. */
#define VIEW_MARGIN 1.0

/* Idle locking: after IDLE_LOCK_TIMEOUT seconds with no keyboard/mouse input,
 * IDLE_LOCK_CMD is run once. IDLE_LOCK_TIMEOUT 0 disables idle locking.
 * IDLE_LOCK_CMD is a shell command -- like the spawn bindings above, end it
 * with & so it backgrounds instead of blocking the WM (e.g. slock, i3lock,
 * xtrlock, or a custom script). */
#define IDLE_LOCK_TIMEOUT 300
#define IDLE_LOCK_CMD     "dm-tool lock"

/* zzwm-bar (utility-apps/statusbar.c). BAR_CMD is a shell command; each
 * line of its output becomes one centred line in the bar, re-run every
 * BAR_CMD_INTERVAL seconds. */
#define BAR_CMD          "date '+%Y-%m-%d  %H:%M:%S'; echo 'Super+H for help'"
#define BAR_CMD_INTERVAL 1
