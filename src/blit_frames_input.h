/* ADR 0228: the physical keyboard and mouse, as lines, to blit-compositor's
   input socket for one of its windows.

   A frame client (blit-compositor, or a desktop relaying its windows'
   pictures) asks, on its authenticated channel, for the input of its
   session to go to the input socket of the window one of its images shows.
   The wire text is docs/api.md, "Picture frames by descriptor" and
   "Program windows", and only that; each line is version 5's
   `INPUT <verb> <image id> [arguments]`:

       INPUT sock <image id> <absolute path>\n
           INPUT ok <image id> / INPUT error <image id> <code>
       INPUT on <image id>\n   INPUT off <image id>\n
           whether that picture's window has the keys
       INPUT hold <image id> relative|confine\n
           INPUT ok <image id> / INPUT error <image id> EINVAL
           what the route does while its session holds the pointer
       INPUT warp <image id> <x> <y>\n
           the pointer put there, in the pixels of `INPUT ptr`: where a
           program left its own when it gave its lock back
       INPUT member <popup id> <top-level id> <x> <y>\n
           INPUT ok <popup id> / INPUT error <popup id> <code>
           a popup's picture joins its top-level's route, at that offset
       INPUT view <image id> <sx> <sy> <sw> <sh> <dw> <dh>\n   INPUT view <image id> -\n
           INPUT ok <image id> / INPUT error <image id> EINVAL
           a route's or member's picture shows its frame's rectangle
           sx,sy sw x sh at dw x dh surface pixels (Gitea #159, the
           compositor's WINDOW view relayed); `-` the frame at its pixels

   Each route is one image's, so one channel carries the routes of several
   pictures (a desktop multiplexes its windows over one channel per display,
   Hibr #486): one per picture, so up to BLIT_FRAME_INPUT_ROUTES (the
   session's picture ceiling, ADR 0226) per channel, each with its own
   connection and held keys and buttons. At most one route of a session is
   on, across all of its channels: `INPUT on` turns the others off,
   releasing what they held, before the new one gets anything. A route ends
   with its image or its channel; a compositor that closes its socket later
   ends only that route, told `INPUT error <image id> ENOENT`.

   The name comes from a peer whose uid Blit read at the hello, never from a
   terminal stream (ADR 0066). The socket must be that uid's: the file's
   owner, checked before Blit connects, and the listening process's
   credentials (SO_PEERCRED) on the connected socket, so a socket swapped
   between the two checks is refused too. Blit never connects to another
   user's compositor.

   Blit writes lines on the stream socket it connected to, in the picture's
   own surface pixels:

       INPUT key <id> <evdev code> press|release
       INPUT ptr <id> <x> <y>          absolute, pixels, two decimals
       INPUT rel <id> <dx> <dy>        under a relative hold
       INPUT btn <id> <BTN code> press|release
       INPUT wheel <id> <dx> <dy>      notches, positive right and down
       INPUT frame <id> <monotonic us> after each event
       INPUT keymap <id> <revision> <size> <rate> <delay>
                                       no frame: the keymap itself, below

   `INPUT keymap` carries the keymap of the keyboard whose keys reach the
   window (what GET /v1/input/keymap serves by default; one source,
   input_keymap_of): a sealed memfd of `size` bytes, its xkb text and a
   NUL, passed with the line (SCM_RIGHTS), and its repeat (per second and
   ms; 0 0 none). It is written when the route is live and has not been
   sent the current revision -- at once when the revision changes (a
   keyboard configured, plugged or gone, or a key from another keyboard,
   before that key), and when the route goes live after a change. The
   compositor needs nothing else of Blit's to have a keymap: no API, no
   token (ADR 0228).

   Members (ADR 0228, "One input route per top-level"): a popup's picture
   joins its top-level's route with `INPUT member`, at the popup's offset in
   the top-level's surface pixels. The pointer over a member's drawn
   rectangle is mapped into the member's frame and then by that offset into
   the top-level's surface pixels, so the compositor sees one coordinate
   space per top-level and hit-tests its own popups; the topmost draw of the
   route's pictures wins. Keys stay the top-level's. A member ends with its
   picture (deleted, or gone after it was held), or with its route.

   A line the socket cannot take (full, or the compositor gone) is never
   dropped silently: the route is broken, counted in frames.input
   `dropped`, what it held is forgotten (the compositor releases all on the
   socket's end), and at the next reconcile it ends with `INPUT error <id>
   ENOENT`, as a route whose compositor closed its socket.

   A route is live only while it is on, its channel's session is Blit's
   focused session and Blit holds the console (and its image exists), so at
   most one route is live at a time. While live, evdev keys (press and
   release, no repeats), buttons, wheel notches, and either the absolute
   pointer over the image's drawn rectangle or, under pointer lock (?7701),
   the raw relative motion, are sent; the session gets its keys as before.
   A route in hold `confine` keeps the pointer instead, under the lock:
   Blit's pointer stays shown, moves inside the picture's drawn rectangle,
   and is sent as an absolute position (frame_input_confined).
   When it stops being live, every key and button pressed through it is
   released. Included at the end of blit_frames.h. */

typedef struct BlitFrameInput BlitFrameInput;

/* A popup's picture in its top-level's route (INPUT member). More popups
   than this open at once over one window are refused EBUSY. */
#define BLIT_FRAME_INPUT_MEMBERS 16
#define BLIT_FRAME_WARP_WAIT_US 500000ULL

/* A picture's view (INPUT view): its frame's rectangle v[0..3] shown at
   v[4] x v[5] surface pixels; on 0, the frame at its own pixels. */
typedef struct {
    int on;
    int v[6];
} BlitFrameView;

typedef struct {
    unsigned int image_id;
    int x, y;               /* its offset in the top-level's surface pixels */
    int seen;               /* the picture has existed: its absence is a delete */
    BlitFrameView view;
} BlitFrameMember;

struct BlitFrameInput {
    int sock;               /* the compositor's input socket, polled in Blit's loop */
    const char *broken;     /* a line the socket did not take: why; ended at reconcile */
    unsigned int image_id;
    int on;                 /* INPUT on / INPUT off */
    int confine;            /* INPUT hold: 0 relative (the default), 1 confine */
    int image_seen;         /* the image has existed: its absence is a delete */
    dev_t sock_dev;         /* the socket file's identity: one route per window socket */
    ino_t sock_ino;
    unsigned char keys[(KEY_MAX + 8) / 8];  /* pressed through this route */
    unsigned int buttons;   /* Blit's buttons 0..2 pressed through it */
    /* The last absolute pointer, for diagnostics: where it was on the
       session's surface, the drawn rectangle it was mapped through, what
       was sent, or why nothing was ("" once something was sent). */
    int last_surface[2];
    int last_draw[4];
    double last_sent[2];
    int told;               /* last_sent is where its compositor has the pointer */
    unsigned int last_over;     /* the picture the pointer was over: the route's or a member's */
    unsigned long long keymap_told; /* the keymap revision this route was sent */
    unsigned long long busy_told;   /* the busy settings' revision it was sent (ADR 0235) */
    const char *last_miss;
    BlitFrameMember members[BLIT_FRAME_INPUT_MEMBERS];
    int member_count;
    BlitFrameView view;     /* the route's own picture's (INPUT view) */
    uint64_t warp_until_us; /* INPUT warp not done yet: until when it waits */
    double warp[2];
    float warp_from[2];         /* Blit's pointer when it came */
    unsigned long warp_lock;    /* the session's lock it came under or after: dropped at a new one */
};

static int frame_input_key_held(const BlitFrameInput *in, unsigned int code)
{
    return code <= KEY_MAX && (in->keys[code / 8] >> (code % 8)) & 1;
}

static void frame_input_refuse(BlitRuntime *runtime, BlitFrameClient *client,
                               unsigned int image_id, const char *code);

/* ---- INPUT keep (ADR 0231): the desktop's chords, kept from programs ----

   A chord is `[ctrl-][alt-][shift-][super-]<key>`, the modifiers in that
   order, the key named by the US base key at its position (a letter, a
   digit, US punctuation) or by name. `super` alone (the tap) is accepted
   and keeps nothing: a lone Super reaching a program is harmless, and the
   desktop sees every key anyway. */
#define BLIT_KEEP_CTRL 1u
#define BLIT_KEEP_ALT 2u
#define BLIT_KEEP_SHIFT 4u
#define BLIT_KEEP_SUPER 8u
#define BLIT_KEEP_ALTGR 16u   /* never in a chord: AltGr held is typing */

static const struct { const char *name; unsigned short code; } frame_key_names[] = {
    {"up", KEY_UP}, {"down", KEY_DOWN}, {"left", KEY_LEFT}, {"right", KEY_RIGHT},
    {"home", KEY_HOME}, {"end", KEY_END}, {"pageup", KEY_PAGEUP}, {"pagedown", KEY_PAGEDOWN},
    {"insert", KEY_INSERT}, {"delete", KEY_DELETE}, {"tab", KEY_TAB}, {"enter", KEY_ENTER},
    {"space", KEY_SPACE}, {"escape", KEY_ESC}, {"backspace", KEY_BACKSPACE},
    {"print", KEY_SYSRQ}, {"menu", KEY_COMPOSE},
};

/* A key's name to its evdev code, or -1. */
static int frame_key_code(const char *name)
{
    size_t i;
    if (name[0] != '\0' && name[1] == '\0') {
        unsigned short c;
        for (c = BLIT_KEY_TABLE_FIRST; c <= BLIT_KEY_TABLE_LAST; ++c)
            if (evdev_us_unshifted[c - BLIT_KEY_TABLE_FIRST] == name[0])
                return c;
        return -1;
    }
    if (name[0] == 'f' && name[1] >= '1' && name[1] <= '9') {
        char *end;
        long n = strtol(name + 1, &end, 10);
        if (*end != '\0' || n < 1 || n > 24) return -1;
        if (n <= 10) return KEY_F1 + (int)n - 1;
        if (n == 11) return KEY_F11;
        if (n == 12) return KEY_F12;
        return KEY_F13 + (int)n - 13;
    }
    for (i = 0; i < sizeof(frame_key_names) / sizeof(frame_key_names[0]); ++i)
        if (strcmp(name, frame_key_names[i].name) == 0)
            return frame_key_names[i].code;
    return -1;
}

/* An evdev code's name in the grammar, into `out` ("" for none). */
static void frame_key_name(unsigned short code, char *out, size_t capacity)
{
    size_t i;
    out[0] = '\0';
    if (code >= BLIT_KEY_TABLE_FIRST && code <= BLIT_KEY_TABLE_LAST &&
        evdev_us_unshifted[code - BLIT_KEY_TABLE_FIRST]) {
        snprintf(out, capacity, "%c", evdev_us_unshifted[code - BLIT_KEY_TABLE_FIRST]);
        return;
    }
    if (code >= KEY_F1 && code <= KEY_F10) { snprintf(out, capacity, "f%d", code - KEY_F1 + 1); return; }
    if (code == KEY_F11 || code == KEY_F12) { snprintf(out, capacity, "f%d", code == KEY_F11 ? 11 : 12); return; }
    if (code >= KEY_F13 && code <= KEY_F24) { snprintf(out, capacity, "f%d", code - KEY_F13 + 13); return; }
    for (i = 0; i < sizeof(frame_key_names) / sizeof(frame_key_names[0]); ++i)
        if (frame_key_names[i].code == code) { snprintf(out, capacity, "%s", frame_key_names[i].name); return; }
}

/* Hibr #540: `button<N>`, X's numbers -- 1 left, 2 middle, 3 right, 8 to
   11 the further ones -- to its evdev code; the wheel's 4..7 and any other
   are not buttons here. -1 for none. (`left` and `right` are the arrow
   keys: buttons have no names of their own.) */
static int frame_button_code(const char *name)
{
    static const unsigned short codes[] = {
        0, BTN_LEFT, BTN_MIDDLE, BTN_RIGHT, 0, 0, 0, 0, BTN_SIDE, BTN_EXTRA, BTN_FORWARD, BTN_BACK
    };
    char *end;
    long n;
    if (strncmp(name, "button", 6) != 0 || name[6] < '1' || name[6] > '9') return -1;
    n = strtol(name + 6, &end, 10);
    if (*end != '\0' || n < 1 || n > 11 || codes[n] == 0) return -1;
    return codes[n];
}

/* One chord: its key or button and modifiers, or the Super tap (`*tap` 1).
   Returns 0 for one that is not in the grammar. */
static int frame_keep_parse(const char *chord, unsigned short *code, unsigned char *mods, int *tap)
{
    static const char *const prefixes[] = { "ctrl-", "alt-", "shift-", "super-" };
    const char *p = chord;
    int i, c;
    *mods = 0;
    *tap = 0;
    for (i = 0; i < 4; ++i) {
        size_t n = strlen(prefixes[i]);
        if (strncmp(p, prefixes[i], n) == 0 && p[n] != '\0') {
            *mods |= (unsigned char)(1u << i);
            p += n;
        }
    }
    if (strcmp(p, "super") == 0 && *mods == 0) {
        *tap = 1;
        return 1;
    }
    c = frame_key_code(p);
    if (c < 0) c = frame_button_code(p);
    if (c < 0) return 0;
    *code = (unsigned short)c;
    return 1;
}

/* The modifiers a button is pressed with, in the keep grammar's bits: held
   on any present keyboard (the pointer has none of its own). */
static unsigned frame_pointer_keep_mods(const BlitRuntime *runtime)
{
    unsigned mods = 0;
    int i;
    /* The present keyboards, and the one keys without a device come through. */
    for (i = 0; i <= BLIT_MAX_INPUT_DEVICES; ++i) {
        const BlitInputDevice *d = i < BLIT_MAX_INPUT_DEVICES ? &runtime->input_devices[i] :
            &default_keyboard_state;
        if (i < BLIT_MAX_INPUT_DEVICES && (!d->used || !d->present)) continue;
        if (d->ctrl) mods |= BLIT_KEEP_CTRL;
        if (d->alt) mods |= BLIT_KEEP_ALT;
        if (d->shift) mods |= BLIT_KEEP_SHIFT;
        if (evdev_super_held(d)) mods |= BLIT_KEEP_SUPER;
        if (d->altgr) mods |= BLIT_KEEP_ALTGR;
    }
    return mods;
}

/* Whether this session keeps the key with these modifiers. */
static int frame_input_kept(const BlitSession *session, unsigned short code, unsigned mods)
{
    int i;
    if (session == NULL || (mods & BLIT_KEEP_ALTGR)) return 0;
    if (code == KEY_MENU) code = KEY_COMPOSE;
    for (i = 0; i < session->keep_count; ++i)
        if (session->keep_codes[i] == code && session->keep_mods[i] == mods)
            return 1;
    return 0;
}

/* `INPUT keep <chord>...`: the session's whole set replaced; an empty one
   clears it. One chord not in the grammar refuses the line (`INPUT error
   0 EINVAL`) and leaves the set as it was. Not answered otherwise. */
static void frame_input_keep(BlitRuntime *runtime, BlitFrameClient *client,
                             const unsigned char *message, ssize_t length)
{
    static char line[4096];
    unsigned short codes[BLIT_KEEP_MAX];
    unsigned char mods[BLIT_KEEP_MAX];
    BlitSession *session = find_session_id(runtime, client->session_id);
    char *word, *save = NULL;
    int n = 0;
    ssize_t i;
    if (length > 0 && message[length - 1] == '\n')
        --length;
    for (i = 0; i < length; ++i)
        if (message[i] < 0x20 || message[i] == 0x7f)
            break;
    if (session == NULL || i != length || length >= (ssize_t)sizeof(line)) {
        frame_input_refuse(runtime, client, 0, "EINVAL");
        return;
    }
    memcpy(line, message, (size_t)length);
    line[length] = '\0';
    for (word = strtok_r(line + 10, " ", &save); word; word = strtok_r(NULL, " ", &save)) {
        unsigned short code;
        unsigned char m;
        int tap;
        if (!frame_keep_parse(word, &code, &m, &tap) || (!tap && n >= BLIT_KEEP_MAX)) {
            frame_input_refuse(runtime, client, 0, "EINVAL");
            return;
        }
        if (tap) continue;
        codes[n] = code;
        mods[n] = m;
        ++n;
    }
    memcpy(session->keep_codes, codes, sizeof(codes[0]) * (size_t)n);
    memcpy(session->keep_mods, mods, sizeof(mods[0]) * (size_t)n);
    session->keep_count = n;
}

/* ADR 0233: the input method's keys, in the order of their actions. */
static const char *const frame_imekey_actions[3] = {"cycle", "back", "teach"};

/* `INPUT imekeys [cycle=<chord>] [back=<chord>] [teach=<chord>]`: the
   session's whole set replaced (an empty one clears it); one word that is
   not an action and a chord in keep's grammar refuses the line (`INPUT
   error 0 EINVAL`) and keeps the set. Not answered otherwise. */
static void frame_input_imekeys(BlitRuntime *runtime, BlitFrameClient *client,
                                const unsigned char *message, ssize_t length)
{
    static char line[512];
    unsigned short codes[3] = {0, 0, 0};
    unsigned char mods[3] = {0, 0, 0};
    BlitSession *session = find_session_id(runtime, client->session_id);
    char *word, *save = NULL;
    ssize_t i;
    if (length > 0 && message[length - 1] == '\n')
        --length;
    for (i = 0; i < length; ++i)
        if (message[i] < 0x20 || message[i] == 0x7f)
            break;
    if (session == NULL || i != length || length >= (ssize_t)sizeof(line)) {
        frame_input_refuse(runtime, client, 0, "EINVAL");
        return;
    }
    memcpy(line, message, (size_t)length);
    line[length] = '\0';
    for (word = strtok_r(line + 13, " ", &save); word; word = strtok_r(NULL, " ", &save)) {
        char *eq = strchr(word, '=');
        unsigned short code;
        unsigned char m;
        int a, tap;
        if (eq == NULL) {
            frame_input_refuse(runtime, client, 0, "EINVAL");
            return;
        }
        *eq = '\0';
        for (a = 0; a < 3 && strcmp(word, frame_imekey_actions[a]) != 0; ++a) {}
        if (a == 3 || !frame_keep_parse(eq + 1, &code, &m, &tap) || tap || code >= BTN_MISC) {
            frame_input_refuse(runtime, client, 0, "EINVAL");
            return;
        }
        codes[a] = code;
        mods[a] = m;
    }
    memcpy(session->imekey_codes, codes, sizeof(codes));
    memcpy(session->imekey_mods, mods, sizeof(mods));
}

/* Which input-method action this key press is for the session, -1 none. */
static int frame_input_imekey(const BlitSession *session, unsigned short code, unsigned mods)
{
    int a;
    if (session == NULL || (mods & BLIT_KEEP_ALTGR)) return -1;
    for (a = 0; a < 3; ++a)
        if (session->imekey_codes[a] != 0 && session->imekey_codes[a] == code &&
            session->imekey_mods[a] == mods)
            return a;
    return -1;
}

/* Blit's own chords, which no shortcut can have, in the grammar: the
   console switch, Ctrl+Alt+F1 to F12, and the stop chord as configured
   (none when it is switched off). */
static void frame_input_reserved(BlitRuntime *runtime, char *out, size_t capacity)
{
    size_t used = 0;
    int i;
    out[0] = '\0';
    for (i = 1; i <= 12; ++i)
        json_appendf(out, capacity, &used, "%sctrl-alt-f%d", i == 1 ? "" : " ", i);
    if (runtime->shutdown_key_enabled && runtime->shutdown_key_code > 0) {
        char key[32];
        unsigned m = runtime->shutdown_key_modifiers;
        frame_key_name((unsigned short)runtime->shutdown_key_code, key, sizeof(key));
        if (key[0])
            json_appendf(out, capacity, &used, " %s%s%s%s%s",
                         (m & (1u << BLIT_MODIFIER_CTRL)) ? "ctrl-" : "",
                         (m & (1u << BLIT_MODIFIER_ALT)) ? "alt-" : "",
                         (m & (1u << BLIT_MODIFIER_SHIFT)) ? "shift-" : "",
                         (m & (1u << BLIT_MODIFIER_META)) ? "super-" : "", key);
    }
}

static void frame_input_key_mark(BlitFrameInput *in, unsigned int code, int held)
{
    if (code > KEY_MAX)
        return;
    if (held)
        in->keys[code / 8] |= (unsigned char)(1u << (code % 8));
    else
        in->keys[code / 8] &= (unsigned char)~(1u << (code % 8));
}

/* Blit's buttons 0, 1, 2 as the evdev codes `INPUT btn` carries. */
static uint32_t frame_input_button_code(int button)
{
    switch (button) {
    case BLIT_POINTER_BUTTON_LEFT: return BTN_LEFT;
    case BLIT_POINTER_BUTTON_MIDDLE: return BTN_MIDDLE;
    case 8: return BTN_SIDE;
    case 9: return BTN_EXTRA;
    case 10: return BTN_FORWARD;
    case 11: return BTN_BACK;
    default: return BTN_RIGHT;
    }
}

static void frame_input_error(BlitSession *session, const char *code)
{
    if (session != NULL)
        snprintf(session->frame_input_error, sizeof(session->frame_input_error), "%s", code);
}

/* Bytes on a route, in one write, with a descriptor when `fd` is one. A
   socket that cannot take all of them breaks the route (see the top of
   this file). Returns 0 when written. */
static int frame_input_write(BlitSession *session, BlitFrameInput *in, const char *text,
                             size_t length, int fd)
{
    char control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { (void *)text, length };
    struct msghdr msg;
    ssize_t sent;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (fd >= 0) {
        struct cmsghdr *cmsg;
        memset(control, 0, sizeof(control));
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
    }
    sent = sendmsg(in->sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == (ssize_t)length)
        return 0;
    in->broken = sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? "sock-full"
                                                                       : "sock-disconnected";
    memset(in->keys, 0, sizeof(in->keys));
    in->buttons = 0;
    if (session != NULL) {
        ++session->frame_input_dropped;
        frame_input_error(session, in->broken);
    }
    return -1;
}

/* The keymap of the keyboard whose keys reach the window, and its repeat,
   to a route: `INPUT keymap <id> <revision> <size> <rate> <delay>`
   with a sealed memfd of its text and a NUL. Returns 0 when written. */
static int frame_input_send_keymap(BlitRuntime *runtime, BlitSession *session, BlitFrameInput *in)
{
    static char keymap[256 * 1024];
    char text[128];
    size_t length;
    int rate, delay, fd, n, result;
    length = input_keymap_of(input_keymap_device(runtime), keymap, sizeof(keymap), &rate, &delay);
    if (length == 0)
        return -1;
    fd = memfd_create("blit-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0 || write(fd, keymap, length + 1) != (ssize_t)(length + 1) ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) != 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    n = snprintf(text, sizeof(text), "INPUT keymap %u %llu %zu %d %d\n", in->image_id,
                 runtime->keymap_revision, length + 1, rate, delay);
    result = frame_input_write(session, in, text, (size_t)n, fd);
    close(fd);
    return result;
}

/* A keyboard's modifiers as the route states them (ADR 0231): `INPUT
   modifiers <id> <depressed> <latched> <locked> <group>`, from Blit's own
   xkb state for that keyboard -- the compositor keeps none of its own, so
   a lock set at start or held across a keymap change reaches its programs.
   `device` NULL is the keyboard the keymap follows; `held` 0 states the
   locks alone, every key released. */
static void frame_input_modifiers_text(BlitRuntime *runtime, BlitInputDevice *device,
                                       const BlitFrameInput *in, int held,
                                       char *out, size_t capacity)
{
    unsigned int mods[4] = {0, 0, 0, 0};
    if (device == NULL)
        device = (BlitInputDevice *)input_keymap_device(runtime);
    if (device != NULL)
        input_device_xkb_serialize(device, mods);
    if (!held)
        mods[0] = mods[1] = 0;
    snprintf(out, capacity, "INPUT modifiers %u %u %u %u %u\n", in->image_id,
             mods[0], mods[1], mods[2], mods[3]);
}

/* One event on a route: its line and the frame after it, in one write.
   Returns 0 when written. */
static int frame_input_line(BlitSession *session, BlitFrameInput *in, const char *fmt, ...)
{
    char text[160];
    va_list ap;
    int n, m;
    if (in->broken != NULL)
        return -1;
    va_start(ap, fmt);
    n = vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(text) - 48)
        return -1;
    m = snprintf(text + n, sizeof(text) - (size_t)n, "INPUT frame %u %llu\n", in->image_id,
                 (unsigned long long)monotonic_us());
    if (frame_input_write(session, in, text, (size_t)(n + m), -1) != 0)
        return -1;
    if (session != NULL)
        ++session->frame_input_events;
    return 0;
}

/* Whether the image the route names is gone: deleted by Kitty, or no longer
   held after it was. */
static int frame_input_image_gone(BlitSession *session, BlitFrameInput *in)
{
    BlitGraphicsImage *image = graphics_image_find(session, in->image_id);
    if (image != NULL && image->descriptor) {
        in->image_seen = 1;
        return 0;
    }
    return in->image_seen || frame_was_deleted(session, in->image_id);
}

/* Whether a member's picture is gone, by the same rule. */
static int frame_input_member_gone(BlitSession *session, BlitFrameMember *m)
{
    BlitGraphicsImage *image = graphics_image_find(session, m->image_id);
    if (image != NULL && image->descriptor) {
        m->seen = 1;
        return 0;
    }
    return m->seen || frame_was_deleted(session, m->image_id);
}

/* The route's session while the route can take input at all: on, the
   console Blit's, the image there, the compositor still there; else NULL. */
static BlitSession *frame_input_usable(BlitRuntime *runtime, const BlitFrameClient *client,
                                       BlitFrameInput *in)
{
    BlitSession *session;
    if (in == NULL || in->broken != NULL || !in->on || runtime->console_away ||
        !blit_vt_active())
        return NULL;
    session = find_session_id(runtime, client->session_id);
    return session != NULL && !frame_input_image_gone(session, in) ? session : NULL;
}

/* The session under Blit's pointer; the focused one while Blit knows no
   pointer position yet (no motion since it started), or none is there. */
static BlitSession *frame_input_under_pointer(BlitRuntime *runtime)
{
    int column, row, px, py, i;
    BlitSession *under = NULL;
    ++runtime->diagnostic_pointer_session_scans;
    if (runtime->pointer_valid)
        under = mouse_target_px(runtime, runtime->pointer_output, runtime->pointer_x,
                                runtime->pointer_y, &column, &row, &px, &py);
    for (i = 0; under == NULL && i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used && runtime->sessions[i].focused)
            under = &runtime->sessions[i];
    return under;
}

/* Which route gets what (docs/api.md, "Program windows"): a desktop gives
   each display's session its own route to a window and turns them all on
   together, and Blit picks per event. Keys go to the route in Blit's
   focused session -- `live`; the pointer (motion, presses, the wheel) to
   the route in the session under the pointer, so a window shown on a
   display other than the focused session's, or over the seam between two,
   takes the pointer where it is. Before, the pointer too went only to the
   focused session's route: a window raised from a menu on one display and
   shown on another got no motion and its first click at a stale point. */
static int frame_input_live(BlitRuntime *runtime, const BlitFrameClient *client, BlitFrameInput *in)
{
    BlitSession *session = frame_input_usable(runtime, client, in);
    return session != NULL && session->focused;
}

static int frame_input_pointer_live(BlitRuntime *runtime, const BlitFrameClient *client,
                                    BlitFrameInput *in, const BlitSession *under)
{
    BlitSession *session = frame_input_usable(runtime, client, in);
    return session != NULL && session == under;
}

/* Every key pressed through the route released. */
static void frame_input_end_keys(BlitRuntime *runtime, const BlitFrameClient *client, BlitFrameInput *in)
{
    unsigned int code;
    if (in == NULL)
        return;
    for (code = 0; code < sizeof(in->keys) && in->keys[code] == 0; ++code) {}
    if (code == sizeof(in->keys))
        return;  /* nothing held */
    for (code = 0; code <= KEY_MAX; ++code)
        if (frame_input_key_held(in, code)) {
            frame_input_key_mark(in, code, 0);
            frame_input_line(find_session_id(runtime, client->session_id), in,
                             "INPUT key %u %u release\n", in->image_id, code);
        }
    {
        /* State, not an event: no frame, not counted. */
        char mods[96];
        frame_input_modifiers_text(runtime, NULL, in, 0, mods, sizeof(mods));
        frame_input_write(find_session_id(runtime, client->session_id), in, mods, strlen(mods), -1);
    }
}

/* Every button pressed through the route released. */
static void frame_input_end_buttons(BlitRuntime *runtime, const BlitFrameClient *client,
                                    BlitFrameInput *in)
{
    int i;
    if (in == NULL || in->buttons == 0)
        return;
    for (i = 0; i <= BLIT_POINTER_BUTTON_X11; ++i)
        if (pointer_button_valid(i) && (in->buttons & (1u << i))) {
            in->buttons &= ~(1u << i);
            frame_input_line(find_session_id(runtime, client->session_id), in,
                             "INPUT btn %u %u release\n", in->image_id, frame_input_button_code(i));
        }
}

/* Every key and button pressed through the route released. */
static void frame_input_end(BlitRuntime *runtime, const BlitFrameClient *client, BlitFrameInput *in)
{
    frame_input_end_keys(runtime, client, in);
    frame_input_end_buttons(runtime, client, in);
}

/* The route's buttons brought in line: a button pressed through it stays
   its own until released -- a drag goes on across the seam between two
   displays -- unless the route can take no input, or its session is
   neither the focused one nor under the pointer (one display showing
   another session now). Returns whether the pointer is the route's.
   `under` is frame_input_under_pointer's, asked once per event by the
   caller, not once per route: a desktop gives every display's session a
   route to every window, and asking for each, on every motion of the
   mouse, cost Blit time in proportion (0.3.83). */
static int frame_input_pointer_sync(BlitRuntime *runtime, const BlitFrameClient *client,
                                    BlitFrameInput *in, const BlitSession *under)
{
    BlitSession *session = frame_input_usable(runtime, client, in);
    if (session == NULL || (!session->focused && session != under)) {
        frame_input_end_buttons(runtime, client, in);
        return 0;
    }
    return session == under;
}

/* The route brought in line with the keys' rule: while live, sent the
   keymap when it has not been sent this revision (ADR 0228); when not,
   its keys released. Returns whether it is live. */
static int frame_input_sync(BlitRuntime *runtime, const BlitFrameClient *client, BlitFrameInput *in)
{
    if (in == NULL)
        return 0;
    if (!frame_input_live(runtime, client, in)) {
        frame_input_end_keys(runtime, client, in);
        return 0;
    }
    if (in->keymap_told != runtime->keymap_revision) {
        char mods[96];
        BlitSession *session = find_session_id(runtime, client->session_id);
        in->keymap_told = runtime->keymap_revision;
        if (frame_input_send_keymap(runtime, session, in) != 0)
            return 0;
        /* The modifiers on the new keymap, its locks above all: state, not
           an event, so no frame and not counted. */
        frame_input_modifiers_text(runtime, NULL, in, 1, mods, sizeof(mods));
        frame_input_write(session, in, mods, strlen(mods), -1);
        /* ADR 0233: the input method the current keyboard is, "-" none;
           the compositor runs it for the program's text fields. */
        {
            const BlitKeyboard *k = &blit_keyboards[blit_keyboard_current];
            const char *method = blit_keyboard_method(k->layout, k->variant);
            char line[96];
            int n = snprintf(line, sizeof(line), "INPUT method %u %s\n", in->image_id, method ? method : "-");
            frame_input_write(session, in, line, (size_t)n, -1);
        }
    }
    /* ADR 0235: when a program counts as busy, `off` for never; sent when
       the route goes live and when the setting changes. */
    if (in->busy_told != runtime->busy_revision) {
        BlitSession *session = find_session_id(runtime, client->session_id);
        char line[64];
        int n = runtime->busy_config.enabled ?
            snprintf(line, sizeof(line), "INPUT busy %u %d\n", in->image_id, runtime->busy_config.after_ms) :
            snprintf(line, sizeof(line), "INPUT busy %u off\n", in->image_id);
        in->busy_told = runtime->busy_revision;
        frame_input_write(session, in, line, (size_t)n, -1);
    }
    return 1;
}

/* The route in a slot gone: its connection closed, its slot free. Whatever
   it held was released before, or is a gone compositor's to forget. */
static void frame_input_free(BlitFrameClient *client, int slot)
{
    BlitFrameInput *in = client->inputs[slot];
    if (in == NULL)
        return;
    close(in->sock);
    free(in);
    client->inputs[slot] = NULL;
    --frame_input_routes;
}

static void frame_input_disconnected(BlitRuntime *runtime, BlitFrameClient *client, int slot,
                                     const char *why);
static void frame_input_warp_try(BlitRuntime *runtime, BlitFrameClient *client, BlitFrameInput *in);

/* Every route brought in line, and a route whose image has gone ended: its
   keys released by the sync, then it is freed. The channel is not told;
   its image is gone. A broken route ends as a disconnected one. */
static void frame_input_reconcile(BlitRuntime *runtime)
{
    int i, k;
    const BlitSession *under;
    if (!frame_input_routes)
        return;
    under = frame_input_under_pointer(runtime);
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        BlitSession *session;
        if (!client->used)
            continue;
        session = find_session_id(runtime, client->session_id);
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            if (in == NULL)
                continue;
            if (in->broken != NULL) {
                /* A line it could not take: what it held is forgotten,
                   and the channel told the route has ended. */
                frame_input_disconnected(runtime, client, k, in->broken);
                continue;
            }
            frame_input_sync(runtime, client, in);
            frame_input_pointer_sync(runtime, client, in, under);
            if (in->warp_until_us != 0)
                frame_input_warp_try(runtime, client, in);
            if (session != NULL) {
                /* A member ends with its picture. */
                int m = 0;
                while (m < in->member_count)
                    if (frame_input_member_gone(session, &in->members[m]))
                        in->members[m] = in->members[--in->member_count];
                    else
                        ++m;
            }
            if (session != NULL && frame_input_image_gone(session, in)) {
                frame_input_end(runtime, client, in);
                frame_input_free(client, k);
            }
        }
    }
}

/* The compositor closed its input socket, or the socket would not take a
   line: the client is told `INPUT error <image id> ENOENT` now and that
   route ends (nothing held can be released to a compositor that has gone).
   The channel's other routes are untouched. */
static void frame_input_disconnected(BlitRuntime *runtime, BlitFrameClient *client, int slot,
                                     const char *why)
{
    char line[48];
    snprintf(line, sizeof(line), "INPUT error %u ENOENT\n", client->inputs[slot]->image_id);
    frame_input_free(client, slot);
    frame_input_error(find_session_id(runtime, client->session_id), why);
    frame_reply(client->fd, line);
}

/* The channel closed: its routes end with it, each releasing what it held
   first. */
static void frame_input_close(BlitRuntime *runtime, BlitFrameClient *client)
{
    int k;
    for (k = 0; k < client->input_capacity; ++k)
        if (client->inputs[k] != NULL) {
            frame_input_end(runtime, client, client->inputs[k]);
            frame_input_free(client, k);
        }
    free(client->inputs);
    client->inputs = NULL;
    client->input_capacity = 0;
}

static void frame_input_select(const BlitRuntime *runtime, fd_set *readable, int *max_fd)
{
    int i, k;
    if (!frame_input_routes)
        return;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        if (!runtime->frame_clients[i].used)
            continue;
        for (k = 0; k < runtime->frame_clients[i].input_capacity; ++k) {
            const BlitFrameInput *in = runtime->frame_clients[i].inputs[k];
            if (in != NULL) {
                FD_SET(in->sock, readable);
                if (in->sock > *max_fd) *max_fd = in->sock;
            }
        }
    }
}

/* The compositor says nothing on its input socket: what is readable is its
   end, or bytes that mean nothing. */
static void frame_input_service(BlitRuntime *runtime, const fd_set *readable)
{
    int i, k;
    if (!frame_input_routes)
        return;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            char drain[256];
            ssize_t got;
            if (in == NULL || !FD_ISSET(in->sock, readable))
                continue;
            got = recv(in->sock, drain, sizeof(drain), MSG_DONTWAIT);
            if (got == 0 || (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                frame_input_disconnected(runtime, client, k, "sock-disconnected");
        }
    }
}

/* ---- What evdev dispatch calls; each a no-op unless a route is live. ----
   Every route is synced, so one that stopped being live releases what it
   held; the live one, at most one, gets the event. */

static void frame_input_key(BlitRuntime *runtime, BlitInputDevice *keyboard,
                            unsigned short physical, unsigned int code, int pressed)
{
    /* The keyboard's modifiers at a press, for the desktop's kept chords. */
    unsigned mods = (keyboard->ctrl ? BLIT_KEEP_CTRL : 0u) | (keyboard->alt ? BLIT_KEEP_ALT : 0u) |
        (keyboard->shift ? BLIT_KEEP_SHIFT : 0u) | (evdev_super_held(keyboard) ? BLIT_KEEP_SUPER : 0u) |
        (keyboard->altgr ? BLIT_KEEP_ALTGR : 0u);
    int i, k;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            if (in == NULL || !frame_input_sync(runtime, client, in))
                continue;
            /* A release only for a key pressed here: one pressed before the
               route went live was never the compositor's -- nor one the
               desktop keeps (INPUT keep), whose press went to it alone. */
            if (!pressed && !frame_input_key_held(in, code))
                continue;
            /* ADR 0233: the input method's keys travel as its actions, in
               key order with the letters; the compositor gives the key to
               the program when nothing is being typed. Neither the press
               nor (as it was never held here) its release is a key here. */
            if (pressed) {
                int action = frame_input_imekey(find_session_id(runtime, client->session_id), physical, mods);
                if (action >= 0) {
                    frame_input_line(find_session_id(runtime, client->session_id), in,
                                     "INPUT ime %u %s %u\n", in->image_id,
                                     frame_imekey_actions[action], code);
                    continue;
                }
            }
            if (pressed && frame_input_kept(find_session_id(runtime, client->session_id), physical, mods))
                continue;
            frame_input_key_mark(in, code, pressed);
            {
                /* The key and the keyboard's modifiers after it, one frame. */
                char mods[96];
                frame_input_modifiers_text(runtime, keyboard, in, 1, mods, sizeof(mods));
                frame_input_line(find_session_id(runtime, client->session_id), in,
                                 "INPUT key %u %u %s\n%s", in->image_id, code,
                                 pressed ? "press" : "release", mods);
            }
        }
    }
}

static int frame_input_pointer_aim(BlitRuntime *runtime, BlitFrameClient *client, BlitFrameInput *in);

static void frame_input_button(BlitRuntime *runtime, int button, int pressed)
{
    int i, k;
    const BlitSession *under;
    unsigned mods;
    if (!pointer_button_valid(button))
        return;
    under = frame_input_under_pointer(runtime);
    mods = pressed ? frame_pointer_keep_mods(runtime) : 0;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            /* A press to the route under the pointer; a release to the
               route the button was pressed through. */
            int here = in != NULL && frame_input_pointer_sync(runtime, client, in, under);
            if (here && pressed)
                here = frame_input_pointer_aim(runtime, client, in);
            if (in == NULL || (pressed && !here) || (!pressed && !(in->buttons & (1u << button))))
                continue;
            /* A chord the desktop keeps (INPUT keep, Hibr #540) is the
               desktop's: its press, and so its release, go to no route. */
            if (pressed && frame_input_kept(find_session_id(runtime, client->session_id),
                                            (unsigned short)frame_input_button_code(button), mods))
                continue;
            if (pressed)
                in->buttons |= 1u << button;
            else
                in->buttons &= ~(1u << button);
            frame_input_line(find_session_id(runtime, client->session_id), in,
                             "INPUT btn %u %u %s\n", in->image_id,
                             frame_input_button_code(button), pressed ? "press" : "release");
        }
    }
}

/* One notch: `direction` positive is up (or right), as REL_WHEEL counts it
   after the device's natural scrolling; the line counts as Wayland does,
   positive right and down. */
static void frame_input_scroll(BlitRuntime *runtime, int horizontal, int direction)
{
    int i, k;
    const BlitSession *under = frame_input_under_pointer(runtime);
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            if (in == NULL || direction == 0 || !frame_input_pointer_sync(runtime, client, in, under) ||
                !frame_input_pointer_aim(runtime, client, in))
                continue;
            frame_input_line(find_session_id(runtime, client->session_id), in,
                             "INPUT wheel %u %d %d\n", in->image_id,
                             horizontal ? (direction > 0 ? 1 : -1) : 0,
                             horizontal ? 0 : (direction > 0 ? -1 : 1));
        }
    }
}

/* The pointer over one route's image's drawn rectangle, as a position in
   the image's own surface pixels (its latest frame): wherever the picture
   is placed and however large it is drawn, through the same placement and
   draw rectangle the compositors use. The route's members are hit-tested
   with it, the topmost draw winning: a point on a member's picture is the
   member's offset plus the point within it, in the top-level's pixels
   (negative where a popup reaches past the top-level's left or top). Said
   when it is not what was said last. Whether the pointer is on it. */
static int frame_input_pointer_route(BlitRuntime *runtime, BlitFrameClient *client, BlitFrameInput *in)
{
    BlitSession *session, *under;
    BlitGraphicsImage *image, *images[1 + BLIT_FRAME_INPUT_MEMBERS];
    static BlitGraphicsDrawList list;
    BlitGraphicsDraw *draws;
    int column, row, px = 0, py = 0, count, k, m, n;
    session = find_session_id(runtime, client->session_id);
    if (session == NULL || !runtime->pointer_valid)
        return 0;
    under = mouse_target_px(runtime, runtime->pointer_output, runtime->pointer_x,
                            runtime->pointer_y, &column, &row, &px, &py);
    image = graphics_image_find(session, in->image_id);
    if (under != session || image == NULL) {
        in->last_miss = under != session ? "other-session" : "no-image";
        return 0;
    }
    /* Surface pixels, zero-based; the topmost draw under them wins. */
    --px;
    --py;
    in->last_surface[0] = px;
    in->last_surface[1] = py;
    in->last_miss = "outside-picture";
    images[0] = image;
    n = 1;
    for (m = 0; m < in->member_count; ++m) {
        BlitGraphicsImage *member = graphics_image_find(session, in->members[m].image_id);
        if (member != NULL && member->descriptor)
            images[n++] = member;
    }
    count = blit_graphics_collect(images, n, &list);
    draws = list.draws;
    for (k = count - 1; k >= 0; --k) {
        const BlitGraphicsDraw *d = &draws[k];
        const BlitGraphicsImage *over = d->image;
        double fx, fy, tx, ty;
        if (d->width < 1 || d->height < 1 || over->width < 1 || over->height < 1 ||
            image->width < 1 || image->height < 1 ||
            px < d->x || py < d->y || px >= d->x + d->width || py >= d->y + d->height)
            continue;
        /* Where in the picture drawn, as a fraction of its frame. */
        fx = (d->src_x + (double)(px - d->x) * d->src_w / d->width) / over->width;
        fy = (d->src_y + (double)(py - d->y) * d->src_h / d->height) / over->height;
        /* That point in its frame's pixels; through the picture's view
           (Gitea #159) in its surface pixels; plus a member's offset, in the
           top-level's surface pixels. */
        tx = fx * over->width;
        ty = fy * over->height;
        {
            const BlitFrameView *view = over == image ? &in->view : NULL;
            const BlitFrameMember *member = NULL;
            if (over != image)
                for (m = 0; m < in->member_count; ++m)
                    if (in->members[m].image_id == d->image_id) {
                        member = &in->members[m];
                        view = &member->view;
                        break;
                    }
            if (view != NULL && view->on) {
                tx = (tx - view->v[0]) * view->v[4] / view->v[2];
                ty = (ty - view->v[1]) * view->v[5] / view->v[3];
            }
            if (member != NULL) {
                tx += member->x;
                ty += member->y;
            }
        }
        in->last_over = d->image_id;
        in->last_draw[0] = d->x; in->last_draw[1] = d->y;
        in->last_draw[2] = d->width; in->last_draw[3] = d->height;
        in->last_miss = "";
        if (in->told && in->last_sent[0] == tx && in->last_sent[1] == ty)
            return 1;
        in->last_sent[0] = tx;
        in->last_sent[1] = ty;
        in->told = 1;
        frame_input_line(session, in, "INPUT ptr %u %.2f %.2f\n", in->image_id, tx, ty);
        return 1;
    }
    return 0;
}

/* Before a press or a notch: whether it is this route's, with its compositor
   told where the pointer is now. A window can come, move or change its size
   under a pointer that rests, and only motion told of it, so a click went
   to what had been there. And a press beside the picture is no press in it:
   it was sent all the same, at the last place the pointer had in it. Under
   a relative lock the pointer has no place and every press is the holder's. */
static int frame_input_pointer_aim(BlitRuntime *runtime, BlitFrameClient *client, BlitFrameInput *in)
{
    if (pointer_lock_session(runtime) != NULL && !frame_input_confined(runtime, NULL))
        return 1;
    return frame_input_pointer_route(runtime, client, in);
}

/* The absolute pointer, to the route in the session under it. */
static void frame_input_pointer(BlitRuntime *runtime)
{
    int i, k;
    const BlitSession *under = frame_input_under_pointer(runtime);
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used)
            continue;
        for (k = 0; k < client->input_capacity; ++k)
            if (client->inputs[k] != NULL && frame_input_pointer_sync(runtime, client, client->inputs[k], under))
                frame_input_pointer_route(runtime, client, client->inputs[k]);
    }
}

/* Where a route's own picture is on the pointer's display: `box`, its topmost
   draw (the one the mapping above tries first) in the pointer's coordinates,
   cut to the session's surface and its display, so a pointer inside it always
   maps. `draw` is that draw, and `origin` the surface's corner on the
   display, when asked for. 0 when it is not drawn there. */
static int frame_input_drawn(BlitRuntime *runtime, BlitSession *session, BlitFrameInput *in,
                             BlitRect *box, BlitGraphicsDraw *draw, int origin[2])
{
    static BlitGraphicsDrawList list;
    BlitGraphicsImage *image = graphics_image_find(session, in->image_id);
    const BlitGraphicsDraw *d;
    const BlitRect *bounds;
    BlitRect surface;
    int count, x0, y0, x1, y1;
    int display_index = display_index_for_output(runtime, runtime->pointer_output);
    if (image == NULL || display_index < 0 ||
        !session_surface_px(runtime, session, runtime->pointer_output, &surface))
        return 0;
    count = blit_graphics_collect(&image, 1, &list);
    if (count < 1)
        return 0;
    d = &list.draws[count - 1];
    bounds = &runtime->displays[display_index].bounds;
    /* The draw, in the surface's pixels, cut to the surface; then on the
       display, cut to it. */
    x0 = d->x > 0 ? d->x : 0;
    y0 = d->y > 0 ? d->y : 0;
    x1 = d->x + d->width < surface.w ? d->x + d->width : surface.w;
    y1 = d->y + d->height < surface.h ? d->y + d->height : surface.h;
    x0 += bounds->x + surface.x;
    x1 += bounds->x + surface.x;
    y0 += bounds->y + surface.y;
    y1 += bounds->y + surface.y;
    if (x0 < bounds->x) x0 = bounds->x;
    if (y0 < bounds->y) y0 = bounds->y;
    if (x1 > bounds->x + bounds->w) x1 = bounds->x + bounds->w;
    if (y1 > bounds->y + bounds->h) y1 = bounds->y + bounds->h;
    if (x1 <= x0 || y1 <= y0)
        return 0;
    box->x = x0;
    box->y = y0;
    box->w = x1 - x0;
    box->h = y1 - y0;
    if (draw != NULL)
        *draw = *d;
    if (origin != NULL) {
        origin[0] = bounds->x + surface.x;
        origin[1] = bounds->y + surface.y;
    }
    return 1;
}

/* ADR 0225, hold modes: whether the pointer lock is confined, and to which
   rectangle. It is while the holder's live route is in hold `confine`, its
   picture is drawn and the pointer is on the output that shows it. `box`,
   when asked for, is the picture there (frame_input_drawn). Otherwise the
   lock is relative, as ADR 0198 has it: hidden, still, raw motion sent. The
   pointer's visibility and its motion both ask this, and nothing else. */
static int frame_input_confined(BlitRuntime *runtime, BlitRect *box)
{
    BlitSession *holder;
    int i, k;
    if (!frame_input_routes || !runtime->pointer_valid ||
        (holder = pointer_lock_session(runtime)) == NULL)
        return 0;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used || client->session_id != holder->id)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            BlitRect drawn;
            if (in == NULL || !frame_input_live(runtime, client, in))
                continue;
            /* The live route is the only one: its hold decides. */
            if (!in->confine || !frame_input_drawn(runtime, holder, in, &drawn, NULL, NULL))
                return 0;
            if (box != NULL)
                *box = drawn;
            return 1;
        }
    }
    return 0;
}

/* `INPUT warp <image id> <x> <y>`: the pointer put where the program left
   its own, once its lock is given back. The place is in the pixels of
   `INPUT ptr`; the mapping above, backwards. 0, and nothing moved, unless
   the route is live and the place is on its picture as drawn, in view. */
static int frame_input_warp(BlitRuntime *runtime, BlitFrameClient *client, BlitFrameInput *in)
{
    BlitSession *session = find_session_id(runtime, client->session_id);
    BlitGraphicsDraw d;
    BlitRect box;
    double tx = in->warp[0], ty = in->warp[1], x, y;
    int origin[2], column, row, px, py;
    if (session == NULL || !frame_input_live(runtime, client, in) ||
        !frame_input_drawn(runtime, session, in, &box, &d, origin) || d.src_w <= 0 || d.src_h <= 0)
        return 0;
    if (in->view.on) {
        tx = in->view.v[0] + tx * in->view.v[2] / in->view.v[4];
        ty = in->view.v[1] + ty * in->view.v[3] / in->view.v[5];
    }
    x = origin[0] + d.x + (tx - d.src_x) * d.width / d.src_w + 0.5;
    y = origin[1] + d.y + (ty - d.src_y) * d.height / d.src_h + 0.5;
    if (!(x >= box.x && y >= box.y && x < box.x + box.w && y < box.y + box.h))
        return 0;
    x = (int)x;   /* the pixel, whole, as a mouse's position maps */
    y = (int)y;
    if (mouse_target_px(runtime, runtime->pointer_output, (float)x, (float)y,
                        &column, &row, &px, &py) != session)
        return 0;
    runtime->evdev_mouse_x = (float)x;
    runtime->evdev_mouse_y = (float)y;
    update_pointer_position(runtime, "program-warp");
    return 1;
}

/* The lock's release comes through the terminal and the warp through this
   channel, so either may be first; and a desktop drawing the window anew has
   its picture off the screen for a moment. So a warp waits for both, half a
   second at most: not into a new lock, and not once the hand has moved the
   pointer. One that cannot be done is not answered: `INPUT error` says a
   route is refused or gone, and this one is neither. */
static void frame_input_warp_try(BlitRuntime *runtime, BlitFrameClient *client, BlitFrameInput *in)
{
    BlitSession *session = find_session_id(runtime, client->session_id);
    const char *why = NULL;
    if (session == NULL || session->terminal_pointer_lock_takes != in->warp_lock)
        why = "warp-new-lock";
    else if (runtime->pointer_x != in->warp_from[0] || runtime->pointer_y != in->warp_from[1])
        why = "warp-hand-moved";
    else if (pointer_lock_session(runtime) != NULL || !frame_input_warp(runtime, client, in)) {
        if (monotonic_us() < in->warp_until_us)
            return;
        why = pointer_lock_session(runtime) != NULL ? "warp-lock-kept" : "warp-not-placed";
    }
    in->warp_until_us = 0;
    if (why != NULL)
        frame_input_error(session, why);
}

/* Under pointer lock: the raw sum the locked program is sent, as relative
   motion, to the live route only (one of the lock holder's). */
static void frame_input_relative(BlitRuntime *runtime, int dx, int dy)
{
    BlitSession *holder = pointer_lock_session(runtime);
    int i, k;
    if (holder == NULL || (dx == 0 && dy == 0))
        return;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used || client->session_id != holder->id)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            if (in == NULL || !frame_input_sync(runtime, client, in))
                continue;
            in->told = 0;   /* its program moves its own pointer meanwhile */
            frame_input_line(holder, in, "INPUT rel %u %d %d\n", in->image_id, dx, dy);
        }
    }
}

/* What GET /v1/input/keymap serves has changed: a new revision, told at
   once to every live route (and to the others when they go live). */
static void frame_input_keymap_changed(BlitRuntime *runtime)
{
    int i, k;
    ++runtime->keymap_revision;
    if (!frame_input_routes)
        return;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used)
            continue;
        for (k = 0; k < client->input_capacity; ++k)
            if (client->inputs[k] != NULL)
                frame_input_sync(runtime, client, client->inputs[k]);
    }
}

/* The busy pointer's settings have changed (ADR 0235): told at once to
   every live route, and to the others when they go live. */
static void frame_input_busy_changed(BlitRuntime *runtime)
{
    int i, k;
    ++runtime->busy_revision;
    if (!frame_input_routes)
        return;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used)
            continue;
        for (k = 0; k < client->input_capacity; ++k)
            if (client->inputs[k] != NULL)
                frame_input_sync(runtime, client, client->inputs[k]);
    }
}

/* ---- The requests, on an authenticated channel. ---- */

/* `INPUT error <image id> <code>`; the id is 0 when the line named none or
   could not be read. */
static void frame_input_refuse(BlitRuntime *runtime, BlitFrameClient *client,
                               unsigned int image_id, const char *code)
{
    char line[64];
    frame_input_error(find_session_id(runtime, client->session_id), code);
    snprintf(line, sizeof(line), "INPUT error %u %s\n", image_id, code);
    frame_reply(client->fd, line);
}

/* ADR 0226: whether any channel of the session holds a route for the
   image; such a picture is never freed for room. */
static int frame_input_holds(const BlitSession *session, unsigned int image_id)
{
    int i, k;
    for (i = 0; i < graphics_memory.frame_client_count; ++i) {
        const BlitFrameClient *client = &graphics_memory.frame_clients[i];
        if (!client->used || client->session_id != session->id)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            const BlitFrameInput *in = client->inputs[k];
            int m;
            if (in == NULL)
                continue;
            if (in->image_id == image_id)
                return 1;
            for (m = 0; m < in->member_count; ++m)
                if (in->members[m].image_id == image_id)
                    return 1;
        }
    }
    return 0;
}

/* `INPUT ok <image id>`. */
static void frame_input_accept(BlitFrameClient *client, unsigned int image_id)
{
    char line[48];
    snprintf(line, sizeof(line), "INPUT ok %u\n", image_id);
    frame_reply(client->fd, line);
}

/* This channel's route for an image: its slot, or -1. */
static int frame_input_slot(const BlitFrameClient *client, unsigned int image_id)
{
    int k;
    for (k = 0; k < client->input_capacity; ++k)
        if (client->inputs[k] != NULL && client->inputs[k]->image_id == image_id)
            return k;
    return -1;
}

/* `INPUT sock <image-id> <path>`: the checks that need nothing come first,
   then the socket's owner, the connection and its peer; the connection is
   the route's. */
/* One route per compositor window socket in a session (ADR 0229): a route
   to the same socket file on any channel of the same session -- one left
   behind when the desktop asks again under a new picture id, as after a
   hide -- ends when a new one is opened: what it held released to the
   compositor first, its channel told `INPUT error <id> ENOENT`,
   `last_error` `superseded`. Other sessions' routes to that socket stay:
   a desktop gives each display's session its own route to a window, and
   only the session the pointer or the keyboard is in delivers, so a window
   over the seam between two displays takes input on both halves. (0.3.76
   ended them across sessions too; the last display asked then won.) The
   file's device and inode, not its name, say which socket it is. */
static int frame_input_supersede(BlitRuntime *runtime, uid_t uid, unsigned long long session_id,
                                 dev_t dev, ino_t ino)
{
    int i, k, ended = 0;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *other = &runtime->frame_clients[i];
        if (!other->used || !other->authenticated || other->uid != uid ||
            other->session_id != session_id)
            continue;
        for (k = 0; k < other->input_capacity; ++k) {
            BlitFrameInput *old = other->inputs[k];
            if (old == NULL || old->sock_dev != dev || old->sock_ino != ino)
                continue;
            frame_input_end(runtime, other, old);
            frame_input_disconnected(runtime, other, k, "superseded");
            ++ended;
        }
    }
    return ended;
}

static void frame_input_open(BlitRuntime *runtime, BlitFrameClient *client,
                             const char *path, unsigned int image_id)
{
    BlitSession *session = find_session_id(runtime, client->session_id);
    BlitGraphicsImage *image = session != NULL ? graphics_image_find(session, image_id) : NULL;
    struct sockaddr_un address;
    struct ucred peer;
    socklen_t peer_length = sizeof(peer);
    struct stat info;
    BlitFrameInput *in;
    int fd, slot, superseded;

    /* An image whose frame has not come yet is accepted, as a placement
       that arrives first is (ADR 0202); a deleted one, or a Kitty image
       that is not a frame client's, is not one this route can stand for. */
    if (session == NULL || image_id == 0 || (image != NULL && !image->descriptor) ||
        (image == NULL && frame_was_deleted(session, image_id))) {
        frame_input_refuse(runtime, client, image_id, "EINVAL");
        return;
    }
    if (frame_input_slot(client, image_id) >= 0) {
        frame_input_refuse(runtime, client, image_id, "EBUSY");
        return;
    }
    for (slot = 0; slot < client->input_capacity && client->inputs[slot] != NULL; ++slot) {}
    if (slot == client->input_capacity) {
        /* ADR 0226: the table grows, to as many routes as a session can
           have pictures. */
        int capacity = client->input_capacity > 0 ? client->input_capacity * 2 : 4;
        struct BlitFrameInput **grown;
        if (client->input_capacity >= BLIT_FRAME_INPUT_ROUTES) {
            frame_input_refuse(runtime, client, image_id, "EBUSY");
            return;
        }
        if (capacity > BLIT_FRAME_INPUT_ROUTES) capacity = BLIT_FRAME_INPUT_ROUTES;
        grown = (struct BlitFrameInput **)realloc(client->inputs,
                                                  (size_t)capacity * sizeof(*grown));
        if (grown == NULL) {
            frame_input_refuse(runtime, client, image_id, "ENOMEM");
            return;
        }
        memset(grown + client->input_capacity, 0,
               (size_t)(capacity - client->input_capacity) * sizeof(*grown));
        client->inputs = grown;
        client->input_capacity = capacity;
    }
    /* The file itself, not what a link names; a socket, the client's. */
    if (lstat(path, &info) != 0 || !S_ISSOCK(info.st_mode)) {
        frame_input_refuse(runtime, client, image_id, "ENOENT");
        return;
    }
    if (info.st_uid != client->uid) {
        frame_input_refuse(runtime, client, image_id, "EACCES");
        return;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path));
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        if (fd >= 0) close(fd);
        frame_input_refuse(runtime, client, image_id, "ENOENT");
        return;
    }
    /* Who is listening, not only who owns the name: closes the window
       between the lstat and the connect. */
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_length) != 0 ||
        peer.uid != client->uid) {
        close(fd);
        frame_input_refuse(runtime, client, image_id, "EACCES");
        return;
    }
    in = (BlitFrameInput *)calloc(1, sizeof(*in));
    if (in == NULL) {
        close(fd);
        frame_input_refuse(runtime, client, image_id, "ENOMEM");
        return;
    }
    superseded = frame_input_supersede(runtime, client->uid, client->session_id, info.st_dev, info.st_ino);
    in->sock_dev = info.st_dev;
    in->sock_ino = info.st_ino;
    in->sock = fd;
    in->image_id = image_id;
    in->image_seen = image != NULL;
    client->inputs[slot] = in;
    ++frame_input_routes;
    /* A route it superseded is the last thing that went wrong: kept. */
    if (!superseded) frame_input_error(session, "");
    frame_input_accept(client, image_id);
}

/* `INPUT on <image-id>`: every other route of the session, on any of its
   channels, turned off first and what it held released, so two windows
   never both get the keys, even if an `off` was lost. */
static void frame_input_turn_on(BlitRuntime *runtime, BlitFrameClient *client, BlitFrameInput *route)
{
    int i, k;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *other = &runtime->frame_clients[i];
        if (!other->used || !other->authenticated || other->session_id != client->session_id)
            continue;
        for (k = 0; k < other->input_capacity; ++k)
            if (other->inputs[k] != NULL && other->inputs[k] != route && other->inputs[k]->on) {
                other->inputs[k]->on = 0;
                frame_input_sync(runtime, other, other->inputs[k]);
            }
    }
    route->on = 1;
    route->told = 0;
    frame_input_sync(runtime, client, route);
    /* Its window has come to the front: where the pointer is in it, now. */
    if (frame_input_pointer_sync(runtime, client, route, frame_input_under_pointer(runtime)) &&
        (pointer_lock_session(runtime) == NULL || frame_input_confined(runtime, NULL)))
        frame_input_pointer_route(runtime, client, route);
}

/* An image id as the wire writes it: decimal, 1 to 2^32-1, no leading zero;
   0 when it is not one. */
static unsigned int frame_input_parse_id(const char *text)
{
    size_t length = strlen(text);
    unsigned long id;
    if (length < 1 || length > 10 || text[0] < '1' || text[0] > '9' ||
        strspn(text, "0123456789") != length)
        return 0;
    id = strtoul(text, NULL, 10);
    return id > 0xffffffffUL ? 0 : (unsigned int)id;
}

/* A signed pixel offset as the wire writes it: an optional '-', 1 to 5
   digits, |v| <= 32767; 0 with *ok cleared when it is not one. */
static int frame_input_parse_offset(const char *text, int *ok)
{
    const char *digits = text[0] == '-' ? text + 1 : text;
    size_t length = strlen(digits);
    long v;
    *ok = length >= 1 && length <= 5 && strspn(digits, "0123456789") == length;
    if (!*ok)
        return 0;
    v = strtol(text, NULL, 10);
    if (v < -32767 || v > 32767) {
        *ok = 0;
        return 0;
    }
    return (int)v;
}

/* `INPUT member <popup> <top-level> <x> <y>`: the popup's picture joins the
   top-level's route on this channel at that offset (again: moved there).
   EINVAL for a top-level with no route here, the popup the top-level
   itself, or a popup that is a deleted or Kitty image; EBUSY for a popup
   with a route of its own here, or a route with BLIT_FRAME_INPUT_MEMBERS
   already. A member of another route here moves to this one. */
static void frame_input_member(BlitRuntime *runtime, BlitFrameClient *client, unsigned int popup,
                               unsigned int toplevel, int x, int y)
{
    BlitSession *session = find_session_id(runtime, client->session_id);
    BlitGraphicsImage *image = session != NULL ? graphics_image_find(session, popup) : NULL;
    int slot = frame_input_slot(client, toplevel), k, m;
    BlitFrameInput *route;
    if (session == NULL || slot < 0 || popup == toplevel || (image != NULL && !image->descriptor) ||
        (image == NULL && frame_was_deleted(session, popup))) {
        frame_input_refuse(runtime, client, popup, "EINVAL");
        return;
    }
    if (frame_input_slot(client, popup) >= 0) {
        frame_input_refuse(runtime, client, popup, "EBUSY");
        return;
    }
    route = client->inputs[slot];
    for (m = 0; m < route->member_count && route->members[m].image_id != popup; ++m) {}
    if (m == route->member_count && m == BLIT_FRAME_INPUT_MEMBERS) {
        frame_input_refuse(runtime, client, popup, "EBUSY");
        return;
    }
    /* A member of another route here leaves it. */
    for (k = 0; k < client->input_capacity; ++k) {
        BlitFrameInput *other = client->inputs[k];
        int o;
        if (other == NULL || other == route)
            continue;
        for (o = 0; o < other->member_count; ++o)
            if (other->members[o].image_id == popup) {
                other->members[o] = other->members[--other->member_count];
                break;
            }
    }
    if (m == route->member_count) {
        ++route->member_count;
        route->members[m].seen = image != NULL;
        route->members[m].view.on = 0;   /* a new member's view comes with its own INPUT view */
    }
    route->members[m].image_id = popup;
    route->members[m].x = x;
    route->members[m].y = y;
    frame_input_accept(client, popup);
}

/* `INPUT view <image> <sx> <sy> <sw> <sh> <dw> <dh>` or `INPUT view <image> -`:
   the view of a picture of a route on this channel, its own or a member's
   (Gitea #159). EINVAL for a picture in no route here, or a rectangle that
   is empty, negative or past 32767. */
static void frame_input_view(BlitRuntime *runtime, BlitFrameClient *client, char *text)
{
    char *words[8], *p = text;
    int w, k, m, i, ok = 1, v[6] = {0};
    unsigned int id;
    BlitFrameView *view = NULL;
    for (w = 0; w < 8 && p != NULL; ++w) {
        words[w] = p;
        p = strchr(p, ' ');
        if (p != NULL) *p++ = '\0';
    }
    id = w >= 1 ? frame_input_parse_id(words[0]) : 0;
    if (id == 0 || p != NULL || !(w == 2 || w == 7) || (w == 2 && strcmp(words[1], "-") != 0)) {
        frame_input_refuse(runtime, client, id, "EINVAL");
        return;
    }
    for (i = 0; w == 7 && i < 6; ++i) {
        int one;
        v[i] = frame_input_parse_offset(words[1 + i], &one);
        ok = ok && one && v[i] >= (i < 2 ? 0 : 1);
    }
    for (k = 0; view == NULL && k < client->input_capacity; ++k) {
        BlitFrameInput *route = client->inputs[k];
        if (route == NULL)
            continue;
        if (route->image_id == id)
            view = &route->view;
        for (m = 0; view == NULL && m < route->member_count; ++m)
            if (route->members[m].image_id == id)
                view = &route->members[m].view;
    }
    if (view == NULL || !ok) {
        frame_input_refuse(runtime, client, id, "EINVAL");
        return;
    }
    view->on = w == 7;
    memcpy(view->v, v, sizeof(view->v));
    frame_input_accept(client, id);
}

/* One INPUT message: a line, its newline optional. The image id is read
   from a line of a request's form; a line that has none, or is not one,
   is answered with 0. */
static void frame_input_request(BlitRuntime *runtime, BlitFrameClient *client,
                                const unsigned char *message, ssize_t length)
{
    char line[160], path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    const char *id_text = NULL, *path_text = NULL;
    size_t path_length = 0;
    unsigned int id;
    int kind = 0;  /* 's' sock, 'n' on, 'f' off, 'h' hold, 'm' member, 'w' warp */
    int confine = -1;  /* INPUT hold's mode: 0 relative, 1 confine */
    unsigned int toplevel = 0;  /* INPUT member's */
    int member_x = 0, member_y = 0, member_ok = 0;
    double warp[2] = { 0, 0 };  /* INPUT warp's place */
    int warp_ok = 0;
    ssize_t i;

    if (length >= 10 && memcmp(message, "INPUT keep", 10) == 0 &&
        (length == 10 || message[10] == ' ' || message[10] == '\n')) {
        frame_input_keep(runtime, client, message, length);
        return;
    }
    if (length >= 13 && memcmp(message, "INPUT imekeys", 13) == 0 &&
        (length == 13 || message[13] == ' ' || message[13] == '\n')) {
        frame_input_imekeys(runtime, client, message, length);
        return;
    }
    if (length > 0 && message[length - 1] == '\n')
        --length;
    for (i = 0; i < length; ++i)
        if (message[i] < 0x20 || message[i] == 0x7f)
            break;
    if (i != length || length >= (ssize_t)sizeof(line)) {
        frame_input_refuse(runtime, client, 0, "EINVAL");
        return;
    }
    memcpy(line, message, (size_t)length);
    line[length] = '\0';
    if (strncmp(line, "INPUT on ", 9) == 0) {
        kind = 'n';
        id_text = line + 9;
    } else if (strncmp(line, "INPUT off ", 10) == 0) {
        kind = 'f';
        id_text = line + 10;
    } else if (strncmp(line, "INPUT hold ", 11) == 0) {
        /* The id, then the mode: the id is cut out so it reads alone. */
        char *mode = strchr(line + 11, ' ');
        kind = 'h';
        id_text = line + 11;
        if (mode != NULL) {
            *mode++ = '\0';
            confine = strcmp(mode, "confine") == 0 ? 1 : strcmp(mode, "relative") == 0 ? 0 : -1;
        }
    } else if (strncmp(line, "INPUT warp ", 11) == 0) {
        char *end = NULL, *x_text = strchr(line + 11, ' ');
        kind = 'w';
        id_text = line + 11;
        if (x_text != NULL)
            *x_text++ = '\0';
        if (x_text != NULL && x_text[0] >= '0' && x_text[0] <= '9') {
            warp[0] = strtod(x_text, &end);
            if (*end == ' ' && end[1] >= '0' && end[1] <= '9') {
                warp[1] = strtod(end + 1, &end);
                warp_ok = *end == '\0';
            }
        }
    } else if (strncmp(line, "INPUT view ", 11) == 0) {
        frame_input_view(runtime, client, line + 11);
        return;
    } else if (strncmp(line, "INPUT member ", 13) == 0) {
        /* Four words: each cut out so it reads alone. */
        char *words[4], *p = line + 13;
        int w;
        kind = 'm';
        for (w = 0; w < 4 && p != NULL; ++w) {
            words[w] = p;
            p = strchr(p, ' ');
            if (p != NULL) *p++ = '\0';
        }
        id_text = words[0];
        if (w == 4 && p == NULL) {
            int x_ok, y_ok;
            toplevel = frame_input_parse_id(words[1]);
            member_x = frame_input_parse_offset(words[2], &x_ok);
            member_y = frame_input_parse_offset(words[3], &y_ok);
            member_ok = toplevel != 0 && x_ok && y_ok;
        }
    } else if (strncmp(line, "INPUT sock ", 11) == 0) {
        /* The id, then the path, one word: the id is cut out so it reads
           alone; a path with a space in it is no path. */
        char *rest;
        kind = 's';
        id_text = line + 11;
        rest = strchr(id_text, ' ');
        if (rest != NULL) {
            *rest++ = '\0';
            path_text = rest;
            path_length = strcspn(path_text, " ");
            if (path_text[path_length] != '\0')
                path_length = 0;
        }
    }
    id = id_text != NULL ? frame_input_parse_id(id_text) : 0;
    if (id == 0) {
        frame_input_refuse(runtime, client, 0, "EINVAL");
        return;
    }
    if (kind == 'm') {
        if (!member_ok) {
            frame_input_refuse(runtime, client, id, "EINVAL");
            return;
        }
        frame_input_member(runtime, client, id, toplevel, member_x, member_y);
        return;
    }
    if (kind == 'w') {
        int slot = frame_input_slot(client, id);
        if (slot < 0 || !warp_ok) {
            frame_input_refuse(runtime, client, id, "EINVAL");
            return;
        }
        client->inputs[slot]->warp[0] = warp[0];
        client->inputs[slot]->warp[1] = warp[1];
        client->inputs[slot]->warp_from[0] = runtime->pointer_x;
        client->inputs[slot]->warp_from[1] = runtime->pointer_y;
        {
            const BlitSession *session = find_session_id(runtime, client->session_id);
            client->inputs[slot]->warp_lock = session != NULL ? session->terminal_pointer_lock_takes : 0;
        }
        client->inputs[slot]->warp_until_us = monotonic_us() + BLIT_FRAME_WARP_WAIT_US;
        frame_input_warp_try(runtime, client, client->inputs[slot]);
        return;
    }
    if (kind == 'n' || kind == 'f' || kind == 'h') {
        int slot = frame_input_slot(client, id);
        if (slot < 0 || (kind == 'h' && confine < 0)) {
            frame_input_refuse(runtime, client, id, "EINVAL");
            return;
        }
        if (kind == 'h') {
            /* Takes and gives back nothing: the hold is the desktop's
               (ADR 0198). A lock held now follows the new mode at once. */
            client->inputs[slot]->confine = confine;
            frame_input_accept(client, id);
        } else if (kind == 'n') {
            frame_input_turn_on(runtime, client, client->inputs[slot]);
        } else {
            client->inputs[slot]->on = 0;
            frame_input_sync(runtime, client, client->inputs[slot]);
        }
        return;
    }
    if (path_length == 0 || path_text[0] != '/' || path_length >= sizeof(path)) {
        frame_input_refuse(runtime, client, id, "EINVAL");
        return;
    }
    memcpy(path, path_text, path_length);
    path[path_length] = '\0';
    frame_input_open(runtime, client, path, id);
}

/* frames.input: the session's counts and every route of its channels, with
   its image, its state (off, on but not live, live), its hold (relative or
   confine), its members and its last pointer. Routes that do not fit are
   left out; the object stays whole. */
static size_t frame_input_json(BlitRuntime *runtime, const BlitSession *session,
                               char *out, size_t capacity)
{
    size_t used;
    int i, k, n, first = 1;
    const BlitSession *under = frame_input_under_pointer(runtime);
    n = snprintf(out, capacity, ",\"input\":{\"events\":%lu,\"dropped\":%lu,\"last_error\":\"%s\","
                 "\"routes\":[", session->frame_input_events, session->frame_input_dropped,
                 session->frame_input_error);
    if (n < 0 || (size_t)n + 3 > capacity)
        return 0;
    used = (size_t)n;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        const BlitFrameClient *client = &runtime->frame_clients[i];
        if (!client->used || client->session_id != session->id)
            continue;
        for (k = 0; k < client->input_capacity; ++k) {
            BlitFrameInput *in = client->inputs[k];
            char entry[400 + BLIT_FRAME_INPUT_MEMBERS * 48], members[BLIT_FRAME_INPUT_MEMBERS * 48 + 2];
            size_t mu = 0;
            int m;
            if (in == NULL)
                continue;
            members[0] = '\0';
            for (m = 0; m < in->member_count; ++m)
                mu += (size_t)snprintf(members + mu, sizeof(members) - mu,
                                       "%s{\"image\":%u,\"x\":%d,\"y\":%d}", m ? "," : "",
                                       in->members[m].image_id, in->members[m].x, in->members[m].y);
            /* `picture`: whether the route's picture is in this session -- not
               come yet, or drawn in another display's session, is `absent`:
               keys still go to a live route, the pointer cannot. `state`
               `live` is the keys' (the focused session's); `pointer.here`
               the pointer's (the session under it). */
            n = snprintf(entry, sizeof(entry), "%s{\"image\":%u,\"picture\":\"%s\",\"state\":\"%s\","
                         "\"hold\":\"%s\",\"members\":[%s],"
                         "\"pointer\":{\"here\":%s,\"surface\":[%d,%d],\"draw\":[%d,%d,%d,%d],"
                         "\"over\":%u,\"sent\":[%.1f,%.1f],\"miss\":\"%s\"}}",
                         first ? "" : ",", in->image_id,
                         session != NULL && graphics_image_find((BlitSession *)session, in->image_id) != NULL
                             ? "present" : "absent",
                         !in->on ? "off" : frame_input_live(runtime, client, in) ? "live" : "on",
                         in->confine ? "confine" : "relative", members,
                         frame_input_pointer_live(runtime, client, in, under) ? "true" : "false",
                         in->last_surface[0], in->last_surface[1],
                         in->last_draw[0], in->last_draw[1], in->last_draw[2], in->last_draw[3],
                         in->last_over, in->last_sent[0], in->last_sent[1],
                         in->last_miss != NULL ? in->last_miss : "none-yet");
            if (n < 0 || (size_t)n >= sizeof(entry) || used + (size_t)n + 3 > capacity)
                continue;
            memcpy(out + used, entry, (size_t)n);
            used += (size_t)n;
            first = 0;
        }
    }
    memcpy(out + used, "]}", 3);
    return used + 2;
}
