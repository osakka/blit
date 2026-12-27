#ifndef BLIT_STATE_H
#define BLIT_STATE_H

/* The server's state: every type it keeps and the limits on them.
   Part of blit_server.c (ADR 0248). */

/* Cell geometry already centres complete cells inside each physical region.
   A second margin shifts a full-width grid off-screen. Retain the diagnostic
   field for clients, but no additional inset is applied by either renderer
   or hit testing. Pane dimensions and Hibr's logical layout stay unchanged. */
#define BLIT_SURFACE_INSET_PX 0
#define BLIT_MOTION_PIXEL_US 16667ULL
#define BLIT_FONT_SCALE_MIN_TENTHS 10
#define BLIT_FONT_SCALE_MAX_TENTHS 30
#define BLIT_FONT_SIZE_MIN_PX 8
#define BLIT_FONT_SIZE_MAX_PX 64

#define BLIT_MAX_DISPLAYS 16
/* ADR 0188: the range of a numeric document.server.effects_animation_hz. */
#define BLIT_ANIMATION_MIN_HZ 10
#define BLIT_ANIMATION_MAX_HZ 240
#define BLIT_MAX_PANES 64
#define BLIT_MAX_SESSIONS 16
#define BLIT_MAX_NATIVE_CLIENTS 16
#define BLIT_MAX_STREAMS 16
#define BLIT_MAX_HTTP_CLIENTS 32
#define BLIT_HTTP_ACCEPT_BUDGET 8
/* Security review SR-17: a connection that has not yet sent a whole header
   block (with the bearer token, when the server has one) is pending. A
   pending connection is closed when its headers have not arrived within
   this long, and when the table is full a new connection takes the slot of
   the oldest pending connection of the peer holding the most -- never that
   of a request being served. While a slot is free nothing is closed for a
   newcomer: every local client (Hibr, its panes, tools, an SSH tunnel)
   shares 127.0.0.1, so a cap per peer would close their own bursts. */
#define BLIT_HTTP_HEADER_DEADLINE_US 2000000ULL
#define BLIT_REQUEST_SIZE 8192
/* Most arguments, and most environment entries, one session request carries.
   Their lengths have no cap of their own: the request size bounds them. */
#define BLIT_SESSION_STRINGS 32
#define BLIT_MAX_CELL_COLS 512
#define BLIT_MAX_CELL_ROWS 160
/* Kitty permits a 4096-byte base64 chunk.  The APC header is carried in the
   same terminal string, so a 4096-byte string buffer truncates every Hibr
   continuation before the decoder sees its final base64 quartet.  Keep the
   bounded parser buffer larger than the protocol chunk plus its header; this
   is terminal-stream storage, not an image allocation. */
#define BLIT_TERMINAL_STRING_CAPACITY 16384
/* The most a device control string (a sixel image) may hold: the same bound
   as a staged Kitty image. */
#define BLIT_TERMINAL_DCS_MAX (8U * 1024U * 1024U)
#define BLIT_POINTER_STACK_DEPTH 16
/* Preserve identity62; extensions4=sixel,22=ANSI colour,28=rectangular
   editing. Feature28 describes cell editing, not retained image movement. */
#define BLIT_DA1_REPLY "\033[?62;4;22;28c"
#define BLIT_MAX_INPUT_DEVICES 32
#define BLIT_MAX_AUDIO_DEVICES 64
/* ADR 0067. The settings document, and how long a burst of writes is allowed
   to coalesce before it reaches the disk. The capacity is generous because a
   per-device keymap is the largest thing in it: a hundred-odd codes at four
   levels is a few kilobytes per keyboard. */
#define BLIT_SETTINGS_CAPACITY 65536
#define BLIT_SETTINGS_FLUSH_US 500000
/* How long after a device-node change to look once more (issue #72 follow-on). */
#define BLIT_EVDEV_RESETTLE_US 1000000
#define BLIT_SETTINGS_AUDIO 0
#define BLIT_SETTINGS_INPUT 1
#define BLIT_SETTINGS_DISPLAY 2
#define BLIT_MAX_SAMPLE_RATES 16
#define BLIT_MAX_OPEN_QUEUE 64
#define BLIT_STREAM_DIAGNOSTICS 1
#define BLIT_STREAM_SURFACES 2
#define BLIT_STREAM_FRAMES 4
#define BLIT_STREAM_INPUT 8
#define BLIT_STREAM_HARDWARE 16
#define BLIT_STREAM_TERMINALS 32
#define BLIT_MAX_FRAME_SURFACES 16
#define BLIT_MAX_IDEMPOTENCY 16
#define BLIT_MAX_EVENT_HISTORY 64
#define BLIT_MAX_RUNTIME_LOGS 64
#define BLIT_MAX_TRACE_EVENTS 128
#define BLIT_DEFAULT_TRACE_LIMIT 32
#define BLIT_EVDEV_SERVICE_BUDGET 32
#define BLIT_PIXEL_FRAME_QUIET_US 100000ULL
/* A PTY is a byte stream, while a terminal desktop frame is commonly emitted
   as many short writes.  Hold presentation briefly after the latest read so
   the renderer never exposes the clear/redraw interval between those writes. */
#define BLIT_TERMINAL_FRAME_QUIET_US 8000ULL
/* ADR 0082, revised: a view that let a barrier time out is not waited for
   again until it draws again, or until its monitor's views have all been
   quiet this long -- longer than a pause between keystrokes, so typing in
   one view never re-arms the wait for a view nobody is drawing on. */
#define BLIT_HIBR_FRAME_BARRIER_FORGIVE_US 1000000ULL
/* How long a Hibr desktop may hold a registered owner without painting
   anything before that is reported as a fault (issue #32). Generous on
   purpose: a fresh desktop paints within a second, and the cost of being
   wrong here is a false alarm about a working screen. */
#define BLIT_HIBR_UNPAINTED_US 10000000ULL
/* Issue #55: how long an output may present nothing before that is a fault
   rather than a server that has not been asked to show anything yet. It has
   to outlast a desktop launch, which on the live host takes about twelve
   seconds from POST to the first painted cell. */
#define BLIT_OUTPUT_IDLE_US 30000000ULL
#define BLIT_MAX_SCROLLBACK_LINES 1000
#define BLIT_MAX_OVERLAYS 16
#define BLIT_UPDATE_IDLE_TIMEOUT_US 30000000ULL
/* SR-12: the server's own bound on the helper's answer. The helper bounds
   dpkg at 600 s and each of its other commands at 30 s; this is longer than
   all of them, so a timeout here means the helper itself is stuck. */
#define BLIT_UPDATE_INSTALL_TIMEOUT_US 900000000ULL
/* ADR 0232: blit and blit-compositor, back to back in one upload. */
#define BLIT_UPDATE_MAX_PACKAGES 2
#define BLIT_LOGIN_RESTART_DELAY_US 1000000ULL
/* How long a preferred login pane that has not appeared yet is waited for
   before the login screen goes to the first pane there is. A primary chosen
   by whichever output happened to be discovered first is a primary that
   moves from one boot to the next. */
#ifndef BLIT_LOGIN_PREFERRED_GRACE_US
#define BLIT_LOGIN_PREFERRED_GRACE_US 10000000ULL
#endif
/* The longest the loop sleeps (ADR 0247). Whatever must happen sooner is a
   descriptor in its select(), a loop_wake() or a deadline in its wait; what
   is only looked at in passing (timeouts of seconds) may be this late. */
#define BLIT_IDLE_WAIT_MS 250
#define BLIT_NATIVE_QUERY_INTERVAL_US 1000000ULL
#define BLIT_NATIVE_QUERY_DEADLINE_US 2000000ULL
#define BLIT_NATIVE_OBSERVATION_TTL_US 3000000ULL
#define BLIT_DEFAULT_LOGIN_COMMAND "/usr/bin/hibr"
#define BLIT_DEFAULT_LOGIN_SCRIPT "/usr/share/blit/hibr/blit-login.hibr"
#define BLIT_DEFAULT_LOGIN_SESSION_COMMAND "/usr/bin/hibr /usr/share/blit/hibr/blit-login-session.hibr"
#define BLIT_DEFAULT_FOREGROUND 0xbed2beU
#define BLIT_ATTR_BOLD 1
#define BLIT_ATTR_DIM 2
#define BLIT_ATTR_UNDERLINE 4
#define BLIT_ATTR_INVERSE 8
#define BLIT_ATTR_WIDE 16
#define BLIT_ATTR_CONTINUATION 32
#define BLIT_ATTR_CONCEAL 64
#define BLIT_ATTR_ITALIC 128
#define BLIT_ATTR_BLINK 256
#define BLIT_ATTR_STRIKE 512
/* DECSCA's character protection (issue #2). Terminal state rather than a
   style: it decides whether DECSERA and DECSED erase a cell, and nothing
   draws differently because of it, so it is deliberately not part of the
   cell style the API reports or accepts. */
#define BLIT_ATTR_PROTECTED 1024
/* ADR 0210: SGR 51, framed. FRAMED marks a framed cell; the three bits
   above it are its kind, one field (BLIT_FRAMED_KIND), in SGR terms:
   0 thin (51: a line along the top and bottom), 1 thick (51:3, the default
   button's ring, BLIT_WINDOW_THICK_RING wide), 2 a Slate title bar's rows
   (51:2, in the cell's own colours since ADR 0211; 51:4, once Slate dark's,
   is parsed as 51:2), 4 a rule along the bottom only (51:5, under a note's
   strip), 5 a key's raised bevel (51:6) and 6 its pressed bevel (51:7,
   ADR 0237). 3 is no longer stored. SGR 54 ends any of them. */
#define BLIT_ATTR_FRAMED 2048
#define BLIT_ATTR_FRAMED_SHIFT 12
#define BLIT_ATTR_FRAMED_ALL (BLIT_ATTR_FRAMED | (7U << BLIT_ATTR_FRAMED_SHIFT))
#define BLIT_FRAMED_KIND(attributes) (((attributes) >> BLIT_ATTR_FRAMED_SHIFT) & 7U)
/* The field value for each SGR 51 sub-parameter, and back. */
static const unsigned char blit_framed_kind_for_sgr[8] = { 0, 0, 2, 1, 2, 4, 5, 6 };
static const char *const blit_framed_names[7] = {
    "thin", "thick", "bar", "bar", "rule", "raised", "pressed"
};
/* ADR 0211: a Blit-drawn drop shadow, SGR 66:kind:width:inset, ended by
   SGR 67. The kind is three bits (BLIT_SHADOW_KIND): 1 right, 2 right from
   2 px down (the first row), 3 under, 4 under from the shadow's offset (the
   first cell), 5 the corner; THICK makes it BLIT_WINDOW_SHADOW wide
   instead of BLIT_WINDOW_LINE; FLUSH (inset 0) puts its strips at the
   cell's edge instead of just outside a frame glyph's line. Its geometry is
   blit_window_shadow_rects. */
#define BLIT_ATTR_SHADOW_SHIFT 16
#define BLIT_ATTR_SHADOW_THICK (1U << 19)
#define BLIT_ATTR_SHADOW_FLUSH (1U << 20)
#define BLIT_ATTR_SHADOW_ALL ((7U << BLIT_ATTR_SHADOW_SHIFT) | BLIT_ATTR_SHADOW_THICK | \
                              BLIT_ATTR_SHADOW_FLUSH)
#define BLIT_SHADOW_KIND(attributes) (((attributes) >> BLIT_ATTR_SHADOW_SHIFT) & 7U)
static const char *const blit_shadow_names[6] = {
    "none", "right", "right-start", "under", "under-start", "corner"
};
/* ADR 0221: the icon pen, SGR 68:v, ended by SGR 69. Two bits, in
   BlitRasterIconPen's values: 0 colour (the icon's own colours), 1 auto (its
   monochrome shape in the cell's foreground), 2 black, 3 white. Only Blit's
   colour icons look at it; it changes nothing else a cell draws. */
#define BLIT_ATTR_ICON_PEN_SHIFT 21
#define BLIT_ATTR_ICON_PEN_ALL (3U << BLIT_ATTR_ICON_PEN_SHIFT)
/* Gitea #212 (ADR 0243 step 4): the cell's face, a registry face's number
   (0 the primary text font), chosen with SGR 11-19 from the slots FNT
   binds; bits 23-29. The raster's key has room for 7 bits (1-127). */
#define BLIT_ATTR_FACE_SHIFT 23
#define BLIT_ATTR_FACE_ALL (0x7fU << BLIT_ATTR_FACE_SHIFT)
#define BLIT_ATTR_FACE(attributes) (((attributes) >> BLIT_ATTR_FACE_SHIFT) & 0x7fU)
#define BLIT_ICON_PEN(attributes) (((attributes) >> BLIT_ATTR_ICON_PEN_SHIFT) & 3U)
static const char *const blit_icon_pen_names[4] = { "colour", "auto", "black", "white" };

typedef struct {
    int x, y, w, h;
} BlitRect;

/* ADR 0210: a cell's SGR 51 framing, as the cells API names it and as
   DECRQSS reports it. */
static const char *framed_name(uint32_t attributes)
{
    unsigned kind = BLIT_FRAMED_KIND(attributes);
    if (!(attributes & BLIT_ATTR_FRAMED) || kind > 6) return "none";
    return blit_framed_names[kind];
}

static const char *framed_sgr(uint32_t attributes)
{
    static const char *const sgr[7] = { ";51", ";51:3", ";51:2", ";51:2", ";51:5", ";51:6", ";51:7" };
    unsigned kind = BLIT_FRAMED_KIND(attributes);
    return kind <= 6 ? sgr[kind] : ";51";
}

/* ADR 0211: a cell's shadow as the cells API names it: "none", or its
   kind and width, "right:2", and ":0" after them when it is flush. */
static void shadow_name(uint32_t attributes, char *out, size_t size)
{
    unsigned kind = BLIT_SHADOW_KIND(attributes);
    if (kind == 0 || kind > 5) snprintf(out, size, "none");
    else snprintf(out, size, "%s:%d%s", blit_shadow_names[kind],
                  (attributes & BLIT_ATTR_SHADOW_THICK) ? 2 : 1,
                  (attributes & BLIT_ATTR_SHADOW_FLUSH) ? ":0" : "");
}

static int shadow_parse(const char *text, uint32_t *attributes)
{
    unsigned kind;
    for (kind = 1; kind <= 5; ++kind) {
        size_t n = strlen(blit_shadow_names[kind]);
        if (strncmp(text, blit_shadow_names[kind], n) == 0 && text[n] == ':' &&
            (text[n + 1] == '1' || text[n + 1] == '2') &&
            (text[n + 2] == '\0' || strcmp(text + n + 2, ":0") == 0 ||
             strcmp(text + n + 2, ":1") == 0)) {
            *attributes |= (uint32_t)(kind << BLIT_ATTR_SHADOW_SHIFT) |
                (text[n + 1] == '2' ? BLIT_ATTR_SHADOW_THICK : 0) |
                (strcmp(text + n + 2, ":0") == 0 ? BLIT_ATTR_SHADOW_FLUSH : 0);
            return 1;
        }
    }
    return strcmp(text, "none") == 0;
}

typedef struct {
    unsigned long long id;
    char name[128];
    /* Issue #69. `bounds` is the *logical* rectangle -- the physical mode with
       its axes exchanged at 90 and 270 -- because that is the space the cell
       grid, the hit test and the topology placements already work in. The
       mode the connector drives is kept beside it, because three things need
       it and cannot derive it once bounds has rotated: the one draw that
       presents the scene, the software pointer, and matching this display to
       its DRM connector. */
    BlitRect bounds;
    int physical_width;
    int physical_height;
    /* ADR 0204: pixel zoom, a percentage (0 or 100: none). The logical
       rectangle is then the mode times 100 / zoom, rounded down. */
    int zoom;
    double refresh_hz;
    int mode_count;
    int active_mode;
    BlitKmsMode modes[BLIT_KMS_MAX_MODES];
    /* The connector's DPMS state as the kernel reports it, and the connector
       it was read from. Read-only in 0.1.456: `capabilities` does not claim
       `power` until something can set it. -1 is "not read". */
    int power_state;
    char connector[64];
    /* Gitea #60: the mode chosen for it ("" its preferred; "WxH" or
       "WxH@Hz") and kept in the settings; a mode on trial, reverted to
       `mode_previous` at `mode_trial_until_us` unless kept. */
    char mode_kept[32];
    char mode_trial_value[32];
    char mode_previous[32];
    int mode_trial;
    unsigned long long mode_trial_until_us;
    /* The backlight this display owns, under BLIT_BACKLIGHT_ROOT or
       /sys/class/backlight. Empty when the host has none, which is the answer
       on both machines #69 can reach. */
    char backlight[64];
    int backlight_max;
} BlitDisplay;

typedef struct {
    int used;
    char id[128];
    char display_id[128];
    /* The pane's physical region and its independently centred complete-cell
       grid. A pane is not allowed to borrow a row from the neighbouring
       physical region. */
    int pixel_region_x;
    int pixel_region_y;
    int pixel_region_width;
    int pixel_region_height;
    int pixel_grid_origin_x;
    int pixel_grid_origin_y;
    int pixel_grid_width;
    int pixel_grid_height;
    int pixel_grid_remainder_x;
    int pixel_grid_remainder_y;
    int x;
    int y;
    int width;
    int height;
} BlitPane;

typedef struct {
    int valid;
    int x;
    int y;
    uint32_t foreground;
    uint32_t background;
    uint32_t attributes;
    int foreground_set;
    int background_set;
    uint32_t underline_color;
    int underline_color_set;
    int charset_dec[4];
    int charset_gl;
    int origin_mode;
    int autowrap;
} BlitSavedCursor;

/* ADR 0213: the graphics ledger. One ring of picture events -- what was
   transmitted, placed, deleted and freed, when presentation was held, and
   every blink -- kept apart from the trace so a burst of pointer events
   cannot push a flicker out of it. An entry is a struct appended in O(1):
   no allocation, no lock, no formatting until it is read. */
#define BLIT_GRAPHICS_LEDGER_ENTRIES 512
/* A placement that was shown, vanished, and is shown again within this many
   presented frames is a blink (ADR 0213). */
#define BLIT_BLINK_WINDOW_FRAMES 8
#define BLIT_BLINK_TRACKS 32

typedef enum {
    BLIT_LEDGER_TRANSMIT,
    BLIT_LEDGER_PLACE,
    BLIT_LEDGER_DELETE,
    BLIT_LEDGER_FREE,
    BLIT_LEDGER_RESET,
    BLIT_LEDGER_BLINK,
    BLIT_LEDGER_BARRIER
} BlitLedgerKind;

typedef struct {
    unsigned long long sequence;
    unsigned long long time_us;
    unsigned long long session;      /* 0 when no session owns the event */
    unsigned long long frame;        /* the output's presented-frame count */
    unsigned long long bytes;
    unsigned int image_id;
    unsigned int placement_id;
    int kind;
    int output;
    int x, y, width, height;         /* pixels */
    int cell_x, cell_y, cell_width, cell_height;
    int frames;                      /* a blink: presented frames it was gone */
    char reason[48];
} BlitGraphicsLedgerEntry;

typedef struct {
    BlitGraphicsLedgerEntry entries[BLIT_GRAPHICS_LEDGER_ENTRIES];
    unsigned long long sequence;     /* the last one assigned */
    /* Presented frames per output, counted where the compositor reports a
       submission, and the display each output is. */
    unsigned long long present_frames[BLIT_MAX_DISPLAYS];
    unsigned long long display_ids[BLIT_MAX_DISPLAYS];
    int output_count;
    /* Cumulative, in /v1/diagnostics/runtime's performance. */
    unsigned long long placements;
    unsigned long long deletes;
    unsigned long long images_freed;
    unsigned long long upload_bytes_landed;
    unsigned long long blink_frames;
    unsigned long long blink_events;
    unsigned long long barrier_holds;
    unsigned long long barrier_timeouts;
    unsigned long long synchronized_live_draws;
} BlitGraphicsLedger;

/* The rectangle copies applied (DECCRA), for /v1/diagnostics/runtime. */
static struct {
    unsigned long long copies, cells;
} rectangle_copy_stats;

/* Frees and deletes waiting for the service pass's trace (it was sized by
   the 16-picture store; a pass that frees more counts what it dropped). */
#define BLIT_GRAPHICS_TRACE_PENDING 24

/* What a surface showed at its last presented frame, and the placements
   that have vanished since and are being watched for their return. */
typedef struct {
    unsigned int image_id;
    int x, y, width, height;
} BlitBlinkShown;

typedef struct {
    int used;
    unsigned int image_id;
    int x, y, width, height;
    int frames;
    char reason[40];
} BlitBlinkTrack;

/* The cells a visible cursor covers, two for a wide character, and its style. */
typedef struct {
    int visible, x, y, cells, style;
} BlitCursorDrawn;

typedef struct {
    int used;
    unsigned long long id;
    unsigned long long revision;
    unsigned long long owner_session_id;
    int width;
    int height;
    char state[16];
    /* The screen shown and the one DECSET 47/1047/1049 puts aside, both rows
       over `storage`; which row of it is which is only in these tables.
       Cells outside width x height are always clear. */
    BlitRow rows[BLIT_MAX_CELL_ROWS];
    BlitRow saved_rows[BLIT_MAX_CELL_ROWS];
    BlitCell storage[2 * BLIT_MAX_CELL_ROWS][BLIT_MAX_CELL_COLS];
    int cursor_x;
    int cursor_y;
    int cursor_visible;
    int cursor_style;
    int scroll_top;
    int scroll_bottom;
    /* The VT400/VT500 left/right margin model (issue #3). DECLRMM (CSI ?69h)
       enables it; DECSLRM (CSI Pl;Pr s) sets the columns. While it is off --
       which is the state every existing client is in -- the accessors below
       return 0 and width-1, so every horizontal operation behaves exactly as
       it did. That identity is the regression oracle: the conformance suite
       with margins at full width is the proof that nothing else moved. */
    int lrmm_enabled;
    int left_margin;
    int right_margin;
    unsigned char tab_stops[BLIT_MAX_CELL_COLS];
    BlitRow scrollback[BLIT_MAX_SCROLLBACK_LINES];
    int scrollback_count;
    int scrollback_start;
    int scrollback_view;
    int scrollback_view_active;
    int scrollback_saved_cursor_visible;
    int damage_valid;
    int damage_x;
    int damage_y;
    int damage_width;
    int damage_height;
    /* Cells marked one by one, against the rectangle around them all (#233). */
    unsigned long long damage_marked;
    /* The cursor in the last frame drawn; all zero when it was hidden. */
    BlitCursorDrawn cursor_presented;
    /* Descriptor snapshots acknowledge only composed graphics (ADR0177). */
    BlitGraphicsScene graphics_presented;
    BlitGraphicsScene graphics_prepared;
    int graphics_damage_prepared;
    /* External cell producers may submit one logical frame in bounded HTTP
       chunks. Keep those chunks out of the renderer until the commit chunk
       arrives, otherwise Hibr's wallpaper/menu redraw is visibly torn. */
    int frame_open;
    /* The revision whose cells were last drawn into a presented frame. It
       lags `revision` whenever the renderer is holding a frame back -- a DEC
       2026 batch -- which is what makes a capture's identity checkable
       instead of merely plausible. */
    unsigned long long presented_revision;
    /* ADR 0213: the blink detector's memory of this surface. */
    /* ADR 0226: grows with the scene, freed with the surface. */
    BlitBlinkShown *blink_shown;
    int blink_shown_capacity;
    int blink_shown_count;
    int blink_shown_valid;
    BlitBlinkTrack blink_track[BLIT_BLINK_TRACKS];
} BlitSurface;

typedef struct {
    unsigned long long surface_id;
    unsigned long long surface_revision;
    int damage_valid;
    int damage_x;
    int damage_y;
    int damage_width;
    int damage_height;
} BlitFrameSurface;

typedef struct {
    unsigned long long revision;
    int surface_count;
    BlitFrameSurface surfaces[BLIT_MAX_FRAME_SURFACES];
} BlitFramePlan;

typedef struct {
    int used;
    int fd;
    char owner_session_id[64];
    unsigned int subscriptions;
    unsigned char receive_buffer[4096];
    unsigned char *large_receive_buffer;
    size_t large_receive_capacity;
    size_t receive_length;
    unsigned char fragment_buffer[4096];
    size_t fragment_length;
    unsigned char fragment_opcode;
    unsigned long long pixel_frame_session_id;
    unsigned int pixel_frame_image_id;
    size_t pixel_frame_expected;
    size_t pixel_frame_received;
    int pixel_frame_active;
    int pixel_frame_ack;
    int pixel_frame_chunked;
} BlitStream;

typedef struct {
    int used;
    int fd;
    size_t length;
    uint64_t accepted_us;
    /* SR-17: the peer's IPv4 address (network order), and whether its
       header block has arrived and was authorized; until then the
       connection is pending (http_client_pending). */
    uint32_t peer;
    int admitted;
    char request[BLIT_REQUEST_SIZE];
    int update_fd;              /* the staged file of the part being written */
    size_t update_expected;     /* the whole body */
    size_t update_received;
    uint64_t update_last_progress_us;
    int update_count, update_part;
    size_t update_part_received;
    size_t update_lengths[BLIT_UPDATE_MAX_PACKAGES];
    char update_paths[BLIT_UPDATE_MAX_PACKAGES][256];
    char update_sha256[BLIT_UPDATE_MAX_PACKAGES][65];
    /* SR-2: X-Blit-Signature, the release's signature over the packages,
       passed to the helper, which verifies it; empty when the request had
       none (the helper then refuses the update). */
    char update_signature[129];
    /* SR-12: the upload is complete and the helper is installing it; the
       client waits for the answer, not read and not timed out as idle. */
    int update_installing;
    /* ADR 0245: a glyph-set upload (PUT /v1/fonts/glyphs/system/{set} or
       .../users/{uid}/{set}), its parts streamed into a directory of the
       store's staging; glyph_uid is the scope's (BLIT_GLYPH_SYSTEM_UID). */
    int glyph_active, glyph_fd, glyph_part;
    /* Gitea #216: the body is in and its import runs on the worker; the
       client waits for the answer, not read and not timed out as idle. */
    int glyph_waiting;
    size_t glyph_expected, glyph_received, glyph_part_received;
    uint64_t glyph_last_progress_us;
    BlitGlyphUpload glyph_upload;
    char glyph_set[BLIT_GLYPH_SET_ID_MAX + 1];
    long glyph_uid;
    /* Gitea #217: answered from its headers, its body perhaps still on the
       way: the write side is shut and what still arrives is read and
       dropped, until EOF, BLIT_HTTP_LINGER_BYTES or linger_until_us. */
    int lingering;
    uint64_t linger_until_us;
    size_t linger_dropped;
    char glyph_directory[PATH_MAX];
    int screenshot_output_index;
    /* ADR 0189: a settings request parked until its save is durable:
       1 PUT /v1/settings, 2 DELETE /v1/settings. */
    int settings_wait;
    unsigned long long settings_wait_generation;
    int settings_applied, settings_refused;
    int settings_old_columns, settings_old_rows;
    char settings_refusal[512];
    char response_header[512];
    size_t response_header_length;
    size_t response_header_offset;
    unsigned char *response_body;
    size_t response_body_length;
    size_t response_body_offset;
} BlitHttpClient;

typedef struct {
    int used;
    char id[128];
    char device_id[128];
    char target_session_id[128];
    int enabled;
} BlitInputRoute;

/* ADR 0064: the runtime owns one input device table and the API is a view of
 * it.
 *
 * Before this table there were two device models. /v1/input/devices opened
 * all 32 /dev/input/event* nodes on every GET and classified them with its
 * own heuristics (KEY_A || KEY_ENTER for a keyboard); evdev_register_path
 * held the fds the runtime actually polls, keyed by path, using stricter
 * predicates (KEY_A && KEY_ENTER). So the inventory listed devices the
 * runtime never read -- on the live host, the consumer-control node of the
 * remote -- and could not say whether anything in it was live. The GET also
 * ran the scan that issue #16 measured at 3.46 seconds with the event loop
 * stalled behind it.
 *
 * The table is populated by the scan that already runs and is serialised from
 * memory. The per-kind fd arrays remain the poll set; a device's open state
 * and its counters are found by looking its node up in them, so there is one
 * source of truth for each fact rather than a copy that can drift. */
#define BLIT_INPUT_KIND_KEYBOARD 1
#define BLIT_INPUT_KIND_POINTER 2
#define BLIT_INPUT_KIND_GAMEPAD 4

#define BLIT_INPUT_CAP_REL_X 1
#define BLIT_INPUT_CAP_REL_Y 2
#define BLIT_INPUT_CAP_BUTTONS 4
#define BLIT_INPUT_CAP_KEYS 8
#define BLIT_INPUT_CAP_AXES 16
#define BLIT_INPUT_CAP_GAMEPAD_BUTTONS 32
/* EV_REP: the kernel autorepeats for this device, so its rate and delay are
   per-device kernel settings Blit can own (issue #66). Reported so a control
   panel can hide a control the hardware does not have rather than offer one
   that will be refused. */
#define BLIT_INPUT_CAP_REPEAT 64
/* A touchpad: where the finger is (EV_ABS with a finger tool), not how far it
   moved, read as a pointer through blit_touchpad.h. */
#define BLIT_INPUT_CAP_TOUCHPAD 128
/* A touchpad that reports multitouch slots: while it is pressed, the pointer
   follows the finger that moves, not the one holding the click (ADR 0193). */
#define BLIT_INPUT_CAP_MULTITOUCH 256

/* Issue #66. The kernel autorepeats for a device that reports EV_REP, and the
   delay and period are per-device kernel settings reached with EVIOCGREP and
   EVIOCSREP on a descriptor Blit already holds. Measured on 192.168.10.54:
   both work on the O_RDONLY descriptor the opener uses, so owning the repeat
   rate needs no change to how a device is opened.

   The rate is exposed in hertz because that is what a person adjusts, and
   converted to the kernel's whole-millisecond period -- so a read-back can
   differ from the request, and the read-back is what is reported. */
#define BLIT_INPUT_REPEAT_DELAY_MIN 10
#define BLIT_INPUT_REPEAT_DELAY_MAX 10000
#define BLIT_INPUT_REPEAT_RATE_MIN 1
#define BLIT_INPUT_REPEAT_RATE_MAX 255

/* A remapped key's role. The remap decides what a code *is*; #58's keymap
   decides what it *types*. They compose in that order, and a code with a role
   never reaches the keymap -- which is what makes CapsLock-as-Control work at
   all, since a modifier is not a character and no keymap entry could express
   it. BLIT_MODIFIER_NONE swallows the key, which is how "disable this key" is
   said. */
#define BLIT_MODIFIER_UNMAPPED (-1)
#define BLIT_MODIFIER_NONE 0
#define BLIT_MODIFIER_SHIFT 1
#define BLIT_MODIFIER_CTRL 2
#define BLIT_MODIFIER_ALT 3
#define BLIT_MODIFIER_ALTGR 4
#define BLIT_MODIFIER_META 5
#define BLIT_MODIFIER_CAPS_LOCK 6
#define BLIT_MODIFIER_NUM_LOCK 7
#define BLIT_MAX_MODIFIER_OVERRIDES 32

/* Issue #67. A pointer's buttons, as against the codes that produce them.
   The map's keys are evdev codes -- any of them, so BTN_SIDE can be made
   useful -- and its values are the three buttons a terminal mouse report can
   carry, plus `none` to disable one. */
#define BLIT_POINTER_BUTTON_LEFT 0
#define BLIT_POINTER_BUTTON_MIDDLE 1
#define BLIT_POINTER_BUTTON_RIGHT 2
#define BLIT_POINTER_BUTTON_NONE 3
#define BLIT_POINTER_BUTTON_UNMAPPED (-1)
/* Hibr #540: a pointer's further buttons, by X's numbers -- 8 back
   (BTN_SIDE), 9 forward (BTN_EXTRA), 10 (BTN_FORWARD), 11 (BTN_BACK) --
   as their indices here. To programs (INPUT btn), the input stream, and a
   terminal only for a chord its desktop keeps (INPUT keep). */
#define BLIT_POINTER_BUTTON_X8 8
#define BLIT_POINTER_BUTTON_X11 11

static int pointer_button_valid(int button)
{
    return (button >= BLIT_POINTER_BUTTON_LEFT && button <= BLIT_POINTER_BUTTON_RIGHT) ||
        (button >= BLIT_POINTER_BUTTON_X8 && button <= BLIT_POINTER_BUTTON_X11);
}
#define BLIT_MAX_BUTTON_OVERRIDES 16

#define BLIT_INPUT_SCROLL_STEP_DEFAULT 1
#define BLIT_INPUT_SCROLL_STEP_MAX 10
#define BLIT_INPUT_DEADZONE_MAX 50
#define BLIT_MAX_INVERT_AXES 16
#define BLIT_MIDDLE_BUTTON_WINDOW_DEFAULT 150
#define BLIT_MIDDLE_BUTTON_WINDOW_MIN 50
#define BLIT_MIDDLE_BUTTON_WINDOW_MAX 500



typedef struct {
    int used;
    int seen;
    char id[BLIT_INPUT_ID_CAPACITY];
    char node[128];
    char name[256];
    unsigned bustype;
    unsigned vendor;
    unsigned product;
    unsigned version;
    char uniq[64];
    char phys[128];
    unsigned kinds;
    unsigned capabilities;
    /* Configuration (ADR 0064 stage 2). It is held in memory, so a Blit
       restart resets it to these defaults and a controller re-applies what it
       wants; the collection revision dropping back toward 1 is the signal
       that it has to. Persisting it is a separate decision. */
    int enabled;
    int sensitivity_percent;
    int natural_scroll;
    char route_target[128];
    int route_enabled;
    /* What a key types is the system's xkb keymap, one for every keyboard
       (ADR 0231); a keyboard's own is its modifier roles and, below, its
       xkb state. The per-device keymap override (ADR 0064 stage 4) is gone. */
    /* Issue #67. A pointer's buttons, its scroll step, its acceleration
       profile, and a gamepad's deadzone and inverted axes. */
    int button_count;
    unsigned short button_codes[BLIT_MAX_BUTTON_OVERRIDES];
    unsigned char button_targets[BLIT_MAX_BUTTON_OVERRIDES];
    int scroll_step;
    int acceleration_adaptive;
    /* A touchpad's tap: a quick touch is a click (blit_touchpad.h). Off
       unless asked for, as macOS has it. */
    int tap_to_click;
    /* ADR 0193: with tapping on, a tap holds the button briefly so a second
       touch can drag. On unless switched off, as libinput has it, so the
       stored value is the switch-off. */
    int tap_drag_off;
    /* ADR 0193: the pad is ignored briefly after each key typed. On unless
       switched off, so the stored value is the switch-off. */
    int dwt_off;
    /* Issue #71. A left/right press is held briefly only when this opt-in
       emulation is enabled. The pending state belongs to the device, not the
       aggregate pointer, so two mice cannot complete each other's chord. */
    int middle_button_emulation_enabled;
    int middle_button_window_ms;
    int middle_pending_button;
    uint64_t middle_pending_deadline_us;
    int middle_emulated_down;
    unsigned int middle_suppressed_buttons;
    int deadzone_percent;
    int invert_axis_count;
    unsigned short invert_axes[BLIT_MAX_INVERT_AXES];
    /* Issue #66. What a key *is*, as against what it types. Sparse, by evdev
       code, per device for the same reason the keymap is. */
    int modifier_count;
    unsigned short modifier_codes[BLIT_MAX_MODIFIER_OVERRIDES];
    unsigned char modifier_roles[BLIT_MAX_MODIFIER_OVERRIDES];
    /* The repeat the kernel has for this device, read back after every set and
       at every modifier sync, so a controller sees what the hardware is doing
       rather than what Blit last asked for. `repeat_configured` is what makes
       a stored entry distinguishable from a machine's own defaults, which are
       not the same on every host. */
    int repeat_configured;
    int repeat_delay_ms;
    int repeat_period_ms;
    /* Where a fabricated node stands in for the kernel: a regular file fails
       every ioctl, so a gate could otherwise not reach this path at all. Only
       ever touched when BLIT_INPUT_ROOT is set. */
    int simulated_repeat_delay_ms;
    int simulated_repeat_period_ms;
    /* The lock states to apply when this keyboard is opened. -1 is unset,
       which leaves the kernel's own LED state as the authority -- the
       behaviour before this existed. */
    int caps_lock_boot;
    int num_lock_boot;
    /* ADR 0064 / issue #57: a device's own counters. They were slot-indexed
       arrays on the runtime, copied along by hand every time the poll set
       compacted, and reported by /v1/diagnostics/runtime keyed by a node path
       the inventory did not publish. */
    unsigned long long events;
    unsigned long long keys;
    unsigned long long pointer_syncs;
    unsigned long long pointer_motion;
    unsigned long long pointer_wheel;
    unsigned long long pointer_buttons;
    unsigned char key_held[(KEY_MAX + 8) / 8];
    /* ADR 0231: this keyboard's xkb state, on the keymap it was made for
       (blit_keyboard_xkb.h); its flags above are read from it. */
    struct xkb_state *xkb_state;
    struct xkb_keymap *xkb_keymap;
    /* ADR 0231 step 3: this keyboard's dead keys and compose sequences,
       fed once a press; the press's result (a XKB_COMPOSE_* status) and,
       composed, its text. */
    struct xkb_compose_state *compose;
    int compose_status;
    char compose_text[32];
    unsigned short console_switch_key;
    int shift;
    int ctrl;
    int alt;
    int altgr;
    int caps_lock;
    int num_lock;
    int present;
    unsigned long long first_seen_us;
    unsigned long long last_seen_us;
    unsigned long long revision;
} BlitInputDevice;


/* ADR 0064 stage 5: an audio device is one ALSA PCM in one direction, not one
 * card.
 *
 * The inventory this replaced listed a card, with a direction of "duplex"
 * when the card had both. The live host has six cards and nine PCMs, four of
 * them HDMI outputs on one card -- which a control panel has to be able to
 * tell apart, because choosing between "HDMI 0" and "HDMI 3" is the whole
 * point of choosing an output. It also hardcoded formats as s16le and never
 * reported channels or rates, which the schema already allowed.
 *
 * Like the input table this is built by a scan and served from memory: the
 * previous /v1/audio made 32 x 32 x 2 access() calls per request, which is
 * the same stall shape as issue #16. */
/* Issue #16: opening an evdev node is the one blocking call on the event-loop
 * thread, and the live host recorded a single one taking 3.456 seconds with
 * max_loop_gap_ms 3460.284 behind it. For those 3.46 s nothing was presented,
 * no input was dispatched and no client was serviced.
 *
 * There is no asynchronous open() for a character device, so the open moves to
 * a thread. The thread does all of the device I/O -- open, the classifier's
 * EVIOCGBIT probes, and the identity ioctls -- and hands back a record plus
 * the file descriptors, which are valid in the main thread because a thread
 * shares the descriptor table. Nothing in the record points at runtime state,
 * and the thread touches nothing but its two queues, so the boundary is the
 * queue and not a lock discipline spread through the server.
 *
 * The failure mode is the point: if a device wedges the opener, requests queue
 * behind it and hotplug stops working, while the loop keeps presenting and
 * serving. That is strictly better than the loop wedging with it. */
typedef struct {
    char path[128];
    int opened;                 /* the open() succeeded, whatever it found */
    int fd[3];                  /* one per kind: keyboard, pointer, gamepad */
    unsigned kinds;
    unsigned capabilities;
    unsigned bustype;
    unsigned vendor;
    unsigned product;
    unsigned version;
    char name[256];
    char uniq[64];
    char phys[128];
} BlitOpenedDevice;

typedef struct {
    int used;
    int seen;
    int present;
    char id[128];
    char card_id[64];
    int card;
    int device;
    int playback;
    char name[128];
    char subname[128];
    char format[32];
    int channels;
    int sample_rates[BLIT_MAX_SAMPLE_RATES];
    int sample_rate_count;
    int sample_rates_continuous;
    int is_default;
    int accessible;
    unsigned long long revision;
} BlitAudioDevice;

/* Issue #68. A card's mixer: one ALSA control element as the API reports it.
   `writable` is the card's own answer -- some elements are read-only and
   offering a control for one would be a lie. */
#define BLIT_MAX_AUDIO_CARDS 32
#define BLIT_MAX_AUDIO_CONTROLS 64
#define BLIT_MAX_AUDIO_CHANNELS 8

typedef struct {
    char name[BLIT_AUDIO_CONTROL_NAME_CAPACITY];
    unsigned numid;
    int index;
    int type;
    int channels;
    int minimum;
    int maximum;
    int step;
    int values[BLIT_MAX_AUDIO_CHANNELS];
    int value_count;
    int writable;
} BlitAudioControl;

/* The mixer belongs to the card, not to the PCM. ADR 0064's audio id is per
   PCM because that is what an application opens, and the live host has four
   HDMI outputs on one card -- so a mixer held per PCM would be four copies of
   one thing, and a write through one would leave the other three stale. */
typedef struct {
    int used;
    int seen;
    int present;
    int card;
    char card_id[64];
    int control_accessible;
    int control_count;
    int controls_truncated;
    int listed;
    BlitAudioControl controls[BLIT_MAX_AUDIO_CONTROLS];
    unsigned long long revision;
} BlitAudioCard;

typedef struct {
    unsigned long long display_id;
    int initialized;
} BlitOutput;

typedef struct {
    int used;
    char key[129];
    char method[8];
    char path[256];
    char payload[1024];
    int status;
    char reason[32];
    char content_type[64];
    char response[2048];
} BlitIdempotency;

typedef struct {
    int used;
    unsigned long long sequence;
    unsigned int subscription;
    char message[2304];
} BlitEventRecord;

/* ADR 0186: one pane's effects from document.effects, keyed as
   display_layouts and auxiliary_displays are, by output name and pane
   ordinal, so they follow the pane across restarts and hotplug. */
typedef struct {
    char output[64];
    int ordinal;
    BlitEffectSet set;
    /* The pane's own switch, off: its values are kept but nothing is drawn,
       exactly as for a pane with no effects. */
    int disabled;
} BlitPaneEffects;

typedef struct {
    char name[64];
    int row, column, rows, columns, primary;
} BlitNativeDesktopClient;

typedef struct {
    int used;
    unsigned long long id;
    unsigned long long revision;
    char display_id[128];
    int x;
    int y;
    int width;
    int height;
    uint32_t color;
    int opacity;
} BlitOverlay;

/* Input routes on one frame channel: one per image, so as many as a
   session may hold pictures (ADR 0226), with no number of their own. */
#define BLIT_FRAME_INPUT_ROUTES BLIT_GRAPHICS_MAX_IMAGES

typedef struct {
    int used;
    int fd;
    int authenticated;
    unsigned long long session_id;
    uid_t uid;  /* the peer's, from SO_PEERCRED at the connect and the hello */
    uint64_t accepted_us;  /* SR-17: the hello is due within 2 s of this */
    unsigned long long serial;  /* which connection, for a dmabuf's FRAME release */
    int version;  /* the hello's: 5, or 6 (ADR 0245 phase 2c: GLYPHS) */
    int hud_on;   /* the last HUD1 sent */
    /* ADR 0228: this channel's input routes to blit-compositor's input
       sockets, one per image it named in an accepted `INPUT sock`, the rest NULL
       (blit_frames_input.h). A desktop multiplexes its windows' pictures
       over one channel, so each picture has its own. ADR 0226: a table of
       `input_capacity` slots that grows on demand, freed with the channel. */
    struct BlitFrameInput **inputs;
    int input_capacity;
    /* ADR 0231: sent `KEYBOARD list`, so told the keyboards and every
       change of them (blit_frames.h, frame_keyboards). */
    int keyboards_wanted;
    /* Sent `DISPLAY rate`, so told its display's refresh rate and every
       change of it; the last told, in mHz (blit_frames.h). */
    int rate_wanted;
    unsigned long rate_sent_mhz;
} BlitFrameClient;

#define BLIT_FRAME_DELETED 64
#define BLIT_FRAME_PENDING 8
#define BLIT_HUD_STATUS_LINES 8
/* The most chords one `INPUT keep` names. */
#define BLIT_KEEP_MAX 256
#define BLIT_HUD_STATUS_BYTES 64
#define BLIT_HUD_STATUS_US 5000000ULL
#define BLIT_HUD_LINES (14 + 1 + BLIT_HUD_STATUS_LINES)
#define BLIT_HUD_COLUMNS 47
#define BLIT_HUD_GRAPH 60
#define BLIT_RECENT_SECONDS 10

/* ADR 0203: the performance panel on one output: its pixels and place,
   the text drawn into it (also reported), and a revision that changes only
   with the pixels. A line or the graph is redrawn only when it changed;
   the rows that changed since `base_revision` are the dirty band. */
typedef struct {
    unsigned char *rgba;
    size_t capacity;
    int x, y, width, height;
    unsigned long long revision, base_revision, layout;
    int dirty_y, dirty_height;
    char lines[BLIT_HUD_LINES][BLIT_HUD_COLUMNS * 4 + 1];
    unsigned long long line_signature[BLIT_HUD_LINES];
    unsigned long long graph_signature;
    int line_count;
} BlitHudPanel;

/* ADR 0203: what one output did over the last whole second, and its worst
   times over the last ten, kept whether or not the panel is shown so that
   the API reports every number the panel does. The counts are the
   output's own and its sessions', as they stood when the second began. */
typedef struct {
    unsigned long long presents, hud, late, effects, pictures, pointer, text;
    unsigned long long descriptor, kitty, sixel, refused;
    unsigned long missed;
    double draws_hz, late_hz, missed_hz, effects_hz, pictures_hz, pointer_hz,
        text_hz, other_hz, descriptor_hz, kitty_hz, sixel_hz, refused_hz;
    /* The last frame's draw and flip times; the worst of each in the
       current second and in each of the last ten; and the graph, each
       second's worst frame time. */
    double draw_ms, flip_ms, draw_second, flip_second, frame_second;
    double draw_worst[BLIT_RECENT_SECONDS], flip_worst[BLIT_RECENT_SECONDS];
    float graph[BLIT_HUD_GRAPH];
    int graph_next;
} BlitOutputRecent;
#define BLIT_FRAME_PENDING_US 2000000ULL

/* ADR 0202: an a=p that arrived on the PTY before its image's first frame
   arrived on the frame socket, held until the frame lands or the time is
   up. The fields are a Kitty placement's. */
typedef struct {
    int used;
    unsigned int image_id, id;
    int x, y, width, height, z, src_x, src_y, src_w, src_h, scroll_anchored;
    int quiet;
    uint64_t deadline_us;
} BlitPendingPlacement;

typedef struct {
    int used;
    unsigned long long id;
    pid_t process_id;
    int pty_fd;
    unsigned long long revision;
    char display_id[128];
    char pane_id[128];
    char state[16];
    char surface_id[128];
    int exit_code;
    int child_exited;
    int surface_retired;
    int focused;
    int surface_mode;
    /* External Hibr surfaces need the same attach-time reassert that a real
       terminal performs after establishing its PTY geometry.  Schedule it
       after startup output has made the desktop session live; do not inject a
       user key such as Escape, which has desktop meaning. */
    int attach_reassert_pending;
    /* #155: the PTY program has written; arms the geometry reassert. */
    int output_seen;
    uint64_t attach_reassert_due_us;
    int attach_reassert_attempts;
    int attach_reassert_max_attempts;
    /* Set while a startup or attach repair loop is owed or running, and
       cleared when it stops re-arming. A session that never needed one, or
       whose loop has finished, has its resize handling, so a later layout
       resize needs no loop of its own (blit#136). */
    int attach_unsettled;
    int attach_reassert_hibr_matches;
    int hibr_process;
    /* ADR 0167: the private directory of a Hibr session's default DT_LOG,
       made by the server (so it knows it) and removed when the session ends
       if nothing was written there (rmdir only removes an empty one: a log
       is kept for diagnosis). Empty when the request named DT_LOG. */
    char hibr_log_dir[PATH_MAX];
    int hibr_desktop_primary;
    int hibr_desktop_join;
    /* Let a frame barrier time out; not waited for until it draws again. */
    int hibr_frame_barrier_excluded;
    char hibr_desktop_session[128];
    unsigned long long native_login_id;
    pid_t native_owner_pid;
    unsigned long long native_owner_start_ticks;
    uint64_t native_retire_due_us;
    pid_t hibr_owner_pid;
    int hibr_owner_registered;
    int hibr_resume_requested;
    int hibr_attach_unresolved;
    int login_manager;
    int login_exit_reported;
    /* ADR 0125: private, single-use post-authentication handoff. Never a
       desktop-owner declaration and never persisted. */
    int login_identity_fd;
    int login_identity_state; /* 0 unavailable, 1 waiting, 2 verified, 3 rejected */
    char login_identity_reason[64];
    uid_t login_identity_uid;
    gid_t login_identity_gid;
    pid_t login_identity_pid;
    char login_identity_kind[16];
    char login_client_name[64];
    int login_desktop_state; /* 0 waiting, 1 ready, 2 error */
    char login_desktop_reason[64];
    uint64_t login_desktop_observed_us;
    pid_t login_desktop_pid;
    unsigned long long login_desktop_start_ticks;
    int login_desktop_geometry[7]; /* union rows/cols, row/col/rows/cols, primary */
    int login_desktop_client_count;
    BlitNativeDesktopClient login_desktop_clients[BLIT_MAX_NATIVE_CLIENTS];
    /* Cell requests the owner has had accepted for this session's surface,
       and when it registered. A desktop whose owner registered and then never
       painted is the blank-but-healthy state of issue #32, and these are what
       make it visible instead of a guess. */
    unsigned long long hibr_owner_writes;
    uint64_t hibr_owner_registered_us;
    int hibr_unpainted_reported;
    char hibr_session_token[64];
    /* ADR 0202: the secret a frame client proves it is in this session
       with, the account the session's frames may come from, the image ids
       deleted lately (a frame for one is ENOENT), and the counts. */
    char frame_token[40];
    uid_t frame_uid;
    /* ADR 0245 section 1: the installed glyph sets its cells may draw and
       its lookups see -- the shipped and system sets and one uid's. Its
       uid, set by session_glyph_view, the one place that says whose. */
    BlitGlyphView glyph_view;
    unsigned int frame_deleted[BLIT_FRAME_DELETED];
    int frame_deleted_next;
    unsigned long frames_accepted, frames_refused, frames_stale, frames_superseded;
    /* ADR 0223: dmabuf frames accepted, refused by reason (no import here,
       a format or modifier it cannot read, an import that failed, a
       malformed or out-of-bounds frame) and released. */
    unsigned long dmabuf_accepted, dmabuf_released;
    unsigned long dmabuf_refused_unavailable, dmabuf_refused_format;
    unsigned long dmabuf_refused_import, dmabuf_refused_invalid;
    char frames_last_error[32];
    /* ADR 0228: events this session's input routes sent, and the last
       thing that went wrong with one (kept after the route ends). */
    unsigned long frame_input_events;
    /* `INPUT keep` (ADR 0231): the desktop's reserved chords, each a key
       (evdev code, by the US base key) and an exact modifier set (1 ctrl,
       2 alt, 4 shift, 8 super), withheld from this session's routes. */
    int keep_count;
    unsigned short keep_codes[BLIT_KEEP_MAX];
    unsigned char keep_mods[BLIT_KEEP_MAX];
    /* The input method's keys (INPUT imekeys, ADR 0233): cycle, back and
       teach, each a chord in keep's grammar, code 0 when unset. A press of
       one goes to the focused route as `INPUT ime <id> <action> <code>`, in
       key order, instead of the key. */
    unsigned short imekey_codes[3];
    unsigned char imekey_mods[3];
    unsigned long frame_input_dropped;  /* lines an INPUT sock route could not write */
    char frame_input_error[32];
    int frame_connections;
    BlitPendingPlacement frame_pending[BLIT_FRAME_PENDING];
    /* ADR 0203: the latest STA1 from a frame client, for the panel. */
    char status_lines[BLIT_HUD_STATUS_LINES][BLIT_HUD_STATUS_BYTES + 1];
    int status_count;
    uint64_t status_us;
    /* Kitty and Sixel payloads parsed, so a display's panel can say which
       pictures are its own. */
    unsigned long long graphics_kitty, graphics_sixel;
    int terminal_escape;
    /* Hibr emits a single SGR containing bold plus truecolor foreground and
       background (three decimal components each).  A 32-byte buffer cuts
       that sequence in the middle and leaks its tail as terminal text. */
    char terminal_csi[128];
    int terminal_csi_length;
    /* PTY reads may split a UTF-8 scalar between system calls. Keep a valid
       leading prefix until the next read instead of converting it to '?'. */
    unsigned char terminal_utf8_pending[4];
    int terminal_utf8_pending_length;
    int terminal_string_type;
    char terminal_string[BLIT_TERMINAL_STRING_CAPACITY];
    int terminal_string_length;
    /* A DCS longer than terminal_string moves here, up to
       BLIT_TERMINAL_DCS_MAX; overflow marks one that passed it. */
    char *terminal_string_heap;
    size_t terminal_string_heap_length;
    size_t terminal_string_heap_capacity;
    int terminal_string_overflow;
    /* Kitty continuation chunks intentionally omit `i=`. Keep the image
       selected by the opening transmission until its final chunk arrives;
       this is per PTY stream, not global state. */
    unsigned int terminal_kitty_upload_id;
    int terminal_kitty_upload_active;
    /* The q= of the opening chunk: continuations may leave q out, and that
       must not turn a quiet transmission's reply on. */
    int terminal_kitty_upload_quiet;
    /* ADR 0200: a transmission that replaces an image already complete
       (a=t/a=T with its id) or edits its root frame (a=f, r=1) is decoded
       here, and merged into the image only when its last chunk arrives, so
       what is shown never holds half an upload. mode is 1 to replace, 2 to
       edit the rectangle at (x, y), blending unless X=1 asked to overwrite. */
    BlitGraphicsImage terminal_kitty_stage;
    int terminal_kitty_stage_mode;
    int terminal_kitty_stage_x;
    int terminal_kitty_stage_y;
    int terminal_kitty_stage_blend;
    /* ADR 0243 step 2: the Glyph Protocol's coverage queries answered in
       the current second, against BLIT_GLYPH_QUERY_BUDGET. */
    uint64_t terminal_glyph_window_us;
    int terminal_glyph_queries;
    char terminal_title[128];
    char terminal_clipboard[4096];
    char terminal_notification[1024];
    char terminal_default_foreground[32];
    char terminal_default_background[32];
    char terminal_link_uris[32][256];
    int terminal_link_count;
    uint16_t terminal_link;
    /* G0-G3: 1 where DEC Special Graphics is designated. GL is the set
       invoked for printing; a single shift (2 or 3) applies to the next
       character only. */
    int terminal_charset_dec[4];
    int terminal_charset_gl;
    int terminal_charset_single_shift;
    int terminal_charset_designating;
    uint32_t terminal_last_codepoint;
    int terminal_last_width;
    int terminal_emoji_layout;
    int terminal_cluster_active;
    int terminal_cluster_x, terminal_cluster_y;
    BlitCellCluster terminal_last_cluster;
    uint32_t terminal_foreground;
    uint32_t terminal_background;
    /* The sixel colour registers, which belong to the session rather than to
       one DCS string: a stream may define its palette once and then send
       several images (issue #10). Built on first use so a session that never
       draws pays nothing, and dropped by RIS and DECSTR. */
    uint32_t terminal_sixel_palette[BLIT_SIXEL_COLOR_REGISTERS];
    int terminal_sixel_palette_ready;
    /* Gitea #212: FNT's alternative fonts 1-9, each a selectable registry
       face's number, 0 unbound; per session, dropped by RIS and DECSTR. */
    unsigned char terminal_font_slots[10];
    /* DECSDM (mode 80) and xterm's 8452. DECSDM *set* is display mode, which
       homes the image and leaves the cursor alone; reset -- the power-up
       default -- is sixel scrolling. That polarity is DEC's and current
       xterm's; xterm had it inverted for years, so the name of the mode is
       worth reading twice (issue #11). */
    int terminal_sixel_display_mode;
    int terminal_sixel_cursor_right;
    uint32_t terminal_attributes;
    int terminal_foreground_set;
    int terminal_background_set;
    int terminal_alternate;
    int terminal_saved_x;
    int terminal_saved_y;
    BlitSavedCursor terminal_saved_cursor[2];
    BlitSavedCursor terminal_alternate_saved_cursor;
    int terminal_dec_cursor_saved;
    int terminal_dec_cursor_saved_x;
    int terminal_dec_cursor_saved_y;
    int terminal_application_cursor;
    int terminal_application_keypad;
    /* Kitty keyboard flags: disambiguation, event types, all-key reporting.
       Main/alternate screens have independent bounded prior-state stacks. */
    unsigned terminal_keyboard_flags[2];
    unsigned terminal_keyboard_stack[2][16];
    unsigned terminal_keyboard_depth[2];
    int terminal_wrap_pending;
    int terminal_origin_mode;
    int terminal_autowrap;
    /* DECSACE: whether DECCARA and DECRARA act on a rectangle (the default)
       or on the stream between its corners. */
    int terminal_attribute_extent_stream;
    int terminal_newline_mode;
    int terminal_insert_mode;
    int terminal_alternate_mode;
    int terminal_focus_reporting;
    int terminal_bracketed_paste;
    int terminal_mouse_mode;
    int terminal_mouse_sgr;
    /* DEC 1016, SGR-Pixels: the SGR encoding with the pointer's position in
       pixels of the surface rather than in cells. It implies the SGR form
       whether or not 1006 is also set, as in xterm. */
    int terminal_mouse_pixels;
    /* Mode ?7701, pointer lock (ADR 0198, #139): engaged only while this
       session has focus. The pointer stays still and hidden, and the
       program is sent raw movement instead of positions. */
    int terminal_pointer_lock;
    /* Blit took the lock back but the program's input was full, so the
       notice that says so is still to be written. */
    int terminal_pointer_lock_notice;
    /* The program sent `?7701l`. Resolved by service_pointer_lock, which
       can see the other sessions: a give-back from any view of a desktop
       releases the lock wherever that desktop holds it. */
    int terminal_pointer_lock_giveback;
    /* Whether this session's lock has been logged as engaged, and why it
       was taken back when it was: every engage and release is logged once,
       with its reason, so an incident leaves a record. */
    int terminal_pointer_lock_logged;
    const char *terminal_pointer_lock_reason;
    /* Requests for the lock refused because the session lacked focus or had
       ended: which session a program asked on, and that it was refused, is
       otherwise invisible from outside. */
    unsigned long terminal_pointer_lock_refusals;
    unsigned long terminal_pointer_lock_takes;  /* locks begun: a warp is for the end of its own */
    /* OSC 22 (#138): the pointer shapes the program asked for, innermost
       last. Names are stored as sent; the art they resolve to is decided
       when the pointer is drawn over this session. */
    char terminal_pointer_stack[BLIT_POINTER_STACK_DEPTH][32];
    int terminal_pointer_depth;
    int terminal_synchronized;
    int terminal_frame_batch;
    /* Pixel geometry advertised to child programs and used by Kitty/Sixel.
       This is the renderer's actual cell size, including font scaling. */
    int terminal_cell_width;
    int terminal_cell_height;
    char terminal_term[64];
    uint32_t terminal_underline_color;
    int terminal_underline_color_set;
    /* ADR 0226: the session's pictures, a table of `graphics_count`
       records that grows on demand (doubling) up to BLIT_GRAPHICS_MAX_IMAGES.
       Each record is allocated on its own and lives until the session ends,
       reused when free (`used` 0), so a BlitGraphicsImage pointer held
       across calls -- the GPU texture cache's key, `shown` while a new
       picture is made -- stays valid memory, as a slot of the old fixed
       array did. An idle session holds none. */
    BlitGraphicsImage **graphics;
    int graphics_count;
    int graphics_table;
    /* ADR 0226: what this session's pictures are charged (and the server
       budget through it), and why pictures were freed or refused. */
    BlitGraphicsBudget graphics_budget;
    unsigned long graphics_freed_unshown, graphics_freed_budget;
    unsigned long graphics_refused_ceiling, graphics_refused_budget;
    unsigned long graphics_rejected;
    unsigned long graphics_evicted;
    char graphics_last_error[64];
    /* Kitty deletes by their d= letter, in kitty_delete_kinds order, and
       the images a capital-letter delete freed. An image a program still
       believed placed vanished once with nothing able to say what removed
       it; these and the trace below say. */
    unsigned long kitty_deletes[16];
    unsigned long kitty_delete_freed;
    /* Deletes and other frees waiting for the trace: the parser has no
       runtime, so they are logged in the service pass, as the pointer
       lock's give-back is. A full queue counts what it could not keep. */
    char graphics_trace_pending[BLIT_GRAPHICS_TRACE_PENDING][112];
    int graphics_trace_pending_count;
    unsigned long graphics_trace_dropped;
    /* A diagnostic capture of this session's raw PTY output, armed with
       POST .../output-capture and read with GET: the bytes exactly as they
       arrived, before the parser, with each read's offset and time. Bounded,
       explicit, and freed on read-out (DELETE) or with the session. */
    unsigned char *capture;
    size_t capture_length, capture_capacity;
    uint64_t capture_started_us, capture_until_us;
    unsigned capture_reads;
    unsigned (*capture_index)[2];       /* {offset, milliseconds since start} */
    int capture_truncated;
} BlitSession;

enum {
    BLIT_SURFACE_TERMINAL = 0,
    BLIT_SURFACE_EXTERNAL = 1,
    BLIT_SURFACE_MIRROR = 2
};

/* ADR 0128: live intent is volatile; settings remain the durable default. */
typedef struct {
    char output[64];
    int pane_ordinal;
    char pane_id[128];
    char client_name[64];
    unsigned long long session_id;
    unsigned long long login_id;
    pid_t owner_pid;
    unsigned long long owner_ticks;
    int attempted;
    int placement; /* 0 pending, 1 worker, 2 confirming, 3 confirmed, -1 failed */
    int row_offset;
    int column_offset;
    uint64_t placement_observed_after_us;
    const char *state;
    const char *reason;
} BlitAuxiliaryBinding;

typedef struct {
    int display_count;
    unsigned long long kms_inventory_revision;
    BlitDisplay displays[BLIT_MAX_DISPLAYS];
    int pane_count;
    BlitPane panes[BLIT_MAX_PANES];
    int pane_columns;
    int pane_rows;
    unsigned long long topology_revision;
    int render_pending;
    uint64_t terminal_frame_quiet_until_us;
    /* Per output: views on different monitors cannot flip together, so a
       barrier holds one monitor's views only. */
    uint64_t hibr_frame_barrier_until_us[BLIT_MAX_DISPLAYS];
    uint64_t hibr_frame_barrier_activity_us[BLIT_MAX_DISPLAYS];
    uint64_t render_last_us;
    int render_interval_ms;
    int render_effective_interval_ms;
    int boot_render_interval_ms;
    int boot_pane_columns;
    int boot_pane_rows;
    int boot_kms_async_pageflip;
    /* ADR 0181: the native backend's compositor, "cpu" or "gles". Read by
       blit_kms_open through BLIT_KMS_COMPOSITOR, so a change applies at the
       next start. */
    int boot_kms_compositor_gles;
    int kms_compositor_gles;
    int kms_compositor_configured;
    /* A GLES start is marked beside the settings document until it has been
       healthy for a while; a marker found at startup means the last one
       crashed, so that run uses CPU (ADR 0181). */
    char gles_guard_path[300];
    /* Gitea #162: the display start's phase on disk while it runs ("drm",
       "gles", "outputs"); a start that finds it from one that hung in
       "drm" or "outputs" serves the API with no displays. */
    char display_guard_path[300];
    int display_guard_active, display_guard_skip, display_guard_clear;
    unsigned long long display_guard_since_us;
    char display_guard_phase[16];
    int gles_guard_active;
    uint64_t gles_guard_since_us;
    int boot_expect_desktop;
    int display_backend_configured;
    int render_interval_configured;
    int pane_layout_configured;
    int kms_async_pageflip;
    int kms_async_configured;
    int expect_desktop_configured;
    int font_configured;
    char boot_font_path[512];
    int boot_font_scale_tenths;
    uint64_t render_next_us[BLIT_MAX_DISPLAYS];
    /* Late compose (0.2.20): how long before an output's next vblank its
       frame is composed, adapted from flips that missed their vblank. */
    int kms_frame_timing_immediate;
    int boot_kms_frame_timing_immediate;
    int kms_frame_timing_configured;
    /* ADR 0188: the frame clock for animated effects. It ticks an output
       only while one of its panes has an animated effect it can draw and
       the output is presenting; each tick re-presents, never recomposes.
       effects_animation_hz is the setting: 0 is "auto" (each output's own
       refresh), otherwise a ceiling of 10-240 Hz, met by ticking every
       Nth vblank; output_animation_hz
       turns it into an output's rate. */
    int effects_animation_hz;
    int effects_animation_hz_configured;
    /* ADR 0245 section 3: the codepoints each uid may be allocated in the
       ledger's life, 0 through BLIT_GLYPH_USER_QUOTA (the default). */
    unsigned long glyph_user_quota;
    int glyph_user_quota_configured;
    /* ADR 0245 phase 2c: the system sources a rescan reads; the setting,
       else BLIT_GLYPH_SYSTEM_DIRS (colon-separated, empty for none; for
       gates), else /var/lib/hibr/glyphs. */
    char glyph_system_dirs[BLIT_GLYPH_SYSTEM_DIRS_MAX][256];
    int glyph_system_dir_count;
    int glyph_system_dirs_configured;
    uint32_t animation_due;
    uint64_t animation_next_us[BLIT_MAX_DISPLAYS];
    /* When each output last presented anything, read from its KMS present
       count: a tick only fills a gap, never competes with real frames for
       the flip. */
    uint64_t output_presented_us[BLIT_MAX_DISPLAYS];
    unsigned long long output_present_calls[BLIT_MAX_DISPLAYS];
    uint64_t kms_lead_us[BLIT_MAX_DISPLAYS];
    unsigned long long kms_late_seen[BLIT_MAX_DISPLAYS];
    unsigned long long kms_on_time_seen[BLIT_MAX_DISPLAYS];
    unsigned long long kms_on_time_at_change[BLIT_MAX_DISPLAYS];
    /* The compose time aimed at, and frames composed after their vblank had
       already passed (the loop was busy through the slot). */
    int kms_slot_missed[BLIT_MAX_DISPLAYS];
    unsigned long long kms_slot_misses[BLIT_MAX_DISPLAYS];
    uint64_t kms_slot_checked_us;
    unsigned long render_missed_deadlines[BLIT_MAX_DISPLAYS];
    int test_refresh_override;
    int session_count;
    unsigned long long next_session_id;
    BlitSession sessions[BLIT_MAX_SESSIONS];
    /* Terminal grids are allocated only for live sessions.  Keeping the
       maximum-size grid inline for every slot made an idle gateway commit a
       large amount of memory before it had a client. */
    BlitSurface *surfaces[BLIT_MAX_SESSIONS];
    unsigned long long next_frame_id;
    unsigned long long frame_revision;
    unsigned long long next_event_sequence;
    unsigned int mouse_buttons;
    /* Which keys are physically down, across every keyboard. The three
       modifier flags are derived from this: holding both Shift keys and
       releasing one left a single boolean saying Shift was up, and a device
       that disappeared mid-hold left it stuck down forever. */
    /* The cell the last motion report named, so the next sample inside the
       same cell is not reported again. */
    unsigned long long motion_report_session;
    int motion_report_column;
    int motion_report_row;
    /* A pixel report changes with every sample, so motion in pixels is held
       to one report a frame: the newest position waits here until
       BLIT_MOTION_PIXEL_US has passed since the last one was written. A
       click writes it first, so a press never arrives before the motion
       that led to it. */
    int motion_pending;
    unsigned long long motion_pending_session;
    char motion_pending_report[64];
    uint64_t motion_sent_us;
    /* Pointer lock (ADR 0198): raw counts moved and not yet reported,
       summed, sent at most once a frame like pixel motion. */
    int pointer_lock_dx;
    int pointer_lock_dy;
    /* When a locked program was first seen not reading its input: two
       seconds of that and Blit gives the pointer back (ADR 0198). */
    uint64_t pointer_lock_stalled_us;
    uint64_t pointer_lock_checked_us;
    unsigned long long diagnostic_pointer_lock_reports;
    unsigned long long diagnostic_pointer_lock_releases;
    /* Every engage, and every release by its reason. */
    unsigned long long diagnostic_pointer_lock_engages;
    unsigned long long diagnostic_pointer_lock_released_program;
    unsigned long long diagnostic_pointer_lock_released_desktop_view;
    unsigned long long diagnostic_pointer_lock_released_focus;
    unsigned long long diagnostic_pointer_lock_released_stall;
    unsigned long long diagnostic_pointer_lock_released_reset;
    unsigned long long diagnostic_pointer_lock_released_exit;
    int font_scale_tenths;
    /* Exactly one size policy: positive pixels imply scale_tenths == 0. */
    int font_size_px;
    /* ADR 0218: BlitRasterHinting of text glyphs; zero is full, the default. */
    int font_hinting;
    int pointer_valid;
    /* The appearance the settings API chose. What is drawn is
       pointer_shown_art: the same palette, size and shadow, with the shape a
       program under the pointer asked for by OSC 22 (#138). */
    BlitPointerArt pointer_art;
    BlitPointerArt pointer_shown_art;
    /* ADR 0234: shake to find the pointer -- the detector, its settings, the
       art built once at the largest size (every shake size resampled from
       it), when to tick next (0 at rest), and since when the loop has had
       nothing to render (the master is built in such a quiet moment). */
    BlitShake shake;
    BlitShakeConfig shake_config;
    BlitPointerArt *shake_master;
    uint64_t shake_next_us;
    uint64_t shake_quiet_since_us;
    unsigned long long diagnostic_pointer_shake_sizes;
    /* ADR 0235: the busy pointer goes round. pointer_spun_art is the shown
       art with its spokes dimmed for the phase (the shown art itself, the
       cache key, never changes per frame); the phase now (-1 when the
       pointer is not the busy one), when to step next (0 when not), and
       how long a turn takes. */
    BlitPointerArt pointer_spun_art;
    int pointer_spin_phase;
    uint64_t spin_next_us;
    int busy_spin_ms;
    BlitBusyConfig busy_config;
    unsigned long long busy_revision;   /* bumped when busy_config changes */
    unsigned long long diagnostic_pointer_spin_frames;
    int pointer_hidden;
    int pointer_output;
    float pointer_x;
    float pointer_y;
    float previous_pointer_x;
    float previous_pointer_y;
    int previous_pointer_output;
    int pointer_dirty;
    /* Pointer damage is retained per output until that output has reached a
       refresh deadline.  A single global dirty bit loses the new cursor when
       two outputs have different phases and only one is due. */
    unsigned int pointer_dirty_outputs;
    int evdev_mouse_fds[BLIT_MAX_INPUT_DEVICES];
    char evdev_mouse_paths[BLIT_MAX_INPUT_DEVICES][128];
    int evdev_mouse_count;
    int evdev_mouse_reported[BLIT_MAX_INPUT_DEVICES];
    unsigned int evdev_mouse_buttons[BLIT_MAX_INPUT_DEVICES];
    /* Each pointer slot's touchpad state; active is 0 for a mouse. */
    BlitTouchpad evdev_touchpads[BLIT_MAX_INPUT_DEVICES];
    /* Until when the touchpads are paused by typing (ADR 0193). */
    uint64_t typing_until_us;
    /* open() calls the device scan has made, lifetime. The scan used to open
       every path once per kind, so this is how the reduction to one probe per
       path is measured rather than asserted. */
    unsigned long long diagnostic_evdev_scan_opens;
    int evdev_keyboard_fds[BLIT_MAX_INPUT_DEVICES];
    char evdev_keyboard_paths[BLIT_MAX_INPUT_DEVICES][128];
    int evdev_keyboard_count;
    int evdev_keyboard_reported[BLIT_MAX_INPUT_DEVICES];
    /* The most of each kind this process has ever had open. `input_device_missing`
       used to fire only when a count reached zero, which sounds like the right
       threshold until a machine has one stray HID interface left: on
       2026-10-11 a USB hub took the live host's keyboard and mouse away and
       the warning stayed silent, because a microphone's remote-control
       interface still counted as a keyboard and a pointer. Diagnostics said
       `warnings: []` while the operator had no input at all.

       A peak is per-process on purpose: it is the difference between what this
       machine had and what it has, and a restart is the deliberate way to say
       "this is the new normal". */
    int evdev_keyboard_peak;
    int evdev_mouse_peak;
    int evdev_gamepad_peak;
    int evdev_gamepad_fds[BLIT_MAX_INPUT_DEVICES];
    char evdev_gamepad_paths[BLIT_MAX_INPUT_DEVICES][128];
    int evdev_gamepad_count;
    int evdev_gamepad_reported[BLIT_MAX_INPUT_DEVICES];
    /* The opener thread's two queues, its wake pipe and the paths it has been
       asked about but has not answered for yet. */
    pthread_t opener_thread;
    int opener_running;
    pthread_mutex_t opener_lock;
    pthread_cond_t opener_wake;
    char opener_requests[BLIT_MAX_OPEN_QUEUE][128];
    int opener_request_count;
    BlitOpenedDevice opener_results[BLIT_MAX_OPEN_QUEUE];
    int opener_result_count;
    char opener_pending[BLIT_MAX_OPEN_QUEUE][128];
    int opener_pending_count;
    int scan_sweep_pending;
    int scan_sweep_announce;
    /* Issue #55: when every output last had a session on it, and whether this
       deployment expects one. A restart leaves the host with no desktop, and
       the health document said nothing. */
    int expect_desktop;
    uint64_t outputs_idle_since_us;
    int login_enabled;
    unsigned long long login_session_id;
    uint64_t login_restart_due_us;
    char login_command[256];
    char login_script[256];
    char login_session_command[512];
    char login_display_id[128];
    char login_pane_id[128];
    char login_preferred_pane_id[128];
    char boot_login_pane_id[128];
    int boot_login_enabled;
    int login_fallback_wait;
    /* When a preferred login pane was first found missing, so a monitor that
       is slow to wake is waited for a moment before its place is given to
       whichever pane came up first. 0 while it is present or none is set. */
    uint64_t login_preferred_missing_us;
    int login_start_reported;
    /* One asynchronous native observer, scoped to a login generation. */
    pid_t login_observer_pid;
    int login_observer_fd;
    unsigned long long login_observer_session;
    uint64_t login_observer_deadline_us;
    uint64_t login_observer_due_us;
    int login_observer_cancelled;
    char login_observer_output[4096];
    size_t login_observer_length;
    char hibr_runtime_version[64];
    int hibr_runtime_probe_ok;
    int hibr_runtime_abi;
    int hibr_exe_known;  /* an identity (or "missing") is recorded */
    dev_t hibr_exe_dev;
    ino_t hibr_exe_ino;
    struct timespec hibr_exe_mtime;
    uint64_t hibr_checked_us;
    unsigned long long diagnostic_open_requests;
    unsigned long long diagnostic_open_requests_dropped;
    double diagnostic_max_open_ms;
    char listener_bind[64];
    int listener_port;
    int unauthenticated_network;
    int evdev_watch_fd;
    int snd_watch_fd;
    int audio_rescan_requested;
    /* The chord that stops the server from the keyboard. X11 called it zap,
       and it exists for the same reason: when the screen is wrong or input is
       not reaching anything, the operator is sitting in front of a machine
       whose only other control channel is the API they may not be able to
       get to. It is deliberately a *shutdown* and not a restart -- the unit's
       Restart=on-failure does not re-run a clean exit, so this stops the
       server and leaves it stopped.

       Programmable rather than hardwired, because which chord is safe depends
       on what else is running: a desktop that uses Ctrl+Alt+Backspace itself
       wants a different one, and a kiosk wants it disabled. */
    int shutdown_key_enabled;
    int shutdown_key_code;
    unsigned shutdown_key_modifiers;
    int evdev_rescan_requested;
    /* A rescan is the only thing that retires an absent device, and it is
       armed by inotify. A burst of removals -- a USB hub dropping thirteen
       nodes at once, which the live host did on 2026-10-11 -- coalesces into
       one flag, so the single scan can run while some of those nodes still
       exist and mark them seen. Nothing then arms another scan, and a device
       that is gone stays `present` for the life of the process: measured
       here at 56 seconds and counting, with kinds wiped to `other`.

       So a watch event also sets a resettle deadline, and the loop rescans
       once more after the burst has finished arriving. Idle cost is nothing;
       it only ever fires after a real change. */
    uint64_t evdev_resettle_us;
    float evdev_mouse_x;
    float evdev_mouse_y;
    BlitStream streams[BLIT_MAX_STREAMS];
    BlitHttpClient http_clients[BLIT_MAX_HTTP_CLIENTS];
    BlitInputRoute input_routes[16];
    unsigned long long input_routes_revision;
    BlitInputDevice input_devices[BLIT_MAX_INPUT_DEVICES];
    unsigned long long input_devices_revision;
    /* ADR 0228: the keyboard GET /v1/input/keymap serves by default -- the
       one whose key came last ("" before any) -- and the revision of what
       it serves (its keymap and repeat), sent to blit-compositor's input
       routes as `INPUT keymap` with the keymap itself when it changes. */
    char keymap_device_id[BLIT_INPUT_ID_CAPACITY];
    unsigned long long keymap_revision;
    BlitAudioDevice audio_devices[BLIT_MAX_AUDIO_DEVICES];
    BlitAudioCard audio_cards[BLIT_MAX_AUDIO_CARDS];
    unsigned long long audio_cards_revision;
    unsigned long long audio_devices_revision;
    unsigned long long displays_revision;
    /* The physical device whose events are being dispatched right now, or
       NULL. ADR 0064 stage 3 routes per device, and the alternative was
       threading a device through keyboard_target and seven
       input_route_target call sites, several of which have no device and
       would all pass NULL. A field is honest here because the input path is
       single-threaded and synchronous: a device's events are fully dispatched
       before the next device's drain begins. The discipline that makes it
       safe is that it is set at the top of a drain and cleared at the bottom,
       so no resolution can ever see a device from a previous drain. */
    BlitInputDevice *input_source;
    BlitOutput outputs[BLIT_MAX_DISPLAYS];
    BlitIdempotency idempotency[BLIT_MAX_IDEMPOTENCY];
    BlitEventRecord event_history[BLIT_MAX_EVENT_HISTORY];
    unsigned int next_event_history;
    BlitPaneEffects pane_effects[BLIT_MAX_PANES];
    int pane_effect_count;
    /* document.effects.enabled is false: no pane draws any effect. */
    int effects_disabled;
    unsigned long long effects_revision;
    BlitOverlay overlays[BLIT_MAX_OVERLAYS];
    unsigned long long next_overlay_id;
    char auth_token[256];
    /* ADR 0249: a second key, which opens only the routes marked ROUTE_LOOK;
       empty, there is none. */
    char look_token[256];
    /* The displays seen since the start, for GET /v1/health: one that is
       switched off or unplugged stays, since its going says someone went. */
    struct { char name[128]; int width, height; } displays_seen[BLIT_MAX_DISPLAYS * 2];
    int displays_seen_count;
    char command_allowlist[1024];
    int output_count;
    uint32_t kms_retry_outputs;
    unsigned long long kms_vblank_traced[BLIT_MAX_DISPLAYS];
    /* Issue #69. A DRM connector's power state is read at most once a second:
       it is three ioctls per connector and nothing changes it but Blit. */
    uint64_t display_power_checked_us;
    BlitKms *kms;
    BlitFont font;
    /* ADR 0062: the 16x16 font for cells a wide character occupies. Its
       glyph_count is zero when it could not be loaded, which is the test for
       whether a wide cell can be drawn from it. */
    BlitFont wide_font;
    uint64_t started_us;
    unsigned long long diagnostic_frames;
    double diagnostic_last_frame_gap_ms;
    double diagnostic_max_frame_gap_ms;
    uint64_t diagnostic_frame_rate_started_us;
    uint64_t diagnostic_frame_rate_last_us;
    unsigned long long diagnostic_frame_rate_frames;
    unsigned long long diagnostic_frame_rate_last_frames;
    double diagnostic_frame_rate_hz;
    unsigned long long diagnostic_frame_rate_window_ms;
    double diagnostic_frame_rate_max_render_ms;
    unsigned long long diagnostic_frame_rate_missed_deadlines;
    unsigned long long diagnostic_frame_rate_window_sequence;
    unsigned long long diagnostic_frame_rate_window_missed_start;
    double diagnostic_frame_rate_window_max_render_ms;
    /* The same without the loop thread's waiting for a processor
       (blit_own_time.h, ADR 0250). */
    struct {
        uint64_t select_from, select_to, loop;   /* waited so far, at these points of the loop */
        double window_render_ms, render_ms;
        double window_loop_ms, loop_ms, max_loop_ms;
        double max_evdev_scan_ms;
        double hud_total_ms;
        unsigned long long missed, window_missed_start, window_missed;
    } own;
    unsigned long long pixel_frames_accepted;
    unsigned long long pixel_frame_errors;
    unsigned long long pixel_frames_pending[BLIT_MAX_DISPLAYS];
    uint64_t pixel_frames_last_accepted_us;
    unsigned long long diagnostic_loop_iterations;
    unsigned long long diagnostic_terminal_reads;
    unsigned long long diagnostic_surface_commits;
    uint64_t diagnostic_surface_rate_started_us;
    uint64_t diagnostic_last_surface_commit_us;
    unsigned long long diagnostic_surface_rate_commits;
    unsigned long long diagnostic_surface_rate_last_commits;
    double diagnostic_surface_commit_hz;
    unsigned long long diagnostic_surface_commit_window_ms;
    unsigned long long diagnostic_surface_commit_window_sequence;
    double diagnostic_last_surface_commit_gap_ms;
    double diagnostic_max_surface_commit_gap_ms;
    unsigned long long diagnostic_frame_commits;
    unsigned long long diagnostic_present_calls;
    uint64_t diagnostic_last_loop_us;
    double diagnostic_last_loop_gap_ms;
    double diagnostic_max_loop_gap_ms;
    uint64_t diagnostic_loop_window_started_us;
    unsigned long long diagnostic_loop_window_ms;
    unsigned long long diagnostic_loop_window_sequence;
    double diagnostic_loop_window_max_gap_ms;
    double diagnostic_loop_window_current_max_gap_ms;
    double diagnostic_last_select_ms;
    double diagnostic_max_select_ms;
    double diagnostic_last_kms_present_ms;
    double diagnostic_max_kms_present_ms;
    double diagnostic_last_evdev_scan_ms;
    double diagnostic_max_evdev_scan_ms;
    double diagnostic_last_render_ms;
    /* When the newest synthetic input was injected (monotonic us): with a
       picture's frame_us, input-to-frame latency (ADR 0228 phase 0). */
    uint64_t diagnostic_last_inject_us;
    double diagnostic_max_render_ms;
    double diagnostic_last_terminal_ms;
    double diagnostic_max_terminal_ms;
    unsigned long long diagnostic_terminal_bytes;
    unsigned long long diagnostic_input_events;
    unsigned long long diagnostic_pointer_position_changes;
    double diagnostic_last_input_dispatch_ms;
    double diagnostic_max_input_dispatch_ms;
    unsigned long long diagnostic_evdev_mouse_events;
    unsigned long long diagnostic_evdev_mouse_syncs;
    unsigned long long diagnostic_evdev_mouse_motion_events;
    unsigned long long diagnostic_evdev_mouse_wheel_events;
    unsigned long long diagnostic_evdev_mouse_button_events;
    unsigned long long diagnostic_evdev_mouse_button_repeats_ignored;
    unsigned long long diagnostic_evdev_mouse_button_state_coalesced;
    uint64_t diagnostic_last_evdev_mouse_event_us;
    char diagnostic_last_evdev_mouse_path[128];
    char diagnostic_last_evdev_mouse_device_id[128];
    int diagnostic_last_evdev_mouse_device_present;
    /* The mouse has per-device counters and the keyboard had none, so a key
       that was read but not delivered could not be told apart from a device
       that was never opened. Both are reachable states and they have
       opposite fixes. */
    unsigned long long diagnostic_evdev_keyboard_events;
    unsigned long long diagnostic_evdev_keyboard_key_presses;
    unsigned long long diagnostic_evdev_keyboard_keys_delivered;
    unsigned long long diagnostic_evdev_keyboard_keys_undelivered;
    /* How many times the input routes asked which session is under the
       pointer: once a pointer event however many routes there are (0.3.85;
       0.3.83 asked once a route, and dragging grew clunky). */
    unsigned long long diagnostic_pointer_session_scans;
    /* Physical input the PTY would not take. The master is nonblocking, so a
       full input queue returns EAGAIN and the bytes are gone; these say so
       instead of letting the loss be invisible. */
    unsigned long long diagnostic_input_keys_dropped;
    unsigned long long diagnostic_input_reports_dropped;
    /* #233: frames of changed cells, the cells their one rectangle covered,
       the cells that had changed, and the frames where it covered a quarter
       of the surface for less than a quarter of that. */
    unsigned long long diagnostic_damage_frames;
    unsigned long long diagnostic_damage_cells_covered;
    unsigned long long diagnostic_damage_cells_changed;
    unsigned long long diagnostic_damage_frames_spread;
    unsigned long long diagnostic_evdev_service_budget_yields;
    uint64_t diagnostic_last_evdev_keyboard_event_us;
    char diagnostic_last_evdev_keyboard_path[128];
    char diagnostic_last_evdev_keyboard_device_id[128];
    int diagnostic_last_evdev_keyboard_device_present;
    unsigned long long diagnostic_stream_dropped_events;
    unsigned long long diagnostic_stream_backpressure_disconnects;
    unsigned long long diagnostic_stream_queue_peak_bytes;
    unsigned long long diagnostic_log_sequence;
    int diagnostic_log_count;
    int diagnostic_log_next;
    char diagnostic_logs[BLIT_MAX_RUNTIME_LOGS][512];
    unsigned long long diagnostic_trace_sequence;
    int diagnostic_trace_count;
    int diagnostic_trace_next;
    char diagnostic_trace[BLIT_MAX_TRACE_EVENTS][768];
    int diagnostic_critical_trace_count;
    int diagnostic_critical_trace_next;
    char diagnostic_critical_trace[BLIT_MAX_TRACE_EVENTS][768];
    /* Graphics payloads get their own ring. They arrive at whatever rate the
       application sends them -- a video player through Kitty is as busy as a
       terminal redrawing -- and the critical ring exists precisely so a busy
       producer cannot evict input and render evidence. Sharing it would have
       traded one blind spot for another (issue #19). */
    int diagnostic_graphics_trace_count;
    int diagnostic_graphics_trace_next;
    char diagnostic_graphics_trace[BLIT_MAX_TRACE_EVENTS][768];
    uint32_t screenshot_requested_mask;
    char presentation_error[256];
    int listen_port;
    char update_token[256];
    char update_state[32];
    char update_detail[512];
    /* SR-12: the helper exchange runs on the main loop, never blocking it:
       the socket, the client waiting for its answer, when the server stops
       waiting, and the answer so far. */
    int update_helper_fd;
    int update_helper_client;
    uint64_t update_helper_deadline_us;
    char update_helper_answer[512];
    size_t update_helper_answer_length;
    /* ADR 0205: an update installed under a running Blit. The install root
       (/usr/lib/blit; BLIT_INSTALL_ROOT under test), whether this process
       runs its bin/blit-server and that file as it was at start, what the
       5 s check last found, the version a restart was already attempted
       for (carried across the exec), and the policy. */
    char install_root[PATH_MAX];
    int update_watched;
    dev_t update_exe_dev;
    ino_t update_exe_ino;
    struct timespec update_exe_mtime;
    int update_replaced;
    int update_restart_pending;
    unsigned update_waiting;
    char update_installed_version[64];
    char update_attempted_version[64];
    uint64_t update_checked_us;
    uint64_t last_input_us;
    int restart_after_update_manual;
    int restart_after_update_configured;
    /* Graphics payloads as they enter the terminal parser, counted before
       anything can reject them. Without these, "the producer sent no image"
       and "Blit discarded the image" look identical from outside: both leave
       a session with zero images and a healthy document (issue #19). The
       trace entry beside them carries the detail; these survive its
       eviction. */
    unsigned long long graphics_payloads;
    unsigned long long graphics_payloads_kitty;
    unsigned long long graphics_payloads_sixel;
    unsigned long long graphics_payloads_rejected;
    /* ADR 0067: Blit's own settings. `settings_enabled` is 0 when
       BLIT_SETTINGS=ignore has been used to boot past a stored setting that
       locked the machine out -- the document is then left untouched, because
       an operator recovering a machine should not also lose what was in it. */
    char settings_path[256];
    int settings_enabled;
    int settings_unreadable;
    int settings_dirty;
    int settings_write_reported;
    uint64_t settings_dirty_us;
    /* ADR 0189: the disk work of a settings save runs on its own thread, so
       the main loop -- which draws and feeds the console watchdog -- never
       waits on a disk. Every change is a generation; a write carries the
       generation it was built from, and a request waiting for a durable
       save waits for its generation. One job at a time, in a mailbox. */
    unsigned long long settings_generation;
    unsigned long long settings_durable_generation;
    int settings_flush_now;
    int settings_remove_pending;        /* a DELETE waits for its removal */
    int settings_writer_running;
    int settings_writer_stop;
    pthread_t settings_writer_thread;
    pthread_mutex_t settings_writer_lock;
    int gles_guard_clear;           /* the writer removes the guard marker (#158) */
    pthread_cond_t settings_writer_wake;
    /* The job (owned by the writer while busy) and its result. */
    int settings_job_kind;              /* 0 none, 1 write, 2 remove */
    int settings_job_busy;
    char *settings_job_text;
    size_t settings_job_length;
    unsigned long long settings_job_generation;
    unsigned long long settings_job_revision;
    int settings_result_ready;
    int settings_result_ok;
    int settings_result_errno;
    unsigned settings_write_delay_ms;   /* gate fault injection only */
    unsigned long long settings_revision;
    unsigned long long settings_saved_revision;
    char settings_document[BLIT_SETTINGS_CAPACITY];
    BlitAuxiliaryBinding auxiliary_bindings[16];
    int auxiliary_count;
    unsigned long long auxiliary_revision;
    unsigned long long auxiliary_operation;
    int auxiliary_explicit;
    pid_t auxiliary_worker_pid;
    int auxiliary_worker_binding;
    uint64_t auxiliary_worker_deadline_us;
    uint64_t console_input_since_us;
    /* Physical input handed to another VT (service_native_console), also
       under BLIT_TEST_VT_SIGNALS, where no VT is owned: an input route is
       live only while Blit holds the console (ADR 0228). */
    int console_away;
    /* ADR 0202: the frame socket and its clients. */
    int frame_fd;
    char frame_name[64];
    BlitFrameClient frame_clients[32];
    unsigned long long frames_accepted, frames_refused;
    char frames_last_error[32];
    /* ADR 0223: dmabuf frames, all sessions. */
    unsigned long long frame_serial;
    unsigned long long dmabuf_accepted, dmabuf_refused, dmabuf_released;
    /* ADR 0203: the performance panel. The settings document's hud section
       as applied, the update clock, its cost, and each output's panel. */
    int hud_enabled, hud_corner, hud_hz, hud_opacity;
    unsigned hud_sections;
    char hud_display_id[32];
    uint64_t hud_next_us;
    unsigned long long hud_updates;
    double hud_last_update_ms, hud_max_update_ms, hud_update_total_ms;
    BlitFont hud_font;
    int hud_font_loaded;
    BlitHudPanel hud_panels[BLIT_MAX_DISPLAYS];
    /* ADR 0203: the last seconds, per output and for Blit as a whole: the
       worst loop gap and input dispatch of each of the last ten seconds,
       whether any input came in the last one, and the error counts as each
       of the last ten began. */
    uint64_t recent_us;
    int recent_ring;
    BlitOutputRecent output_recent[BLIT_MAX_DISPLAYS];
    double loop_second, loop_worst[BLIT_RECENT_SECONDS];
    double input_second, input_worst[BLIT_RECENT_SECONDS];
    unsigned long long recent_input_seen, recent_input_start;
    int input_idle;
    unsigned long long errors_rejected[BLIT_RECENT_SECONDS],
        errors_dropped[BLIT_RECENT_SECONDS], errors_keys[BLIT_RECENT_SECONDS];
} BlitRuntime;

#endif
