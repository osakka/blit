/* blit-compositor: Blit's Wayland compositor for programs (ADR 0228,
   phase 1, milestones A, B and C), and the X window manager of the
   Xwayland it runs for X programs (phase 2, milestones A and C: the X
   section).

     blit-compositor [--display name] [--log path]

   One per desktop session, started by the desktop with the
   BLIT_FRAME_SOCKET/BLIT_FRAME_TOKEN of the frame channel it serves. It
   connects there as a version 5 producer (blit_compositor_wire.h), listens
   on $XDG_RUNTIME_DIR/<name> (--display's, else blit-<n>, the first free n)
   and says that name with `WINDOW display <name> <x-display>`; the desktop
   puts them in its programs' environment as WAYLAND_DISPLAY and DISPLAY
   (the X display `:<n>` of its Xwayland, `-` when X is off).

   Its programs survive a desktop restart (the restart section): when the
   channel closes, the compositor keeps every client and window, reconnects
   to the same socket and token with backoff for a bounded time, and
   announces every window again to the desktop that answers.

   It composites nothing. Each xdg_toplevel and each xdg_popup is one
   picture by descriptor whose id is a WINDOW id (docs/api.md, "Program
   windows"): the compositor tells the desktop about the window and its
   hints, the desktop answers `WINDOW size`, and the compositor configures
   the client at exactly that size. A committed wl_shm buffer becomes one
   FRM1 frame of that picture, copied, and is released at once; a dmabuf
   one becomes one FRM3 of its own planes, released at Blit's
   `FRAME release` (the dmabuf section). Frame callbacks and presentation
   feedback follow when Blit has taken the frame, at most once per output
   refresh (the frame pacing section). Input comes straight from Blit to the compositor's
   input socket as lines and becomes wl_seat events (the input section).

   Globals: wl_compositor, wl_subcompositor (each subsurface a picture of
   its own, `WINDOW sub`: the subsurface section), wl_shm (ARGB8888, XRGB8888, libwayland's own),
   wl_output (one global per display of the desktop's layout, `WINDOW
   layout`, named and placed as the desktop has them -- without a layout,
   one per display mode the desktop names with `WINDOW output`: the
   outputs section; a window is on the primary display, or the first
   output, until the desktop says, and its surface enters and leaves them
   as the desktop moves it), zxdg_output_manager_v1 (each display's place
   and name, which Xwayland's RandR layout is made of),
   xdg_wm_base, zxdg_decoration_manager_v1 (server-side: the desktop draws
   frames; a client that insists on its own gets `WINDOW decor <id>
   client`), wl_seat (keyboard with Blit's xkb keymap, pointer),
   zwp_linux_dmabuf_v1 (only for a peer that imports: dmabuf=1),
   wp_presentation, zwp_relative_pointer_manager_v1 and
   zwp_pointer_constraints_v1 (asked of the desktop, `WINDOW lock`),
   xdg_activation_v1 (`WINDOW activate`: the activation section). Each
   is offered at the version the task names or the one the build host's
   protocol XML carries, whichever is lower (BC_VERSION).

   Against a peer that answers the hello without window=1 (Blit itself) it
   keeps running, shows nothing and says so in its log: no WINDOW line, no
   frame, and so no configure, which waits for the desktop's size.

   Built with tools/build-tcc.sh compositor, linked against
   libwayland-server.so.0, libxkbcommon.so.0 and libxcb.so.1 with its
   composite, xfixes, res and randr extensions. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/dma-buf.h>
#include <xkbcommon/xkbcommon.h>
#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/xfixes.h>
#include <xcb/res.h>
#include <xcb/randr.h>

#include <wayland-server.h>
#include <wayland-server-protocol.h>

#include "xdg-shell-server-protocol.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "linux-dmabuf-unstable-v1-server-protocol.h"
#include "presentation-time-server-protocol.h"
#include "relative-pointer-unstable-v1-server-protocol.h"
#include "pointer-constraints-unstable-v1-server-protocol.h"
#include "primary-selection-unstable-v1-server-protocol.h"
#include "cursor-shape-v1-server-protocol.h"
#include "appmenu-server-protocol.h"
#include "xwayland-shell-v1-server-protocol.h"
#include "xdg-activation-v1-server-protocol.h"
#include "xdg-output-unstable-v1-server-protocol.h"
#include "text-input-unstable-v3-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "fractional-scale-v1-server-protocol.h"
#include "idle-inhibit-unstable-v1-server-protocol.h"
#include "ime.h"
#include "blit_ime_root.h"
#include "blit_compositor_wire.h"
#include "blit_pointer_names.h"
#include "blit_crash.h"
#include "blit_token.h"

#ifndef BLIT_BUILD_VERSION
#define BLIT_BUILD_VERSION "dev"
#endif

/* The version offered: the one ADR 0228 names, bounded by the generated
   interface (the build host's XML). */
#define BC_VERSION(want, iface) ((want) < (iface).version ? (want) : (iface).version)
#define BC_SOCKETS 32
#define BC_TOKENS 16
/* The displays one layout names, at most. */
#define BC_DISPLAYS 16
/* The largest wl_surface buffer scale taken (security review SR-15): four
   times the largest Blit asks for (400%, ADR 0242); above it, a protocol
   error. */
#define BC_BUFFER_SCALE_MAX 16
/* A display gone: its wl_output global is removed at once and destroyed
   this long after, so a client binding it meanwhile is no error (as
   wlroots' wlr_global_destroy_safe). */
#define BC_OUTPUT_LINGER_MS 5000

enum { BC_ROLE_NONE = 0, BC_ROLE_XDG, BC_ROLE_SUBSURFACE, BC_ROLE_XWAYLAND };
enum { BC_LINK_UP = 0, BC_LINK_DOWN };

struct bc_server;
struct bc_xdg;
struct bc_constraint;
struct bc_xwin;

/* A wl_output global (the outputs section). With the desktop's layout
   (`WINDOW layout`), one per display: its name, its place and its mode.
   Without one, as before the layout: one per display mode the desktop has
   named with `WINDOW output` (the line carries the mode, not the display,
   so two displays with one mode are one output), each at 0,0; an output
   no window is on is given the next new mode, so globals never come and
   go. */
struct bc_output {
    struct wl_list link;              /* bc_server.outputs, or .outputs_gone once removed */
    struct wl_global *global;
    struct wl_list resources;         /* wl_output resources */
    struct wl_list xdg_resources;     /* zxdg_output_v1 resources */
    int32_t x, y;                     /* its place in the desktop's layout; 0,0 without one */
    int32_t width, height;
    uint32_t refresh_mhz;             /* 0: unknown (a layout's display may say so) */
    uint32_t scale_pct;               /* its program scale, 100-400 (ADR 0242); 100 without a layout */
    int windows;                      /* windows on it */
    int number;                       /* without a layout: BLIT-<number>, from 1 */
    char name[BC_NAME_BYTES + 1];     /* wl_output's and xdg_output's name, so X's */
    int laid;                         /* a display of the desktop's layout */
    int named;                        /* named by the set being applied */
    int follow;                       /* moved or resized by it: its X windows follow */
    int32_t from_x, from_y;           /* its place before that */
    struct wl_event_source *destroy;  /* removed: its global destroyed after BC_OUTPUT_LINGER_MS */
};

/* One display of a layout the desktop is sending (`WINDOW layout`). */
struct bc_display {
    char name[BC_NAME_BYTES + 1];
    int32_t x, y, width, height;
    uint32_t refresh_mhz;
    uint32_t scale_pct;
};

/* A wl_region: its add and subtract rectangles in order. A point is in it
   when the last rectangle holding it was added. */
struct bc_rect_op {
    int32_t x, y, w, h;
    int add;
};

struct bc_region {
    struct bc_rect_op *ops;
    int count;
};

struct bc_surface {
    struct wl_resource *resource;
    struct bc_server *server;
    int role;
    struct bc_xdg *xdg;               /* while it has an xdg_surface */
    struct bc_xdg *sub;               /* while it is a subsurface (its picture) */
    /* Its subsurfaces, bottom to top, with `self` among them where this
       surface's own picture is (the subsurface section). */
    struct wl_list subs;
    struct wl_list self;
    /* The input region, applied at commit: all of the surface when `input_all`. */
    struct bc_region input, pending_input;
    int input_all, pending_input_all, pending_input_set;
    /* pending state, applied at commit */
    struct wl_resource *pending_buffer;
    int pending_attach;               /* attach seen since the last commit */
    struct wl_listener pending_buffer_destroy;
    struct wl_list pending_frames;    /* wl_callback resources */
    struct wl_list frames;            /* committed, waiting for Blit to take the frame */
    struct wl_list due;               /* taken, waiting for the output's next refresh */
    struct wl_list pending_feedback;  /* wp_presentation_feedback resources */
    struct wl_list feedback;          /* committed, waiting for Blit to take the frame */
    struct wl_event_source *pace;     /* the refresh timer for `due` */
    uint64_t last_done_us;            /* when frame callbacks were last answered */
    /* wl_surface.set_buffer_scale, pending and committed (1 unset), at
       most BC_BUFFER_SCALE_MAX. */
    int32_t pending_scale, scale;
    /* ADR 0242: its wp_fractional_scale_v1 (NULL none), and the scale in
       120ths its preferred_buffer_scale and its preferred_scale last said
       (0 nothing yet). */
    struct wl_resource *frac;
    uint32_t told_n, frac_n;
    /* wp_viewport (0.3.115): pending and committed; a source width of -1
       and a destination width of -1 are unset. */
    struct wl_resource *viewport;
    wl_fixed_t vp_pending_src[4], vp_src[4];
    int32_t vp_pending_dst[2], vp_dst[2];
    /* Gitea #159: its buffer as shown, from the buffer's size, its scale and
       its viewport, worked out when it is applied -- the buffer rectangle
       view[0..3] (buffer pixels) shown at view[4] x view[5] (surface
       pixels); view_on when that is not simply the buffer at its pixels.
       buf_w, buf_h: its newest buffer's size. */
    int32_t buf_w, buf_h;
    int32_t view[6];
    int view_on;
    int dragicon;                     /* the icon of the program's drag out (s->dragout.icon) */
    int32_t pending_ox, pending_oy;   /* attach's dx, dy and offset's, applied at commit */
    int cursor_logged;                /* a cursor image from it was noted once */
    /* The global menu (org_kde_kwin_appmenu): where the program serves its
       menus over D-Bus, "" none. */
    struct wl_resource *appmenu;
    char appmenu_service[256], appmenu_path[256];
    struct bc_constraint *constraint; /* its pointer lock or confinement, one at most */
    /* An Xwayland surface (the X section): xwayland_surface_v1's serial,
       pending and then committed (0 none), and its newest buffer, held
       until the surface is matched to its X window; `xwl_matched` once it
       is (shown, or of a window Blit does not show). */
    struct wl_resource *xwl;
    struct wl_list xwl_link;          /* bc_x.surfaces */
    uint64_t xwl_serial, xwl_pending;
    int xwl_matched;
    struct wl_resource *xwl_held;
    struct wl_listener xwl_held_destroy;
    uint64_t commit_us;               /* when its newest commit came */
};

struct bc_positioner {
    int32_t width, height;
    int32_t ax, ay, aw, ah;
    uint32_t anchor, gravity;
    int32_t dx, dy;
};

/* One picture: a window of one of two kinds -- an xdg toplevel, or an X
   toplevel (`xwin`, the X section) -- or an xdg popup, or a subsurface.
   A toplevel of either kind is announced, framed, routed and announced
   again by the same code (window_is_toplevel); what only a kind can do
   goes through window_configure, window_close and the keyboard's focus. */
struct bc_wm;

struct bc_xdg {
    /* A toplevel's own input socket, <display>-input-<id> (the input
       section): -1 until it is announced, closed when it goes. */
    int input_fd;
    struct wl_event_source *input_source;
    char input_path[108];
    struct wl_resource *resource;     /* xdg_surface */
    struct bc_server *server;
    struct bc_surface *surface;       /* NULL once the wl_surface is gone */
    struct wl_resource *toplevel;
    struct wl_resource *popup;
    struct wl_resource *decoration;
    struct wl_list link;              /* bc_server.windows */
    uint32_t id;                      /* picture id, 0 until announced */
    int initial;                      /* the initial commit was seen */
    int acked;                        /* a configure was acknowledged */
    int configured;                   /* a configure was sent */
    int mapped;                       /* a buffer is committed */
    int hidden;                       /* unmapped by its client (WINDOW hide) */
    uint32_t serial;
    /* window geometry, double-buffered */
    int32_t gx, gy, gw, gh, pgx, pgy, pgw, pgh;
    int pending_geometry;
    /* toplevel */
    struct bc_xdg *parent;
    char title[BC_TEXT_BYTES + 1], appid[BC_TEXT_BYTES + 1];
    char cursor[24];                  /* the pointer shape its program asked for, "" none yet */
    char cursor_sent[24];             /* the shape last sent (WINDOW cursor): `wait` while busy */
    int busy_sent;                    /* `WINDOW busy <id> on` said (ADR 0235) */
    int inhibit_sent;                 /* `WINDOW inhibit <id> on` said (#171) */
    struct bc_wm *wm;                 /* the xdg_wm_base it was made from: the one pinged, NULL once gone */
    int32_t min_w, min_h, max_w, max_h;           /* committed */
    int32_t pmin_w, pmin_h, pmax_w, pmax_h;       /* pending */
    int limits_sent;
    int fullscreen;                   /* the client's own request */
    int maximize;                     /* the client's own request */
    int minimize;                     /* asked before WINDOW new */
    /* `WINDOW activate` (window_ask_activate): the reason of an ask made
       before WINDOW new (said with it), and the time of the last one said,
       for the quiet period after it (BC_ASK_QUIET_MS). */
    const char *ask_reason;
    uint32_t asked_ms;
    int asked, ask_hushed;
    uint32_t decor_mode;              /* 0 none (client draws), else zxdg mode */
    int decor_dropped;                /* the decoration object went: the
                                         client draws from its next commit */
    int32_t size_w, size_h;
    int size_fullscreen, size_maximized, size_activated, size_minimized;
    uint32_t fullscreen_ms;           /* when its full screen was last asked of the desktop */
    int size_told;                    /* a WINDOW size has come for it (an unchanged one is skipped) */
    unsigned size_tiled;              /* BC_TILED_* */
    struct bc_output *output;         /* the display it is on */
    uint64_t last_copy;               /* the sequence of its newest FRM1 */
    BcCopy kept;                      /* its newest frame when it is a copy (fd -1
                                         none): sent again on a new channel */
    int replay;                       /* the re-announce pass: 1 announced, 2 its
                                         parent still to say (WINDOW parent) */
    /* ADR 0242: a Wayland top-level's program scale in 120ths, its tree's
       (popups, subsurfaces, drag icon), as applied: every line of the tree
       in pixels, and its input, are converted with it. Fixed when it is
       announced (its display's, 120 with none); 0 until then, and for X
       windows, which are always 120. A display of another scale (a new
       layout, `WINDOW output`) changes `conf_n` at once -- the scale its
       tree is told and its configures are at -- and `scale_n` only at the
       commit after the program acknowledges a configure at the new scale:
       its frames and its lines always agree. While a change waits
       (`scale_wait`), `scale_serial` is the first configure at `conf_n`
       and `prev_serial` the first at `prev_n` (0 none), the change before
       it not yet acknowledged; an acknowledgement sets `scale_next`, the
       scale of the configure it acknowledges, applied at the next commit.
       `scale_resay`: that commit says its limits and geometry again in the
       new units. */
    uint32_t scale_n, conf_n, prev_n, scale_next;
    uint32_t scale_serial, prev_serial;
    int scale_wait, scale_resay;
    int32_t shown_w, shown_h;         /* its size in its surface pixels: its buffer's,
                                         or its viewport's, its scale's (#159) */
    /* The `WINDOW view` the desktop has for it (Gitea #159). */
    int view_said;
    int32_t view_sent[6];
    /* popup */
    struct bc_positioner positioner;
    int32_t px, py;                   /* relative to the parent's geometry */
    /* subsurface (the subsurface section): its picture, `WINDOW sub` */
    struct wl_resource *subsurface;
    struct bc_surface *sub_parent;    /* NULL once the parent surface is gone */
    struct wl_list sub_link;          /* in sub_parent->subs */
    int32_t sx, sy, psx, psy;         /* position in the parent: committed, pending */
    int sub_moved;                    /* a position waits for the parent's commit */
    int sync;                         /* wl_subsurface's synchronized mode */
    int sub_shown;                    /* its WINDOW sub line describes it now */
    int32_t sent_x, sent_y, sent_w, sent_h;
    int sent_above, sent_index;
    /* synchronized mode's cached state, applied at the parent's commit */
    struct wl_resource *cached_buffer;
    int cached_attach, cached;
    struct wl_listener cached_buffer_destroy;
    struct wl_list cached_frames, cached_feedback;
    /* An X window (the X section): its X window; NULL for every other kind.
       `xpopup`: an override-redirect one, shown as a popup of `parent`
       at px, py. */
    struct bc_xwin *xwin;
    int xpopup;
    int grabbed;                      /* xdg_popup.grab: the keyboard is the topmost grabbing popup's */
};

/* Xwayland and its window manager (the X section). The atoms the window
   manager names, in bc_atom_names' order. */
enum {
    BC_ATOM_WL_SURFACE_SERIAL, BC_ATOM_WL_SURFACE_ID, BC_ATOM_WM_PROTOCOLS,
    BC_ATOM_WM_DELETE_WINDOW, BC_ATOM_WM_TAKE_FOCUS, BC_ATOM_WM_STATE, BC_ATOM_WM_CHANGE_STATE,
    BC_ATOM_UTF8_STRING, BC_ATOM_NET_WM_NAME, BC_ATOM_NET_SUPPORTING_WM_CHECK,
    BC_ATOM_NET_SUPPORTED, BC_ATOM_NET_ACTIVE_WINDOW, BC_ATOM_NET_WM_STATE,
    BC_ATOM_NET_WM_STATE_FULLSCREEN, BC_ATOM_NET_WM_STATE_MAXIMIZED_VERT,
    BC_ATOM_NET_WM_STATE_MAXIMIZED_HORZ, BC_ATOM_NET_WM_MOVERESIZE, BC_ATOM_NET_WM_WINDOW_TYPE,
    BC_ATOM_WM_NORMAL_HINTS, BC_ATOM_MOTIF_WM_HINTS, BC_ATOM_WM_S0, BC_ATOM_NET_WM_CM_S0,
    BC_ATOM_NET_WM_STATE_FOCUSED, BC_ATOM_NET_WM_STATE_HIDDEN,
    /* the selections (milestone D) */
    BC_ATOM_CLIPBOARD, BC_ATOM_TARGETS, BC_ATOM_TIMESTAMP, BC_ATOM_INCR, BC_ATOM_TEXT, BC_ATOM_TEXT_UTF8,
    BC_ATOM_SECRET, BC_ATOM_BLIT_SELECTION,
    /* drops onto X programs (XDND, 0.3.117) */
    BC_ATOM_XDND_AWARE, BC_ATOM_XDND_PROXY, BC_ATOM_XDND_ENTER, BC_ATOM_XDND_POSITION, BC_ATOM_XDND_STATUS,
    BC_ATOM_XDND_LEAVE, BC_ATOM_XDND_DROP, BC_ATOM_XDND_FINISHED, BC_ATOM_XDND_SELECTION,
    BC_ATOM_XDND_TYPE_LIST, BC_ATOM_XDND_ACTION_COPY, BC_ATOM_BLIT_XDND_TIME,
    BC_ATOM_XDND_ACTION_MOVE, BC_ATOM_NET_WM_WINDOW_TYPE_DND,
    BC_ATOMS
};

struct bc_x {
    int on;                           /* X programs are served: the display is ours */
    int stopping;                     /* the compositor is ending: no restart */
    char path[256];                   /* the Xwayland program */
    char display[16];                 /* ":<number>", "-" when X is off */
    int number;                       /* the display's number, -1 none */
    int listen_fd[2];                 /* @/tmp/.X11-unix/X<n> and /tmp/.X11-unix/X<n> */
    pid_t pid;                        /* Xwayland, 0 none */
    struct wl_client *client;         /* its Wayland connection, the one it was given */
    struct wl_listener client_gone;
    int wm_fd;                        /* our end of -wm, until the window manager takes it */
    int ready_fd;                     /* -displayfd: a line when it is ready */
    struct wl_event_source *ready_source, *restart, *child;
    uint64_t started_us;
    int quick_deaths;                 /* deaths in a row within BC_X_QUICK_US of a start */
    struct wl_global *shell;          /* xwayland_shell_v1, for that client only */
    struct wl_list surfaces;          /* bc_surface with an xwayland_surface_v1 role */
    /* the window manager, on the -wm connection */
    xcb_connection_t *conn;
    struct wl_event_source *wm_source;
    xcb_screen_t *screen;
    xcb_window_t wm_window;
    xcb_atom_t atoms[BC_ATOMS];
    int xres;                         /* X-Resource 1.2: a window's client pid */
    struct wl_list windows;           /* bc_xwin: the root's children */
    xcb_window_t focus;               /* the window given X focus, XCB_WINDOW_NONE none */
    /* X's focus kept on `focus` (x_focus_in): the sequence of the window
       manager's newest SetInputFocus (a focus event from before it is
       superseded by it), and the putting back of a focus a program took,
       at most one per BC_X_RESTORE_MS (the rest by `restore`, a timer). */
    unsigned focus_seq;
    uint32_t restored_ms;
    uint32_t focus_log_ms[2];         /* x_focus_log_due: the last line of each kind */
    int focus_logged[2];
    unsigned focus_hushed[2];
    int restored, restore_due;
    struct wl_event_source *restore;
    uint32_t stack_seq;               /* the newest stacking count (bc_xwin.stack) */
    int32_t root_w, root_h;           /* the root's size: X's pointer is confined to it */
    /* RandR 1.3 (its primary output): its first event, 0 none; the
       desktop's primary not yet an X output, said once. */
    int randr;
    uint8_t randr_first;
    int primary_waiting_said;
    /* X's cursor (XFixes): the name of the cursor X shows, as `WINDOW
       cursor` says it ("" none known), whether Xwayland's last
       wl_pointer.set_cursor showed one, and the names of cursor atoms. */
    uint8_t xfixes_event;             /* XFixes' first event, 0: no cursor names */
    char cursor[24];
    int cursor_shown;
    struct { xcb_atom_t atom; char name[24]; } cursor_names[16];
    unsigned cursor_next;
    unsigned logged;                  /* BC_X_LOGGED_*: a later milestone's request, noted once */
    /* The selections (milestone D, the X selections section): XFixes'
       first event (0: none, no selections), the window that owns
       CLIPBOARD and PRIMARY for the clipboard's other owners, each
       selection's X state, and the transfers going. */
    uint8_t xfixes_first;
    xcb_window_t sel_window;
    xcb_window_t dnd_window;          /* the source of drops onto X windows (XDND), its own */
    /* An X program's drag out (0.3.121): the compositor its XDND target,
       through a drop window over the whole root while a button is down. */
    struct {
        xcb_window_t proxy;           /* XdndAware, override-redirect, the root's size; 0 none */
        int armed;                    /* mapped: an X program owns XdndSelection with a button down */
        struct bc_xdg *from;          /* the window it started on */
        xcb_window_t source;          /* its XdndEnter's source window */
        uint32_t version;
        xcb_atom_t types[BC_CLIP_TYPES];
        int ntypes;
        int announced;                /* `CLIP dragout` said: s->dragout holds it */
        int ended;                    /* the desktop's dragend given: waiting for its drop or leave */
        int32_t x, y;                 /* its last XdndPosition, the root's pixels */
        xcb_atom_t action;            /* the action given at the end (copy, move, none) */
        struct bc_source *src;        /* the reads' source: XdndSelection at its position's time */
        struct wl_event_source *timer;
    } xdrag;
    struct bc_xsel {
        xcb_window_t owner;           /* X's owner as XFixes last said, None none */
        xcb_timestamp_t owner_time;   /* its selection time */
        unsigned claims;              /* the window manager's SetSelectionOwner not yet seen */
        uint32_t asked;               /* the TARGETS transfer whose answer counts (its serial), 0 none */
        uint32_t ignored, refused;    /* the X client last not honoured, as owner and reader (logged once) */
    } xsel[2];
    struct wl_list xfers;             /* bc_xfer */
    uint32_t xfer_serial;
};

/* The clipboard (ADR 0229): a program's selection source -- a Wayland
   program's wl_data_source or zwp_primary_selection_source_v1, or an X
   program's selection (`x`, the X section: no resource; each type the X
   target it is converted from, the owner's window and the time it took
   the selection). */
struct bc_source {
    struct wl_resource *resource;
    struct bc_server *server;
    int primary;                      /* the primary selection, else the clipboard */
    char *types[BC_CLIP_TYPES];
    int ntypes;
    int x;
    xcb_atom_t xtargets[BC_CLIP_TYPES];
    xcb_window_t xowner;
    xcb_timestamp_t xtime;
    uint32_t dnd_actions;             /* wl_data_source.set_actions: what its drag allows */
    int dragging;                     /* the source of the program's drag out (s->dragout) */
};

/* One selection, the clipboard's or the primary: a program's source, or the
   desktop's offer `desk_seq` in `desk_types`; never the bytes. */
struct bc_selection {
    struct bc_source *source;
    uint32_t source_seq;              /* the source's offer to the desktop */
    uint32_t desk_seq;                /* 0: the desktop offers nothing */
    int desk_text, desk_secret;
    uint32_t generation;              /* bumped at every change: offers made before are stale */
};

/* A wl_data_offer or zwp_primary_selection_offer_v1 made to a program:
   a selection's, or a drop's (`drop` its seq). */
struct bc_offer {
    struct bc_server *server;
    int primary;
    uint32_t generation;
    uint32_t drop;
};

/* A file drop from the desktop onto a program's window (ADR 0229, 0.3.114):
   `CLIP drop <seq> <window> <x> <y> <types>` makes an offer of those types
   on the window's client's data devices and enters its surface there; the
   program's accept (and, from version 3, a copy among its actions) lets it
   drop, its receive is the desktop's `CLIP read <seq> <type>`, and the end
   is said `CLIP dropped <seq> taken|refused`. One at a time. */
#define BC_DROP_DEVICES 4
#define BC_DROP_ACCEPT_MS 1000   /* the program's answer to the enter */
#define BC_DROP_MOTION_MS 150    /* the pointer "moves" at the drop point this often meanwhile */
#define BC_DROP_FINISH_MS 5000   /* its reading after the drop */
struct bc_drop {
    uint32_t seq;                     /* 0: no drop */
    uint32_t window;
    struct wl_client *client;
    struct wl_resource *devices[BC_DROP_DEVICES], *offers[BC_DROP_DEVICES];
    int ndevices;
    char types[BC_TEXT_BYTES + 1];
    int accepted, copy, dropped, received;
    int32_t x, y;                     /* the drop point, the window's own pixels */
    uint32_t began_ms;                /* when it entered */
    int left;                         /* the drag's end (leave) said after the drop */
    /* Hovering (`CLIP drag`, 0.3.118): the desktop's drag is over the
       window, not let go; the program's answer said as `CLIP hover`. */
    int hover;
    int out;                          /* the seq is `o<n>`: a program's drag out, its reads its source's */
    int hover_said;                   /* -1 nothing yet, 0 none, 1 copy */
    int xpending;                     /* X: a newer point waits for the last XdndStatus */
    struct wl_event_source *hover_idle;   /* the answer said once its requests are all in */
    struct wl_event_source *timer;
    /* An X program's window (XDND, 0.3.117): its top-level, where its
       messages go (itself or its XdndProxy), the version both speak, and
       the drop's server time (the selection's, the position's, the drop's). */
    int xstate;                       /* BC_XDND_*; 0: a Wayland program's drop, or none */
    uint32_t xwin, xto;               /* xcb_window_t */
    uint32_t xversion, xtime;
    int xwaiting;                     /* a position sent, its XdndStatus not back */
    int xrelay;                       /* an X program's drag onto an X window: relayed, its own XdndSelection */
    uint32_t xtypes[8];               /* the types as atoms, XdndTypeList */
    int nxtypes;
};
enum { BC_XDND_NONE, BC_XDND_TIME, BC_XDND_ENTERED, BC_XDND_DROPPED };

/* A drop read relayed through the compositor: the desktop writes into
   `from`, the compositor into the program's pipe `to`, so it knows when what
   the program asked for is all there (see drop_relay_done). */
#define BC_DROP_RELAYS 8
#define BC_DROP_RELAY_MAX (4 * 1024 * 1024)
struct bc_relay {
    struct bc_server *server;
    uint32_t seq;                     /* 0: free */
    int from, to;
    struct wl_event_source *source;
    char *buf;
    size_t len, off;
};

struct bc_server {
    struct wl_display *display;
    struct wl_event_loop *loop;
    struct wl_event_source *frame_source, *sigterm_source, *sigint_source;
    BcWire wire;
    char socket_name[32];
    /* the frame channel's link (the restart section) */
    const char *frame_socket, *frame_token;
    int link;                         /* BC_LINK_UP, or BC_LINK_DOWN while reconnecting */
    int quit;                         /* WINDOW quit 0: ending at once, no reconnect */
    struct wl_event_source *redial;   /* the next attempt, or a hello's answer overdue */
    struct wl_event_source *offer_retry;  /* FRM3 again after an ENOTSUP (BcWire.refused) */
    struct wl_event_source *dial_source;
    int dial_fd;                      /* a hello waiting for its answer, -1 none */
    uint64_t lost_us;                 /* when the channel was lost */
    uint32_t bound_ms, backoff_ms;
    unsigned attempts;
    char dial_error[96];              /* the last attempt's failure, logged once a kind */
    struct wl_list windows;           /* bc_xdg */
    struct wl_list outputs;           /* bc_output: the displays, in the desktop's order */
    struct wl_list inhibitors;        /* bc_inhibitor: idle inhibitors (#171) */
    struct wl_list outputs_gone;      /* bc_output removed, its global not yet destroyed */
    /* The desktop's layout (the outputs section): whether one has been
       applied, the set being sent, its extent (X's root), and X's primary
       display by name ("" none said). */
    int layout;
    struct bc_display staged[BC_DISPLAYS];
    int staged_n, staged_over;
    int32_t layout_w, layout_h;
    char primary[BC_NAME_BYTES + 1];
    struct wl_list holds;             /* bc_hold: FRM3 frames Blit holds */
    int format_table_fd;              /* linux-dmabuf v4's format table */
    dev_t main_device;
    /* input (the seat section) */
    struct wl_list input_conns;       /* bc_input_conn: Blit's routes */
    struct wl_list keyboards, pointers;   /* wl_keyboard, wl_pointer resources */
    /* The input method (ADR 0233): the one Blit says is in use ("" none),
       its data and engine (hibr-ime) once loaded, the keys it took (their
       releases are its too), and every program's text inputs. */
    struct {
        char name[32], options[96];
        ImeData *data;
        ImeEngine *engine;
        char *problem;          /* why the data did not load, logged once */
        unsigned char taken[0x300 / 8];
        uint32_t teaching;      /* the window a `WINDOW teach` is open for, 0 none */
    } ime;
    struct wl_list text_inputs;       /* bc_text_input */
    struct wl_list relative_pointers; /* zwp_relative_pointer_v1 resources */
    struct wl_list constraints;       /* bc_constraint: pointer locks and confinements */
    struct wl_list wms;               /* bc_wm: each xdg_wm_base, its pings (ADR 0235) */
    uint32_t busy_after_ms;           /* Blit's `INPUT busy`: 0, off, until it says */
    /* the clipboard (ADR 0229): [0] Ctrl-C/V, [1] the primary selection */
    struct bc_selection sel[2];
    struct wl_list devices[2];        /* wl_data_device, zwp_primary_selection_device_v1 */
    struct bc_drop drop;              /* the desktop's file drop under way */
    struct bc_relay relays[BC_DROP_RELAYS];   /* its reads, relayed */
    /* A program's drag out (ADR 0229 row 3, 0.3.119): `CLIP dragout o<n>`,
       the desktop's from then on until its `CLIP dragend o<n>`. */
    struct {
        uint32_t n;                   /* 0: none */
        struct bc_source *src;
        struct bc_xdg *window;
        int x;                        /* an X program's (XDND): the compositor its target */
        uint32_t xheld;               /* its buttons released meanwhile, given at the end */
        /* Its icon (0.3.123): `WINDOW dragicon <icon_id> o<n> <ix> <iy>`, its
           top-left from the pointer's hot spot. */
        struct bc_surface *icon;
        struct bc_xdg *icon_pic;      /* its picture: id, holds of its dmabuf frames, its kept copy */
        uint32_t icon_id;
        int32_t ix, iy;
    } dragout;
    uint32_t dragouts;                /* the o<n> count */
    int drag_said;                    /* "the desktop does not run drags" logged */
    uint32_t clip_seq;                /* the offers made to the desktop */
    int line_fd;                      /* a descriptor passed with the line being handled, -1 */
    struct xkb_context *xkb;
    struct xkb_keymap *keymap;
    int keymap_fd;
    uint32_t keymap_size;
    int32_t repeat_rate, repeat_delay;    /* Blit's, from `INPUT keymap`; 0 0 none */
    uint32_t mods[4];                 /* what the focused client was last sent */
    int mods_sent;
    uint32_t mods_blit[4];            /* Blit's `INPUT modifiers`: its own xkb state's (ADR 0231) */
    unsigned char keys_down[96];      /* evdev codes down, through KEY_MAX */
    struct bc_surface *kbd_focus, *ptr_focus;
    double ptr_x, ptr_y;
    uint32_t buttons_down;            /* BTN_LEFT + n */
    uint32_t button_serial;           /* the serial of the newest press, sent to every pointer */
    uint32_t key_serial;              /* the serial of the newest key press, to the keyboard's client */
    /* xdg_activation_v1's tokens (the activation section): a ring, the
       oldest replaced by the newest */
    struct bc_token {
        char text[33];
        uint32_t ms;                  /* when it was issued */
        int on;                       /* issued and not used */
    } tokens[BC_TOKENS];
    unsigned token_next;
    unsigned activation_logged;       /* BC_ACT_LOGGED_*: each kind of refusal logged once */
    int pointer_batch;                /* a pointer event since the last frame */
    struct bc_x x;                    /* Xwayland and its window manager (the X section) */
    FILE *log;
    int status;
};

static struct bc_server *g_server;

static void keyboard_send_keymap(struct bc_server *s, struct wl_resource *r);
static void keyboard_send_modifiers(struct bc_server *s, int force);
static void keyboard_focus(struct bc_server *s, struct bc_surface *surface);
static struct bc_surface *keyboard_target(struct bc_server *s, struct bc_xdg *x);
static void constraints_window_gone(struct bc_xdg *x);
static void window_cursor_send(struct bc_xdg *x);
static void window_busy_announce(struct bc_xdg *x);
static void constraint_ask_surface(struct bc_surface *surface);
static void constraint_surface_gone(struct bc_surface *surface);
static int x_hold(struct bc_surface *surface, struct wl_resource *buffer, int attached);
static void x_surface_committed(struct bc_surface *surface);
static void x_surface_gone(struct bc_surface *surface);
static void x_frame_measure(struct bc_xdg *x, struct bc_surface *surface);
static void x_configure(struct bc_xdg *x);
static void x_close(struct bc_xdg *x);
static void x_popup_close(struct bc_xdg *x);
static int subs_show(struct bc_xdg *root, struct bc_xdg *fresh, int resend);
static void x_focus_follows(struct bc_server *s, struct bc_surface *surface);
static void x_pointer_over(struct bc_server *s, struct bc_surface *surface);
static const char *x_cursor_of(struct bc_server *s, struct wl_client *client, int shown);
static void x_pointer_entered(struct bc_server *s, struct bc_surface *surface);

/* The log is capped (Gitea #156: one flood grew it to 155 MB): past
   BC_LOG_MAX bytes it becomes <path>.1, replacing the one before, and a new
   one starts, so the two hold at most twice that. Checked when the log is
   opened and after every line. */
#define BC_LOG_MAX (16L * 1024L * 1024L)
static const char *g_log_path;

static FILE *log_open(const char *path)
{
    FILE *f = fopen(path, "a");
    char old[4096];
    long size;
    if (f == NULL) return NULL;
    size = ftell(f);
    if (size <= BC_LOG_MAX || snprintf(old, sizeof(old), "%s.1", path) >= (int)sizeof(old)) return f;
    fclose(f);
    if (rename(path, old) != 0) return fopen(path, "a");
    f = fopen(path, "a");
    if (f) fprintf(f, "blit-compositor log: the %ld bytes before are in %s\n", size, old);
    return f;
}

/* Gitea #158: the event loop never writes to the disk. A line is put in a
   bounded queue and a writer thread writes it, rotates the file, and is the
   only one blocked when the disk stalls (a USB drive in the owner's volume
   took 8-10 s a write). A full queue drops lines and counts them, said once
   the disk has caught up; the loop -- every window's frames and input --
   never waits. Before the writer starts (the first lines), lines go out
   directly. */
#define BC_LOGQ_BYTES (256 * 1024)
#define BC_LOG_LINE 2048
static struct {
    pthread_mutex_t lock;
    pthread_cond_t more, finished;
    char ring[BC_LOGQ_BYTES];
    size_t head, used;                /* the next byte out, and how many are queued */
    unsigned long dropped;            /* lines not queued, the queue full */
    int started, stop, done;
    pthread_t thread;
    FILE *out;                        /* the writer's: the log, or stderr */
} g_logq = {.lock = PTHREAD_MUTEX_INITIALIZER, .more = PTHREAD_COND_INITIALIZER,
            .finished = PTHREAD_COND_INITIALIZER};

static void logq_write(FILE *out, const char *bytes, size_t n)
{
    if (n && fwrite(bytes, 1, n, out) != n) { /* the log is best effort */ }
}

static void *logq_writer(void *arg)
{
    static char chunk[64 * 1024];
    (void)arg;
    pthread_mutex_lock(&g_logq.lock);
    for (;;) {
        size_t n, first;
        unsigned long dropped;
        FILE *out;
        while (g_logq.used == 0 && g_logq.dropped == 0 && !g_logq.stop)
            pthread_cond_wait(&g_logq.more, &g_logq.lock);
        if (g_logq.used == 0 && g_logq.dropped == 0 && g_logq.stop) break;
        n = g_logq.used < sizeof(chunk) ? g_logq.used : sizeof(chunk);
        first = BC_LOGQ_BYTES - g_logq.head < n ? BC_LOGQ_BYTES - g_logq.head : n;
        memcpy(chunk, g_logq.ring + g_logq.head, first);
        memcpy(chunk + first, g_logq.ring, n - first);
        /* Whole lines only, so the drop note starts a line of its own:
           every line ends in '\n' and is shorter than a chunk. */
        while (n > 0 && chunk[n - 1] != '\n') --n;
        g_logq.head = (g_logq.head + n) % BC_LOGQ_BYTES;
        g_logq.used -= n;
        dropped = g_logq.dropped;
        g_logq.dropped = 0;
        out = g_logq.out;
        pthread_mutex_unlock(&g_logq.lock);
        /* The disk's time is spent here, off the loop. */
        logq_write(out, chunk, n);
        if (dropped) fprintf(out, "blit-compositor log: %lu lines dropped, the log's disk too slow\n", dropped);
        fflush(out);
        if (out != stderr && g_log_path && ftell(out) > BC_LOG_MAX) {
            FILE *next;
            fclose(out);
            next = log_open(g_log_path);
            out = next ? next : stderr;
        }
        pthread_mutex_lock(&g_logq.lock);
        g_logq.out = out;
    }
    g_logq.done = 1;
    pthread_cond_broadcast(&g_logq.finished);
    pthread_mutex_unlock(&g_logq.lock);
    return NULL;
}

/* The writer, once the log is open. */
static void logq_start(FILE *out)
{
    pthread_mutex_lock(&g_logq.lock);
    g_logq.out = out ? out : stderr;
    pthread_mutex_unlock(&g_logq.lock);
    {
        /* The writer takes no signal: the loop's signals come by signalfd
           (SIGCHLD for Xwayland, SIGTERM, SIGINT), which needs every thread
           to block them -- one left open here took SIGCHLD and dropped it,
           and an Xwayland that died was never started again. A new thread
           has its creator's mask, so it is made with everything blocked. */
        sigset_t all, before;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &before);
        if (pthread_create(&g_logq.thread, NULL, logq_writer, NULL) == 0) g_logq.started = 1;
        pthread_sigmask(SIG_SETMASK, &before, NULL);
    }
}

/* At exit: what is queued written, for up to 2 s (a stalled disk is not
   waited out), then the log closed if the writer finished. */
static void logq_stop(void)
{
    struct timespec until;
    int done;
    if (!g_logq.started) return;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    pthread_mutex_lock(&g_logq.lock);
    g_logq.stop = 1;
    pthread_cond_signal(&g_logq.more);
    while (!g_logq.done && pthread_cond_timedwait(&g_logq.finished, &g_logq.lock, &until) == 0) {}
    done = g_logq.done;
    pthread_mutex_unlock(&g_logq.lock);
    if (done) {
        pthread_join(g_logq.thread, NULL);
        if (g_logq.out && g_logq.out != stderr) fclose(g_logq.out);
    } else {
        pthread_detach(g_logq.thread);
    }
    g_logq.out = NULL;
    g_logq.started = 0;
}

/* A descriptor of the log as it is now, for a child's stderr (Xwayland's);
   -1 when there is none. The caller closes it. */
static int logq_dup_fd(void)
{
    int fd = -1;
    pthread_mutex_lock(&g_logq.lock);
    if (g_logq.out && g_logq.out != stderr) fd = fcntl(fileno(g_logq.out), F_DUPFD_CLOEXEC, 0);
    pthread_mutex_unlock(&g_logq.lock);
    return fd;
}

static void logf_(const char *fmt, ...)
{
    char line[BC_LOG_LINE];
    struct timespec ts;
    va_list ap;
    int n, k;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    n = snprintf(line, sizeof(line), "blit-compositor %ld.%03ld ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
    va_start(ap, fmt);
    k = vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    n = k < 0 ? n : n + k >= (int)sizeof(line) - 1 ? (int)sizeof(line) - 2 : n + k;
    line[n++] = '\n';
    if (!g_logq.started) {
        FILE *out = g_server && g_server->log ? g_server->log : stderr;
        logq_write(out, line, (size_t)n);
        fflush(out);
        return;
    }
    pthread_mutex_lock(&g_logq.lock);
    if (g_logq.used + (size_t)n > BC_LOGQ_BYTES) {
        ++g_logq.dropped;
    } else {
        size_t tail = (g_logq.head + g_logq.used) % BC_LOGQ_BYTES;
        size_t first = BC_LOGQ_BYTES - tail < (size_t)n ? BC_LOGQ_BYTES - tail : (size_t)n;
        memcpy(g_logq.ring + tail, line, first);
        memcpy(g_logq.ring, line + first, (size_t)n - first);
        g_logq.used += (size_t)n;
    }
    pthread_cond_signal(&g_logq.more);
    pthread_mutex_unlock(&g_logq.lock);
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

/* A resource whose interface has only a destroy request. */
static void bc_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void unlink_resource(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

/* ---- WINDOW lines ---- */

static void window_set_output(struct bc_xdg *x, struct bc_output *o);
static void window_take_scale(struct bc_xdg *x, struct bc_output *o);
static void window_scale_apply(struct bc_xdg *x);
static struct bc_output *output_default(struct bc_server *s);
static uint32_t pic_scale_n(struct bc_xdg *x);
static uint32_t output_scale_n(const struct bc_output *o);
static void surface_scale_tell(struct bc_surface *surface);
static struct bc_output *x_output_of(struct bc_server *s, struct bc_xwin *w);
static struct wl_resource *output_resource(struct bc_output *o, struct wl_client *client);

/* A toplevel of either kind: an xdg toplevel or an X one. */
static int window_is_toplevel(const struct bc_xdg *x)
{
    return x && (x->toplevel != NULL || (x->xwin != NULL && !x->xpopup));
}

/* A popup of either kind: an xdg popup, or an X override-redirect window
   (a menu, a dropdown, a tooltip: the X section). */
static int window_is_popup(const struct bc_xdg *x)
{
    return x && (x->popup != NULL || x->xpopup);
}

/* A popup's surface origin in its parent's surface pixels (logical): its
   positioner's place is its window geometry's, relative to the parent's
   window geometry (xdg-shell), so the parent's geometry plus its offset,
   less its own geometry -- a menu with a shadow (GTK, Qt) has its surface
   reach out past that place by the shadow. An X popup's geometry is 0, 0.
   What `WINDOW popup` says and what the compositor hit-tests by
   (xdg_origin): one place for both (Gitea #215). */
static void popup_offset(const struct bc_xdg *x, int32_t *ox, int32_t *oy)
{
    *ox = x->parent->gx + x->px - x->gx;
    *oy = x->parent->gy + x->py - x->gy;
}

static int xdg_parent_id(struct bc_xdg *x)
{
    return x->parent && x->parent->id ? (int)x->parent->id : 0;
}

/* `WINDOW activate <id> <reason>`: the window's program asks for it to
   have the focus. The one sender for every kind of ask: `x-focus` (an X
   program took X's focus itself), `x-active` (its _NET_ACTIVE_WINDOW),
   `xdg-activation` (a Wayland program's activate with a token). Focus is
   the desktop's: it grants with `WINDOW size ... activated` or says
   nothing. A toplevel only, and not one the desktop has activated; one
   not announced yet asks with its `WINDOW new`. A program that asks again
   within BC_ASK_QUIET_MS of its last ask is not said again (logged once a
   quiet period): one fighting for the focus cannot flood the channel. The
   desktop's grant ends the quiet period (handle_line). */
#define BC_ASK_QUIET_MS 1000u
static void window_ask_activate(struct bc_xdg *x, const char *reason)
{
    uint32_t now = now_ms();
    if (!window_is_toplevel(x) || x->size_activated) return;
    if (x->id == 0) {
        x->ask_reason = reason;
        return;
    }
    if (x->asked && now - x->asked_ms < BC_ASK_QUIET_MS) {
        if (!x->ask_hushed)
            logf_("window %u: asks for the focus again (%s) within %u ms: not said again", x->id, reason,
                  BC_ASK_QUIET_MS);
        x->ask_hushed = 1;
        return;
    }
    x->asked = 1;
    x->ask_hushed = 0;
    x->asked_ms = now;
    bc_wire_line(&x->server->wire, "WINDOW activate %u %s", x->id, reason);
    logf_("window %u: its program asks for the focus (%s)", x->id, reason);
}

static void send_limits(struct bc_xdg *x)
{
    uint32_t n = pic_scale_n(x);
    bc_wire_line(&x->server->wire, "WINDOW limits %u %d %d %d %d", x->id, bc_scale_min(x->min_w, n),
                 bc_scale_min(x->min_h, n), bc_scale_max(x->max_w, n), bc_scale_max(x->max_h, n));
    x->limits_sent = 1;
}

/* `WINDOW limits` when they change (xdg's at the commit that applies them,
   X's WM_NORMAL_HINTS when the property does): pixels, 0 for none. */
static int window_set_limits(struct bc_xdg *x, int32_t min_w, int32_t min_h, int32_t max_w, int32_t max_h)
{
    if (x->min_w == min_w && x->min_h == min_h && x->max_w == max_w && x->max_h == max_h) return 0;
    x->min_w = min_w; x->min_h = min_h;
    x->max_w = max_w; x->max_h = max_h;
    if (x->id) send_limits(x);
    return x->id != 0;
}

/* `WINDOW appmenu`: where the window's program serves its menus (the
   global menu, ADR 0229), `- -` for none. */
static void send_appmenu(struct bc_xdg *x)
{
    struct bc_surface *sf = x->surface;
    if (sf == NULL || !x->id) return;
    if (sf->appmenu_service[0])
        bc_wire_line(&x->server->wire, "WINDOW appmenu %u %s %s", x->id, sf->appmenu_service,
                     sf->appmenu_path);
    else
        bc_wire_line(&x->server->wire, "WINDOW appmenu %u - -", x->id);
}

/* ADR 0242: a size `d` in desktop pixels over the desktop's `W` by at most
   the rounding (ceil(S)), cut to it; anything else as it is. */
static int32_t scale_cut(int32_t d, int32_t W, uint32_t n)
{
    return n != BC_SCALE_ONE && W > 0 && d > W && d - W <= bc_scale_int(n) ? W : d;
}

/* `WINDOW geometry`: the window's rectangle in its surface pixels -- in
   desktop pixels by its edges (ADR 0242), cut to the configured size where
   the rounding made it larger. */
static void send_geometry(struct bc_xdg *x)
{
    uint32_t n = pic_scale_n(x);
    int32_t gx = bc_scale_edge(x->gx, n), gy = bc_scale_edge(x->gy, n);
    int32_t gw = bc_scale_span(x->gx, x->gw, n), gh = bc_scale_span(x->gy, x->gh, n);
    if (x->size_told) {
        gw = scale_cut(gw, x->size_w, n);
        gh = scale_cut(gh, x->size_h, n);
    }
    bc_wire_line(&x->server->wire, "WINDOW geometry %u %d %d %d %d", x->id, gx, gy, gw, gh);
}

static void send_decor(struct bc_xdg *x)
{
    bc_wire_line(&x->server->wire, "WINDOW decor %u %s", x->id,
                 x->decor_mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE ? "server" : "client");
}

/* A toplevel's title and app id, from its program in whatever kind of
   window: cleaned (bc_text_clean), kept, and said when changed. */
static void window_set_title(struct bc_xdg *x, const char *text)
{
    char clean[BC_TEXT_BYTES + 1];
    bc_text_clean(clean, text);
    if (strcmp(clean, x->title) == 0) return;
    memcpy(x->title, clean, sizeof(clean));
    if (x->id) bc_wire_line(&x->server->wire, "WINDOW title %u %s", x->id, x->title);
}

static void window_set_appid(struct bc_xdg *x, const char *text)
{
    char clean[BC_TEXT_BYTES + 1];
    bc_text_clean(clean, text);
    if (strcmp(clean, x->appid) == 0) return;
    memcpy(x->appid, clean, sizeof(clean));
    if (x->id) bc_wire_line(&x->server->wire, "WINDOW appid %u %s", x->id, x->appid);
}

static int window_input_listen(struct bc_xdg *x);
static void window_input_close(struct bc_xdg *x);
static void window_inhibit_update(struct bc_xdg *x);

/* The process a window belongs to, as the kernel says of its connection
   (X-Resource's local pid, a Wayland client's credentials), never what the
   program claims of itself; 0 when it is not known. */
static unsigned x_window_pid(const struct bc_xwin *w);
static unsigned window_pid(const struct bc_xdg *x)
{
    pid_t pid = 0;
    if (x->xwin) return x_window_pid(x->xwin);
    if (x->surface) wl_client_get_credentials(wl_resource_get_client(x->surface->resource), &pid, NULL, NULL);
    return pid > 0 ? (unsigned)pid : 0;
}

/* What a desktop that answered games=1 may say here: `minimized` in WINDOW
   size, which an older compositor refuses with the whole line. */
static void send_states(BcWire *w)
{
    if (w->games) bc_wire_line(w, "WINDOW states minimized");
}

/* `WINDOW new` and every hint the toplevel has, then its input route: at
   its first appearance, and again on a new channel (the restart section). */
static void announce_hints(struct bc_xdg *x, int parent)
{
    BcWire *w = &x->server->wire;
    bc_wire_line(w, "WINDOW new %u %d", x->id, parent);
    if (x->title[0]) bc_wire_line(w, "WINDOW title %u %s", x->id, x->title);
    if (x->appid[0]) bc_wire_line(w, "WINDOW appid %u %s", x->id, x->appid);
    if (w->games) bc_wire_line(w, "WINDOW pid %u %u", x->id, window_pid(x));
    if (x->min_w || x->min_h || x->max_w || x->max_h) send_limits(x);
    send_decor(x);
    if (x->gw > 0 && x->gh > 0) send_geometry(x);
    if (x->fullscreen) bc_wire_line(w, "WINDOW fullscreen %u on", x->id);
    if (x->maximize) bc_wire_line(w, "WINDOW maximize %u on", x->id);
    /* Busy, and the shape that goes with it, as they are now (ADR 0235). */
    x->busy_sent = 0;
    x->cursor_sent[0] = '\0';
    window_busy_announce(x);
    window_cursor_send(x);
    /* Idle inhibit, as it is now (#171). */
    x->inhibit_sent = 0;
    window_inhibit_update(x);
    if (x->surface && x->surface->appmenu_service[0]) send_appmenu(x);
    /* Its input, straight from Blit to its own input socket (one route per
       toplevel); the desktop relays the request under its own id. */
    if (window_input_listen(x) == 0)
        bc_wire_input_sock(w, x->id, x->input_path);
}

/* The toplevel's first appearance, at its initial commit: new, then every
   hint it set before it. */
static void announce_toplevel(struct bc_xdg *x)
{
    BcWire *w = &x->server->wire;
    struct bc_output *o = x->xwin ? x_output_of(x->server, x->xwin) : output_default(x->server);
    x->id = bc_wire_new_id(w);
    /* Its scale before its first line in pixels (its limits, geometry). */
    if (!x->xwin) window_take_scale(x, o);
    announce_hints(x, xdg_parent_id(x));
    if (x->minimize) bc_wire_line(w, "WINDOW minimize %u", x->id);
    x->minimize = 0;
    logf_("window %u: new parent %d title \"%s\" appid \"%s\"", x->id, xdg_parent_id(x),
          x->title, x->appid);
    /* A focus asked for before the window was announced is asked for now. */
    if (x->ask_reason) {
        const char *reason = x->ask_reason;
        x->ask_reason = NULL;
        window_ask_activate(x, reason);
    }
    /* On the primary display until the desktop says which display it is
       on (without a layout, the first output); an X toplevel on the
       display it is in, in X space (x_output_of). */
    window_set_output(x, o);
    /* A lock asked for before the window was announced is asked for now. */
    if (x->surface) constraint_ask_surface(x->surface);
}

/* `WINDOW popup <id> <parent> <x> <y>`: its surface's offset in the
   parent's surface pixels (popup_offset), one rounding of the logical
   offset in desktop pixels (ADR 0242). */
static void popup_say(struct bc_xdg *x)
{
    struct bc_xdg *p = x->parent;
    uint32_t n = pic_scale_n(x);
    int32_t ox, oy;
    popup_offset(x, &ox, &oy);
    bc_wire_line(&x->server->wire, "WINDOW popup %u %u %d %d", x->id, p->id, bc_scale_edge(ox, n),
                 bc_scale_edge(oy, n));
}

/* A popup's appearance, at its initial commit once its parent has an id:
   its own picture at its offset in the parent's surface pixels. */
static void announce_popup(struct bc_xdg *x)
{
    struct bc_xdg *p = x->parent;
    int32_t ox, oy;
    if (p == NULL || p->id == 0) return;
    x->id = bc_wire_new_id(&x->server->wire);
    popup_say(x);
    popup_offset(x, &ox, &oy);
    logf_("popup %u: parent %u at %d,%d%s", x->id, p->id, ox, oy,
          x->xpopup ? " (an X override-redirect window)" : "");
    window_set_output(x, p->output);
    /* Its subsurfaces, which may have drawn before it was announced. */
    subs_show(x, NULL, 1);
}

/* `WINDOW gone`, once, after everything of the id is released: copied
   frames hold nothing, and the dmabuf frames Blit still holds are given
   back to the client first. */
static void holds_end_id(struct bc_server *s, uint32_t id);

/* The window's newest frame, when a copy: replaced by `c` (NULL to drop). */
static void kept_set(struct bc_xdg *x, const BcCopy *c)
{
    if (x->kept.fd >= 0) close(x->kept.fd);
    if (c) x->kept = *c;
    else x->kept.fd = -1;
}

static void subs_children_gone(struct bc_surface *surface);

static void window_gone(struct bc_xdg *x)
{
    /* Its subsurfaces' pictures go first: they are drawn with it. */
    if (x->surface) subs_children_gone(x->surface);
    x->sub_shown = 0;
    kept_set(x, NULL);
    window_set_output(x, NULL);
    /* Its pointer lock let go first: the desktop's hold ends with it. */
    constraints_window_gone(x);
    x->inhibit_sent = 0;   /* gone implies off (#171) */
    if (x->id) {
        holds_end_id(x->server, x->id);
        bc_wire_line(&x->server->wire, "WINDOW gone %u", x->id);
        logf_("window %u: gone", x->id);
    }
    window_input_close(x);
    x->id = 0;
    /* Its id gone, the desktop has no view for it: a picture mapped again
       under a new id says its view again (Gitea #159). */
    x->view_said = 0;
    x->mapped = 0;
}

/* ---- configure ---- */

static void send_toplevel_configure(struct bc_xdg *x)
{
    struct wl_array states;
    uint32_t *s;
    wl_array_init(&states);
    if (x->size_fullscreen && (s = wl_array_add(&states, sizeof(*s))) != NULL)
        *s = XDG_TOPLEVEL_STATE_FULLSCREEN;
    if (x->size_maximized && (s = wl_array_add(&states, sizeof(*s))) != NULL)
        *s = XDG_TOPLEVEL_STATE_MAXIMIZED;
    if (x->size_activated && (s = wl_array_add(&states, sizeof(*s))) != NULL)
        *s = XDG_TOPLEVEL_STATE_ACTIVATED;
    /* Tiled (xdg_toplevel v2): a client-side frame drops its shadow there. */
    if (wl_resource_get_version(x->toplevel) >= 2) {
        static const uint32_t tiled[] = { XDG_TOPLEVEL_STATE_TILED_LEFT, XDG_TOPLEVEL_STATE_TILED_RIGHT,
                                          XDG_TOPLEVEL_STATE_TILED_TOP, XDG_TOPLEVEL_STATE_TILED_BOTTOM };
        unsigned k;
        for (k = 0; k < 4; ++k)
            if ((x->size_tiled & (1u << k)) && (s = wl_array_add(&states, sizeof(*s))) != NULL)
                *s = tiled[k];
    }
    /* Minimized (xdg_toplevel v6): nobody sees it, so it need not draw. */
    if (x->size_minimized && wl_resource_get_version(x->toplevel) >= XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION &&
        (s = wl_array_add(&states, sizeof(*s))) != NULL)
        *s = XDG_TOPLEVEL_STATE_SUSPENDED;
    if (x->decoration)
        zxdg_toplevel_decoration_v1_send_configure(x->decoration, x->decor_mode);
    /* ADR 0242: the desktop's pixels as the smallest logical size that
       covers them, at the scale its program was told (conf_n: the new one
       while a change waits for its acknowledgement). */
    {
        uint32_t n = x->conf_n ? x->conf_n : pic_scale_n(x);
        xdg_toplevel_send_configure(x->toplevel, bc_scale_configure(x->size_w, n), bc_scale_configure(x->size_h, n),
                                    &states);
    }
    wl_array_release(&states);
    x->serial = wl_display_next_serial(x->server->display);
    xdg_surface_send_configure(x->resource, x->serial);
    x->configured = 1;
}

/* A toplevel is configured from its initial commit on. xdg-shell's
   compositor *replies* to the initial commit with a configure, and clients
   lean on that: vkcube commits, does one roundtrip and presents. Waiting for
   the desktop's size made that first buffer a protocol error, because the
   size crosses the wire and comes back later than one roundtrip. So the
   reply goes at once -- the desktop's size when it has sent one, else 0x0,
   which xdg_toplevel defines as "the client picks" -- and the desktop's
   size, when it lands, is an ordinary reconfigure. */
static void configure_if_ready(struct bc_xdg *x)
{
    if (x->toplevel && x->initial)
        send_toplevel_configure(x);
}

/* The desktop's `WINDOW size` to the window's program, by its kind: an xdg
   configure, or the X window resized and focused (the X section). */
static void window_configure(struct bc_xdg *x)
{
    if (x->xwin) x_configure(x);
    else configure_if_ready(x);
}

/* The desktop's `WINDOW close`, by the window's kind. */
static void window_close(struct bc_xdg *x)
{
    if (x->xwin) x_close(x);
    else if (x->toplevel) xdg_toplevel_send_close(x->toplevel);
}

/* The desktop's `WINDOW close` for a popup: the person went elsewhere.
   xdg_popup's popup_done; an X menu has no such request (the X section). */
static void popup_close(struct bc_xdg *x)
{
    if (x->xwin) {
        x_popup_close(x);
    } else if (x->popup) {
        logf_("popup %u: done", x->id);
        xdg_popup_send_popup_done(x->popup);
    }
}

static void view_say(struct bc_xdg *x);

/* `WINDOW popup` again for `x` when it is a shown popup, and for every
   shown popup under it (a submenu, at any depth), parents first: the
   desktop keeps a submenu's place summed from its parent's (docs/api.md),
   so a moved popup's own are said again after it. Each one's view with
   it, whose rounding is from its place (view_wire). For a popup moved, or
   a window whose geometry changed (popup_offset). */
static void popups_resay(struct bc_xdg *x)
{
    struct bc_xdg *e;
    wl_list_for_each_reverse(e, &x->server->windows, link) {
        const struct bc_xdg *a = e;
        if (!window_is_popup(e) || e->id == 0) continue;
        while (a != x && window_is_popup(a) && a->parent) a = a->parent;
        if (a != x) continue;
        for (a = e; window_is_popup(a) && a->parent && a->parent->id; a = a->parent) {}
        if (window_is_popup(a)) continue;   /* an ancestor not shown */
        popup_say(e);
        view_say(e);
    }
}

/* A popup its program moved after it was shown (xdg_popup.reposition, or
   an X menu moved by its program): its new offset, and `WINDOW popup`
   again with it (and its submenus', popups_resay), which the desktop
   takes as a move of the popup it has (docs/api.md). The move shows with
   the popup's next frame. Either kind. */
static void popup_moved(struct bc_xdg *x, int32_t px, int32_t py)
{
    struct bc_xdg *p = x->parent;
    int32_t ox, oy;
    x->px = px;
    x->py = py;
    if (x->id == 0 || p == NULL || p->id == 0) return;
    popups_resay(x);
    popup_offset(x, &ox, &oy);
    logf_("popup %u: moved by its program to %d,%d", x->id, ox, oy);
}

/* ---- zwp_linux_dmabuf_v1: FRM3, zero copy ---- */

/* A wl_buffer made from dmabuf planes. The planes' descriptors are the
   client's, kept open for the buffer's life: each frame sends them as they
   are, and Blit imports them (ADR 0223). */
struct bc_dmabuf {
    struct wl_resource *resource;
    int32_t width, height;
    uint32_t format;
    uint64_t modifier;
    int planes;
    int fds[BC_PLANES_MAX];
    uint32_t offsets[BC_PLANES_MAX], strides[BC_PLANES_MAX];
    int holds;                        /* frames of it Blit still holds */
};

/* A frame sent as FRM3 and not yet released by Blit; or, sequence 0, a
   window's newest dmabuf frame kept while the channel is down, sent on the
   next (the restart section). */
struct bc_hold {
    struct wl_list link;              /* bc_server.holds */
    uint32_t id;
    uint64_t sequence;
    struct bc_dmabuf *buffer;         /* NULL once the client destroyed it */
};

struct bc_params {
    struct wl_resource *resource;
    int used;
    int fds[BC_PLANES_MAX];
    uint32_t offsets[BC_PLANES_MAX], strides[BC_PLANES_MAX];
    uint64_t modifier;
};

static void dmabuf_buffer_destroyed(struct wl_resource *resource)
{
    struct bc_dmabuf *b = wl_resource_get_user_data(resource);
    struct bc_hold *h;
    int i;
    wl_list_for_each(h, &g_server->holds, link)
        if (h->buffer == b) h->buffer = NULL;
    for (i = 0; i < b->planes; ++i) close(b->fds[i]);
    free(b);
}

static const struct wl_buffer_interface dmabuf_buffer_impl = {
    .destroy = bc_destroy_request,
};

static struct bc_dmabuf *dmabuf_from_buffer(struct wl_resource *buffer)
{
    if (buffer == NULL || !wl_resource_instance_of(buffer, &wl_buffer_interface, &dmabuf_buffer_impl))
        return NULL;
    return wl_resource_get_user_data(buffer);
}

/* The client may reuse a buffer when no frame of it is held. */
static void hold_end(struct bc_hold *h)
{
    if (h->buffer && --h->buffer->holds == 0)
        wl_buffer_send_release(h->buffer->resource);
    wl_list_remove(&h->link);
    free(h);
}

/* Every frame of picture `id` still held, given back to its client: the
   picture is going, and WINDOW gone follows only once nothing of it is
   held (docs/api.md). Blit's later `FRAME release`s for them are stale. */
static void holds_end_id(struct bc_server *s, uint32_t id)
{
    struct bc_hold *h, *next;
    wl_list_for_each_safe(h, next, &s->holds, link)
        if (h->id == id) hold_end(h);
}

/* Pixels copied as the window's newest frame: sent as FRM1 while the
   channel is up, and kept either way, to be sent again on a new channel.
   Returns 0 when sent (or kept, the channel down), -1 with last_error set
   when the copy or its send failed (a copy made is kept all the same). */
static int window_copied(struct bc_xdg *x, const BcCopy *c)
{
    struct bc_server *s = x->server;
    int rc = 0;
    if (s->link == BC_LINK_UP) {
        rc = bc_wire_send_frm1(&s->wire, x->id, c);
        if (rc == 0) x->last_copy = s->wire.sequence;
    }
    kept_set(x, c);
    return rc;
}

static int window_copy(struct bc_xdg *x, const void *pixels, uint32_t width, uint32_t height,
                       uint32_t stride, uint32_t format)
{
    BcCopy c;
    if (bc_frame_copy(&x->server->wire, pixels, width, height, stride, format, &c) != 0) return -1;
    return window_copied(x, &c);
}

/* A plane read cut short under the compositor (bc_guard_end): the client's
   error, as libwayland makes a wl_shm buffer's (security review SR-14). */
static void dmabuf_cut(struct bc_dmabuf *b, char *last_error, size_t cap)
{
    snprintf(last_error, cap, "its plane's file was cut short under the compositor");
    logf_("a dmabuf buffer: its plane's file was cut short while it was read; the program's error");
    wl_resource_post_error(b->resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                           "the dmabuf's plane was cut short under the compositor");
}

/* Whether dmabuf_copy can read it: one linear plane of an 8-bit RGB
   format, rows of whole pixels (a narrower stride would read past the
   rows' end). A GPU's tiled or compressed layout cannot be read by the
   CPU. */
static int dmabuf_copyable(const struct bc_dmabuf *b)
{
    if (b->planes != 1 || b->modifier != BC_MODIFIER_LINEAR ||
        (uint64_t)b->strides[0] < (uint64_t)b->width * 4)
        return 0;
    return b->format == BC_FOURCC_XR24 || b->format == BC_FOURCC_AR24 ||
           b->format == BC_FOURCC_XB24 || b->format == BC_FOURCC_AB24;
}

/* Hold `h` (an FRM3 Blit refused, or a new hold) as window `x`'s newest
   frame, sequence 0, sent again at the next try or on a new channel; the
   frame it replaces is the client's again. Frames Blit still holds stay
   held: Blit may be drawing them. */
static void keep_newest(struct bc_xdg *x, struct bc_hold *h)
{
    struct bc_hold *other, *next;
    wl_list_for_each_safe(other, next, &x->server->holds, link)
        if (other != h && other->id == x->id && other->sequence == 0) hold_end(other);
    h->sequence = 0;
    kept_set(x, NULL);
}

/* A dmabuf's pixels copied as FRM1, for a peer that cannot import it:
   only one linear plane of an 8-bit RGB format can be mapped and read. */
static int dmabuf_copy(struct bc_xdg *x, struct bc_dmabuf *b)
{
    struct bc_server *s = x->server;
    struct dma_buf_sync sync;
    size_t bytes;
    unsigned char *map;
    uint32_t shm_format;
    BcCopy c;
    int rc, cut;
    if (b->planes != 1 || b->modifier != BC_MODIFIER_LINEAR) {
        snprintf(s->wire.last_error, sizeof(s->wire.last_error),
                 "a dmabuf of %d planes, modifier %#llx, cannot be copied", b->planes,
                 (unsigned long long)b->modifier);
        return -1;
    }
    switch (b->format) {
    case BC_FOURCC_XR24: shm_format = BC_SHM_XRGB8888; break;
    case BC_FOURCC_AR24: shm_format = BC_SHM_ARGB8888; break;
    case BC_FOURCC_XB24: case BC_FOURCC_AB24: shm_format = b->format; break;
    default:
        snprintf(s->wire.last_error, sizeof(s->wire.last_error), "format %.4s cannot be copied",
                 (const char *)&b->format);
        return -1;
    }
    bytes = (size_t)b->offsets[0] + (size_t)b->strides[0] * (size_t)b->height;
    map = mmap(NULL, bytes, PROT_READ, MAP_SHARED, b->fds[0], 0);
    if (map == MAP_FAILED) {
        snprintf(s->wire.last_error, sizeof(s->wire.last_error), "the dmabuf cannot be mapped: %s",
                 strerror(errno));
        return -1;
    }
    /* A dmabuf is read between the CPU-access fences; a memfd has none. */
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    ioctl(b->fds[0], DMA_BUF_IOCTL_SYNC, &sync);
    bc_guard_begin(map, bytes);
    rc = bc_frame_copy(&s->wire, map + b->offsets[0], (uint32_t)b->width, (uint32_t)b->height,
                       b->strides[0], shm_format, &c);
    cut = bc_guard_end();
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ioctl(b->fds[0], DMA_BUF_IOCTL_SYNC, &sync);
    munmap(map, bytes);
    if (cut) {
        if (rc == 0) close(c.fd);
        dmabuf_cut(b, s->wire.last_error, sizeof(s->wire.last_error));
        return -1;
    }
    if (rc != 0) return -1;
    rc = window_copied(x, &c);
    if (rc == 0 && s->link == BC_LINK_UP) ++s->wire.dmabuf_copied;
    return rc;
}

static void params_destroyed(struct wl_resource *resource)
{
    struct bc_params *p = wl_resource_get_user_data(resource);
    int i;
    for (i = 0; i < BC_PLANES_MAX; ++i)
        if (p->fds[i] >= 0) close(p->fds[i]);
    free(p);
}

static void params_add(struct wl_client *client, struct wl_resource *resource, int32_t fd,
                       uint32_t plane, uint32_t offset, uint32_t stride, uint32_t mod_hi,
                       uint32_t mod_lo)
{
    struct bc_params *p = wl_resource_get_user_data(resource);
    (void)client;
    if (p->used) {
        close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "used");
        return;
    }
    if (plane >= BC_PLANES_MAX) {
        close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX, "plane %u", plane);
        return;
    }
    if (p->fds[plane] >= 0) {
        close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET, "plane %u set", plane);
        return;
    }
    p->fds[plane] = fd;
    p->offsets[plane] = offset;
    p->strides[plane] = stride;
    p->modifier = (uint64_t)mod_hi << 32 | mod_lo;
}

/* Checks the planes against what Blit imports; on success the buffer
   takes the descriptors. Returns 0, or the protocol error with `why`. */
static int params_check(struct bc_params *p, int32_t width, int32_t height, uint32_t format,
                        uint32_t flags, struct bc_dmabuf *b, char *why, size_t cap)
{
    int planes = 0, i;
    off_t size;
    while (planes < BC_PLANES_MAX && p->fds[planes] >= 0) ++planes;
    for (i = planes; i < BC_PLANES_MAX; ++i)
        if (p->fds[i] >= 0) {
            snprintf(why, cap, "plane %d without plane %d", i, planes);
            return ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE;
        }
    if (planes == 0) {
        snprintf(why, cap, "no planes");
        return ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE;
    }
    if (width <= 0 || height <= 0) {
        snprintf(why, cap, "size %dx%d", width, height);
        return ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS;
    }
    if (!bc_wire_format_ok(&g_server->wire, format, p->modifier) || flags != 0) {
        snprintf(why, cap, "format %.4s modifier %#llx flags %u is not one Blit imports",
                 (const char *)&format, (unsigned long long)p->modifier, flags);
        return ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT;
    }
    /* Each plane a dmabuf, or a file that cannot shrink under a read
       (security review SR-14). */
    for (i = 0; i < planes; ++i)
        if (bc_plane_fd_check(p->fds[i], why, cap) != 0) return ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER;
    /* Plane 0 holds its rows (ADR 0223's own check). */
    size = lseek(p->fds[0], 0, SEEK_END);
    if (size < 0) {
        snprintf(why, cap, "plane 0 cannot say its size: %s", strerror(errno));
        return ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS;
    }
    if ((uint64_t)p->offsets[0] + (uint64_t)p->strides[0] * (uint64_t)(height - 1) +
                         4ull * (uint64_t)width > (uint64_t)size) {
        snprintf(why, cap, "plane 0 of %lld bytes cannot hold %dx%d at stride %u",
                 (long long)size, width, height, p->strides[0]);
        return ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS;
    }
    b->width = width;
    b->height = height;
    b->format = format;
    b->modifier = p->modifier;
    b->planes = planes;
    for (i = 0; i < planes; ++i) {
        b->fds[i] = p->fds[i];
        b->offsets[i] = p->offsets[i];
        b->strides[i] = p->strides[i];
        p->fds[i] = -1;
    }
    return -1;
}

static struct wl_resource *params_make(struct wl_client *client, struct wl_resource *resource,
                                       uint32_t buffer_id, int32_t width, int32_t height,
                                       uint32_t format, uint32_t flags, int immediate)
{
    struct bc_params *p = wl_resource_get_user_data(resource);
    struct bc_dmabuf *b;
    char why[160];
    int error;
    if (p->used) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "used");
        return NULL;
    }
    p->used = 1;
    b = calloc(1, sizeof(*b));
    if (b == NULL) {
        wl_client_post_no_memory(client);
        return NULL;
    }
    error = params_check(p, width, height, format, flags, b, why, sizeof(why));
    if (error >= 0) {
        free(b);
        logf_("a dmabuf buffer refused: %s", why);
        if (immediate || error == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE ||
            error == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS)
            wl_resource_post_error(resource, immediate && error == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT
                                                 ? ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER
                                                 : (uint32_t)error, "%s", why);
        else
            zwp_linux_buffer_params_v1_send_failed(resource);
        return NULL;
    }
    b->resource = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
    if (b->resource == NULL) {
        int i;
        for (i = 0; i < b->planes; ++i) close(b->fds[i]);
        free(b);
        wl_client_post_no_memory(client);
        return NULL;
    }
    wl_resource_set_implementation(b->resource, &dmabuf_buffer_impl, b, dmabuf_buffer_destroyed);
    return b->resource;
}

static void params_create(struct wl_client *client, struct wl_resource *resource, int32_t width,
                          int32_t height, uint32_t format, uint32_t flags)
{
    struct wl_resource *buffer = params_make(client, resource, 0, width, height, format, flags, 0);
    if (buffer) zwp_linux_buffer_params_v1_send_created(resource, buffer);
}

static void params_create_immed(struct wl_client *client, struct wl_resource *resource,
                                uint32_t buffer_id, int32_t width, int32_t height, uint32_t format,
                                uint32_t flags)
{
    params_make(client, resource, buffer_id, width, height, format, flags, 1);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = bc_destroy_request,
    .add = params_add,
    .create = params_create,
    .create_immed = params_create_immed,
};

static void dmabuf_create_params(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_params *p = calloc(1, sizeof(*p));
    int i;
    if (p == NULL) { wl_client_post_no_memory(client); return; }
    for (i = 0; i < BC_PLANES_MAX; ++i) p->fds[i] = -1;
    p->resource = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                     wl_resource_get_version(resource), id);
    if (p->resource == NULL) { free(p); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(p->resource, &params_impl, p, params_destroyed);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
    .destroy = bc_destroy_request,
};

/* Version 4's feedback, one tranche: every pair Blit listed, on the main
   device. The same for every surface: Blit imports any window's frames
   alike. */
static void dmabuf_feedback(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct wl_resource *r = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                                               wl_resource_get_version(resource), id);
    struct wl_array device, indices;
    uint16_t *index;
    dev_t *dev;
    int i;
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &feedback_impl, NULL, NULL);
    zwp_linux_dmabuf_feedback_v1_send_format_table(r, s->format_table_fd,
                                                   (uint32_t)(s->wire.format_count * 16));
    wl_array_init(&device);
    if ((dev = wl_array_add(&device, sizeof(*dev))) != NULL) *dev = s->main_device;
    zwp_linux_dmabuf_feedback_v1_send_main_device(r, &device);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(r, &device);
    wl_array_init(&indices);
    for (i = 0; i < s->wire.format_count; ++i)
        if ((index = wl_array_add(&indices, sizeof(*index))) != NULL) *index = (uint16_t)i;
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(r, &indices);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(r, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(r);
    zwp_linux_dmabuf_feedback_v1_send_done(r);
    wl_array_release(&indices);
    wl_array_release(&device);
}

static void dmabuf_get_surface_feedback(struct wl_client *client, struct wl_resource *resource,
                                        uint32_t id, struct wl_resource *surface)
{
    (void)surface;
    dmabuf_feedback(client, resource, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = bc_destroy_request,
    .create_params = dmabuf_create_params,
    .get_default_feedback = dmabuf_feedback,
    .get_surface_feedback = dmabuf_get_surface_feedback,
};

static void bind_dmabuf(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct bc_server *s = data;
    struct wl_resource *r = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, (int)version, id);
    int i, j;
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &dmabuf_impl, s, NULL);
    if (version >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION) return;
    /* Before version 4: the formats, each once, and from version 3 each
       modifier. */
    for (i = 0; i < s->wire.format_count; ++i) {
        const BcFormat *f = &s->wire.formats[i];
        for (j = 0; j < i; ++j)
            if (s->wire.formats[j].fourcc == f->fourcc) break;
        if (j == i) zwp_linux_dmabuf_v1_send_format(r, f->fourcc);
        if (version >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION)
            zwp_linux_dmabuf_v1_send_modifier(r, f->fourcc, (uint32_t)(f->modifier >> 32),
                                              (uint32_t)f->modifier);
    }
}

/* The format table of version 4's feedback: 16 bytes a pair (format,
   padding, modifier), sealed, shared read-only by every client. */
static int dmabuf_format_table(const BcWire *w)
{
    size_t bytes = (size_t)w->format_count * 16;
    unsigned char *map;
    int fd = memfd_create("blit-compositor-formats", MFD_CLOEXEC | MFD_ALLOW_SEALING), i;
    if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }
    memset(map, 0, bytes);
    for (i = 0; i < w->format_count; ++i) {
        memcpy(map + 16 * i, &w->formats[i].fourcc, 4);
        memcpy(map + 16 * i + 8, &w->formats[i].modifier, 8);
    }
    munmap(map, bytes);
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    return fd;
}

/* The device clients allocate on: the first DRM render node. The hello
   does not name Blit's GPU, so one GPU is assumed; with none, 0. */
static dev_t dmabuf_main_device(void)
{
    char path[32];
    struct stat st;
    int i;
    for (i = 128; i < 192; ++i) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        if (stat(path, &st) == 0 && S_ISCHR(st.st_mode)) {
            logf_("dmabuf main device %s", path);
            return st.st_rdev;
        }
    }
    logf_("no DRM render node: the dmabuf feedback names device 0");
    return 0;
}

/* ---- frames ---- */

static void callbacks_done(struct wl_list *list)
{
    struct wl_resource *cb, *next;
    uint32_t t = now_ms();
    wl_resource_for_each_safe(cb, next, list) {
        wl_callback_send_done(cb, t);
        wl_resource_destroy(cb);
    }
}

static void callbacks_destroy(struct wl_list *list)
{
    struct wl_resource *cb, *next;
    wl_resource_for_each_safe(cb, next, list)
        wl_resource_destroy(cb);
}

/* ---- frame pacing ----

   A frame callback says "draw the next one now". It is answered when Blit
   has taken the frame the commit brought, and at most once per refresh of
   the window's output (WINDOW output; 60 Hz until the first), so a client
   that draws on every callback runs at the display's rate, not as fast as
   the copy:

   - wl_shm, or a dmabuf copied: taken when its FRM1 is sent;
   - a dmabuf sent as FRM3: taken when it is the window's only frame Blit
     holds, which is at once for the first and, after that, at Blit's
     `FRAME release` of the frame before it -- the one that says Blit drew the
     newer frame (or let it supersede the older one), so a client is never
     more than one frame ahead of Blit;
   - a commit with no new buffer on a shown window: taken at once (a client
     that only asks for a callback is paced the same way).

   wp_presentation feedback is `presented` when Blit takes the frame,
   CLOCK_MONOTONIC, with the output's refresh and no flags: the compositor
   does not see Blit's vblank, so it claims neither vsync nor a hardware
   clock. It is `discarded` when the next commit with a buffer comes before
   Blit took the frame, when the frame was not sent, or when the surface
   goes. */

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int region_add_op(struct bc_region *r, int32_t x, int32_t y, int32_t w, int32_t h, int add)
{
    struct bc_rect_op *grown;
    if (r->count >= 4096) return -1;
    if ((grown = realloc(r->ops, sizeof(*grown) * (size_t)(r->count + 1))) == NULL) return -1;
    r->ops = grown;
    r->ops[r->count++] = (struct bc_rect_op){ x, y, w, h, add };
    return 0;
}

static void region_clear(struct bc_region *r)
{
    free(r->ops);
    r->ops = NULL;
    r->count = 0;
}

static int region_copy(struct bc_region *to, const struct bc_region *from)
{
    struct bc_rect_op *ops = NULL;
    if (from->count && (ops = malloc(sizeof(*ops) * (size_t)from->count)) == NULL) return -1;
    if (from->count) memcpy(ops, from->ops, sizeof(*ops) * (size_t)from->count);
    region_clear(to);
    to->ops = ops;
    to->count = from->count;
    return 0;
}

static int region_contains(const struct bc_region *r, double x, double y)
{
    int i, in = 0;
    for (i = 0; i < r->count; ++i) {
        const struct bc_rect_op *o = &r->ops[i];
        if (x >= o->x && y >= o->y && x < (double)o->x + o->w && y < (double)o->y + o->h)
            in = o->add;
    }
    return in;
}

/* Whether the surface takes the pointer at (x, y), its own pixels: inside
   its buffer and its input region. */
static int surface_takes_pointer(const struct bc_surface *surface, int32_t w, int32_t h, double x,
                                 double y)
{
    if (x < 0 || y < 0 || x >= w || y >= h) return 0;
    return surface->input_all || region_contains(&surface->input, x, y);
}

/* ---- the subsurface section: helpers ----

   A subsurface is a picture of its own, as a popup is: `WINDOW sub <id>
   <parent> <x> <y> <w> <h> above|below`, its frames under <id>, the
   desktop placing it at its offset in the top-level's surface pixels
   (docs/api.md, "Subsurfaces"). The tree under a top-level is flattened:
   <parent> is always the top-level, the offset the sum of the positions
   down to it, and the lines go bottom to top, `below` for those under the
   top-level's own picture. */

/* The picture a surface's buffers are frames of: its window, popup or
   subsurface; NULL for none (a cursor). */
static struct bc_xdg *surface_pic(struct bc_surface *surface)
{
    return surface->xdg ? surface->xdg : surface->sub;
}

/* The window a subsurface's tree is flattened onto -- its top-level, or the
   popup it is drawn in (Firefox draws a menu's contents in a subsurface of
   the popup) -- and its offset in that window's surface pixels; NULL when
   its chain reaches neither (a parent gone, no role yet). */
static struct bc_xdg *sub_root(const struct bc_xdg *sub, int32_t *ox, int32_t *oy)
{
    int32_t x = 0, y = 0;
    while (sub && sub->subsurface) {
        struct bc_surface *p = sub->sub_parent;
        x += sub->sx;
        y += sub->sy;
        if (p == NULL) return NULL;
        if (p->xdg) {
            if (ox) *ox = x;
            if (oy) *oy = y;
            return window_is_toplevel(p->xdg) || window_is_popup(p->xdg) ? p->xdg : NULL;
        }
        sub = p->sub;
    }
    return NULL;
}

/* The top-level a surface's input belongs to: its own, a popup's or a
   subsurface's top-level; NULL for none. */
static struct bc_xdg *surface_window(struct bc_surface *surface)
{
    struct bc_xdg *x;
    if (surface == NULL) return NULL;
    x = surface->sub ? sub_root(surface->sub, NULL, NULL) : surface->xdg;
    while (window_is_popup(x) && x->parent) x = x->parent;
    return window_is_toplevel(x) ? x : NULL;
}

/* ---- the program scale (ADR 0242) ----

   Every number on the frame channel is a desktop pixel; a program draws in
   its logical pixels at its tree's scale. Stored state stays logical
   (geometry, offsets, shown sizes, the view, limits) and is converted where
   a line is written or read (blit_compositor_wire.h's bc_scale_*), with the
   scale of the window's top-level: a Wayland top-level takes its display's
   when it is announced, and another when its display's scale changes or
   it moves to a display of another scale -- told and configured at once,
   applied at the program's acknowledging commit (window_scale_follow,
   window_scale_apply); X windows are always 1. */

/* An output's program scale in 120ths: 120 without one. */
static uint32_t output_scale_n(const struct bc_output *o)
{
    return o ? bc_scale_n(o->scale_pct) : BC_SCALE_ONE;
}

/* The top-level whose scale a picture takes: its own, a popup's down its
   chain, a subsurface's root's, the drag icon's dragging window's. */
static struct bc_xdg *pic_top(struct bc_xdg *x)
{
    if (x && x->server && x == x->server->dragout.icon_pic) x = x->server->dragout.window;
    if (x && x->subsurface) x = sub_root(x, NULL, NULL);
    while (x && window_is_popup(x) && x->parent) x = x->parent;
    return x;
}

/* The scale a picture's lines are converted with: 120 for X and for a
   tree not placed yet. */
static uint32_t pic_scale_n(struct bc_xdg *x)
{
    struct bc_xdg *top = pic_top(x);
    if (top == NULL || top->xwin || top->scale_n == 0) return BC_SCALE_ONE;
    return top->scale_n;
}

/* The scale a surface's program is told: its tree's once placed (a drag
   icon's, the dragging window's), the one it is configured at (conf_n:
   during a change, the new one); before
   that (a fractional object made before the first commit) the display a
   new window goes to; always 120 for the compositor's own Xwayland. */
static uint32_t surface_scale_n(struct bc_surface *surface)
{
    struct bc_server *s = surface->server;
    /* A drag icon has no picture of its own here: its dragging window's. */
    struct bc_xdg *top = pic_top(surface->dragicon && s->dragout.icon == surface ? s->dragout.window
                                                                                 : surface_pic(surface));
    if (s->x.client && wl_resource_get_client(surface->resource) == s->x.client) return BC_SCALE_ONE;
    if (top && (top->xwin || top->conf_n)) return top->xwin ? BC_SCALE_ONE : top->conf_n;
    return output_scale_n(output_default(s));
}

/* wl_surface.preferred_buffer_scale (ceil(S), wl_surface v6) and
   wp_fractional_scale_v1.preferred_scale (n), each when it is not what the
   surface was last told (the whole number may stay when n changes). */
static void surface_scale_tell(struct bc_surface *surface)
{
    uint32_t n = surface_scale_n(surface);
#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
    if ((surface->told_n == 0 || bc_scale_int(surface->told_n) != bc_scale_int(n)) &&
        wl_resource_get_version(surface->resource) >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION)
        wl_surface_send_preferred_buffer_scale(surface->resource, bc_scale_int(n));
#endif
    surface->told_n = n;
    if (surface->frac && surface->frac_n != n) {
        wp_fractional_scale_v1_send_preferred_scale(surface->frac, n);
        surface->frac_n = n;
    }
}

/* Synchronized, by its own mode or an ancestor's (wl_subsurface). */
static int sub_effectively_sync(const struct bc_xdg *sub)
{
    while (sub) {
        if (sub->sync) return 1;
        sub = sub->sub_parent ? sub->sub_parent->sub : NULL;
    }
    return 0;
}

/* One subsurface of a top-level's flattened tree, bottom to top. */
struct bc_sub_at {
    struct bc_xdg *sub;
    int32_t x, y;
    int above;
};
#define BC_SUBS_MAX 64

static int subs_walk(struct bc_surface *surface, int32_t ox, int32_t oy, int above, int top,
                     struct bc_sub_at *out, int n)
{
    struct wl_list *node;
    for (node = surface->subs.next; node != &surface->subs; node = node->next) {
        struct bc_xdg *c;
        if (node == &surface->self) {
            if (top) above = 1;
            continue;
        }
        c = wl_container_of(node, c, sub_link);
        /* A subsurface shows only while it and every one above it in the
           tree is mapped. */
        if (!c->mapped || c->surface == NULL) continue;
        if (n < BC_SUBS_MAX) {
            out[n].sub = c;
            out[n].x = ox + c->sx;
            out[n].y = oy + c->sy;
            out[n].above = above;
        }
        ++n;
        n = subs_walk(c->surface, ox + c->sx, oy + c->sy, above, 0, out, n);
    }
    return n;
}

/* The top-level's shown subsurfaces, bottom to top. */
static int subs_collect(struct bc_xdg *root, struct bc_sub_at *out)
{
    int n;
    if (root == NULL || root->surface == NULL) return 0;
    n = subs_walk(root->surface, 0, 0, 0, 1, out, 0);
    return n < BC_SUBS_MAX ? n : BC_SUBS_MAX;
}

/* The refresh a surface's frames are paced at: its display's, 60 Hz
   until it is on one or when the display's is unknown (a layout's 0). */
static uint32_t surface_refresh_mhz(struct bc_surface *surface)
{
    struct bc_xdg *x = surface_pic(surface);
    return x && x->output && x->output->refresh_mhz ? x->output->refresh_mhz : 60000u;
}

static void feedback_discard(struct wl_list *list)
{
    struct wl_resource *r, *next;
    wl_resource_for_each_safe(r, next, list) {
        wp_presentation_feedback_send_discarded(r);
        wl_resource_destroy(r);
    }
}

static void feedback_presented(struct bc_surface *surface)
{
    struct wl_resource *r, *next, *out;
    struct timespec ts;
    uint32_t mhz = surface_refresh_mhz(surface);
    struct bc_output *o = surface_pic(surface) ? surface_pic(surface)->output : NULL;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    wl_resource_for_each_safe(r, next, &surface->feedback) {
        if (o && (out = output_resource(o, wl_resource_get_client(r))) != NULL)
            wp_presentation_feedback_send_sync_output(r, out);
        wp_presentation_feedback_send_presented(r, (uint32_t)((uint64_t)ts.tv_sec >> 32),
                                                (uint32_t)ts.tv_sec, (uint32_t)ts.tv_nsec,
                                                (uint32_t)(1000000000000ull / mhz), 0, 0, 0);
        wl_resource_destroy(r);
    }
}

/* Answers the due callbacks if a refresh has passed since the last answer,
   else arms the timer for the rest of it. */
static void frames_pace(struct bc_surface *surface)
{
    uint64_t period = 1000000000ull / surface_refresh_mhz(surface), now = now_us();
    if (wl_list_empty(&surface->due)) return;
    if (now - surface->last_done_us >= period) {
        surface->last_done_us = now;
        callbacks_done(&surface->due);
        return;
    }
    if (surface->pace == NULL)
        return;
    wl_event_source_timer_update(surface->pace,
                                 (int)((period - (now - surface->last_done_us) + 999) / 1000));
}

static int frames_pace_timer(void *data)
{
    frames_pace(data);
    return 0;
}

/* Blit has taken the surface's committed frame. While the channel is down
   nothing is shown: the frame is kept (the restart section), its feedback
   discarded, and its callbacks are answered as they would be, at the
   output's refresh, so the program does not freeze. */
static void frames_taken(struct bc_surface *surface)
{
    if (surface == NULL) return;
    if (surface->server->link == BC_LINK_UP) feedback_presented(surface);
    else feedback_discard(&surface->feedback);
    wl_list_insert_list(surface->due.prev, &surface->frames);
    wl_list_init(&surface->frames);
    frames_pace(surface);
}

enum { BC_SENT_NONE = 0, BC_SENT_COPY, BC_SENT_HELD };

/* A dmabuf commit: FRM3, held until Blit's `FRAME release`, unless the peer
   refused dmabuf on this connection, when it is copied as FRM1. */
static int send_dmabuf(struct bc_xdg *x, struct bc_dmabuf *b)
{
    struct bc_server *s = x->server;
    struct bc_hold *h;
    uint64_t seq;
    if (s->wire.dmabuf && !s->wire.refused) {
        int older = 0;
        wl_list_for_each(h, &s->holds, link)
            if (h->id == x->id) older = 1;
        h = calloc(1, sizeof(*h));
        seq = h ? bc_wire_send_dmabuf(&s->wire, x->id, (uint32_t)b->width, (uint32_t)b->height,
                                      b->format, b->modifier, b->planes, b->fds, b->offsets,
                                      b->strides)
                : 0;
        if (seq != 0) {
            h->id = x->id;
            h->sequence = seq;
            h->buffer = b;
            ++b->holds;
            wl_list_insert(s->holds.prev, &h->link);
            /* The newest frame is this one, not a copy. */
            kept_set(x, NULL);
            /* Taken at once when Blit holds nothing else of the window,
               else at the `FRAME release` of the frame before it. */
            if (!older) frames_taken(x->surface);
            return BC_SENT_HELD;
        }
        free(h);
        logf_("window %u: FRM3 not sent (%s); copying", x->id, s->wire.last_error);
    }
    /* Refused now, and no copy can be made: the newest frame waits for the
       next try (BcWire.refused), the one it replaces given back. */
    if (s->wire.dmabuf && s->wire.refused && !dmabuf_copyable(b)) {
        h = calloc(1, sizeof(*h));
        if (h == NULL) return BC_SENT_NONE;
        h->id = x->id;
        h->buffer = b;
        ++b->holds;
        wl_list_insert(s->holds.prev, &h->link);
        keep_newest(x, h);
        frames_taken(x->surface);
        return BC_SENT_HELD;
    }
    if (dmabuf_copy(x, b) != 0) {
        logf_("window %u: a dmabuf frame not shown: %s", x->id, s->wire.last_error);
        return BC_SENT_NONE;
    }
    frames_taken(x->surface);
    return BC_SENT_COPY;
}

/* A commit while the channel is down: kept as the window's newest frame,
   and only it -- a copy for wl_shm, the buffer itself for a dmabuf (a hold
   of sequence 0), the frame before given back to the client at once so a
   program drawing on into a full pool does not stall. */
static int keep_buffer(struct bc_xdg *x, struct wl_shm_buffer *shm, struct bc_dmabuf *dmabuf)
{
    struct bc_server *s = x->server;
    int rc;
    if (dmabuf) {
        struct bc_hold *h = calloc(1, sizeof(*h)), *other, *next;
        if (h == NULL) return BC_SENT_NONE;
        h->id = x->id;
        h->buffer = dmabuf;
        ++dmabuf->holds;
        /* Held before the one it replaces is given back: a buffer committed
           again is not released while it is kept. */
        wl_list_for_each_safe(other, next, &s->holds, link)
            if (other->id == x->id) hold_end(other);
        wl_list_insert(s->holds.prev, &h->link);
        kept_set(x, NULL);
        frames_taken(x->surface);
        return BC_SENT_HELD;
    }
    wl_shm_buffer_begin_access(shm);
    rc = window_copy(x, wl_shm_buffer_get_data(shm), (uint32_t)wl_shm_buffer_get_width(shm),
                     (uint32_t)wl_shm_buffer_get_height(shm), (uint32_t)wl_shm_buffer_get_stride(shm),
                     wl_shm_buffer_get_format(shm));
    wl_shm_buffer_end_access(shm);
    if (rc != 0) {
        logf_("window %u: a frame not kept: %s", x->id, s->wire.last_error);
        return BC_SENT_NONE;
    }
    holds_end_id(s, x->id);
    frames_taken(x->surface);
    return BC_SENT_COPY;
}

/* A buffer's size in pixels: wl_shm or linux-dmabuf. 0 when neither. */
static int vp_buffer_size(struct wl_resource *buffer, int32_t *w, int32_t *h)
{
    struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
    struct bc_dmabuf *dmabuf = shm ? NULL : dmabuf_from_buffer(buffer);
    if (shm) { *w = wl_shm_buffer_get_width(shm); *h = wl_shm_buffer_get_height(shm); return 1; }
    if (dmabuf) { *w = dmabuf->width; *h = dmabuf->height; return 1; }
    return 0;
}

/* The committed buffer as one frame of the window's picture: BC_SENT_HELD
   for an FRM3 Blit now holds, BC_SENT_COPY for a copy (the buffer is the
   client's again), BC_SENT_NONE when nothing was sent. */
static int send_buffer(struct bc_xdg *x, struct bc_surface *surface, struct wl_resource *buffer)
{
    struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
    struct bc_dmabuf *dmabuf = dmabuf_from_buffer(buffer);
    int rc;
    if (shm == NULL && dmabuf == NULL) {
        logf_("window %u: a buffer of an unknown kind, not shown", x ? x->id : 0);
        return BC_SENT_NONE;
    }
    if (x == NULL || x->id == 0 || !x->server->wire.window)
        return BC_SENT_NONE;
    if (x->server->link != BC_LINK_UP) return keep_buffer(x, shm, dmabuf);
    if (dmabuf) return send_dmabuf(x, dmabuf);
    wl_shm_buffer_begin_access(shm);
    rc = window_copy(x, wl_shm_buffer_get_data(shm), (uint32_t)wl_shm_buffer_get_width(shm),
                     (uint32_t)wl_shm_buffer_get_height(shm), (uint32_t)wl_shm_buffer_get_stride(shm),
                     wl_shm_buffer_get_format(shm));
    wl_shm_buffer_end_access(shm);
    if (rc != 0) {
        logf_("window %u: frame not sent: %s", x->id, x->server->wire.last_error);
        return BC_SENT_NONE;
    }
    frames_taken(surface);
    return BC_SENT_COPY;
}

/* ---- wl_surface ---- */

static void pending_buffer_gone(struct wl_listener *listener, void *data)
{
    struct bc_surface *surface = wl_container_of(listener, surface, pending_buffer_destroy);
    (void)data;
    wl_list_remove(&surface->pending_buffer_destroy.link);
    wl_list_init(&surface->pending_buffer_destroy.link);
    surface->pending_buffer = NULL;
}

static void set_pending_buffer(struct bc_surface *surface, struct wl_resource *buffer)
{
    if (surface->pending_buffer) {
        wl_list_remove(&surface->pending_buffer_destroy.link);
        wl_list_init(&surface->pending_buffer_destroy.link);
    }
    surface->pending_buffer = buffer;
    if (buffer)
        wl_resource_add_destroy_listener(buffer, &surface->pending_buffer_destroy);
}

static void surface_attach(struct wl_client *client, struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    (void)client;
    set_pending_buffer(surface, buffer);
    surface->pending_attach = 1;
    /* A position change (the drag icon's); version 5 says it by offset. */
    if (wl_resource_get_version(resource) < 5) {
        surface->pending_ox += x;
        surface->pending_oy += y;
    }
}

static void surface_damage(struct wl_client *client, struct wl_resource *resource, int32_t x,
                           int32_t y, int32_t w, int32_t h)
{
    /* Every frame is a whole one: damage is not needed. */
    (void)client; (void)resource; (void)x; (void)y; (void)w; (void)h;
}

static void callback_unlink(struct wl_resource *resource)
{
    unlink_resource(resource);
}

static void surface_frame(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (cb == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(cb, NULL, NULL, callback_unlink);
    wl_list_insert(surface->pending_frames.prev, wl_resource_get_link(cb));
}

static void surface_opaque_region(struct wl_client *client, struct wl_resource *resource,
                                  struct wl_resource *region)
{
    (void)client; (void)resource; (void)region;
}

/* Pending until the surface's state is applied (its commit, or its
   parent's for a synchronized subsurface). NULL is all of the surface. */
static void surface_input_region(struct wl_client *client, struct wl_resource *resource,
                                 struct wl_resource *region)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    surface->pending_input_set = 1;
    surface->pending_input_all = region == NULL;
    if (region == NULL) region_clear(&surface->pending_input);
    else if (region_copy(&surface->pending_input, wl_resource_get_user_data(region)) != 0)
        wl_client_post_no_memory(client);
}

static int sub_apply_buffer(struct bc_xdg *sub, struct wl_resource *buffer, int attached);
static void subs_parent_applied(struct bc_surface *parent);

/* A committed buffer as a frame of a window or popup of either kind: sent
   (send_buffer's result), and the picture mapped at the buffer's size. */
/* ---- the drag's icon (0.3.123, agreed with Hibr) ----

   A program's start_drag may name an icon surface: `WINDOW dragicon <id>
   o<n> <dx> <dy>` after its `CLIP dragout`, <dx> <dy> its top-left from the
   pointer's hot spot (the protocol's: 0,0 at first, moved by attach's
   dx/dy or offset, said again when they change), its frames FRM1 copies at
   most BC_DRAGICON_MAX a side -- scaled down, aspect kept, here, where the
   buffer is (Hibr's ask: it cannot scale a frame without copying it) --
   and `WINDOW gone <id>` at the drag's end or the icon's. A dmabuf icon
   goes as FRM3, no copy, when within the bound; past it a linear one is
   read and scaled as shared memory is, and a tiled one -- which no CPU can
   read -- goes as FRM3 at its size, for Blit's GPU to draw at the size the
   desktop places it. An X program's icon is its own override-redirect
   window of type _NET_WM_WINDOW_TYPE_DND (GTK's, Qt's), its place from the
   pointer the program's own: where the window stood at each XdndPosition,
   from the position that message gives (xdrag_position). */

#define BC_DRAGICON_MAX 256

static void surface_view(struct bc_surface *surface);
static void view_say(struct bc_xdg *x);
static int view_wire(struct bc_xdg *x, int32_t *out);

/* An area average of `w` x `h` 32-bit pixels into `nw` x `nh`. */
static void dragicon_scale(const unsigned char *src, uint32_t w, uint32_t h, uint32_t stride, uint32_t *dst,
                           uint32_t nw, uint32_t nh)
{
    uint32_t dx, dy;
    for (dy = 0; dy < nh; ++dy) {
        uint32_t y0 = dy * h / nh, y1 = (dy + 1) * h / nh;
        if (y1 <= y0) y1 = y0 + 1;
        for (dx = 0; dx < nw; ++dx) {
            uint32_t x0 = dx * w / nw, x1 = (dx + 1) * w / nw, y, x, n = 0;
            uint64_t c[4] = {0, 0, 0, 0};
            if (x1 <= x0) x1 = x0 + 1;
            for (y = y0; y < y1; ++y) {
                const uint32_t *row = (const uint32_t *)(src + (size_t)y * stride);
                for (x = x0; x < x1; ++x) {
                    uint32_t p = row[x];
                    c[0] += p & 0xff;
                    c[1] += (p >> 8) & 0xff;
                    c[2] += (p >> 16) & 0xff;
                    c[3] += p >> 24;
                    ++n;
                }
            }
            dst[(size_t)dy * nw + dx] = (uint32_t)(c[0] / n) | (uint32_t)(c[1] / n) << 8 |
                                        (uint32_t)(c[2] / n) << 16 | (uint32_t)(c[3] / n) << 24;
        }
    }
}

/* Its offset in desktop pixels with the dragging window's scale (ADR 0242). */
static void dragicon_say(struct bc_server *s)
{
    uint32_t n = pic_scale_n(s->dragout.window);
    bc_wire_line(&s->wire, "WINDOW dragicon %u o%u %d %d", s->dragout.icon_id, s->dragout.n,
                 bc_scale_edge(s->dragout.ix, n), bc_scale_edge(s->dragout.iy, n));
}

/* The drag's end, or its icon's: gone. */
static void dragicon_end(struct bc_server *s)
{
    if (s->dragout.icon_id) {
        holds_end_id(s, s->dragout.icon_id);         /* its dmabuf frames the client's again */
        bc_wire_line(&s->wire, "WINDOW gone %u", s->dragout.icon_id);
    }
    if (s->dragout.icon_pic) {
        kept_set(s->dragout.icon_pic, NULL);
        free(s->dragout.icon_pic);
    }
    if (s->dragout.icon) s->dragout.icon->dragicon = 0;
    s->dragout.icon = NULL;
    s->dragout.icon_pic = NULL;
    s->dragout.icon_id = 0;
}

/* `surface` becomes the drag's icon, at <ix> <iy> from the hot spot. */
static void dragicon_begin(struct bc_server *s, struct bc_surface *surface, int32_t ix, int32_t iy)
{
    struct bc_xdg *pic = calloc(1, sizeof(*pic));
    if (pic == NULL) return;
    pic->server = s;
    pic->surface = surface;
    pic->kept.fd = -1;
    surface->dragicon = 1;
    s->dragout.icon = surface;
    s->dragout.icon_pic = pic;
    s->dragout.icon_id = pic->id = bc_wire_new_id(&s->wire);
    s->dragout.ix = ix;
    s->dragout.iy = iy;
    dragicon_say(s);
    surface_scale_tell(surface);      /* the dragging window's scale (ADR 0242) */
}

/* The view's buffer rectangle (v[0..3]) inside the w x h buffer it is
   read from, at both ends (security review SR-15). */
static void dragicon_crop(int32_t *v, uint32_t w, uint32_t h)
{
    int64_t lim[2] = {w, h};
    int i;
    for (i = 0; i < 2; ++i) {
        if (v[2 + i] < 1) v[2 + i] = 1;
        if (v[2 + i] > lim[i]) v[2 + i] = (int32_t)lim[i];
        if (v[i] < 0) v[i] = 0;
        if (v[i] > lim[i] - v[2 + i]) v[i] = (int32_t)(lim[i] - v[2 + i]);
    }
}

static void dragicon_size(uint32_t w, uint32_t h, uint32_t *nw, uint32_t *nh)
{
    *nw = w;
    *nh = h;
    if (w <= BC_DRAGICON_MAX && h <= BC_DRAGICON_MAX) return;
    if (w >= h) { *nw = BC_DRAGICON_MAX; *nh = h * BC_DRAGICON_MAX / w; }
    else { *nh = BC_DRAGICON_MAX; *nw = w * BC_DRAGICON_MAX / h; }
    if (*nw == 0) *nw = 1;
    if (*nh == 0) *nh = 1;
}

/* A linear dmabuf icon past the bound: read between its fences, scaled. */
static int dragicon_dmabuf_scaled(struct bc_server *s, struct bc_surface *surface, struct bc_dmabuf *b)
{
    struct dma_buf_sync sync;
    size_t bytes = (size_t)b->offsets[0] + (size_t)b->strides[0] * (size_t)b->height;
    uint32_t nw, nh, format = b->format == BC_FOURCC_XR24 ? BC_SHM_XRGB8888
                                : b->format == BC_FOURCC_AR24 ? BC_SHM_ARGB8888 : b->format;
    uint32_t *small;
    unsigned char *map;
    int rc, cut;
    int32_t v[6];
    /* Its view in desktop pixels (ADR 0242), bounded there. */
    view_wire(s->dragout.icon_pic, v);
    dragicon_crop(v, (uint32_t)b->width, (uint32_t)b->height);
    dragicon_size((uint32_t)v[4], (uint32_t)v[5], &nw, &nh);
    map = mmap(NULL, bytes, PROT_READ, MAP_SHARED, b->fds[0], 0);
    if (map == MAP_FAILED) return send_dmabuf(s->dragout.icon_pic, b);
    if ((small = malloc((size_t)nw * nh * 4)) == NULL) {
        munmap(map, bytes);
        return BC_SENT_NONE;
    }
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    ioctl(b->fds[0], DMA_BUF_IOCTL_SYNC, &sync);
    /* Its viewport's crop and size (Gitea #159), bounded; the read guarded
       (SR-14). */
    bc_guard_begin(map, bytes);
    dragicon_scale(map + b->offsets[0] + (size_t)v[1] * b->strides[0] + (size_t)v[0] * 4, (uint32_t)v[2],
                   (uint32_t)v[3], b->strides[0], small, nw, nh);
    cut = bc_guard_end();
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ioctl(b->fds[0], DMA_BUF_IOCTL_SYNC, &sync);
    munmap(map, bytes);
    if (cut) {
        free(small);
        dmabuf_cut(b, s->wire.last_error, sizeof(s->wire.last_error));
        return BC_SENT_NONE;
    }
    rc = bc_wire_send_shm(&s->wire, s->dragout.icon_id, small, nw, nh, nw * 4, format);
    free(small);
    if (rc != 0) return BC_SENT_NONE;
    frames_taken(surface);
    return BC_SENT_COPY;
}

static int dragicon_apply(struct bc_surface *surface, struct wl_resource *buffer, int attached)
{
    struct bc_server *s = surface->server;
    struct wl_shm_buffer *shm;
    uint32_t w, h, nw, nh, format;
    int32_t v[6];
    int rc, on;
    if (s->dragout.icon != surface || s->dragout.icon_id == 0) return BC_SENT_NONE;
    if (surface->pending_ox || surface->pending_oy) {
        s->dragout.ix += surface->pending_ox;
        s->dragout.iy += surface->pending_oy;
        dragicon_say(s);
    }
    if (!attached || buffer == NULL || s->dragout.icon_pic == NULL) return BC_SENT_NONE;
    /* Its view and the bound in desktop pixels, the dragging window's scale
       (ADR 0242): the same as its surface's at 100%. */
    on = view_wire(s->dragout.icon_pic, v);
    if ((shm = wl_shm_buffer_get(buffer)) == NULL) {
        struct bc_dmabuf *b = dmabuf_from_buffer(buffer);
        if (b == NULL) return BC_SENT_NONE;
        if ((on || b->width > BC_DRAGICON_MAX || b->height > BC_DRAGICON_MAX) &&
            dmabuf_copyable(b))
            return dragicon_dmabuf_scaled(s, surface, b);
        /* Tiled, not readable here: its frame as it is, and the view, for
           the desktop to show it by (as a window's). */
        view_say(s->dragout.icon_pic);
        return send_dmabuf(s->dragout.icon_pic, b);
    }
    w = (uint32_t)wl_shm_buffer_get_width(shm);
    h = (uint32_t)wl_shm_buffer_get_height(shm);
    format = wl_shm_buffer_get_format(shm);
    if (format != BC_SHM_ARGB8888 && format != BC_SHM_XRGB8888) return BC_SENT_NONE;
    /* Rows of whole pixels (libwayland checks less), the view inside them
       (security review SR-15). */
    if ((uint64_t)(uint32_t)wl_shm_buffer_get_stride(shm) < (uint64_t)w * 4) return BC_SENT_NONE;
    dragicon_crop(v, w, h);
    /* Its viewport's crop and size, or the buffer's (Gitea #159), bounded. */
    dragicon_size((uint32_t)v[4], (uint32_t)v[5], &nw, &nh);
    wl_shm_buffer_begin_access(shm);
    if (!on && nw == w && nh == h) {
        rc = bc_wire_send_shm(&s->wire, s->dragout.icon_id, wl_shm_buffer_get_data(shm), w, h,
                              (uint32_t)wl_shm_buffer_get_stride(shm), format);
    } else {
        uint32_t *small = malloc((size_t)nw * nh * 4);
        rc = -1;
        if (small) {
            uint32_t stride = (uint32_t)wl_shm_buffer_get_stride(shm);
            dragicon_scale((const unsigned char *)wl_shm_buffer_get_data(shm) + (size_t)v[1] * stride +
                               (size_t)v[0] * 4,
                           (uint32_t)v[2], (uint32_t)v[3], stride, small, nw, nh);
            rc = bc_wire_send_shm(&s->wire, s->dragout.icon_id, small, nw, nh, nw * 4, format);
            free(small);
        }
    }
    wl_shm_buffer_end_access(shm);
    if (rc != 0) return BC_SENT_NONE;
    frames_taken(surface);
    return BC_SENT_COPY;
}

static int picture_frame(struct bc_xdg *x, struct bc_surface *surface, struct wl_resource *buffer)
{
    int sent;
    x->shown_w = surface->view[4];
    x->shown_h = surface->view[5];
    view_say(x);
    sent = send_buffer(x, surface, buffer);
    x->mapped = 1;
    x->hidden = 0;
    return sent;
}
static void sub_cache(struct bc_xdg *sub, struct wl_resource *buffer, int attached);
static void sub_apply_cached(struct bc_xdg *sub);

/* A surface's new state applied: at its commit, or at its parent's for a
   synchronized subsurface (the state cached until then). `frames` and
   `feedback` are the callbacks and feedback committed with it. */
static void surface_apply(struct bc_surface *surface, struct wl_resource *buffer, int attached,
                          struct wl_list *frames, struct wl_list *feedback)
{
    struct bc_xdg *x = surface->xdg, *sub = surface->sub, *pic = surface_pic(surface);
    int32_t dv[6];
    int sent = 0;

    /* The frame callbacks and feedback wait for Blit to take the next
       frame of this surface; feedback for a frame it never took is
       discarded once a newer buffer comes. */
    if (attached && buffer) {
        int32_t bw, bh;
        feedback_discard(&surface->feedback);
        if (vp_buffer_size(buffer, &bw, &bh)) {
            surface->buf_w = bw;
            surface->buf_h = bh;
        }
    }
    surface_view(surface);
    /* ADR 0242 step 3: the commit after its program acknowledged a
       configure at a new scale takes it, before anything of it is said. */
    if (x && x->toplevel && x->scale_next) window_scale_apply(x);
    if (!(attached && buffer) && pic && pic->mapped && pic->id && surface->buf_w > 0 &&
        (pic->shown_w != surface->view[4] || pic->shown_h != surface->view[5] ||
         view_wire(pic, dv) != pic->view_said ||
         (pic->view_said && memcmp(pic->view_sent, dv, sizeof(pic->view_sent)) != 0))) {
        /* Its viewport or scale changed with no new buffer: the frame it
           has, shown the new way. */
        pic->shown_w = surface->view[4];
        pic->shown_h = surface->view[5];
        if (pic->subsurface) {
            struct bc_xdg *root = sub_root(pic, NULL, NULL);
            if (root) subs_show(root, pic, 0);
        }
        view_say(pic);
    }
    wl_list_insert_list(surface->frames.prev, frames);
    wl_list_init(frames);
    wl_list_insert_list(surface->feedback.prev, feedback);
    wl_list_init(feedback);
    if (surface->pending_input_set) {
        surface->pending_input_set = 0;
        surface->input_all = surface->pending_input_all;
        if (!surface->input_all && region_copy(&surface->input, &surface->pending_input) != 0)
            surface->input_all = 1;
    }

    if (x && (x->toplevel || x->popup)) {
        int resay = x->toplevel && x->id && x->scale_resay;
        x->scale_resay = 0;
        if (x->pending_geometry) {
            int changed = x->gx != x->pgx || x->gy != x->pgy || x->gw != x->pgw || x->gh != x->pgh;
            x->gx = x->pgx; x->gy = x->pgy; x->gw = x->pgw; x->gh = x->pgh;
            x->pending_geometry = 0;
            /* The window inside its buffer (ADR 0229): its shadows outside. */
            if ((changed || resay) && x->toplevel && x->id) send_geometry(x);
            /* Its popups' surfaces are placed by it, and a popup's own by
               its own (popup_offset): said again where it moved. */
            if (changed && x->id) popups_resay(x);
        } else if (resay && x->gw > 0 && x->gh > 0) {
            send_geometry(x);
        }
        if (x->toplevel && x->decor_dropped && !x->decoration) {
            x->decor_dropped = 0;
            if (x->decor_mode != 0 && x->decor_mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE) {
                x->decor_mode = 0;
                if (x->id) send_decor(x);
            }
        }
        if (x->toplevel && !window_set_limits(x, x->pmin_w, x->pmin_h, x->pmax_w, x->pmax_h) && resay &&
            (x->min_w || x->min_h || x->max_w || x->max_h))
            send_limits(x);
        if (attached && buffer && !x->acked) {
            wl_resource_post_error(x->resource, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                                   "a buffer committed before the first configure was acknowledged");
            return;
        }
        if (attached && buffer == NULL && x->mapped) {
            /* Unmapped: it starts again from an initial commit, configured
               again at the desktop's last size; the picture keeps its id,
               and its next frame shows it again. */
            logf_("window %u: unmapped by its client", x->id);
            if (x->id) bc_wire_line(&x->server->wire, "WINDOW hide %u", x->id);
            /* A hidden window has no frame to show again on a new channel. */
            kept_set(x, NULL);
            x->mapped = 0;
            x->hidden = 1;
            x->initial = 0;
            x->acked = 0;
            x->configured = 0;
        } else if (!x->initial) {
            x->initial = 1;
            if (x->toplevel) {
                if (x->id == 0 && x->server->wire.window)
                    announce_toplevel(x);
                else if (!x->server->wire.window)
                    logf_("a toplevel \"%s\" is not shown: the peer has no window=1", x->title);
                configure_if_ready(x);
            } else if (x->popup) {
                if (x->id == 0 && x->server->wire.window) announce_popup(x);
                xdg_popup_send_configure(x->popup, x->px, x->py, x->positioner.width,
                                         x->positioner.height);
                x->serial = wl_display_next_serial(x->server->display);
                xdg_surface_send_configure(x->resource, x->serial);
                x->configured = 1;
            }
        }
        if (attached && buffer) sent = picture_frame(x, surface, buffer);
    } else if (x && x->xwin) {
        /* An X toplevel: each buffer a frame. Xwayland unmaps a window by
           X's UnmapNotify (the X section), never by a NULL buffer. */
        if (attached && buffer) {
            sent = picture_frame(x, surface, buffer);
            if (sent != BC_SENT_NONE) x_frame_measure(x, surface);
        }
    } else if (surface->dragicon) {
        sent = dragicon_apply(surface, buffer, attached);
    } else if (sub) {
        sent = sub_apply_buffer(sub, buffer, attached);
    } else if (surface->role == BC_ROLE_XWAYLAND) {
        /* Not yet matched to its X window: held for its first frame. */
        sent = x_hold(surface, buffer, attached);
    }
    /* Copied or not shown (a cursor): the client's again. An FRM3 frame is
       the client's again at Blit's `FRAME release`. A frame nothing took
       still has its callbacks answered at the refresh, so a program
       waiting on them (EGL's swap) does not stall. */
    if (attached && buffer && sent != BC_SENT_HELD)
        wl_buffer_send_release(buffer);
    if (attached && buffer && sent == BC_SENT_NONE) {
        feedback_discard(&surface->feedback);
        frames_taken(surface);
    } else if (!attached && pic && pic->mapped && pic->id) {
        frames_taken(surface);
    }
    surface->pending_ox = surface->pending_oy = 0;
    /* Its subsurfaces' positions and synchronized state are applied with it. */
    subs_parent_applied(surface);
}

/* ---- wp_viewporter (0.3.115; crop and scale shown from 0.3.124) ----

   A surface's viewport: a source rectangle of its buffer and the size it
   is shown at, with the buffer's scale (wl_surface.set_buffer_scale) the
   surface's own pixels before either. Worked out at each apply
   (surface_view) and told to the desktop as `WINDOW view` (view_say),
   which draws the buffer rectangle at that size; the surface's size in
   its own pixels -- input, subsurface and popup placement -- is the shown
   size, not the buffer's (Gitea #159). The protocol's errors are kept:
   bad values, a source not a whole size with no destination, a source
   outside the surface, a viewport for a surface already gone. */

static int vp_buffer_size(struct wl_resource *buffer, int32_t *w, int32_t *h);

/* At commit: the pending viewport becomes the surface's, checked against
   the buffer. 0 when that was a protocol error (posted). */
static int viewport_commit(struct bc_surface *surface, struct wl_resource *buffer)
{
    int32_t bw = 0, bh = 0;
    int i;
    for (i = 0; i < 4; ++i) surface->vp_src[i] = surface->vp_pending_src[i];
    surface->vp_dst[0] = surface->vp_pending_dst[0];
    surface->vp_dst[1] = surface->vp_pending_dst[1];
    if (surface->vp_dst[0] == -1 && surface->vp_src[2] != wl_fixed_from_int(-1) &&
        ((surface->vp_src[2] & 0xff) || (surface->vp_src[3] & 0xff))) {
        wl_resource_post_error(surface->viewport, WP_VIEWPORT_ERROR_BAD_SIZE,
                               "a source not a whole size, and no destination");
        return 0;
    }
    if (buffer != NULL && vp_buffer_size(buffer, &bw, &bh)) {
        bw /= surface->pending_scale;
        bh /= surface->pending_scale;
    } else if (surface->buf_w > 0) {
        bw = surface->buf_w / surface->pending_scale;
        bh = surface->buf_h / surface->pending_scale;
    } else {
        return 1;
    }
    /* In 64 bits: x + w of two 24.8 values can pass 2^31 (security review
       SR-15). */
    if (surface->vp_src[2] != wl_fixed_from_int(-1) &&
        ((int64_t)surface->vp_src[0] + surface->vp_src[2] > (int64_t)bw * 256 ||
         (int64_t)surface->vp_src[1] + surface->vp_src[3] > (int64_t)bh * 256)) {
        wl_resource_post_error(surface->viewport, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                               "the source is outside the %dx%d surface", bw, bh);
        return 0;
    }
    return 1;
}

/* At apply: the buffer as shown (the struct's view), from the newest
   buffer's size, the committed scale and viewport. The source, in the
   surface's pixels (fixed point) times the scale, is rounded to whole
   buffer pixels: Blit's placements and crops are whole pixels. */
static void surface_view(struct bc_surface *surface)
{
    int32_t bw = surface->buf_w, bh = surface->buf_h, k = surface->scale > 0 ? surface->scale : 1;
    int32_t lw = bw / k, lh = bh / k, *v = surface->view;
    int src = surface->viewport && surface->vp_src[2] != wl_fixed_from_int(-1);
    int dst = surface->viewport && surface->vp_dst[0] != -1;
    if (bw <= 0 || bh <= 0) {
        surface->view_on = 0;
        return;
    }
    if (src) {
        /* Worked out in 64 bits and kept inside the buffer at both ends
           (security review SR-15): a rectangle past its edge is moved in,
           one larger than it is the whole of it. */
        int64_t r[4], lim[2] = {bw, bh};
        int i;
        for (i = 0; i < 2; ++i) {
            r[i] = (int64_t)surface->vp_src[i] * k / 256;
            r[2 + i] = ((int64_t)surface->vp_src[2 + i] * k + 128) / 256;
            if (r[2 + i] < 1) r[2 + i] = 1;
            if (r[2 + i] > lim[i]) r[2 + i] = lim[i];
            if (r[i] < 0) r[i] = 0;
            if (r[i] > lim[i] - r[2 + i]) r[i] = lim[i] - r[2 + i];
        }
        for (i = 0; i < 4; ++i) v[i] = (int32_t)r[i];
    } else {
        v[0] = v[1] = 0;
        v[2] = bw;
        v[3] = bh;
    }
    v[4] = dst ? surface->vp_dst[0] : src ? wl_fixed_to_int(surface->vp_src[2]) : lw;
    v[5] = dst ? surface->vp_dst[1] : src ? wl_fixed_to_int(surface->vp_src[3]) : lh;
    if (v[4] < 1) v[4] = 1;
    if (v[5] < 1) v[5] = 1;
    surface->view_on = v[0] != 0 || v[1] != 0 || v[2] != bw || v[3] != bh || v[4] != bw || v[5] != bh;
}

/* ADR 0242: the picture's view as the desktop is told it (out[6]): the
   buffer rectangle in buffer pixels shown at a size in desktop pixels --
   its edges' span from its logical offset in the picture it is drawn on (a
   subsurface's root, a popup's parent), at its tree's scale. Near
   identity is 1:1: a buffer its program drew for this scale (a fractional
   object, a viewport destination, or buffer scale ceil(S) at a whole S)
   within ceil(S) pixels of that span is shown at its own pixels, cropped
   where larger, its own size where smaller -- never stretched by a pixel.
   A top-level with no geometry over the desktop's size by the rounding is
   cropped to it (the excess cut from the right and bottom). Returns
   whether that is anything but the buffer at its pixels. At 120 it is
   the surface's own view, as before. */
static int view_wire(struct bc_xdg *x, int32_t *out)
{
    struct bc_surface *surface = x->surface;
    const int32_t *v = surface->view;
    uint32_t n = pic_scale_n(x);
    int32_t ox = 0, oy = 0, k, dw, dh, bw = surface->buf_w, bh = surface->buf_h;
    int one;
    memcpy(out, v, 6 * sizeof(*out));
    if (n == BC_SCALE_ONE || bw <= 0 || bh <= 0) return surface->view_on;
    if (x->subsurface) sub_root(x, &ox, &oy);
    else if (window_is_popup(x) && x->parent) popup_offset(x, &ox, &oy);
    k = bc_scale_int(n);
    dw = bc_scale_span(ox, v[4], n);
    dh = bc_scale_span(oy, v[5], n);
    one = (surface->frac || (surface->viewport && surface->vp_dst[0] != -1) ||
           (n % BC_SCALE_ONE == 0 && surface->scale == k)) &&
          abs(v[2] - dw) <= k && abs(v[3] - dh) <= k;
    if (one) {
        if (out[2] > dw) out[2] = dw;
        else dw = out[2];
        if (out[3] > dh) out[3] = dh;
        else dh = out[3];
    }
    if (window_is_toplevel(x) && x->size_told && !(x->gw > 0 && x->gh > 0)) {
        int32_t cw = scale_cut(dw, x->size_w, n), ch = scale_cut(dh, x->size_h, n);
        /* The buffer pixels that map to the desktop's size. */
        if (cw != dw) {
            int32_t sw = one ? cw : (int32_t)(((int64_t)cw * v[2] * 2 * BC_SCALE_ONE + (int64_t)v[4] * n) /
                                              (2 * (int64_t)v[4] * n));
            out[2] = sw < out[2] ? (sw < 1 ? 1 : sw) : out[2];
            dw = cw;
        }
        if (ch != dh) {
            int32_t sh = one ? ch : (int32_t)(((int64_t)ch * v[3] * 2 * BC_SCALE_ONE + (int64_t)v[5] * n) /
                                              (2 * (int64_t)v[5] * n));
            out[3] = sh < out[3] ? (sh < 1 ? 1 : sh) : out[3];
            dh = ch;
        }
    }
    out[4] = dw;
    out[5] = dh;
    return out[0] != 0 || out[1] != 0 || out[2] != bw || out[3] != bh || dw != bw || dh != bh;
}

/* `WINDOW view <id> <sx> <sy> <sw> <sh> <dw> <dh>` when the picture's view
   is not the one the desktop has, `WINDOW view <id> -` when it is back to
   the buffer at its pixels; after the picture is described (its WINDOW
   new, popup or sub) and before the frame it goes with. */
static void view_say(struct bc_xdg *x)
{
    struct bc_surface *surface = x->surface;
    int32_t dv[6];
    int on;
    if (surface == NULL || x->id == 0 || (x->subsurface && !x->sub_shown)) return;
    on = view_wire(x, dv);
    if (on == x->view_said && (!on || memcmp(x->view_sent, dv, sizeof(x->view_sent)) == 0)) return;
    if (on) {
        const int32_t *v = dv;
        bc_wire_line(&x->server->wire, "WINDOW view %u %d %d %d %d %d %d", x->id, v[0], v[1], v[2], v[3],
                     v[4], v[5]);
        memcpy(x->view_sent, v, sizeof(x->view_sent));
        if (!x->view_said)
            logf_("window %u: shown as %dx%d of its %dx%d buffer at %d,%d, at %dx%d", x->id, v[2], v[3],
                  surface->buf_w, surface->buf_h, v[0], v[1], v[4], v[5]);
    } else {
        bc_wire_line(&x->server->wire, "WINDOW view %u -", x->id);
    }
    x->view_said = on;
}

static void viewport_reset(struct bc_surface *surface)
{
    int i;
    for (i = 0; i < 4; ++i) surface->vp_pending_src[i] = surface->vp_src[i] = wl_fixed_from_int(-1);
    surface->vp_pending_dst[0] = surface->vp_pending_dst[1] = -1;
    surface->vp_dst[0] = surface->vp_dst[1] = -1;
}

static void viewport_destroyed(struct wl_resource *resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    if (surface == NULL) return;
    surface->viewport = NULL;
    viewport_reset(surface);
}

static void viewport_set_source(struct wl_client *client, struct wl_resource *resource, wl_fixed_t x,
                                wl_fixed_t y, wl_fixed_t w, wl_fixed_t h)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    wl_fixed_t none = wl_fixed_from_int(-1);
    (void)client;
    if (surface == NULL) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE, "the surface is gone");
        return;
    }
    if (x == none && y == none && w == none && h == none) {
        surface->vp_pending_src[0] = surface->vp_pending_src[1] = none;
        surface->vp_pending_src[2] = surface->vp_pending_src[3] = none;
        return;
    }
    if (x < 0 || y < 0 || w <= 0 || h <= 0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "a source of a negative or empty size");
        return;
    }
    surface->vp_pending_src[0] = x; surface->vp_pending_src[1] = y;
    surface->vp_pending_src[2] = w; surface->vp_pending_src[3] = h;
}

static void viewport_set_destination(struct wl_client *client, struct wl_resource *resource, int32_t w,
                                     int32_t h)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    (void)client;
    if (surface == NULL) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE, "the surface is gone");
        return;
    }
    if (w == -1 && h == -1) {
        surface->vp_pending_dst[0] = surface->vp_pending_dst[1] = -1;
        return;
    }
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "a destination of %dx%d", w, h);
        return;
    }
    surface->vp_pending_dst[0] = w;
    surface->vp_pending_dst[1] = h;
}

static const struct wp_viewport_interface viewport_impl = {
    .destroy = bc_destroy_request,
    .set_source = viewport_set_source,
    .set_destination = viewport_set_destination,
};

static void viewporter_get_viewport(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                                    struct wl_resource *surface_resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(surface_resource);
    struct wl_resource *r;
    if (surface->viewport) {
        wl_resource_post_error(resource, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS, "the surface has a viewport");
        return;
    }
    r = wl_resource_create(client, &wp_viewport_interface, wl_resource_get_version(resource), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &viewport_impl, surface, viewport_destroyed);
    surface->viewport = r;
    viewport_reset(surface);
}

static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = bc_destroy_request,
    .get_viewport = viewporter_get_viewport,
};

static void bind_viewporter(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wp_viewporter_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &viewporter_impl, data, NULL);
}

/* ---- wp_fractional_scale_manager_v1 (ADR 0242) ----

   A surface's preferred scale in 120ths: its tree's, said at once and when
   it changes (surface_scale_tell). A program that uses it draws its buffer
   at round(w * S) with a viewport destination of w (its logical size),
   which is shown at its own pixels (view_wire). One per surface: a second
   is the program's fractional_scale_exists. */
static void fractional_destroyed(struct wl_resource *resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    if (surface == NULL) return;
    surface->frac = NULL;
    surface->frac_n = 0;
}

static const struct wp_fractional_scale_v1_interface fractional_impl = {
    .destroy = bc_destroy_request,
};

static void fractional_get(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                           struct wl_resource *surface_resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(surface_resource);
    struct wl_resource *r;
    if (surface->frac) {
        wl_resource_post_error(resource, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                               "the surface has a fractional scale object");
        return;
    }
    r = wl_resource_create(client, &wp_fractional_scale_v1_interface, wl_resource_get_version(resource), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &fractional_impl, surface, fractional_destroyed);
    surface->frac = r;
    surface->frac_n = 0;
    surface_scale_tell(surface);
}

static const struct wp_fractional_scale_manager_v1_interface fractional_manager_impl = {
    .destroy = bc_destroy_request,
    .get_fractional_scale = fractional_get,
};

static void bind_fractional(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface,
                                               (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &fractional_manager_impl, data, NULL);
}

/* ---- zwp_idle_inhibit_manager_v1 (#171) ----
   A program asks that the screen not blank while one of its surfaces is
   shown (a video). Blit judges nothing: it tells a desktop that answered
   inhibit=1 which windows hold an inhibitor, `WINDOW inhibit <id> on|off`
   (gone implies off; said again on a new channel), and the desktop's saver
   decides with what it shows. */
struct bc_inhibitor {
    struct wl_resource *resource;
    struct bc_surface *surface;        /* NULL once its surface is gone */
    struct wl_list link;               /* bc_server.inhibitors */
};

/* Say the window's state if a desktop that runs the rule is connected and
   it differs from what was said. */
static void window_inhibit_update(struct bc_xdg *x)
{
    struct bc_server *s;
    struct bc_inhibitor *in;
    int on = 0;
    if (x == NULL) return;
    s = x->server;
    wl_list_for_each(in, &s->inhibitors, link)
        if (in->surface && surface_window(in->surface) == x) { on = 1; break; }
    if (!x->id || !s->wire.inhibit || on == x->inhibit_sent) return;
    x->inhibit_sent = on;
    bc_wire_line(&s->wire, "WINDOW inhibit %u %s", x->id, on ? "on" : "off");
    logf_("window %u: idle inhibit %s", x->id, on ? "on" : "off");
}

static void inhibitor_destroyed(struct wl_resource *resource)
{
    struct bc_inhibitor *in = wl_resource_get_user_data(resource);
    struct bc_xdg *x = in->surface ? surface_window(in->surface) : NULL;
    wl_list_remove(&in->link);
    free(in);
    window_inhibit_update(x);
}

static const struct zwp_idle_inhibitor_v1_interface inhibitor_impl = {
    .destroy = bc_destroy_request,
};

static void inhibit_manager_create(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                                   struct wl_resource *surface_resource)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_inhibitor *in = calloc(1, sizeof(*in));
    if (in == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    in->resource = wl_resource_create(client, &zwp_idle_inhibitor_v1_interface,
                                      wl_resource_get_version(resource), id);
    if (in->resource == NULL) {
        free(in);
        wl_client_post_no_memory(client);
        return;
    }
    in->surface = wl_resource_get_user_data(surface_resource);
    wl_list_insert(&s->inhibitors, &in->link);
    wl_resource_set_implementation(in->resource, &inhibitor_impl, in, inhibitor_destroyed);
    window_inhibit_update(surface_window(in->surface));
}

static const struct zwp_idle_inhibit_manager_v1_interface inhibit_manager_impl = {
    .destroy = bc_destroy_request,
    .create_inhibitor = inhibit_manager_create,
};

static void bind_inhibit_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zwp_idle_inhibit_manager_v1_interface,
                                               (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &inhibit_manager_impl, data, NULL);
}

static void surface_commit(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    struct bc_xdg *sub = surface->sub;
    struct wl_resource *buffer = surface->pending_buffer;
    int attached = surface->pending_attach;
    (void)client;
    surface->commit_us = now_us();
    if (surface->viewport && !viewport_commit(surface, buffer)) return;
    surface->scale = surface->pending_scale;
    set_pending_buffer(surface, NULL);
    surface->pending_attach = 0;
    /* An Xwayland surface's serial is applied with the commit, and may
       match it to its X window now (the X section). */
    if (surface->xwl_pending) x_surface_committed(surface);
    if (sub && sub_effectively_sync(sub)) {
        /* Synchronized: kept until the parent's commit applies it. */
        sub_cache(sub, buffer, attached);
        return;
    }
    if (sub && sub->cached) {
        /* Desynchronized with state still cached: applied as a whole. */
        sub_cache(sub, buffer, attached);
        sub_apply_cached(sub);
        return;
    }
    surface_apply(surface, buffer, attached, &surface->pending_frames, &surface->pending_feedback);
}

static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *resource,
                                         int32_t transform)
{
    (void)client; (void)resource;
    if (transform != WL_OUTPUT_TRANSFORM_NORMAL)
        logf_("a buffer transform %d is ignored (not composited)", transform);
}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *resource,
                                     int32_t scale)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    (void)client;
    /* At most BC_BUFFER_SCALE_MAX (security review SR-15): Blit's scales
       ask for 4 at most (ADR 0242). */
    if (scale < 1 || scale > BC_BUFFER_SCALE_MAX) {
        wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE, "scale %d (1 to %d)", scale,
                               BC_BUFFER_SCALE_MAX);
        return;
    }
    surface->pending_scale = scale;
}

static void surface_offset(struct wl_client *client, struct wl_resource *resource, int32_t x,
                           int32_t y)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    (void)client;
    surface->pending_ox += x;
    surface->pending_oy += y;
}

static const struct wl_surface_interface surface_impl = {
    .destroy = bc_destroy_request,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_opaque_region,
    .set_input_region = surface_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage,
    .offset = surface_offset,
};

static void surface_destroyed(struct wl_resource *resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(resource);
    {
        /* Its inhibitors outlive it, inert (#171): its window says off. */
        struct bc_inhibitor *in;
        struct bc_xdg *x = surface_window(surface);
        int had = 0;
        wl_list_for_each(in, &surface->server->inhibitors, link)
            if (in->surface == surface) { in->surface = NULL; had = 1; }
        if (had) window_inhibit_update(x);
    }
    if (surface->dragicon && surface->server->dragout.icon == surface) dragicon_end(surface->server);
    /* Its viewport outlives it, inert (no_surface on use); so does its
       fractional scale object. */
    if (surface->viewport) wl_resource_set_user_data(surface->viewport, NULL);
    if (surface->frac) wl_resource_set_user_data(surface->frac, NULL);
    set_pending_buffer(surface, NULL);
    callbacks_destroy(&surface->pending_frames);
    callbacks_destroy(&surface->frames);
    callbacks_destroy(&surface->due);
    feedback_discard(&surface->pending_feedback);
    feedback_discard(&surface->feedback);
    if (surface->pace) wl_event_source_remove(surface->pace);
    /* The focused surface going takes the keyboard away as any focus change
       does: every key still down released to its client, then the leave.
       Clearing the focus alone left the keys down -- in the compositor's
       state, so the next window got a stale Control, and in the client's:
       Xwayland kept them pressed and repeated them, so a Ctrl-D that ended
       one xterm was typed into every X window focused after it, which
       exited at once. Its resource is still valid here; the client sees
       the leave's surface as gone. */
    if (surface->server->kbd_focus == surface) keyboard_focus(surface->server, NULL);
    constraint_surface_gone(surface);
    if (surface->server->ptr_focus == surface) {
        surface->server->ptr_focus = NULL;
        surface->server->buttons_down = 0;
    }
    /* An X toplevel's picture goes with its surface (the X section). */
    x_surface_gone(surface);
    if (surface->xdg) {
        /* The role object outlived its surface (a client error, or the
           client's teardown order): the window is gone either way. */
        window_gone(surface->xdg);
        surface->xdg->surface = NULL;
    }
    if (surface->sub) {
        /* The wl_subsurface outlived its surface: unmapped, surfaceless. */
        window_gone(surface->sub);
        surface->sub->surface = NULL;
    }
    {
        /* Its subsurfaces lose their parent: unmapped (a parent's
           destruction unmaps its children). */
        struct wl_list *node, *next;
        for (node = surface->subs.next; node != &surface->subs; node = next) {
            struct bc_xdg *c;
            next = node->next;
            if (node == &surface->self) continue;
            c = wl_container_of(node, c, sub_link);
            if (c->mapped || c->id) window_gone(c);
            c->sub_parent = NULL;
            wl_list_remove(&c->sub_link);
            wl_list_init(&c->sub_link);
        }
    }
    if (surface->appmenu) wl_resource_set_user_data(surface->appmenu, NULL);
    region_clear(&surface->input);
    region_clear(&surface->pending_input);
    free(surface);
}

/* ---- wl_compositor ---- */

/* Regions: the input region decides which surface the pointer is over (a
   program routes a subsurface's input to its parent with an empty one,
   as Firefox does). Opacity is not used. */
static void region_add(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y,
                       int32_t w, int32_t h)
{
    if (region_add_op(wl_resource_get_user_data(resource), x, y, w, h, 1) != 0)
        wl_client_post_no_memory(client);
}

static void region_subtract(struct wl_client *client, struct wl_resource *resource, int32_t x,
                            int32_t y, int32_t w, int32_t h)
{
    if (region_add_op(wl_resource_get_user_data(resource), x, y, w, h, 0) != 0)
        wl_client_post_no_memory(client);
}

static void region_destroyed(struct wl_resource *resource)
{
    struct bc_region *r = wl_resource_get_user_data(resource);
    region_clear(r);
    free(r);
}

static const struct wl_region_interface region_impl = {
    .destroy = bc_destroy_request,
    .add = region_add,
    .subtract = region_subtract,
};

static void compositor_create_surface(struct wl_client *client, struct wl_resource *resource,
                                      uint32_t id)
{
    struct bc_surface *surface = calloc(1, sizeof(*surface));
    if (surface == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    surface->server = wl_resource_get_user_data(resource);
    surface->resource = wl_resource_create(client, &wl_surface_interface,
                                           wl_resource_get_version(resource), id);
    if (surface->resource == NULL) {
        free(surface);
        wl_client_post_no_memory(client);
        return;
    }
    surface->pending_scale = surface->scale = 1;
    wl_list_init(&surface->pending_frames);
    wl_list_init(&surface->frames);
    wl_list_init(&surface->due);
    wl_list_init(&surface->pending_feedback);
    wl_list_init(&surface->feedback);
    wl_list_init(&surface->subs);
    wl_list_insert(&surface->subs, &surface->self);
    surface->input_all = 1;
    surface->pace = wl_event_loop_add_timer(surface->server->loop, frames_pace_timer, surface);
    surface->pending_buffer_destroy.notify = pending_buffer_gone;
    wl_list_init(&surface->pending_buffer_destroy.link);
    wl_list_init(&surface->xwl_link);
    wl_list_init(&surface->xwl_held_destroy.link);
    wl_resource_set_implementation(surface->resource, &surface_impl, surface, surface_destroyed);
}

static void compositor_create_region(struct wl_client *client, struct wl_resource *resource,
                                     uint32_t id)
{
    struct bc_region *r = calloc(1, sizeof(*r));
    struct wl_resource *region = r ? wl_resource_create(client, &wl_region_interface, 1, id) : NULL;
    (void)resource;
    if (region == NULL) {
        free(r);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(region, &region_impl, r, region_destroyed);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wl_compositor_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &compositor_impl, data, NULL);
}

/* ---- the global menu (ADR 0229) ----

   A program that serves its menus over D-Bus (com.canonical.dbusmenu: Qt
   and KDE programs, GTK 3 with the appmenu module) says where with
   org_kde_kwin_appmenu: a service name and an object path for one of its
   surfaces. The compositor tells the desktop `WINDOW appmenu <id>
   <service> <path>` for that surface's top-level, when it is set, when the
   window is announced (again), and `- -` when the program releases it; the
   desktop reads the menus from the session bus and shows the focused
   window's in its bar. Names that are not D-Bus syntax are refused (they go
   on the wire as words). */

static int dbus_word(const char *s, int path)
{
    size_t n = strlen(s), i;
    if (n == 0 || n > 255 || (path && s[0] != '/') || strcmp(s, "-") == 0) return 0;
    for (i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
              (path ? c == '/' : (c == '.' || c == ':' || c == '-'))))
            return 0;
    }
    return 1;
}

static void appmenu_changed(struct bc_surface *sf)
{
    struct bc_xdg *x = sf->xdg && sf->xdg->toplevel ? sf->xdg : NULL;
    if (x) send_appmenu(x);
}

static void appmenu_set_address(struct wl_client *client, struct wl_resource *resource,
                                const char *service, const char *path)
{
    struct bc_surface *sf = wl_resource_get_user_data(resource);
    (void)client;
    if (sf == NULL) return;
    if (!dbus_word(service, 0) || !dbus_word(path, 1)) {
        logf_("appmenu: an address that is not D-Bus syntax is ignored");
        return;
    }
    if (strcmp(sf->appmenu_service, service) == 0 && strcmp(sf->appmenu_path, path) == 0) return;
    snprintf(sf->appmenu_service, sizeof(sf->appmenu_service), "%s", service);
    snprintf(sf->appmenu_path, sizeof(sf->appmenu_path), "%s", path);
    appmenu_changed(sf);
}

static void appmenu_destroyed(struct wl_resource *resource)
{
    struct bc_surface *sf = wl_resource_get_user_data(resource);
    if (sf == NULL) return;
    sf->appmenu = NULL;
    if (sf->appmenu_service[0]) {
        sf->appmenu_service[0] = sf->appmenu_path[0] = '\0';
        appmenu_changed(sf);
    }
}

static const struct org_kde_kwin_appmenu_interface appmenu_impl = {
    .set_address = appmenu_set_address,
    .release = bc_destroy_request,
};

static void appmenu_create(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                           struct wl_resource *surface_resource)
{
    struct bc_surface *sf = wl_resource_get_user_data(surface_resource);
    struct wl_resource *r = wl_resource_create(client, &org_kde_kwin_appmenu_interface,
                                               wl_resource_get_version(resource), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    /* One per surface: a second replaces the first's address. */
    if (sf->appmenu) wl_resource_set_user_data(sf->appmenu, NULL);
    sf->appmenu = r;
    wl_resource_set_implementation(r, &appmenu_impl, sf, appmenu_destroyed);
}

static const struct org_kde_kwin_appmenu_manager_interface appmenu_manager_impl = {
    .create = appmenu_create,
};

static void bind_appmenu_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &org_kde_kwin_appmenu_manager_interface,
                                               (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &appmenu_manager_impl, data, NULL);
}

/* ---- activation (xdg_activation_v1, ADR 0229) ----

   A program asks for one of its windows to have the focus with a token:
   it gets one (get_activation_token, then set_serial, set_app_id,
   set_surface, commit: the token is `done`), passes it on (to a program
   it launches, in XDG_ACTIVATION_TOKEN) or keeps it, and activate(token,
   surface) asks for that surface's toplevel: `WINDOW activate <id>
   xdg-activation` (window_ask_activate), the desktop's to grant. A token
   is 128 random bits, valid for BC_TOKEN_MS from its commit and once; the
   store keeps the newest BC_TOKENS (a newer one replaces the oldest). An
   unknown, used or expired token, or a surface that is no toplevel, asks
   for nothing (each kind logged once). The serial and surface a token is
   asked with are logged with it -- whether the serial is the newest press
   the compositor gave that client -- and decide nothing: the line has no
   word for them, and which asks to grant is the desktop's. */

#define BC_TOKEN_MS 30000u
enum { BC_ACT_LOGGED_UNKNOWN = 1u << 0, BC_ACT_LOGGED_EXPIRED = 1u << 1, BC_ACT_LOGGED_NOT_TOPLEVEL = 1u << 2 };

struct bc_token_request {
    struct bc_server *server;
    int committed;
    int has_serial;
    uint32_t serial;
    uint32_t window;                  /* set_surface's toplevel id, 0 none */
};

static void activation_refused(struct bc_server *s, unsigned kind, const char *why)
{
    if (s->activation_logged & kind) return;
    s->activation_logged |= kind;
    logf_("activation: %s: nothing asked (logged once)", why);
}

static int token_used_up(struct wl_resource *resource, struct bc_token_request *t)
{
    if (!t->committed) return 0;
    wl_resource_post_error(resource, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                           "the token was already committed");
    return 1;
}

static void token_set_serial(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                             struct wl_resource *seat)
{
    struct bc_token_request *t = wl_resource_get_user_data(resource);
    (void)client; (void)seat;  /* one seat */
    if (token_used_up(resource, t)) return;
    t->has_serial = 1;
    t->serial = serial;
}

static void token_set_app_id(struct wl_client *client, struct wl_resource *resource, const char *app_id)
{
    struct bc_token_request *t = wl_resource_get_user_data(resource);
    (void)client; (void)app_id;
    token_used_up(resource, t);
}

static void token_set_surface(struct wl_client *client, struct wl_resource *resource,
                              struct wl_resource *surface)
{
    struct bc_token_request *t = wl_resource_get_user_data(resource);
    struct bc_xdg *x = surface_window(wl_resource_get_user_data(surface));
    (void)client;
    if (token_used_up(resource, t)) return;
    t->window = x ? x->id : 0;
}

/* 128 bits from the kernel, as 32 hex digits. */
static void token_text(char out[33])
{
    unsigned char bits[16];
    unsigned i;
    ssize_t got = getrandom(bits, sizeof(bits), 0);
    if (got != (ssize_t)sizeof(bits)) {
        /* Not expected; still a unique token, but a guessable one. */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        memset(bits, 0, sizeof(bits));
        memcpy(bits, &ts, sizeof(ts) < sizeof(bits) ? sizeof(ts) : sizeof(bits));
        logf_("activation: no random bits from the kernel (%s): a token from the clock", strerror(errno));
    }
    for (i = 0; i < sizeof(bits); ++i) snprintf(out + 2 * i, 3, "%02x", bits[i]);
}

static void token_commit(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_token_request *t = wl_resource_get_user_data(resource);
    struct bc_server *s = t->server;
    struct bc_token *k = &s->tokens[s->token_next];
    int pressed;
    if (token_used_up(resource, t)) return;
    t->committed = 1;
    s->token_next = (s->token_next + 1) % BC_TOKENS;
    token_text(k->text);
    k->ms = now_ms();
    k->on = 1;
    pressed = t->has_serial &&
              ((t->serial == s->key_serial && s->kbd_focus &&
                wl_resource_get_client(s->kbd_focus->resource) == client) ||
               (t->serial == s->button_serial && s->ptr_focus &&
                wl_resource_get_client(s->ptr_focus->resource) == client));
    logf_("activation: a token issued (window %u, %s)", t->window,
          !t->has_serial ? "no serial" : pressed ? "the serial of its newest press" : "a serial of no press of it");
    xdg_activation_token_v1_send_done(resource, k->text);
}

static void token_destroyed(struct wl_resource *resource)
{
    free(wl_resource_get_user_data(resource));
}

static const struct xdg_activation_token_v1_interface token_impl = {
    .set_serial = token_set_serial,
    .set_app_id = token_set_app_id,
    .set_surface = token_set_surface,
    .commit = token_commit,
    .destroy = bc_destroy_request,
};

static void activation_get_token(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_token_request *t = calloc(1, sizeof(*t));
    struct wl_resource *r = t ? wl_resource_create(client, &xdg_activation_token_v1_interface,
                                                   wl_resource_get_version(resource), id)
                              : NULL;
    if (r == NULL) {
        free(t);
        wl_client_post_no_memory(client);
        return;
    }
    t->server = wl_resource_get_user_data(resource);
    wl_resource_set_implementation(r, &token_impl, t, token_destroyed);
}

static void activation_activate(struct wl_client *client, struct wl_resource *resource, const char *token,
                                struct wl_resource *surface)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_surface *sf = wl_resource_get_user_data(surface);
    struct bc_token *k = NULL;
    struct bc_xdg *x;
    unsigned i;
    (void)client;
    for (i = 0; i < BC_TOKENS; ++i)
        if (s->tokens[i].on && blit_token_equal(token, s->tokens[i].text)) k = &s->tokens[i];
    if (k == NULL) {
        activation_refused(s, BC_ACT_LOGGED_UNKNOWN, "a token not issued here, used, or replaced by newer ones");
        return;
    }
    k->on = 0;
    if (now_ms() - k->ms >= BC_TOKEN_MS) {
        activation_refused(s, BC_ACT_LOGGED_EXPIRED, "an expired token");
        return;
    }
    x = sf ? sf->xdg : NULL;
    if (!window_is_toplevel(x)) {
        activation_refused(s, BC_ACT_LOGGED_NOT_TOPLEVEL, "a token for a surface that is no toplevel");
        return;
    }
    window_ask_activate(x, "xdg-activation");
}

static const struct xdg_activation_v1_interface activation_impl = {
    .destroy = bc_destroy_request,
    .get_activation_token = activation_get_token,
    .activate = activation_activate,
};

static void bind_activation(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &xdg_activation_v1_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &activation_impl, data, NULL);
}

/* ---- the clipboard (ADR 0229) ----

   Two selections, the clipboard (Ctrl-C/V, wl_data_device) and the primary
   (middle click, zwp_primary_selection_v1), each either a program's source
   or the desktop's offer. Hibr's clipboard is the truth: the compositor
   keeps which side owns a selection and streams a read from the owner to
   the reader through the reader's pipe, and never holds the bytes.

   - A program sets a selection (it must have the keyboard): its source is
     the selection, and the desktop is told `CLIP offer <seq> clipboard|
     primary [text/plain;charset=utf-8] [x-kde-passwordManagerHint]` -- any
     text type the source offers is the one text type, and the secret hint
     if it carries one; no text, no types. The desktop's `CLIP read <seq>
     <type>` with a pipe is answered by the source's best text type.
   - The desktop sets one (`CLIP offer`): the program with the keyboard is
     offered the text aliases (and the secret hint); a program's read
     becomes `CLIP read <seq> text/plain;charset=utf-8` with its pipe.
   - `CLIP clear <seq>` ends an offer either way: a program's source going,
     the desktop's clipboard cleared (the Vault's timeout).
   - Between programs, a paste goes straight from the source.
   - The program with the keyboard is offered each selection when it gets
     the keyboard and whenever a selection changes. A desktop's offer lapses
     with its channel; a program's is offered again on a new one.
   - Drag and drop is not here yet (ADR 0229, later): a drag is cancelled. */

static const char *const bc_text_types[] = {
    "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", "TEXT",
};
#define BC_TEXT_TYPE "text/plain;charset=utf-8"
#define BC_SECRET_TYPE "x-kde-passwordManagerHint"

static int is_text_type(const char *type)
{
    size_t i;
    for (i = 0; i < sizeof(bc_text_types) / sizeof(bc_text_types[0]); ++i)
        if (strcmp(type, bc_text_types[i]) == 0) return 1;
    return 0;
}

static int source_has(const struct bc_source *src, const char *type)
{
    int i;
    for (i = 0; i < src->ntypes; ++i)
        if (strcmp(src->types[i], type) == 0) return 1;
    return 0;
}

/* The source's best text type, in bc_text_types' order; NULL for none. */
static const char *source_text_type(const struct bc_source *src)
{
    size_t i;
    for (i = 0; i < sizeof(bc_text_types) / sizeof(bc_text_types[0]); ++i)
        if (source_has(src, bc_text_types[i])) return bc_text_types[i];
    return NULL;
}

static void x_source_send(struct bc_source *src, const char *type, int fd);
static void x_selection_follow(struct bc_server *s, int k);

/* The source writes `type` into fd (the caller's to close). */
static void source_send(struct bc_source *src, const char *type, int fd)
{
    if (src->x) x_source_send(src, type, fd);
    else if (src->primary) zwp_primary_selection_source_v1_send_send(src->resource, type, fd);
    else wl_data_source_send_send(src->resource, type, fd);
}

static void source_free_types(struct bc_source *src)
{
    int i;
    for (i = 0; i < src->ntypes; ++i) free(src->types[i]);
    src->ntypes = 0;
}

/* The source is no longer the selection: a Wayland program is told (its
   resource goes when it destroys it); an X program's is ours, freed. */
static void source_cancel(struct bc_source *src)
{
    if (src->x) {
        source_free_types(src);
        free(src);
    } else if (src->primary) {
        zwp_primary_selection_source_v1_send_cancelled(src->resource);
    } else {
        wl_data_source_send_cancelled(src->resource);
    }
}

/* A program's source, offered to the desktop under a new seq. */
static void clip_offer_to_desktop(struct bc_server *s, int k)
{
    struct bc_selection *sel = &s->sel[k];
    const char *text, *secret;
    if (sel->source == NULL) return;
    sel->source_seq = ++s->clip_seq;
    text = source_text_type(sel->source) ? " " BC_TEXT_TYPE : "";
    secret = source_has(sel->source, BC_SECRET_TYPE) ? " " BC_SECRET_TYPE : "";
    bc_wire_line(&s->wire, "CLIP offer %u %s%s%s", sel->source_seq, k ? "primary" : "clipboard", text,
                 secret);
}

/* Selection k's owner asked to write `type` into fd, which stays the
   caller's to close: a source by that type, the desktop by its text type
   for any text alias (and the secret hint). Returns -1 when nobody was
   asked. */
static int clip_read(struct bc_server *s, int k, const char *type, int fd)
{
    struct bc_selection *sel = &s->sel[k];
    if (sel->source) {
        if (!source_has(sel->source, type)) return -1;
        source_send(sel->source, type, fd);
        return 0;
    }
    if (sel->desk_seq) {
        const char *want = is_text_type(type) && sel->desk_text ? BC_TEXT_TYPE
                         : strcmp(type, BC_SECRET_TYPE) == 0 && sel->desk_secret ? BC_SECRET_TYPE
                         : NULL;
        if (want == NULL) return -1;
        if (bc_wire_line_fd(&s->wire, fd, "CLIP read %u %s", sel->desk_seq, want) != 0) {
            logf_("clipboard: a paste from the desktop not asked: %s", s->wire.last_error);
            return -1;
        }
        return 0;
    }
    return -1;
}

static void drop_receive(struct bc_server *s, const char *type, int fd);
static int xdnd_begin(struct bc_server *s, struct bc_xwin *w);
static void xdnd_tick(struct bc_server *s);
static void xdnd_end(struct bc_server *s);
static void drop_answered(struct bc_server *s);
static void drop_end(struct bc_server *s, int taken);

static void offer_receive(struct bc_offer *o, const char *type, int fd)
{
    struct bc_server *s = o->server;
    if (o->drop) {
        if (o->drop == s->drop.seq) drop_receive(s, type, fd);
    } else if (o->generation == s->sel[o->primary].generation) clip_read(s, o->primary, type, fd);
    close(fd);
}

static void offer_destroyed(struct wl_resource *resource)
{
    struct bc_offer *o = wl_resource_get_user_data(resource);
    struct bc_server *s = o->server;
    int i;
    if (o->drop && o->drop == s->drop.seq) {
        for (i = 0; i < s->drop.ndevices; ++i)
            if (s->drop.offers[i] == resource) s->drop.offers[i] = NULL;
        /* Dropped and read, then let go: taken (a version 1 or 2 program
           says no finish). Let go before the drop: it took nothing. */
        if (s->drop.dropped) drop_end(s, s->drop.received);
    }
    free(o);
}

static void data_offer_accept(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                              const char *type)
{
    struct bc_offer *o = wl_resource_get_user_data(resource);
    struct bc_server *s = o->server;
    (void)client; (void)serial;
    if (!o->drop || o->drop != s->drop.seq || s->drop.dropped) return;
    s->drop.accepted = type != NULL;
    drop_answered(s);
}

static void data_offer_receive(struct wl_client *client, struct wl_resource *resource, const char *type,
                               int32_t fd)
{
    (void)client;
    offer_receive(wl_resource_get_user_data(resource), type, fd);
}

static void data_offer_finish(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_offer *o = wl_resource_get_user_data(resource);
    (void)client;
    /* Finished: taken when it read what was dropped. */
    if (o->drop && o->drop == o->server->drop.seq && o->server->drop.dropped)
        drop_end(o->server, o->server->drop.received);
}

static void data_offer_set_actions(struct wl_client *client, struct wl_resource *resource,
                                   uint32_t actions, uint32_t preferred)
{
    struct bc_offer *o = wl_resource_get_user_data(resource);
    struct bc_server *s = o->server;
    (void)client; (void)preferred;
    if (!o->drop || o->drop != s->drop.seq || s->drop.dropped) return;
    /* A drop from the desktop is a copy: the files stay where they are. */
    s->drop.copy = (actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) != 0;
    wl_data_offer_send_action(resource, s->drop.copy ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY
                                                     : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
    drop_answered(s);
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = data_offer_accept,
    .receive = data_offer_receive,
    .destroy = bc_destroy_request,
    .finish = data_offer_finish,
    .set_actions = data_offer_set_actions,
};

static void primary_offer_receive(struct wl_client *client, struct wl_resource *resource,
                                  const char *type, int32_t fd)
{
    (void)client;
    offer_receive(wl_resource_get_user_data(resource), type, fd);
}

static const struct zwp_primary_selection_offer_v1_interface primary_offer_impl = {
    .receive = primary_offer_receive,
    .destroy = bc_destroy_request,
};

static void offer_type(struct wl_resource *offer, int k, const char *type)
{
    if (k) zwp_primary_selection_offer_v1_send_offer(offer, type);
    else wl_data_offer_send_offer(offer, type);
}

/* Selection k to every device of `client`: a new offer with its types, or
   none. */
static void clip_send_to_client(struct bc_server *s, int k, struct wl_client *client)
{
    struct bc_selection *sel = &s->sel[k];
    struct wl_resource *dev;
    wl_resource_for_each(dev, &s->devices[k]) {
        struct wl_resource *offer = NULL;
        struct bc_offer *o;
        size_t i;
        if (wl_resource_get_client(dev) != client) continue;
        if ((sel->source || sel->desk_seq) && (o = calloc(1, sizeof(*o))) != NULL) {
            o->server = s;
            o->primary = k;
            o->generation = sel->generation;
            offer = k ? wl_resource_create(client, &zwp_primary_selection_offer_v1_interface, 1, 0)
                      : wl_resource_create(client, &wl_data_offer_interface, wl_resource_get_version(dev), 0);
            if (offer == NULL) {
                free(o);
                wl_client_post_no_memory(client);
                continue;
            }
            wl_resource_set_implementation(offer, k ? (const void *)&primary_offer_impl
                                                    : (const void *)&data_offer_impl, o, offer_destroyed);
            if (k) zwp_primary_selection_device_v1_send_data_offer(dev, offer);
            else wl_data_device_send_data_offer(dev, offer);
            if (sel->source) {
                int t;
                for (t = 0; t < sel->source->ntypes; ++t) offer_type(offer, k, sel->source->types[t]);
            } else {
                if (sel->desk_text)
                    for (i = 0; i < sizeof(bc_text_types) / sizeof(bc_text_types[0]); ++i)
                        offer_type(offer, k, bc_text_types[i]);
                if (sel->desk_secret) offer_type(offer, k, BC_SECRET_TYPE);
            }
        }
        if (k) zwp_primary_selection_device_v1_send_selection(dev, offer);
        else wl_data_device_send_selection(dev, offer);
    }
}

/* A selection changed: older offers go stale; the keyboard's program is
   offered the new one. */
static void clip_changed(struct bc_server *s, int k)
{
    ++s->sel[k].generation;
    if (s->kbd_focus) clip_send_to_client(s, k, wl_resource_get_client(s->kbd_focus->resource));
    x_selection_follow(s, k);
}

/* Selection k's source went (its program's doing): the desktop told, and
   the selection is nobody's. */
static void clip_source_gone(struct bc_server *s, int k)
{
    struct bc_selection *sel = &s->sel[k];
    if (sel->source_seq) bc_wire_line(&s->wire, "CLIP clear %u", sel->source_seq);
    sel->source = NULL;
    sel->source_seq = 0;
    clip_changed(s, k);
}

/* The program with the keyboard set selection k to `src` (NULL: none). A
   NULL ends only a program's selection: the desktop's is Hibr's. */
static void clip_set_source(struct bc_server *s, int k, struct bc_source *src)
{
    struct bc_selection *sel = &s->sel[k];
    struct bc_source *old = sel->source;
    if (src == NULL && old == NULL) return;
    if (old && old != src) source_cancel(old);
    if (old && src == NULL && sel->source_seq)
        bc_wire_line(&s->wire, "CLIP clear %u", sel->source_seq);
    sel->source = src;
    sel->source_seq = 0;
    if (src) sel->desk_seq = 0;
    clip_offer_to_desktop(s, k);
    clip_changed(s, k);
}

static void source_offer(struct wl_client *client, struct wl_resource *resource, const char *type)
{
    struct bc_source *src = wl_resource_get_user_data(resource);
    (void)client;
    if (src->ntypes >= BC_CLIP_TYPES || strlen(type) > BC_CLIP_TYPE_BYTES || source_has(src, type)) return;
    if ((src->types[src->ntypes] = strdup(type)) != NULL) ++src->ntypes;
}

static void source_destroyed(struct wl_resource *resource)
{
    struct bc_source *src = wl_resource_get_user_data(resource);
    struct bc_server *s = src->server;
    if (src->dragging && s->dragout.src == src) {
        /* The program let its drag go: the desktop's drag of it ends. */
        logf_("drag out o%u: its program let it go", s->dragout.n);
        bc_wire_line(&s->wire, "CLIP clear o%u", s->dragout.n);
        dragicon_end(s);
        memset(&s->dragout, 0, sizeof(s->dragout));
    }
    if (s->sel[src->primary].source == src) clip_source_gone(s, src->primary);
    source_free_types(src);
    free(src);
}

static void data_source_set_actions(struct wl_client *client, struct wl_resource *resource,
                                    uint32_t actions)
{
    struct bc_source *src = wl_resource_get_user_data(resource);
    (void)client;
    src->dnd_actions = actions;
}

static const struct wl_data_source_interface data_source_impl = {
    .offer = source_offer,
    .destroy = bc_destroy_request,
    .set_actions = data_source_set_actions,
};

static const struct zwp_primary_selection_source_v1_interface primary_source_impl = {
    .offer = source_offer,
    .destroy = bc_destroy_request,
};

static void source_create(struct wl_client *client, struct wl_resource *manager, uint32_t id, int k)
{
    struct bc_source *src = calloc(1, sizeof(*src));
    struct wl_resource *r = src ? wl_resource_create(client, k ? &zwp_primary_selection_source_v1_interface
                                                               : &wl_data_source_interface,
                                                     wl_resource_get_version(manager), id)
                                : NULL;
    if (r == NULL) {
        free(src);
        wl_client_post_no_memory(client);
        return;
    }
    src->resource = r;
    src->server = wl_resource_get_user_data(manager);
    src->primary = k;
    wl_resource_set_implementation(r, k ? (const void *)&primary_source_impl : (const void *)&data_source_impl,
                                   src, source_destroyed);
}

/* set_selection: honoured from the program with the keyboard only, as
   Wayland requires a serial of its own input. */
static void device_set_selection(struct wl_resource *device, struct wl_resource *source, int k)
{
    struct bc_server *s = wl_resource_get_user_data(device);
    struct wl_client *client = wl_resource_get_client(device);
    if (s->kbd_focus == NULL || wl_resource_get_client(s->kbd_focus->resource) != client) {
        logf_("clipboard: a selection from a program without the keyboard is ignored");
        return;
    }
    clip_set_source(s, k, source ? wl_resource_get_user_data(source) : NULL);
}

static void pointer_focus(struct bc_server *s, struct bc_surface *surface, double lx, double ly);
static void xdrag_dragend(struct bc_server *s, int action, uint32_t held);
static void dragicon_end(struct bc_server *s);
static void dragicon_say(struct bc_server *s);
static void dragicon_begin(struct bc_server *s, struct bc_surface *surface, int32_t ix, int32_t iy);

/* The program's drag out over: told as the desktop says -- dropped with
   that action (performed, then finished), or cancelled. */
static void dragout_end(struct bc_server *s, int action)
{
    struct bc_source *src = s->dragout.src;
    uint32_t n = s->dragout.n;
    uint32_t held = s->dragout.xheld;
    int x = s->dragout.x;
    if (n == 0) return;
    dragicon_end(s);
    memset(&s->dragout, 0, sizeof(s->dragout));
    if (x) {
        xdrag_dragend(s, action, held);
        logf_("drag out o%u (X): %s", n, action == 2 ? "moved" : action == 1 ? "copied" : "cancelled");
        return;
    }
    if (src == NULL) return;
    src->dragging = 0;
    if (action == 0) {
        wl_data_source_send_cancelled(src->resource);
    } else if (wl_resource_get_version(src->resource) >= 3) {
        wl_data_source_send_action(src->resource, action == 2 ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
                                                              : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        wl_data_source_send_dnd_drop_performed(src->resource);
        wl_data_source_send_dnd_finished(src->resource);
    }
    logf_("drag out o%u: %s", n, action == 2 ? "moved" : action == 1 ? "copied" : "cancelled");
}

/* A program starts a drag (ADR 0229 row 3): with a button down that the
   compositor delivered to the window it starts on, named by that press's
   serial -- as a move is. The desktop runs it from here, as `WINDOW move`:
   the program's pointer leaves and gets nothing more until it ends. A drag
   with no source (inside the program's own windows) is not carried. */
static void data_device_start_drag(struct wl_client *client, struct wl_resource *resource,
                                   struct wl_resource *source, struct wl_resource *origin,
                                   struct wl_resource *icon, uint32_t serial)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_source *src = source ? wl_resource_get_user_data(source) : NULL;
    struct bc_surface *sf = origin ? wl_resource_get_user_data(origin) : NULL;
    struct bc_xdg *x = sf ? surface_window(sf) : NULL;
    char types[BC_TEXT_BYTES + 1];
    size_t used = 0;
    uint32_t a;
    int i;
    (void)client;
    if (src == NULL) {
        logf_("a drag with no source (inside its program's windows) is not carried");
        return;
    }
    if (!s->wire.drag) {
        /* A desktop that does not say drag=1 would never end it, and the
           window would take no pointer input until then: cancelled, as
           before 0.3.119. Said once per desktop. */
        if (!s->drag_said) logf_("a program's drag is cancelled: the desktop does not run drags (no drag=1)");
        s->drag_said = 1;
        wl_data_source_send_cancelled(source);
        return;
    }
    if (x == NULL || x->id == 0 || s->link != BC_LINK_UP || !s->wire.window || s->buttons_down == 0 ||
        serial != s->button_serial || surface_window(s->ptr_focus) != x || src->ntypes == 0) {
        logf_("window %u: a drag without a press on it, or of nothing, is cancelled", x ? x->id : 0);
        wl_data_source_send_cancelled(source);
        return;
    }
    if (s->dragout.n) dragout_end(s, 0);
    types[0] = '\0';
    for (i = 0; i < src->ntypes; ++i) {
        size_t n = strlen(src->types[i]);
        if (strchr(src->types[i], ' ') || used + n + 2 > sizeof(types)) continue;
        if (used) types[used++] = ' ';
        memcpy(types + used, src->types[i], n + 1);
        used += n;
    }
    a = wl_resource_get_version(source) >= 3 ? src->dnd_actions : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    if (!(a & (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)) || used == 0) {
        logf_("window %u: a drag that allows neither copy nor move is cancelled", x->id);
        wl_data_source_send_cancelled(source);
        return;
    }
    s->dragout.n = ++s->dragouts;
    s->dragout.src = src;
    s->dragout.window = x;
    src->dragging = 1;
    pointer_focus(s, NULL, 0, 0);
    bc_wire_line(&s->wire, "CLIP dragout o%u %u %s %s", s->dragout.n, x->id,
                 (a & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) && (a & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)
                     ? "copy,move" : (a & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) ? "move" : "copy",
                 types);
    if (icon) {
        struct bc_surface *is = wl_resource_get_user_data(icon);
        if (is && is != sf && is->xdg == NULL && is->sub == NULL) dragicon_begin(s, is, 0, 0);
    }
    logf_("drag out o%u from window %u: %s", s->dragout.n, x->id, types);
}

static void data_device_set_selection(struct wl_client *client, struct wl_resource *resource,
                                      struct wl_resource *source, uint32_t serial)
{
    (void)client; (void)serial;
    device_set_selection(resource, source, 0);
}

static const struct wl_data_device_interface data_device_impl = {
    .start_drag = data_device_start_drag,
    .set_selection = data_device_set_selection,
    .release = bc_destroy_request,
};

static void primary_device_set_selection(struct wl_client *client, struct wl_resource *resource,
                                         struct wl_resource *source, uint32_t serial)
{
    (void)client; (void)serial;
    device_set_selection(resource, source, 1);
}

static const struct zwp_primary_selection_device_v1_interface primary_device_impl = {
    .set_selection = primary_device_set_selection,
    .destroy = bc_destroy_request,
};

static void device_create(struct wl_client *client, struct wl_resource *manager, uint32_t id, int k)
{
    struct bc_server *s = wl_resource_get_user_data(manager);
    struct wl_resource *r = wl_resource_create(client, k ? &zwp_primary_selection_device_v1_interface
                                                         : &wl_data_device_interface,
                                               wl_resource_get_version(manager), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, k ? (const void *)&primary_device_impl : (const void *)&data_device_impl,
                                   s, unlink_resource);
    wl_list_insert(&s->devices[k], wl_resource_get_link(r));
    if (s->kbd_focus && wl_resource_get_client(s->kbd_focus->resource) == client)
        clip_send_to_client(s, k, client);
}

static void ddm_create_data_source(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    source_create(client, resource, id, 0);
}

static void ddm_get_data_device(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                                struct wl_resource *seat)
{
    (void)seat;
    device_create(client, resource, id, 0);
}

static const struct wl_data_device_manager_interface data_device_manager_impl = {
    .create_data_source = ddm_create_data_source,
    .get_data_device = ddm_get_data_device,
};

static void psm_create_source(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    source_create(client, resource, id, 1);
}

static void psm_get_device(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                           struct wl_resource *seat)
{
    (void)seat;
    device_create(client, resource, id, 1);
}

static const struct zwp_primary_selection_device_manager_v1_interface primary_manager_impl = {
    .create_source = psm_create_source,
    .get_device = psm_get_device,
    .destroy = bc_destroy_request,
};

static void bind_data_device_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wl_data_device_manager_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &data_device_manager_impl, data, NULL);
}

static void bind_primary_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zwp_primary_selection_device_manager_v1_interface,
                                               (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &primary_manager_impl, data, NULL);
}

/* The desktop's lines. */
/* ---- file drops from the desktop (ADR 0229, 0.3.114) ---- */

static struct bc_xdg *window_by_id(struct bc_server *s, uint32_t id);

/* Whether `dev` is still one of the data devices (a drop keeps only the
   pointers it entered on, checked before each use). */
static int drop_device_live(struct bc_server *s, struct wl_resource *dev)
{
    struct wl_resource *r;
    wl_resource_for_each(r, &s->devices[0])
        if (r == dev) return 1;
    return 0;
}

/* The drag's end, said once: leave. Before the drop it is the drag
   leaving; after it, the end of the drag (wlroots and Mutter send it after
   the drop too), sent once what the program read is all in its pipe. The
   offer stays the program's to read, finish and destroy. It is also what
   wakes a program that reads its pipe only when an event comes: mpv polls
   it once at the drop, before the data is there, and then waits on the
   Wayland socket alone -- and a second drop's enter while it still holds
   the first offer is its assertion (`!s->dnd_offer->offer`), its end. */
static void drop_leave(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    int i;
    d->left = 1;
    for (i = 0; i < d->ndevices; ++i)
        if (d->devices[i] && drop_device_live(s, d->devices[i])) wl_data_device_send_leave(d->devices[i]);
}

/* The drop over: left if it was not yet, said to the desktop, and
   its offers made stale (the program destroys them). */
static void drop_end(struct bc_server *s, int taken)
{
    struct bc_drop *d = &s->drop;
    uint32_t seq = d->seq;
    if (seq == 0) return;
    if (d->xstate) xdnd_end(s);
    if (d->hover_idle) {
        wl_event_source_remove(d->hover_idle);
        d->hover_idle = NULL;
    }
    if (!d->left) drop_leave(s);
    if (d->timer) wl_event_source_timer_update(d->timer, 0);
    d->seq = 0;
    d->ndevices = 0;
    if (d->hover) {
        /* Never let go here: left, nothing to answer. */
        d->hover = 0;
        logf_("drag %u over window %u: left", seq, d->window);
        return;
    }
    logf_("drop %s%u on window %u: %s", d->out ? "o" : "", seq, d->window, taken ? "taken" : "refused");
    bc_wire_line(&s->wire, "CLIP dropped %s%u %s", d->out ? "o" : "", seq, taken ? "taken" : "refused");
}

/* The program has said what it takes: drop, now that it accepts a type and
   (from version 3) a copy. */
static void drop_go(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    int i;
    d->dropped = 1;
    for (i = 0; i < d->ndevices; ++i)
        if (d->devices[i] && drop_device_live(s, d->devices[i])) wl_data_device_send_drop(d->devices[i]);
    wl_event_source_timer_update(d->timer, BC_DROP_FINISH_MS);
}

static int drop_ready(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    int i, v3 = 0;
    for (i = 0; i < d->ndevices; ++i)
        if (d->offers[i] && wl_resource_get_version(d->offers[i]) >= 3) v3 = 1;
    return d->accepted && (!v3 || d->copy);
}

/* While hovering: the program's answer, said when it changes. */
static void hover_say(struct bc_server *s, int ok)
{
    struct bc_drop *d = &s->drop;
    ok = ok ? 1 : 0;
    if (d->hover_said == ok) return;
    d->hover_said = ok;
    bc_wire_line(&s->wire, "CLIP hover %s%u %s", d->out ? "o" : "", d->seq, ok ? "copy" : "none");
}

/* A program answers in several requests (accept, set_actions): said when
   the batch they came in is done, so it never flickers none-then-copy. */
static void hover_idle(void *data)
{
    struct bc_server *s = data;
    struct bc_drop *d = &s->drop;
    d->hover_idle = NULL;
    if (d->seq && d->hover) hover_say(s, d->xstate ? d->accepted : drop_ready(s));
}

static void hover_changed(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    if (d->hover_idle == NULL) d->hover_idle = wl_event_loop_add_idle(s->loop, hover_idle, s);
}

static void drop_answered(struct bc_server *s)
{
    if (!s->drop.seq || s->drop.dropped) return;
    if (s->drop.hover) hover_changed(s);
    else if (drop_ready(s)) drop_go(s);
}

/* The pointer at the drop point again: a toolkit decides on a motion (GTK
   accepts nothing on the enter alone), as on a drag held still there. */
static void drop_motion(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    uint32_t n = pic_scale_n(window_by_id(s, d->window));
    int i;
    /* d->x, d->y stay the desktop's pixels (XDND takes them as they are);
       a Wayland program is told its logical ones (ADR 0242). */
    for (i = 0; i < d->ndevices; ++i)
        if (d->devices[i] && drop_device_live(s, d->devices[i]))
            wl_data_device_send_motion(d->devices[i], now_ms(), bc_scale_in_fixed(d->x, n),
                                       bc_scale_in_fixed(d->y, n));
}

/* Before the drop: another motion while the program has not answered, and
   refused when its second is up. After: no reading in time. */
static int drop_timeout(void *data)
{
    struct bc_server *s = data;
    struct bc_drop *d = &s->drop;
    if (d->seq == 0 || d->hover) return 0;    /* hovering: the desktop's motions, no clock */
    if (!d->dropped && now_ms() - d->began_ms < BC_DROP_ACCEPT_MS) {
        if (d->xstate) xdnd_tick(s);
        else drop_motion(s);
        wl_event_source_timer_update(d->timer, BC_DROP_MOTION_MS);
        return 0;
    }
    drop_end(s, d->dropped && d->received);
    return 0;
}

/* The program reads the drop: the desktop writes it into the pipe. A
   program may read before the drop too, to decide whether to take it
   (Firefox reads text/uri-list on each motion). */
/* A relay over: its descriptors closed, and, when it was the drop's read
   after the drop, the drag's end said -- the program has all it asked for. */
static void drop_relay_done(struct bc_relay *r, int whole)
{
    struct bc_server *s = r->server;
    uint32_t seq = r->seq;
    if (r->source) wl_event_source_remove(r->source);
    if (r->from >= 0) close(r->from);
    if (r->to >= 0) close(r->to);
    free(r->buf);
    memset(r, 0, sizeof(*r));
    r->from = r->to = -1;
    if (!whole) logf_("drop %u: a read not delivered whole", seq);
    if (seq && seq == s->drop.seq && s->drop.dropped && !s->drop.left) drop_leave(s);
}

/* The program's pipe takes more: what the desktop wrote goes on. */
static int drop_relay_writable(int fd, uint32_t mask, void *data)
{
    struct bc_relay *r = data;
    (void)fd;
    while (r->off < r->len) {
        ssize_t n = write(r->to, r->buf + r->off, r->len - r->off);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
            return 0;
        if (n <= 0) {
            drop_relay_done(r, 0);
            return 0;
        }
        r->off += (size_t)n;
    }
    drop_relay_done(r, 1);
    return 0;
}

/* The desktop wrote: gathered until it closes (a file list is small, at
   most BC_DROP_RELAY_MAX), then written to the program's pipe. */
static int drop_relay_readable(int fd, uint32_t mask, void *data)
{
    struct bc_relay *r = data;
    char chunk[65536];
    (void)mask;
    for (;;) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        char *more;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n < 0) {
            drop_relay_done(r, 0);
            return 0;
        }
        if (n == 0) break;
        if (r->len + (size_t)n > BC_DROP_RELAY_MAX || (more = realloc(r->buf, r->len + (size_t)n)) == NULL) {
            drop_relay_done(r, 0);
            return 0;
        }
        r->buf = more;
        memcpy(r->buf + r->len, chunk, (size_t)n);
        r->len += (size_t)n;
    }
    /* All of it: now to the program, as its pipe takes it. */
    wl_event_source_remove(r->source);
    close(r->from);
    r->from = -1;
    r->source = wl_event_loop_add_fd(r->server->loop, r->to, WL_EVENT_WRITABLE, drop_relay_writable, r);
    if (r->source == NULL) drop_relay_done(r, 0);
    else drop_relay_writable(r->to, 0, r);
    return 0;
}

static void drop_relays_end(struct bc_server *s)
{
    int i;
    for (i = 0; i < BC_DROP_RELAYS; ++i)
        if (s->relays[i].seq) {
            s->relays[i].seq = 0;          /* no leave: the compositor is ending */
            drop_relay_done(&s->relays[i], 1);
        }
}

static void drop_receive(struct bc_server *s, const char *type, int fd)
{
    struct bc_drop *d = &s->drop;
    char types[BC_TEXT_BYTES + 1], *t, *save = NULL;
    struct bc_relay *r;
    int offered = 0, i, p[2];
    snprintf(types, sizeof(types), "%s", d->types);
    for (t = strtok_r(types, " ", &save); t; t = strtok_r(NULL, " ", &save))
        if (strcmp(t, type) == 0) offered = 1;
    if (!offered) return;
    if (d->out) {
        /* A program's drag out dropped on a program: its source writes. */
        if (s->dragout.n == d->seq && s->dragout.src && source_has(s->dragout.src, type)) {
            source_send(s->dragout.src, type, fd);
            d->received = 1;
        }
        return;
    }
    for (i = 0; i < BC_DROP_RELAYS && s->relays[i].seq; ++i) {}
    if (i == BC_DROP_RELAYS) {
        logf_("drop %u: a read not relayed: %d under way", d->seq, BC_DROP_RELAYS);
        return;
    }
    r = &s->relays[i];
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) != 0) {
        logf_("drop %u: a read not relayed: pipe: %s", d->seq, strerror(errno));
        return;
    }
    if (bc_wire_line_fd(&s->wire, p[1], "CLIP read %u %s", d->seq, type) != 0) {
        logf_("drop %u: its reading not asked: %s", d->seq, s->wire.last_error);
        close(p[0]);
        close(p[1]);
        return;
    }
    close(p[1]);
    r->to = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (r->to >= 0) fcntl(r->to, F_SETFL, fcntl(r->to, F_GETFL) | O_NONBLOCK);
    r->source = r->to >= 0 ? wl_event_loop_add_fd(s->loop, p[0], WL_EVENT_READABLE, drop_relay_readable, r) : NULL;
    if (r->source == NULL) {
        logf_("drop %u: a read not relayed", d->seq);
        if (r->to >= 0) close(r->to);
        close(p[0]);
        return;
    }
    r->server = s;
    r->seq = d->seq;
    r->from = p[0];
    r->buf = NULL;
    r->len = r->off = 0;
    d->received = 1;
}

/* `CLIP drop`: the desktop let go of files over window `target`. */
static void drop_begin(struct bc_server *s, const BcLine *l, int hover)
{
    struct bc_drop *d = &s->drop;
    struct bc_xdg *x = window_by_id(s, l->target);
    struct wl_client *client;
    struct wl_resource *dev;
    uint32_t serial;
    if (d->seq) drop_end(s, 0);   /* one at a time: a new drop ends the last */
    if (d->timer == NULL) d->timer = wl_event_loop_add_timer(s->loop, drop_timeout, s);
    memset(d->devices, 0, sizeof(d->devices));
    memset(d->offers, 0, sizeof(d->offers));
    d->seq = l->id;
    d->window = l->target;
    d->ndevices = 0;
    d->accepted = d->copy = d->dropped = d->received = d->left = 0;
    d->xstate = BC_XDND_NONE;
    d->xwin = d->xto = XCB_WINDOW_NONE;
    d->xrelay = 0;
    d->hover = hover;
    d->out = l->out;
    d->hover_said = -1;
    d->xpending = 0;
    d->x = l->x;
    d->y = l->y;
    d->began_ms = now_ms();
    snprintf(d->types, sizeof(d->types), "%s", l->types);
    /* An X program's window takes it by XDND (0.3.117); its menus and
       other override-redirect windows take none. */
    if (x != NULL && x->xwin != NULL && d->timer != NULL) {
        /* An X program's drag onto an X window: relayed (xdnd_begin) --
           the window is told the drop window is the source, and reads the
           program's own XdndSelection; nobody's selection is taken. */
        if (d->out && s->dragout.n == d->seq && s->dragout.x) d->xrelay = 1;
        if (x->xpopup || !xdnd_begin(s, x->xwin)) drop_end(s, 0);
        return;
    }
    /* A window not here, or a client with no data device, takes nothing. */
    if (x == NULL || x->surface == NULL || x->toplevel == NULL || d->timer == NULL) { drop_end(s, 0); return; }
    client = wl_resource_get_client(x->surface->resource);
    if (client == s->x.client) { drop_end(s, 0); return; }
    d->client = client;
    serial = wl_display_next_serial(s->display);
    wl_resource_for_each(dev, &s->devices[0]) {
        struct wl_resource *offer;
        struct bc_offer *o;
        char types[BC_TEXT_BYTES + 1], *t, *save = NULL;
        if (wl_resource_get_client(dev) != client || d->ndevices == BC_DROP_DEVICES) continue;
        if ((o = calloc(1, sizeof(*o))) == NULL) continue;
        o->server = s;
        o->drop = d->seq;
        offer = wl_resource_create(client, &wl_data_offer_interface, wl_resource_get_version(dev), 0);
        if (offer == NULL) { free(o); wl_client_post_no_memory(client); continue; }
        wl_resource_set_implementation(offer, &data_offer_impl, o, offer_destroyed);
        wl_data_device_send_data_offer(dev, offer);
        snprintf(types, sizeof(types), "%s", d->types);
        for (t = strtok_r(types, " ", &save); t; t = strtok_r(NULL, " ", &save))
            wl_data_offer_send_offer(offer, t);
        if (wl_resource_get_version(offer) >= 3)
            wl_data_offer_send_source_actions(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        /* The point in the program's logical pixels (ADR 0242). */
        wl_data_device_send_enter(dev, serial, x->surface->resource, bc_scale_in_fixed(l->x, pic_scale_n(x)),
                                  bc_scale_in_fixed(l->y, pic_scale_n(x)), offer);
        d->devices[d->ndevices] = dev;
        d->offers[d->ndevices] = offer;
        ++d->ndevices;
    }
    if (d->ndevices == 0) { drop_end(s, 0); return; }
    logf_("%s %u %s window %u at %d,%d: %s", hover ? "drag" : "drop", d->seq, hover ? "over" : "on", d->window,
          l->x, l->y, d->types);
    drop_motion(s);
    if (!hover) wl_event_source_timer_update(d->timer, BC_DROP_MOTION_MS);
}

/* X: the point now, or when the last XdndStatus is back. */
static void xdnd_point(struct bc_server *s);

/* `CLIP drag`: the desktop's drag over window `target` -- entered, or moved
   within it. Another window: the last left, this one entered. */
static void drag_line(struct bc_server *s, const BcLine *l)
{
    struct bc_drop *d = &s->drop;
    if (d->seq == l->id && d->out == l->out && d->hover && d->window == l->target) {
        d->x = l->x;
        d->y = l->y;
        if (d->xstate) xdnd_point(s);
        else drop_motion(s);
        return;
    }
    drop_begin(s, l, 1);
}

/* `CLIP drop`: let go. Over the window it hovers: dropped there -- at once
   when the program has said it takes it, else after its second to say so. */
static void drop_line(struct bc_server *s, const BcLine *l)
{
    struct bc_drop *d = &s->drop;
    if (!(d->seq == l->id && d->out == l->out && d->hover && d->window == l->target)) {
        drop_begin(s, l, 0);
        return;
    }
    d->hover = 0;
    d->x = l->x;
    d->y = l->y;
    d->began_ms = now_ms();
    if (d->xstate) {
        xdnd_point(s);                /* its next XdndStatus drops, accepting */
    } else {
        drop_motion(s);
        if (drop_ready(s)) {
            drop_go(s);
            return;
        }
    }
    wl_event_source_timer_update(d->timer, BC_DROP_MOTION_MS);
}

static void clip_desktop_line(struct bc_server *s, const BcLine *l)
{
    int k;
    if (l->kind == BC_LINE_CLIP_DROP) {
        drop_line(s, l);
        return;
    }
    if (l->kind == BC_LINE_CLIP_DRAG) {
        drag_line(s, l);
        return;
    }
    if (l->kind == BC_LINE_CLIP_LEAVE) {
        if (s->drop.seq == l->id && s->drop.out == l->out && s->drop.hover) drop_end(s, 0);
        return;
    }
    if (l->kind == BC_LINE_CLIP_DRAGEND) {
        if (s->dragout.n == l->id) dragout_end(s, l->action);
        return;
    }
    if (l->kind == BC_LINE_CLIP_OFFER) {
        struct bc_selection *sel = &s->sel[l->primary];
        char types[BC_TEXT_BYTES + 1], *t, *save = NULL;
        if (sel->source) {
            source_cancel(sel->source);
            sel->source = NULL;
            sel->source_seq = 0;
        }
        sel->desk_seq = l->id;
        sel->desk_text = sel->desk_secret = 0;
        snprintf(types, sizeof(types), "%s", l->types);
        for (t = strtok_r(types, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
            if (is_text_type(t)) sel->desk_text = 1;
            if (strcmp(t, BC_SECRET_TYPE) == 0) sel->desk_secret = 1;
        }
        clip_changed(s, l->primary);
        return;
    }
    if (l->kind == BC_LINE_CLIP_CLEAR) {
        for (k = 0; k < 2; ++k)
            if (s->sel[k].desk_seq == l->id) {
                s->sel[k].desk_seq = 0;
                clip_changed(s, k);
            }
        return;
    }
    /* CLIP read: the desktop wants a program's selection, into its pipe. */
    {
        int fd = s->line_fd;
        s->line_fd = -1;
        if (fd < 0) {
            logf_("clipboard: CLIP read %u came with no pipe", l->id);
            return;
        }
        if (l->out) {
            /* The desktop reads a program's drag out (dropped on it). */
            struct bc_source *src = s->dragout.n == l->id ? s->dragout.src : NULL;
            if (src && source_has(src, l->types)) source_send(src, l->types, fd);
            close(fd);
            return;
        }
        for (k = 0; k < 2; ++k) {
            struct bc_source *src = s->sel[k].source;
            const char *type;
            if (src == NULL || s->sel[k].source_seq != l->id) continue;
            type = strcmp(l->types, BC_TEXT_TYPE) == 0 ? source_text_type(src)
                 : source_has(src, l->types) ? l->types : NULL;
            if (type) source_send(src, type, fd);
        }
        close(fd);
    }
}

/* The channel lost: the desktop's offers lapse with it. A new one: the
   programs' selections are offered again. */
static void dragout_end(struct bc_server *s, int action);

static void clip_channel(struct bc_server *s, int up)
{
    int k;
    if (!up) dragout_end(s, 0);       /* the desktop running it is gone */
    for (k = 0; k < 2; ++k) {
        if (up) clip_offer_to_desktop(s, k);
        else if (s->sel[k].desk_seq) {
            s->sel[k].desk_seq = 0;
            clip_changed(s, k);
        }
    }
}

/* ---- wl_subcompositor: each subsurface a picture (WINDOW sub) ---- */

static void window_resend(struct bc_xdg *x);

/* The top-level's subsurfaces to the desktop: `WINDOW sub` for each shown
   one, bottom to top, all of them again when any is new or its offset,
   size or place in the order changed. A subsurface newly described whose
   newest frame was kept (it drew before its top-level was announced, or
   with the channel down) has that frame sent; `fresh` is about to send its
   own; on a new channel (`resend` 0) the re-announcement sends every
   frame after the lines. Nothing while the top-level has no id or the
   desktop places no windows. Returns the lines written. */
static int subs_show(struct bc_xdg *root, struct bc_xdg *fresh, int resend)
{
    struct bc_sub_at at[BC_SUBS_MAX];
    int32_t place[BC_SUBS_MAX][4];
    struct bc_server *s;
    uint32_t sn;
    int n, i, changed = 0;
    if (root == NULL || root->id == 0) return 0;
    s = root->server;
    if (s->link != BC_LINK_UP || !s->wire.window) return 0;
    n = subs_collect(root, at);
    /* ADR 0242: each in desktop pixels, its offset rounded once and its
       size its edges' span (or its buffer's, near identity: view_wire). */
    sn = pic_scale_n(root);
    for (i = 0; i < n; ++i) {
        struct bc_xdg *c = at[i].sub;
        int32_t dv[6];
        place[i][0] = bc_scale_edge(at[i].x, sn);
        place[i][1] = bc_scale_edge(at[i].y, sn);
        place[i][2] = c->shown_w;
        place[i][3] = c->shown_h;
        if (sn != BC_SCALE_ONE && c->surface) {
            view_wire(c, dv);
            place[i][2] = dv[4];
            place[i][3] = dv[5];
        }
        if (!c->sub_shown || c->sent_x != place[i][0] || c->sent_y != place[i][1] ||
            c->sent_w != place[i][2] || c->sent_h != place[i][3] || c->sent_above != at[i].above ||
            c->sent_index != i)
            changed = 1;
    }
    if (!changed) return 0;
    for (i = 0; i < n; ++i) {
        struct bc_xdg *c = at[i].sub;
        int was = c->sub_shown;
        if (c->id == 0) c->id = bc_wire_new_id(&s->wire);
        bc_wire_line(&s->wire, "WINDOW sub %u %u %d %d %d %d %s", c->id, root->id, place[i][0], place[i][1],
                     place[i][2], place[i][3], at[i].above ? "above" : "below");
        c->sub_shown = 1;
        c->sent_x = place[i][0];
        c->sent_y = place[i][1];
        c->sent_w = place[i][2];
        c->sent_h = place[i][3];
        c->sent_above = at[i].above;
        c->sent_index = i;
        view_say(c);
        window_set_output(c, root->output);
        if (!was) {
            logf_("subsurface %u: window %u at %d,%d %dx%d %s", c->id, root->id, place[i][0], place[i][1],
                  place[i][2], place[i][3], at[i].above ? "above" : "below");
            if (c != fresh && resend) window_resend(c);
        }
    }
    return n;
}

/* A committed buffer of a subsurface, or its unmapping (a NULL buffer). */
static int sub_apply_buffer(struct bc_xdg *sub, struct wl_resource *buffer, int attached)
{
    struct bc_server *s = sub->server;
    struct wl_shm_buffer *shm;
    struct bc_dmabuf *dmabuf;
    struct bc_xdg *root;
    if (!attached) return BC_SENT_NONE;
    if (buffer == NULL) {
        if (sub->mapped) {
            logf_("subsurface %u: unmapped by its client", sub->id);
            window_gone(sub);
        }
        return BC_SENT_NONE;
    }
    shm = wl_shm_buffer_get(buffer);
    dmabuf = dmabuf_from_buffer(buffer);
    if (shm == NULL && dmabuf == NULL) {
        logf_("subsurface: a buffer of an unknown kind, not shown");
        return BC_SENT_NONE;
    }
    if (sub->id == 0) sub->id = bc_wire_new_id(&s->wire);
    sub->mapped = 1;
    sub->shown_w = sub->surface->view[4];
    sub->shown_h = sub->surface->view[5];
    root = sub_root(sub, NULL, NULL);
    subs_show(root, sub, 1);
    view_say(sub);
    /* Shown now: a frame of its picture. Not (yet): kept, its callbacks
       answered, and sent when it is described. */
    if (sub->sub_shown && s->link == BC_LINK_UP) return send_buffer(sub, sub->surface, buffer);
    return keep_buffer(sub, shm, dmabuf);
}

static void cached_buffer_gone(struct wl_listener *listener, void *data)
{
    struct bc_xdg *sub = wl_container_of(listener, sub, cached_buffer_destroy);
    (void)data;
    wl_list_remove(&sub->cached_buffer_destroy.link);
    wl_list_init(&sub->cached_buffer_destroy.link);
    sub->cached_buffer = NULL;
}

static void set_cached_buffer(struct bc_xdg *sub, struct wl_resource *buffer)
{
    if (sub->cached_buffer) {
        wl_list_remove(&sub->cached_buffer_destroy.link);
        wl_list_init(&sub->cached_buffer_destroy.link);
    }
    sub->cached_buffer = buffer;
    if (buffer) wl_resource_add_destroy_listener(buffer, &sub->cached_buffer_destroy);
}

/* A synchronized subsurface's commit: its state cached for the parent's.
   A cached buffer replaced before it was applied is the client's again
   (unless Blit holds it as an earlier frame). */
static void sub_cache(struct bc_xdg *sub, struct wl_resource *buffer, int attached)
{
    struct bc_surface *surface = sub->surface;
    if (attached) {
        struct wl_resource *old = sub->cached_buffer;
        if (old && old != buffer) {
            struct bc_dmabuf *b = dmabuf_from_buffer(old);
            if (b == NULL || b->holds == 0) wl_buffer_send_release(old);
        }
        set_cached_buffer(sub, buffer);
        sub->cached_attach = 1;
    }
    wl_list_insert_list(sub->cached_frames.prev, &surface->pending_frames);
    wl_list_init(&surface->pending_frames);
    wl_list_insert_list(sub->cached_feedback.prev, &surface->pending_feedback);
    wl_list_init(&surface->pending_feedback);
    sub->cached = 1;
}

static void sub_apply_cached(struct bc_xdg *sub)
{
    struct wl_resource *buffer = sub->cached_buffer;
    int attached = sub->cached_attach;
    set_cached_buffer(sub, NULL);
    sub->cached_attach = 0;
    sub->cached = 0;
    if (sub->surface)
        surface_apply(sub->surface, buffer, attached, &sub->cached_frames, &sub->cached_feedback);
}

/* The parent's state applied: its subsurfaces' new positions, and the
   cached state of the synchronized ones, then the top-level's lines. */
static void subs_parent_applied(struct bc_surface *parent)
{
    struct wl_list *node, *next;
    struct bc_xdg *root;
    for (node = parent->subs.next; node != &parent->subs; node = next) {
        struct bc_xdg *c;
        next = node->next;
        if (node == &parent->self) continue;
        c = wl_container_of(node, c, sub_link);
        if (c->sub_moved) {
            c->sx = c->psx;
            c->sy = c->psy;
            c->sub_moved = 0;
        }
        if (c->cached && sub_effectively_sync(c)) sub_apply_cached(c);
    }
    root = parent->sub ? sub_root(parent->sub, NULL, NULL)
                       : window_is_toplevel(parent->xdg) || window_is_popup(parent->xdg) ? parent->xdg
                                                                                         : NULL;
    subs_show(root, NULL, 1);
}

/* Every subsurface under `surface` gone with it (its picture and theirs). */
static void subs_children_gone(struct bc_surface *surface)
{
    struct wl_list *node;
    for (node = surface->subs.next; node != &surface->subs; node = node->next) {
        struct bc_xdg *c;
        if (node == &surface->self) continue;
        c = wl_container_of(node, c, sub_link);
        if (c->mapped || c->id) window_gone(c);
    }
}

static void subsurface_set_position(struct wl_client *client, struct wl_resource *resource,
                                    int32_t x, int32_t y)
{
    struct bc_xdg *sub = wl_resource_get_user_data(resource);
    (void)client;
    if (sub == NULL) return;
    sub->psx = x;
    sub->psy = y;
    sub->sub_moved = 1;
}

/* place_above and place_below: the sibling is the parent or another
   subsurface of it. The order is shown at the parent's next commit. */
static void subsurface_restack(struct wl_resource *resource, struct wl_resource *sibling, int above)
{
    struct bc_xdg *sub = wl_resource_get_user_data(resource);
    struct bc_surface *other = wl_resource_get_user_data(sibling), *parent;
    struct wl_list *ref;
    if (sub == NULL || (parent = sub->sub_parent) == NULL) return;
    if (other == parent) ref = &parent->self;
    else if (other != sub->surface && other->sub && other->sub->sub_parent == parent)
        ref = &other->sub->sub_link;
    else {
        wl_resource_post_error(resource, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                               "the sibling is neither the parent nor a sibling");
        return;
    }
    wl_list_remove(&sub->sub_link);
    wl_list_insert(above ? ref : ref->prev, &sub->sub_link);
}

static void subsurface_place_above(struct wl_client *client, struct wl_resource *resource,
                                   struct wl_resource *sibling)
{
    (void)client;
    subsurface_restack(resource, sibling, 1);
}

static void subsurface_place_below(struct wl_client *client, struct wl_resource *resource,
                                   struct wl_resource *sibling)
{
    (void)client;
    subsurface_restack(resource, sibling, 0);
}

static void subsurface_set_sync(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_xdg *sub = wl_resource_get_user_data(resource);
    (void)client;
    if (sub) sub->sync = 1;
}

static void subsurface_set_desync(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_xdg *sub = wl_resource_get_user_data(resource);
    (void)client;
    if (sub) sub->sync = 0;
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = bc_destroy_request,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place_above,
    .place_below = subsurface_place_below,
    .set_sync = subsurface_set_sync,
    .set_desync = subsurface_set_desync,
};

/* The wl_subsurface goes: its surface is unmapped at once (and every one
   under it), its cached state dropped. */
static void subsurface_destroyed(struct wl_resource *resource)
{
    struct bc_xdg *sub = wl_resource_get_user_data(resource);
    if (sub == NULL) return;
    window_gone(sub);
    kept_set(sub, NULL);
    if (sub->cached_buffer) {
        struct bc_dmabuf *b = dmabuf_from_buffer(sub->cached_buffer);
        if (b == NULL || b->holds == 0) wl_buffer_send_release(sub->cached_buffer);
    }
    set_cached_buffer(sub, NULL);
    callbacks_destroy(&sub->cached_frames);
    feedback_discard(&sub->cached_feedback);
    if (sub->sub_parent) wl_list_remove(&sub->sub_link);
    if (sub->surface) sub->surface->sub = NULL;
    wl_list_remove(&sub->link);
    free(sub);
}

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *resource,
                                         uint32_t id, struct wl_resource *surface_resource,
                                         struct wl_resource *parent_resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(surface_resource);
    struct bc_surface *parent = wl_resource_get_user_data(parent_resource), *p;
    struct bc_xdg *sub;
    struct wl_resource *r;
    if (surface == parent) {
        wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                               "a surface cannot be its own parent");
        return;
    }
    if (surface->sub || (surface->role != BC_ROLE_NONE && surface->role != BC_ROLE_SUBSURFACE)) {
        wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                               "the surface already has a role object");
        return;
    }
    for (p = parent; p && p->sub; p = p->sub->sub_parent)
        if (p == surface) {
            /* bad_parent is wayland 1.22's; 1.21's bad_surface covers it. */
            wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                                   "the parent is the surface's own descendant");
            return;
        }
    sub = calloc(1, sizeof(*sub));
    r = sub ? wl_resource_create(client, &wl_subsurface_interface, 1, id) : NULL;
    if (r == NULL) {
        free(sub);
        wl_client_post_no_memory(client);
        return;
    }
    sub->server = surface->server;
    sub->surface = surface;
    sub->subsurface = r;
    sub->sub_parent = parent;
    sub->sync = 1;
    sub->input_fd = -1;
    sub->kept.fd = -1;
    wl_list_init(&sub->cached_frames);
    wl_list_init(&sub->cached_feedback);
    sub->cached_buffer_destroy.notify = cached_buffer_gone;
    wl_list_init(&sub->cached_buffer_destroy.link);
    /* On top of the parent's stack. */
    wl_list_insert(parent->subs.prev, &sub->sub_link);
    wl_list_insert(&surface->server->windows, &sub->link);
    surface->role = BC_ROLE_SUBSURFACE;
    surface->sub = sub;
    wl_resource_set_implementation(r, &subsurface_impl, sub, subsurface_destroyed);
    /* Its tree's scale (ADR 0242), before its first buffer. */
    surface_scale_tell(surface);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = bc_destroy_request,
    .get_subsurface = subcompositor_get_subsurface,
};

static void bind_subcompositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wl_subcompositor_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &subcompositor_impl, data, NULL);
}

/* ---- the outputs: the desktop's displays (WINDOW layout, WINDOW output) ----

   With the desktop's layout -- `WINDOW layout <name> <x> <y> <w> <h>
   <mHz>` for each display, then `WINDOW layout end` -- each display is one
   wl_output global: wl_output's name (version 4) is the desktop's name for
   it, its geometry's x,y its place in the desktop's pixels, its mode its
   size and refresh (0 when the desktop does not know it); and
   zxdg_output_manager_v1 (version 3) gives the same place and size as the
   logical position and size, and the name. Xwayland takes its RandR
   outputs from these (xwayland-output.c, 24.1): an output's x,y and size
   from xdg_output when it has one (else wl_output's geometry and mode),
   applied at wl_output.done (xdg_output version 3); its name from
   wl_output.name, else xdg_output.name, else XWAYLAND<n>, a name another
   output has refused; X's root the extent of them all. So X's RandR
   outputs and monitors are the desktop's displays, named as the desktop
   names them, at their places (the X section's layout).

   A set is applied at its end, compared by name with the last: the same
   display unchanged is nothing (the desktop repeats the set at every
   display change and on connect, so a repeat is harmless); a display whose
   place or mode changed is told so (geometry and mode, the logical
   position and size, done); a new one is a new global; a display not named
   since the last end is gone -- its global removed (wl_global_remove) and
   destroyed BC_OUTPUT_LINGER_MS later, as wlroots does, its windows moved
   to the primary display first. Removals go out before additions, so a
   name freed is free for the new display (Xwayland refuses a name an
   output still has). The first set replaces the outputs of before it. A
   set naming no display is refused: the layout stands.

   `WINDOW primary <name>` is X's primary display (the X section), and the
   display a window the desktop has not yet placed is on.

   Without a layout -- a desktop older than 0.3.88 sends none -- the
   outputs are as before it: one per display mode (bc_output). */

static void output_send_geometry(struct bc_output *o, struct wl_resource *r)
{
    wl_output_send_geometry(r, o->x, o->y, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Blit", "blit-compositor",
                            WL_OUTPUT_TRANSFORM_NORMAL);
}

/* ADR 0242: what a client is told of an output's scale. Xwayland is told 1
   and real pixels, always (X's coordinates do not change with the scale);
   every other client the whole-number scale at or above the display's,
   and a logical size of its pixels over the scale. */
static int output_is_x(struct wl_resource *r)
{
    return g_server && g_server->x.client && wl_resource_get_client(r) == g_server->x.client;
}

static int32_t output_int_scale(const struct bc_output *o, struct wl_resource *r)
{
    uint32_t pct = o->scale_pct ? o->scale_pct : 100;
    return output_is_x(r) ? 1 : (int32_t)((pct + 99) / 100);
}

static void output_logical_size(const struct bc_output *o, struct wl_resource *r, int32_t *w, int32_t *h)
{
    uint32_t pct = o->scale_pct ? o->scale_pct : 100;
    if (output_is_x(r) || pct == 100) { *w = o->width; *h = o->height; return; }
    *w = (int32_t)(((int64_t)o->width * 100 + pct / 2) / pct);
    *h = (int32_t)(((int64_t)o->height * 100 + pct / 2) / pct);
}

static void output_send_mode(struct bc_output *o, struct wl_resource *r)
{
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, o->width,
                        o->height, (int32_t)o->refresh_mhz);
}

static void xdg_output_send_place(struct bc_output *o, struct wl_resource *r)
{
    int32_t w, h;
    output_logical_size(o, r, &w, &h);
    zxdg_output_v1_send_logical_position(r, o->x, o->y);
    zxdg_output_v1_send_logical_size(r, w, h);
}

/* The output's place or mode changed: every client that bound it told,
   wl_output's events and xdg_output's, then done (xdg_output's own done
   only before its version 3, which ends with wl_output's). */
static void output_changed(struct bc_output *o, int moved)
{
    struct wl_resource *r;
    wl_resource_for_each(r, &o->resources) {
        if (moved) output_send_geometry(o, r);
        output_send_mode(o, r);
        if (wl_resource_get_version(r) >= WL_OUTPUT_SCALE_SINCE_VERSION)
            wl_output_send_scale(r, output_int_scale(o, r));
    }
    wl_resource_for_each(r, &o->xdg_resources) {
        xdg_output_send_place(o, r);
        if (wl_resource_get_version(r) < 3) zxdg_output_v1_send_done(r);
    }
    wl_resource_for_each(r, &o->resources)
        if (wl_resource_get_version(r) >= WL_OUTPUT_DONE_SINCE_VERSION)
            wl_output_send_done(r);
}

/* The client's resource for output `o`, or NULL if it has not bound it. */
static struct wl_resource *output_resource(struct bc_output *o, struct wl_client *client)
{
    struct wl_resource *r;
    wl_resource_for_each(r, &o->resources)
        if (wl_resource_get_client(r) == client) return r;
    return NULL;
}

/* wl_surface.enter or leave for every output resource the surface's client
   holds of `o` (a client may bind one global more than once). */
static void output_surface_event(struct bc_output *o, struct bc_surface *surface, int enter)
{
    struct wl_client *client = wl_resource_get_client(surface->resource);
    struct wl_resource *r;
    wl_resource_for_each(r, &o->resources) {
        if (wl_resource_get_client(r) != client) continue;
        if (enter) wl_surface_send_enter(surface->resource, r);
        else wl_surface_send_leave(surface->resource, r);
    }
}

/* ADR 0242: a Wayland top-level's tree takes display `o`'s scale when it
   is announced, before its first line in pixels (120 on no display). A
   later change goes through window_scale_follow. */
static void window_take_scale(struct bc_xdg *x, struct bc_output *o)
{
    if (x->scale_n) return;
    x->scale_n = x->conf_n = output_scale_n(o);
    if (x->scale_n != BC_SCALE_ONE && x->id) logf_("window %u: scale %u%%", x->id, o->scale_pct);
}

/* ADR 0242 step 3: a Wayland top-level whose display's scale is not the
   one its program was told -- the display's scale changed (layout_end),
   or the window went to a display of another scale (WINDOW output, a
   display gone) -- is told the new one on every surface of its tree, and
   configured again at the desktop's last size with it, by the compositor:
   the desktop's pixels did not change, so neither side's repeat filter
   would pass a WINDOW size. The tree keeps its applied scale until the
   commit that acknowledges that configure (window_scale_apply); a window
   with no configure to acknowledge (unmapped) takes it at once. A second
   change before the acknowledgement is configured again the same way,
   even back to the applied scale. Nothing at an unchanged scale. */
static void window_scale_follow(struct bc_xdg *x)
{
    struct bc_server *s = x->server;
    struct bc_xdg *e;
    uint32_t n;
    if (!window_is_toplevel(x) || x->xwin || x->id == 0 || x->scale_n == 0 || x->output == NULL) return;
    n = output_scale_n(x->output);
    if (n == x->conf_n) return;
    logf_("window %u: on %s at %u%% (was %u%%): told and configured again", x->id, x->output->name,
          x->output->scale_pct, x->conf_n * 5 / 6);
    /* A change not yet acknowledged stays known: its configure may be
       the one the program acknowledges next. */
    x->prev_n = x->scale_wait ? x->conf_n : 0;
    x->prev_serial = x->scale_serial;
    x->conf_n = n;
    /* Its tree by its pictures, not their outputs (a subsurface's is set
       only when it is said); the drag icon with its dragging window. */
    if (x->surface) surface_scale_tell(x->surface);
    wl_list_for_each(e, &s->windows, link)
        if (e != x && e->surface && pic_top(e) == x) surface_scale_tell(e->surface);
    if (s->dragout.icon && s->dragout.window == x) surface_scale_tell(s->dragout.icon);
    if (x->toplevel && x->initial) {
        send_toplevel_configure(x);
        x->scale_serial = x->serial;
        x->scale_wait = 1;
    } else {
        x->scale_next = n;
        window_scale_apply(x);
    }
}

/* ADR 0242 step 3: the tree takes the scale its program was configured at
   -- at the commit after the acknowledgement, before anything of that
   commit is said -- and every line of it in pixels is said again in the
   new units before its frame: its popups (parents first) and their views,
   the subsurfaces of it and of each popup, bottom to top; its own limits
   and geometry with this commit's (surface_apply, scale_resay), its view
   with its frame (picture_frame), or without one when it changed. */
static void window_scale_apply(struct bc_xdg *x)
{
    struct bc_server *s = x->server;
    struct bc_xdg *e;
    uint32_t n = x->scale_next;
    x->scale_next = 0;
    if (n == x->conf_n) {
        x->scale_wait = 0;
        x->prev_n = 0;
    }
    if (n == 0 || n == x->scale_n) return;
    x->scale_n = n;
    if (x->id == 0) return;
    logf_("window %u: scale %u%%", x->id, x->scale_n * 5 / 6);
    x->scale_resay = 1;
    wl_list_for_each_reverse(e, &s->windows, link)
        if (e->popup && e->id && e->parent && e->parent->id && pic_top(e) == x) {
            popup_say(e);
            view_say(e);
        }
    /* Each subsurface said again, its place in the order made unknown. */
    wl_list_for_each(e, &s->windows, link)
        if (e->subsurface && pic_top(e) == x) e->sent_index = -1;
    subs_show(x, NULL, 1);
    wl_list_for_each_reverse(e, &s->windows, link)
        if (e->popup && e->id && pic_top(e) == x) subs_show(e, NULL, 1);
}

/* Moves a window (and so its surface) onto output `o`, NULL for none. */
static void window_set_output(struct bc_xdg *x, struct bc_output *o)
{
    if (x->output == o) return;
    if (x->output) {
        if (x->surface) output_surface_event(x->output, x->surface, 0);
        --x->output->windows;
    }
    x->output = o;
    if (o) {
        ++o->windows;
        if (x->surface) {
            output_surface_event(o, x->surface, 1);
            surface_scale_tell(x->surface);
        }
        /* ADR 0242: a Wayland top-level on a display of another scale is
           told it and configured again (window_scale_follow). */
        if (window_is_toplevel(x) && !x->xwin) window_scale_follow(x);
    }
}

static const struct wl_output_interface output_impl = {
    .release = bc_destroy_request,
};

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct bc_output *o = data;
    struct bc_xdg *x;
    struct wl_resource *r = wl_resource_create(client, &wl_output_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &output_impl, o, unlink_resource);
    wl_list_insert(&o->resources, wl_resource_get_link(r));
    output_send_geometry(o, r);
    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION)
        wl_output_send_scale(r, output_int_scale(o, r));
    if (version >= WL_OUTPUT_NAME_SINCE_VERSION)
        wl_output_send_name(r, o->name);
    if (version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION)
        wl_output_send_description(r, "Blit desktop");
    output_send_mode(o, r);
    if (version >= WL_OUTPUT_DONE_SINCE_VERSION)
        wl_output_send_done(r);
    /* The client's windows already on this output enter it now. */
    wl_list_for_each(x, &g_server->windows, link)
        if (x->output == o && x->surface && wl_resource_get_client(x->surface->resource) == client)
            wl_surface_send_enter(x->surface->resource, r);
}

/* A new output and its global, at the tail of the list. `name` NULL: an
   output of before the layout, BLIT-<n>. */
static struct bc_output *output_create(struct bc_server *s, const char *name, int32_t x, int32_t y, int32_t w,
                                       int32_t h, uint32_t mhz)
{
    struct bc_output *o = calloc(1, sizeof(*o));
    if (o == NULL) return NULL;
    wl_list_init(&o->resources);
    wl_list_init(&o->xdg_resources);
    o->x = x;
    o->y = y;
    o->width = w;
    o->height = h;
    o->refresh_mhz = mhz;
    o->scale_pct = 100;
    o->number = wl_list_length(&s->outputs) + 1;
    if (name) snprintf(o->name, sizeof(o->name), "%s", name);
    else snprintf(o->name, sizeof(o->name), "BLIT-%d", o->number);
    o->laid = name != NULL;
    /* At the tail: without a layout the first is BLIT-1, the default output. */
    wl_list_insert(s->outputs.prev, &o->link);
    o->global = wl_global_create(s->display, &wl_output_interface,
                                 BC_VERSION(4, wl_output_interface), o, bind_output);
    if (o->global == NULL) {
        wl_list_remove(&o->link);
        free(o);
        return NULL;
    }
    return o;
}

/* The resources still bound to a destroyed output: inert from here on
   (their requests are destroy and release only; an xdg_output asked of
   one says nothing). */
static void output_detach(struct wl_list *list)
{
    while (!wl_list_empty(list)) {
        struct wl_resource *r = wl_resource_from_link(list->next);
        wl_list_remove(wl_resource_get_link(r));
        wl_list_init(wl_resource_get_link(r));
        wl_resource_set_user_data(r, NULL);
    }
}

static void output_free(struct bc_output *o)
{
    if (o->destroy) wl_event_source_remove(o->destroy);
    if (o->global) wl_global_destroy(o->global);
    output_detach(&o->resources);
    output_detach(&o->xdg_resources);
    wl_list_remove(&o->link);
    free(o);
}

static int output_destroy_due(void *data)
{
    output_free(data);
    return 0;
}

/* The output of mode w x h at mhz, without a layout: one that has it, else
   one no window is on given it (its clients see the mode change), else a
   new global. */
static struct bc_output *output_for_mode(struct bc_server *s, int32_t w, int32_t h, uint32_t mhz)
{
    struct bc_output *o, *idle = NULL;
    wl_list_for_each(o, &s->outputs, link) {
        if (o->width == w && o->height == h && o->refresh_mhz == mhz) return o;
        if (o->windows == 0 && idle == NULL) idle = o;
    }
    if (idle == NULL) return output_create(s, NULL, 0, 0, w, h, mhz);
    idle->width = w;
    idle->height = h;
    idle->refresh_mhz = mhz;
    output_changed(idle, 0);
    return idle;
}

/* The display of the layout named `name`, NULL none. */
static struct bc_output *output_named(struct bc_server *s, const char *name)
{
    struct bc_output *o;
    wl_list_for_each(o, &s->outputs, link)
        if (o->laid && strcmp(o->name, name) == 0) return o;
    return NULL;
}

/* The output a window the desktop has not yet placed on a display is on:
   the primary display, else the first (without a layout, BLIT-1). */
static struct bc_output *output_default(struct bc_server *s)
{
    struct bc_output *o;
    if (s->layout && s->primary[0] && (o = output_named(s, s->primary)) != NULL) return o;
    wl_list_for_each(o, &s->outputs, link)
        return o;
    return NULL;
}

/* With a layout, `WINDOW output`'s mode as a display: the one display of
   that size, the refresh telling two apart; when it still names more than
   one (two displays of one mode: the line carries no name), the window
   stays on the one of them it is on, else goes to the primary of them,
   else the first, and *several says how many matched. NULL: no display
   has that size. */
static struct bc_output *output_for_display_mode(struct bc_server *s, struct bc_xdg *x, int32_t w, int32_t h,
                                                 uint32_t mhz, int *several)
{
    struct bc_output *o, *first = NULL, *primary = NULL;
    int sized = 0, timed = 0, here = 0;
    wl_list_for_each(o, &s->outputs, link) {
        if (o->width != w || o->height != h) continue;
        ++sized;
        if (o->refresh_mhz == mhz) ++timed;
    }
    *several = 0;
    if (sized == 0) return NULL;
    wl_list_for_each(o, &s->outputs, link) {
        if (o->width != w || o->height != h || (timed && o->refresh_mhz != mhz)) continue;
        if (first == NULL) first = o;
        if (o == x->output) here = 1;
        if (s->primary[0] && strcmp(o->name, s->primary) == 0) primary = o;
    }
    if ((timed ? timed : sized) == 1) return first;
    *several = timed ? timed : sized;
    return here ? x->output : primary ? primary : first;
}

static void x_follow(struct bc_xdg *x, int32_t from_x, int32_t from_y);
static void x_layout_changed(struct bc_server *s);

/* A window and the popups opened from it go to output `o`; an X toplevel
   follows its display in X space (x_follow). */
static void window_move_output(struct bc_server *s, struct bc_xdg *x, struct bc_output *o)
{
    struct bc_xdg *other;
    struct bc_output *was = x->output;
    window_set_output(x, o);
    wl_list_for_each(other, &s->windows, link)
        if (window_is_popup(other) && other->parent == x && other->id) window_set_output(other, o);
    if (x->xwin && was != o) x_follow(x, was ? was->x : 0, was ? was->y : 0);
}

/* `WINDOW layout <name> ...`: one display of the set being sent. A name
   said twice in one set is its last line. */
static void layout_line(struct bc_server *s, const BcLine *l)
{
    int i;
    for (i = 0; i < s->staged_n; ++i)
        if (strcmp(s->staged[i].name, l->name) == 0) break;
    if (i == s->staged_n) {
        if (s->staged_n == BC_DISPLAYS) {
            if (!s->staged_over) logf_("WINDOW layout: more than %d displays; %s and later ignored", BC_DISPLAYS,
                                       l->name);
            s->staged_over = 1;
            return;
        }
        ++s->staged_n;
    }
    snprintf(s->staged[i].name, sizeof(s->staged[i].name), "%s", l->name);
    s->staged[i].x = l->x;
    s->staged[i].y = l->y;
    s->staged[i].width = l->width;
    s->staged[i].height = l->height;
    s->staged[i].refresh_mhz = l->refresh_mhz;
    s->staged[i].scale_pct = l->scale_pct ? l->scale_pct : 100;
}

/* `WINDOW layout end`: the set applied (the section's comment). */
static void layout_end(struct bc_server *s)
{
    struct wl_list kept, leaving;
    struct bc_output *o, *tmp, *dest;
    struct bc_xdg *x;
    int i, changed = 0;
    if (s->staged_n == 0) {
        logf_("WINDOW layout end with no display: refused, the layout stands");
        return;
    }
    wl_list_init(&kept);
    wl_list_init(&leaving);
    wl_list_for_each(o, &s->outputs, link)
        o->named = 0;
    for (i = 0; i < s->staged_n; ++i)
        if ((o = output_named(s, s->staged[i].name)) != NULL) o->named = 1;
    /* The displays gone: removed first, announced before any new one. */
    wl_list_for_each_safe(o, tmp, &s->outputs, link)
        if (!o->named) {
            wl_global_remove(o->global);
            wl_list_remove(&o->link);
            wl_list_insert(leaving.prev, &o->link);
            logf_("display %s: gone", o->name);
            changed = 1;
        }
    /* The set, in its order: changed in place or new. */
    for (i = 0; i < s->staged_n; ++i) {
        const struct bc_display *d = &s->staged[i];
        o = output_named(s, d->name);
        if (o == NULL) {
            o = output_create(s, d->name, d->x, d->y, d->width, d->height, d->refresh_mhz);
            if (o == NULL) {
                logf_("display %s: no global (out of memory)", d->name);
                continue;
            }
            o->scale_pct = d->scale_pct;
            logf_("display %s: %dx%d at %d,%d, %u mHz (new)", d->name, d->width, d->height, d->x, d->y,
                  d->refresh_mhz);
            changed = 1;
        } else if (o->x != d->x || o->y != d->y || o->width != d->width || o->height != d->height ||
                   o->refresh_mhz != d->refresh_mhz || o->scale_pct != d->scale_pct) {
            int moved = o->x != d->x || o->y != d->y;
            if (o->scale_pct != d->scale_pct)
                logf_("display %s: program scale %u%%", d->name, d->scale_pct);
            o->scale_pct = d->scale_pct;
            o->follow = 1;
            o->from_x = o->x;
            o->from_y = o->y;
            o->x = d->x;
            o->y = d->y;
            o->width = d->width;
            o->height = d->height;
            o->refresh_mhz = d->refresh_mhz;
            output_changed(o, moved);
            logf_("display %s: %dx%d at %d,%d, %u mHz", d->name, d->width, d->height, d->x, d->y,
                  d->refresh_mhz);
            changed = 1;
        }
        wl_list_remove(&o->link);
        wl_list_insert(kept.prev, &o->link);
    }
    /* Nothing is left in the list but what could not be moved: the kept
       become the list, in the set's order. */
    wl_list_insert_list(kept.prev, &s->outputs);
    wl_list_init(&s->outputs);
    wl_list_insert_list(&s->outputs, &kept);
    s->staged_n = 0;
    s->staged_over = 0;
    if (!s->layout) {
        logf_("the desktop's display layout: one output per display from here on");
        s->layout = 1;
        changed = 1;
    }
    s->layout_w = s->layout_h = 0;
    wl_list_for_each(o, &s->outputs, link) {
        if (o->x + o->width > s->layout_w) s->layout_w = o->x + o->width;
        if (o->y + o->height > s->layout_h) s->layout_h = o->y + o->height;
    }
    /* The X windows of a display moved or resized with it, inside the new
       extent. */
    wl_list_for_each(o, &s->outputs, link) {
        if (!o->follow) continue;
        o->follow = 0;
        wl_list_for_each(x, &s->windows, link)
            if (x->output == o && x->xwin && !x->xpopup) x_follow(x, o->from_x, o->from_y);
    }
    /* The windows of the displays gone, to the primary; their globals are
       destroyed a moment later. */
    dest = output_default(s);
    wl_list_for_each_safe(o, tmp, &leaving, link) {
        wl_list_for_each(x, &s->windows, link)
            if (x->output == o && window_is_toplevel(x)) window_move_output(s, x, dest);
        wl_list_for_each(x, &s->windows, link)
            if (x->output == o) window_set_output(x, dest);
        wl_list_remove(&o->link);
        wl_list_insert(&s->outputs_gone, &o->link);
        o->destroy = wl_event_loop_add_timer(s->loop, output_destroy_due, o);
        if (o->destroy == NULL) output_free(o);
        else wl_event_source_timer_update(o->destroy, BC_OUTPUT_LINGER_MS);
    }
    if (changed) {
        logf_("layout: %d displays, %dx%d", wl_list_length(&s->outputs), s->layout_w, s->layout_h);
        x_layout_changed(s);
    }
    /* ADR 0242 step 3: each Wayland top-level on a display whose scale
       changed in place, after its outputs said so (output_changed). */
    wl_list_for_each(x, &s->windows, link)
        if (window_is_toplevel(x) && !x->xwin) window_scale_follow(x);
}

/* `WINDOW primary <name>`. */
static void layout_primary(struct bc_server *s, const char *name)
{
    if (strcmp(s->primary, name) == 0) return;
    snprintf(s->primary, sizeof(s->primary), "%s", name);
    logf_("primary display: %s%s", name,
          s->layout && output_named(s, name) == NULL ? " (not in the layout yet)" : "");
    x_layout_changed(s);
}

/* ---- zxdg_output_manager_v1: each display's place and name ---- */

static const struct zxdg_output_v1_interface xdg_output_impl = {
    .destroy = bc_destroy_request,
};

static void xdg_output_get(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                           struct wl_resource *output)
{
    struct bc_output *o = wl_resource_get_user_data(output);
    int version = wl_resource_get_version(manager);
    struct wl_resource *r = wl_resource_create(client, &zxdg_output_v1_interface, version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &xdg_output_impl, o, unlink_resource);
    if (o == NULL) {
        /* Of an output destroyed already: nothing to say. */
        wl_list_init(wl_resource_get_link(r));
        return;
    }
    wl_list_insert(&o->xdg_resources, wl_resource_get_link(r));
    xdg_output_send_place(o, r);
    if (version >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION) zxdg_output_v1_send_name(r, o->name);
    if (version >= ZXDG_OUTPUT_V1_DESCRIPTION_SINCE_VERSION) zxdg_output_v1_send_description(r, "Blit desktop");
    /* Version 3 ends with wl_output's done (Xwayland applies an output's
       place at it); before it, with xdg_output's own. */
    if (version >= 3) {
        if (wl_resource_get_version(output) >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(output);
    } else {
        zxdg_output_v1_send_done(r);
    }
}

static const struct zxdg_output_manager_v1_interface xdg_output_manager_impl = {
    .destroy = bc_destroy_request,
    .get_xdg_output = xdg_output_get,
};

static void bind_xdg_output_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zxdg_output_manager_v1_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &xdg_output_manager_impl, data, NULL);
}

/* ---- wl_seat: keyboard and pointer (their events: the input section) ---- */

/* ---- the pointer's shape (ADR 0229) ----

   One source of cursors: Blit's own pointer art, chosen by name
   (blit_pointer_name_shape, OSC 22). A program names its shape with
   wp_cursor_shape_v1 -- the shapes are CSS cursor names, the vocabulary
   Blit's table speaks -- and the compositor tells the desktop `WINDOW
   cursor <id> <name>` for the top-level whose surface has the pointer; the
   desktop relays it to Blit as that window's OSC 22 shape. A program's own
   cursor images (wl_pointer.set_cursor with a surface) are never drawn:
   that is `default`, the display's own pointer. set_cursor with no
   surface hides the pointer: `none`. Only the program with the pointer
   sets it. */

static const char *const bc_cursor_names[] = {
    NULL, "default", "context-menu", "help", "pointer", "progress", "wait", "cell", "crosshair",
    "text", "vertical-text", "alias", "copy", "move", "no-drop", "not-allowed", "grab", "grabbing",
    "e-resize", "n-resize", "ne-resize", "nw-resize", "s-resize", "se-resize", "sw-resize",
    "w-resize", "ew-resize", "ns-resize", "nesw-resize", "nwse-resize", "col-resize", "row-resize",
    "all-scroll", "zoom-in", "zoom-out", "dnd-ask", "all-resize",
};

/* The window of the program with the pointer is given `name`, once per
   change. */
static void cursor_set(struct bc_server *s, struct wl_client *client, const char *name)
{
    struct bc_xdg *x;
    if (s->ptr_focus == NULL || wl_resource_get_client(s->ptr_focus->resource) != client) return;
    x = surface_window(s->ptr_focus);
    if (x == NULL) return;
    snprintf(x->cursor, sizeof(x->cursor), "%s", name);
    window_cursor_send(x);
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *resource,
                               uint32_t serial, struct wl_resource *surface, int32_t x, int32_t y)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    (void)serial; (void)x; (void)y;
    if (surface && client != s->x.client) {
        struct bc_surface *cs = wl_resource_get_user_data(surface);
        if (!cs->cursor_logged) {
            cs->cursor_logged = 1;
            logf_("cursor: a program's own cursor image is shown as the display's pointer "
                  "(it names no shape: wp_cursor_shape_v1 is the way)");
        }
    }
    /* Xwayland's image is X's cursor, which X names (the X section). */
    cursor_set(s, client, x_cursor_of(s, client, surface != NULL));
}

static void shape_set(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                      uint32_t shape)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    (void)serial;
    if (shape == 0 || shape >= sizeof(bc_cursor_names) / sizeof(bc_cursor_names[0]) ||
        (shape >= 35 && wl_resource_get_version(resource) < 2)) {
        wl_resource_post_error(resource, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE, "shape %u", shape);
        return;
    }
    if (s) cursor_set(s, client, bc_cursor_names[shape]);
}

static const struct wp_cursor_shape_device_v1_interface shape_device_impl = {
    .destroy = bc_destroy_request,
    .set_shape = shape_set,
};

/* A device for a pointer carries the server; one for a tablet tool (Blit
   has no tablets yet) carries none and changes nothing. */
static void shape_device_create(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                                struct bc_server *s)
{
    struct wl_resource *r = wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                                               wl_resource_get_version(manager), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &shape_device_impl, s, NULL);
}

static void shape_get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                              struct wl_resource *pointer)
{
    (void)pointer;
    shape_device_create(client, resource, id, wl_resource_get_user_data(resource));
}

static void shape_get_tablet_tool(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                                  struct wl_resource *tool)
{
    (void)tool;
    shape_device_create(client, resource, id, NULL);
}

static const struct wp_cursor_shape_manager_v1_interface shape_manager_impl = {
    .destroy = bc_destroy_request,
    .get_pointer = shape_get_pointer,
    .get_tablet_tool_v2 = shape_get_tablet_tool,
};

static void bind_shape_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wp_cursor_shape_manager_v1_interface,
                                               (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &shape_manager_impl, data, NULL);
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = bc_destroy_request,
};

static const struct wl_keyboard_interface keyboard_impl = {
    .release = bc_destroy_request,
};

static const struct wl_touch_interface touch_impl = {
    .release = bc_destroy_request,
};

static void seat_get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct wl_resource *r = wl_resource_create(client, &wl_pointer_interface,
                                               wl_resource_get_version(resource), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &pointer_impl, s, unlink_resource);
    wl_list_insert(&s->pointers, wl_resource_get_link(r));
    if (s->ptr_focus && wl_resource_get_client(s->ptr_focus->resource) == client)
        wl_pointer_send_enter(r, wl_display_next_serial(s->display), s->ptr_focus->resource,
                              wl_fixed_from_double(s->ptr_x), wl_fixed_from_double(s->ptr_y));
}

static void seat_get_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct wl_resource *r = wl_resource_create(client, &wl_keyboard_interface,
                                               wl_resource_get_version(resource), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &keyboard_impl, s, unlink_resource);
    wl_list_insert(&s->keyboards, wl_resource_get_link(r));
    keyboard_send_keymap(s, r);
    if (wl_resource_get_version(r) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info(r, s->repeat_rate, s->repeat_delay);
    if (s->kbd_focus && wl_resource_get_client(s->kbd_focus->resource) == client) {
        struct wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(r, wl_display_next_serial(s->display), s->kbd_focus->resource, &keys);
        wl_array_release(&keys);
        keyboard_send_modifiers(s, 1);
    }
}

static void seat_get_touch(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    /* Not advertised; created only so a client that asks anyway is not
       killed for it. */
    struct wl_resource *r = wl_resource_create(client, &wl_touch_interface,
                                               wl_resource_get_version(resource), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &touch_impl, NULL, NULL);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = bc_destroy_request,
};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wl_seat_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &seat_impl, data, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (version >= WL_SEAT_NAME_SINCE_VERSION)
        wl_seat_send_name(r, "seat0");
}

/* ---- xdg_positioner ---- */

static void positioner_set_size(struct wl_client *client, struct wl_resource *resource,
                                int32_t w, int32_t h)
{
    struct bc_positioner *p = wl_resource_get_user_data(resource);
    (void)client;
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "size %dx%d", w, h);
        return;
    }
    p->width = w;
    p->height = h;
}

static void positioner_set_anchor_rect(struct wl_client *client, struct wl_resource *resource,
                                       int32_t x, int32_t y, int32_t w, int32_t h)
{
    struct bc_positioner *p = wl_resource_get_user_data(resource);
    (void)client;
    if (w < 0 || h < 0) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "anchor %dx%d", w, h);
        return;
    }
    p->ax = x; p->ay = y; p->aw = w; p->ah = h;
}

static void positioner_set_anchor(struct wl_client *client, struct wl_resource *resource,
                                  uint32_t anchor)
{
    struct bc_positioner *p = wl_resource_get_user_data(resource);
    (void)client;
    if (anchor > XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "anchor %u", anchor);
        return;
    }
    p->anchor = anchor;
}

static void positioner_set_gravity(struct wl_client *client, struct wl_resource *resource,
                                   uint32_t gravity)
{
    struct bc_positioner *p = wl_resource_get_user_data(resource);
    (void)client;
    if (gravity > XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "gravity %u", gravity);
        return;
    }
    p->gravity = gravity;
}

static void positioner_set_constraint_adjustment(struct wl_client *client,
                                                 struct wl_resource *resource, uint32_t adj)
{
    /* The desktop may draw a popup past its parent's window: nothing is
       constrained here. */
    (void)client; (void)resource; (void)adj;
}

static void positioner_set_offset(struct wl_client *client, struct wl_resource *resource,
                                  int32_t x, int32_t y)
{
    struct bc_positioner *p = wl_resource_get_user_data(resource);
    (void)client;
    p->dx = x;
    p->dy = y;
}

static void positioner_set_reactive(struct wl_client *client, struct wl_resource *resource)
{
    (void)client; (void)resource;
}

static void positioner_set_parent_size(struct wl_client *client, struct wl_resource *resource,
                                       int32_t w, int32_t h)
{
    (void)client; (void)resource; (void)w; (void)h;
}

static void positioner_set_parent_configure(struct wl_client *client,
                                            struct wl_resource *resource, uint32_t serial)
{
    (void)client; (void)resource; (void)serial;
}

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = bc_destroy_request,
    .set_size = positioner_set_size,
    .set_anchor_rect = positioner_set_anchor_rect,
    .set_anchor = positioner_set_anchor,
    .set_gravity = positioner_set_gravity,
    .set_constraint_adjustment = positioner_set_constraint_adjustment,
    .set_offset = positioner_set_offset,
    .set_reactive = positioner_set_reactive,
    .set_parent_size = positioner_set_parent_size,
    .set_parent_configure = positioner_set_parent_configure,
};

static void positioner_destroyed(struct wl_resource *resource)
{
    free(wl_resource_get_user_data(resource));
}

/* The popup's top-left relative to its parent's window geometry: the
   anchor point on the anchor rectangle, the popup placed from it toward
   the gravity, then the offset; unconstrained (xdg-shell's rules). */
static void positioner_place(const struct bc_positioner *p, int32_t *x, int32_t *y)
{
    int32_t px, py;
    switch (p->anchor) {
    case XDG_POSITIONER_ANCHOR_TOP: case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT: py = p->ay; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM: case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: py = p->ay + p->ah; break;
    default: py = p->ay + p->ah / 2; break;
    }
    switch (p->anchor) {
    case XDG_POSITIONER_ANCHOR_LEFT: case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: px = p->ax; break;
    case XDG_POSITIONER_ANCHOR_RIGHT: case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: px = p->ax + p->aw; break;
    default: px = p->ax + p->aw / 2; break;
    }
    switch (p->gravity) {
    case XDG_POSITIONER_GRAVITY_TOP: case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT: py -= p->height; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM: case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: break;
    default: py -= p->height / 2; break;
    }
    switch (p->gravity) {
    case XDG_POSITIONER_GRAVITY_LEFT: case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: px -= p->width; break;
    case XDG_POSITIONER_GRAVITY_RIGHT: case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: break;
    default: px -= p->width / 2; break;
    }
    *x = px + p->dx;
    *y = py + p->dy;
}

/* ---- xdg_toplevel ---- */

static struct bc_xdg *toplevel_xdg(struct wl_resource *resource)
{
    return wl_resource_get_user_data(resource);
}

/* A toplevel's transient parent, of either kind (xdg_toplevel.set_parent,
   X's WM_TRANSIENT_FOR): `WINDOW parent` when it changes after `WINDOW new`. */
static void window_set_parent(struct bc_xdg *x, struct bc_xdg *p)
{
    int before = xdg_parent_id(x);
    if (p == x) p = NULL;
    x->parent = p;
    if (x->id && xdg_parent_id(x) != before)
        bc_wire_line(&x->server->wire, "WINDOW parent %u %d", x->id, xdg_parent_id(x));
}

static void toplevel_set_parent(struct wl_client *client, struct wl_resource *resource,
                                struct wl_resource *parent)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x) window_set_parent(x, parent ? toplevel_xdg(parent) : NULL);
}

static void toplevel_set_title(struct wl_client *client, struct wl_resource *resource,
                               const char *title)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x) window_set_title(x, title);
}

static void toplevel_set_app_id(struct wl_client *client, struct wl_resource *resource,
                                const char *appid)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x) window_set_appid(x, appid);
}

/* A program's own frame asks the desktop to run a drag or show the window
   menu (ADR 0229): only while a press the compositor delivered to that
   window is still down, so no program starts one by itself. `press_ok` is
   what the request says of that press: xdg names its serial, X's
   _NET_WM_MOVERESIZE its button (the X section). One rule for both. */
static int window_grab_ok(struct bc_xdg *x, int press_ok)
{
    struct bc_server *s;
    if (x == NULL || x->id == 0) return 0;
    s = x->server;
    if (s->link != BC_LINK_UP || !s->wire.window || s->buttons_down == 0 || !press_ok ||
        surface_window(s->ptr_focus) != x) {
        logf_("window %u: a move, resize or menu without a press on it is ignored", x->id);
        return 0;
    }
    return 1;
}

static struct bc_xdg *toplevel_grab_window(struct wl_resource *resource, uint32_t serial)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    if (x == NULL) return NULL;
    return window_grab_ok(x, serial == x->server->button_serial) ? x : NULL;
}

/* `WINDOW move` and `WINDOW resize <edges>`, for a window window_grab_ok
   let through. */
static void window_move(struct bc_xdg *x)
{
    bc_wire_line(&x->server->wire, "WINDOW move %u", x->id);
}

static void window_resize(struct bc_xdg *x, const char *edges)
{
    bc_wire_line(&x->server->wire, "WINDOW resize %u %s", x->id, edges);
}

static void toplevel_show_window_menu(struct wl_client *client, struct wl_resource *resource,
                                      struct wl_resource *seat, uint32_t serial, int32_t mx,
                                      int32_t my)
{
    struct bc_xdg *x = toplevel_grab_window(resource, serial);
    (void)client; (void)seat;
    /* x, y are in window geometry coordinates: the surface's are the
       geometry's origin plus them. */
    if (x) bc_wire_line(&x->server->wire, "WINDOW menu %u %d %d", x->id, bc_scale_edge(x->gx + mx, pic_scale_n(x)),
                        bc_scale_edge(x->gy + my, pic_scale_n(x)));
}

static void toplevel_move(struct wl_client *client, struct wl_resource *resource,
                          struct wl_resource *seat, uint32_t serial)
{
    struct bc_xdg *x = toplevel_grab_window(resource, serial);
    (void)client; (void)seat;
    if (x) window_move(x);
}

static void toplevel_resize(struct wl_client *client, struct wl_resource *resource,
                            struct wl_resource *seat, uint32_t serial, uint32_t edges)
{
    static const char *const names[] = {
        [XDG_TOPLEVEL_RESIZE_EDGE_TOP] = "top", [XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM] = "bottom",
        [XDG_TOPLEVEL_RESIZE_EDGE_LEFT] = "left", [XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT] = "top-left",
        [XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT] = "bottom-left", [XDG_TOPLEVEL_RESIZE_EDGE_RIGHT] = "right",
        [XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT] = "top-right",
        [XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT] = "bottom-right",
    };
    struct bc_xdg *x;
    (void)client; (void)seat;
    if (edges >= sizeof(names) / sizeof(names[0]) || names[edges] == NULL) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE, "edge %u", edges);
        return;
    }
    if ((x = toplevel_grab_window(resource, serial)) != NULL) window_resize(x, names[edges]);
}

static void toplevel_set_max_size(struct wl_client *client, struct wl_resource *resource,
                                  int32_t w, int32_t h)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x == NULL) return;
    if (w < 0 || h < 0) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "max %dx%d", w, h);
        return;
    }
    x->pmax_w = w;
    x->pmax_h = h;
}

static void toplevel_set_min_size(struct wl_client *client, struct wl_resource *resource,
                                  int32_t w, int32_t h)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x == NULL) return;
    if (w < 0 || h < 0) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "min %dx%d", w, h);
        return;
    }
    x->pmin_w = w;
    x->pmin_h = h;
}

/* Maximize, full screen and minimize are the program's requests, of
   either kind (xdg_toplevel's; X's _NET_WM_STATE and WM_CHANGE_STATE): the
   desktop decides, and answers with WINDOW size (xdg-shell lets a
   compositor ignore them). Until the desktop answers, the current
   configure stands. */
static void toplevel_maximize(struct bc_xdg *x, int on)
{
    if (x->maximize == on && x->size_maximized == on) return;
    x->maximize = on;
    if (x->id) bc_wire_line(&x->server->wire, "WINDOW maximize %u %s", x->id, on ? "on" : "off");
}

static void window_set_fullscreen(struct bc_xdg *x, int on)
{
    x->fullscreen = on;
    x->fullscreen_ms = now_ms();
    if (x->id) bc_wire_line(&x->server->wire, "WINDOW fullscreen %u %s", x->id, on ? "on" : "off");
}

static void window_minimize(struct bc_xdg *x)
{
    if (x->id) bc_wire_line(&x->server->wire, "WINDOW minimize %u", x->id);
    else x->minimize = 1;
}

static void toplevel_set_maximized(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x) toplevel_maximize(x, 1);
}

static void toplevel_unset_maximized(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x) toplevel_maximize(x, 0);
}

static void toplevel_set_minimized(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x) window_minimize(x);
}

static void toplevel_set_fullscreen(struct wl_client *client, struct wl_resource *resource,
                                    struct wl_resource *output)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client; (void)output;
    if (x) window_set_fullscreen(x, 1);
}

static void toplevel_unset_fullscreen(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    (void)client;
    if (x) window_set_fullscreen(x, 0);
}

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = bc_destroy_request,
    .set_parent = toplevel_set_parent,
    .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_app_id,
    .show_window_menu = toplevel_show_window_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_set_max_size,
    .set_min_size = toplevel_set_min_size,
    .set_maximized = toplevel_set_maximized,
    .unset_maximized = toplevel_unset_maximized,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_unset_fullscreen,
    .set_minimized = toplevel_set_minimized,
};

static void toplevel_destroyed(struct wl_resource *resource)
{
    struct bc_xdg *x = toplevel_xdg(resource);
    struct bc_xdg *other;
    if (x == NULL) return;
    window_gone(x);
    /* Transients name their parent by id only at WINDOW new. */
    wl_list_for_each(other, &x->server->windows, link)
        if (other->parent == x) other->parent = NULL;
    if (x->decoration) wl_resource_set_user_data(x->decoration, NULL);
    x->decoration = NULL;
    x->toplevel = NULL;
}

/* ---- xdg_popup ---- */

static void popup_grab(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *seat, uint32_t serial)
{
    /* The topmost grabbing popup has the keyboard while it is mapped
       (keyboard_target): a menu's arrows and Enter are its own. A click
       outside the program's surfaces is the desktop's to see, which sends
       `WINDOW close`, and that is popup_done. */
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    (void)client; (void)seat; (void)serial;
    if (x) x->grabbed = 1;
}

static void popup_reposition(struct wl_client *client, struct wl_resource *resource,
                             struct wl_resource *positioner, uint32_t token)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    (void)client;
    if (x == NULL) return;
    x->positioner = *(struct bc_positioner *)wl_resource_get_user_data(positioner);
    positioner_place(&x->positioner, &x->px, &x->py);
    popup_moved(x, x->px, x->py);
    if (!x->configured) return;
    xdg_popup_send_repositioned(resource, token);
    xdg_popup_send_configure(resource, x->px, x->py, x->positioner.width, x->positioner.height);
    x->serial = wl_display_next_serial(x->server->display);
    xdg_surface_send_configure(x->resource, x->serial);
}

static const struct xdg_popup_interface popup_impl = {
    .destroy = bc_destroy_request,
    .grab = popup_grab,
    .reposition = popup_reposition,
};

static void popup_destroyed(struct wl_resource *resource)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    if (x == NULL) return;
    window_gone(x);
    x->popup = NULL;
}

/* ---- xdg_surface ---- */

static void xdg_get_toplevel(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    struct wl_array caps;
    uint32_t *cap;
    if (x->toplevel || x->popup) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "already has a role");
        return;
    }
    x->toplevel = wl_resource_create(client, &xdg_toplevel_interface,
                                     wl_resource_get_version(resource), id);
    if (x->toplevel == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(x->toplevel, &toplevel_impl, x, toplevel_destroyed);
    if (wl_resource_get_version(x->toplevel) >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
        /* The window states the draft carries to the desktop. */
        wl_array_init(&caps);
        if ((cap = wl_array_add(&caps, sizeof(*cap))) != NULL)
            *cap = XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE;
        if ((cap = wl_array_add(&caps, sizeof(*cap))) != NULL)
            *cap = XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN;
        if ((cap = wl_array_add(&caps, sizeof(*cap))) != NULL)
            *cap = XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE;
        xdg_toplevel_send_wm_capabilities(x->toplevel, &caps);
        wl_array_release(&caps);
    }
}

static void xdg_get_popup(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                          struct wl_resource *parent, struct wl_resource *positioner)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    struct bc_positioner *p = wl_resource_get_user_data(positioner);
    if (x->toplevel || x->popup) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "already has a role");
        return;
    }
    if (p->width <= 0 || p->height <= 0 || p->aw <= 0 || p->ah <= 0) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                               "a positioner without a size or anchor rectangle");
        return;
    }
    x->popup = wl_resource_create(client, &xdg_popup_interface, wl_resource_get_version(resource), id);
    if (x->popup == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(x->popup, &popup_impl, x, popup_destroyed);
    x->parent = parent ? wl_resource_get_user_data(parent) : NULL;
    x->positioner = *p;
    positioner_place(p, &x->px, &x->py);
    if (x->parent == NULL)
        logf_("a popup with no parent is not shown");
    /* Its top-level's scale (ADR 0242), before its first configure. */
    if (x->surface) surface_scale_tell(x->surface);
}

static void xdg_set_window_geometry(struct wl_client *client, struct wl_resource *resource,
                                    int32_t gx, int32_t gy, int32_t gw, int32_t gh)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    (void)client;
    if (gw <= 0 || gh <= 0) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SIZE, "geometry %dx%d", gw, gh);
        return;
    }
    x->pgx = gx; x->pgy = gy; x->pgw = gw; x->pgh = gh;
    x->pending_geometry = 1;
}

static void xdg_ack_configure(struct wl_client *client, struct wl_resource *resource,
                              uint32_t serial)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    (void)client;
    /* Any configure since the last (un)map counts: a client mid-resize may
       ack an older one. An ack while none is outstanding (one sent before
       an unmap) is late, not an error. */
    if (x->configured)
        x->acked = 1;
    /* ADR 0242 step 3: a configure at a new scale acknowledged (that one
       or a later one): its next commit applies that scale. */
    if (x->toplevel && x->scale_wait) {
        if ((int32_t)(serial - x->scale_serial) >= 0) x->scale_next = x->conf_n;
        else if (x->prev_n && (int32_t)(serial - x->prev_serial) >= 0) x->scale_next = x->prev_n;
    }
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = bc_destroy_request,
    .get_toplevel = xdg_get_toplevel,
    .get_popup = xdg_get_popup,
    .set_window_geometry = xdg_set_window_geometry,
    .ack_configure = xdg_ack_configure,
};

static void xdg_surface_destroyed(struct wl_resource *resource)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    struct bc_xdg *other;
    window_gone(x);
    kept_set(x, NULL);
    if (x->toplevel) {
        struct wl_resource *toplevel = x->toplevel;
        toplevel_destroyed(toplevel);
        wl_resource_set_user_data(toplevel, NULL);
    }
    if (x->popup) wl_resource_set_user_data(x->popup, NULL);
    if (x->decoration) wl_resource_set_user_data(x->decoration, NULL);
    if (x->surface) x->surface->xdg = NULL;
    wl_list_for_each(other, &x->server->windows, link)
        if (other->parent == x) other->parent = NULL;
    wl_list_remove(&x->link);
    free(x);
}

/* ---- xdg_wm_base ---- */

static void wm_create_positioner(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct bc_positioner *p = calloc(1, sizeof(*p));
    struct wl_resource *r;
    if (p == NULL) { wl_client_post_no_memory(client); return; }
    r = wl_resource_create(client, &xdg_positioner_interface, wl_resource_get_version(resource), id);
    if (r == NULL) { free(p); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &positioner_impl, p, positioner_destroyed);
}

static void xdg_wm_record(struct bc_xdg *x, struct wl_resource *wm_base);

static void wm_get_xdg_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                               struct wl_resource *surface_resource)
{
    struct bc_surface *surface = wl_resource_get_user_data(surface_resource);
    struct bc_xdg *x;
    if (surface->role == BC_ROLE_SUBSURFACE || surface->role == BC_ROLE_XWAYLAND || surface->xdg) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "the surface already has a role");
        return;
    }
    if (surface->pending_buffer) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                               "the surface has a buffer attached");
        return;
    }
    x = calloc(1, sizeof(*x));
    if (x == NULL) { wl_client_post_no_memory(client); return; }
    x->resource = wl_resource_create(client, &xdg_surface_interface,
                                     wl_resource_get_version(resource), id);
    if (x->resource == NULL) { free(x); wl_client_post_no_memory(client); return; }
    x->server = surface->server;
    x->surface = surface;
    x->input_fd = -1;
    x->kept.fd = -1;
    surface->xdg = x;
    surface->role = BC_ROLE_XDG;
    xdg_wm_record(x, resource);
    wl_list_insert(&x->server->windows, &x->link);
    wl_resource_set_implementation(x->resource, &xdg_surface_impl, x, xdg_surface_destroyed);
}

static void wm_pong(struct wl_client *client, struct wl_resource *resource, uint32_t serial);

static const struct xdg_wm_base_interface wm_base_impl = {
    .destroy = bc_destroy_request,
    .create_positioner = wm_create_positioner,
    .get_xdg_surface = wm_get_xdg_surface,
    .pong = wm_pong,
};

static void wm_base_bound(struct bc_server *s, struct wl_resource *r);

static void bind_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &xdg_wm_base_interface, (int)version, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wm_base_bound(data, r);
}

/* ---- zxdg_decoration_manager_v1: server-side ---- */

static void decoration_mode(struct wl_resource *resource, uint32_t mode)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    if (x == NULL) return;
    if (x->decor_mode != mode) {
        x->decor_mode = mode;
        if (x->id) send_decor(x);
    }
    /* A decoration configure is followed by an xdg_surface configure: at
       once when the toplevel has its size, else with its first one. */
    if (x->configured) send_toplevel_configure(x);
}

static void decoration_set_mode(struct wl_client *client, struct wl_resource *resource, uint32_t mode)
{
    (void)client;
    decoration_mode(resource, mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                  ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                  : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void decoration_unset_mode(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    decoration_mode(resource, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static const struct zxdg_toplevel_decoration_v1_interface decoration_impl = {
    .destroy = bc_destroy_request,
    .set_mode = decoration_set_mode,
    .unset_mode = decoration_unset_mode,
};

static void decoration_destroyed(struct wl_resource *resource)
{
    struct bc_xdg *x = wl_resource_get_user_data(resource);
    if (x == NULL) return;
    x->decoration = NULL;
    /* Without the object the client decorates itself again, from its next
       commit (xdg-decoration): a toplevel destroyed right after sends no
       such line. */
    x->decor_dropped = 1;
}

static void decoration_manager_get(struct wl_client *client, struct wl_resource *resource,
                                   uint32_t id, struct wl_resource *toplevel)
{
    struct bc_xdg *x = toplevel_xdg(toplevel);
    struct wl_resource *r;
    if (x == NULL) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED, "no toplevel");
        return;
    }
    if (x->decoration) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                               "the toplevel already has a decoration object");
        return;
    }
    if (x->mapped) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
                               "the toplevel already has a buffer");
        return;
    }
    r = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface,
                           wl_resource_get_version(resource), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &decoration_impl, x, decoration_destroyed);
    x->decoration = r;
    decoration_mode(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static const struct zxdg_decoration_manager_v1_interface decoration_manager_impl = {
    .destroy = bc_destroy_request,
    .get_toplevel_decoration = decoration_manager_get,
};

static void bind_decoration_manager(struct wl_client *client, void *data, uint32_t version,
                                    uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zxdg_decoration_manager_v1_interface,
                                               (int)version, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &decoration_manager_impl, data, NULL);
}

/* ---- wp_presentation ---- */

static void presentation_feedback(struct wl_client *client, struct wl_resource *resource,
                                  struct wl_resource *surface_resource, uint32_t id)
{
    struct bc_surface *surface = wl_resource_get_user_data(surface_resource);
    struct wl_resource *r = wl_resource_create(client, &wp_presentation_feedback_interface, 1, id);
    (void)resource;
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, NULL, NULL, unlink_resource);
    wl_list_insert(surface->pending_feedback.prev, wl_resource_get_link(r));
}

static const struct wp_presentation_interface presentation_impl = {
    .destroy = bc_destroy_request,
    .feedback = presentation_feedback,
};

static void bind_presentation(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &wp_presentation_interface, (int)version, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &presentation_impl, data, NULL);
    wp_presentation_send_clock_id(r, CLOCK_MONOTONIC);
}

/* ---- the desktop's lines ---- */

static struct bc_xdg *window_by_id(struct bc_server *s, uint32_t id)
{
    struct bc_xdg *x;
    wl_list_for_each(x, &s->windows, link)
        if (x->id == id) return x;
    return NULL;
}

/* ---- input: Blit's lines on the input socket, as wl_seat events ----

   Blit connects to the compositor's input socket once per toplevel route
   (`INPUT sock <id> <path>`, sent at WINDOW new) and writes that window's
   input as lines (blit_compositor_wire.h, bc_parse_input). They become:

   - keys: wl_keyboard.key with the evdev code as it came, the xkb state
     (the keymap Blit sends on the route, compiled here as every client
     compiles it) giving wl_keyboard.modifiers. The keyboard enters
     the window whose route sends a line, and leaves it when another
     window's route sends one, when the desktop's WINDOW size drops
     `activated` for it, or when its route's socket ends (every key and
     button still down released first: Blit forgets them when a socket
     breaks).
   - the pointer: its position is in the toplevel's surface pixels; a popup
     of that toplevel under it (WINDOW popup's offset, its buffer's size)
     gets it instead, in its own pixels. While a button is down the surface
     it went down on keeps the pointer (an implicit grab). Buttons, the
     wheel (axis, value120 and discrete by the client's version) and
     wl_pointer.frame at Blit's INPUT frame.
   - relative motion: zwp_relative_pointer_v1 (below).

   The keymap comes on the route: `INPUT keymap <id> <revision> <size>
   <rate> <delay>` with a sealed memfd of Blit's xkb text (and a NUL),
   sent when the route goes live and whenever the keyboard whose keys
   reach the window changes -- configured, plugged or gone, or a key from
   another keyboard, before that key -- so the key that follows is read
   with the new keymap. Blit's own keymap and repeat, one source
   (GET /v1/input/keymap serves the same); the compositor needs no API
   and no token for it. A keymap the same as the one installed (another
   route sends it too, or only the repeat changed) is not installed again:
   compared by its bytes, since a restarted Blit counts revisions afresh. Clients are sent the new keymap at once, and new
   repeat info when the repeat changes (0 0: no repeat). Until a route's
   first keymap the keyboard is sent `no_keymap` and keys are still
   delivered. */

/* The longest keymap taken from Blit. */
#define BC_KEYMAP_BYTES (512 * 1024)
/* Descriptors a route may have passed ahead of the line they go with. */
#define BC_INPUT_FDS 4

struct bc_input_conn {
    struct wl_list link;              /* bc_server.input_conns */
    struct bc_server *server;
    int fd;
    struct wl_event_source *source;
    uint32_t id;                      /* the window its lines name */
    char buf[1024];
    size_t len;
    int fds[BC_INPUT_FDS];            /* passed with lines not yet read, oldest first */
    int nfds;
};

/* The keymap to every bound keyboard, or `no_keymap` without one. */
static void keyboard_send_keymap(struct bc_server *s, struct wl_resource *r)
{
    if (s->keymap_fd >= 0)
        wl_keyboard_send_keymap(r, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, s->keymap_fd, s->keymap_size);
    else {
        int fd = memfd_create("blit-compositor-no-keymap", MFD_CLOEXEC);
        wl_keyboard_send_keymap(r, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, fd >= 0 ? fd : 0, 0);
        if (fd >= 0) close(fd);
    }
}

/* Blit's repeat for the keyboard whose keys reach the windows: sent to
   every keyboard when it changes. */
static void repeat_apply(struct bc_server *s, int32_t rate, int32_t delay)
{
    struct wl_resource *r;
    if (rate < 0 || rate > 1000 || delay < 0 || delay > 60000 || rate == 0) rate = delay = 0;
    if (rate == s->repeat_rate && delay == s->repeat_delay) return;
    s->repeat_rate = rate;
    s->repeat_delay = delay;
    logf_("keymap: repeat %d a second after %d ms, Blit's", rate, delay);
    wl_resource_for_each(r, &s->keyboards)
        if (wl_resource_get_version(r) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
            wl_keyboard_send_repeat_info(r, rate, delay);
}

/* Blit's `INPUT keymap`: the memfd `fd` (this function's to close) holds
   `size` bytes, xkb text and a NUL. Compiled, copied into a memfd of the
   compositor's own, sealed, and sent to every keyboard, with the repeat.
   The same bytes as the installed keymap change only the repeat. */
static void keymap_from_route(struct bc_server *s, const BcInput *in, int fd)
{
    struct xkb_keymap *keymap;
    struct wl_resource *r;
    unsigned char *text, *map;
    int own;
    if (s->xkb == NULL || in->size < 2 || in->size > BC_KEYMAP_BYTES ||
        (text = mmap(NULL, in->size, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED) {
        logf_("keymap: Blit's revision %llu (%u bytes) could not be read",
              (unsigned long long)in->revision, in->size);
        close(fd);
        return;
    }
    close(fd);
    if (s->keymap_fd >= 0 && in->size == s->keymap_size &&
        (map = mmap(NULL, s->keymap_size, PROT_READ, MAP_PRIVATE, s->keymap_fd, 0)) != MAP_FAILED) {
        int same = memcmp(map, text, in->size) == 0;
        munmap(map, s->keymap_size);
        if (same) {
            munmap(text, in->size);
            logf_("keymap: Blit's revision %llu, unchanged", (unsigned long long)in->revision);
            repeat_apply(s, in->rate, in->delay);
            return;
        }
    }
    if (text[in->size - 1] != '\0' ||
        (keymap = xkb_keymap_new_from_buffer(s->xkb, (const char *)text, in->size - 1,
                                             XKB_KEYMAP_FORMAT_TEXT_V1,
                                             XKB_KEYMAP_COMPILE_NO_FLAGS)) == NULL) {
        logf_("keymap: Blit's revision %llu did not compile (%u bytes)",
              (unsigned long long)in->revision, in->size);
        munmap(text, in->size);
        repeat_apply(s, in->rate, in->delay);
        return;
    }
    own = memfd_create("blit-compositor-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (own < 0 || ftruncate(own, (off_t)in->size) != 0 ||
        (map = mmap(NULL, in->size, PROT_READ | PROT_WRITE, MAP_SHARED, own, 0)) == MAP_FAILED) {
        if (own >= 0) close(own);
        xkb_keymap_unref(keymap);
        munmap(text, in->size);
        return;
    }
    memcpy(map, text, in->size);
    munmap(map, in->size);
    munmap(text, in->size);
    fcntl(own, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    if (s->keymap_fd >= 0) close(s->keymap_fd);
    if (s->keymap) xkb_keymap_unref(s->keymap);
    s->keymap = keymap;
    s->keymap_fd = own;
    s->keymap_size = in->size;
    s->mods_sent = 0;
    logf_("keymap: %u bytes from Blit, revision %llu", in->size - 1,
          (unsigned long long)in->revision);
    wl_resource_for_each(r, &s->keyboards)
        keyboard_send_keymap(s, r);
    repeat_apply(s, in->rate, in->delay);
    /* The modifiers on the new keymap come from Blit next (`INPUT
       modifiers`): its state, not one made here, so a lock held across a
       keyboard switch stays on. */
    keyboard_send_modifiers(s, 1);
}

/* Every resource in `list` (keyboards, pointers) of the surface's client. */
#define seat_for_client(r, list, surface) \
    wl_resource_for_each(r, list) if (wl_resource_get_client(r) == wl_resource_get_client((surface)->resource))

static void keyboard_send_modifiers(struct bc_server *s, int force)
{
    struct wl_resource *r;
    uint32_t dep, lat, lock, group;
    if (s->kbd_focus == NULL || s->keymap == NULL) return;
    dep = s->mods_blit[0];
    lat = s->mods_blit[1];
    lock = s->mods_blit[2];
    group = s->mods_blit[3];
    if (!force && s->mods_sent && dep == s->mods[0] && lat == s->mods[1] && lock == s->mods[2] &&
        group == s->mods[3])
        return;
    s->mods[0] = dep; s->mods[1] = lat; s->mods[2] = lock; s->mods[3] = group;
    s->mods_sent = 1;
    seat_for_client(r, &s->keyboards, s->kbd_focus)
        wl_keyboard_send_modifiers(r, wl_display_next_serial(s->display), dep, lat, lock, group);
}

/* Every key still down released, to the focused client and the xkb state. */
/* ---- input methods (ADR 0233): text-input-v3, the engines hibr-ime's ----

   A program's text field asks for an input method with zwp_text_input_v3
   (enable, its content type, commit). While Blit says one is in use
   (`INPUT method`), and the focused program has a text input enabled that
   is not for a password or a PIN, and no ctrl, alt or super is held, each
   key pressed goes to the engine: its preedit and commits go to the program
   as preedit_string and commit_string, and a key it consumes (with its
   release) never reaches the program as a key. A key it passes, and a
   chord, commit what is held first. Leaving a program commits there; a
   field the program disables loses what was held, as it can no longer be
   told. The keys' characters are Blit's keymap's, with Blit's modifiers. */

struct bc_text_input {
    struct wl_resource *resource;
    struct bc_server *s;
    struct wl_list link;
    int enabled, pending_enabled;
    uint32_t purpose, pending_purpose;
    uint32_t hint, pending_hint;
    uint32_t commits;                 /* commit requests so far: done's serial */
    struct bc_surface *entered;       /* the surface it was told it is on */
};

static void text_input_free(struct wl_resource *resource)
{
    struct bc_text_input *t = wl_resource_get_user_data(resource);
    wl_list_remove(&t->link);
    free(t);
}

static void ti_enable(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_text_input *t = wl_resource_get_user_data(resource);
    (void)client;
    /* enable resets the state: a new field, of the normal kind until said. */
    t->pending_enabled = 1;
    t->pending_purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;
}

static void ti_disable(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_text_input *t = wl_resource_get_user_data(resource);
    (void)client;
    t->pending_enabled = 0;
}

static void ti_surrounding(struct wl_client *client, struct wl_resource *resource, const char *text,
                           int32_t cursor, int32_t anchor)
{
    (void)client; (void)resource; (void)text; (void)cursor; (void)anchor;
}

static void ti_cause(struct wl_client *client, struct wl_resource *resource, uint32_t cause)
{
    (void)client; (void)resource; (void)cause;
}

static void ti_content_type(struct wl_client *client, struct wl_resource *resource, uint32_t hint,
                            uint32_t purpose)
{
    struct bc_text_input *t = wl_resource_get_user_data(resource);
    (void)client;
    t->pending_purpose = purpose;
    t->pending_hint = hint;
}

static void ti_cursor_rectangle(struct wl_client *client, struct wl_resource *resource, int32_t x,
                                int32_t y, int32_t width, int32_t height)
{
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void ti_commit(struct wl_client *client, struct wl_resource *resource)
{
    struct bc_text_input *t = wl_resource_get_user_data(resource);
    struct bc_server *s = t->s;
    (void)client;
    ++t->commits;
    if (t->enabled && !t->pending_enabled && s->ime.engine && ime_pending(s->ime.engine)) {
        char *dropped = ime_flush(s->ime.engine);
        ime_text_free(dropped);
        logf_("input method: a field disabled while a word was held: dropped");
    }
    t->enabled = t->pending_enabled;
    t->purpose = t->pending_purpose;
    t->hint = t->pending_hint;
}

static const struct zwp_text_input_v3_interface text_input_impl = {
    .destroy = bc_destroy_request,
    .enable = ti_enable,
    .disable = ti_disable,
    .set_surrounding_text = ti_surrounding,
    .set_text_change_cause = ti_cause,
    .set_content_type = ti_content_type,
    .set_cursor_rectangle = ti_cursor_rectangle,
    .commit = ti_commit,
};

static void ti_get(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                   struct wl_resource *seat)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_text_input *t = calloc(1, sizeof(*t));
    (void)seat;
    if (t == NULL) { wl_client_post_no_memory(client); return; }
    t->resource = wl_resource_create(client, &zwp_text_input_v3_interface,
                                     wl_resource_get_version(resource), id);
    if (t->resource == NULL) { free(t); wl_client_post_no_memory(client); return; }
    t->s = s;
    wl_resource_set_implementation(t->resource, &text_input_impl, t, text_input_free);
    wl_list_insert(&s->text_inputs, &t->link);
    if (s->kbd_focus && wl_resource_get_client(s->kbd_focus->resource) == client) {
        zwp_text_input_v3_send_enter(t->resource, s->kbd_focus->resource);
        t->entered = s->kbd_focus;
    }
}

static const struct zwp_text_input_manager_v3_interface text_input_manager_impl = {
    .destroy = bc_destroy_request,
    .get_text_input = ti_get,
};

static void bind_text_input_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zwp_text_input_manager_v3_interface,
                                               (int)version, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &text_input_manager_impl, data, NULL);
}

/* Whether the program that owns surface has a text input. */
static int ime_has_text_input(struct bc_server *s, struct bc_surface *surface)
{
    struct bc_text_input *t;
    wl_list_for_each(t, &s->text_inputs, link)
        if (wl_resource_get_client(t->resource) == wl_resource_get_client(surface->resource))
            return 1;
    return 0;
}

/* The one rule, shared with Hibr's fields and the Browser (ADR 0233):
   an input method types only into free text -- normal, alpha, name and
   terminal fields -- never into secrets (password, PIN, a field hinted
   sensitive or hidden) nor structured fields (digits, numbers, phone,
   URL, email, dates and times), where Arabizi would turn digits into
   letters. */
static int ime_free_text(const struct bc_text_input *t)
{
    if (t->hint & (ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA | ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT))
        return 0;
    switch (t->purpose) {
    case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL:
    case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_ALPHA:
    case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NAME:
    case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL:
        return 1;
    default:
        return 0;
    }
}

/* The text input the method types into now, or NULL: an input method in
   use, and the focused program's enabled text input on the focused
   surface, not for a password or a PIN. */
static struct bc_text_input *ime_target(struct bc_server *s)
{
    struct bc_text_input *t;
    if (s->ime.name[0] == '\0' || s->kbd_focus == NULL) return NULL;
    wl_list_for_each(t, &s->text_inputs, link)
        if (t->enabled && t->entered == s->kbd_focus && ime_free_text(t))
            return t;
    return NULL;
}

/* Where the person's own layer of the input methods lives (hibr-ime's
   user root): $XDG_CONFIG_HOME/hibr/ime, or ~/.config/hibr/ime. The
   compositor runs as the desktop's user, so these are their own files.
   "" when neither is set: the shipped data alone. */
static void ime_user_root(char *out, size_t size)
{
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (config && config[0] == '/') snprintf(out, size, "%s/hibr/ime", config);
    else if (home && home[0] == '/') snprintf(out, size, "%s/.config/hibr/ime", home);
    else out[0] = '\0';
}

/* The engine, its data read from <blit_ime_root()>/<method> with the
   person's own layer over it; NULL when it cannot be had (logged once).
   A line of theirs that is not a rule is logged and left out; the rest
   types. When their layer has changed (the Arabizi pane saved) and
   nothing is held -- a word's end -- the data and engine are read again,
   so a change takes effect from the next word. */
static ImeEngine *ime_engine(struct bc_server *s)
{
    if (s->ime.engine && s->ime.data && !ime_pending(s->ime.engine) && ime_stale(s->ime.data)) {
        char *problem = NULL;
        /* The person's rules re-read in place (well under a millisecond);
           the engine made again, for a changed options file. Only when the
           method cannot, the data loaded whole. */
        ime_engine_free(s->ime.engine);
        s->ime.engine = NULL;
        if (ime_reload(s->ime.data, &problem)) {
            logf_("input method %s: the person's layer changed; their rules read again%s%s",
                  s->ime.name, problem ? ": " : "", problem ? problem : "");
        } else {
            logf_("input method %s: the person's layer changed; read again whole", s->ime.name);
            ime_free(s->ime.data);
            s->ime.data = NULL;
        }
        ime_text_free(problem);
    }
    if (s->ime.engine) return s->ime.engine;
    if (s->ime.problem) return NULL;
    if (s->ime.data == NULL) {
        char user[1024], *problem = NULL;
        ime_user_root(user, sizeof(user));
        s->ime.data = ime_load_user(s->ime.name, blit_ime_root(), user[0] ? user : NULL, &problem);
        if (s->ime.data == NULL) {
            logf_("input method %s: %s", s->ime.name, problem ? problem : "out of memory");
            s->ime.problem = problem ? problem : strdup("out of memory");
            return NULL;
        }
        if (problem) {
            logf_("input method %s: %s", s->ime.name, problem);
            ime_text_free(problem);
        }
        logf_("input method %s: loaded%s%s", s->ime.name, user[0] ? ", with " : "", user);
    }
    s->ime.engine = ime_new(s->ime.data, s->ime.options[0] ? s->ime.options : NULL);
    return s->ime.engine;
}

/* The engine's state to text input t: the preedit (or none), what it
   commits, and done. */
static void ime_send(struct bc_text_input *t, const char *commit)
{
    char *pre = ime_preedit(t->s->ime.engine);
    if (pre && pre[0]) {
        int32_t n = (int32_t)strlen(pre);
        zwp_text_input_v3_send_preedit_string(t->resource, pre, n, n);
    } else {
        zwp_text_input_v3_send_preedit_string(t->resource, NULL, 0, 0);
    }
    if (commit && commit[0]) zwp_text_input_v3_send_commit_string(t->resource, commit);
    zwp_text_input_v3_send_done(t->resource, t->commits);
    ime_text_free(pre);
}

/* Everything held, committed into t (when there is a t to tell). */
static void ime_commit_held(struct bc_server *s, struct bc_text_input *t)
{
    char *text;
    if (s->ime.engine == NULL || !ime_pending(s->ime.engine)) return;
    text = ime_flush(s->ime.engine);
    if (t) ime_send(t, text);
    ime_text_free(text);
}

/* ime.h's key for evdev `code`: its own word for keys with no character,
   else the character Blit's keymap gives it with Blit's modifiers; -1 for
   a key with neither. */
static int ime_key_of(struct xkb_state *st, uint32_t code)
{
    uint32_t c;
    switch (code) {
    case 14: return IME_BACKSPACE;
    case 28: case 96: return IME_ENTER;
    case 15: return IME_TAB;
    case 1: return IME_ESCAPE;
    case 105: return IME_LEFT;
    case 106: return IME_RIGHT;
    case 103: return IME_UP;
    case 108: return IME_DOWN;
    case 102: return IME_HOME;
    case 107: return IME_END;
    case 111: return IME_DELETE;
    }
    c = xkb_state_key_get_utf32(st, code + 8);
    return c >= 0x20 && c != 0x7f && c <= 0x10ffff ? (int)c : -1;
}

/* A key from Blit, offered to the input method first: 1 when the method
   took it (a release follows its press), so the program is not told. */
static int ime_key(struct bc_server *s, uint32_t code, int pressed)
{
    unsigned char bit = (unsigned char)(1u << (code % 8));
    struct bc_text_input *t;
    struct xkb_state *st;
    ImeEngine *e;
    char *commit;
    int key, chord, passes = 1;
    if (code >= 0x300) return 0;
    if (!pressed) {
        if (!(s->ime.taken[code / 8] & bit)) return 0;
        s->ime.taken[code / 8] &= (unsigned char)~bit;
        return 1;
    }
    if ((t = ime_target(s)) == NULL || s->keymap == NULL || (e = ime_engine(s)) == NULL) return 0;
    if ((st = xkb_state_new(s->keymap)) == NULL) return 0;
    xkb_state_update_mask(st, s->mods_blit[0], s->mods_blit[1], s->mods_blit[2], 0, 0, s->mods_blit[3]);
    chord = xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ||
            xkb_state_mod_name_is_active(st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0 ||
            xkb_state_mod_name_is_active(st, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
    key = chord ? -1 : ime_key_of(st, code);
    xkb_state_unref(st);
    if (key < 0) {
        ime_commit_held(s, t);
        return 0;
    }
    if ((commit = ime_feed(e, key, &passes)) == NULL) return 0;
    ime_send(t, commit);
    ime_text_free(commit);
    if (passes) return 0;
    s->ime.taken[code / 8] |= bit;
    return 1;
}

/* A key the input method's shortcut did not need, given to the program
   under keyboard focus as an ordinary press and release. */
static void ime_plain_key(struct bc_server *s, struct bc_xdg *x, uint32_t code)
{
    struct wl_resource *r;
    int k;
    if (!window_is_toplevel(x) || x->surface == NULL) return;
    keyboard_focus(s, keyboard_target(s, x));
    if (s->kbd_focus == NULL) return;
    for (k = 0; k < 2; ++k) {
        uint32_t serial = wl_display_next_serial(s->display);
        if (k == 0) s->key_serial = serial;
        seat_for_client(r, &s->keyboards, s->kbd_focus)
            wl_keyboard_send_key(r, serial, now_ms(), code,
                                 k == 0 ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    }
}

/* ADR 0233: Blit's `INPUT ime <id> cycle|back|teach <code>`, the input
   method's own keys, in key order. With a word being typed: cycle and back
   step through its spellings (the first is the method's own); teach asks
   the desktop to open its box on it (`WINDOW teach <id> <latin> <arabic>`),
   the word held until `WINDOW teachdone`. With none, the key is the
   program's. */
static void ime_action(struct bc_server *s, struct bc_xdg *x, int action, uint32_t code)
{
    struct bc_text_input *t = ime_target(s);
    ImeEngine *e = t ? ime_engine(s) : NULL;
    if (s->ime.teaching != 0 && action != 2) return;   /* the box is open: nothing moves under it */
    if (t == NULL || e == NULL || !ime_pending(e)) {
        ime_plain_key(s, x, code);
        return;
    }
    if (action == 0 || action == 1) {
        char *pre = ime_cycle(e, action == 0 ? 1 : -1);
        ime_text_free(pre);
        ime_send(t, NULL);
        return;
    }
    if (x == NULL || x->id == 0 || s->ime.teaching != 0) return;
    {
        char *latin = ime_word(e), *arabic = ime_preedit(e);
        if (latin && latin[0] && arabic && arabic[0] && !strpbrk(latin, " \n") && !strpbrk(arabic, "\n")) {
            s->ime.teaching = x->id;
            bc_wire_line(&s->wire, "WINDOW teach %u %s %s", x->id, latin, arabic);
        }
        ime_text_free(latin);
        ime_text_free(arabic);
    }
}

/* The desktop's teach box ended: on commit the word is in the person's
   rules, so they are read again and the held word committed as it now
   reads; on cancel it stays held, as it was. */
static void ime_teachdone(struct bc_server *s, uint32_t id, int commit)
{
    struct bc_text_input *t = ime_target(s);
    if (s->ime.teaching == 0 || s->ime.teaching != id) {
        logf_("input method: WINDOW teachdone for %u, which asked nothing", id);
        return;
    }
    s->ime.teaching = 0;
    if (!commit || s->ime.data == NULL) return;
    if (ime_stale(s->ime.data)) {
        char *problem = NULL;
        if (!ime_reload(s->ime.data, &problem))
            logf_("input method %s: taught, but the rules could not be read again in place", s->ime.name);
        ime_text_free(problem);
    }
    ime_commit_held(s, t);
}

/* Blit's `INPUT method`: the method in use and its options, "" none. What
   was held is committed where it was being typed first. */
static void ime_set(struct bc_server *s, const char *name, const char *options)
{
    if (strcmp(s->ime.name, name) == 0 && strcmp(s->ime.options, options) == 0) return;
    ime_commit_held(s, ime_target(s));
    if (s->ime.engine) { ime_engine_free(s->ime.engine); s->ime.engine = NULL; }
    if (strcmp(s->ime.name, name) != 0) {
        if (s->ime.data) { ime_free(s->ime.data); s->ime.data = NULL; }
        ime_text_free(s->ime.problem);
        s->ime.problem = NULL;
    }
    snprintf(s->ime.name, sizeof(s->ime.name), "%s", name);
    snprintf(s->ime.options, sizeof(s->ime.options), "%s", options);
    logf_("input method: %s%s%s", name[0] ? name : "none", options[0] ? " " : "", options);
    /* Its data read now, when the keyboard is switched, not at the first
       key typed with it: the read takes its time once, here. */
    if (name[0]) (void)ime_engine(s);
}

/* The keyboard leaves `from` and enters `to`: what was held is committed
   into the field it was typed in, and the text inputs are told. */
static void ime_focus(struct bc_server *s, struct bc_surface *from, struct bc_surface *to)
{
    struct bc_text_input *t;
    if (from) {
        ime_commit_held(s, ime_target(s));
        wl_list_for_each(t, &s->text_inputs, link)
            if (t->entered == from) {
                zwp_text_input_v3_send_leave(t->resource, from->resource);
                t->entered = NULL;
            }
    }
    if (to)
        wl_list_for_each(t, &s->text_inputs, link)
            if (wl_resource_get_client(t->resource) == wl_resource_get_client(to->resource)) {
                zwp_text_input_v3_send_enter(t->resource, to->resource);
                t->entered = to;
            }
}

static void keyboard_release_all(struct bc_server *s)
{
    struct wl_resource *r;
    uint32_t code;
    for (code = 0; code < sizeof(s->keys_down) * 8; ++code) {
        if (!(s->keys_down[code / 8] & (1u << (code % 8)))) continue;
        s->keys_down[code / 8] &= (unsigned char)~(1u << (code % 8));
        if (s->kbd_focus)
            seat_for_client(r, &s->keyboards, s->kbd_focus)
                wl_keyboard_send_key(r, wl_display_next_serial(s->display), now_ms(), code,
                                     WL_KEYBOARD_KEY_STATE_RELEASED);
    }
    /* Nothing is held for this client now: its modifiers are the locks
       alone (Blit's state still has whatever is physically held, and the
       next client to have the keyboard is told that). */
    if (s->kbd_focus != NULL && s->keymap != NULL &&
        (!s->mods_sent || s->mods[0] != 0 || s->mods[1] != 0 || s->mods[2] != s->mods_blit[2] ||
         s->mods[3] != s->mods_blit[3])) {
        s->mods[0] = 0; s->mods[1] = 0; s->mods[2] = s->mods_blit[2]; s->mods[3] = s->mods_blit[3];
        s->mods_sent = 1;
        seat_for_client(r, &s->keyboards, s->kbd_focus)
            wl_keyboard_send_modifiers(r, wl_display_next_serial(s->display), 0, 0, s->mods[2], s->mods[3]);
    }
}

static void keyboard_focus(struct bc_server *s, struct bc_surface *surface)
{
    struct wl_resource *r;
    struct wl_array keys;
    if (s->kbd_focus == surface) return;
    if (s->kbd_focus) ime_focus(s, s->kbd_focus, NULL);
    if (s->kbd_focus) {
        keyboard_release_all(s);
        seat_for_client(r, &s->keyboards, s->kbd_focus)
            wl_keyboard_send_leave(r, wl_display_next_serial(s->display), s->kbd_focus->resource);
        logf_("keyboard: leave window %u", s->kbd_focus->xdg ? s->kbd_focus->xdg->id : 0);
    }
    s->kbd_focus = surface;
    /* An X window's keyboard is X's focus too (the X section). */
    x_focus_follows(s, surface);
    if (surface == NULL) return;
    /* The selections, before the keyboard enters (wl_data_device). */
    clip_send_to_client(s, 0, wl_resource_get_client(surface->resource));
    clip_send_to_client(s, 1, wl_resource_get_client(surface->resource));
    wl_array_init(&keys);
    seat_for_client(r, &s->keyboards, surface)
        wl_keyboard_send_enter(r, wl_display_next_serial(s->display), surface->resource, &keys);
    wl_array_release(&keys);
    keyboard_send_modifiers(s, 1);
    ime_focus(s, NULL, surface);
    logf_("keyboard: enter window %u", surface->xdg ? surface->xdg->id : 0);
}

/* The surface under (x, y) of toplevel `x`, in that surface's pixels: a
   mapped popup of it first, then its subsurfaces above it (topmost
   first), the toplevel, those below it -- each only where its input
   region takes the pointer (a program routes a subsurface's input to its
   parent with an empty one) -- else the toplevel. */
/* A window's surface origin in its top-level's surface pixels: 0, 0 for the
   top-level; a popup's, down its chain of parents (a submenu's parent is a
   popup), the sum of each one's popup_offset -- the sum of its `WINDOW
   popup` offsets, which is where the desktop draws it and the offset it
   gives its `INPUT member`. Returns its depth: 0 the top-level, 1 a popup
   of it, ... */
static int xdg_origin(const struct bc_xdg *x, double *ox, double *oy)
{
    int depth = 0;
    *ox = *oy = 0;
    while (window_is_popup(x) && x->parent) {
        int32_t px, py;
        popup_offset(x, &px, &py);
        *ox += px;
        *oy += py;
        x = x->parent;
        ++depth;
    }
    return depth;
}

/* The surface of one window's tree -- the window and its subsurfaces,
   flattened onto it -- at (wx, wy) in the window's own surface pixels:
   above subsurfaces first, then the window where its input region takes
   it, then those below; the window itself when none does. */
static struct bc_surface *tree_target(struct bc_xdg *w, double wx, double wy, double *lx, double *ly)
{
    struct bc_sub_at at[BC_SUBS_MAX];
    int n, i, pass;
    n = subs_collect(w, at);
    for (pass = 0; pass < 3; ++pass) {
        if (pass == 1) {
            if (w->surface && surface_takes_pointer(w->surface, w->shown_w, w->shown_h, wx, wy)) break;
            continue;
        }
        for (i = n - 1; i >= 0; --i) {
            struct bc_xdg *c = at[i].sub;
            if (at[i].above != (pass == 0) || c->surface == NULL) continue;
            if (surface_takes_pointer(c->surface, c->shown_w, c->shown_h, wx - at[i].x, wy - at[i].y)) {
                *lx = wx - at[i].x;
                *ly = wy - at[i].y;
                return c->surface;
            }
        }
    }
    *lx = wx;
    *ly = wy;
    return w->surface;
}

/* The surface under (px, py), the top-level's surface pixels: its popups
   first, at any depth, the deepest one the point is in (a submenu over its
   menu), and in that popup its own tree; else the top-level's tree. */
static struct bc_surface *pointer_target(struct bc_server *s, struct bc_xdg *x, double px,
                                         double py, double *lx, double *ly)
{
    struct bc_xdg *p, *best = NULL;
    double bx = 0, by = 0;
    int best_depth = 0;
    wl_list_for_each(p, &s->windows, link) {
        double ox, oy;
        const struct bc_xdg *top = p;
        int depth;
        if (!window_is_popup(p) || !p->mapped || !p->id || p->surface == NULL) continue;
        while (window_is_popup(top) && top->parent) top = top->parent;
        if (top != x) continue;
        depth = xdg_origin(p, &ox, &oy);
        if (px >= ox && py >= oy && px < ox + p->shown_w && py < oy + p->shown_h &&
            depth >= best_depth) {
            best = p;
            best_depth = depth;
            bx = ox;
            by = oy;
        }
    }
    if (best) return tree_target(best, px - bx, py - by, lx, ly);
    return tree_target(x, px, py, lx, ly);
}

/* Where the top-level's keys go: its deepest mapped popup that took a grab
   (a submenu over its menu), else the top-level itself. */
static struct bc_surface *keyboard_target(struct bc_server *s, struct bc_xdg *x)
{
    struct bc_xdg *p;
    struct bc_surface *best = x->surface;
    int best_depth = 0;
    wl_list_for_each(p, &s->windows, link) {
        const struct bc_xdg *top = p;
        double ox, oy;
        int depth;
        if (!window_is_popup(p) || !p->grabbed || !p->mapped || !p->id || p->surface == NULL) continue;
        while (window_is_popup(top) && top->parent) top = top->parent;
        if (top != x) continue;
        depth = xdg_origin(p, &ox, &oy);
        if (depth > best_depth) {
            best = p->surface;
            best_depth = depth;
        }
    }
    return best;
}

/* A surface's origin in its toplevel's pixels (the toplevel's is 0, 0): a
   popup's down its chain, a subsurface's its offset in the window it is
   flattened onto plus that window's. */
static void surface_origin(struct bc_surface *surface, double *ox, double *oy)
{
    *ox = *oy = 0;
    if (surface->sub) {
        int32_t sx = 0, sy = 0;
        struct bc_xdg *root = sub_root(surface->sub, &sx, &sy);
        if (root) {
            xdg_origin(root, ox, oy);
            *ox += sx;
            *oy += sy;
        }
        return;
    }
    if (surface->xdg) xdg_origin(surface->xdg, ox, oy);
}

static void pointer_focus(struct bc_server *s, struct bc_surface *surface, double lx, double ly)
{
    struct wl_resource *r;
    if (s->ptr_focus == surface) return;
    if (s->ptr_focus) {
        seat_for_client(r, &s->pointers, s->ptr_focus) {
            wl_pointer_send_leave(r, wl_display_next_serial(s->display), s->ptr_focus->resource);
            if (wl_resource_get_version(r) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(r);
        }
    }
    s->ptr_focus = surface;
    if (surface == NULL) return;
    seat_for_client(r, &s->pointers, surface)
        wl_pointer_send_enter(r, wl_display_next_serial(s->display), surface->resource,
                              wl_fixed_from_double(lx), wl_fixed_from_double(ly));
    x_pointer_entered(s, surface);
}

/* Relative motion, Blit's raw counts under its relative hold (the
   desktop's ?7701 with `INPUT hold <id> relative`), to the
   zwp_relative_pointer_v1 objects of the client with the pointer -- the
   window's surface, entered where the pointer last was if it has not got
   it. The counts are not accelerated, so both pairs are the same. The
   lock itself is the desktop's (ADR 0198; zwp_pointer_constraints_v1
   below). */
static void relative_motion(struct bc_server *s, struct bc_xdg *x, double dx, double dy,
                            uint64_t time_us)
{
    struct wl_resource *r;
    uint64_t us = time_us ? time_us : (uint64_t)now_ms() * 1000u;
    if (surface_window(s->ptr_focus) != x) {
        x_pointer_over(s, x->surface);
        pointer_focus(s, x->surface, s->ptr_x, s->ptr_y);
    }
    if (s->ptr_focus == NULL) return;
    seat_for_client(r, &s->relative_pointers, s->ptr_focus)
        zwp_relative_pointer_v1_send_relative_motion(r, (uint32_t)(us >> 32), (uint32_t)us,
                                                     wl_fixed_from_double(dx), wl_fixed_from_double(dy),
                                                     wl_fixed_from_double(dx), wl_fixed_from_double(dy));
}

static const struct zwp_relative_pointer_v1_interface relative_pointer_impl = {
    .destroy = bc_destroy_request,
};

static void relative_manager_get(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                                 struct wl_resource *pointer)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct wl_resource *r = wl_resource_create(client, &zwp_relative_pointer_v1_interface,
                                               wl_resource_get_version(resource), id);
    (void)pointer;
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &relative_pointer_impl, s, unlink_resource);
    wl_list_insert(&s->relative_pointers, wl_resource_get_link(r));
}

static const struct zwp_relative_pointer_manager_v1_interface relative_manager_impl = {
    .destroy = bc_destroy_request,
    .get_relative_pointer = relative_manager_get,
};

static void bind_relative_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zwp_relative_pointer_manager_v1_interface,
                                               (int)version, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &relative_manager_impl, data, NULL);
}

/* ---- zwp_pointer_constraints_v1: the lock is the desktop's ----

   docs/api.md, "Pointer lock". A program's lock_pointer or confine_pointer
   is asked of the desktop, `WINDOW lock <id> relative|confine`, with the id
   of the toplevel the surface belongs to (a popup's is its toplevel's: one
   route per toplevel); the constraint waits until the desktop engages its
   hold (ADR 0198: within its gesture window after a click or key in that
   window) and says `WINDOW lock <id> on`, then `locked` or `confined`; the
   desktop's `off` (Release Pointer, a focus change, no gesture yet) sends
   `unlocked` or `unconfined` to an active one and leaves a pending one
   waiting. A oneshot constraint deactivated is defunct (it never activates
   again, and its request is spent: destroying it says nothing); a
   persistent one waits for the next `on`. The program destroying a
   constraint still asked for, or its window going, is `WINDOW lock <id>
   off`, with the lock's cursor hint. Regions are not carried: Blit confines to the
   picture's drawn rectangle and keeps a locked pointer still. While a lock
   is active the window is sent no absolute motion (Blit's relative hold
   sends only `INPUT rel`, which reaches zwp_relative_pointer_v1). */

enum { BC_CONSTRAINT_LOCK = 1, BC_CONSTRAINT_CONFINE };

struct bc_constraint {
    struct wl_resource *resource;
    struct bc_server *server;
    struct wl_list link;              /* bc_server.constraints */
    struct bc_surface *surface;       /* NULL once the surface is gone */
    int kind;
    int persistent;
    uint32_t window;                  /* the id `WINDOW lock` asked for, 0 when not asked */
    int active;                       /* locked or confined sent */
    int defunct;                      /* a oneshot deactivated */
    uint32_t asked_ms;                /* when `WINDOW lock` last asked */
    int hinted;                       /* set_cursor_position_hint given: where, on the surface */
    double hint_x, hint_y;
};

/* The toplevel a surface belongs to, announced, or NULL. */
static struct bc_xdg *surface_toplevel(struct bc_surface *surface)
{
    struct bc_xdg *x = surface_window(surface);
    return x && x->id ? x : NULL;
}

static void constraint_say(struct bc_constraint *c)
{
    c->asked_ms = now_ms();
    bc_wire_line(&c->server->wire, "WINDOW lock %u %s", c->window,
                 c->kind == BC_CONSTRAINT_LOCK ? "relative" : "confine");
}

/* The pointer is over window x, and its program still waits for a lock: said
   again, once a second at most. Blit refuses a lock while the pointer is
   elsewhere, the desktop cannot see it come back, and a program asks once
   (Xwayland keeps one lock for as long as the cursor is hidden). */
static void constraints_ask_again(struct bc_server *s, struct bc_xdg *x)
{
    struct bc_constraint *c;
    uint32_t now = now_ms();
    if (!s->wire.games || s->link != BC_LINK_UP) return;
    wl_list_for_each(c, &s->constraints, link)
        if (c->window == x->id && !c->active && !c->defunct && c->surface && now - c->asked_ms >= 1000u)
            constraint_say(c);
}

static void constraint_ask(struct bc_constraint *c)
{
    struct bc_xdg *x;
    if (c->window || c->defunct || (x = surface_toplevel(c->surface)) == NULL) return;
    /* With the channel down it is asked when a desktop is back. */
    if (c->server->link != BC_LINK_UP) return;
    c->window = x->id;
    constraint_say(c);
    logf_("window %u: the program asks for a pointer %s (%s)", c->window,
          c->kind == BC_CONSTRAINT_LOCK ? "lock" : "confinement",
          c->persistent ? "persistent" : "oneshot");
}

static void constraint_ask_surface(struct bc_surface *surface)
{
    if (surface->constraint) constraint_ask(surface->constraint);
}

/* The request withdrawn: `WINDOW lock <id> off`, once -- with the place the
   program left its pointer at, in the pixels of `INPUT ptr`, when it held
   the lock and said one (its hint; an X game's own warps). A desktop that
   did not say games=1 is told `off` alone. */
static void constraint_withdraw(struct bc_constraint *c)
{
    struct bc_xdg *x;
    char place[64] = "";
    if (c->window == 0) return;
    x = c->surface ? surface_window(c->surface) : NULL;
    if (c->server->wire.games && c->kind == BC_CONSTRAINT_LOCK && c->active && c->hinted &&
        c->hint_x >= 0 && c->hint_y >= 0 && x) {
        uint32_t n = pic_scale_n(x);
        double ox, oy;
        surface_origin(c->surface, &ox, &oy);
        snprintf(place, sizeof(place), " %.2f %.2f", (c->hint_x + ox) * n / BC_SCALE_ONE,
                 (c->hint_y + oy) * n / BC_SCALE_ONE);
    }
    bc_wire_line(&c->server->wire, "WINDOW lock %u off%s", c->window, place);
    logf_("window %u: the program let the pointer go%s%s", c->window, place[0] ? " at" : "", place);
    c->window = 0;
    c->active = 0;
}

/* The surface gone: its constraint, inert until the client destroys it. */
static void constraint_surface_gone(struct bc_surface *surface)
{
    if (surface->constraint) {
        constraint_withdraw(surface->constraint);
        surface->constraint->surface = NULL;
        surface->constraint = NULL;
    }
}

/* A window going ends the requests of every constraint asked for it, and of
   the surface's own (a popup's). */
static void constraints_window_gone(struct bc_xdg *x)
{
    struct bc_constraint *c;
    wl_list_for_each(c, &x->server->constraints, link)
        if ((x->id && c->window == x->id) || (x->surface && c->surface == x->surface))
            constraint_withdraw(c);
}

/* Whether window `x` has an active lock: it is sent no absolute motion. */
static int window_locked(struct bc_server *s, struct bc_xdg *x)
{
    struct bc_constraint *c;
    wl_list_for_each(c, &s->constraints, link)
        if (c->active && c->kind == BC_CONSTRAINT_LOCK && c->window == x->id) return 1;
    return 0;
}

static void pointer_focus(struct bc_server *s, struct bc_surface *surface, double lx, double ly);

/* ---- busy programs (ADR 0235) ----

   A program that stops answering is busy, and its windows show Blit's busy
   pointer. When input is given to a window, its program is pinged
   (xdg_wm_base.ping): at most one ping outstanding, and none sooner than
   BC_BUSY_PING_GAP_MS after the last. Unanswered after Blit's threshold
   (`INPUT busy <id> <ms>`), the program is busy: each of its windows is
   said `WINDOW busy <id> on`, and its shape becomes `wait` (the desktop
   relays it as any program's shape). The pong ends it: `off`, and the
   shape the program asked for back. Off (`INPUT busy <id> off`, or before
   Blit says) pings nothing. A window holding a pointer lock or
   confinement (a game) is never shown busy: a game loading must not
   spin. X programs answer no xdg ping: never busy here. */

#define BC_BUSY_PING_GAP_MS 500

struct bc_wm {
    struct wl_resource *resource;     /* xdg_wm_base */
    struct bc_server *server;
    struct wl_list link;              /* bc_server.wms */
    struct wl_event_source *timer;    /* the threshold, armed while a ping is out */
    uint32_t serial;                  /* the ping outstanding, 0 none */
    uint32_t sent_ms;                 /* when the last ping went */
    int pinged;                       /* a ping has gone */
    int busy;
};

/* A program may bind xdg_wm_base more than once, and answer a ping only on
   the binding its windows were made from: Firefox binds a second one on
   another of its connections' registries, which it reads only now and
   then, and a ping there went unanswered for minutes. So each window is
   pinged on its own binding, and the busy state is that binding's. */

/* The binding window x was made from (wm_get_xdg_surface). */
static void xdg_wm_record(struct bc_xdg *x, struct wl_resource *wm_base)
{
    struct bc_wm *w;
    wl_list_for_each(w, &x->server->wms, link)
        if (w->resource == wm_base) x->wm = w;
}

static int window_held(struct bc_server *s, struct bc_xdg *x)
{
    struct bc_constraint *c;
    wl_list_for_each(c, &s->constraints, link)
        if (c->active && c->window == x->id) return 1;
    return 0;
}

/* Whether x's program is busy now and it may be shown so. */
static int window_busy(struct bc_xdg *x)
{
    if (x->surface == NULL || x->id == 0) return 0;
    return x->wm && x->wm->busy && !window_held(x->server, x);
}

/* The shape the desktop is told: `wait` while busy (unless the program
   hid its pointer), else the program's own; `default` when it asked none
   and something else was said. */
static void window_cursor_send(struct bc_xdg *x)
{
    const char *want = x->cursor;
    if (x->id == 0) return;
    if (window_busy(x) && strcmp(x->cursor, "none") != 0) want = "wait";
    if (!want[0]) want = x->cursor_sent[0] ? "default" : "";
    if (!want[0] || strcmp(want, x->cursor_sent) == 0) return;
    snprintf(x->cursor_sent, sizeof(x->cursor_sent), "%s", want);
    bc_wire_line(&x->server->wire, "WINDOW cursor %u %s", x->id, want);
}

/* `WINDOW busy <id> on|off` when what was said is no longer so. */
static void window_busy_announce(struct bc_xdg *x)
{
    int busy = window_busy(x);
    if (x->id == 0 || busy == x->busy_sent) return;
    x->busy_sent = busy;
    bc_wire_line(&x->server->wire, "WINDOW busy %u %s", x->id, busy ? "on" : "off");
}

/* `how` says what ended it: "answered", or "its xdg_wm_base went". */
static void wm_busy_set(struct bc_wm *w, int busy, const char *how)
{
    struct bc_server *s = w->server;
    struct bc_xdg *x;
    const char *app = "a program";
    pid_t pid = 0;
    if (w->busy == busy) return;
    w->busy = busy;
    wl_client_get_credentials(wl_resource_get_client(w->resource), &pid, NULL, NULL);
    wl_list_for_each(x, &s->windows, link) {
        if (x->wm != w) continue;
        if (x->appid[0] && strcmp(app, "a program") == 0) app = x->appid;
        if (x->toplevel == NULL || x->surface == NULL) continue;
        window_busy_announce(x);
        window_cursor_send(x);
    }
    if (busy)
        logf_("busy: %s (pid %d) has not answered for %u ms: busy", app, (int)pid, now_ms() - w->sent_ms);
    else
        logf_("busy: %s (pid %d) %s %u ms after the ping: no longer busy", app, (int)pid, how,
              now_ms() - w->sent_ms);
}

static int wm_threshold(void *data)
{
    struct bc_wm *w = data;
    if (w->serial) wm_busy_set(w, 1, "");
    return 0;
}

static void wm_pong(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_wm *w;
    (void)client;
    wl_list_for_each(w, &s->wms, link) {
        if (w->resource != resource) continue;
        if (serial != w->serial) return;
        w->serial = 0;
        if (w->timer) wl_event_source_timer_update(w->timer, 0);
        wm_busy_set(w, 0, "answered");
        return;
    }
}

static void wm_base_destroyed(struct wl_resource *resource)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_wm *w, *next;
    wl_list_for_each_safe(w, next, &s->wms, link) {
        if (w->resource != resource) continue;
        wm_busy_set(w, 0, "went (its xdg_wm_base destroyed)");
        {
            /* Its windows are pinged on nothing now: never shown busy. */
            struct bc_xdg *x;
            wl_list_for_each(x, &s->windows, link)
                if (x->wm == w) x->wm = NULL;
        }
        if (w->timer) wl_event_source_remove(w->timer);
        wl_list_remove(&w->link);
        free(w);
        return;
    }
}

static void wm_base_bound(struct bc_server *s, struct wl_resource *r)
{
    struct bc_wm *w = calloc(1, sizeof(*w));
    wl_resource_set_implementation(r, &wm_base_impl, s, wm_base_destroyed);
    if (w == NULL) return;   /* never pinged: never busy */
    w->resource = r;
    w->server = s;
    w->timer = wl_event_loop_add_timer(s->loop, wm_threshold, w);
    wl_list_insert(&s->wms, &w->link);
}

/* Input given to x: its program pinged, when Blit asks and none is out. */
static void busy_poke(struct bc_server *s, struct bc_xdg *x)
{
    struct wl_client *client;
    struct bc_wm *w;
    uint32_t now;
    if (s->busy_after_ms == 0 || x->surface == NULL) return;
    client = wl_resource_get_client(x->surface->resource);
    if (client == s->x.client || (w = x->wm) == NULL || w->serial || w->timer == NULL)
        return;
    now = now_ms();
    if (w->pinged && now - w->sent_ms < BC_BUSY_PING_GAP_MS) return;
    w->serial = wl_display_next_serial(s->display);
    w->sent_ms = now;
    w->pinged = 1;
    xdg_wm_base_send_ping(w->resource, w->serial);
    wl_event_source_timer_update(w->timer, (int)s->busy_after_ms);
}

/* Blit's `INPUT busy`: the threshold, or off -- every program then not
   busy, nothing outstanding. */
static void busy_configure(struct bc_server *s, uint32_t after_ms)
{
    struct bc_wm *w;
    if (s->busy_after_ms != after_ms) {
        if (after_ms) logf_("busy: a program unanswered for %u ms is busy", after_ms);
        else logf_("busy: off");
    }
    s->busy_after_ms = after_ms;
    if (after_ms) return;
    wl_list_for_each(w, &s->wms, link) {
        w->serial = 0;
        if (w->timer) wl_event_source_timer_update(w->timer, 0);
        wm_busy_set(w, 0, "was let go (busy pointer off)");
    }
}

/* The desktop's hold ended: unlocked or unconfined; a oneshot constraint
   is then spent. */
static void constraint_deactivate(struct bc_constraint *c)
{
    uint32_t id = c->window;
    c->active = 0;
    if (c->kind == BC_CONSTRAINT_LOCK) zwp_locked_pointer_v1_send_unlocked(c->resource);
    else zwp_confined_pointer_v1_send_unconfined(c->resource);
    if (!c->persistent) {
        /* Spent: the desktop's hold has ended, and so has the request. */
        c->defunct = 1;
        c->window = 0;
    }
    logf_("window %u: pointer %s%s", id, c->kind == BC_CONSTRAINT_LOCK ? "unlocked" : "unconfined",
          c->defunct ? ", the oneshot constraint is defunct" : "");
}

/* `WINDOW lock <id> on|off`, the desktop's hold engaged or ended. */
static void constraints_hold(struct bc_server *s, uint32_t id, int on)
{
    struct bc_constraint *c;
    int found = 0;
    wl_list_for_each(c, &s->constraints, link) {
        if (c->window != id || c->defunct) continue;
        found = 1;
        if (on && !c->active && c->surface) {
            c->active = 1;
            /* A lock is the surface's with the pointer on it: for X too,
               which gives motion to the window on top there, the one the
               pointer was used on meanwhile. No position comes under a
               lock to put that right, and the game had a dead mouse. */
            if (c->kind == BC_CONSTRAINT_LOCK && s->ptr_focus != c->surface) {
                x_pointer_over(s, c->surface);
                pointer_focus(s, c->surface, s->ptr_x, s->ptr_y);
            }
            if (c->kind == BC_CONSTRAINT_LOCK) zwp_locked_pointer_v1_send_locked(c->resource);
            else zwp_confined_pointer_v1_send_confined(c->resource);
            logf_("window %u: pointer %s", id, c->kind == BC_CONSTRAINT_LOCK ? "locked" : "confined");
        } else if (!on && c->active) {
            constraint_deactivate(c);
        }
    }
    if (!found) logf_("WINDOW lock %u %s with no constraint asked for", id, on ? "on" : "off");
}

static void constraint_destroyed(struct wl_resource *resource)
{
    struct bc_constraint *c = wl_resource_get_user_data(resource);
    constraint_withdraw(c);
    if (c->surface && c->surface->constraint == c) c->surface->constraint = NULL;
    wl_list_remove(&c->link);
    free(c);
}

static void constraint_set_region(struct wl_client *client, struct wl_resource *resource,
                                  struct wl_resource *region)
{
    (void)client; (void)resource; (void)region;
}

static void locked_set_hint(struct wl_client *client, struct wl_resource *resource, wl_fixed_t x,
                            wl_fixed_t y)
{
    struct bc_constraint *c = wl_resource_get_user_data(resource);
    (void)client;
    c->hinted = 1;
    c->hint_x = wl_fixed_to_double(x);
    c->hint_y = wl_fixed_to_double(y);
}

static const struct zwp_locked_pointer_v1_interface locked_pointer_impl = {
    .destroy = bc_destroy_request,
    .set_cursor_position_hint = locked_set_hint,
    .set_region = constraint_set_region,
};

static const struct zwp_confined_pointer_v1_interface confined_pointer_impl = {
    .destroy = bc_destroy_request,
    .set_region = constraint_set_region,
};

static void constraint_create(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                              struct wl_resource *surface_resource, uint32_t lifetime, int kind)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_surface *surface = wl_resource_get_user_data(surface_resource);
    struct bc_constraint *c;
    if (surface->constraint) {
        wl_resource_post_error(resource, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                               "the surface already has a pointer constraint");
        return;
    }
    c = calloc(1, sizeof(*c));
    if (c == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    c->resource = kind == BC_CONSTRAINT_LOCK
        ? wl_resource_create(client, &zwp_locked_pointer_v1_interface, wl_resource_get_version(resource), id)
        : wl_resource_create(client, &zwp_confined_pointer_v1_interface, wl_resource_get_version(resource), id);
    if (c->resource == NULL) {
        free(c);
        wl_client_post_no_memory(client);
        return;
    }
    c->server = s;
    c->surface = surface;
    c->kind = kind;
    c->persistent = lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT;
    wl_list_insert(&s->constraints, &c->link);
    surface->constraint = c;
    if (kind == BC_CONSTRAINT_LOCK)
        wl_resource_set_implementation(c->resource, &locked_pointer_impl, c, constraint_destroyed);
    else
        wl_resource_set_implementation(c->resource, &confined_pointer_impl, c, constraint_destroyed);
    constraint_ask(c);
}

static void constraints_lock(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                             struct wl_resource *surface, struct wl_resource *pointer,
                             struct wl_resource *region, uint32_t lifetime)
{
    (void)pointer; (void)region;
    constraint_create(client, resource, id, surface, lifetime, BC_CONSTRAINT_LOCK);
}

static void constraints_confine(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                                struct wl_resource *surface, struct wl_resource *pointer,
                                struct wl_resource *region, uint32_t lifetime)
{
    (void)pointer; (void)region;
    constraint_create(client, resource, id, surface, lifetime, BC_CONSTRAINT_CONFINE);
}

static const struct zwp_pointer_constraints_v1_interface constraints_impl = {
    .destroy = bc_destroy_request,
    .lock_pointer = constraints_lock,
    .confine_pointer = constraints_confine,
};

static void bind_constraints(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zwp_pointer_constraints_v1_interface,
                                               (int)version, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &constraints_impl, data, NULL);
}

static void input_line(struct bc_server *s, struct bc_input_conn *conn, const char *line)
{
    BcInput in;
    struct bc_xdg *x;
    struct wl_resource *r;
    if (bc_parse_input(line, &in) == BC_INPUT_UNKNOWN) {
        logf_("input: a line that is not one: %.80s", line);
        return;
    }
    /* conn->id is the window whose socket Blit connected to; in.id is the
       desktop's picture id for it, Blit's name, not the compositor's. */
    if (in.kind == BC_INPUT_KEYMAP) {
        int fd;
        if (conn->nfds == 0) {
            logf_("input: a keymap line with no memfd passed with it");
            return;
        }
        fd = conn->fds[0];
        memmove(conn->fds, conn->fds + 1, (size_t)(--conn->nfds) * sizeof(int));
        keymap_from_route(s, &in, fd);
        return;
    }
    if (in.kind == BC_INPUT_METHOD) {
        ime_set(s, in.method, in.options);
        return;
    }
    if (in.kind == BC_INPUT_BUSY) {
        busy_configure(s, in.code);
        return;
    }
    if (in.kind == BC_INPUT_MODIFIERS) {
        /* The seat's modifiers are Blit's (ADR 0231): whichever window's
           route they came on, the focused client is told when they change. */
        memcpy(s->mods_blit, in.mods, sizeof(s->mods_blit));
        keyboard_send_modifiers(s, 0);
        return;
    }
    x = window_by_id(s, conn->id);
    if (!window_is_toplevel(x) || x->surface == NULL) return;  /* gone meanwhile */
    if (in.kind != BC_INPUT_FRAME) busy_poke(s, x);
    if (in.kind == BC_INPUT_IME) {
        ime_action(s, x, in.action, in.code);
        return;
    }
    switch (in.kind) {
    case BC_INPUT_KEY: {
        uint32_t bit = 1u << (in.code % 8);
        int down = (s->keys_down[in.code / 8] & bit) != 0;
        keyboard_focus(s, keyboard_target(s, x));
        /* The input method first (ADR 0233): a key it takes is not the
           program's, nor is that key's release. */
        if (ime_key(s, in.code, in.pressed)) return;
        if (in.pressed == down) return;  /* a release of a key never pressed here */
        if (in.pressed) s->keys_down[in.code / 8] |= (unsigned char)bit;
        else s->keys_down[in.code / 8] &= (unsigned char)~bit;
        {
            /* One serial for the event: a press's is what an activation
               token may name (the activation section). */
            uint32_t serial = wl_display_next_serial(s->display);
            if (in.pressed) s->key_serial = serial;
            seat_for_client(r, &s->keyboards, x->surface)
                wl_keyboard_send_key(r, serial, now_ms(), in.code,
                                     in.pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                                : WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        /* The modifiers follow on their own line from Blit. */
        return;
    }
    case BC_INPUT_PTR: {
        double lx, ly, ox, oy, px = in.x, py = in.y;
        uint32_t n = pic_scale_n(x);
        struct bc_surface *target;
        if (s->dragout.n && s->dragout.window == x) return;   /* the desktop's drag of it */
        /* A locked pointer does not move: only relative motion. */
        if (window_locked(s, x)) return;
        constraints_ask_again(s, x);
        /* ADR 0242: Blit's desktop pixels in the program's logical ones;
           every hit test below is logical. */
        if (n != BC_SCALE_ONE) {
            px = in.x * BC_SCALE_ONE / n;
            py = in.y * BC_SCALE_ONE / n;
        }
        if (s->buttons_down && s->ptr_focus) {
            /* The implicit grab: the surface a button went down on. */
            target = s->ptr_focus;
            surface_origin(target, &ox, &oy);
            lx = px - ox;
            ly = py - oy;
        } else {
            target = pointer_target(s, x, px, py, &lx, &ly);
        }
        /* X's stacking first, so X finds the window Blit's pointer is over. */
        x_pointer_over(s, target);
        if (target != s->ptr_focus) {
            pointer_focus(s, target, lx, ly);
        } else {
            seat_for_client(r, &s->pointers, target)
                wl_pointer_send_motion(r, now_ms(), wl_fixed_from_double(lx), wl_fixed_from_double(ly));
        }
        s->ptr_x = lx;
        s->ptr_y = ly;
        s->pointer_batch = 1;
        return;
    }
    case BC_INPUT_BTN:
        if (in.code < 0x110 || in.code >= 0x110 + 32) return;
        if (in.pressed) s->buttons_down |= 1u << (in.code - 0x110);
        else s->buttons_down &= ~(1u << (in.code - 0x110));
        if (s->dragout.n && s->dragout.window == x) {
            /* The desktop's drag of it: an X program's release is given at
               the end (it drops or leaves on it, XDND). */
            if (s->dragout.x && !in.pressed) s->dragout.xheld |= 1u << (in.code - 0x110);
            return;
        }
        if (s->ptr_focus == NULL) return;
        {
            /* One serial for the event: a press's is what a move, resize or
               menu request must name (WINDOW move). */
            uint32_t serial = wl_display_next_serial(s->display);
            if (in.pressed) s->button_serial = serial;
            seat_for_client(r, &s->pointers, s->ptr_focus)
                wl_pointer_send_button(r, serial, now_ms(), in.code,
                                       in.pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                                  : WL_POINTER_BUTTON_STATE_RELEASED);
        }
        s->pointer_batch = 1;
        return;
    case BC_INPUT_WHEEL: {
        int axis;
        if (s->ptr_focus == NULL) return;
        for (axis = 0; axis < 2; ++axis) {
            double notches = axis == 0 ? in.y : in.x;
            uint32_t which = axis == 0 ? WL_POINTER_AXIS_VERTICAL_SCROLL : WL_POINTER_AXIS_HORIZONTAL_SCROLL;
            if (notches == 0) continue;
            seat_for_client(r, &s->pointers, s->ptr_focus) {
                int v = wl_resource_get_version(r);
                if (v >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
                    wl_pointer_send_axis_source(r, WL_POINTER_AXIS_SOURCE_WHEEL);
                if (v >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
                    wl_pointer_send_axis_value120(r, which, (int32_t)(notches * 120));
                else if (v >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
                    wl_pointer_send_axis_discrete(r, which, (int32_t)notches);
                wl_pointer_send_axis(r, now_ms(), which, wl_fixed_from_double(notches * 15.0));
            }
        }
        s->pointer_batch = 1;
        return;
    }
    case BC_INPUT_REL:
        relative_motion(s, x, in.x, in.y, in.time_us);
        s->pointer_batch = 1;
        return;
    case BC_INPUT_FRAME:
        if (s->pointer_batch && s->ptr_focus)
            seat_for_client(r, &s->pointers, s->ptr_focus)
                if (wl_resource_get_version(r) >= WL_POINTER_FRAME_SINCE_VERSION)
                    wl_pointer_send_frame(r);
        s->pointer_batch = 0;
        return;
    default:
        return;
    }
}

static void input_conn_close(struct bc_input_conn *conn)
{
    struct bc_server *s = conn->server;
    struct bc_xdg *x = conn->id ? window_by_id(s, conn->id) : NULL;
    /* Blit forgets what a broken route held: it is released here. */
    if (x && x->surface && s->kbd_focus == x->surface) keyboard_focus(s, NULL);
    if (x && x->surface && s->buttons_down) {
        struct wl_resource *r;
        uint32_t b;
        for (b = 0; b < 32; ++b)
            if ((s->buttons_down & (1u << b)) && s->ptr_focus)
                seat_for_client(r, &s->pointers, s->ptr_focus)
                    wl_pointer_send_button(r, wl_display_next_serial(s->display), now_ms(), 0x110 + b,
                                           WL_POINTER_BUTTON_STATE_RELEASED);
        s->buttons_down = 0;
    }
    logf_("input: Blit's route for window %u ended", conn->id);
    while (conn->nfds > 0) close(conn->fds[--conn->nfds]);
    wl_event_source_remove(conn->source);
    close(conn->fd);
    wl_list_remove(&conn->link);
    free(conn);
}

static int on_input_conn(int fd, uint32_t mask, void *data)
{
    struct bc_input_conn *conn = data;
    for (;;) {
        /* Lines, and the memfds Blit passes with `INPUT keymap`, queued in
           order for the lines that name them. */
        char control[CMSG_SPACE(BC_INPUT_FDS * sizeof(int))];
        struct iovec iov = { conn->buf + conn->len, sizeof(conn->buf) - 1 - conn->len };
        struct msghdr msg;
        struct cmsghdr *cmsg;
        ssize_t got;
        char *line, *nl;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        got = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        for (cmsg = got > 0 ? CMSG_FIRSTHDR(&msg) : NULL; cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            int k, n;
            if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) continue;
            n = (int)((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (k = 0; k < n; ++k) {
                int passed;
                memcpy(&passed, CMSG_DATA(cmsg) + (size_t)k * sizeof(int), sizeof(int));
                if (conn->nfds < BC_INPUT_FDS) conn->fds[conn->nfds++] = passed;
                else close(passed);
            }
        }
        if (got > 0 && (msg.msg_flags & MSG_CTRUNC))
            logf_("input: descriptors passed beyond %d were dropped", BC_INPUT_FDS);
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            input_conn_close(conn);
            return 0;
        }
        conn->len += (size_t)got;
        conn->buf[conn->len] = '\0';
        line = conn->buf;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = '\0';
            input_line(conn->server, conn, line);
            line = nl + 1;
        }
        conn->len -= (size_t)(line - conn->buf);
        memmove(conn->buf, line, conn->len);
        if (conn->len == sizeof(conn->buf) - 1) {
            logf_("input: a line longer than %zu bytes; the route is dropped", sizeof(conn->buf));
            input_conn_close(conn);
            return 0;
        }
    }
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) input_conn_close(conn);
    return 0;
}

static int on_input_listen(int fd, uint32_t mask, void *data)
{
    struct bc_xdg *x = data;
    struct bc_server *s = x->server;
    struct bc_input_conn *conn;
    int c;
    (void)mask;
    while ((c = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
        conn = calloc(1, sizeof(*conn));
        if (conn == NULL) {
            close(c);
            continue;
        }
        conn->server = s;
        conn->fd = c;
        conn->id = x->id;
        conn->source = wl_event_loop_add_fd(s->loop, c, WL_EVENT_READABLE, on_input_conn, conn);
        wl_list_insert(&s->input_conns, &conn->link);
    }
    return 0;
}

/* The toplevel's input socket, $XDG_RUNTIME_DIR/<display>-input-<id>, a
   stream socket only this user (and root) can reach: the directory is the
   user's alone. One per toplevel, because the desktop relays `INPUT sock`
   to Blit under its own picture id and Blit writes that id on the lines:
   the connection, not the line, says which window the input is for. Made
   once, at the toplevel's first announcement; a new channel's
   re-announcement names the same socket. Returns 0 when it listens. */
static int window_input_listen(struct bc_xdg *x)
{
    struct bc_server *s = x->server;
    struct sockaddr_un addr;
    int fd;
    if (x->input_fd >= 0) return 0;
    if (snprintf(x->input_path, sizeof(x->input_path), "%s/%s-input-%u", getenv("XDG_RUNTIME_DIR"),
                 s->socket_name, x->id) >= (int)sizeof(x->input_path)) {
        x->input_path[0] = '\0';
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, x->input_path, strlen(x->input_path));
    unlink(x->input_path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        logf_("input socket %s: %s", x->input_path, strerror(errno));
        if (fd >= 0) close(fd);
        x->input_path[0] = '\0';
        return -1;
    }
    chmod(x->input_path, 0600);
    x->input_fd = fd;
    x->input_source = wl_event_loop_add_fd(s->loop, fd, WL_EVENT_READABLE, on_input_listen, x);
    return 0;
}

static void window_input_close(struct bc_xdg *x)
{
    if (x->input_fd < 0) return;
    if (x->input_source) wl_event_source_remove(x->input_source);
    x->input_source = NULL;
    close(x->input_fd);
    unlink(x->input_path);
    x->input_fd = -1;
    x->input_path[0] = '\0';
}

/* The display's lock is ours: any <display>-input-<n> left in the runtime
   directory is a dead compositor's. */
static void input_sockets_clear(struct bc_server *s)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char prefix[64], path[160];
    struct dirent *e;
    DIR *d;
    if (runtime == NULL || (d = opendir(runtime)) == NULL) return;
    snprintf(prefix, sizeof(prefix), "%s-input-", s->socket_name);
    while ((e = readdir(d)) != NULL)
        if (strncmp(e->d_name, prefix, strlen(prefix)) == 0 &&
            snprintf(path, sizeof(path), "%s/%s", runtime, e->d_name) < (int)sizeof(path))
            unlink(path);
    closedir(d);
}

/* ---- X programs: Xwayland and its window manager (ADR 0228, phase 2) ----

   X11 programs run under Xwayland, upstream's X server, started by the
   compositor with it and an ordinary Wayland client of it; the compositor
   is its X window manager, on libxcb. The server is upstream's, the
   behaviour is ours, as libwayland's is.

   Xwayland. On unless `--x11 off` (the desktop's X11 Programs setting),
   `Xwayland` on PATH (BLIT_COMPOSITOR_XWAYLAND names another program, for
   gates only), 23.1 or later (its `-version`;
   older has no xwayland_shell_v1 and is refused with the reason). Absent,
   refused, or with no free display, X is off, said once, and `WINDOW
   display` says `-` for it. Else the compositor takes the first free
   display n from 0 to 32 as X does -- /tmp/.X<n>-lock with its pid (a
   stale one, of a dead pid, taken over), the listening sockets
   @/tmp/.X11-unix/X<n> (abstract) and /tmp/.X11-unix/X<n> -- and runs

       Xwayland :<n> -rootless -listenfd 3 -listenfd 4 -wm 5 -displayfd 7

   with WAYLAND_SOCKET=6, one end of a socketpair the compositor made a
   wl_client of: that client, and only it, is shown xwayland_shell_v1 (a
   global filter) and may bind it. No -terminate: it lives as long as the
   compositor. Its output goes to the compositor's log. The display is
   `WINDOW display <wayland-name> :<n>` from the first line on, so the
   desktop exports DISPLAY with WAYLAND_DISPLAY; X clients that come before
   Xwayland is ready wait in the sockets' backlog. When Xwayland dies
   (SIGCHLD; its status logged) its windows go and it is started again a
   moment later, on the same display; dying within 5 s of its start three
   times in a row stops that: X is off until the compositor restarts, the
   sockets close so X programs fail at once, and a desktop that connects
   again is told `-`. At the compositor's end it is ended (SIGTERM, then
   SIGKILL after a second) and the sockets and lock removed.

   The window manager. When -displayfd's line comes, the compositor
   connects on its end of -wm: CompositeRedirectSubwindows(root, Manual)
   first (every top-level's pixels are the compositor's, by its surface),
   then SubstructureRedirect and SubstructureNotify on the root (refused
   when another window manager holds them), the atoms, a window of its
   own named by _NET_SUPPORTING_WM_CHECK, _NET_SUPPORTED, WM_S0 and
   _NET_WM_CM_S0 owned; a window an X program mapped before that is mapped
   again under it (x_adopt). Each child of the root is a bc_xwin from its
   CreateNotify; a MapRequest reads its properties (WM_NAME and
   _NET_WM_NAME, WM_CLASS, WM_PROTOCOLS, WM_HINTS), sets WM_STATE Normal
   and maps it; PropertyNotify keeps them current.

   The association: Xwayland gives each mapped top-level a wl_surface with
   the xwayland_surface_v1 role, sets a serial on it (applied at the
   surface's commit) and tells the window manager the same serial in a
   WL_SURFACE_SERIAL client message (l[0] its low 32 bits, l[1] its high)
   on the window. The two arrive on two sockets in either order; the
   second matches them. A buffer committed before the match is held (not
   released) and is the window's first frame. WL_SURFACE_ID, the older
   way, is never used: an Xwayland that sends it is too old, and its
   windows are not shown.

   Matched, an X toplevel is a picture as an xdg toplevel is (`xwin` set,
   window_is_toplevel): `WINDOW new`, `title` (_NET_WM_NAME, else WM_NAME),
   `appid` (WM_CLASS's class), `decor server` (the desktop draws its frame),
   its input socket; each commit of its surface one frame; `WINDOW gone`
   when it is unmapped or destroyed or its surface goes (a remap is a new
   surface, a new serial and a new id). The desktop's `WINDOW size`
   resizes it (ConfigureWindow, border 0, at its own X position; a
   synthetic ConfigureNotify when the size is unchanged, ICCCM 4.1.5) and,
   with `activated`, gives it X's focus; a ConfigureRequest is honoured
   before the desktop's first size and answered with that size after it.
   `WINDOW close` sends WM_DELETE_WINDOW when the window takes it, else
   kills its client. The keyboard entering an X window's surface gives
   that window X's focus too: SetInputFocus when its WM_HINTS take input,
   WM_TAKE_FOCUS when it asks for that (ICCCM 4.1.7), and
   _NET_ACTIVE_WINDOW; leaving it, the focus is PointerRoot. Keys and the
   pointer reach Xwayland as the wl_seat events any client gets on its
   surface. X's focus stays there: a program that takes it itself gets it
   put back and asks with `WINDOW activate <id> x-focus`; its
   _NET_ACTIVE_WINDOW is `WINDOW activate <id> x-active` (x_focus_in,
   window_ask_activate). The desktop grants or not.

   Milestone C: each X request onto the line its Wayland equivalent
   already produces, through the same setters. WM_TRANSIENT_FOR is the
   parent (`WINDOW new <id> <parent>`, `WINDOW parent`); WM_NORMAL_HINTS'
   minimum (else base) and maximum are `WINDOW limits`; _MOTIF_WM_HINTS
   with no decorations is `decor client`; _NET_WM_STATE full screen and
   maximized (the property before the map, requests after) are `WINDOW
   fullscreen` and `WINDOW maximize`, and the desktop's `WINDOW size`
   states are written back as the property; _NET_WM_MOVERESIZE is `WINDOW
   move` and `WINDOW resize` under xdg's press rule; WM_CHANGE_STATE
   Iconic is `WINDOW minimize`; XFixes' cursor names are `WINDOW cursor`.

   An override-redirect window (a menu, a dropdown, a tooltip) is a
   `WINDOW popup` of the toplevel it belongs to (x_popup_parent), at its
   offset from that toplevel in X space. Toplevels keep their X position
   (the program's, only kept inside the root, x_fit): X space is a stable
   layout and Hibr places the pictures. With the desktop's display layout
   (`WINDOW layout`) X space is that layout -- the root its extent, one
   RandR output and monitor per display at its place, the desktop's
   primary X's (the X primary section) -- and a toplevel is kept inside
   the display it is on, the one the desktop says (`WINDOW output`), and
   follows it to another; a full-screen one is at its display's origin at
   the desktop's size (x_place, x_follow). Without a layout X space is a
   virtual one: every output at 0,0, the root the largest. Xwayland turns a pointer on any of its surfaces into a root
   position by that surface's window's X position, so a popup's pointer
   (Blit maps it into its toplevel's pixels, INPUT member; pointer_target
   gives it to the popup's surface) lands where X has the menu. Menus'
   grabs are X's own: a press anywhere in the program's windows reaches
   the grabbing menu, which closes on a press outside itself; when the
   desktop deactivates the window, X's focus leaves it and its menus close
   themselves. X's stacking follows Blit's pointer (x_raise) so X's hit
   test agrees with the picture the pointer is over, also when a new
   toplevel is shown under a pointer at rest.

   Milestone D: CLIPBOARD and PRIMARY are the clipboard's selections (the
   X selections section, below).

   Not acted on, noted once in the log: _NET_WM_WINDOW_TYPE.

   Measured: per X window, the time from a commit of its surface to its
   frame sent, the minimum and median over its first 60 frames, logged. */

#define BC_X_DISPLAYS 33
#define BC_X_QUICK_US 5000000ull
#define BC_X_QUICK_LIMIT 3
#define BC_X_MEASURE 60
/* WM_STATE's states (ICCCM 4.1.3.1). */
#define BC_WM_STATE_WITHDRAWN 0u
#define BC_WM_STATE_NORMAL 1u
#define BC_WM_STATE_ICONIC 3u
/* _NET_WM_STATE's states the window manager keeps (bc_xwin.state). */
#define BC_XS_FULLSCREEN 1u
#define BC_XS_MAX_VERT 2u
#define BC_XS_MAX_HORZ 4u
#define BC_XS_FOCUSED 8u
#define BC_XS_HIDDEN 16u
#define BC_XS_MAXIMIZED (BC_XS_MAX_VERT | BC_XS_MAX_HORZ)
/* _NET_WM_STATE's actions and _NET_WM_MOVERESIZE's directions (EWMH). */
#define BC_NET_STATE_REMOVE 0u
#define BC_NET_STATE_ADD 1u
#define BC_NET_STATE_TOGGLE 2u
#define BC_MOVERESIZE_MOVE 8u
#define BC_MOVERESIZE_CANCEL 11u

enum { BC_X_LOGGED_ID = 1u << 0, BC_X_LOGGED_ACTIVE = 1u << 1, BC_X_LOGGED_TYPE = 1u << 2 };

static const char *const bc_atom_names[BC_ATOMS] = {
    "WL_SURFACE_SERIAL", "WL_SURFACE_ID", "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS",
    "WM_STATE", "WM_CHANGE_STATE", "UTF8_STRING", "_NET_WM_NAME", "_NET_SUPPORTING_WM_CHECK",
    "_NET_SUPPORTED", "_NET_ACTIVE_WINDOW", "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN",
    "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_MOVERESIZE",
    "_NET_WM_WINDOW_TYPE", "WM_NORMAL_HINTS", "_MOTIF_WM_HINTS", "WM_S0", "_NET_WM_CM_S0",
    "_NET_WM_STATE_FOCUSED", "_NET_WM_STATE_HIDDEN",
    "CLIPBOARD", "TARGETS", "TIMESTAMP", "INCR", "TEXT", "text/plain;charset=utf-8",
    "x-kde-passwordManagerHint", "_BLIT_SELECTION",
    "XdndAware", "XdndProxy", "XdndEnter", "XdndPosition", "XdndStatus", "XdndLeave", "XdndDrop",
    "XdndFinished", "XdndSelection", "XdndTypeList", "XdndActionCopy", "_BLIT_XDND_TIME",
    "XdndActionMove", "_NET_WM_WINDOW_TYPE_DND",
};

/* One child of the root: an X top-level, from its CreateNotify to its
   DestroyNotify. */
struct bc_xwin {
    struct wl_list link;              /* bc_x.windows */
    xcb_window_t window;
    int override_redirect;
    int16_t x, y;
    uint16_t width, height;
    uint64_t serial;                  /* WL_SURFACE_SERIAL, 0 until Xwayland says */
    struct bc_surface *surface;       /* its surface, once matched */
    struct bc_xdg *pic;               /* its picture while shown */
    char title[BC_TEXT_BYTES + 1], appid[BC_TEXT_BYTES + 1];
    int title_net;                    /* the title is _NET_WM_NAME's: WM_NAME is not read */
    int deletes, takes_focus;         /* WM_PROTOCOLS: WM_DELETE_WINDOW, WM_TAKE_FOCUS */
    int input;                        /* WM_HINTS' input, 1 when it says nothing */
    int undecorated;                  /* _MOTIF_WM_HINTS: no decorations (it draws its own frame) */
    uint32_t pid;                     /* its client's process, 0 unknown (X-Resource) */
    int drag_placed;                  /* a drag icon's place from the pointer is known (xdrag_position) */
    int32_t drag_x, drag_y;
    int or_logged;                    /* an override-redirect window with no parent, noted once */
    int or_fullscreen;                /* override-redirect and covering a display or the screen (#175) */
    xcb_window_t transient_for;       /* WM_TRANSIENT_FOR, XCB_WINDOW_NONE none */
    uint32_t stack;                   /* its place in X's stacking: higher is above */
    int32_t min_w, min_h, max_w, max_h;   /* WM_NORMAL_HINTS, pixels, 0 none */
    /* _NET_WM_STATE (BC_XS_*): `state` what the property says -- the
       program's before it is shown, the window manager's from the
       desktop's `WINDOW size` on, the base of a toggle -- and `state_set`
       once the window manager has written it. */
    unsigned state;
    int state_set;
    int remapping;                    /* unmapped by the window manager to be mapped again */
    const char *ask;                  /* a focus asked for before it is shown (window_ask_activate) */
    uint32_t take_focus_ms;           /* when the window manager last sent it WM_TAKE_FOCUS */
    int take_focus_sent;
    uint32_t measure[BC_X_MEASURE];   /* commit to frame sent, us, its first frames */
    int measured, measure_said;
};

static int x_launch(struct bc_server *s);

/* A request of a later milestone, noted once for the whole display. */
static void x_note(struct bc_server *s, unsigned what, const char *text)
{
    if (s->x.logged & what) return;
    s->x.logged |= what;
    logf_("X: %s (a later milestone of ADR 0228 phase 2; noted once)", text);
}

static struct bc_xwin *x_window(struct bc_server *s, xcb_window_t window)
{
    struct bc_xwin *w;
    wl_list_for_each(w, &s->x.windows, link)
        if (w->window == window) return w;
    return NULL;
}

/* ---- the window manager's view of one window ---- */

/* The window's first frames: the time from each commit of its surface to
   its frame sent, said at the BC_X_MEASURE-th, or when it goes before. */
static void x_measure_say(struct bc_xwin *w, struct bc_xdg *x)
{
    uint32_t sorted[BC_X_MEASURE], t;
    int i, j, n = w->measured;
    if (n == 0 || w->measure_said) return;
    w->measure_said = 1;
    memcpy(sorted, w->measure, sizeof(uint32_t) * (size_t)n);
    for (i = 1; i < n; ++i)
        for (j = i; j > 0 && sorted[j - 1] > sorted[j]; --j) {
            t = sorted[j]; sorted[j] = sorted[j - 1]; sorted[j - 1] = t;
        }
    logf_("window %u: X commit to frame sent over its first %d frames: min %u us, median %u us",
          x->id, n, sorted[0], (sorted[(n - 1) / 2] + sorted[n / 2]) / 2);
}

static void x_frame_measure(struct bc_xdg *x, struct bc_surface *surface)
{
    struct bc_xwin *w = x->xwin;
    if (w == NULL || x->server->link != BC_LINK_UP || w->measured >= BC_X_MEASURE) return;
    w->measure[w->measured++] = (uint32_t)(now_us() - surface->commit_us);
    if (w->measured == BC_X_MEASURE) x_measure_say(w, x);
}

static void xwl_held_gone(struct wl_listener *listener, void *data)
{
    struct bc_surface *sf = wl_container_of(listener, sf, xwl_held_destroy);
    (void)data;
    wl_list_remove(&sf->xwl_held_destroy.link);
    wl_list_init(&sf->xwl_held_destroy.link);
    sf->xwl_held = NULL;
}

static void x_set_held(struct bc_surface *sf, struct wl_resource *buffer)
{
    if (sf->xwl_held) {
        wl_list_remove(&sf->xwl_held_destroy.link);
        wl_list_init(&sf->xwl_held_destroy.link);
    }
    sf->xwl_held = buffer;
    if (buffer) {
        sf->xwl_held_destroy.notify = xwl_held_gone;
        wl_resource_add_destroy_listener(buffer, &sf->xwl_held_destroy);
    }
}

/* A buffer of an Xwayland surface not yet matched to its window: the
   newest is held, unreleased, to be the window's first frame when the
   match comes; the one before it goes back to Xwayland. Its callbacks are
   answered at the refresh, as for a frame nothing took. A matched surface
   with no picture (a window Blit does not show) has its buffers back at
   once. */
static int x_hold(struct bc_surface *sf, struct wl_resource *buffer, int attached)
{
    struct wl_resource *old = sf->xwl_held;
    if (!attached) return BC_SENT_NONE;
    if (sf->xwl_matched || buffer == NULL) {
        x_set_held(sf, NULL);
        if (old && old != buffer) wl_buffer_send_release(old);
        return BC_SENT_NONE;
    }
    if (old && old != buffer) wl_buffer_send_release(old);
    x_set_held(sf, buffer);
    feedback_discard(&sf->feedback);
    frames_taken(sf);
    return BC_SENT_HELD;
}

/* Latin-1 (an X STRING) as UTF-8, NUL-terminated within `size`. */
static void x_latin1(char *out, size_t size, const unsigned char *in, size_t len)
{
    size_t n = 0, i;
    for (i = 0; i < len && in[i] && n + 3 <= size; ++i) {
        if (in[i] < 0x80) {
            out[n++] = (char)in[i];
        } else {
            out[n++] = (char)(0xc0 | in[i] >> 6);
            out[n++] = (char)(0x80 | (in[i] & 0x3f));
        }
    }
    out[n] = '\0';
}

static void x_set_title(struct bc_xwin *w, const char *text)
{
    bc_text_clean(w->title, text);
    if (w->pic) window_set_title(w->pic, w->title);
}

/* A property's value as text, by its type: UTF8_STRING as it is, STRING
   (Latin-1) converted; any other type (COMPOUND_TEXT) its ASCII. */
static void x_text(struct bc_server *s, xcb_get_property_reply_t *reply, char *out, size_t size)
{
    const unsigned char *v = xcb_get_property_value(reply);
    size_t len = (size_t)xcb_get_property_value_length(reply), i, n = 0;
    if (reply->format != 8) len = 0;
    if (reply->type == XCB_ATOM_STRING) {
        x_latin1(out, size, v, len);
        return;
    }
    for (i = 0; i < len && v[i] && n + 1 < size; ++i)
        if (reply->type == s->x.atoms[BC_ATOM_UTF8_STRING] || v[i] < 0x80) out[n++] = (char)v[i];
    out[n] = '\0';
}

/* An atom of _NET_WM_STATE as a BC_XS_* bit, 0 for one not kept. */
static unsigned x_state_bit(struct bc_server *s, xcb_atom_t atom)
{
    const xcb_atom_t *atoms = s->x.atoms;
    if (atom == XCB_ATOM_NONE) return 0;
    if (atom == atoms[BC_ATOM_NET_WM_STATE_FULLSCREEN]) return BC_XS_FULLSCREEN;
    if (atom == atoms[BC_ATOM_NET_WM_STATE_MAXIMIZED_VERT]) return BC_XS_MAX_VERT;
    if (atom == atoms[BC_ATOM_NET_WM_STATE_MAXIMIZED_HORZ]) return BC_XS_MAX_HORZ;
    if (atom == atoms[BC_ATOM_NET_WM_STATE_FOCUSED]) return BC_XS_FOCUSED;
    return 0;
}

/* A toplevel's transient parent from its WM_TRANSIENT_FOR: the shown X
   window it names (the toplevel of a menu it names); none for the root,
   or a window not shown. */
static struct bc_xdg *x_transient_parent(struct bc_server *s, struct bc_xwin *w)
{
    struct bc_xwin *o;
    if (w->transient_for == XCB_WINDOW_NONE || (o = x_window(s, w->transient_for)) == NULL || o->pic == NULL)
        return NULL;
    return o->pic->xpopup ? o->pic->parent : o->pic;
}

/* One of the window's properties, read (its reply) or changed. */
static void x_property(struct bc_server *s, struct bc_xwin *w, xcb_atom_t atom,
                       xcb_get_property_reply_t *reply)
{
    xcb_atom_t *atoms = s->x.atoms;
    char text[4 * BC_TEXT_BYTES + 1];
    if (atom == atoms[BC_ATOM_NET_WM_NAME]) {
        if (reply && reply->type == atoms[BC_ATOM_UTF8_STRING] &&
            xcb_get_property_value_length(reply) > 0) {
            x_text(s, reply, text, sizeof(text));
            w->title_net = 1;
            x_set_title(w, text);
        } else {
            /* Gone: WM_NAME's again, at its next change. */
            w->title_net = 0;
        }
    } else if (atom == XCB_ATOM_WM_NAME) {
        if (w->title_net || reply == NULL) return;
        x_text(s, reply, text, sizeof(text));
        x_set_title(w, text);
    } else if (atom == XCB_ATOM_WM_CLASS) {
        /* "instance\0class\0": the app id is the class. */
        const char *v;
        size_t len, first;
        if (reply == NULL || reply->format != 8) return;
        v = xcb_get_property_value(reply);
        len = (size_t)xcb_get_property_value_length(reply);
        first = strnlen(v, len);
        if (first + 1 < len) {
            v += first + 1;
            len -= first + 1;
        }
        len = strnlen(v, len);
        if (len >= sizeof(text)) len = sizeof(text) - 1;
        memcpy(text, v, len);
        text[len] = '\0';
        bc_text_clean(w->appid, text);
        if (w->pic) window_set_appid(w->pic, w->appid);
    } else if (atom == atoms[BC_ATOM_WM_PROTOCOLS]) {
        const xcb_atom_t *list;
        int i, n;
        w->deletes = w->takes_focus = 0;
        if (reply == NULL || reply->type != XCB_ATOM_ATOM || reply->format != 32) return;
        list = xcb_get_property_value(reply);
        n = xcb_get_property_value_length(reply) / 4;
        for (i = 0; i < n; ++i) {
            if (list[i] == atoms[BC_ATOM_WM_DELETE_WINDOW]) w->deletes = 1;
            if (list[i] == atoms[BC_ATOM_WM_TAKE_FOCUS]) w->takes_focus = 1;
        }
    } else if (atom == XCB_ATOM_WM_HINTS) {
        /* flags, then input when flags has InputHint (1). */
        const uint32_t *v;
        w->input = 1;
        if (reply == NULL || reply->format != 32 || xcb_get_property_value_length(reply) < 8) return;
        v = xcb_get_property_value(reply);
        if (v[0] & 1u) w->input = v[1] != 0;
    } else if (atom == atoms[BC_ATOM_MOTIF_WM_HINTS]) {
        /* flags, functions, decorations, ...: with MWM_HINTS_DECORATIONS
           (2) in flags and no decorations, the program draws its own frame
           or none (Steam), so the desktop draws none: `WINDOW decor <id>
           client`, as for a Wayland program that asks for client-side
           decoration. Any decoration, no such flag, or no property: the
           desktop's frame. */
        const uint32_t *v;
        uint32_t mode;
        w->undecorated = 0;
        if (reply && reply->format == 32 && xcb_get_property_value_length(reply) >= 12) {
            v = xcb_get_property_value(reply);
            w->undecorated = (v[0] & 2u) && v[2] == 0;
        }
        mode = w->undecorated ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                              : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
        if (w->pic && w->pic->decor_mode != mode) {
            w->pic->decor_mode = mode;
            if (w->pic->id) send_decor(w->pic);
        }
    } else if (atom == atoms[BC_ATOM_WM_NORMAL_HINTS]) {
        /* WM_SIZE_HINTS (ICCCM 4.1.2.3): flags, x, y, width, height, the
           minimum (PMinSize, 16), the maximum (PMaxSize, 32), increments,
           aspects, the base size (PBaseSize, 256), gravity. Without a
           minimum the base size is the minimum (ICCCM; as wlroots).
           xdg_toplevel's set_min_size and set_max_size: `WINDOW limits`,
           0 for none -- so a maximum past X's 32767 is none. */
        const int32_t *v;
        int n = reply && reply->format == 32 ? xcb_get_property_value_length(reply) / 4 : 0;
        w->min_w = w->min_h = w->max_w = w->max_h = 0;
        if (n >= 9) {
            v = xcb_get_property_value(reply);
            if (v[0] & 16) {
                w->min_w = v[5];
                w->min_h = v[6];
            } else if ((v[0] & 256) && n >= 17) {
                w->min_w = v[15];
                w->min_h = v[16];
            }
            if (v[0] & 32) {
                w->max_w = v[7];
                w->max_h = v[8];
            }
        }
        if (w->min_w < 0 || w->min_w > 32767) w->min_w = 0;
        if (w->min_h < 0 || w->min_h > 32767) w->min_h = 0;
        if (w->max_w < 0 || w->max_w > 32767) w->max_w = 0;
        if (w->max_h < 0 || w->max_h > 32767) w->max_h = 0;
        if (w->pic && !w->pic->xpopup) window_set_limits(w->pic, w->min_w, w->min_h, w->max_w, w->max_h);
    } else if (atom == atoms[BC_ATOM_NET_WM_STATE]) {
        /* The program's own, before the window is shown (EWMH: a mapped
           window asks by a client message); from then on the property is
           the window manager's to write. */
        const xcb_atom_t *list;
        int i, n;
        if (w->pic || w->state_set) return;
        w->state = 0;
        if (reply == NULL || reply->type != XCB_ATOM_ATOM || reply->format != 32) return;
        list = xcb_get_property_value(reply);
        n = xcb_get_property_value_length(reply) / 4;
        for (i = 0; i < n; ++i) w->state |= x_state_bit(s, list[i]);
    } else if (atom == XCB_ATOM_WM_TRANSIENT_FOR) {
        w->transient_for = XCB_WINDOW_NONE;
        if (reply && reply->format == 32 && reply->type == XCB_ATOM_WINDOW &&
            xcb_get_property_value_length(reply) >= 4)
            w->transient_for = *(const xcb_window_t *)xcb_get_property_value(reply);
        if (w->pic && !w->pic->xpopup) window_set_parent(w->pic, x_transient_parent(s, w));
    } else if (atom == atoms[BC_ATOM_NET_WM_WINDOW_TYPE]) {
        x_note(s, BC_X_LOGGED_TYPE, "a window's _NET_WM_WINDOW_TYPE");
    }
}

/* Every property the window manager reads, read now (a MapRequest). */
static void x_read_properties(struct bc_server *s, struct bc_xwin *w)
{
    xcb_connection_t *c = s->x.conn;
    const xcb_atom_t props[] = { s->x.atoms[BC_ATOM_NET_WM_NAME], XCB_ATOM_WM_NAME, XCB_ATOM_WM_CLASS,
                                 s->x.atoms[BC_ATOM_WM_PROTOCOLS], XCB_ATOM_WM_HINTS,
                                 s->x.atoms[BC_ATOM_MOTIF_WM_HINTS], XCB_ATOM_WM_TRANSIENT_FOR,
                                 s->x.atoms[BC_ATOM_WM_NORMAL_HINTS], s->x.atoms[BC_ATOM_NET_WM_STATE] };
    xcb_get_property_cookie_t cookies[sizeof(props) / sizeof(props[0])];
    xcb_res_query_client_ids_cookie_t pid_cookie = { 0 };
    size_t i;
    for (i = 0; i < sizeof(props) / sizeof(props[0]); ++i)
        cookies[i] = xcb_get_property(c, 0, w->window, props[i], XCB_ATOM_ANY, 0, 2048);
    if (s->x.xres) {
        xcb_res_client_id_spec_t spec;
        spec.client = w->window;
        spec.mask = XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID;
        pid_cookie = xcb_res_query_client_ids(c, 1, &spec);
    }
    w->title_net = 0;
    for (i = 0; i < sizeof(props) / sizeof(props[0]); ++i) {
        xcb_get_property_reply_t *reply = xcb_get_property_reply(c, cookies[i], NULL);
        /* A property the window does not have is a reply of type None. */
        x_property(s, w, props[i], reply && reply->type != XCB_ATOM_NONE ? reply : NULL);
        free(reply);
    }
    if (s->x.xres) {
        xcb_res_query_client_ids_reply_t *reply = xcb_res_query_client_ids_reply(c, pid_cookie, NULL);
        if (reply) {
            xcb_res_client_id_value_iterator_t it = xcb_res_query_client_ids_ids_iterator(reply);
            for (; it.rem; xcb_res_client_id_value_next(&it))
                if ((it.data->spec.mask & XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID) &&
                    xcb_res_client_id_value_value_length(it.data) == 1)
                    w->pid = *xcb_res_client_id_value_value(it.data);
            free(reply);
        }
    }
}

static unsigned x_window_pid(const struct bc_xwin *w)
{
    return (unsigned)w->pid;
}

static void x_set_wm_state(struct bc_server *s, struct bc_xwin *w, uint32_t state)
{
    uint32_t value[2];
    value[0] = state;
    value[1] = XCB_WINDOW_NONE;
    xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, w->window, s->x.atoms[BC_ATOM_WM_STATE],
                        s->x.atoms[BC_ATOM_WM_STATE], 32, 2, value);
}

/* An ICCCM client message (WM_PROTOCOLS) to the window: its request's
   sequence. */
static unsigned x_send_protocol(struct bc_server *s, struct bc_xwin *w, xcb_atom_t protocol)
{
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = w->window;
    ev.type = s->x.atoms[BC_ATOM_WM_PROTOCOLS];
    ev.data.data32[0] = protocol;
    ev.data.data32[1] = XCB_CURRENT_TIME;
    return xcb_send_event(s->x.conn, 0, w->window, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev).sequence;
}

/* X's focus put on window `w` (NULL: PointerRoot), whatever X has now:
   the one path for the desktop's activation and for putting the focus
   back (x_focus_in). */
static void x_give_focus(struct bc_server *s, struct bc_xwin *w)
{
    if (w == NULL) {
        /* PointerRoot, not None: None discards the keyboard, which a menu
           that grabbed it (an X popup) still needs (wlroots does the same). */
        s->x.focus_seq = xcb_set_input_focus(s->x.conn, XCB_INPUT_FOCUS_POINTER_ROOT,
                                             XCB_INPUT_FOCUS_POINTER_ROOT, XCB_CURRENT_TIME).sequence;
    } else {
        /* ICCCM 4.1.7: input from WM_HINTS is the window's own to take
           with SetInputFocus; WM_TAKE_FOCUS, when it asks for it, lets it
           move the focus itself (a globally active window takes it only
           so). */
        if (w->input)
            s->x.focus_seq = xcb_set_input_focus(s->x.conn, XCB_INPUT_FOCUS_POINTER_ROOT, w->window,
                                                 XCB_CURRENT_TIME).sequence;
        if (w->takes_focus) {
            /* The focus changes from here too: what X did before is
               superseded (x_focus_in). */
            s->x.focus_seq = x_send_protocol(s, w, s->x.atoms[BC_ATOM_WM_TAKE_FOCUS]);
            w->take_focus_ms = now_ms();
            w->take_focus_sent = 1;
        }
    }
    xcb_flush(s->x.conn);
}

/* X's focus to window `w` (NULL: to none), and _NET_ACTIVE_WINDOW, when
   it changes. */
static void x_activate(struct bc_server *s, struct bc_xwin *w)
{
    xcb_window_t window = w ? w->window : XCB_WINDOW_NONE;
    if (s->x.conn == NULL || s->x.focus == window) return;
    s->x.focus = window;
    xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, s->x.screen->root,
                        s->x.atoms[BC_ATOM_NET_ACTIVE_WINDOW], XCB_ATOM_WINDOW, 32, 1, &window);
    x_give_focus(s, w);
    if (w && w->pic)
        logf_("window %u: X focus (0x%x%s%s)", w->pic->id, (unsigned)w->window,
              w->input ? ", SetInputFocus" : "", w->takes_focus ? ", WM_TAKE_FOCUS" : "");
}

/* X's focus back where the desktop has it (x.focus), after a program took
   it: at once, or when BC_X_RESTORE_MS have passed since the last time, so
   a program that takes it again at every loss costs at most one round
   each BC_X_RESTORE_MS. */
#define BC_X_RESTORE_MS 50u
static int on_x_restore(void *data)
{
    struct bc_server *s = data;
    s->x.restore_due = 0;
    if (s->x.conn == NULL) return 0;
    s->x.restored = 1;
    s->x.restored_ms = now_ms();
    x_give_focus(s, s->x.focus != XCB_WINDOW_NONE ? x_window(s, s->x.focus) : NULL);
    return 0;
}

static void x_restore_focus(struct bc_server *s)
{
    uint32_t since = now_ms() - s->x.restored_ms;
    if (s->x.restore_due) return;
    if (!s->x.restored || since >= BC_X_RESTORE_MS || s->x.restore == NULL) {
        on_x_restore(s);
        return;
    }
    s->x.restore_due = 1;
    wl_event_source_timer_update(s->x.restore, (int)(BC_X_RESTORE_MS - since));
}

static void x_focus_follows(struct bc_server *s, struct bc_surface *surface)
{
    struct bc_xdg *x = surface ? surface_window(surface) : NULL;
    if (s->x.conn == NULL) return;
    if (x && x->xwin) x_activate(s, x->xwin);
    else x_activate(s, NULL);
}

/* X's stacking follows Blit's pointer. Xwayland turns a pointer on a
   surface into a root position by its window's place, then X finds the
   window there by its own stacking; where two toplevels overlap in X
   space (a dialog over its window) the one Blit's pointer is over must be
   the topmost. So the toplevel under the pointer is raised above the
   topmost other shown toplevel -- never above override-redirect windows,
   which X programs expect to stay on top (wlroots' restack does the same)
   -- before the pointer's event goes to Xwayland, and when a new toplevel
   is shown (X puts it on top, under a pointer that may not move before a
   press). Stacking is otherwise the desktop's: it draws; X's order only
   decides X's hit test. */
static void x_raise(struct bc_server *s, struct bc_xwin *w)
{
    struct bc_xwin *o, *top = NULL;
    uint32_t values[2];
    wl_list_for_each(o, &s->x.windows, link)
        if (o->pic && !o->pic->xpopup && (top == NULL || o->stack > top->stack)) top = o;
    if (top == NULL || top == w) return;
    values[0] = top->window;
    values[1] = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(s->x.conn, w->window, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, values);
    xcb_flush(s->x.conn);
    w->stack = ++s->x.stack_seq;
}

static void x_pointer_over(struct bc_server *s, struct bc_surface *surface)
{
    struct bc_xdg *x = surface ? surface_window(surface) : NULL;
    if (s->x.conn == NULL || x == NULL || x->xwin == NULL) return;
    x_raise(s, x->xwin);
}

/* X's cursor. X programs name their cursors -- libXcursor names every
   themed one it loads (XFixesSetCursorName: "left_ptr", "xterm",
   "hand2", or the CSS names GTK asks for) -- and XFixes says the name of
   the one X shows whenever it changes (CursorNotify). That name is the
   window's `WINDOW cursor` when Blit's own table draws a pointer for it
   (blit_pointer_name_shape: Blit's OSC 22 names take X's as aliases, so
   there is one table, Blit's); a cursor with no name, or one Blit does not
   know, is `default`, the display's own pointer. Xwayland draws the X
   cursor as an image (wl_pointer.set_cursor with a surface), which says
   only that a cursor is shown, not which; with no surface (X hid it) it is
   `none`. Sent for the window under the pointer, as for a Wayland one. */
static const char *x_cursor_name(struct bc_server *s, xcb_atom_t atom)
{
    xcb_get_atom_name_reply_t *reply;
    unsigned i;
    char name[24];
    int len;
    if (atom == XCB_ATOM_NONE) return "default";
    for (i = 0; i < sizeof(s->x.cursor_names) / sizeof(s->x.cursor_names[0]); ++i)
        if (s->x.cursor_names[i].atom == atom) return s->x.cursor_names[i].name;
    reply = xcb_get_atom_name_reply(s->x.conn, xcb_get_atom_name(s->x.conn, atom), NULL);
    len = reply ? xcb_get_atom_name_name_length(reply) : 0;
    snprintf(name, sizeof(name), "default");
    if (len > 0 && len < (int)sizeof(name)) {
        memcpy(name, xcb_get_atom_name_name(reply), (size_t)len);
        name[len] = '\0';
        if (blit_pointer_name_shape(name) == -1) snprintf(name, sizeof(name), "default");
    }
    free(reply);
    i = s->x.cursor_next++ % (sizeof(s->x.cursor_names) / sizeof(s->x.cursor_names[0]));
    s->x.cursor_names[i].atom = atom;
    memcpy(s->x.cursor_names[i].name, name, sizeof(name));
    return s->x.cursor_names[i].name;
}

static void x_cursor_notify(struct bc_server *s, xcb_xfixes_cursor_notify_event_t *ev)
{
    snprintf(s->x.cursor, sizeof(s->x.cursor), "%s", x_cursor_name(s, ev->name));
    if (s->x.cursor_shown && s->x.client) cursor_set(s, s->x.client, s->x.cursor);
}

/* The name for a wl_pointer.set_cursor: Xwayland's says X's cursor is
   shown (its name) or hidden; any other client's image is `default`. */
static const char *x_cursor_of(struct bc_server *s, struct wl_client *client, int shown)
{
    if (client == NULL || client != s->x.client) return shown ? "default" : "none";
    s->x.cursor_shown = shown;
    if (!shown) return "none";
    return s->x.cursor[0] ? s->x.cursor : "default";
}

/* The pointer entered an Xwayland surface: X's cursor is the window's
   until X says another (Xwayland may not set one again when the cursor
   is the same). */
static void x_pointer_entered(struct bc_server *s, struct bc_surface *surface)
{
    if (s->x.client && s->x.cursor_shown && s->x.cursor[0] &&
        wl_resource_get_client(surface->resource) == s->x.client)
        cursor_set(s, s->x.client, s->x.cursor);
}

/* A rectangle of width x height at *x,*y moved inside the area at ax,ay of
   aw x ah, as far as its size allows (one larger than the area starts at
   the area's left or top). */
static void x_fit_area(int32_t ax, int32_t ay, int32_t aw, int32_t ah, int32_t width, int32_t height, int32_t *x,
                       int32_t *y)
{
    if (*x + width > ax + aw) *x = ax + aw - width;
    if (*y + height > ay + ah) *y = ay + ah - height;
    if (*x < ax) *x = ax;
    if (*y < ay) *y = ay;
}

/* A toplevel's place in X space kept inside the root. X confines its
   pointer to the root, so a press on the part of a window past the root's
   edge would reach X at the edge (found by the X gate: a press at 390,170
   of a window at 1700,900 came as 219,170). So the window manager places a
   toplevel that would reach past the root back inside it, as far as its
   size allows -- at its map, at a ConfigureRequest and at the desktop's
   size; otherwise its position is the program's, never moved. A window
   larger than the root still reaches past it. The root is the extent of
   the desktop's displays with a layout (the one Xwayland makes of the
   outputs, known here before Xwayland has taken a change), else Xwayland's
   own: the largest output, all of them at 0,0. */
static void x_fit(const struct bc_server *s, int32_t width, int32_t height, int32_t *x, int32_t *y)
{
    if (s->layout) x_fit_area(0, 0, s->layout_w, s->layout_h, width, height, x, y);
    else x_fit_area(0, 0, s->x.root_w, s->x.root_h, width, height, x, y);
}

/* The display an X toplevel is on, with the desktop's layout: its
   picture's, which the desktop says (`WINDOW output`); before that the
   display its rectangle's centre is in (where the program put it), else
   the primary. NULL without a layout. */
static struct bc_output *x_display(struct bc_server *s, struct bc_xwin *w, int32_t x, int32_t y, int32_t width,
                                   int32_t height)
{
    struct bc_output *o;
    int32_t cx = x + width / 2, cy = y + height / 2;
    if (!s->layout) return NULL;
    if (w->pic && !w->pic->xpopup && w->pic->output && w->pic->output->laid) return w->pic->output;
    wl_list_for_each(o, &s->outputs, link)
        if (cx >= o->x && cy >= o->y && cx < o->x + o->width && cy < o->y + o->height) return o;
    return output_default(s);
}

/* The output an X toplevel's picture starts on (announce_toplevel). */
static struct bc_output *x_output_of(struct bc_server *s, struct bc_xwin *w)
{
    struct bc_output *o = x_display(s, w, w->x, w->y, w->width, w->height);
    return o ? o : output_default(s);
}

/* Where an X toplevel of width x height asking for *x,*y goes. X space is
   a layout of the desktop's displays (ADR 0228, milestone C; the outputs
   section): with the desktop's layout a toplevel is kept inside its
   display (x_display), and a full-screen one is at its display's origin --
   so a program finds its window on the RandR output of the display the
   desktop shows it on. Then, with a layout or without, it is kept inside
   the root (x_fit). */
static void x_place(struct bc_server *s, struct bc_xwin *w, int32_t width, int32_t height, int fullscreen,
                    int32_t *x, int32_t *y)
{
    struct bc_output *d = x_display(s, w, *x, *y, width, height);
    if (d && fullscreen) {
        *x = d->x;
        *y = d->y;
    } else if (d) {
        x_fit_area(d->x, d->y, d->width, d->height, width, height, x, y);
    }
    x_fit(s, width, height, x, y);
}

/* The window at x,y (placed: x_place) and w x h, border 0; a synthetic
   ConfigureNotify when the geometry does not change (ICCCM 4.1.5: the
   client is told either way). */
static void x_geometry(struct bc_server *s, struct bc_xwin *w, int32_t x, int32_t y, uint16_t width,
                       uint16_t height)
{
    uint32_t values[5];
    int32_t nx = x, ny = y;
    int same;
    x_place(s, w, width, height, w->pic && w->pic->size_fullscreen, &nx, &ny);
    same = width == w->width && height == w->height && nx == w->x && ny == w->y;
    w->x = (int16_t)nx;
    w->y = (int16_t)ny;
    values[0] = (uint32_t)(int32_t)w->x;
    values[1] = (uint32_t)(int32_t)w->y;
    values[2] = width;
    values[3] = height;
    values[4] = 0;
    xcb_configure_window(s->x.conn, w->window,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                             XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_BORDER_WIDTH,
                         values);
    w->width = width;
    w->height = height;
    if (same) {
        xcb_configure_notify_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.response_type = XCB_CONFIGURE_NOTIFY;
        ev.event = w->window;
        ev.window = w->window;
        ev.x = w->x;
        ev.y = w->y;
        ev.width = width;
        ev.height = height;
        xcb_send_event(s->x.conn, 0, w->window, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&ev);
    }
}

/* The window resized to w x h at its own X position (x_geometry). */
static void x_resize(struct bc_server *s, struct bc_xwin *w, uint16_t width, uint16_t height)
{
    x_geometry(s, w, w->x, w->y, width, height);
}

/* An X toplevel whose display changed -- the desktop moved it to another
   (`WINDOW output`), its display moved in the layout or went -- follows
   it in X space: its place in its old display (whose origin was
   from_x,from_y) kept in its new one, inside it (x_place). Without a
   layout X space does not move. */
static void x_follow(struct bc_xdg *x, int32_t from_x, int32_t from_y)
{
    struct bc_server *s = x->server;
    struct bc_xwin *w = x->xwin;
    int32_t nx, ny;
    if (!s->layout || s->x.conn == NULL || w == NULL || x->xpopup || x->output == NULL) return;
    nx = w->x + x->output->x - from_x;
    ny = w->y + x->output->y - from_y;
    x_geometry(s, w, nx, ny, x->size_w > 0 && x->size_w <= 32767 ? (uint16_t)x->size_w : w->width,
               x->size_h > 0 && x->size_h <= 32767 ? (uint16_t)x->size_h : w->height);
    logf_("window %u: X window 0x%x on display %s at %d,%d", x->id, (unsigned)w->window, x->output->name, w->x,
          w->y);
    xcb_flush(s->x.conn);
}

/* The desktop's states for the window (`WINDOW size`, as xdg's configure
   carries them) as its _NET_WM_STATE: full screen, maximized (vertical
   and horizontal), focused (activated). Written when they change. */
static void x_state_write(struct bc_server *s, struct bc_xwin *w, const struct bc_xdg *x)
{
    xcb_atom_t list[5];
    uint32_t n = 0;
    unsigned bits = (x->size_fullscreen ? BC_XS_FULLSCREEN : 0) | (x->size_maximized ? BC_XS_MAXIMIZED : 0) |
                    (x->size_activated ? BC_XS_FOCUSED : 0) | (x->size_minimized ? BC_XS_HIDDEN : 0);
    if (w->state_set && bits == w->state) return;
    /* ICCCM 4.1.3.1: a minimized window is Iconic. A program that does not
       know it is hidden thinks it is on the screen, and its tray icon does
       nothing. */
    if ((bits ^ w->state) & BC_XS_HIDDEN)
        x_set_wm_state(s, w, (bits & BC_XS_HIDDEN) ? BC_WM_STATE_ICONIC : BC_WM_STATE_NORMAL);
    w->state = bits;
    w->state_set = 1;
    if (bits & BC_XS_FULLSCREEN) list[n++] = s->x.atoms[BC_ATOM_NET_WM_STATE_FULLSCREEN];
    if (bits & BC_XS_MAX_VERT) list[n++] = s->x.atoms[BC_ATOM_NET_WM_STATE_MAXIMIZED_VERT];
    if (bits & BC_XS_MAX_HORZ) list[n++] = s->x.atoms[BC_ATOM_NET_WM_STATE_MAXIMIZED_HORZ];
    if (bits & BC_XS_FOCUSED) list[n++] = s->x.atoms[BC_ATOM_NET_WM_STATE_FOCUSED];
    if (bits & BC_XS_HIDDEN) list[n++] = s->x.atoms[BC_ATOM_NET_WM_STATE_HIDDEN];
    xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, w->window, s->x.atoms[BC_ATOM_NET_WM_STATE],
                        XCB_ATOM_ATOM, 32, n, list);
}

/* The desktop's `WINDOW size` for an X toplevel: its size (0 0 leaves it
   to the program), its states as _NET_WM_STATE, and X's focus when it is
   activated. */
static void x_configure(struct bc_xdg *x)
{
    struct bc_server *s = x->server;
    struct bc_xwin *w = x->xwin;
    if (s->x.conn == NULL || w == NULL) return;
    if (x->size_w > 0 && x->size_h > 0 && x->size_w <= 32767 && x->size_h <= 32767)
        x_resize(s, w, (uint16_t)x->size_w, (uint16_t)x->size_h);
    x_state_write(s, w, x);
    if (x->size_activated) x_activate(s, w);
    else if (s->x.focus == w->window) x_activate(s, NULL);
    xcb_flush(s->x.conn);
}

/* The desktop's `WINDOW close`: WM_DELETE_WINDOW, else the client killed. */
static void x_close(struct bc_xdg *x)
{
    struct bc_server *s = x->server;
    struct bc_xwin *w = x->xwin;
    if (s->x.conn == NULL || w == NULL) return;
    if (w->deletes) {
        x_send_protocol(s, w, s->x.atoms[BC_ATOM_WM_DELETE_WINDOW]);
        logf_("window %u: WM_DELETE_WINDOW", x->id);
    } else {
        xcb_kill_client(s->x.conn, w->window);
        logf_("window %u: takes no WM_DELETE_WINDOW; its X client is killed", x->id);
    }
    xcb_flush(s->x.conn);
}

static int x_contains(const struct bc_xwin *w, int32_t px, int32_t py)
{
    return px >= w->x && py >= w->y && px < w->x + (int32_t)w->width && py < w->y + (int32_t)w->height;
}

/* The toplevel an override-redirect window (a menu, a dropdown, a
   tooltip) is a popup of: the one its WM_TRANSIENT_FOR names (or the
   toplevel of the menu it names); else the one under its origin in X
   space -- a shown popup there first (a submenu over its menu), then the
   topmost toplevel; else the X toplevel the pointer is in (a submenu or
   tooltip that starts past its window's edge). NULL: none. */
static struct bc_xdg *x_popup_parent(struct bc_server *s, struct bc_xwin *w)
{
    struct bc_xwin *o, *top = NULL;
    struct bc_xdg *p;
    if ((p = x_transient_parent(s, w)) != NULL) return p;
    wl_list_for_each(o, &s->x.windows, link)
        if (o != w && o->pic && o->pic->xpopup && o->pic->parent && x_contains(o, w->x, w->y))
            top = o;  /* the newest */
    if (top) return top->pic->parent;
    wl_list_for_each(o, &s->x.windows, link)
        if (o->pic && !o->pic->xpopup && x_contains(o, w->x, w->y) && (top == NULL || o->stack > top->stack))
            top = o;
    if (top) return top->pic;
    p = surface_window(s->ptr_focus);
    return p && p->xwin ? p : NULL;
}

/* The window and its surface matched: shown as a picture -- a toplevel,
   or for an override-redirect window a popup of the toplevel it belongs
   to (x_popup_parent), at its offset from that toplevel in X space. */
static int xdrag_icon_window(struct bc_server *s, struct bc_xwin *w);
static int x_dnd_type(struct bc_server *s, struct bc_xwin *w);
static void xdrag_icon_adopt(struct bc_server *s, struct bc_xwin *w);
static int dragicon_apply(struct bc_surface *surface, struct wl_resource *buffer, int attached);

/* An X window that covers a display exactly, or the whole X screen (the
   displays' extent) -- a game's full-screen window when override-redirect
   (Gitea #175). */
static int x_covers_display(struct bc_server *s, const struct bc_xwin *w)
{
    struct bc_output *o;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0, first = 1;
    wl_list_for_each(o, &s->outputs, link) {
        if (w->x == o->x && w->y == o->y && w->width == o->width && w->height == o->height)
            return 1;
        if (first || o->x < x0) x0 = o->x;
        if (first || o->y < y0) y0 = o->y;
        if (first || o->x + o->width > x1) x1 = o->x + o->width;
        if (first || o->y + o->height > y1) y1 = o->y + o->height;
        first = 0;
    }
    return !first && w->x == x0 && w->y == y0 && w->width == x1 - x0 && w->height == y1 - y0;
}

static void x_match(struct bc_server *s, struct bc_xwin *w, struct bc_surface *sf)
{
    struct bc_xdg *x, *parent = NULL;
    struct wl_resource *held = sf->xwl_held;
    w->surface = sf;
    sf->xwl_matched = 1;
    x_set_held(sf, NULL);
    if (w->override_redirect && x_dnd_type(s, w)) {
        /* A drag icon is never a popup: the drag's when its program's drag
           out is under way (now, or when it is announced), else not shown. */
        if (xdrag_icon_window(s, w)) {
            xdrag_icon_adopt(s, w);
            if (held && dragicon_apply(sf, held, 1) != BC_SENT_HELD) wl_buffer_send_release(held);
        } else if (held) {
            wl_buffer_send_release(held);
        }
        return;
    }
    /* An override-redirect window that covers a display exactly, or the
       whole X screen, is a game's full-screen window (Gitea #175): shown as
       a window of its own, drawn by the program (no desktop frame), asking
       for full screen (the desktop decides, as for any program's request)
       -- never a menu of whatever is under it. Any other override-redirect
       window is a popup of the X window it belongs to, and one that belongs
       to none (a toolkit's hidden 1x1 helper at -1,-1, a notification) is
       not shown: on the owner's machine those outnumbered the games. */
    if (w->override_redirect) {
        int covers = x_covers_display(s, w);
        w->or_fullscreen = covers;
        if (!covers && (parent = x_popup_parent(s, w)) == NULL) {
            if (!w->or_logged)
                logf_("X: override-redirect window 0x%x %dx%d at %d,%d belongs to no shown X window: not shown",
                      (unsigned)w->window, w->width, w->height, w->x, w->y);
            w->or_logged = 1;
            if (held) wl_buffer_send_release(held);
            return;
        }
        if (covers && !w->or_logged) {
            logf_("X: override-redirect window 0x%x %dx%d at %d,%d covers a display: a full-screen window",
                  (unsigned)w->window, w->width, w->height, w->x, w->y);
            w->or_logged = 1;
        }
    }
    x = calloc(1, sizeof(*x));
    if (x == NULL) {
        logf_("X: window 0x%x: out of memory, not shown", (unsigned)w->window);
        if (held) wl_buffer_send_release(held);
        return;
    }
    x->server = s;
    x->surface = sf;
    x->xwin = w;
    x->input_fd = -1;
    x->kept.fd = -1;
    x->initial = 1;
    wl_list_init(&x->cached_frames);
    wl_list_init(&x->cached_feedback);
    wl_list_init(&x->cached_buffer_destroy.link);
    wl_list_insert(&s->windows, &x->link);
    sf->xdg = x;
    w->pic = x;
    if (parent) {
        /* Its offset from its toplevel in X space, which is its place in
           the toplevel's surface pixels: Xwayland turns a pointer on
           either surface into X's root position by the window's own. */
        x->xpopup = 1;
        x->parent = parent;
        x->px = w->x - parent->xwin->x;
        x->py = w->y - parent->xwin->y;
        if (s->wire.window) announce_popup(x);
        if (x->id == 0)
            logf_("X: override-redirect window 0x%x is not shown: its window %u is not", (unsigned)w->window,
                  parent->id);
    } else {
        /* X programs leave their frame to the window manager, the desktop,
           unless _MOTIF_WM_HINTS says no decorations (they draw their own);
           an override-redirect window manages itself and has none. */
        x->decor_mode = w->undecorated || w->override_redirect
                            ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                            : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
        memcpy(x->title, w->title, sizeof(x->title));
        memcpy(x->appid, w->appid, sizeof(x->appid));
        /* Its hints as an xdg toplevel's before its first commit: said
           with `WINDOW new` (announce_hints). */
        x->parent = x_transient_parent(s, w);
        x->min_w = w->min_w; x->min_h = w->min_h;
        x->max_w = w->max_w; x->max_h = w->max_h;
        x->fullscreen = (w->state & BC_XS_FULLSCREEN) != 0;
        if (w->override_redirect && w->or_fullscreen)
            x->fullscreen = 1;
        x->maximize = (w->state & BC_XS_MAXIMIZED) == BC_XS_MAXIMIZED;
        /* A focus it asked for before it was shown: with its WINDOW new. */
        x->ask_reason = w->ask;
        w->ask = NULL;
        if (s->wire.window) {
            struct bc_xwin *o;
            announce_toplevel(x);
            logf_("window %u: X window 0x%x %dx%d, its client's pid %u (0 unknown)", x->id,
                  (unsigned)w->window, w->width, w->height, w->pid);
            /* Its transients shown before it name it now. */
            wl_list_for_each(o, &s->x.windows, link)
                if (o->transient_for == w->window && o->pic && !o->pic->xpopup && o->pic->parent == NULL)
                    window_set_parent(o->pic, x);
            /* X stacked it on top; the window Blit's pointer rests on goes
               back above it (x_raise), so a press without a move lands. */
            x_pointer_over(s, s->ptr_focus);
        } else {
            logf_("X window 0x%x \"%s\" is not shown: the peer has no window=1", (unsigned)w->window,
                  w->title);
        }
    }
    if (held) {
        int sent = picture_frame(x, sf, held);
        if (sent != BC_SENT_HELD) wl_buffer_send_release(held);
    }
    /* Sized by the desktop before? Not this picture: a new id waits for
       the desktop's size. */
}

/* The window's picture gone, `WINDOW gone`: and with a toplevel's, its
   popups' (an X menu shows only with its window). The surface stays
   matched; its buffers go back to Xwayland unshown. */
static void x_unshow(struct bc_server *s, struct bc_xwin *w)
{
    struct bc_xdg *x = w->pic, *other, *next;
    if (x == NULL) return;
    x_measure_say(w, x);
    if (s->x.focus == w->window) x_activate(s, NULL);
    wl_list_for_each_safe(other, next, &s->windows, link)
        if (other->xpopup && other->parent == x && other->xwin) x_unshow(s, other->xwin);
    window_gone(x);
    if (x->surface) x->surface->xdg = NULL;
    wl_list_for_each(other, &s->windows, link)
        if (other->parent == x) other->parent = NULL;
    wl_list_remove(&x->link);
    free(x);
    w->pic = NULL;
}

/* The window's picture gone (unmapped, destroyed, its surface gone, or
   Xwayland gone), and the surface's match ended. */
static void x_unmatch(struct bc_server *s, struct bc_xwin *w)
{
    x_unshow(s, w);
    w->surface = NULL;
    w->serial = 0;
}

/* The desktop's `WINDOW close` for an X popup: the person went elsewhere.
   X has no popup_done, and an override-redirect window is its program's,
   not the window manager's, to unmap: an X menu closes itself, on the
   click its grab gets (a press anywhere in its program's windows reaches
   it through Xwayland) or when its window loses X's focus (the desktop's
   `WINDOW size` without `activated`). */
static void x_popup_close(struct bc_xdg *x)
{
    logf_("popup %u: WINDOW close for an X menu: it closes itself, on its grab's click or when its "
          "window is deactivated", x->id);
}

/* An Xwayland surface destroyed: its window's picture goes with it. */
static void x_surface_gone(struct bc_surface *sf)
{
    struct bc_server *s = sf->server;
    struct bc_xwin *w;
    if (sf->role != BC_ROLE_XWAYLAND) return;
    wl_list_for_each(w, &s->x.windows, link)
        if (w->surface == sf) x_unmatch(s, w);
    if (sf->xwl) wl_resource_set_user_data(sf->xwl, NULL);
    sf->xwl = NULL;
    x_set_held(sf, NULL);
    wl_list_remove(&sf->xwl_link);
    wl_list_init(&sf->xwl_link);
}

/* A surface's serial applied at its commit: matched to the window that
   has the same serial, when its WL_SURFACE_SERIAL came first. */
static void x_surface_committed(struct bc_surface *sf)
{
    struct bc_server *s = sf->server;
    struct bc_xwin *w;
    sf->xwl_serial = sf->xwl_pending;
    sf->xwl_pending = 0;
    wl_list_for_each(w, &s->x.windows, link)
        if (w->serial == sf->xwl_serial && w->surface == NULL) {
            x_match(s, w, sf);
            return;
        }
}

/* WL_SURFACE_SERIAL on a window: matched to the surface whose committed
   serial it is, when that commit came first. */
static void x_serial_message(struct bc_server *s, xcb_client_message_event_t *ev)
{
    struct bc_xwin *w = x_window(s, ev->window);
    struct bc_surface *sf;
    uint64_t serial = (uint64_t)ev->data.data32[1] << 32 | ev->data.data32[0];
    if (w == NULL) {
        logf_("X: WL_SURFACE_SERIAL for 0x%x, no window of the root", (unsigned)ev->window);
        return;
    }
    if (w->surface) {
        logf_("X: a second WL_SURFACE_SERIAL for window 0x%x while it is matched", (unsigned)w->window);
        return;
    }
    w->serial = serial;
    wl_list_for_each(sf, &s->x.surfaces, xwl_link)
        if (sf->xwl_serial == serial && !sf->xwl_matched) {
            x_match(s, w, sf);
            return;
        }
}

static void xdnd_gone(struct bc_server *s, xcb_window_t window);

static void x_window_free(struct bc_server *s, struct bc_xwin *w)
{
    xdnd_gone(s, w->window);
    x_unmatch(s, w);
    if (s->x.focus == w->window) s->x.focus = XCB_WINDOW_NONE;
    wl_list_remove(&w->link);
    free(w);
}

/* ---- X selections (ADR 0228 phase 2, milestone D) ----

   CLIPBOARD and PRIMARY are the clipboard's two selections (ADR 0229) for
   X programs: X is one more owner and one more reader of the same two
   selections, beside a Wayland program's source and the desktop's offer,
   on the same CLIP lines. Nothing is kept: the bytes pass through, a chunk
   at a time, from the owner's pipe or property to the reader's.

   - An X program takes a selection (XFixes' SelectionNotify, selected on
     a window of the window manager's): honoured while an X window has X's
     focus -- X, as a whole, is the program with the keyboard, as only the
     Wayland program with the keyboard may set a selection. Not the one
     X client with the focus: X programs copy and paste through other
     connections (xclip run in an xterm, Wine's clipboard thread), and X
     keeps no X client from another anyway. With no X window focused it
     is logged once and left to X: the clipboard stays what it was for
     everyone else until it next changes, when the window manager takes
     X's selection back. (Taking it back at once would loop with an X clipboard keeper
     that takes the selection whenever it is lost.) Honoured, its TARGETS
     are asked -- ConvertSelection at its own selection time, into a
     window of the window manager's -- and it becomes the selection's
     source, an X source (bc_source.x): its best text target
     (UTF8_STRING, text/plain;charset=utf-8, STRING, TEXT, text/plain, in
     that order) as the five text aliases, x-kde-passwordManagerHint as
     itself, and every MIME target (a '/' in its name) as itself. Only the
     newest ownership's answer counts: XFixes' next event makes an older
     one's dropped. An X program's selection ending (no owner, its window
     destroyed, its client gone) ends the source (`CLIP clear`), as does
     another X program's ownership that is not honoured.
   - Reading an X source (the desktop's `CLIP read`, a Wayland program's
     paste) converts its target, at the owner's selection time, into a
     window of the window manager's and streams the property into the
     reader's pipe: a STRING reply (Latin-1) made UTF-8, as every text
     alias here is; INCR a chunk at a time, the next asked for (the
     property deleted) only when the reader has taken the last.
   - Any other owner (a Wayland program's source, the desktop's offer):
     the window manager owns X's selection on a window of its own, again
     at every change, and gives it up (at its own selection time, from
     XFixes) when the selection is nobody's. A SelectionRequest while an
     X window has X's focus is answered: TARGETS; TIMESTAMP; the text
     targets UTF8_STRING, text/plain;charset=utf-8, TEXT (as UTF8_STRING)
     and STRING (Latin-1, '?' for what it has not); the secret hint; a
     Wayland source's other types. The data is read from the owner through
     a pipe by clip_read, as a Wayland program's paste is; from 64 KiB on
     it goes INCR in 64 KiB chunks, each after the requestor deleted the
     last. Anything else -- another client, MULTIPLE, a type nobody
     offers, any request while no X window has the focus -- is answered
     with property None.
   - Every transfer ends when it makes no progress for BC_XSEL_IDLE_MS: an
     answer not yet given is property None; during an INCR, a stalled
     owner's is ended with what came and a zero-length chunk (the paste
     is short) and a requestor that stopped deleting is let go. A reader that stops taking
     an X owner's INCR is let go, and the owner's further chunks taken and
     dropped so it finishes. A transfer outlives a change of the
     selection: it is the old owner's to finish, as a Wayland source's
     pipe is.
   - The window manager's own ownership (XFixes naming its window) is never
     an X source, and a request from its own windows is answered None.
   - Xwayland gone: every transfer dropped, an X source ended (`CLIP
     clear`); the next window manager takes the selections again for their
     owners. */

#define BC_XSEL_CHUNK 65536u
#define BC_XSEL_IDLE_MS 3000

enum { BC_XFER_TARGETS, BC_XFER_IN, BC_XFER_OUT };

/* One transfer: an X owner's TARGETS (TARGETS) or data (IN) into a window
   of ours, or a selection's data to an X requestor (OUT). */
struct bc_xfer {
    struct wl_list link;              /* bc_x.xfers */
    struct bc_server *server;
    int kind;                         /* BC_XFER_* */
    int k;                            /* 0 CLIPBOARD, 1 PRIMARY */
    uint32_t serial;                  /* its own, never 0 */
    int fd;                           /* IN: the reader's pipe; OUT: the owner's; -1 none */
    struct wl_event_source *fd_source, *timer;
    unsigned char *buf;               /* the bytes on their way, buf[off..len) */
    size_t len, off, cap;
    int incr, eof;
    int latin1;                       /* IN: a STRING reply, made UTF-8; OUT: STRING asked, made Latin-1 */
    uint32_t cp;                      /* OUT, STRING: a UTF-8 character split between reads */
    int need;
    /* TARGETS and IN: our window the owner writes into, the owner and its time */
    xcb_window_t window, owner;
    xcb_timestamp_t time;
    int draining;                     /* IN: the reader went; the owner's chunks are dropped */
    /* OUT: the request, the property and type it is answered in */
    xcb_selection_request_event_t req;
    xcb_atom_t property, type;
    int notified, waiting;            /* SelectionNotify sent; a chunk waits for the requestor's delete */
    int drop;                         /* OUT: XdndSelection's, the desktop's drop (not selection k's) */
};

static int x_sel_index(struct bc_server *s, xcb_atom_t atom)
{
    if (atom == XCB_ATOM_NONE) return -1;
    if (atom == s->x.atoms[BC_ATOM_CLIPBOARD]) return 0;
    if (atom == XCB_ATOM_PRIMARY) return 1;
    return -1;
}

/* k: 0 CLIPBOARD, 1 PRIMARY, and 2 XdndSelection -- an X program's drag
   out, read as its selection (only by OUT/IN transfers; never s->sel[2]). */
static xcb_atom_t x_sel_atom(struct bc_server *s, int k)
{
    return k == 2 ? s->x.atoms[BC_ATOM_XDND_SELECTION] : k ? XCB_ATOM_PRIMARY : s->x.atoms[BC_ATOM_CLIPBOARD];
}

static const char *x_sel_name(int k)
{
    return k == 2 ? "XdndSelection" : k ? "PRIMARY" : "CLIPBOARD";
}

/* The X client of a window: its id without the resource bits (the X
   server gives every client the same mask). */
static uint32_t x_client_of(struct bc_server *s, xcb_window_t window)
{
    return window & ~xcb_get_setup(s->x.conn)->resource_id_mask;
}

/* Whether X has the keyboard: an X window has X's focus (x_activate). */
static int x_has_keyboard(struct bc_server *s)
{
    return s->x.focus != XCB_WINDOW_NONE;
}

static int x_own_window(struct bc_server *s, xcb_window_t window)
{
    return x_client_of(s, window) == xcb_get_setup(s->x.conn)->resource_id_base;
}

/* Whether the window manager is to own X's selection k: the selection is
   a Wayland program's or the desktop's. */
static int x_should_own(struct bc_server *s, int k)
{
    const struct bc_selection *sel = &s->sel[k];
    return sel->source ? !sel->source->x : sel->desk_seq != 0;
}

static void x_sel_claim(struct bc_server *s, int k)
{
    xcb_set_selection_owner(s->x.conn, s->x.sel_window, x_sel_atom(s, k), XCB_CURRENT_TIME);
    ++s->x.xsel[k].claims;
    xcb_flush(s->x.conn);
}

/* Given up at the time it was taken, so a newer owner is never undone. */
static void x_sel_release(struct bc_server *s, int k)
{
    if (s->x.xsel[k].owner != s->x.sel_window) return;
    xcb_set_selection_owner(s->x.conn, XCB_WINDOW_NONE, x_sel_atom(s, k), s->x.xsel[k].owner_time);
    xcb_flush(s->x.conn);
}

/* Selection k changed (clip_changed): the window manager owns X's for a
   Wayland program or the desktop -- taken again, so X's programs and
   clipboard keepers see the change -- and gives it up when it is
   nobody's. An X source is its program's own. */
static void x_selection_follow(struct bc_server *s, int k)
{
    if (s->x.conn == NULL || s->x.sel_window == XCB_WINDOW_NONE) return;
    if (x_should_own(s, k)) x_sel_claim(s, k);
    else if (s->x.xsel[k].claims == 0) x_sel_release(s, k);
}

/* ---- transfers ---- */

static int xfer_deadline(void *data);

static struct bc_xfer *xfer_new(struct bc_server *s, int kind, int k)
{
    struct bc_xfer *t = calloc(1, sizeof(*t));
    if (t == NULL) return NULL;
    t->server = s;
    t->kind = kind;
    t->k = k;
    t->fd = -1;
    if (++s->x.xfer_serial == 0) ++s->x.xfer_serial;
    t->serial = s->x.xfer_serial;
    t->timer = wl_event_loop_add_timer(s->loop, xfer_deadline, t);
    if (t->timer == NULL) {
        free(t);
        return NULL;
    }
    wl_event_source_timer_update(t->timer, BC_XSEL_IDLE_MS);
    wl_list_insert(&s->x.xfers, &t->link);
    return t;
}

static void xfer_free(struct bc_xfer *t)
{
    struct bc_server *s = t->server;
    if (t->timer) wl_event_source_remove(t->timer);
    if (t->fd_source) wl_event_source_remove(t->fd_source);
    if (t->fd >= 0) close(t->fd);
    if (t->window && s->x.conn) {
        xcb_destroy_window(s->x.conn, t->window);
        xcb_flush(s->x.conn);
    }
    wl_list_remove(&t->link);
    free(t->buf);
    free(t);
}

/* Progress: the deadline moves on. */
static void xfer_moved(struct bc_xfer *t)
{
    wl_event_source_timer_update(t->timer, BC_XSEL_IDLE_MS);
}

/* Room for `more` bytes after buf[len]. */
static int xfer_room(struct bc_xfer *t, size_t more)
{
    size_t cap;
    unsigned char *b;
    if (t->off == t->len) t->off = t->len = 0;
    if (t->len + more <= t->cap) return 0;
    if (t->off) {
        memmove(t->buf, t->buf + t->off, t->len - t->off);
        t->len -= t->off;
        t->off = 0;
        if (t->len + more <= t->cap) return 0;
    }
    for (cap = t->cap ? t->cap : 4096; cap < t->len + more; cap *= 2) {}
    b = realloc(t->buf, cap);
    if (b == NULL) return -1;
    t->buf = b;
    t->cap = cap;
    return 0;
}

/* Bytes on their way: as they are, Latin-1 made UTF-8 (IN), or UTF-8 made
   Latin-1 (OUT; '?' for a character Latin-1 has not, or a broken one). */
static int xfer_take(struct bc_xfer *t, const unsigned char *in, size_t n)
{
    size_t i;
    if (!t->latin1) {
        if (xfer_room(t, n) != 0) return -1;
        memcpy(t->buf + t->len, in, n);
        t->len += n;
        return 0;
    }
    if (xfer_room(t, 2 * n + 1) != 0) return -1;
    for (i = 0; i < n; ++i) {
        unsigned c = in[i];
        if (t->kind == BC_XFER_IN) {
            if (c < 0x80) {
                t->buf[t->len++] = (unsigned char)c;
            } else {
                t->buf[t->len++] = (unsigned char)(0xc0 | c >> 6);
                t->buf[t->len++] = (unsigned char)(0x80 | (c & 0x3f));
            }
            continue;
        }
        if (t->need && (c & 0xc0) == 0x80) {
            t->cp = t->cp << 6 | (c & 0x3f);
            if (--t->need == 0) t->buf[t->len++] = t->cp <= 0xff ? (unsigned char)t->cp : '?';
            continue;
        }
        if (t->need) {
            t->buf[t->len++] = '?';
            t->need = 0;
        }
        if (c < 0x80) {
            t->buf[t->len++] = (unsigned char)c;
        } else if ((c & 0xe0) == 0xc0) {
            t->cp = c & 0x1f;
            t->need = 1;
        } else if ((c & 0xf0) == 0xe0) {
            t->cp = c & 0x0f;
            t->need = 2;
        } else if ((c & 0xf8) == 0xf0) {
            t->cp = c & 0x07;
            t->need = 3;
        } else {
            t->buf[t->len++] = '?';
        }
    }
    return 0;
}

/* SelectionNotify to the requestor; property None refuses. */
static void x_sel_notify(struct bc_server *s, const xcb_selection_request_event_t *req, xcb_atom_t property)
{
    /* SendEvent takes 32 bytes; the event is 24. */
    union {
        xcb_selection_notify_event_t ev;
        char bytes[32];
    } u;
    memset(&u, 0, sizeof(u));
    u.ev.response_type = XCB_SELECTION_NOTIFY;
    u.ev.time = req->time;
    u.ev.requestor = req->requestor;
    u.ev.selection = req->selection;
    u.ev.target = req->target;
    u.ev.property = property;
    xcb_send_event(s->x.conn, 0, req->requestor, XCB_EVENT_MASK_NO_EVENT, u.bytes);
    xcb_flush(s->x.conn);
}

/* ---- an X program's selection: X to everyone ---- */

/* An X owner's selection k asked for: `target` converted into a window of
   ours, TARGETS (fd -1) or data into the reader's fd, ours from here.
   Returns the transfer's serial, 0 when none was made. */
static uint32_t x_convert(struct bc_server *s, int k, int kind, xcb_atom_t target, xcb_window_t owner,
                      xcb_timestamp_t time, int fd)
{
    struct bc_xfer *t = xfer_new(s, kind, k);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    if (t == NULL) {
        if (fd >= 0) close(fd);
        return 0;
    }
    t->fd = fd;
    t->owner = owner;
    t->time = time;
    /* A child of the window manager's own window: no CreateNotify on the
       root, so never taken for a program's window. */
    t->window = xcb_generate_id(s->x.conn);
    xcb_create_window(s->x.conn, XCB_COPY_FROM_PARENT, t->window, s->x.wm_window, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);
    xcb_convert_selection(s->x.conn, t->window, x_sel_atom(s, k), target, s->x.atoms[BC_ATOM_BLIT_SELECTION],
                          time);
    xcb_flush(s->x.conn);
    return t->serial;
}

/* source_send for an X source: its type's target, into a copy of fd. */
static void x_source_send(struct bc_source *src, const char *type, int fd)
{
    struct bc_server *s = src->server;
    int i, copy;
    if (s->x.conn == NULL) return;
    for (i = 0; i < src->ntypes; ++i)
        if (strcmp(src->types[i], type) == 0) break;
    if (i == src->ntypes || src->xtargets[i] == XCB_ATOM_NONE) return;
    copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return;
    fcntl(copy, F_SETFL, fcntl(copy, F_GETFL) | O_NONBLOCK);
    x_convert(s, src->primary, BC_XFER_IN, src->xtargets[i], src->xowner, src->xtime, copy);
}

static void x_source_add(struct bc_source *src, const char *type, xcb_atom_t target)
{
    if (src->ntypes >= BC_CLIP_TYPES || strlen(type) > BC_CLIP_TYPE_BYTES || source_has(src, type)) return;
    if ((src->types[src->ntypes] = strdup(type)) == NULL) return;
    src->xtargets[src->ntypes++] = target;
}

#define BC_XSEL_TARGETS 64

/* An X source from its owner's TARGETS: the best text target as the text
   aliases, the secret hint, the MIME targets. */
static struct bc_source *x_source_new(struct bc_server *s, int k, xcb_window_t owner, xcb_timestamp_t time,
                                      const xcb_atom_t *targets, int n)
{
    static const char *const text_rank[] = {
        "UTF8_STRING", "text/plain;charset=utf-8", "STRING", "TEXT", "text/plain",
    };
    xcb_get_atom_name_cookie_t cookies[BC_XSEL_TARGETS];
    char names[BC_XSEL_TARGETS][BC_CLIP_TYPE_BYTES + 1];
    struct bc_source *src = calloc(1, sizeof(*src));
    xcb_atom_t text = XCB_ATOM_NONE, secret = XCB_ATOM_NONE;
    size_t rank = sizeof(text_rank) / sizeof(text_rank[0]), r;
    int i;
    if (src == NULL) return NULL;
    src->server = s;
    src->primary = k;
    src->x = 1;
    src->xowner = owner;
    src->xtime = time;
    if (n > BC_XSEL_TARGETS) n = BC_XSEL_TARGETS;
    for (i = 0; i < n; ++i) cookies[i] = xcb_get_atom_name(s->x.conn, targets[i]);
    for (i = 0; i < n; ++i) {
        xcb_get_atom_name_reply_t *reply = xcb_get_atom_name_reply(s->x.conn, cookies[i], NULL);
        int len = reply ? xcb_get_atom_name_name_length(reply) : 0;
        names[i][0] = '\0';
        if (reply && len > 0 && len <= BC_CLIP_TYPE_BYTES) {
            memcpy(names[i], xcb_get_atom_name_name(reply), (size_t)len);
            names[i][len] = '\0';
        }
        free(reply);
        for (r = 0; r < rank; ++r)
            if (strcmp(names[i], text_rank[r]) == 0) {
                rank = r;
                text = targets[i];
            }
        if (strcmp(names[i], BC_SECRET_TYPE) == 0) secret = targets[i];
    }
    if (text != XCB_ATOM_NONE)
        for (r = 0; r < sizeof(bc_text_types) / sizeof(bc_text_types[0]); ++r)
            x_source_add(src, bc_text_types[r], text);
    if (secret != XCB_ATOM_NONE) x_source_add(src, BC_SECRET_TYPE, secret);
    for (i = 0; i < n; ++i)
        if (strchr(names[i], '/') && !is_text_type(names[i])) x_source_add(src, names[i], targets[i]);
    return src;
}

/* TARGETS answered (reply NULL: refused, or none in time): the source of
   the newest honoured ownership, or nothing for an older one -- told by
   the transfer, not by owner and time, which two quick ownerships of one
   window can share. */
static void x_targets_answered(struct bc_server *s, struct bc_xfer *t, xcb_get_property_reply_t *reply)
{
    struct bc_xsel *x = &s->x.xsel[t->k];
    struct bc_source *src;
    int n = 0;
    if (x->asked != t->serial) return;
    x->asked = 0;
    if (reply && reply->type == XCB_ATOM_ATOM && reply->format == 32)
        n = xcb_get_property_value_length(reply) / 4;
    src = x_source_new(s, t->k, t->owner, t->time, n ? xcb_get_property_value(reply) : NULL, n);
    if (src == NULL) return;
    logf_("X: %s is 0x%x's (%d types%s)", x_sel_name(t->k), (unsigned)t->owner, src->ntypes,
          source_has(src, BC_SECRET_TYPE) ? ", secret" : "");
    clip_set_source(s, t->k, src);
}

static int in_writable(int fd, uint32_t mask, void *data);

/* The reader went or stalled: its pipe closed, what it has not taken
   dropped. */
static void in_drop_reader(struct bc_xfer *t)
{
    if (t->fd_source) wl_event_source_remove(t->fd_source);
    t->fd_source = NULL;
    if (t->fd >= 0) close(t->fd);
    t->fd = -1;
    t->draining = 1;
    t->off = t->len = 0;
}

/* The owner's bytes into the reader's pipe; when it has them all, the next
   chunk is asked for (INCR) or the read is over. */
static void in_write(struct bc_xfer *t)
{
    struct bc_server *s = t->server;
    while (t->fd >= 0 && t->off < t->len) {
        ssize_t n = write(t->fd, t->buf + t->off, t->len - t->off);
        if (n > 0) {
            t->off += (size_t)n;
            xfer_moved(t);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (t->fd_source == NULL)
                t->fd_source = wl_event_loop_add_fd(s->loop, t->fd, WL_EVENT_WRITABLE, in_writable, t);
            if (t->fd_source) return;
        }
        /* The reader closed its end. */
        in_drop_reader(t);
    }
    t->off = t->len = 0;
    if (t->fd_source) wl_event_source_remove(t->fd_source);
    t->fd_source = NULL;
    if (!t->incr) {
        xfer_free(t);
        return;
    }
    xcb_delete_property(s->x.conn, t->window, s->x.atoms[BC_ATOM_BLIT_SELECTION]);
    xcb_flush(s->x.conn);
}

static int in_writable(int fd, uint32_t mask, void *data)
{
    (void)fd; (void)mask;
    in_write(data);
    return 0;
}

/* The owner's property, taken (dropped while draining); left in place
   until the reader has it. Its length, or -1. */
static int in_take(struct bc_xfer *t, xcb_get_property_reply_t *reply)
{
    int n = xcb_get_property_value_length(reply);
    t->latin1 = reply->type == XCB_ATOM_STRING;
    if (t->draining || n <= 0) return n;
    return xfer_take(t, xcb_get_property_value(reply), (size_t)n) == 0 ? n : -1;
}

static xcb_get_property_reply_t *in_property(struct bc_server *s, struct bc_xfer *t)
{
    return xcb_get_property_reply(s->x.conn,
                                  xcb_get_property(s->x.conn, 0, t->window, s->x.atoms[BC_ATOM_BLIT_SELECTION],
                                                   XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1fffffff),
                                  NULL);
}

/* The owner's answer to our ConvertSelection. */
static void x_selection_notify(struct bc_server *s, xcb_selection_notify_event_t *ev)
{
    struct bc_xfer *t, *found = NULL;
    xcb_get_property_reply_t *reply;
    wl_list_for_each(t, &s->x.xfers, link)
        if (t->kind != BC_XFER_OUT && t->window == ev->requestor) found = t;
    if ((t = found) == NULL) return;
    reply = ev->property == XCB_ATOM_NONE ? NULL : in_property(s, t);
    if (t->kind == BC_XFER_TARGETS) {
        x_targets_answered(s, t, reply);
        free(reply);
        xfer_free(t);
        return;
    }
    if (reply == NULL) {
        xfer_free(t);  /* refused: the reader's pipe closes empty */
        return;
    }
    xfer_moved(t);
    if (reply->type == s->x.atoms[BC_ATOM_INCR]) {
        free(reply);
        t->incr = 1;
        xcb_delete_property(s->x.conn, t->window, s->x.atoms[BC_ATOM_BLIT_SELECTION]);
        xcb_flush(s->x.conn);
        return;
    }
    if (in_take(t, reply) < 0) {
        free(reply);
        xfer_free(t);
        return;
    }
    free(reply);
    in_write(t);
}

/* INCR: the owner's next chunk; a zero-length one is the end. */
static void in_chunk(struct bc_server *s, struct bc_xfer *t)
{
    xcb_get_property_reply_t *reply = in_property(s, t);
    int n;
    if (reply == NULL) {
        xfer_free(t);
        return;
    }
    xfer_moved(t);
    n = in_take(t, reply);
    free(reply);
    if (n <= 0) {
        xfer_free(t);
        return;
    }
    in_write(t);
}

/* ---- everyone's selection to X ---- */

/* TARGETS: what selection k's owner has, as X targets. */
static void x_send_targets(struct bc_server *s, int k, const xcb_selection_request_event_t *req,
                           xcb_atom_t property)
{
    const struct bc_selection *sel = &s->sel[k];
    const xcb_atom_t *atoms = s->x.atoms;
    xcb_atom_t list[8 + BC_CLIP_TYPES];
    xcb_intern_atom_cookie_t cookies[BC_CLIP_TYPES];
    int n = 0, other = 0, i;
    int text = sel->source ? source_text_type(sel->source) != NULL : sel->desk_text;
    int secret = sel->source ? source_has(sel->source, BC_SECRET_TYPE) : sel->desk_secret;
    list[n++] = atoms[BC_ATOM_TARGETS];
    list[n++] = atoms[BC_ATOM_TIMESTAMP];
    if (text) {
        list[n++] = atoms[BC_ATOM_UTF8_STRING];
        list[n++] = atoms[BC_ATOM_TEXT_UTF8];
        list[n++] = XCB_ATOM_STRING;
        list[n++] = atoms[BC_ATOM_TEXT];
    }
    if (secret) list[n++] = atoms[BC_ATOM_SECRET];
    if (sel->source)
        for (i = 0; i < sel->source->ntypes; ++i) {
            const char *type = sel->source->types[i];
            if (is_text_type(type) || strcmp(type, BC_SECRET_TYPE) == 0) continue;
            cookies[other++] = xcb_intern_atom(s->x.conn, 0, (uint16_t)strlen(type), type);
        }
    for (i = 0; i < other; ++i) {
        xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(s->x.conn, cookies[i], NULL);
        if (reply && reply->atom != XCB_ATOM_NONE) list[n++] = reply->atom;
        free(reply);
    }
    xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, req->requestor, property, XCB_ATOM_ATOM, 32,
                        (uint32_t)n, list);
}

static int out_readable(int fd, uint32_t mask, void *data);

/* An OUT transfer moved on: the answer, INCR's start, its next chunk, its
   end; the owner's pipe read only while less than a chunk waits. */
static void out_progress(struct bc_xfer *t)
{
    struct bc_server *s = t->server;
    xcb_connection_t *c = s->x.conn;
    size_t pending = t->len - t->off;
    if (!t->incr) {
        if (pending >= BC_XSEL_CHUNK) {
            uint32_t size = (uint32_t)pending, mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
            /* The requestor's deletes, seen: the root and a program's
               top-level have PropertyChange in the window manager's mask
               already (which must not be replaced); any other window is
               selected for it. */
            if (t->req.requestor != s->x.screen->root && x_window(s, t->req.requestor) == NULL)
                xcb_change_window_attributes(c, t->req.requestor, XCB_CW_EVENT_MASK, &mask);
            xcb_change_property(c, XCB_PROP_MODE_REPLACE, t->req.requestor, t->property,
                                s->x.atoms[BC_ATOM_INCR], 32, 1, &size);
            x_sel_notify(s, &t->req, t->property);
            t->notified = t->incr = t->waiting = 1;
        } else if (t->eof) {
            xcb_change_property(c, XCB_PROP_MODE_REPLACE, t->req.requestor, t->property, t->type, 8,
                                (uint32_t)pending, t->buf ? t->buf + t->off : NULL);
            x_sel_notify(s, &t->req, t->property);
            xfer_free(t);
            return;
        }
    } else if (!t->waiting) {
        if (pending >= BC_XSEL_CHUNK || (t->eof && pending)) {
            size_t n = pending < BC_XSEL_CHUNK ? pending : BC_XSEL_CHUNK;
            xcb_change_property(c, XCB_PROP_MODE_REPLACE, t->req.requestor, t->property, t->type, 8,
                                (uint32_t)n, t->buf + t->off);
            t->off += n;
            t->waiting = 1;
        } else if (t->eof) {
            /* INCR's end: a zero-length chunk. */
            xcb_change_property(c, XCB_PROP_MODE_REPLACE, t->req.requestor, t->property, t->type, 8, 0, NULL);
            xcb_flush(c);
            xfer_free(t);
            return;
        }
    }
    if (t->fd_source)
        wl_event_source_fd_update(t->fd_source, t->len - t->off < BC_XSEL_CHUNK ? WL_EVENT_READABLE : 0);
    xcb_flush(c);
}

/* The owner's pipe: read until a chunk waits or it ends. */
static int out_readable(int fd, uint32_t mask, void *data)
{
    struct bc_xfer *t = data;
    unsigned char chunk[16384];
    (void)mask;
    while (t->len - t->off < BC_XSEL_CHUNK) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n > 0) {
            if (xfer_take(t, chunk, (size_t)n) != 0) {
                if (!t->notified) x_sel_notify(t->server, &t->req, XCB_ATOM_NONE);
                xfer_free(t);
                return 0;
            }
            xfer_moved(t);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        /* The owner closed its end (or failed): the end. */
        if (t->latin1 && t->need && xfer_room(t, 1) == 0) t->buf[t->len++] = '?';
        t->need = 0;
        t->eof = 1;
        wl_event_source_remove(t->fd_source);
        t->fd_source = NULL;
        close(t->fd);
        t->fd = -1;
        break;
    }
    out_progress(t);
    return 0;
}

/* A request for selection k's data: its owner asked through a pipe, as a
   Wayland program's paste is. Returns -1 when nobody was asked. */
static int x_out_begin(struct bc_server *s, int k, int drop, const xcb_selection_request_event_t *req,
                       xcb_atom_t property, xcb_atom_t type, int latin1, const char *want);

static int x_out_start(struct bc_server *s, int k, const xcb_selection_request_event_t *req, xcb_atom_t property)
{
    const struct bc_selection *sel = &s->sel[k];
    const xcb_atom_t *atoms = s->x.atoms;
    xcb_atom_t target = req->target, type = target;
    char name[BC_CLIP_TYPE_BYTES + 1];
    const char *want = NULL;
    int latin1 = 0;
    if (target == atoms[BC_ATOM_UTF8_STRING] || target == atoms[BC_ATOM_TEXT_UTF8] ||
        target == atoms[BC_ATOM_TEXT] || target == XCB_ATOM_STRING) {
        want = sel->source ? source_text_type(sel->source) : sel->desk_text ? BC_TEXT_TYPE : NULL;
        if (target == atoms[BC_ATOM_TEXT]) type = atoms[BC_ATOM_UTF8_STRING];
        latin1 = target == XCB_ATOM_STRING;
    } else {
        xcb_get_atom_name_reply_t *reply =
            xcb_get_atom_name_reply(s->x.conn, xcb_get_atom_name(s->x.conn, target), NULL);
        int len = reply ? xcb_get_atom_name_name_length(reply) : 0;
        if (reply && len > 0 && len <= BC_CLIP_TYPE_BYTES) {
            memcpy(name, xcb_get_atom_name_name(reply), (size_t)len);
            name[len] = '\0';
            want = name;
        }
        free(reply);
    }
    return x_out_begin(s, k, 0, req, property, type, latin1, want);
}

/* An OUT transfer of `want`, asked of selection k's owner -- or, `drop`,
   of the desktop's drop (`CLIP read <seq> <want>`) -- into the requestor's
   property as `type`. Returns -1 when nobody was asked. */
static int x_out_begin(struct bc_server *s, int k, int drop, const xcb_selection_request_event_t *req,
                       xcb_atom_t property, xcb_atom_t type, int latin1, const char *want)
{
    struct bc_xfer *t, *next;
    int p[2];
    if (want == NULL || pipe2(p, O_CLOEXEC) != 0) return -1;
    if (drop && s->drop.out) {
        if (!(s->dragout.n == s->drop.seq && s->dragout.src && source_has(s->dragout.src, want))) {
            close(p[0]);
            close(p[1]);
            return -1;
        }
        source_send(s->dragout.src, want, p[1]);
        s->drop.received = 1;
    } else if (drop) {
        if (bc_wire_line_fd(&s->wire, p[1], "CLIP read %u %s", s->drop.seq, want) != 0) {
            logf_("drop %u: its reading not asked: %s", s->drop.seq, s->wire.last_error);
            close(p[0]);
            close(p[1]);
            return -1;
        }
        s->drop.received = 1;
    } else if (clip_read(s, k, want, p[1]) != 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    close(p[1]);
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    /* A requestor reads its newest answer: an older one into the same
       property is over (wlroots: "the requestor only reads the latest"). */
    wl_list_for_each_safe(t, next, &s->x.xfers, link)
        if (t->kind == BC_XFER_OUT && t->req.requestor == req->requestor && t->property == property) {
            if (!t->notified) x_sel_notify(s, &t->req, XCB_ATOM_NONE);
            xfer_free(t);
        }
    t = xfer_new(s, BC_XFER_OUT, k);
    if (t == NULL) {
        close(p[0]);
        return -1;
    }
    t->req = *req;
    t->property = property;
    t->type = type;
    t->latin1 = latin1;
    t->drop = drop;
    t->fd = p[0];
    t->fd_source = wl_event_loop_add_fd(s->loop, p[0], WL_EVENT_READABLE, out_readable, t);
    if (t->fd_source == NULL) {
        xfer_free(t);
        return -1;
    }
    return 0;
}

/* ---- files dropped onto an X program's window (XDND, 0.3.117) ----

   The desktop's `CLIP drop` on an X program's window: the compositor is the
   drag's source, by the XDND protocol (version 3 to 5), from a window of
   its own (bc_x.dnd_window), as a Wayland drop's is its data offer.
   - The window must say it takes drops: XdndAware on its top-level (its
     version; 3 at least), its messages to its XdndProxy when that window
     names itself. None: refused at once, said.
   - The drop's server time first (a property changed on our window, its
     PropertyNotify's time): XdndSelection owned at it, then XdndEnter (the
     types, XdndTypeList too) and XdndPosition at the drop point in root
     coordinates, with XdndActionCopy. Another position only after its
     XdndStatus came back, every 150 ms until it accepts; not within 1 s:
     XdndLeave, refused.
   - Accepted: XdndDrop at the drop's time. Its ConvertSelection of
     XdndSelection is answered from the desktop -- `CLIP read <seq> <type>`
     into an OUT transfer, as an X paste of the desktop's selection is (INCR,
     the idle timeout): its MIME type by name, and the text aliases
     (UTF8_STRING, TEXT, STRING Latin-1, text/plain) from
     text/plain;charset=utf-8.
   - XdndFinished: taken when it read the drop (and, at version 5, says it
     accepted). No finish within 5 s: as a Wayland drop's.
   - The window destroyed, or Xwayland gone, mid-drop: refused. */

#define BC_XDND_VERSION 5

/* One 32-bit value of `window`'s property, 1 when there is one. */
static int x_prop32(struct bc_server *s, xcb_window_t window, xcb_atom_t property, xcb_atom_t type, uint32_t *out)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(
        s->x.conn, xcb_get_property(s->x.conn, 0, window, property, type, 0, 1), NULL);
    int ok = r && r->format == 32 && xcb_get_property_value_length(r) >= 4;
    if (ok) memcpy(out, xcb_get_property_value(r), 4);
    free(r);
    return ok;
}

static void xdnd_send(struct bc_server *s, xcb_atom_t type, uint32_t l1, uint32_t l2, uint32_t l3, uint32_t l4)
{
    union {
        xcb_client_message_event_t ev;
        char bytes[32];
    } u;
    memset(&u, 0, sizeof(u));
    u.ev.response_type = XCB_CLIENT_MESSAGE;
    u.ev.format = 32;
    u.ev.window = s->drop.xwin;
    u.ev.type = type;
    u.ev.data.data32[0] = s->drop.xrelay ? s->x.xdrag.proxy : s->x.dnd_window;
    u.ev.data.data32[1] = l1;
    u.ev.data.data32[2] = l2;
    u.ev.data.data32[3] = l3;
    u.ev.data.data32[4] = l4;
    xcb_send_event(s->x.conn, 0, s->drop.xto, XCB_EVENT_MASK_NO_EVENT, u.bytes);
    xcb_flush(s->x.conn);
}

static void xdnd_time(struct bc_server *s, xcb_timestamp_t time);

static int xdnd_begin(struct bc_server *s, struct bc_xwin *w)
{
    struct bc_drop *d = &s->drop;
    const xcb_atom_t *atoms = s->x.atoms;
    char types[BC_TEXT_BYTES + 1], *t, *save = NULL;
    uint32_t version, proxy, self;
    if (s->x.conn == NULL || s->x.dnd_window == XCB_WINDOW_NONE) {
        logf_("drop %u on window %u: X is not up", d->seq, d->window);
        return 0;
    }
    if (!x_prop32(s, w->window, atoms[BC_ATOM_XDND_AWARE], XCB_ATOM_ATOM, &version) || version < 3) {
        logf_("drop %u on window %u: X window 0x%x takes no drops (%s)", d->seq, d->window, (unsigned)w->window,
              x_prop32(s, w->window, atoms[BC_ATOM_XDND_AWARE], XCB_ATOM_ATOM, &version) ? "XDND older than 3"
                                                                                       : "no XdndAware");
        return 0;
    }
    d->xwin = d->xto = w->window;
    /* XdndProxy counts when the proxy names itself (the spec's check). */
    if (x_prop32(s, w->window, atoms[BC_ATOM_XDND_PROXY], XCB_ATOM_WINDOW, &proxy) && proxy != 0 &&
        x_prop32(s, proxy, atoms[BC_ATOM_XDND_PROXY], XCB_ATOM_WINDOW, &self) && self == proxy)
        d->xto = proxy;
    d->xversion = version < BC_XDND_VERSION ? version : BC_XDND_VERSION;
    if (d->xrelay) {
        /* The program's own types and time; its XdndTypeList on the drop
           window, which the window is told is the source. */
        int i;
        d->nxtypes = 0;
        for (i = 0; i < s->x.xdrag.ntypes && d->nxtypes < 8; ++i) d->xtypes[d->nxtypes++] = s->x.xdrag.types[i];
        xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, s->x.xdrag.proxy, atoms[BC_ATOM_XDND_TYPE_LIST],
                            XCB_ATOM_ATOM, 32, (uint32_t)d->nxtypes, d->xtypes);
        d->xstate = BC_XDND_TIME;
        d->xwaiting = 0;
        logf_("drop o%u on window %u at %d,%d: relayed from X window 0x%x to X window 0x%x (XDND %u)", d->seq,
              d->window, d->x, d->y, (unsigned)s->x.xdrag.source, (unsigned)w->window, (unsigned)d->xversion);
        xdnd_time(s, s->x.xdrag.src ? s->x.xdrag.src->xtime : XCB_CURRENT_TIME);
        if (!d->hover) wl_event_source_timer_update(d->timer, BC_DROP_MOTION_MS);
        return 1;
    }
    d->nxtypes = 0;
    snprintf(types, sizeof(types), "%s", d->types);
    for (t = strtok_r(types, " ", &save); t && d->nxtypes < 8; t = strtok_r(NULL, " ", &save)) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(
            s->x.conn, xcb_intern_atom(s->x.conn, 0, (uint16_t)strlen(t), t), NULL);
        if (r) d->xtypes[d->nxtypes++] = r->atom;
        free(r);
    }
    xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, s->x.dnd_window, atoms[BC_ATOM_XDND_TYPE_LIST],
                        XCB_ATOM_ATOM, 32, (uint32_t)d->nxtypes, d->xtypes);
    /* The server's time: a change of a property of ours, its notify's time. */
    xcb_change_property(s->x.conn, XCB_PROP_MODE_APPEND, s->x.dnd_window, atoms[BC_ATOM_BLIT_XDND_TIME],
                        XCB_ATOM_INTEGER, 32, 0, NULL);
    xcb_flush(s->x.conn);
    d->xstate = BC_XDND_TIME;
    d->xwaiting = 0;
    logf_("drop %u on window %u at %d,%d: %s (X window 0x%x, XDND %u%s)", d->seq, d->window, d->x, d->y,
          d->types, (unsigned)w->window, (unsigned)d->xversion, d->xto != d->xwin ? ", by its proxy" : "");
    wl_event_source_timer_update(d->timer, BC_DROP_MOTION_MS);
    return 1;
}

static void xdnd_position(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    struct bc_xwin *w = x_window(s, d->xwin);
    int32_t rx, ry;
    if (w == NULL) return;
    rx = w->x + d->x;
    ry = w->y + d->y;
    xdnd_send(s, s->x.atoms[BC_ATOM_XDND_POSITION], 0, ((uint32_t)(rx & 0xffff) << 16) | (uint32_t)(ry & 0xffff),
              d->xtime, s->x.atoms[BC_ATOM_XDND_ACTION_COPY]);
    d->xwaiting = 1;
}

static void xdnd_point(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    if (d->xstate != BC_XDND_ENTERED) return;   /* the time not yet come: it positions then */
    if (d->xwaiting) {
        d->xpending = 1;
        return;
    }
    d->xpending = 0;
    xdnd_position(s);
}

/* The drop's time came: XdndSelection ours at it, enter, the position. */
static void xdnd_time(struct bc_server *s, xcb_timestamp_t time)
{
    struct bc_drop *d = &s->drop;
    if (d->seq == 0 || d->xstate != BC_XDND_TIME) return;
    d->xtime = time;
    if (!d->xrelay) xcb_set_selection_owner(s->x.conn, s->x.dnd_window, s->x.atoms[BC_ATOM_XDND_SELECTION], time);
    xdnd_send(s, s->x.atoms[BC_ATOM_XDND_ENTER], (d->xversion << 24) | (d->nxtypes > 3 ? 1u : 0u),
              d->nxtypes > 0 ? d->xtypes[0] : 0, d->nxtypes > 1 ? d->xtypes[1] : 0, d->nxtypes > 2 ? d->xtypes[2] : 0);
    d->xstate = BC_XDND_ENTERED;
    xdnd_position(s);
}

/* The 150 ms tick before it accepts: another position, once the last was answered. */
static void xdnd_tick(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    if (d->xstate == BC_XDND_ENTERED && !d->xwaiting && !d->dropped) xdnd_position(s);
}

static void xdnd_status(struct bc_server *s, const xcb_client_message_event_t *ev)
{
    struct bc_drop *d = &s->drop;
    if (d->seq == 0 || d->xstate != BC_XDND_ENTERED || ev->data.data32[0] != d->xwin) return;
    d->xwaiting = 0;
    if (d->hover) {
        d->accepted = (ev->data.data32[1] & 1) != 0;
        hover_changed(s);
        if (d->xpending) xdnd_point(s);
        return;
    }
    if (d->xpending) {
        xdnd_point(s);                /* the drop's own point first: its answer decides */
        return;
    }
    if (!(ev->data.data32[1] & 1) || d->dropped) return;
    d->accepted = 1;
    d->dropped = 1;
    if (d->xrelay) d->received = 1;   /* it reads the program's selection, unseen here */
    d->xstate = BC_XDND_DROPPED;
    xdnd_send(s, s->x.atoms[BC_ATOM_XDND_DROP], 0, d->xtime, 0, 0);
    wl_event_source_timer_update(d->timer, BC_DROP_FINISH_MS);
}

static void xdnd_finished(struct bc_server *s, const xcb_client_message_event_t *ev)
{
    struct bc_drop *d = &s->drop;
    if (d->seq == 0 || d->xstate != BC_XDND_DROPPED || ev->data.data32[0] != d->xwin) return;
    drop_end(s, d->received && (d->xversion < 5 || (ev->data.data32[1] & 1)));
}

/* The drop over (drop_end): left when it was entered and not dropped, and
   XdndSelection given up at its time. */
static void xdnd_end(struct bc_server *s)
{
    struct bc_drop *d = &s->drop;
    if (d->xstate == BC_XDND_ENTERED) xdnd_send(s, s->x.atoms[BC_ATOM_XDND_LEAVE], 0, 0, 0, 0);
    if (d->xstate >= BC_XDND_ENTERED && s->x.conn && !d->xrelay) {
        xcb_set_selection_owner(s->x.conn, XCB_WINDOW_NONE, s->x.atoms[BC_ATOM_XDND_SELECTION], d->xtime);
        xcb_flush(s->x.conn);
    }
    d->xstate = BC_XDND_NONE;
    d->xwin = d->xto = XCB_WINDOW_NONE;
    d->xrelay = 0;
}

/* The window or X going mid-drop: refused, with nothing more sent to it. */
static void xdnd_gone(struct bc_server *s, xcb_window_t window)
{
    struct bc_drop *d = &s->drop;
    if (d->seq == 0 || d->xstate == BC_XDND_NONE || (window != XCB_WINDOW_NONE && window != d->xwin)) return;
    d->xstate = BC_XDND_NONE;
    drop_end(s, 0);
}

/* A ConvertSelection of XdndSelection: the drop's types, from the desktop. */
static int xdnd_request(struct bc_server *s, const xcb_selection_request_event_t *req, xcb_atom_t property)
{
    struct bc_drop *d = &s->drop;
    const xcb_atom_t *atoms = s->x.atoms;
    xcb_atom_t target = req->target, type = target;
    char name[BC_CLIP_TYPE_BYTES + 1], types[BC_TEXT_BYTES + 2];
    const char *want = NULL;
    int latin1 = 0;
    if (d->seq == 0 || d->xstate < BC_XDND_ENTERED || req->owner != s->x.dnd_window) return 0;
    if (target == atoms[BC_ATOM_TARGETS]) {
        xcb_atom_t list[10];
        int n = 0, i;
        for (i = 0; i < d->nxtypes; ++i) list[n++] = d->xtypes[i];
        list[n++] = atoms[BC_ATOM_TARGETS];
        list[n++] = atoms[BC_ATOM_TIMESTAMP];
        xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, req->requestor, property, XCB_ATOM_ATOM, 32,
                            (uint32_t)n, list);
        x_sel_notify(s, req, property);
        return 1;
    }
    if (target == atoms[BC_ATOM_TIMESTAMP]) {
        xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, req->requestor, property, XCB_ATOM_INTEGER, 32, 1,
                            &d->xtime);
        x_sel_notify(s, req, property);
        return 1;
    }
    {
        xcb_get_atom_name_reply_t *reply =
            xcb_get_atom_name_reply(s->x.conn, xcb_get_atom_name(s->x.conn, target), NULL);
        int len = reply ? xcb_get_atom_name_name_length(reply) : 0;
        name[0] = '\0';
        if (reply && len > 0 && len <= BC_CLIP_TYPE_BYTES) {
            memcpy(name, xcb_get_atom_name_name(reply), (size_t)len);
            name[len] = '\0';
        }
        free(reply);
    }
    snprintf(types, sizeof(types), " %s ", d->types);
    {
        char key[BC_CLIP_TYPE_BYTES + 3];
        snprintf(key, sizeof(key), " %s ", name);
        if (name[0] && strstr(types, key)) want = name;
    }
    if (want == NULL && strstr(types, " " BC_TEXT_TYPE " ") &&
        (target == atoms[BC_ATOM_UTF8_STRING] || target == atoms[BC_ATOM_TEXT] || target == XCB_ATOM_STRING ||
         strcmp(name, "text/plain") == 0)) {
        want = BC_TEXT_TYPE;
        if (target == atoms[BC_ATOM_TEXT]) type = atoms[BC_ATOM_UTF8_STRING];
        latin1 = target == XCB_ATOM_STRING;
    }
    if (want == NULL) return 0;
    return x_out_begin(s, 0, 1, req, property, type, latin1, want) == 0;
}

/* ---- an X program dragging out (XDND, the compositor its target; 0.3.121) ----

   Agreed with Hibr (ADR 0229 row 3, X sources): the same `CLIP dragout`.
   - An X program owns XdndSelection while a button the compositor gave it
     is down on its window (and the desktop runs drags, drag=1): a drop
     window is mapped over the whole root, on top, XdndAware, so the
     program's drag talks to the compositor wherever the pointer is.
   - Its XdndEnter names its types (XdndTypeList past three), its first
     XdndPosition the action: `CLIP dragout o<n> <window> copy|move|copy,move
     <type>+`, and from then the desktop runs it; the window takes no pointer
     input, its releases held.
   - Reads (the desktop's `CLIP read o<n>`, a Wayland program's receive
     when dropped there) convert XdndSelection at its position's time, as an
     X paste is read -- XDND lets the target read before the drop.
   - `CLIP dragend o<n> copy|move`: XdndStatus accepting that action, then
     the held release; it sends XdndDrop, answered XdndFinished.
     `none`: XdndStatus refusing, the release; it leaves.
   - Onto another X window: relayed (drop_begin, xdnd_begin) -- that window
     is told the drop window is the source and reads the program's own
     XdndSelection. Its selection or window gone (XFixes), its XdndLeave
     before the desktop's end, or Xwayland gone: `CLIP clear o<n>`.
   - Not announced (no XdndPosition that names a type) within 2 s of
     arming (BC_XDRAG_ARM_MS): the drop window goes again (its drag stays
     X's own); so it does when no XdndDrop or XdndLeave comes within 2 s of
     the `CLIP dragend`. The timer is all: a button let up is not watched
     for. */

#define BC_XDRAG_ARM_MS 2000

static void xdrag_disarm(struct bc_server *s)
{
    if (s->x.xdrag.armed && s->x.conn && s->x.xdrag.proxy) {
        xcb_unmap_window(s->x.conn, s->x.xdrag.proxy);
        xcb_flush(s->x.conn);
    }
    if (s->x.xdrag.timer) wl_event_source_timer_update(s->x.xdrag.timer, 0);
    if (s->x.xdrag.src) {
        source_free_types(s->x.xdrag.src);
        free(s->x.xdrag.src);
    }
    s->x.xdrag.src = NULL;
    s->x.xdrag.armed = s->x.xdrag.announced = s->x.xdrag.ended = 0;
    s->x.xdrag.source = XCB_WINDOW_NONE;
    s->x.xdrag.from = NULL;
    s->x.xdrag.ntypes = 0;
}

/* The program's drag gone under the desktop: said, and the desktop's drag of it ended. */
static void xdrag_lost(struct bc_server *s, const char *why)
{
    if (s->x.xdrag.announced && s->dragout.n && s->dragout.x) {
        logf_("drag out o%u (X): %s", s->dragout.n, why);
        bc_wire_line(&s->wire, "CLIP clear o%u", s->dragout.n);
        dragicon_end(s);
        memset(&s->dragout, 0, sizeof(s->dragout));
    }
    xdrag_disarm(s);
}

static int xdrag_timeout(void *data)
{
    struct bc_server *s = data;
    if (s->x.xdrag.armed && !s->x.xdrag.announced) xdrag_disarm(s);
    else if (s->x.xdrag.ended) xdrag_disarm(s);      /* no drop nor leave after the end */
    return 0;
}

static void xdrag_gone(struct bc_server *s)
{
    if (s->x.xdrag.announced && s->dragout.n && s->dragout.x) {
        bc_wire_line(&s->wire, "CLIP clear o%u", s->dragout.n);
        dragicon_end(s);
        memset(&s->dragout, 0, sizeof(s->dragout));
    }
    s->x.xdrag.armed = 0;                             /* its windows are gone with it */
    s->x.xdrag.proxy = XCB_WINDOW_NONE;
    xdrag_disarm(s);
}

/* XFixes: XdndSelection's owner changed. An X program's (a window not the
   compositor's) with a button down on its window: armed. */
static void xdrag_owner(struct bc_server *s, xcb_window_t owner)
{
    struct bc_xdg *from = s->ptr_focus ? surface_window(s->ptr_focus) : NULL;
    xcb_get_geometry_reply_t *root;
    uint32_t v[2];
    if (owner == XCB_WINDOW_NONE || x_own_window(s, owner)) {
        if (s->x.xdrag.armed && owner == XCB_WINDOW_NONE) xdrag_lost(s, "its program let it go");
        return;
    }
    if (s->x.xdrag.armed) {
        if (s->x.xdrag.announced) xdrag_lost(s, "another took XdndSelection");
        else xdrag_disarm(s);
    }
    if (!s->wire.drag || s->link != BC_LINK_UP || s->buttons_down == 0 || from == NULL || from->xwin == NULL ||
        s->dragout.n) {
        logf_("X window 0x%x owns XdndSelection: not a drag out (%s)", (unsigned)owner,
              !s->wire.drag ? "the desktop does not run drags" : s->buttons_down == 0 ? "no button down"
              : from == NULL || from->xwin == NULL ? "the pointer is on no X window" : "a drag out is under way");
        return;
    }
    root = xcb_get_geometry_reply(s->x.conn, xcb_get_geometry(s->x.conn, s->x.screen->root), NULL);
    if (root == NULL) return;
    if (s->x.xdrag.proxy == XCB_WINDOW_NONE) {
        uint32_t version = 5, attrs[2] = {1, 0};      /* override-redirect; no event mask */
        s->x.xdrag.proxy = xcb_generate_id(s->x.conn);
        xcb_create_window(s->x.conn, 0, s->x.xdrag.proxy, s->x.screen->root, 0, 0, root->width, root->height, 0,
                          XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                          XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, attrs);
        xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, s->x.xdrag.proxy, s->x.atoms[BC_ATOM_XDND_AWARE],
                            XCB_ATOM_ATOM, 32, 1, &version);
    } else {
        v[0] = root->width;
        v[1] = root->height;
        xcb_configure_window(s->x.conn, s->x.xdrag.proxy, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
    }
    free(root);
    v[0] = XCB_STACK_MODE_ABOVE;
    xcb_map_window(s->x.conn, s->x.xdrag.proxy);
    xcb_configure_window(s->x.conn, s->x.xdrag.proxy, XCB_CONFIG_WINDOW_STACK_MODE, v);
    xcb_flush(s->x.conn);
    s->x.xdrag.armed = 1;
    s->x.xdrag.from = from;
    logf_("X window 0x%x owns XdndSelection with a button down on window %u: its drag talks to the compositor",
          (unsigned)owner, from->id);
    if (s->x.xdrag.timer == NULL) s->x.xdrag.timer = wl_event_loop_add_timer(s->loop, xdrag_timeout, s);
    if (s->x.xdrag.timer) wl_event_source_timer_update(s->x.xdrag.timer, BC_XDRAG_ARM_MS);
}

static void xdrag_reply(struct bc_server *s, xcb_atom_t type, uint32_t l1, uint32_t l2, uint32_t l3, uint32_t l4)
{
    union {
        xcb_client_message_event_t ev;
        char bytes[32];
    } u;
    memset(&u, 0, sizeof(u));
    u.ev.response_type = XCB_CLIENT_MESSAGE;
    u.ev.format = 32;
    u.ev.window = s->x.xdrag.source;
    u.ev.type = type;
    u.ev.data.data32[0] = s->x.xdrag.proxy;
    u.ev.data.data32[1] = l1;
    u.ev.data.data32[2] = l2;
    u.ev.data.data32[3] = l3;
    u.ev.data.data32[4] = l4;
    xcb_send_event(s->x.conn, 0, s->x.xdrag.source, XCB_EVENT_MASK_NO_EVENT, u.bytes);
    xcb_flush(s->x.conn);
}

/* Whether `w` is the dragging program's own drag icon: an override-redirect
   window of its client, _NET_WM_WINDOW_TYPE_DND. */
static int x_dnd_type(struct bc_server *s, struct bc_xwin *w);

static int xdrag_icon_window(struct bc_server *s, struct bc_xwin *w)
{
    if (!s->dragout.n || !s->dragout.x || s->dragout.icon || !w->override_redirect ||
        x_client_of(s, w->window) != x_client_of(s, s->x.xdrag.source))
        return 0;
    return x_dnd_type(s, w);
}

/* Whether `w` says it is a drag icon (_NET_WM_WINDOW_TYPE_DND). */
static int x_dnd_type(struct bc_server *s, struct bc_xwin *w)
{
    xcb_get_property_reply_t *r;
    int dnd = 0, i, n;
    r = xcb_get_property_reply(s->x.conn, xcb_get_property(s->x.conn, 0, w->window,
                                                         s->x.atoms[BC_ATOM_NET_WM_WINDOW_TYPE], XCB_ATOM_ATOM, 0, 8),
                               NULL);
    n = r && r->format == 32 ? xcb_get_property_value_length(r) / 4 : 0;
    for (i = 0; i < n; ++i)
        if (((const xcb_atom_t *)xcb_get_property_value(r))[i] == s->x.atoms[BC_ATOM_NET_WM_WINDOW_TYPE_DND]) dnd = 1;
    free(r);
    return dnd;
}

/* The program's XdndPosition, <at> its root x and y. A toolkit moves its icon
   and then says the position, for one motion, on one connection (GTK 3 and 4,
   Qt, Chromium), so the icon's place here and now is that position's: the
   two make its place from the pointer. Blit's own pointer does not: a
   program on a busy machine is motions behind it. */
#define BC_DRAGICON_STILL 2           /* pixels a toolkit's rounding may move it: not said again */
static void xdrag_position(struct bc_server *s, uint32_t at)
{
    struct bc_xwin *w;
    s->x.xdrag.x = (int32_t)(at >> 16);
    s->x.xdrag.y = (int32_t)(at & 0xffff);
    wl_list_for_each(w, &s->x.windows, link) {
        if (!w->override_redirect || x_client_of(s, w->window) != x_client_of(s, s->x.xdrag.source)) continue;
        w->drag_x = w->x - s->x.xdrag.x;
        w->drag_y = w->y - s->x.xdrag.y;
        w->drag_placed = 1;
        if (s->dragout.x && s->dragout.icon && s->dragout.icon == w->surface &&
            (abs(w->drag_x - s->dragout.ix) > BC_DRAGICON_STILL ||
             abs(w->drag_y - s->dragout.iy) > BC_DRAGICON_STILL)) {
            s->dragout.ix = w->drag_x;
            s->dragout.iy = w->drag_y;
            dragicon_say(s);
        }
    }
}

/* `w`, matched to its surface, the drag's icon: placed from the pointer (one
   newer than the last position from that, until the next), and asked to
   draw again (an Expose) so its next frame comes to the desktop. */
static void xdrag_icon_adopt(struct bc_server *s, struct bc_xwin *w)
{
    dragicon_begin(s, w->surface, w->drag_placed ? w->drag_x : w->x - s->x.xdrag.x,
                   w->drag_placed ? w->drag_y : w->y - s->x.xdrag.y);
    logf_("drag out o%u: X window 0x%x is its icon, at %d,%d from the pointer", s->dragout.n, (unsigned)w->window,
          s->dragout.ix, s->dragout.iy);
    xcb_clear_area(s->x.conn, 1, w->window, 0, 0, 0, 0);
    xcb_flush(s->x.conn);
}

/* Its first position: announced to the desktop. */
static void xdrag_announce(struct bc_server *s, xcb_atom_t action, xcb_timestamp_t time)
{
    const xcb_atom_t *atoms = s->x.atoms;
    struct bc_source *src;
    char types[BC_TEXT_BYTES + 1], name[BC_CLIP_TYPE_BYTES + 1];
    size_t used = 0;
    int i;
    if (s->dragout.n) return;
    if ((src = calloc(1, sizeof(*src))) == NULL) return;
    src->server = s;
    src->x = 1;
    src->primary = 2;                                 /* x_sel_atom 2: XdndSelection */
    src->xowner = s->x.xdrag.source;
    src->xtime = time;
    types[0] = '\0';
    for (i = 0; i < s->x.xdrag.ntypes; ++i) {
        xcb_get_atom_name_reply_t *r =
            xcb_get_atom_name_reply(s->x.conn, xcb_get_atom_name(s->x.conn, s->x.xdrag.types[i]), NULL);
        int len = r ? xcb_get_atom_name_name_length(r) : 0;
        if (r && len > 0 && len <= BC_CLIP_TYPE_BYTES) {
            memcpy(name, xcb_get_atom_name_name(r), (size_t)len);
            name[len] = '\0';
            if (!strchr(name, ' ') && used + (size_t)len + 2 <= sizeof(types)) {
                x_source_add(src, name, s->x.xdrag.types[i]);
                if (used) types[used++] = ' ';
                memcpy(types + used, name, (size_t)len + 1);
                used += (size_t)len;
            }
        }
        free(r);
    }
    if (used == 0) {
        free(src);
        logf_("X window 0x%x: a drag of nothing named is not carried", (unsigned)s->x.xdrag.source);
        return;
    }
    s->x.xdrag.src = src;
    s->x.xdrag.announced = 1;
    if (s->x.xdrag.timer) wl_event_source_timer_update(s->x.xdrag.timer, 0);
    s->dragout.n = ++s->dragouts;
    s->dragout.src = src;
    s->dragout.window = s->x.xdrag.from;
    s->dragout.x = 1;
    s->dragout.xheld = 0;
    bc_wire_line(&s->wire, "CLIP dragout o%u %u %s %s", s->dragout.n, s->x.xdrag.from->id,
                 action == atoms[BC_ATOM_XDND_ACTION_COPY] ? "copy"
                 : action == atoms[BC_ATOM_XDND_ACTION_MOVE] ? "move" : "copy,move", types);
    logf_("drag out o%u from window %u (X window 0x%x, XDND %u): %s", s->dragout.n, s->x.xdrag.from->id,
          (unsigned)s->x.xdrag.source, (unsigned)s->x.xdrag.version, types);
    {
        /* Its icon window, if it is up already. */
        struct bc_xwin *w;
        wl_list_for_each(w, &s->x.windows, link)
            if (w->surface && xdrag_icon_window(s, w)) {
                xdrag_icon_adopt(s, w);
                break;
            }
    }
}

static void xdrag_message(struct bc_server *s, const xcb_client_message_event_t *ev)
{
    const xcb_atom_t *atoms = s->x.atoms;
    const uint32_t *l = ev->data.data32;
    if (!s->x.xdrag.armed) return;
    /* An X window's answers to a relayed drop (it was told the drop window
       is the source). */
    if (ev->type == atoms[BC_ATOM_XDND_STATUS]) {
        if (s->drop.xrelay) xdnd_status(s, ev);
        return;
    }
    if (ev->type == atoms[BC_ATOM_XDND_FINISHED]) {
        if (s->drop.xrelay) xdnd_finished(s, ev);
        return;
    }
    if (ev->type == atoms[BC_ATOM_XDND_ENTER]) {
        struct bc_xwin *w;
        int i;
        wl_list_for_each(w, &s->x.windows, link) w->drag_placed = 0;
        s->x.xdrag.source = l[0];
        s->x.xdrag.version = l[1] >> 24;
        s->x.xdrag.ntypes = 0;
        if (l[1] & 1) {
            xcb_get_property_reply_t *r = xcb_get_property_reply(
                s->x.conn, xcb_get_property(s->x.conn, 0, l[0], atoms[BC_ATOM_XDND_TYPE_LIST], XCB_ATOM_ATOM, 0,
                                            BC_CLIP_TYPES), NULL);
            int n = r && r->format == 32 ? xcb_get_property_value_length(r) / 4 : 0;
            for (i = 0; i < n && i < BC_CLIP_TYPES; ++i)
                s->x.xdrag.types[s->x.xdrag.ntypes++] = ((const xcb_atom_t *)xcb_get_property_value(r))[i];
            free(r);
        } else {
            for (i = 2; i < 5; ++i) if (l[i]) s->x.xdrag.types[s->x.xdrag.ntypes++] = l[i];
        }
    } else if (ev->type == atoms[BC_ATOM_XDND_POSITION] && l[0] == s->x.xdrag.source) {
        if (!s->x.xdrag.ended) xdrag_position(s, l[2]);
        if (!s->x.xdrag.announced) xdrag_announce(s, l[4], l[3]);
        else if (s->x.xdrag.src && !s->x.xdrag.ended) s->x.xdrag.src->xtime = l[3];
        /* Undecided until the desktop's end: not accepted, positions wanted. */
        if (!s->x.xdrag.ended) xdrag_reply(s, atoms[BC_ATOM_XDND_STATUS], 2, 0, 0, XCB_ATOM_NONE);
    } else if (ev->type == atoms[BC_ATOM_XDND_DROP] && l[0] == s->x.xdrag.source) {
        int ok = s->x.xdrag.ended && s->x.xdrag.action != XCB_ATOM_NONE;
        xdrag_reply(s, atoms[BC_ATOM_XDND_FINISHED], ok ? 1 : 0, ok ? s->x.xdrag.action : XCB_ATOM_NONE, 0, 0);
        xdrag_disarm(s);
    } else if (ev->type == atoms[BC_ATOM_XDND_LEAVE] && l[0] == s->x.xdrag.source) {
        if (s->x.xdrag.ended) xdrag_disarm(s);
        else xdrag_lost(s, "it left");
    }
}

/* The desktop's `CLIP dragend`: the program told accepted (copy, move) or
   refused, then given its held release -- it drops or leaves on it. */
static void xdrag_dragend(struct bc_server *s, int action, uint32_t held)
{
    const xcb_atom_t *atoms = s->x.atoms;
    struct wl_resource *r;
    uint32_t b;
    if (!s->x.xdrag.armed || s->x.conn == NULL) return;
    s->x.xdrag.ended = 1;
    s->x.xdrag.action = action == 2 ? atoms[BC_ATOM_XDND_ACTION_MOVE]
                      : action == 1 ? atoms[BC_ATOM_XDND_ACTION_COPY] : XCB_ATOM_NONE;
    xdrag_reply(s, atoms[BC_ATOM_XDND_STATUS], action ? 1 : 0, 0, 0, s->x.xdrag.action);
    /* The status before the release: they reach X by two roads (this
       connection, and Xwayland's Wayland seat), so one round trip first --
       X has sent the status once it answers. (Xwayland answers this
       without asking the compositor anything.) */
    free(xcb_get_input_focus_reply(s->x.conn, xcb_get_input_focus(s->x.conn), NULL));
    s->dragout.src = NULL;
    for (b = 0; b < 32; ++b)
        if ((held & (1u << b)) && s->ptr_focus) {
            uint32_t serial = wl_display_next_serial(s->display);
            seat_for_client(r, &s->pointers, s->ptr_focus) {
                wl_pointer_send_button(r, serial, now_ms(), 0x110 + b, WL_POINTER_BUTTON_STATE_RELEASED);
                if (wl_resource_get_version(r) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(r);
            }
        }
    if (s->x.xdrag.timer) wl_event_source_timer_update(s->x.xdrag.timer, BC_XDRAG_ARM_MS);
}

/* A SelectionRequest: the window manager's selections answered, every
   other refused. */
static void x_selection_request(struct bc_server *s, xcb_selection_request_event_t *req)
{
    int k = x_sel_index(s, req->selection);
    xcb_atom_t property = req->property != XCB_ATOM_NONE ? req->property : req->target;  /* ICCCM 2.2, obsolete */
    const xcb_atom_t *atoms = s->x.atoms;
    if (req->selection == atoms[BC_ATOM_XDND_SELECTION]) {
        /* The drop's, not the keyboard's: read while the desktop has it. */
        if (!xdnd_request(s, req, property)) x_sel_notify(s, req, XCB_ATOM_NONE);
        return;
    }
    if (k < 0 || req->owner != s->x.sel_window || !x_should_own(s, k) || x_own_window(s, req->requestor)) {
        x_sel_notify(s, req, XCB_ATOM_NONE);
        return;
    }
    if (!x_has_keyboard(s)) {
        struct bc_xsel *x = &s->x.xsel[k];
        if (x->refused != x_client_of(s, req->requestor)) {
            x->refused = x_client_of(s, req->requestor);
            logf_("X: a read of %s by 0x%x while no X window has the keyboard: refused", x_sel_name(k),
                  (unsigned)req->requestor);
        }
        x_sel_notify(s, req, XCB_ATOM_NONE);
        return;
    }
    if (req->target == atoms[BC_ATOM_TARGETS]) {
        x_send_targets(s, k, req, property);
        x_sel_notify(s, req, property);
    } else if (req->target == atoms[BC_ATOM_TIMESTAMP]) {
        xcb_change_property(s->x.conn, XCB_PROP_MODE_REPLACE, req->requestor, property, XCB_ATOM_INTEGER, 32,
                            1, &s->x.xsel[k].owner_time);
        x_sel_notify(s, req, property);
    } else if (x_out_start(s, k, req, property) != 0) {
        x_sel_notify(s, req, XCB_ATOM_NONE);
    }
}

/* XFixes: X's owner of a selection changed. */
static void xdrag_owner(struct bc_server *s, xcb_window_t owner);

static void x_selection_owner(struct bc_server *s, xcb_xfixes_selection_notify_event_t *ev)
{
    int k = x_sel_index(s, ev->selection);
    struct bc_xsel *x;
    struct bc_selection *sel;
    xcb_window_t owner;
    if (ev->selection == s->x.atoms[BC_ATOM_XDND_SELECTION]) {
        xdrag_owner(s, ev->subtype == XCB_XFIXES_SELECTION_EVENT_SET_SELECTION_OWNER ? ev->owner : XCB_WINDOW_NONE);
        return;
    }
    if (k < 0) return;
    x = &s->x.xsel[k];
    sel = &s->sel[k];
    owner = ev->subtype == XCB_XFIXES_SELECTION_EVENT_SET_SELECTION_OWNER ? ev->owner : XCB_WINDOW_NONE;
    x->owner = owner;
    x->owner_time = ev->selection_timestamp;
    /* An older ownership's TARGETS no longer count. */
    x->asked = 0;
    if (owner == s->x.sel_window) {
        /* The window manager's own: given up again when the selection
           became nobody's meanwhile. */
        if (x->claims) --x->claims;
        if (x->claims == 0 && !x_should_own(s, k)) x_sel_release(s, k);
        return;
    }
    if (owner == XCB_WINDOW_NONE || x_own_window(s, owner)) {
        if (sel->source && sel->source->x) {
            struct bc_source *src = sel->source;
            logf_("X: %s of 0x%x ended", x_sel_name(k), (unsigned)src->xowner);
            clip_source_gone(s, k);
            source_cancel(src);
        } else if (x_should_own(s, k) && x->claims == 0) {
            x_sel_claim(s, k);  /* taken away from the window manager by another: back */
        }
        return;
    }
    if (!x_has_keyboard(s)) {
        if (x->ignored != x_client_of(s, owner)) {
            x->ignored = x_client_of(s, owner);
            logf_("X: %s taken by 0x%x while no X window has the keyboard: not the clipboard's",
                  x_sel_name(k), (unsigned)owner);
        }
        if (sel->source && sel->source->x) {
            struct bc_source *src = sel->source;
            clip_source_gone(s, k);
            source_cancel(src);
        }
        return;
    }
    x->asked = x_convert(s, k, BC_XFER_TARGETS, s->x.atoms[BC_ATOM_TARGETS], owner, ev->selection_timestamp,
                         -1);
}

/* PropertyNotify about a transfer: an IN owner's next chunk, an OUT
   requestor's delete. Returns 1 when it was one (not a window's). */
static int x_xfer_property(struct bc_server *s, xcb_property_notify_event_t *ev)
{
    struct bc_xfer *t;
    wl_list_for_each(t, &s->x.xfers, link) {
        if (t->kind != BC_XFER_OUT && t->window == ev->window) {
            if (t->kind == BC_XFER_IN && t->incr && ev->state == XCB_PROPERTY_NEW_VALUE &&
                ev->atom == s->x.atoms[BC_ATOM_BLIT_SELECTION] && t->off == t->len)
                in_chunk(s, t);
            return 1;
        }
        if (t->kind == BC_XFER_OUT && t->req.requestor == ev->window && t->property == ev->atom) {
            if (t->incr && t->waiting && ev->state == XCB_PROPERTY_DELETE) {
                t->waiting = 0;
                xfer_moved(t);
                out_progress(t);
            }
            return 1;
        }
    }
    return 0;
}

static int xfer_deadline(void *data)
{
    struct bc_xfer *t = data;
    struct bc_server *s = t->server;
    const char *name = t->drop ? "XdndSelection" : x_sel_name(t->k);
    if (t->kind == BC_XFER_TARGETS) {
        logf_("X: %s's owner 0x%x did not answer TARGETS in %d ms", name, (unsigned)t->owner, BC_XSEL_IDLE_MS);
        x_targets_answered(s, t, NULL);
        xfer_free(t);
    } else if (t->kind == BC_XFER_IN) {
        if (t->fd_source && !t->draining) {
            /* The reader took nothing: let go; an INCR owner's rest is
               taken and dropped, so it finishes. */
            logf_("X: a read of %s: the reader took nothing for %d ms; let go", name, BC_XSEL_IDLE_MS);
            in_drop_reader(t);
            if (t->incr) {
                xcb_delete_property(s->x.conn, t->window, s->x.atoms[BC_ATOM_BLIT_SELECTION]);
                xcb_flush(s->x.conn);
                xfer_moved(t);
            } else {
                xfer_free(t);
            }
        } else {
            logf_("X: a read of %s: its owner 0x%x gave nothing for %d ms; ended", name, (unsigned)t->owner,
                  BC_XSEL_IDLE_MS);
            xfer_free(t);
        }
    } else if (!t->notified) {
        logf_("X: a paste of %s into 0x%x: its owner did not finish in %d ms; refused", name,
              (unsigned)t->req.requestor, BC_XSEL_IDLE_MS);
        x_sel_notify(s, &t->req, XCB_ATOM_NONE);
        xfer_free(t);
    } else if (t->waiting) {
        logf_("X: a paste of %s into 0x%x: the requestor took nothing for %d ms; let go", name,
              (unsigned)t->req.requestor, BC_XSEL_IDLE_MS);
        xfer_free(t);
    } else {
        /* The owner stalled mid-INCR: what came goes, then the end. */
        logf_("X: a paste of %s into 0x%x: its owner gave nothing for %d ms; ended short", name,
              (unsigned)t->req.requestor, BC_XSEL_IDLE_MS);
        if (t->fd_source) wl_event_source_remove(t->fd_source);
        t->fd_source = NULL;
        if (t->fd >= 0) close(t->fd);
        t->fd = -1;
        t->eof = 1;
        t->need = 0;
        xfer_moved(t);
        out_progress(t);
    }
    return 0;
}

/* The window manager's selection window and XFixes' selection events; the
   selections a Wayland program or the desktop has, owned. */
static void x_selections_start(struct bc_server *s)
{
    int k;
    memset(s->x.xsel, 0, sizeof(s->x.xsel));
    s->x.sel_window = XCB_WINDOW_NONE;
    {
        /* The drag source of drops onto X windows: its property changes
           give the drop its server time. */
        uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
        s->x.dnd_window = xcb_generate_id(s->x.conn);
        xcb_create_window(s->x.conn, 0, s->x.dnd_window, s->x.wm_window, 0, 0, 1, 1, 0,
                          XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);
    }
    if (s->x.xfixes_first == 0) {
        logf_("X: no XFixes: X programs' selections are not the clipboard's");
        return;
    }
    s->x.sel_window = xcb_generate_id(s->x.conn);
    xcb_create_window(s->x.conn, XCB_COPY_FROM_PARENT, s->x.sel_window, s->x.wm_window, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
    for (k = 0; k < 2; ++k) {
        xcb_xfixes_select_selection_input(s->x.conn, s->x.sel_window, x_sel_atom(s, k),
                                          XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
                                          XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
                                          XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
        if (x_should_own(s, k)) x_sel_claim(s, k);
    }
    /* An X program's drag out starts with its owning XdndSelection. */
    xcb_xfixes_select_selection_input(s->x.conn, s->x.sel_window, s->x.atoms[BC_ATOM_XDND_SELECTION],
                                      XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
                                      XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
                                      XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
}

/* The connection going: every transfer dropped (the X side with it). */
static void x_selections_stop(struct bc_server *s)
{
    while (!wl_list_empty(&s->x.xfers)) {
        struct bc_xfer *t = wl_container_of(s->x.xfers.next, t, link);
        xfer_free(t);
    }
    memset(s->x.xsel, 0, sizeof(s->x.xsel));
    s->x.sel_window = XCB_WINDOW_NONE;
    s->x.dnd_window = XCB_WINDOW_NONE;
    s->x.xfixes_first = 0;
    xdnd_gone(s, XCB_WINDOW_NONE);
    xdrag_gone(s);
}

/* Xwayland gone: an X program's selection ended with it. */
static void x_selections_gone(struct bc_server *s)
{
    int k;
    for (k = 0; k < 2; ++k)
        if (s->sel[k].source && s->sel[k].source->x) {
            struct bc_source *src = s->sel[k].source;
            clip_source_gone(s, k);
            source_cancel(src);
        }
}

/* ---- X's primary display (RandR) ----

   The desktop's `WINDOW primary <name>` is X's RandR primary output: the
   output Xwayland named after the display (the outputs section), set with
   RRSetOutputPrimary on the root, by the window manager (any X client
   may set it, randr/rroutput.c). Games that size themselves to the
   primary size themselves to it. Xwayland makes
   an output only when it has taken the display's global, so the name is
   looked for again at each RandR change (an output or CRTC changed, the
   screen resized), at the line, at a layout's change and when the window
   manager starts; RandR forgets a primary whose output goes. Without a
   layout, or before a `WINDOW primary`, X has none set, as before. */
static void x_primary_apply(struct bc_server *s)
{
    xcb_connection_t *c = s->x.conn;
    xcb_randr_get_screen_resources_current_reply_t *res;
    xcb_randr_get_output_info_cookie_t cookies[BC_DISPLAYS * 2];
    xcb_randr_get_output_primary_reply_t *now;
    xcb_randr_output_t *outputs, want = XCB_NONE;
    size_t len = strlen(s->primary);
    int i, n;
    if (c == NULL || !s->x.randr || !s->layout || len == 0) return;
    res = xcb_randr_get_screen_resources_current_reply(
        c, xcb_randr_get_screen_resources_current(c, s->x.screen->root), NULL);
    if (res == NULL) return;
    outputs = xcb_randr_get_screen_resources_current_outputs(res);
    n = xcb_randr_get_screen_resources_current_outputs_length(res);
    if (n > BC_DISPLAYS * 2) n = BC_DISPLAYS * 2;
    for (i = 0; i < n; ++i)
        cookies[i] = xcb_randr_get_output_info(c, outputs[i], res->config_timestamp);
    for (i = 0; i < n; ++i) {
        xcb_randr_get_output_info_reply_t *info = xcb_randr_get_output_info_reply(c, cookies[i], NULL);
        if (info && info->connection == XCB_RANDR_CONNECTION_CONNECTED &&
            xcb_randr_get_output_info_name_length(info) == (int)len &&
            memcmp(xcb_randr_get_output_info_name(info), s->primary, len) == 0)
            want = outputs[i];
        free(info);
    }
    free(res);
    if (want == XCB_NONE) {
        if (!s->x.primary_waiting_said)
            logf_("X: no RandR output %s yet: X's primary waits for Xwayland to take the display", s->primary);
        s->x.primary_waiting_said = 1;
    } else {
        s->x.primary_waiting_said = 0;
        now = xcb_randr_get_output_primary_reply(c, xcb_randr_get_output_primary(c, s->x.screen->root), NULL);
        if (now == NULL || now->output != want) {
            xcb_randr_set_output_primary(c, s->x.screen->root, want);
            xcb_flush(c);
            logf_("X: RandR primary %s (output %u)", s->primary, (unsigned)want);
        }
        free(now);
    }
    /* Events xcb read while waiting for the replies are in its queue:
       the window manager's source is checked after every dispatch
       (x_wm_start), so they are taken then. */
}

/* The desktop's layout or primary changed (the outputs section). */
static void x_layout_changed(struct bc_server *s)
{
    s->x.primary_waiting_said = 0;
    x_primary_apply(s);
}

/* ---- the window manager's events ---- */

/* A child of the root, known from here on; its focus and property changes
   selected. */
static struct bc_xwin *x_window_new(struct bc_server *s, xcb_window_t window, int16_t x, int16_t y,
                                    uint16_t width, uint16_t height, int override_redirect)
{
    struct bc_xwin *w;
    uint32_t mask = XCB_EVENT_MASK_FOCUS_CHANGE | XCB_EVENT_MASK_PROPERTY_CHANGE;
    if (window == s->x.wm_window || x_window(s, window)) return NULL;
    w = calloc(1, sizeof(*w));
    if (w == NULL) return NULL;
    w->window = window;
    w->override_redirect = override_redirect;
    w->x = x;
    w->y = y;
    w->width = width;
    w->height = height;
    w->input = 1;
    /* X stacks a new window above its siblings. */
    w->stack = ++s->x.stack_seq;
    wl_list_insert(s->x.windows.prev, &w->link);
    xcb_change_window_attributes(s->x.conn, w->window, XCB_CW_EVENT_MASK, &mask);
    return w;
}

static void x_create_notify(struct bc_server *s, xcb_create_notify_event_t *ev)
{
    if (ev->parent == s->x.screen->root && ev->window != s->x.xdrag.proxy)
        x_window_new(s, ev->window, ev->x, ev->y, ev->width, ev->height, ev->override_redirect);
}

/* The root's children from before the window manager: an X program that
   mapped its window in the moment between Xwayland's start and the window
   manager's had its WL_SURFACE_SERIAL go to no one, so each such window is
   unmapped and mapped again under the window manager -- a new surface and
   serial, matched and shown as any other. */
static void x_adopt(struct bc_server *s)
{
    xcb_connection_t *c = s->x.conn;
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(c, xcb_query_tree(c, s->x.screen->root), NULL);
    xcb_window_t *children;
    int i, n;
    if (tree == NULL) return;
    children = xcb_query_tree_children(tree);
    n = xcb_query_tree_children_length(tree);
    for (i = 0; i < n; ++i) {
        xcb_get_window_attributes_reply_t *a =
            xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, children[i]), NULL);
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, children[i]), NULL);
        struct bc_xwin *w = a && g ? x_window_new(s, children[i], g->x, g->y, g->width, g->height,
                                                  a->override_redirect)
                                   : NULL;
        if (w && a->map_state == XCB_MAP_STATE_VIEWABLE && !w->override_redirect) {
            x_read_properties(s, w);
            w->remapping = 1;
            xcb_unmap_window(c, w->window);
            x_set_wm_state(s, w, BC_WM_STATE_NORMAL);
            xcb_map_window(c, w->window);
            logf_("X: window 0x%x was mapped before the window manager: mapped again", (unsigned)w->window);
        }
        free(a);
        free(g);
    }
    free(tree);
}

static void x_map_request(struct bc_server *s, xcb_map_request_event_t *ev)
{
    struct bc_xwin *w = x_window(s, ev->window);
    if (w == NULL) {
        /* Not a child of the root we were told of: mapped as asked. */
        xcb_map_window(s->x.conn, ev->window);
        return;
    }
    x_read_properties(s, w);
    x_set_wm_state(s, w, BC_WM_STATE_NORMAL);
    {
        int32_t nx = w->x, ny = w->y;
        int full = (w->state & BC_XS_FULLSCREEN) != 0;
        struct bc_output *d = x_display(s, w, w->x, w->y, w->width, w->height);
        x_place(s, w, w->width, w->height, full, &nx, &ny);
        if (nx != w->x || ny != w->y) {
            uint32_t values[2];
            values[0] = (uint32_t)nx;
            values[1] = (uint32_t)ny;
            xcb_configure_window(s->x.conn, w->window, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, values);
            if (d)
                logf_("X: window 0x%x placed at %d,%d, %s display %s (it asked for %d,%d)", (unsigned)w->window,
                      nx, ny, full ? "full screen at the origin of" : "inside", d->name, w->x, w->y);
            else
                logf_("X: window 0x%x placed at %d,%d, inside the root (it asked for %d,%d)", (unsigned)w->window,
                      nx, ny, w->x, w->y);
            w->x = (int16_t)nx;
            w->y = (int16_t)ny;
        }
    }
    xcb_map_window(s->x.conn, w->window);
}

static void x_unmap_notify(struct bc_server *s, xcb_unmap_notify_event_t *ev)
{
    struct bc_xwin *w = x_window(s, ev->window);
    if (w == NULL) return;
    x_unmatch(s, w);
    if (w->remapping) {
        w->remapping = 0;  /* x_adopt's: mapped again already */
    } else if (!w->override_redirect) {
        /* Withdrawn: no WM_STATE Normal, no _NET_WM_STATE (EWMH); mapped
           again, its own property is read afresh. */
        x_set_wm_state(s, w, BC_WM_STATE_WITHDRAWN);
        if (w->state_set) xcb_delete_property(s->x.conn, w->window, s->x.atoms[BC_ATOM_NET_WM_STATE]);
        w->state = 0;
        w->state_set = 0;
    }
}

static void x_configure_request(struct bc_server *s, xcb_configure_request_event_t *ev)
{
    struct bc_xwin *w = x_window(s, ev->window);
    uint32_t values[4];
    uint16_t mask = 0;
    int n = 0;
    if (w == NULL) return;
    if (w->pic && w->pic->size_w > 0 && w->pic->size_h > 0) {
        /* Shown and sized by the desktop: its size stands, and the client
           is told so. */
        x_resize(s, w, (uint16_t)w->pic->size_w, (uint16_t)w->pic->size_h);
        return;
    }
    /* Before the desktop's size: the geometry asked for, placed (x_place:
       inside its display, or the root). Stacking is the desktop's: not
       passed on. */
    {
        int32_t gx = ev->value_mask & XCB_CONFIG_WINDOW_X ? ev->x : w->x;
        int32_t gy = ev->value_mask & XCB_CONFIG_WINDOW_Y ? ev->y : w->y;
        int32_t gw = ev->value_mask & XCB_CONFIG_WINDOW_WIDTH ? ev->width : w->width;
        int32_t gh = ev->value_mask & XCB_CONFIG_WINDOW_HEIGHT ? ev->height : w->height;
        x_place(s, w, gw, gh, (w->state & BC_XS_FULLSCREEN) != 0, &gx, &gy);
        if (ev->value_mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_WIDTH) || gx != w->x) {
            mask |= XCB_CONFIG_WINDOW_X;
            values[n++] = (uint32_t)gx;
        }
        if (ev->value_mask & (XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_HEIGHT) || gy != w->y) {
            mask |= XCB_CONFIG_WINDOW_Y;
            values[n++] = (uint32_t)gy;
        }
        if (ev->value_mask & XCB_CONFIG_WINDOW_WIDTH) { mask |= XCB_CONFIG_WINDOW_WIDTH; values[n++] = ev->width; }
        if (ev->value_mask & XCB_CONFIG_WINDOW_HEIGHT) { mask |= XCB_CONFIG_WINDOW_HEIGHT; values[n++] = ev->height; }
    }
    if (mask) xcb_configure_window(s->x.conn, w->window, mask, values);
}

static void x_configure_notify(struct bc_server *s, xcb_configure_notify_event_t *ev)
{
    struct bc_xwin *w;
    if (ev->window == s->x.screen->root) {
        /* The outputs changed (Xwayland's RandR): the root with them. */
        s->x.root_w = ev->width;
        s->x.root_h = ev->height;
        return;
    }
    w = x_window(s, ev->window);
    if (w == NULL || ev->event != s->x.screen->root) return;
    if (w->pic && w->pic->xpopup && w->pic->parent && w->pic->parent->xwin &&
        (ev->x != w->x || ev->y != w->y))
        popup_moved(w->pic, ev->x - w->pic->parent->xwin->x, ev->y - w->pic->parent->xwin->y);
    w->x = ev->x;
    w->y = ev->y;
    w->width = ev->width;
    w->height = ev->height;
    w->override_redirect = ev->override_redirect;
}

/* A program's _NET_WM_STATE request (EWMH: to the root, about its window):
   its full screen and maximize as xdg_toplevel's set_fullscreen and
   set_maximized -- `WINDOW fullscreen` and `WINDOW maximize`, which the
   desktop answers with `WINDOW size`. Maximized is both directions (xdg
   has no half); a toggle is from the state the property says. Before the
   window is shown it is the state it is shown with. */
static void x_state_request(struct bc_server *s, xcb_client_message_event_t *ev)
{
    struct bc_xwin *w = x_window(s, ev->window);
    struct bc_xdg *x;
    unsigned bits, named = 0, i;
    if (w == NULL || w->override_redirect) return;
    bits = w->state;
    for (i = 1; i <= 2; ++i) {
        unsigned bit = x_state_bit(s, ev->data.data32[i]);
        if (bit == 0 || bit == BC_XS_FOCUSED) continue;
        named |= bit;
        if (ev->data.data32[0] == BC_NET_STATE_REMOVE) bits &= ~bit;
        else if (ev->data.data32[0] == BC_NET_STATE_ADD) bits |= bit;
        else if (ev->data.data32[0] == BC_NET_STATE_TOGGLE) bits ^= bit;
        else return;
    }
    x = w->pic;
    if (x == NULL) {
        if (!w->state_set) w->state = bits;
        return;
    }
    /* Only the states it names: the others stand as they are. */
    if (named & BC_XS_FULLSCREEN) {
        int on = (bits & BC_XS_FULLSCREEN) != 0;
        /* Not answered yet, or refused: said again, once a second at most,
           for a program that asks in a loop. */
        if (on != (x->fullscreen != 0) ||
            (on != (x->size_fullscreen != 0) && now_ms() - x->fullscreen_ms >= 1000u))
            window_set_fullscreen(x, on);
    }
    if (named & BC_XS_MAXIMIZED) toplevel_maximize(x, (bits & BC_XS_MAXIMIZED) == BC_XS_MAXIMIZED);
}

/* A program's _NET_WM_MOVERESIZE (EWMH; its own title bar or edge, as
   Steam's): `WINDOW move` or `WINDOW resize <edges>`, as xdg_toplevel's
   move and resize, under the same rule (window_grab_ok): a press the
   compositor delivered to the window is down -- the button the message
   names (1, 2, 3), or any when it names none (0). X has no serial; that
   is the whole of the rule here. The keyboard's move and size (9, 10)
   have no line, and a cancel (11) is the desktop's drag ending at the
   release. */
static void x_moveresize_request(struct bc_server *s, xcb_client_message_event_t *ev)
{
    static const char *const edges[8] = { "top-left", "top", "top-right", "right",
                                           "bottom-right", "bottom", "bottom-left", "left" };
    /* X buttons 1, 2, 3: BTN_LEFT, BTN_MIDDLE, BTN_RIGHT, bc_server.buttons_down's bits 0, 2, 1. */
    static const uint32_t bits[4] = { 0, 1u << 0, 1u << 2, 1u << 1 };
    struct bc_xwin *w = x_window(s, ev->window);
    uint32_t direction = ev->data.data32[2], button = ev->data.data32[3];
    int press_ok;
    if (w == NULL || w->pic == NULL || w->pic->xpopup) return;
    if (direction > BC_MOVERESIZE_MOVE) {
        if (direction != BC_MOVERESIZE_CANCEL)
            logf_("window %u: _NET_WM_MOVERESIZE %u (by keyboard) has no line; ignored", w->pic->id, direction);
        return;
    }
    press_ok = button == 0 || (button <= 3 && (s->buttons_down & bits[button]));
    if (!window_grab_ok(w->pic, press_ok)) return;
    if (direction == BC_MOVERESIZE_MOVE) window_move(w->pic);
    else window_resize(w->pic, edges[direction]);
}

static void xdnd_status(struct bc_server *s, const xcb_client_message_event_t *ev);
static void xdnd_finished(struct bc_server *s, const xcb_client_message_event_t *ev);
static void xdrag_message(struct bc_server *s, const xcb_client_message_event_t *ev);

static void x_client_message(struct bc_server *s, xcb_client_message_event_t *ev)
{
    xcb_atom_t *atoms = s->x.atoms;
    if (ev->format == 32 && ev->window == s->x.xdrag.proxy && s->x.xdrag.proxy != XCB_WINDOW_NONE) {
        xdrag_message(s, ev);
        return;
    }
    if (ev->format == 32 && ev->window == s->x.dnd_window && s->x.dnd_window != XCB_WINDOW_NONE &&
        (ev->type == atoms[BC_ATOM_XDND_STATUS] || ev->type == atoms[BC_ATOM_XDND_FINISHED])) {
        if (ev->type == atoms[BC_ATOM_XDND_STATUS]) xdnd_status(s, ev);
        else xdnd_finished(s, ev);
        return;
    }
    if (ev->type == atoms[BC_ATOM_WL_SURFACE_SERIAL] && ev->format == 32) {
        x_serial_message(s, ev);
    } else if (ev->type == atoms[BC_ATOM_WL_SURFACE_ID]) {
        if (!(s->x.logged & BC_X_LOGGED_ID))
            logf_("X: Xwayland named a surface by WL_SURFACE_ID, not xwayland_shell_v1: it is "
                  "older than 23.1 or did not bind the shell; its windows are not shown");
        s->x.logged |= BC_X_LOGGED_ID;
    } else if (ev->type == atoms[BC_ATOM_NET_WM_STATE] && ev->format == 32) {
        x_state_request(s, ev);
    } else if (ev->type == atoms[BC_ATOM_NET_WM_MOVERESIZE] && ev->format == 32) {
        x_moveresize_request(s, ev);
    } else if (ev->type == atoms[BC_ATOM_NET_ACTIVE_WINDOW]) {
        /* EWMH: a program asks for its window to be the active one --
           `WINDOW activate <id> x-active`, the desktop's to grant. One of
           its menus names its toplevel; one not shown yet asks when it is. */
        struct bc_xwin *w = x_window(s, ev->window);
        if (w == NULL || w->override_redirect) {
            if (!(s->x.logged & BC_X_LOGGED_ACTIVE))
                logf_("X: _NET_ACTIVE_WINDOW for 0x%x, no toplevel: ignored (noted once)", (unsigned)ev->window);
            s->x.logged |= BC_X_LOGGED_ACTIVE;
        } else if (w->pic == NULL) {
            w->ask = "x-active";
        } else {
            window_ask_activate(w->pic, "x-active");
        }
    } else if (ev->type == atoms[BC_ATOM_WM_CHANGE_STATE] && ev->format == 32) {
        /* ICCCM 4.1.4: IconicState is the program minimizing its window
           (its own title bar's button), as xdg_toplevel.set_minimized. */
        struct bc_xwin *w = x_window(s, ev->window);
        if (w && w->pic && !w->pic->xpopup && ev->data.data32[0] == BC_WM_STATE_ICONIC)
            window_minimize(w->pic);
    }
}

static void x_property_notify(struct bc_server *s, xcb_property_notify_event_t *ev)
{
    struct bc_xwin *w = x_window(s, ev->window);
    xcb_get_property_reply_t *reply;
    if (w == NULL) return;
    if (ev->state == XCB_PROPERTY_DELETE) {
        x_property(s, w, ev->atom, NULL);
        return;
    }
    reply = xcb_get_property_reply(s->x.conn,
                                   xcb_get_property(s->x.conn, 0, w->window, ev->atom, XCB_ATOM_ANY, 0, 2048),
                                   NULL);
    x_property(s, w, ev->atom, reply && reply->type != XCB_ATOM_NONE ? reply : NULL);
    free(reply);
}

/* One program: one X connection, or one process (X-Resource's pid) --
   a program may hold several connections (Wine opens one per thread). */
static int x_same_program(struct bc_server *s, const struct bc_xwin *a, const struct bc_xwin *b)
{
    return a && b && (x_client_of(s, a->window) == x_client_of(s, b->window) || (a->pid && a->pid == b->pid));
}

/* The window of `w`'s program the window manager sent WM_TAKE_FOCUS
   within BC_X_ANSWER_MS (the one with X's focus first), or NULL: a focus
   that program moves now is its answer (ICCCM 4.1.7). */
#define BC_X_ANSWER_MS 1000u
static struct bc_xwin *x_answering(struct bc_server *s, const struct bc_xwin *w)
{
    struct bc_xwin *o, *found = NULL;
    uint32_t now = now_ms();
    wl_list_for_each(o, &s->x.windows, link)
        if (o->take_focus_sent && now - o->take_focus_ms < BC_X_ANSWER_MS && x_same_program(s, o, w) &&
            (found == NULL || o->window == s->x.focus))
            found = o;
    return found;
}

/* Whether a line about the focus is said now: at most one a second of
   each kind (0 a program took it, 1 it left every window), the rest
   counted into the next (`hushed`), so a program fighting for the focus
   does not fill the log. */
static int x_focus_log_due(struct bc_server *s, int k, unsigned *hushed)
{
    uint32_t now = now_ms();
    if (s->x.focus_logged[k] && now - s->x.focus_log_ms[k] < 1000u) {
        ++s->x.focus_hushed[k];
        return 0;
    }
    s->x.focus_logged[k] = 1;
    s->x.focus_log_ms[k] = now;
    *hushed = s->x.focus_hushed[k];
    s->x.focus_hushed[k] = 0;
    return 1;
}

/* X's focus follows the desktop's activated window, x.focus (ADR 0228):
   a FocusIn the window manager did not cause puts it back, and when a
   program moved it onto a window of its own, that program asks for its
   window with `WINDOW activate <id> x-focus` (window_ask_activate; one
   not shown yet asks with its WINDOW new). The desktop answers with
   `WINDOW size ... activated` or not at all. Not a program taking the
   focus:
   - the window manager's own SetInputFocus or WM_TAKE_FOCUS and anything
     X did before it (an event whose sequence is older than x.focus_seq is
     superseded);
   - a keyboard grab (mode Grab and Ungrab: the keyboard's events go to
     the grabbing window, the focus stays; X menus) and PointerRoot's
     following of the pointer (detail Pointer);
   - the activated program (x_same_program) moving it onto an
     override-redirect window of its own, or onto a popup of the activated
     window (a menu that takes the focus inside its grab, as some toolkits
     do);
   - a program's answer to WM_TAKE_FOCUS (x_answering): ICCCM lets it put
     the focus on whichever window of its own it wants (a dialog its
     window is waiting on); that window is asked for, and the focus stays
     (putting it back would only send WM_TAKE_FOCUS again). An answer to
     an older WM_TAKE_FOCUS, for a window no longer activated, is put back
     and asks for nothing.
   A focus that left every window (the root has it: a program set it to
   None or PointerRoot, or its focused menu went and X reverted it) is put
   back too. With no X window activated (a Wayland window has the
   keyboard, or none) nothing is put back: X's focus routes no keys then,
   so a program that takes it keeps it and asks once. A focus taken while another client grabs the keyboard (mode
   WhileGrabbed) is a focus taken all the same. */
static void x_focus_in(struct bc_server *s, xcb_focus_in_event_t *f)
{
    struct bc_xwin *w, *answered, *focused;
    struct bc_xdg *ask = NULL;
    unsigned hushed;
    if (f->mode != XCB_NOTIFY_MODE_NORMAL && f->mode != XCB_NOTIFY_MODE_WHILE_GRABBED) return;
    if (f->detail == XCB_NOTIFY_DETAIL_POINTER) return;
    if ((int32_t)(((xcb_generic_event_t *)f)->full_sequence - s->x.focus_seq) < 0) return;
    if (f->event == s->x.screen->root) {
        /* Virtual and NonlinearVirtual: the focus went to a window below
           the root, which that window's own FocusIn says. */
        if (s->x.focus == XCB_WINDOW_NONE || f->detail == XCB_NOTIFY_DETAIL_VIRTUAL ||
            f->detail == XCB_NOTIFY_DETAIL_NONLINEAR_VIRTUAL)
            return;
        if (x_focus_log_due(s, 1, &hushed))
            logf_("X: the focus left every window (a program set it so, or the window it was on went): "
                  "put back (%u more times within the second before)", hushed);
        x_restore_focus(s);
        return;
    }
    w = x_window(s, f->event);
    if (w == NULL || w->window == s->x.focus) return;
    /* No X window is the desktop's (it activated a Wayland window, or
       none): X's focus routes no keys -- Xwayland has the keyboard only
       when an X surface does -- so a program that takes it keeps it, and
       asks once. Putting it back made Steam, which takes it again at once,
       fight the compositor some twenty times a second, for nothing. */
    if (s->x.focus == XCB_WINDOW_NONE) {
        if (x_focus_log_due(s, 0, &hushed))
            logf_("%s 0x%x: its program took X's focus while no X window is the desktop's: left "
                  "(%u more times within the second before)",
                  w->override_redirect ? "X menu" : "X window", (unsigned)w->window, hushed);
        if (w->pic && !w->pic->xpopup) window_ask_activate(w->pic, "x-focus");
        else if (!w->override_redirect && w->pic == NULL) w->ask = "x-focus";
        return;
    }
    focused = x_window(s, s->x.focus);
    answered = x_answering(s, w);
    if (w->pic && !w->pic->xpopup) ask = w->pic;
    else if (w->pic && w->pic->parent && w->pic->parent->xwin && x_same_program(s, w->pic->parent->xwin, w))
        ask = w->pic->parent;
    if (answered && answered->window == s->x.focus) {
        /* Its answer to WM_TAKE_FOCUS: the focus where it put it. */
        if (ask && ask->xwin != answered) {
            logf_("window %u: its program answered WM_TAKE_FOCUS with the focus on window %u",
                  answered->pic ? answered->pic->id : 0, ask->id);
            window_ask_activate(ask, "x-focus");
        }
        return;
    }
    if (!answered && w->override_redirect && focused &&
        (x_same_program(s, w, focused) || (w->pic && w->pic->parent == focused->pic)))
        return;  /* the focused program's own menu */
    if (answered) {
        if (x_focus_log_due(s, 0, &hushed))
            logf_("X window 0x%x: a late answer to WM_TAKE_FOCUS: the focus put back", (unsigned)w->window);
    } else {
        if (x_focus_log_due(s, 0, &hushed))
            logf_("%s 0x%x: its program took X's focus itself: put back (%u more times within the second before)",
                  w->override_redirect ? "X menu" : "X window", (unsigned)w->window, hushed);
        if (ask) window_ask_activate(ask, "x-focus");
        else if (!w->override_redirect && w->pic == NULL) w->ask = "x-focus";  /* said with its WINDOW new */
    }
    x_restore_focus(s);
}

static void x_event(struct bc_server *s, xcb_generic_event_t *ev)
{
    switch (ev->response_type & 0x7f) {
    case 0: {
        /* BadWindow is a window gone before our request about it (its
           WM_STATE at its unmap, a focus), and BadMatch on SetInputFocus
           one unmapped before the focus reached it: X's ordinary races,
           not said. */
        xcb_generic_error_t *e = (xcb_generic_error_t *)ev;
        if (e->error_code != XCB_WINDOW &&
            !(e->error_code == XCB_MATCH && e->major_code == XCB_SET_INPUT_FOCUS))
            logf_("X: error %u on request %u.%u (sequence %u, resource 0x%x)", e->error_code,
                  e->major_code, e->minor_code, e->sequence, e->resource_id);
        return;
    }
    case XCB_CREATE_NOTIFY:
        x_create_notify(s, (xcb_create_notify_event_t *)ev);
        return;
    case XCB_DESTROY_NOTIFY: {
        struct bc_xwin *w = x_window(s, ((xcb_destroy_notify_event_t *)ev)->window);
        if (w) x_window_free(s, w);
        return;
    }
    case XCB_MAP_REQUEST:
        x_map_request(s, (xcb_map_request_event_t *)ev);
        return;
    case XCB_MAP_NOTIFY: {
        xcb_map_notify_event_t *m = (xcb_map_notify_event_t *)ev;
        struct bc_xwin *w = x_window(s, m->window);
        if (w == NULL) return;
        w->override_redirect = m->override_redirect;
        /* An override-redirect window has no MapRequest: its properties
           (WM_TRANSIENT_FOR, its parent) are read at its MapNotify, which
           comes before Xwayland's WL_SURFACE_SERIAL for it. */
        if (w->override_redirect) x_read_properties(s, w);
        return;
    }
    case XCB_UNMAP_NOTIFY:
        x_unmap_notify(s, (xcb_unmap_notify_event_t *)ev);
        return;
    case XCB_CONFIGURE_REQUEST:
        x_configure_request(s, (xcb_configure_request_event_t *)ev);
        return;
    case XCB_CONFIGURE_NOTIFY:
        x_configure_notify(s, (xcb_configure_notify_event_t *)ev);
        return;
    case XCB_PROPERTY_NOTIFY:
        if (((xcb_property_notify_event_t *)ev)->window == s->x.dnd_window &&
            ((xcb_property_notify_event_t *)ev)->atom == s->x.atoms[BC_ATOM_BLIT_XDND_TIME]) {
            xdnd_time(s, ((xcb_property_notify_event_t *)ev)->time);
            return;
        }
        if (!x_xfer_property(s, (xcb_property_notify_event_t *)ev))
            x_property_notify(s, (xcb_property_notify_event_t *)ev);
        return;
    case XCB_SELECTION_REQUEST:
        x_selection_request(s, (xcb_selection_request_event_t *)ev);
        return;
    case XCB_SELECTION_NOTIFY:
        x_selection_notify(s, (xcb_selection_notify_event_t *)ev);
        return;
    case XCB_CLIENT_MESSAGE:
        x_client_message(s, (xcb_client_message_event_t *)ev);
        return;
    case XCB_FOCUS_IN:
        x_focus_in(s, (xcb_focus_in_event_t *)ev);
        return;
    default:
        if (s->x.randr_first && ((ev->response_type & 0x7f) == s->x.randr_first + XCB_RANDR_SCREEN_CHANGE_NOTIFY ||
                                 (ev->response_type & 0x7f) == s->x.randr_first + XCB_RANDR_NOTIFY))
            x_primary_apply(s);
        else if (s->x.xfixes_event && (ev->response_type & 0x7f) == s->x.xfixes_event + XCB_XFIXES_CURSOR_NOTIFY)
            x_cursor_notify(s, (xcb_xfixes_cursor_notify_event_t *)ev);
        else if (s->x.xfixes_first &&
                 (ev->response_type & 0x7f) == s->x.xfixes_first + XCB_XFIXES_SELECTION_NOTIFY)
            x_selection_owner(s, (xcb_xfixes_selection_notify_event_t *)ev);
        return;
    }
}

static void x_wm_stop(struct bc_server *s);

static int on_x_events(int fd, uint32_t mask, void *data)
{
    struct bc_server *s = data;
    xcb_generic_event_t *ev;
    int count = 0;
    (void)fd;
    if (s->x.conn == NULL) return 0;
    while ((ev = xcb_poll_for_event(s->x.conn)) != NULL) {
        x_event(s, ev);
        free(ev);
        ++count;
        if (s->x.conn == NULL) return 0;
    }
    if (xcb_connection_has_error(s->x.conn) || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
        logf_("X: the window manager's connection to Xwayland ended");
        x_wm_stop(s);
        return 0;
    }
    if (count) xcb_flush(s->x.conn);
    return count;
}

/* Every window forgotten (their pictures gone) and the connection closed. */
static void x_wm_stop(struct bc_server *s)
{
    while (!wl_list_empty(&s->x.windows)) {
        struct bc_xwin *w = wl_container_of(s->x.windows.next, w, link);
        x_window_free(s, w);
    }
    x_selections_stop(s);
    if (s->x.wm_source) wl_event_source_remove(s->x.wm_source);
    s->x.wm_source = NULL;
    if (s->x.restore) wl_event_source_remove(s->x.restore);
    s->x.restore = NULL;
    s->x.restore_due = s->x.restored = 0;
    s->x.focus_seq = 0;
    memset(s->x.focus_logged, 0, sizeof(s->x.focus_logged));
    memset(s->x.focus_hushed, 0, sizeof(s->x.focus_hushed));
    if (s->x.conn) xcb_disconnect(s->x.conn);
    s->x.conn = NULL;
    x_selections_gone(s);
    s->x.screen = NULL;
    s->x.focus = XCB_WINDOW_NONE;
    /* Atoms are the X server's: a new one names them afresh. */
    s->x.xfixes_event = 0;
    s->x.randr = 0;
    s->x.randr_first = 0;
    s->x.cursor[0] = '\0';
    s->x.cursor_shown = 0;
    memset(s->x.cursor_names, 0, sizeof(s->x.cursor_names));
    if (s->x.wm_fd >= 0) close(s->x.wm_fd);
    s->x.wm_fd = -1;
}

/* The window manager on its connection, once Xwayland is ready. Returns 0
   when it manages the display. */
static int x_wm_start(struct bc_server *s)
{
    xcb_connection_t *c;
    xcb_intern_atom_cookie_t cookies[BC_ATOMS];
    const xcb_query_extension_reply_t *ext;
    xcb_generic_error_t *error;
    uint32_t mask;
    xcb_atom_t supported[10];
    static const char name[] = "blit-compositor";
    int i;
    c = xcb_connect_to_fd(s->x.wm_fd, NULL);
    s->x.wm_fd = -1;  /* the connection's now, closed with it */
    if (xcb_connection_has_error(c)) {
        logf_("X: the window manager could not connect to Xwayland (xcb error %d)",
              xcb_connection_has_error(c));
        xcb_disconnect(c);
        return -1;
    }
    s->x.conn = c;
    s->x.screen = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_prefetch_extension_data(c, &xcb_composite_id);
    xcb_prefetch_extension_data(c, &xcb_xfixes_id);
    xcb_prefetch_extension_data(c, &xcb_res_id);
    xcb_prefetch_extension_data(c, &xcb_randr_id);
    for (i = 0; i < BC_ATOMS; ++i)
        cookies[i] = xcb_intern_atom(c, 0, (uint16_t)strlen(bc_atom_names[i]), bc_atom_names[i]);
    ext = xcb_get_extension_data(c, &xcb_composite_id);
    if (ext == NULL || !ext->present) {
        logf_("X: Xwayland has no Composite extension; no window manager");
        x_wm_stop(s);
        return -1;
    }
    /* Composite first: every top-level's pixels are its surface's. */
    xcb_composite_redirect_subwindows(c, s->x.screen->root, XCB_COMPOSITE_REDIRECT_MANUAL);
    /* FocusChange on the root: the focus leaving every window (x_focus_in). */
    mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
           XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_FOCUS_CHANGE;
    s->x.root_w = s->x.screen->width_in_pixels;
    s->x.root_h = s->x.screen->height_in_pixels;
    error = xcb_request_check(c, xcb_change_window_attributes_checked(c, s->x.screen->root,
                                                                      XCB_CW_EVENT_MASK, &mask));
    if (error) {
        logf_("X: another window manager holds the root (X error %u)", error->error_code);
        free(error);
        x_wm_stop(s);
        return -1;
    }
    for (i = 0; i < BC_ATOMS; ++i) {
        xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(c, cookies[i], NULL);
        s->x.atoms[i] = reply ? reply->atom : XCB_ATOM_NONE;
        free(reply);
    }
    ext = xcb_get_extension_data(c, &xcb_xfixes_id);
    if (ext && ext->present) {
        xcb_xfixes_query_version_reply_t *v =
            xcb_xfixes_query_version_reply(c, xcb_xfixes_query_version(c, XCB_XFIXES_MAJOR_VERSION,
                                                                        XCB_XFIXES_MINOR_VERSION), NULL);
        if (v) logf_("X: XFixes %u.%u", v->major_version, v->minor_version);
        /* Selection events (XFixes 1): X's owners of CLIPBOARD and PRIMARY. */
        s->x.xfixes_first = v && v->major_version >= 1 ? ext->first_event : 0;
        /* Cursor names (XFixes 2): CursorNotify when X's cursor changes. */
        s->x.xfixes_event = 0;
        if (v && v->major_version >= 2) {
            s->x.xfixes_event = ext->first_event;
            xcb_xfixes_select_cursor_input(c, s->x.screen->root, XCB_XFIXES_CURSOR_NOTIFY_MASK_DISPLAY_CURSOR);
        }
        free(v);
    }
    s->x.xres = 0;
    ext = xcb_get_extension_data(c, &xcb_res_id);
    if (ext && ext->present) {
        xcb_res_query_version_reply_t *v =
            xcb_res_query_version_reply(c, xcb_res_query_version(c, XCB_RES_MAJOR_VERSION,
                                                                  XCB_RES_MINOR_VERSION), NULL);
        s->x.xres = v && (v->server_major > 1 || (v->server_major == 1 && v->server_minor >= 2));
        free(v);
    }
    /* RandR 1.3: X's primary display (x_primary_apply), looked for again
       at each change of the outputs. */
    s->x.randr = 0;
    s->x.randr_first = 0;
    ext = xcb_get_extension_data(c, &xcb_randr_id);
    if (ext && ext->present) {
        xcb_randr_query_version_reply_t *v = xcb_randr_query_version_reply(c, xcb_randr_query_version(c, 1, 3), NULL);
        if (v && (v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 3))) {
            s->x.randr = 1;
            s->x.randr_first = ext->first_event;
            xcb_randr_select_input(c, s->x.screen->root,
                                   XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE |
                                       XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE);
        }
        free(v);
    }
    if (!s->x.randr) logf_("X: Xwayland has no RandR 1.3: X's primary display is not set");
    /* A window of its own: _NET_SUPPORTING_WM_CHECK, the selections a
       window manager and a compositing manager own (ICCCM 2.8, EWMH). */
    s->x.wm_window = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, s->x.wm_window, s->x.screen->root, 0, 0, 10, 10, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, s->x.screen->root_visual, 0, NULL);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->x.wm_window, s->x.atoms[BC_ATOM_NET_WM_NAME],
                        s->x.atoms[BC_ATOM_UTF8_STRING], 8, (uint32_t)strlen(name), name);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->x.screen->root,
                        s->x.atoms[BC_ATOM_NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW, 32, 1,
                        &s->x.wm_window);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->x.wm_window,
                        s->x.atoms[BC_ATOM_NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW, 32, 1,
                        &s->x.wm_window);
    supported[0] = s->x.atoms[BC_ATOM_NET_WM_STATE];
    supported[1] = s->x.atoms[BC_ATOM_NET_WM_STATE_FULLSCREEN];
    supported[2] = s->x.atoms[BC_ATOM_NET_WM_STATE_MAXIMIZED_VERT];
    supported[3] = s->x.atoms[BC_ATOM_NET_WM_STATE_MAXIMIZED_HORZ];
    supported[4] = s->x.atoms[BC_ATOM_NET_ACTIVE_WINDOW];
    supported[5] = s->x.atoms[BC_ATOM_NET_WM_MOVERESIZE];
    supported[6] = s->x.atoms[BC_ATOM_NET_WM_NAME];
    supported[7] = s->x.atoms[BC_ATOM_NET_SUPPORTING_WM_CHECK];
    supported[8] = s->x.atoms[BC_ATOM_NET_WM_STATE_FOCUSED];
    supported[9] = s->x.atoms[BC_ATOM_NET_WM_STATE_HIDDEN];
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->x.screen->root, s->x.atoms[BC_ATOM_NET_SUPPORTED],
                        XCB_ATOM_ATOM, 32, 10, supported);
    xcb_set_selection_owner(c, s->x.wm_window, s->x.atoms[BC_ATOM_WM_S0], XCB_CURRENT_TIME);
    xcb_set_selection_owner(c, s->x.wm_window, s->x.atoms[BC_ATOM_NET_WM_CM_S0], XCB_CURRENT_TIME);
    s->x.focus = XCB_WINDOW_NONE;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->x.screen->root,
                        s->x.atoms[BC_ATOM_NET_ACTIVE_WINDOW], XCB_ATOM_WINDOW, 32, 1, &s->x.focus);
    x_selections_start(s);
    x_adopt(s);
    s->x.primary_waiting_said = 0;
    x_primary_apply(s);
    xcb_flush(c);
    s->x.wm_source = wl_event_loop_add_fd(s->loop, xcb_get_file_descriptor(c), WL_EVENT_READABLE,
                                          on_x_events, s);
    s->x.restore = wl_event_loop_add_timer(s->loop, on_x_restore, s);
    /* Events xcb read while waiting for the replies above are in its
       queue, not the socket: checked after every dispatch. */
    if (s->x.wm_source) wl_event_source_check(s->x.wm_source);
    return 0;
}

/* ---- Xwayland, the process ---- */

/* Xwayland's -version text: its version, or -1 when it says none. */
static int x_version_of(const char *text, int *major, int *minor)
{
    const char *p = text;
    while ((p = strstr(p, "Version ")) != NULL) {
        p += 8;
        if (*p >= '0' && *p <= '9' && sscanf(p, "%d.%d", major, minor) == 2) return 0;
    }
    return -1;
}

/* Runs `path -version` and reads what it says (Xwayland says it on
   standard error), at most three seconds. */
static int x_version_text(const char *path, char *out, size_t size)
{
    int fd[2], status;
    size_t n = 0;
    pid_t pid;
    uint64_t until = now_us() + 3000000u;
    if (pipe2(fd, O_CLOEXEC) != 0) return -1;
    pid = fork();
    if (pid < 0) {
        close(fd[0]);
        close(fd[1]);
        return -1;
    }
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        dup2(fd[1], 1);
        dup2(fd[1], 2);
        execl(path, path, "-version", (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    while (n + 1 < size) {
        struct pollfd p;
        ssize_t got;
        uint64_t now = now_us();
        if (now >= until) break;
        p.fd = fd[0];
        p.events = POLLIN;
        if (poll(&p, 1, (int)((until - now) / 1000u) + 1) <= 0) break;
        got = read(fd[0], out + n, size - 1 - n);
        if (got <= 0) break;
        n += (size_t)got;
    }
    out[n] = '\0';
    close(fd[0]);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return 0;
}

/* The Xwayland to run: BLIT_COMPOSITOR_XWAYLAND's (a path, or a name on
   PATH), else `Xwayland` on PATH. */
static int x_find(const char *want, char *out, size_t size)
{
    const char *path = getenv("PATH"), *p, *end;
    if (strchr(want, '/')) {
        if (access(want, X_OK) != 0) return -1;
        snprintf(out, size, "%s", want);
        return 0;
    }
    for (p = path ? path : "/usr/bin:/bin"; *p; p = *end ? end + 1 : end) {
        end = strchr(p, ':');
        if (end == NULL) end = p + strlen(p);
        if (end > p && (size_t)snprintf(out, size, "%.*s/%s", (int)(end - p), p, want) < size &&
            access(out, X_OK) == 0)
            return 0;
    }
    return -1;
}

/* /tmp/.X11-unix as X expects it: ours or root's, and not one others can
   write into unless it is sticky. */
static int x_socket_dir(void)
{
    struct stat st;
    if (mkdir("/tmp/.X11-unix", 01777) == 0) chmod("/tmp/.X11-unix", 01777);
    else if (errno != EEXIST) return -1;
    if (lstat("/tmp/.X11-unix", &st) != 0 || !S_ISDIR(st.st_mode) ||
        (st.st_uid != 0 && st.st_uid != getuid()) ||
        (!(st.st_mode & S_ISVTX) && (st.st_mode & (S_IWGRP | S_IWOTH))))
        return -1;
    return 0;
}

static int x_listen(const char *path, int abstract)
{
    struct sockaddr_un addr;
    socklen_t len;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path + (abstract ? 1 : 0), path, strlen(path));
    len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (abstract ? 1 : 0) + strlen(path));
    if (!abstract) unlink(path);
    /* A backlog for the X programs that come before Xwayland is ready. */
    if (bind(fd, (struct sockaddr *)&addr, len) != 0 || listen(fd, 64) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* The first free display: its lock taken (a dead pid's taken over) and
   both its sockets bound. Returns its number, or -1. */
static int x_sockets(struct bc_server *s)
{
    int n;
    if (x_socket_dir() != 0) return -1;
    for (n = 0; n < BC_X_DISPLAYS; ++n) {
        char lock[32], path[32], pid[16];
        int fd = -1;
        snprintf(lock, sizeof(lock), "/tmp/.X%d-lock", n);
        snprintf(path, sizeof(path), "/tmp/.X11-unix/X%d", n);
        fd = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
        if (fd < 0) {
            /* Another's, unless its pid is dead. */
            char held[16] = { 0 };
            long other;
            int r = open(lock, O_RDONLY | O_CLOEXEC);
            if (r < 0) continue;
            if (read(r, held, sizeof(held) - 1) <= 0) held[0] = '\0';
            close(r);
            other = strtol(held, NULL, 10);
            if (other <= 0 || kill((pid_t)other, 0) == 0 || errno != ESRCH || unlink(lock) != 0)
                continue;
            fd = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
            if (fd < 0) continue;
        }
        snprintf(pid, sizeof(pid), "%10d\n", (int)getpid());
        if (write(fd, pid, 11) != 11) {
            close(fd);
            unlink(lock);
            continue;
        }
        close(fd);
        s->x.listen_fd[0] = x_listen(path, 1);
        s->x.listen_fd[1] = s->x.listen_fd[0] >= 0 ? x_listen(path, 0) : -1;
        if (s->x.listen_fd[1] < 0) {
            if (s->x.listen_fd[0] >= 0) close(s->x.listen_fd[0]);
            s->x.listen_fd[0] = -1;
            unlink(lock);
            continue;
        }
        return n;
    }
    return -1;
}

static void x_sockets_close(struct bc_server *s)
{
    char path[32];
    int k;
    for (k = 0; k < 2; ++k)
        if (s->x.listen_fd[k] >= 0) close(s->x.listen_fd[k]);
    s->x.listen_fd[0] = s->x.listen_fd[1] = -1;
    if (s->x.number < 0) return;
    snprintf(path, sizeof(path), "/tmp/.X11-unix/X%d", s->x.number);
    unlink(path);
    snprintf(path, sizeof(path), "/tmp/.X%d-lock", s->x.number);
    unlink(path);
}

/* Xwayland's Wayland connection is gone: its surfaces went with it. */
static void x_client_gone(struct wl_listener *listener, void *data)
{
    struct bc_server *s = wl_container_of(listener, s, x.client_gone);
    (void)data;
    wl_list_remove(&s->x.client_gone.link);
    wl_list_init(&s->x.client_gone.link);
    s->x.client = NULL;
    x_wm_stop(s);
    /* It ends itself without its compositor; SIGCHLD restarts it. */
    if (s->x.pid > 0) kill(s->x.pid, SIGTERM);
}

static int on_x_ready(int fd, uint32_t mask, void *data)
{
    struct bc_server *s = data;
    char buf[32];
    ssize_t got = (mask & WL_EVENT_READABLE) ? read(fd, buf, sizeof(buf) - 1) : 0;
    if (got > 0 && buf[got - 1] != '\n') return 0;  /* the rest of its line follows */
    wl_event_source_remove(s->x.ready_source);
    s->x.ready_source = NULL;
    close(s->x.ready_fd);
    s->x.ready_fd = -1;
    if (got <= 0) {
        logf_("X: Xwayland closed -displayfd without saying it is ready");
        return 0;  /* its SIGCHLD follows */
    }
    if (x_wm_start(s) != 0) {
        if (s->x.pid > 0) kill(s->x.pid, SIGTERM);
        return 0;
    }
    logf_("X: Xwayland ready on %s after %llu ms: window manager on (pid %d)", s->x.display,
          (unsigned long long)((now_us() - s->x.started_us) / 1000u), (int)s->x.pid);
    return 0;
}

/* Xwayland ended: its windows gone, and started again unless it keeps
   dying at once. */
static int on_x_child(int signal_number, void *data)
{
    struct bc_server *s = data;
    int status;
    pid_t pid;
    uint64_t lived;
    (void)signal_number;
    if (s->x.pid <= 0 || (pid = waitpid(s->x.pid, &status, WNOHANG)) != s->x.pid) return 0;
    s->x.pid = 0;
    if (WIFEXITED(status)) logf_("X: Xwayland exited with status %d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status)) logf_("X: Xwayland was killed by signal %d", WTERMSIG(status));
    x_wm_stop(s);
    if (s->x.ready_source) wl_event_source_remove(s->x.ready_source);
    s->x.ready_source = NULL;
    if (s->x.ready_fd >= 0) close(s->x.ready_fd);
    s->x.ready_fd = -1;
    if (s->x.client) wl_client_destroy(s->x.client);
    if (s->x.stopping) return 0;
    lived = now_us() - s->x.started_us;
    s->x.quick_deaths = lived < BC_X_QUICK_US ? s->x.quick_deaths + 1 : 0;
    if (s->x.quick_deaths >= BC_X_QUICK_LIMIT) {
        logf_("X: Xwayland died within %llu s of its start %d times in a row: X programs are off "
              "until the compositor restarts", BC_X_QUICK_US / 1000000ull, s->x.quick_deaths);
        x_sockets_close(s);
        s->x.on = 0;
        /* A desktop that connects from here on is told X is off. */
        snprintf(s->x.display, sizeof(s->x.display), "-");
        return 0;
    }
    logf_("X: starting Xwayland again on %s", s->x.display);
    wl_event_source_timer_update(s->x.restart, s->x.quick_deaths ? 1000 * s->x.quick_deaths : 100);
    return 0;
}

static int on_x_restart(void *data)
{
    struct bc_server *s = data;
    if (s->x.on && !s->x.stopping && s->x.pid == 0 && x_launch(s) != 0)
        wl_event_source_timer_update(s->x.restart, 2000);
    return 0;
}

/* Xwayland started on the display: its Wayland client made of a
   socketpair, its window manager's connection, its ready pipe. */
static int x_launch(struct bc_server *s)
{
    int wl[2] = { -1, -1 }, wm[2] = { -1, -1 }, ready[2] = { -1, -1 };
    int log_fd = -1;                  /* the log, for Xwayland's stdout and stderr */
    pid_t pid;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wl) != 0 ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wm) != 0 || pipe2(ready, O_CLOEXEC) != 0) {
        logf_("X: Xwayland not started: %s", strerror(errno));
        goto fail;
    }
    s->x.client = wl_client_create(s->display, wl[0]);
    if (s->x.client == NULL) {
        logf_("X: Xwayland not started: no Wayland client for it");
        goto fail;
    }
    wl[0] = -1;  /* the client's */
    s->x.client_gone.notify = x_client_gone;
    wl_client_add_destroy_listener(s->x.client, &s->x.client_gone);
    s->x.started_us = now_us();
    log_fd = logq_dup_fd();
    if (log_fd < 0 && s->log) log_fd = fcntl(fileno(s->log), F_DUPFD_CLOEXEC, 0);
    pid = fork();
    if (pid < 0) {
        logf_("X: Xwayland not started: fork: %s", strerror(errno));
        wl_client_destroy(s->x.client);
        goto fail;
    }
    if (pid == 0) {
        /* The descriptors it is given at 3 to 7 and no other; the signals
           libwayland blocks for its signalfd, and SIGPIPE, as they were. */
        int given[5], k, fd;
        char display[16];
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL);
        if (log_fd >= 0) {
            dup2(log_fd, 1);
            dup2(log_fd, 2);
        }
        given[0] = s->x.listen_fd[0];
        given[1] = s->x.listen_fd[1];
        given[2] = wm[1];
        given[3] = wl[1];
        given[4] = ready[1];
        for (k = 0; k < 5; ++k)
            if ((given[k] = fcntl(given[k], F_DUPFD, 64)) < 0) _exit(127);
        for (k = 0; k < 5; ++k)
            if (dup2(given[k], 3 + k) < 0) _exit(127);
        if (close_range(8, ~0u, 0) != 0)
            for (fd = 8; fd < 65536; ++fd) close(fd);
        setenv("WAYLAND_SOCKET", "6", 1);
        unsetenv("WAYLAND_DISPLAY");
        snprintf(display, sizeof(display), ":%d", s->x.number);
        execl(s->x.path, "Xwayland", display, "-rootless", "-listenfd", "3", "-listenfd", "4", "-wm", "5",
              "-displayfd", "7", (char *)NULL);
        _exit(127);
    }
    close(wl[1]);
    close(wm[1]);
    close(ready[1]);
    if (log_fd >= 0) close(log_fd);
    s->x.pid = pid;
    s->x.wm_fd = wm[0];
    s->x.ready_fd = ready[0];
    s->x.ready_source = wl_event_loop_add_fd(s->loop, ready[0], WL_EVENT_READABLE, on_x_ready, s);
    logf_("X: Xwayland %s started on %s, pid %d", s->x.path, s->x.display, (int)pid);
    return 0;
fail:
    if (wl[0] >= 0) close(wl[0]);
    if (wl[1] >= 0) close(wl[1]);
    if (wm[0] >= 0) close(wm[0]);
    if (wm[1] >= 0) close(wm[1]);
    if (ready[0] >= 0) close(ready[0]);
    if (ready[1] >= 0) close(ready[1]);
    if (log_fd >= 0) close(log_fd);
    return -1;
}

/* ---- xwayland_shell_v1: Xwayland's surfaces, for its client only ---- */

static void xwl_surface_set_serial(struct wl_client *client, struct wl_resource *resource,
                                   uint32_t lo, uint32_t hi)
{
    struct bc_surface *sf = wl_resource_get_user_data(resource);
    uint64_t serial = (uint64_t)hi << 32 | lo;
    (void)client;
    if (sf == NULL) return;
    if (serial == 0) {
        wl_resource_post_error(resource, XWAYLAND_SURFACE_V1_ERROR_INVALID_SERIAL, "serial 0");
        return;
    }
    if (sf->xwl_serial || sf->xwl_pending) {
        wl_resource_post_error(resource, XWAYLAND_SURFACE_V1_ERROR_ALREADY_ASSOCIATED,
                               "the surface already has a serial");
        return;
    }
    sf->xwl_pending = serial;
}

static void xwl_surface_destroyed(struct wl_resource *resource)
{
    struct bc_surface *sf = wl_resource_get_user_data(resource);
    /* The association stands (xwayland-shell); only the object goes. */
    if (sf) sf->xwl = NULL;
}

static const struct xwayland_surface_v1_interface xwl_surface_impl = {
    .set_serial = xwl_surface_set_serial,
    .destroy = bc_destroy_request,
};

static void shell_get_xwayland_surface(struct wl_client *client, struct wl_resource *resource,
                                       uint32_t id, struct wl_resource *surface_resource)
{
    struct bc_server *s = wl_resource_get_user_data(resource);
    struct bc_surface *sf = wl_resource_get_user_data(surface_resource);
    struct wl_resource *r;
    if (sf->role != BC_ROLE_NONE || sf->xdg || sf->sub) {
        wl_resource_post_error(resource, XWAYLAND_SHELL_V1_ERROR_ROLE, "the surface already has a role");
        return;
    }
    r = wl_resource_create(client, &xwayland_surface_v1_interface, wl_resource_get_version(resource), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &xwl_surface_impl, sf, xwl_surface_destroyed);
    sf->role = BC_ROLE_XWAYLAND;
    sf->xwl = r;
    wl_list_insert(&s->x.surfaces, &sf->xwl_link);
}

static const struct xwayland_shell_v1_interface xwl_shell_impl = {
    .destroy = bc_destroy_request,
    .get_xwayland_surface = shell_get_xwayland_surface,
};

static void bind_xwayland_shell(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct bc_server *s = data;
    struct wl_resource *r;
    if (client != s->x.client) {
        wl_client_post_implementation_error(client, "xwayland_shell_v1 is Xwayland's only");
        return;
    }
    r = wl_resource_create(client, &xwayland_shell_v1_interface, (int)version, id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &xwl_shell_impl, s, NULL);
}

/* xwayland_shell_v1 is shown only to the Xwayland the compositor started. */
static bool x_global_filter(const struct wl_client *client, const struct wl_global *global, void *data)
{
    struct bc_server *s = data;
    return global != s->x.shell || (s->x.client != NULL && client == s->x.client);
}

/* X programs on, or off with the reason said once. */
static void x_off(struct bc_server *s, const char *why)
{
    logf_("X: X programs are off: %s; the compositor serves Wayland programs only", why);
    snprintf(s->x.display, sizeof(s->x.display), "-");
}

static void x_init(struct bc_server *s, int x11)
{
    const char *want = getenv("BLIT_COMPOSITOR_XWAYLAND");
    char text[4096], why[512];
    int major = 0, minor = 0;
    s->x.number = -1;
    s->x.listen_fd[0] = s->x.listen_fd[1] = -1;
    s->x.wm_fd = s->x.ready_fd = -1;
    s->x.focus = XCB_WINDOW_NONE;
    wl_list_init(&s->x.surfaces);
    wl_list_init(&s->x.windows);
    wl_list_init(&s->x.xfers);
    wl_list_init(&s->x.client_gone.link);
    snprintf(s->x.display, sizeof(s->x.display), "-");
    if (!x11) {
        x_off(s, "turned off (--x11 off: the desktop's X11 Programs setting)");
        return;
    }
    if (x_find(want && *want ? want : "Xwayland", s->x.path, sizeof(s->x.path)) != 0) {
        snprintf(why, sizeof(why), "%s not found%s", want && *want ? want : "Xwayland",
                 want && *want && strchr(want, '/') ? "" : " on PATH");
        x_off(s, why);
        return;
    }
    if (x_version_text(s->x.path, text, sizeof(text)) != 0 ||
        x_version_of(text, &major, &minor) != 0) {
        snprintf(why, sizeof(why), "%s -version said no version (\"%.80s\")", s->x.path, text);
        x_off(s, why);
        return;
    }
    if (major < 23 || (major == 23 && minor < 1)) {
        snprintf(why, sizeof(why), "%s is Xwayland %d.%d; Blit needs 23.1 or later "
                 "(xwayland_shell_v1)", s->x.path, major, minor);
        x_off(s, why);
        return;
    }
    s->x.number = x_sockets(s);
    if (s->x.number < 0) {
        x_off(s, "no free X display from :0 to :32 (/tmp/.X<n>-lock, /tmp/.X11-unix)");
        return;
    }
    snprintf(s->x.display, sizeof(s->x.display), ":%d", s->x.number);
    s->x.shell = wl_global_create(s->display, &xwayland_shell_v1_interface,
                                  BC_VERSION(1, xwayland_shell_v1_interface), s, bind_xwayland_shell);
    s->x.child = wl_event_loop_add_signal(s->loop, SIGCHLD, on_x_child, s);
    s->x.restart = wl_event_loop_add_timer(s->loop, on_x_restart, s);
    if (s->x.shell == NULL || s->x.child == NULL || s->x.restart == NULL) {
        x_sockets_close(s);
        x_off(s, "could not set up for Xwayland");
        return;
    }
    wl_display_set_global_filter(s->display, x_global_filter, s);
    s->x.on = 1;
    logf_("X: Xwayland %d.%d (%s) for X programs on DISPLAY=%s", major, minor, s->x.path, s->x.display);
    if (x_launch(s) != 0) wl_event_source_timer_update(s->x.restart, 2000);
}

/* The compositor's end: Xwayland ended, the display given back. */
static void x_finish(struct bc_server *s)
{
    int k;
    s->x.stopping = 1;
    x_wm_stop(s);
    if (s->x.ready_source) wl_event_source_remove(s->x.ready_source);
    s->x.ready_source = NULL;
    if (s->x.ready_fd >= 0) close(s->x.ready_fd);
    s->x.ready_fd = -1;
    if (s->x.client) wl_client_destroy(s->x.client);
    if (s->x.pid > 0) {
        int status;
        kill(s->x.pid, SIGTERM);
        for (k = 0; k < 100 && waitpid(s->x.pid, &status, WNOHANG) == 0; ++k) {
            struct timespec ts = { 0, 10000000 };
            nanosleep(&ts, NULL);
        }
        if (k == 100) {
            kill(s->x.pid, SIGKILL);
            waitpid(s->x.pid, &status, 0);
        }
        s->x.pid = 0;
    }
    if (s->x.restart) wl_event_source_remove(s->x.restart);
    if (s->x.child) wl_event_source_remove(s->x.child);
    s->x.restart = s->x.child = NULL;
    x_sockets_close(s);
}

/* The next try after an ENOTSUP: each window's kept frame as FRM3 again,
   and later frames FRM3 too. Refused again, the wait doubles (frame_refused);
   taken, Blit's release of one ends the refusals (BC_LINE_RELEASE). */
static int on_offer_retry(void *data)
{
    struct bc_server *s = data;
    struct bc_xdg *x;
    if (s->link != BC_LINK_UP || !s->wire.refused) return 0;
    s->wire.refused = 0;
    s->wire.retry_sequence = s->wire.sequence;
    wl_list_for_each(x, &s->windows, link) {
        struct bc_hold *h;
        if (x->id == 0) continue;
        wl_list_for_each(h, &s->holds, link)
            if (h->id == x->id && h->sequence == 0) {
                window_resend(x);
                break;
            }
    }
    return 0;
}

/* `FRAME error <id> <code>`. Replies come in the order frames are
   read and an accepted frame gets none, so a refusal is the newest frame
   of the picture -- an FRM3 still held, unless an FRM1 went after it
   (a producer's rule, ADR 0223). ENOTSUP (Blit cannot import now, as while
   it rebuilds its outputs) copies that frame as FRM1, or keeps it as the
   window's newest frame when it cannot be copied, and every later dmabuf
   frame the same way until the next try sends the kept ones as FRM3
   again (on_offer_retry); any other code gives the buffer back unshown. */
static void frame_refused(struct bc_server *s, uint32_t id, const char *code)
{
    struct bc_hold *h, *newest = NULL;
    struct bc_xdg *x = window_by_id(s, id);
    wl_list_for_each(h, &s->holds, link)
        if (h->id == id && (newest == NULL || h->sequence > newest->sequence)) newest = h;
    if (newest == NULL || (x && newest->sequence < x->last_copy)) {
        logf_("a frame of %u was refused: %s", id, code);
        return;
    }
    ++s->wire.dmabuf_refused;
    if (strcmp(code, "ENOTSUP") == 0) {
        ++s->wire.refused_run;
        if (!s->wire.refused) {
            if (s->wire.refused_us == 0) {
                s->wire.refused_us = now_us();
                s->wire.retry_ms = BC_RETRY_FIRST_MS;
                logf_("Blit cannot import dmabuf frames now (ENOTSUP): copying or keeping each "
                      "window's newest, FRM3 again in %u ms", s->wire.retry_ms);
            } else if (s->wire.retry_ms < BC_RETRY_MAX_MS) {
                s->wire.retry_ms = s->wire.retry_ms * 2 > BC_RETRY_MAX_MS ? BC_RETRY_MAX_MS
                                                                         : s->wire.retry_ms * 2;
            }
            s->wire.refused = 1;
            wl_event_source_timer_update(s->offer_retry, (int)s->wire.retry_ms);
        }
        if (x && newest->buffer && !dmabuf_copyable(newest->buffer)) {
            keep_newest(x, newest);
            frames_taken(x->surface);
            return;
        }
        if (x && newest->buffer && dmabuf_copy(x, newest->buffer) != 0)
            logf_("window %u: the refused dmabuf frame is not shown: %s", id, s->wire.last_error);
    } else {
        logf_("window %u: a dmabuf frame was refused %s, not shown", id, code);
    }
    hold_end(newest);
    /* The newest frame is settled either way: the client may draw again. */
    if (x) frames_taken(x->surface);
}

static void handle_line(struct bc_server *s, const char *line)
{
    BcLine l;
    struct bc_xdg *x;
    switch (bc_parse_line(line, &l)) {
    case BC_LINE_SIZE:
        x = window_by_id(s, l.id);
        if (!window_is_toplevel(x)) {
            logf_("WINDOW size for %u, which is no toplevel here", l.id);
            return;
        }
        /* The same size and states as the desktop's last line for it: no
           change, so no reconfigure -- each one made the program draw a
           new frame (the desktop re-sent unchanged lines while a window
           was moved). The first line for a window is always applied. */
        if (x->size_told && x->size_w == l.width && x->size_h == l.height &&
            x->size_fullscreen == l.fullscreen && x->size_maximized == l.maximized &&
            x->size_activated == l.activated && x->size_tiled == l.tiled &&
            x->size_minimized == l.minimized)
            return;
        /* What the desktop takes away the program has no more, also when it
           did not ask: a game whose full screen the desktop ended asks
           again, and was not heard while it was still counted as having
           it. */
        if (x->size_fullscreen && !l.fullscreen) x->fullscreen = 0;
        if (x->size_maximized && !l.maximized) x->maximize = 0;
        x->size_told = 1;
        x->size_w = l.width;
        x->size_h = l.height;
        x->size_fullscreen = l.fullscreen;
        x->size_maximized = l.maximized;
        x->size_activated = l.activated;
        x->size_tiled = l.tiled;
        x->size_minimized = l.minimized;
        /* Activated: a program's ask is answered, the next one is said
           (window_ask_activate). */
        if (l.activated) x->asked = 0;
        /* The desktop took the window's focus away: so does the keyboard. */
        if (!l.activated && x->surface && s->kbd_focus == x->surface) keyboard_focus(s, NULL);
        /* A program with a text input (ADR 0233) is given the keyboard when
           activated, not at its first key: its field is enabled before
           that key, so the input method has the first key too. */
        if (l.activated && x->surface && ime_has_text_input(s, x->surface))
            keyboard_focus(s, keyboard_target(s, x));
        logf_("window %u: size %dx%d%s%s%s%s", l.id, l.width, l.height,
              l.fullscreen ? " fullscreen" : "", l.maximized ? " maximized" : "",
              l.activated ? " activated" : "", l.minimized ? " minimized" : "");
        window_configure(x);
        return;
    case BC_LINE_OUTPUT:
        x = window_by_id(s, l.id);
        if (!window_is_toplevel(x)) {
            logf_("WINDOW output for %u, which is no toplevel here", l.id);
            return;
        }
        if (s->layout && l.name[0] != '\0' && output_named(s, l.name) != NULL) {
            /* The display by its name (0.3.88): two of one mode told apart. */
            struct bc_output *o = output_named(s, l.name);
            logf_("window %u: display %s", l.id, o->name);
            window_move_output(s, x, o);
        } else if (s->layout) {
            /* A display of the layout, by its mode (output_for_display_mode):
               a desktop that names no display, or one not in the layout. */
            int several;
            struct bc_output *o = output_for_display_mode(s, x, l.width, l.height, l.refresh_mhz, &several);
            if (o == NULL) {
                logf_("window %u: no display of %dx%d in the layout; it stays on %s", l.id, l.width, l.height,
                      x->output ? x->output->name : "none");
                return;
            }
            if (several)
                logf_("window %u: %d displays are %dx%d at %u mHz (WINDOW output names a mode, not a display): "
                      "on %s", l.id, several, l.width, l.height, l.refresh_mhz, o->name);
            else
                logf_("window %u: display %s", l.id, o->name);
            window_move_output(s, x, o);
        } else {
            struct bc_output *o = output_for_mode(s, l.width, l.height, l.refresh_mhz);
            if (o == NULL) {
                logf_("window %u: no output for %dx%d at %u mHz", l.id, l.width, l.height,
                      l.refresh_mhz);
                return;
            }
            logf_("window %u: output %dx%d at %u mHz", l.id, l.width, l.height, l.refresh_mhz);
            window_move_output(s, x, o);
        }
        return;
    case BC_LINE_LAYOUT:
        layout_line(s, &l);
        return;
    case BC_LINE_LAYOUT_END:
        layout_end(s);
        return;
    case BC_LINE_PRIMARY:
        layout_primary(s, l.name);
        return;
    case BC_LINE_TEACHDONE:
        ime_teachdone(s, l.id, l.on);
        return;
    case BC_LINE_CLOSE:
        x = window_by_id(s, l.id);
        if (window_is_toplevel(x)) {
            logf_("window %u: close", l.id);
            window_close(x);
        } else if (window_is_popup(x)) {
            popup_close(x);
        } else {
            logf_("WINDOW close for %u, which is no window here", l.id);
        }
        return;
    case BC_LINE_LOCK:
        constraints_hold(s, l.id, l.on);
        return;
    case BC_LINE_QUIT:
        /* The person quit the desktop: every program ends now, and no
           desktop is waited for. */
        logf_("WINDOW quit 0: the desktop is quitting; ending every program");
        s->quit = 1;
        s->status = 0;
        wl_display_terminate(s->display);
        return;
    case BC_LINE_ERROR_WINDOW:
        logf_("the desktop refused a WINDOW line for %u: %s", l.id, l.code);
        return;
    case BC_LINE_ERROR:
        frame_refused(s, l.id, l.code);
        return;
    case BC_LINE_RELEASE: {
        struct bc_hold *h;
        wl_list_for_each(h, &s->holds, link)
            if (h->id == l.id && h->sequence == l.sequence) {
                struct bc_hold *other;
                ++s->wire.dmabuf_released;
                if (s->wire.refused_us != 0 && !s->wire.refused && l.sequence > s->wire.retry_sequence) {
                    logf_("Blit imports dmabuf frames again, %llu ms after it could not: %lu refused "
                          "meanwhile, each window's newest kept and sent",
                          (unsigned long long)((now_us() - s->wire.refused_us) / 1000), s->wire.refused_run);
                    s->wire.refused_us = 0;
                    s->wire.refused_run = 0;
                    s->wire.retry_ms = 0;
                }
                hold_end(h);
                /* Blit drew a newer frame of the window: it is taken. */
                wl_list_for_each(other, &s->holds, link)
                    if (other->id == l.id && other->sequence > l.sequence) {
                        x = window_by_id(s, l.id);
                        if (x) frames_taken(x->surface);
                        break;
                    }
                return;
            }
        /* A frame given back already, its picture gone. */
        return;
    }
    case BC_LINE_OTHER:
        if (strncmp(line, "INPUT error ", 12) == 0)
            logf_("Blit refused or ended an input route: %.60s", line);
        return;
    case BC_LINE_OK_WINDOW:
        return;
    case BC_LINE_CLIP_OFFER:
    case BC_LINE_CLIP_READ:
    case BC_LINE_CLIP_CLEAR:
    case BC_LINE_CLIP_DROP:
    case BC_LINE_CLIP_DRAG:
    case BC_LINE_CLIP_LEAVE:
    case BC_LINE_CLIP_DRAGEND:
        clip_desktop_line(s, &l);
        return;
    default:
        logf_("an unknown line from the channel: %.80s", line);
        return;
    }
}

static void channel_lost(struct bc_server *s, const char *why);

static int on_frame_socket(int fd, uint32_t mask, void *data)
{
    struct bc_server *s = data;
    char buf[1024];
    for (;;) {
        /* A packet's descriptor (CLIP read's pipe) is its line's. */
        char control[CMSG_SPACE(4 * sizeof(int))];
        struct iovec iov = { buf, sizeof(buf) - 1 };
        struct msghdr msg;
        struct cmsghdr *cmsg;
        ssize_t got;
        char *line, *next;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        got = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            channel_lost(s, got == 0 ? "closed" : strerror(errno));
            return 0;
        }
        for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            int n, k, passed;
            if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) continue;
            n = (int)((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (k = 0; k < n; ++k) {
                memcpy(&passed, CMSG_DATA(cmsg) + (size_t)k * sizeof(int), sizeof(int));
                if (s->line_fd < 0) s->line_fd = passed;
                else close(passed);
            }
        }
        buf[got] = '\0';
        for (line = buf; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = '\0';
            handle_line(s, line);
            if (s->quit) break;
        }
        /* A descriptor no line took is closed. */
        if (s->line_fd >= 0) {
            close(s->line_fd);
            s->line_fd = -1;
        }
        if (s->quit) return 0;
    }
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) channel_lost(s, "hung up");
    return 0;
}

/* ---- restart: surviving the loss of the frame channel ----

   docs/api.md, "Programs survive a desktop restart". When the channel
   closes (a Restart Desktop execs the desktop, which serves the same socket
   and token again), the compositor keeps every client and window, the
   Wayland socket and the input socket, and:

   - stops sending: each window's newest frame is kept and only it -- the
     copy of a wl_shm (or copied dmabuf) frame, or the dmabuf buffer itself,
     held (a hold of sequence 0) while every older one is given back at
     once, so a program drawing on does not stall on a full pool;
   - answers frame callbacks at the window's output refresh, as if each
     frame were taken (presentation feedback `discarded`: nothing is shown);
   - ends what the desktop's holds gave: an active pointer lock or
     confinement is unlocked or unconfined, as at the desktop's `off` (a
     oneshot one spent); Blit's input routes end with the desktop's channel
     and their sockets close (each releasing what it held);
   - dials the same socket and token again after 50 ms, then 100, 200 ...
     at most a second apart, never blocking the event loop (the hello's
     answer is read from it, waited for at most BC_HELLO_MS), until a peer
     answers `OK` with window=1 (one that answers without it, Blit reached
     directly, is let go and dialed again), for at most BC_RECONNECT_MS --
     BLIT_COMPOSITOR_RECONNECT_MS, for gates only, shortens it -- after
     which it ends its programs as before, status 1.

   On a new channel it says `WINDOW display` again, then announces every
   window again with the same id and its last state, in creation order:
   each toplevel's `WINDOW new` (its parent when that was announced before
   it, else `WINDOW parent` after every toplevel), `title`, `appid`,
   `limits`, `decor`, `fullscreen`, `maximize` and `INPUT sock`, and `WINDOW
   hide` for one its program unmapped; each popup's `WINDOW popup`; then
   each shown window's newest frame; then every pointer constraint still
   wanted, `WINDOW lock`. A window keeps its configure until the desktop
   sizes it again: the next comes with the desktop's `WINDOW size`. */

#define BC_RECONNECT_MS 60000u
#define BC_BACKOFF_FIRST_MS 50u
#define BC_BACKOFF_MAX_MS 1000u
#define BC_HELLO_MS 3000u

static uint32_t reconnect_elapsed_ms(struct bc_server *s)
{
    return (uint32_t)((now_us() - s->lost_us) / 1000u);
}

static void dial_end(struct bc_server *s)
{
    if (s->dial_source) wl_event_source_remove(s->dial_source);
    s->dial_source = NULL;
    if (s->dial_fd >= 0) close(s->dial_fd);
    s->dial_fd = -1;
}

/* The next attempt after the backoff, no later than the bound. */
static void redial_later(struct bc_server *s)
{
    uint32_t elapsed = reconnect_elapsed_ms(s), wait = s->backoff_ms;
    if (elapsed < s->bound_ms && wait > s->bound_ms - elapsed) wait = s->bound_ms - elapsed;
    s->backoff_ms = s->backoff_ms * 2 > BC_BACKOFF_MAX_MS ? BC_BACKOFF_MAX_MS : s->backoff_ms * 2;
    wl_event_source_timer_update(s->redial, wait > 0 && elapsed < s->bound_ms ? (int)wait : 1);
}

static void dial_failed(struct bc_server *s, const char *why)
{
    ++s->attempts;
    if (strcmp(why, s->dial_error) != 0) {
        logf_("reconnect: %s (attempt %u, %u ms after the loss); trying again", why, s->attempts,
              reconnect_elapsed_ms(s));
        snprintf(s->dial_error, sizeof(s->dial_error), "%s", why);
    }
    redial_later(s);
}

/* The newest frame of window `x`, sent again on the new channel: the kept
   dmabuf as FRM3 (or a copy, for a peer that does not import), else the
   kept copy as FRM1. */
static void window_resend(struct bc_xdg *x)
{
    struct bc_server *s = x->server;
    struct bc_hold *h, *kept = NULL;
    view_say(x);
    wl_list_for_each(h, &s->holds, link)
        if (h->id == x->id && h->sequence == 0) kept = h;
    if (kept) {
        struct bc_dmabuf *b = kept->buffer;
        if (b && s->wire.dmabuf && !s->wire.refused) {
            uint64_t seq = bc_wire_send_dmabuf(&s->wire, x->id, (uint32_t)b->width, (uint32_t)b->height,
                                               b->format, b->modifier, b->planes, b->fds,
                                               b->offsets, b->strides);
            if (seq != 0) {
                kept->sequence = seq;
                return;
            }
            logf_("window %u: its newest FRM3 not sent again (%s); copying", x->id, s->wire.last_error);
        }
        /* Refused now and not copyable: kept for the next try. */
        if (b && s->wire.dmabuf && s->wire.refused && !dmabuf_copyable(b)) return;
        if (b && dmabuf_copy(x, b) != 0)
            logf_("window %u: its newest dmabuf frame not shown again: %s", x->id, s->wire.last_error);
        hold_end(kept);
        return;
    }
    if (x->kept.fd < 0) return;
    if (bc_wire_send_frm1(&s->wire, x->id, &x->kept) == 0) x->last_copy = s->wire.sequence;
    else logf_("window %u: its newest frame not sent again: %s", x->id, s->wire.last_error);
}

/* Every window again, with its last state, to the desktop that answered. */
static void reannounce(struct bc_server *s)
{
    BcWire *w = &s->wire;
    struct bc_xdg *x;
    struct bc_constraint *c;
    int windows = 0, frames = 0;
    bc_wire_line(w, "WINDOW display %s %s", s->socket_name, s->x.display);
    send_states(w);
    wl_list_for_each(x, &s->windows, link) {
        x->replay = 0;
        x->view_said = 0;     /* a new desktop has every picture at its pixels */
    }
    /* Toplevels of either kind in creation order (the list is newest first). */
    wl_list_for_each_reverse(x, &s->windows, link) {
        if (!window_is_toplevel(x)) continue;
        if (x->id == 0) {
            /* Never announced: the peer before had no window=1. */
            if (x->initial) announce_toplevel(x);
            if (x->id) x->replay = 1;
            continue;
        }
        if (x->parent && x->parent->id && !x->parent->replay) {
            announce_hints(x, 0);
            x->replay = 2;
        } else {
            announce_hints(x, xdg_parent_id(x));
            x->replay = 1;
        }
        if (x->hidden) bc_wire_line(w, "WINDOW hide %u", x->id);
        ++windows;
    }
    wl_list_for_each_reverse(x, &s->windows, link)
        if (x->replay == 2) bc_wire_line(w, "WINDOW parent %u %d", x->id, xdg_parent_id(x));
    /* Popups, after their parents. */
    wl_list_for_each_reverse(x, &s->windows, link) {
        struct bc_xdg *p = x->parent;
        if (!window_is_popup(x) || p == NULL || p->id == 0) continue;
        if (x->id == 0) {
            if (x->initial) announce_popup(x);
            continue;
        }
        popup_say(x);
        if (x->hidden) bc_wire_line(w, "WINDOW hide %u", x->id);
        ++windows;
    }
    /* Each top-level's and popup's subsurfaces, after the popups. */
    wl_list_for_each(x, &s->windows, link) x->sub_shown = x->subsurface ? 0 : x->sub_shown;
    wl_list_for_each_reverse(x, &s->windows, link)
        if ((window_is_toplevel(x) || window_is_popup(x)) && x->id) windows += subs_show(x, NULL, 0);
    /* Each shown window's newest frame. */
    wl_list_for_each_reverse(x, &s->windows, link)
        if (x->id && x->mapped && (!x->subsurface || x->sub_shown)) {
            uint64_t before = w->sequence;
            window_resend(x);
            if (w->sequence != before) ++frames;
        }
    /* The pointer constraints still wanted, asked again. */
    wl_list_for_each(c, &s->constraints, link) constraint_ask(c);
    logf_("reconnect: %d windows announced again, %d frames sent again", windows, frames);
    /* The programs' selections, offered to the new desktop. */
    clip_channel(s, 1);
}

/* The new channel is up: the desktop's (window=1). */
static void channel_up(struct bc_server *s, BcWire *answered)
{
    /* The dmabuf formats offered to clients are the first hello's: a desktop
       that answers others gets copies (FRM1), as a peer that does not
       import would. */
    if (answered->dmabuf && (s->format_table_fd < 0 || answered->format_count != s->wire.format_count ||
                             memcmp(answered->formats, s->wire.formats,
                                    sizeof(BcFormat) * (size_t)s->wire.format_count) != 0)) {
        if (s->format_table_fd >= 0)
            logf_("reconnect: the desktop's dmabuf formats are not the first hello's: copying dmabuf frames");
        answered->dmabuf = 0;
    }
    if (s->format_table_fd >= 0) {
        memcpy(answered->formats, s->wire.formats, sizeof(answered->formats));
        answered->format_count = s->wire.format_count;
    }
    s->wire = *answered;
    s->link = BC_LINK_UP;
    s->frame_source = wl_event_loop_add_fd(s->loop, s->wire.fd, WL_EVENT_READABLE, on_frame_socket, s);
    wl_event_source_timer_update(s->redial, 0);
    logf_("reconnect: frame channel %s again after %u ms, %u attempts: %s", s->frame_socket,
          reconnect_elapsed_ms(s), s->attempts + 1, s->wire.answer);
    reannounce(s);
}

static int on_dial_answer(int fd, uint32_t mask, void *data)
{
    struct bc_server *s = data;
    BcWire answered = s->wire;
    (void)mask;
    wl_event_source_remove(s->dial_source);
    s->dial_source = NULL;
    s->dial_fd = -1;
    /* Read into a copy: an answer that is not taken changes nothing. */
    if (bc_wire_answer(&answered, fd) != 0) {
        dial_failed(s, answered.last_error);
        return 0;
    }
    if (!answered.window) {
        close(fd);
        dial_failed(s, "the peer answered without window=1");
        return 0;
    }
    channel_up(s, &answered);
    return 0;
}

static int on_redial(void *data)
{
    struct bc_server *s = data;
    uint32_t elapsed, wait = BC_HELLO_MS;
    int fd;
    if (s->link == BC_LINK_UP || s->quit) return 0;
    if (s->dial_fd >= 0) {
        dial_end(s);
        dial_failed(s, "no answer to the hello");
        return 0;
    }
    elapsed = reconnect_elapsed_ms(s);
    if (elapsed >= s->bound_ms) {
        logf_("reconnect: no desktop answered with window=1 within %u ms of the frame channel's loss "
              "(%u attempts): ending its programs", s->bound_ms, s->attempts);
        s->status = 1;
        wl_display_terminate(s->display);
        return 0;
    }
    fd = bc_wire_dial(&s->wire, s->frame_socket, s->frame_token);
    if (fd < 0) {
        dial_failed(s, s->wire.last_error);
        return 0;
    }
    s->dial_fd = fd;
    s->dial_source = wl_event_loop_add_fd(s->loop, fd, WL_EVENT_READABLE, on_dial_answer, s);
    /* The answer's wait, no later than the bound. */
    if (wait > s->bound_ms - elapsed) wait = s->bound_ms - elapsed;
    wl_event_source_timer_update(s->redial, (int)wait);
    return 0;
}

static void channel_lost(struct bc_server *s, const char *why)
{
    struct bc_xdg *x;
    struct bc_hold *h, *next;
    struct bc_constraint *c;
    if (s->link != BC_LINK_UP || s->quit) return;
    clip_channel(s, 0);
    /* A layout set the desktop did not end is its, not the next one's: the
       applied layout stands until the next desktop sends its own. */
    s->staged_n = 0;
    s->staged_over = 0;
    logf_("the frame channel %s: the desktop is gone; keeping %d windows and reconnecting to %s "
          "for at most %u ms", why, wl_list_length(&s->windows), s->frame_socket, s->bound_ms);
    wl_event_source_remove(s->frame_source);
    s->frame_source = NULL;
    close(s->wire.fd);
    s->wire.fd = -1;
    s->link = BC_LINK_DOWN;
    /* Each shown window's newest frame, when Blit held it as FRM3, is kept
       (sequence 0); every other frame Blit held is given back now. */
    wl_list_for_each(x, &s->windows, link) {
        struct bc_hold *newest = NULL;
        if (x->id == 0) continue;
        wl_list_for_each(h, &s->holds, link)
            if (h->id == x->id && (newest == NULL || h->sequence > newest->sequence)) newest = h;
        if (newest && x->mapped && newest->sequence > x->last_copy) {
            newest->sequence = 0;
            kept_set(x, NULL);
        }
    }
    wl_list_for_each_safe(h, next, &s->holds, link)
        if (h->sequence != 0) hold_end(h);
    /* The desktop's pointer holds ended with it. */
    wl_list_for_each(c, &s->constraints, link) {
        if (c->active) constraint_deactivate(c);
        c->window = 0;
    }
    /* Callbacks that waited for Blit to take a frame are answered now, at
       the refresh; from here every commit is taken as it comes. */
    wl_list_for_each(x, &s->windows, link)
        if (x->surface) frames_taken(x->surface);
    s->lost_us = now_us();
    s->attempts = 0;
    s->dial_error[0] = '\0';
    s->backoff_ms = BC_BACKOFF_FIRST_MS;
    redial_later(s);
}

static int on_signal(int signal_number, void *data)
{
    struct bc_server *s = data;
    logf_("signal %d: stopping", signal_number);
    wl_display_terminate(s->display);
    return 0;
}

static void usage(FILE *out)
{
    fprintf(out, "usage: blit-compositor [--display name] [--log path] [--x11 on|off]\n"
                 "  Blit's Wayland compositor for programs (ADR 0228). Needs BLIT_FRAME_SOCKET,\n"
                 "  BLIT_FRAME_TOKEN and XDG_RUNTIME_DIR; listens on $XDG_RUNTIME_DIR/<name>,\n"
                 "  --display's (refused, status 2, when in use or invalid), else blit-<n>.\n"
                 "  With Xwayland 23.1 or later on PATH it runs it for X programs and is its\n"
                 "  window manager; the X display goes to the desktop with the Wayland one.\n"
                 "  --x11 off runs no Xwayland: Wayland programs only (default on).\n");
}

/* Why `name` cannot be the display --display asks for, or NULL: it is one
   file in $XDG_RUNTIME_DIR, beside `<name>-input-<id>`, and one word on the
   `WINDOW display <name>` line, so printable ASCII with no space or slash,
   at most 31 bytes, and short enough for the input socket's path. */
static const char *display_name_problem(const char *name, const char *runtime)
{
    const char *p;
    if (name[0] == '\0') return "is empty";
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return "is a directory";
    for (p = name; *p; ++p) {
        if (*p == '/') return "has a slash";
        if ((unsigned char)*p <= ' ' || (unsigned char)*p >= 0x7f)
            return "has a space, a control character or a byte past ASCII";
    }
    if (strlen(name) >= sizeof(((struct bc_server *)0)->socket_name)) return "is longer than 31 bytes";
    if (strlen(runtime) + 1 + strlen(name) + strlen("-input-4294967295") >=
        sizeof(((struct sockaddr_un *)0)->sun_path))
        return "is too long: $XDG_RUNTIME_DIR/<name>-input-<id> passes 107 bytes";
    return NULL;
}

/* BLIT_COMPOSITOR_RECONNECT_MS, for gates only: the reconnect bound in
   milliseconds, 1 to 60000; anything else is the 60 seconds. */
static uint32_t reconnect_bound_ms(void)
{
    const char *text = getenv("BLIT_COMPOSITOR_RECONNECT_MS");
    char *end;
    unsigned long v;
    if (text == NULL || text[0] < '0' || text[0] > '9') return BC_RECONNECT_MS;
    v = strtoul(text, &end, 10);
    if (*end != '\0' || v < 1 || v > BC_RECONNECT_MS) return BC_RECONNECT_MS;
    return (uint32_t)v;
}

int main(int argc, char **argv)
{
    struct bc_server server;
    const char *socket_env = getenv("BLIT_FRAME_SOCKET");
    const char *token = getenv("BLIT_FRAME_TOKEN");
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *log_path = NULL, *display_name = NULL, *problem;
    int i, x11 = 1;

    /* A crash's backtrace to standard error, which the desktop sends to
       the compositor's log (src/blit_crash.h). */
    blit_crash_install();

    memset(&server, 0, sizeof(server));
    g_server = &server;
    bc_wire_init(&server.wire);
    wl_list_init(&server.windows);
    wl_list_init(&server.outputs);
    wl_list_init(&server.inhibitors);
    wl_list_init(&server.outputs_gone);
    wl_list_init(&server.holds);
    server.format_table_fd = -1;
    wl_list_init(&server.input_conns);
    wl_list_init(&server.keyboards);
    wl_list_init(&server.text_inputs);
    wl_list_init(&server.pointers);
    wl_list_init(&server.relative_pointers);
    wl_list_init(&server.constraints);
    wl_list_init(&server.wms);
    wl_list_init(&server.devices[0]);
    wl_list_init(&server.devices[1]);
    server.line_fd = -1;
    server.keymap_fd = -1;
    server.dial_fd = -1;
    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            log_path = argv[++i];
        } else if (strcmp(argv[i], "--display") == 0 && i + 1 < argc) {
            display_name = argv[++i];
        } else if (strcmp(argv[i], "--x11") == 0 && i + 1 < argc &&
                   (strcmp(argv[i + 1], "on") == 0 || strcmp(argv[i + 1], "off") == 0)) {
            x11 = strcmp(argv[++i], "on") == 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("blit-compositor %s\n", BLIT_BUILD_VERSION);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }
    if (display_name && runtime && (problem = display_name_problem(display_name, runtime)) != NULL) {
        fprintf(stderr, "blit-compositor: --display %s %s\n", display_name, problem);
        return 2;
    }
    g_log_path = log_path;
    if (log_path && (server.log = log_open(log_path)) == NULL) {
        fprintf(stderr, "blit-compositor: --log %s: %s\n", log_path, strerror(errno));
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    /* From here the log is the writer thread's (Gitea #158). */
    logq_start(server.log);
    if (g_logq.started) {
        server.log = NULL;
        atexit(logq_stop);            /* every way out writes what is queued */
    }
    logf_("version %s, libwayland %s", BLIT_BUILD_VERSION, WAYLAND_VERSION);
    if (!socket_env || !token || !runtime) {
        logf_("BLIT_FRAME_SOCKET, BLIT_FRAME_TOKEN and XDG_RUNTIME_DIR are required");
        return 1;
    }
    server.frame_socket = socket_env;
    server.frame_token = token;
    server.bound_ms = reconnect_bound_ms();

    /* The Wayland socket first: a name the desktop chose and cannot have is
       refused before the channel hears of it. */
    server.display = wl_display_create();
    if (server.display == NULL) {
        logf_("wl_display_create failed");
        return 1;
    }
    if (display_name) {
        snprintf(server.socket_name, sizeof(server.socket_name), "%s", display_name);
        if (wl_display_add_socket(server.display, server.socket_name) != 0) {
            int e = errno;
            fprintf(stderr, "blit-compositor: --display %s %s\n", display_name,
                    e == EWOULDBLOCK || e == EAGAIN
                        ? "is in use: another compositor holds its lock"
                        : "is in use or cannot be created in $XDG_RUNTIME_DIR");
            logf_("--display %s: refused (%s)", display_name, strerror(e));
            wl_display_destroy(server.display);
            logq_stop();
            if (server.log) fclose(server.log);
            return 2;
        }
    } else {
        for (i = 0; i < BC_SOCKETS; ++i) {
            snprintf(server.socket_name, sizeof(server.socket_name), "blit-%d", i);
            if (wl_display_add_socket(server.display, server.socket_name) == 0) break;
        }
        if (i == BC_SOCKETS) {
            logf_("no free socket blit-0 to blit-%d in %s", BC_SOCKETS - 1, runtime);
            wl_display_destroy(server.display);
            return 1;
        }
    }
    if (bc_wire_connect(&server.wire, socket_env, token, (int)BC_HELLO_MS) != 0) {
        logf_("frame channel %s: %s", socket_env, server.wire.last_error);
        wl_display_destroy(server.display);
        return 1;
    }
    logf_("frame channel %s: %s", socket_env, server.wire.answer);
    if (!server.wire.window)
        logf_("the peer answered without window=1: it places no windows, so none is shown "
              "(Blit reached directly answers window=0; the desktop's channel is needed)");

    server.loop = wl_display_get_event_loop(server.display);
    server.xkb = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    input_sockets_clear(&server);
    if (wl_display_init_shm(server.display) != 0 ||
        !wl_global_create(server.display, &wl_compositor_interface,
                          BC_VERSION(6, wl_compositor_interface), &server, bind_compositor) ||
        !wl_global_create(server.display, &wl_subcompositor_interface,
                          BC_VERSION(1, wl_subcompositor_interface), &server, bind_subcompositor) ||
        /* Before the outputs: Xwayland then asks each output's place of
           xdg_output as it binds it (xwayland-output.c). */
        !wl_global_create(server.display, &zxdg_output_manager_v1_interface,
                          BC_VERSION(3, zxdg_output_manager_v1_interface), &server,
                          bind_xdg_output_manager) ||
        output_create(&server, NULL, 0, 0, 1920, 1080, 60000) == NULL ||
        !wl_global_create(server.display, &wl_seat_interface,
                          BC_VERSION(8, wl_seat_interface), &server, bind_seat) ||
        !wl_global_create(server.display, &xdg_wm_base_interface,
                          BC_VERSION(6, xdg_wm_base_interface), &server, bind_wm_base) ||
        !wl_global_create(server.display, &zxdg_decoration_manager_v1_interface,
                          BC_VERSION(1, zxdg_decoration_manager_v1_interface), &server,
                          bind_decoration_manager) ||
        !wl_global_create(server.display, &wp_presentation_interface,
                          BC_VERSION(1, wp_presentation_interface), &server, bind_presentation) ||
        !wl_global_create(server.display, &zwp_relative_pointer_manager_v1_interface,
                          BC_VERSION(1, zwp_relative_pointer_manager_v1_interface), &server,
                          bind_relative_manager) ||
        !wl_global_create(server.display, &zwp_pointer_constraints_v1_interface,
                          BC_VERSION(1, zwp_pointer_constraints_v1_interface), &server,
                          bind_constraints) ||
        !wl_global_create(server.display, &wl_data_device_manager_interface,
                          BC_VERSION(3, wl_data_device_manager_interface), &server,
                          bind_data_device_manager) ||
        !wl_global_create(server.display, &zwp_primary_selection_device_manager_v1_interface,
                          BC_VERSION(1, zwp_primary_selection_device_manager_v1_interface), &server,
                          bind_primary_manager) ||
        !wl_global_create(server.display, &wp_cursor_shape_manager_v1_interface,
                          BC_VERSION(2, wp_cursor_shape_manager_v1_interface), &server,
                          bind_shape_manager) ||
        !wl_global_create(server.display, &zwp_text_input_manager_v3_interface,
                          BC_VERSION(1, zwp_text_input_manager_v3_interface), &server,
                          bind_text_input_manager) ||
        !wl_global_create(server.display, &org_kde_kwin_appmenu_manager_interface,
                          BC_VERSION(1, org_kde_kwin_appmenu_manager_interface), &server,
                          bind_appmenu_manager) ||
        !wl_global_create(server.display, &xdg_activation_v1_interface,
                          BC_VERSION(1, xdg_activation_v1_interface), &server, bind_activation) ||
        !wl_global_create(server.display, &wp_viewporter_interface,
                          BC_VERSION(1, wp_viewporter_interface), &server, bind_viewporter) ||
        !wl_global_create(server.display, &wp_fractional_scale_manager_v1_interface,
                          BC_VERSION(1, wp_fractional_scale_manager_v1_interface), &server, bind_fractional) ||
        !wl_global_create(server.display, &zwp_idle_inhibit_manager_v1_interface,
                          BC_VERSION(1, zwp_idle_inhibit_manager_v1_interface), &server, bind_inhibit_manager)) {
        logf_("could not create the globals");
        wl_display_destroy(server.display);
        return 1;
    }
    /* linux-dmabuf only for a peer that imports: dmabuf=1 and its list. */
    if (server.wire.dmabuf) {
        server.format_table_fd = dmabuf_format_table(&server.wire);
        server.main_device = dmabuf_main_device();
        if (server.format_table_fd < 0 ||
            !wl_global_create(server.display, &zwp_linux_dmabuf_v1_interface,
                              BC_VERSION(4, zwp_linux_dmabuf_v1_interface), &server, bind_dmabuf)) {
            logf_("could not offer linux-dmabuf: frames by wl_shm only");
        } else {
            logf_("zwp_linux_dmabuf_v1 %d: %d format and modifier pairs from the hello",
                  BC_VERSION(4, zwp_linux_dmabuf_v1_interface), server.wire.format_count);
        }
    } else {
        logf_("no linux-dmabuf: the peer imports no dmabuf (no dmabuf=1 in its answer)");
    }
    logf_("globals: wl_compositor %d, wl_subcompositor %d, wl_shm 1, zxdg_output_manager_v1 %d, "
          "wl_output %d, wl_seat %d, "
          "xdg_wm_base %d, zxdg_decoration_manager_v1 %d, wp_presentation %d, "
          "zwp_relative_pointer_manager_v1 %d, zwp_pointer_constraints_v1 %d, "
          "wl_data_device_manager %d, zwp_primary_selection_device_manager_v1 %d, "
          "wp_cursor_shape_manager_v1 %d, org_kde_kwin_appmenu_manager %d, xdg_activation_v1 %d",
          BC_VERSION(6, wl_compositor_interface), BC_VERSION(1, wl_subcompositor_interface),
          BC_VERSION(3, zxdg_output_manager_v1_interface), BC_VERSION(4, wl_output_interface), BC_VERSION(8, wl_seat_interface),
          BC_VERSION(6, xdg_wm_base_interface), BC_VERSION(1, zxdg_decoration_manager_v1_interface),
          BC_VERSION(1, wp_presentation_interface),
          BC_VERSION(1, zwp_relative_pointer_manager_v1_interface),
          BC_VERSION(1, zwp_pointer_constraints_v1_interface),
          BC_VERSION(3, wl_data_device_manager_interface),
          BC_VERSION(1, zwp_primary_selection_device_manager_v1_interface),
          BC_VERSION(2, wp_cursor_shape_manager_v1_interface),
          BC_VERSION(1, org_kde_kwin_appmenu_manager_interface),
          BC_VERSION(1, xdg_activation_v1_interface));
    server.frame_source = wl_event_loop_add_fd(server.loop, server.wire.fd, WL_EVENT_READABLE,
                                               on_frame_socket, &server);
    server.sigterm_source = wl_event_loop_add_signal(server.loop, SIGTERM, on_signal, &server);
    server.sigint_source = wl_event_loop_add_signal(server.loop, SIGINT, on_signal, &server);
    server.redial = wl_event_loop_add_timer(server.loop, on_redial, &server);
    server.offer_retry = wl_event_loop_add_timer(server.loop, on_offer_retry, &server);
    logf_("listening on %s/%s", runtime, server.socket_name);
    /* X programs, when Xwayland is here (the X section): the display is
       said with the Wayland one. */
    x_init(&server, x11);
    bc_wire_line(&server.wire, "WINDOW display %s %s", server.socket_name, server.x.display);
    send_states(&server.wire);

    wl_display_run(server.display);

    while (!wl_list_empty(&server.input_conns)) {
        struct bc_input_conn *conn = wl_container_of(server.input_conns.next, conn, link);
        wl_event_source_remove(conn->source);
        close(conn->fd);
        wl_list_remove(&conn->link);
        free(conn);
    }
    /* Xwayland first: its windows go and it ends (the X section). */
    x_finish(&server);
    /* Each window's input socket goes with its window; any left (a
       window never destroyed) go here. */
    wl_display_destroy_clients(server.display);
    input_sockets_clear(&server);
    if (server.frame_source) wl_event_source_remove(server.frame_source);
    if (server.sigterm_source) wl_event_source_remove(server.sigterm_source);
    if (server.sigint_source) wl_event_source_remove(server.sigint_source);
    if (server.redial) wl_event_source_remove(server.redial);
    if (server.offer_retry) wl_event_source_remove(server.offer_retry);
    drop_relays_end(&server);
    if (server.drop.timer) wl_event_source_remove(server.drop.timer);
    if (server.x.xdrag.src) {
        source_free_types(server.x.xdrag.src);
        free(server.x.xdrag.src);
        server.x.xdrag.src = NULL;
    }
    if (server.x.xdrag.timer) wl_event_source_remove(server.x.xdrag.timer);
    dial_end(&server);
    /* The outputs before the display: their globals and timers are its. */
    while (!wl_list_empty(&server.outputs)) {
        struct bc_output *o = wl_container_of(server.outputs.next, o, link);
        output_free(o);
    }
    while (!wl_list_empty(&server.outputs_gone)) {
        struct bc_output *o = wl_container_of(server.outputs_gone.next, o, link);
        output_free(o);
    }
    wl_display_destroy(server.display);
    while (!wl_list_empty(&server.holds)) {
        struct bc_hold *h = wl_container_of(server.holds.next, h, link);
        wl_list_remove(&h->link);
        free(h);
    }
    if (server.format_table_fd >= 0) close(server.format_table_fd);
    if (server.keymap_fd >= 0) close(server.keymap_fd);
    if (server.keymap) xkb_keymap_unref(server.keymap);
    if (server.xkb) xkb_context_unref(server.xkb);
    /* The input method's engine and data (read when the keyboard switched
       to it), after the text inputs that used them. */
    if (server.ime.engine) ime_engine_free(server.ime.engine);
    if (server.ime.data) ime_free(server.ime.data);
    ime_text_free(server.ime.problem);
    logf_("stopped: %lu frames sent, %lu failed, %lu WINDOW lines; dmabuf %lu sent, %lu released, "
          "%lu refused, %lu copied", server.wire.frames_sent, server.wire.frames_failed,
          server.wire.lines_sent, server.wire.dmabuf_sent, server.wire.dmabuf_released,
          server.wire.dmabuf_refused, server.wire.dmabuf_copied);
    if (server.wire.fd >= 0) close(server.wire.fd);
    logq_stop();
    if (server.log) fclose(server.log);
    return server.status;
}
