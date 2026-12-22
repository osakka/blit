#ifndef BLIT_KEYBOARD_INPUT_H
#define BLIT_KEYBOARD_INPUT_H

/* The keyboard: layouts, key encodings, the stop chord, console switches.
   Part of blit_server.c (ADR 0248). */

static BlitSession *keyboard_target(BlitRuntime *runtime)
{
    int column = 0;
    int row = 0;
    BlitSession *session = mouse_target(runtime, runtime->pointer_output,
                                        runtime->pointer_x, runtime->pointer_y,
                                        &column, &row);
    int i;
    BlitSession *routed = input_route_target(runtime, "evdev-keyboard");
    if (routed != NULL)
        return routed;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used && runtime->sessions[i].focused &&
            runtime->sessions[i].pty_fd >= 0)
            return &runtime->sessions[i];
    if (session != NULL) return session;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used && runtime->sessions[i].pty_fd >= 0)
            return &runtime->sessions[i];
    return NULL;
}

/* ADR 0057 and ADR 0079: true only for an explicitly external Hibr provider.
   The packaged desktop uses Hibr's native console, so both the primary and
   each hold client are parsed from their own PTY streams. */
static int session_surface_is_owner_authored(const BlitSession *session)
{
    return session != NULL &&
        session->hibr_desktop_primary &&
        session->surface_mode == BLIT_SURFACE_EXTERNAL;
}

static int evdev_key_is_held(const BlitInputDevice *device,
                             unsigned short code)
{
    if (code > KEY_MAX)
        return 0;
    return (device->key_held[code / 8] & (1U << (code % 8))) != 0;
}

static void evdev_key_set_held(BlitInputDevice *device, unsigned short code,
                               int held)
{
    if (code > KEY_MAX)
        return;
    if (held)
        device->key_held[code / 8] |= (unsigned char)(1U << (code % 8));
    else
        device->key_held[code / 8] &= (unsigned char)~(1U << (code % 8));
}

/* The role a device gives this code, or BLIT_MODIFIER_UNMAPPED. */
static int input_device_modifier_role(const BlitInputDevice *device,
                                      unsigned short code)
{
    int i;

    for (i = 0; i < device->modifier_count; ++i)
        if (device->modifier_codes[i] == code)
            return (int)device->modifier_roles[i];
    return BLIT_MODIFIER_UNMAPPED;
}

#include "blit_keyboard_xkb.h"
#include "ime.h"   /* hibr-ime's input methods, from the pinned tag (packaging/IME_VERSION; ADR 0233) */

/* Adopt the kernel's idea of what each keyboard is holding and which of its
   locks are lit. A keyboard opened while Shift is down, or after a device
   vanished mid-hold, otherwise carries a modifier state that is wrong until
   that key is pressed again.
 *
 * Per device, not pooled: pooling meant a key released on one keyboard could
 * not be distinguished from the same key still held on another, and a lock
 * lit on one keyboard applied to all of them. */
static void evdev_sync_modifiers(BlitRuntime *runtime)
{
    int index;

    for (index = 0; index < runtime->evdev_keyboard_count; ++index) {
        unsigned char keys[(KEY_MAX + 8) / 8];
        unsigned long leds[2];
        BlitInputDevice *device;
        if (runtime->evdev_keyboard_fds[index] < 0)
            continue;
        device = find_input_device_node(runtime,
                                        runtime->evdev_keyboard_paths[index]);
        if (device == NULL)
            continue;
        memset(keys, 0, sizeof(keys));
        memset(device->key_held, 0, sizeof(device->key_held));
        if (ioctl(runtime->evdev_keyboard_fds[index], EVIOCGKEY(sizeof(keys)),
                  keys) >= 0)
            memcpy(device->key_held, keys, sizeof(device->key_held));
        memset(leds, 0, sizeof(leds));
        if (ioctl(runtime->evdev_keyboard_fds[index], EVIOCGLED(sizeof(leds)),
                  leds) >= 0) {
            device->caps_lock = input_bit(leds, LED_CAPSL) ? 1 : 0;
            device->num_lock = input_bit(leds, LED_NUML) ? 1 : 0;
        }
        /* The state made again from what the kernel says is held and lit. */
        input_device_xkb_rebuild(device);
        /* The repeat the kernel has, adopted here for the same reason the
           held keys and the LEDs are: this is the one pass that asks a live
           descriptor what it is actually doing (issue #66). */
        input_device_apply_repeat(runtime, device);
        input_device_apply_locks(runtime, device);
    }
}

/* xterm's modifier parameter: 1 plus a bit per held modifier.  1 means no
   modifier, in which case the unparameterised form of a sequence is sent. */
static int evdev_modifier_parameter(const BlitInputDevice *device)
{
    int parameter = 1;

    if (device->shift) parameter += 1;
    if (device->alt) parameter += 2;
    if (device->ctrl) parameter += 4;
    return parameter;
}

/* Ctrl with a letter is the letter's position in the alphabet; Ctrl with
   these keys is a C0 control instead of the printable character, which is how
   a program receives Ctrl-[ as ESC or Ctrl-/ as 0x1f. */
static int evdev_control_byte(unsigned short code, int *byte)
{
    switch (code) {
    case KEY_SPACE: *byte = 0x00; return 1;     /* Ctrl-Space, Ctrl-@ */
    case KEY_2: *byte = 0x00; return 1;
    case KEY_LEFTBRACE: *byte = 0x1b; return 1; /* Ctrl-[ */
    case KEY_BACKSLASH: *byte = 0x1c; return 1;
    case KEY_RIGHTBRACE: *byte = 0x1d; return 1;
    case KEY_6: *byte = 0x1e; return 1;         /* Ctrl-^ */
    case KEY_MINUS: *byte = 0x1f; return 1;     /* Ctrl-_ */
    case KEY_SLASH: *byte = 0x1f; return 1;
    case KEY_8: *byte = 0x7f; return 1;         /* Ctrl-? */
    default: return 0;
    }
}

/* The character a main-block key types on a US layout, by evdev code.
 *
 * This table replaced range arithmetic that assumed the letter codes are
 * alphabetical. They are not: evdev numbers keys by physical position, so
 * KEY_A is 30, KEY_S is 31, KEY_D is 32, and `'a' + code - KEY_A` makes the S
 * key type 'b', the D key type 'c', the semicolon key type 'j', and the
 * backslash key type 'n' -- while Q through P and X through M, which lie
 * outside 30..44, typed nothing at all. Measured on a session before the fix:
 * of thirty main-block keys exactly one, A, produced the right character.
 *
 * Codes run from KEY_1 (2) to KEY_SLASH (53); '\0' marks a code in that span
 * that is not a character key and is handled elsewhere -- Backspace, Tab,
 * Enter, Left Control and Left Shift. KEY_SPACE (57) is outside the span and
 * is handled on its own.
 *
 * This is still one hard-coded layout, which is issue #35's remaining scope.
 * A hard-coded layout that is wrong about its own layout is a different
 * thing, and this is the fix for that. */
#define BLIT_KEY_TABLE_FIRST KEY_1
#define BLIT_KEY_TABLE_LAST KEY_SLASH

static const char evdev_us_unshifted[BLIT_KEY_TABLE_LAST -
                                     BLIT_KEY_TABLE_FIRST + 1] = {
    '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=',
    '\0',                                   /* KEY_BACKSPACE */
    '\0',                                   /* KEY_TAB */
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']',
    '\0',                                   /* KEY_ENTER */
    '\0',                                   /* KEY_LEFTCTRL */
    'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    '\0',                                   /* KEY_LEFTSHIFT */
    '\\',
    'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/'
};



/* The keyboard GET /v1/input/keymap serves by default: the one whose key
   came last while it is still there and enabled, else the first enabled
   device Blit reads as a keyboard, else none (NULL). */
static const BlitInputDevice *input_keymap_device(const BlitRuntime *runtime)
{
    int i;
    if (runtime->keymap_device_id[0] != '\0')
        for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i)
            if (runtime->input_devices[i].used && runtime->input_devices[i].enabled &&
                (runtime->input_devices[i].kinds & BLIT_INPUT_KIND_KEYBOARD) &&
                strcmp(runtime->input_devices[i].id, runtime->keymap_device_id) == 0)
                return &runtime->input_devices[i];
    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i)
        if (runtime->input_devices[i].used && runtime->input_devices[i].enabled &&
            (runtime->input_devices[i].kinds & BLIT_INPUT_KIND_KEYBOARD))
            return &runtime->input_devices[i];
    return NULL;
}

/* The keymap as xkb text into `out` -- the system's, compiled by
   blit_keyboard_xkb.h, the same for every keyboard (a device's roles are a
   translation of its codes, not a keymap of its own; ADR 0231) -- and the
   keyboard's repeat as the kernel holds it (per second, ms; 0 0 for a
   keyboard the kernel does not autorepeat, or none). The one source for
   GET /v1/input/keymap and for blit-compositor's `INPUT keymap` (ADR 0228).
   Returns the text's length, 0 without a keymap or when it did not fit. */
static size_t input_keymap_of(const BlitInputDevice *device, char *out, size_t capacity,
                              int *rate, int *delay)
{
    size_t length;
    const char *text = blit_xkb_keymap_text(&length);
    *rate = *delay = 0;
    if (device != NULL && (device->capabilities & BLIT_INPUT_CAP_REPEAT) &&
        device->repeat_period_ms > 0 && device->repeat_delay_ms > 0) {
        *rate = input_repeat_rate_for_period(device->repeat_period_ms);
        *delay = device->repeat_delay_ms;
    }
    if (text == NULL || length + 1 > capacity)
        return 0;
    memcpy(out, text, length + 1);
    return length;
}

/* GET /v1/input/keymap[?device=<id>]: the system's xkb keymap as text
   (blit_keyboard_xkb.h, ADR 0231), the same for every keyboard. The
   keyboard -- the one named, else input_keymap_device's, else none -- is
   whose repeat the headers carry. Its ETag is the SHA-256 of the text, so
   it changes exactly when the keymap does, and If-None-Match is answered
   304. Both answers carry the keyboard's
   repeat as the kernel holds it (the keyboard settings' one source):
   X-Blit-Repeat-Rate (per second) and X-Blit-Repeat-Delay (ms), 0 and 0
   for a keyboard the kernel does not autorepeat, or none. */
static void input_keymap_response(int fd, BlitRuntime *runtime, const char *request,
                                  const char *path, char *body, size_t capacity)
{
    const BlitInputDevice *device = NULL;
    const char *query = strstr(path, "device=");
    char revision[65], etag[96], extra[192 + BLIT_INPUT_ID_CAPACITY], match[512];
    size_t length;
    int rate = 0, delay = 0;

    if (query != NULL) {
        char id[BLIT_INPUT_ID_CAPACITY];
        size_t n = strcspn(query + 7, "&");
        if (n == 0 || n >= sizeof(id)) {
            send_problem(fd, 404, "Not Found", "input_device_not_found",
                         "The requested input device does not exist.");
            return;
        }
        memcpy(id, query + 7, n);
        id[n] = '\0';
        device = find_input_device_id(runtime, id);
        if (device == NULL) {
            send_problem(fd, 404, "Not Found", "input_device_not_found",
                         "The requested input device does not exist.");
            return;
        }
    } else {
        device = input_keymap_device(runtime);
    }
    length = input_keymap_of(device, body, capacity, &rate, &delay);
    if (length == 0) {
        send_problem(fd, 500, "Internal Server Error", "input_keymap_unserialisable",
                     "The keymap did not fit its response buffer.");
        return;
    }
    blit_sha256_hex(body, length, revision);
    snprintf(etag, sizeof(etag), "\"%s\"", revision);
    snprintf(extra, sizeof(extra),
             "ETag: %s\r\nX-Blit-Keymap-Device: %s\r\nX-Blit-Repeat-Rate: %d\r\n"
             "X-Blit-Repeat-Delay: %d\r\n", etag, device == NULL ? "builtin" : device->id,
             rate, delay);
    if (request_header(request, "If-None-Match:", match, sizeof(match)) &&
        (strcmp(match, "*") == 0 || strstr(match, revision) != NULL)) {
        send_http_with(fd, 304, "Not Modified", "text/plain; charset=utf-8", "no-cache", extra, "");
        return;
    }
    send_http_with(fd, 200, "OK", "text/plain; charset=utf-8", "no-cache", extra, body);
}

/* ---- the keyboards (ADR 0231 step 2): the list, the current one ---- */

/* The list as `{"keyboards":[{"layout","variant","name"},...],"current":n}`. */
static size_t keyboards_json(char *out, size_t capacity)
{
    size_t used = 0;
    int i;
    out[0] = '\0';
    json_appendf(out, capacity, &used, "{\"keyboards\":[");
    for (i = 0; i < blit_keyboard_count; ++i) {
        char name[256], escaped[512];
        blit_keyboard_description(blit_keyboards[i].layout, blit_keyboards[i].variant, name,
                                  sizeof(name));
        json_escape(name, escaped, sizeof(escaped));
        json_appendf(out, capacity, &used, "%s{\"layout\":\"%s\",\"variant\":\"%s\",\"name\":\"%s\"}",
                     i ? "," : "", blit_keyboards[i].layout, blit_keyboards[i].variant, escaped);
    }
    json_appendf(out, capacity, &used, "],\"current\":%d}", blit_keyboard_current);
    return used;
}

/* The settings document's `keyboards`, `{"list":[{"layout","variant"}],
   "current":n}`, when the list is other than `us` alone or another than
   the first is current; 0 (nothing to keep) otherwise. */
static size_t keyboards_settings_json(char *out, size_t capacity)
{
    size_t used = 0;
    int i;
    out[0] = '\0';
    if (!blit_keyboards_configured && blit_keyboard_current == 0)
        return 0;
    json_appendf(out, capacity, &used, "{\"list\":[");
    for (i = 0; i < blit_keyboard_count; ++i)
        json_appendf(out, capacity, &used, "%s{\"layout\":\"%s\",\"variant\":\"%s\"}", i ? "," : "",
                     blit_keyboards[i].layout, blit_keyboards[i].variant);
    json_appendf(out, capacity, &used, "],\"current\":%d}", blit_keyboard_current);
    return used;
}

/* `object`'s list under `list_key` (each {"layout","variant"[,"name"]})
   and its "current". Returns 0 with `problem` for a malformed one. */
static int keyboards_parse(const char *object, const char *list_key,
                           char layouts[][BLIT_KEYBOARD_NAME], char variants[][BLIT_KEYBOARD_NAME],
                           int *n, int *current, int *has_list, int *has_current,
                           char *problem, size_t capacity)
{
    static const char *const writable[] = { "layout", "variant", "name" };
    static char entry[1024];
    const char *p = json_key_cursor(object, list_key);
    *n = 0;
    *has_list = p != NULL;
    *has_current = json_key_cursor(object, "current") != NULL;
    if (*has_current && !json_int(object, "current", current)) {
        snprintf(problem, capacity, "current must be an integer");
        return 0;
    }
    if (p == NULL)
        return 1;
    while (*p && *p != '[') {
        if (*p == '{' || *p == '"' ) {
            if (*p == '{') break;
        }
        ++p;
    }
    if (*p != '[') {
        snprintf(problem, capacity, "%s must be an array of keyboards", list_key);
        return 0;
    }
    ++p;
    for (;;) {
        const char *rejected;
        while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\r' || *p == '\t') ++p;
        if (*p == ']') break;
        if (*p != '{' || *n >= BLIT_KEYBOARDS_MAX || !json_object_slice(p, entry, sizeof(entry))) {
            snprintf(problem, capacity, "%s must be an array of at most %d objects",
                     list_key, BLIT_KEYBOARDS_MAX);
            return 0;
        }
        p += strlen(entry);
        rejected = json_rejected_property(entry, writable, 3);
        if (rejected != NULL) {
            snprintf(problem, capacity, "a keyboard carries \"%s\"; it has layout and variant",
                     rejected);
            return 0;
        }
        if (!json_string(entry, "layout", layouts[*n], BLIT_KEYBOARD_NAME)) {
            snprintf(problem, capacity, "keyboard %d has no layout", *n);
            return 0;
        }
        if (!json_string(entry, "variant", variants[*n], BLIT_KEYBOARD_NAME))
            variants[*n][0] = '\0';
        ++*n;
    }
    if (*n == 0) {
        snprintf(problem, capacity, "%s must name at least one keyboard", list_key);
        return 0;
    }
    return 1;
}

/* The current keyboard or the list changed: blit-compositor's routes told
   the new keymap (and Blit's modifiers on it), the input stream told which
   keyboard is current, the settings kept. */
static void keyboards_changed(BlitRuntime *runtime)
{
    char event[512], name[256], escaped[512];
    BlitKeyboard *k = &blit_keyboards[blit_keyboard_current];
    frame_input_keymap_changed(runtime);
    blit_keyboard_description(k->layout, k->variant, name, sizeof(name));
    json_escape(name, escaped, sizeof(escaped));
    snprintf(event, sizeof(event),
             "{\"type\":\"keyboard\",\"current\":%d,\"layout\":\"%s\",\"variant\":\"%s\","
             "\"name\":\"%s\"}", blit_keyboard_current, k->layout, k->variant, escaped);
    broadcast_stream(runtime, event, BLIT_STREAM_INPUT);
    frame_keyboards_changed(runtime);
    settings_mark_dirty(runtime);
}

/* The settings document's `keyboards` applied (at start, and when a
   document replaces it): none is `us` alone. A list that does not compile
   is said and the list in use kept. `news` tells routes and the stream
   when it changed (not at start: nothing is listening). */
static void settings_apply_keyboards(BlitRuntime *runtime, int news)
{
    static char object[4096];
    static char layouts[BLIT_KEYBOARDS_MAX][BLIT_KEYBOARD_NAME], variants[BLIT_KEYBOARDS_MAX][BLIT_KEYBOARD_NAME];
    char problem[256];
    const char *cursor = runtime->settings_document[0] ?
        json_key_cursor(runtime->settings_document, "keyboards") : NULL;
    int n = 0, current = 0, has_list = 0, has_current = 0, ok;
    int before_count = blit_keyboard_count, before_current = blit_keyboard_current;
    char before[BLIT_KEYBOARD_NAME * 2 + 1];
    snprintf(before, sizeof(before), "%s %s", blit_keyboards[before_current].layout,
             blit_keyboards[before_current].variant);
    if (cursor == NULL || !json_object_slice(cursor, object, sizeof(object))) {
        if (!blit_keyboards_configured && blit_keyboard_current == 0)
            return;
        ok = blit_keyboards_default(problem, sizeof(problem));
    } else if (!keyboards_parse(object, "list", layouts, variants, &n, &current, &has_list,
                                &has_current, problem, sizeof(problem)) || !has_list) {
        if (!has_list) snprintf(problem, sizeof(problem), "keyboards: no list");
        ok = 0;
    } else {
        /* ADR 0233: an input method's keyboard whose data is not installed
           (hibr-ime removed) is set aside, said once, and the rest of the
           list kept -- not the whole list lost to US. */
        int i, kept = 0, cur = has_current ? current : 0, new_cur = 0;
        for (i = 0; i < n; ++i) {
            const char *method = blit_keyboard_method(layouts[i], variants[i]);
            if (method && !blit_keyboard_method_installed(method)) {
                char said[160];
                snprintf(said, sizeof(said), "keyboard %s %s set aside: its input method's data is not installed",
                         layouts[i], variants[i]);
                fprintf(stderr, "blit: %s\n", said);
                diagnostic_log(runtime, "warning", "keyboard_set_aside", said);
                continue;
            }
            if (i == cur) new_cur = kept;
            if (kept != i) {
                memcpy(layouts[kept], layouts[i], BLIT_KEYBOARD_NAME);
                memcpy(variants[kept], variants[i], BLIT_KEYBOARD_NAME);
            }
            ++kept;
        }
        ok = kept > 0 ? blit_keyboards_set(layouts, variants, kept, new_cur, problem, sizeof(problem))
                      : blit_keyboards_default(problem, sizeof(problem));
    }
    if (!ok) {
        fprintf(stderr, "blit: stored keyboards not applied: %s\n", problem);
        diagnostic_log(runtime, "warning", "keyboards_not_applied", problem);
        return;
    }
    if (news) {
        char after[BLIT_KEYBOARD_NAME * 2 + 1];
        snprintf(after, sizeof(after), "%s %s", blit_keyboards[blit_keyboard_current].layout,
                 blit_keyboards[blit_keyboard_current].variant);
        if (before_count != blit_keyboard_count || before_current != blit_keyboard_current ||
            strcmp(before, after) != 0)
            keyboards_changed(runtime);
        else
            frame_input_keymap_changed(runtime);
    }
}

/* The system's keyboards (rules/evdev.lst): the layouts, or with
   ?layout=<name> that layout's variants. */
static void keyboards_available_json(const char *layout, char *out, size_t capacity)
{
    char line[512], *name, *text, *ignored;
    int section = 0, first = 1;
    size_t used = 0;
    size_t n = layout ? strlen(layout) : 0;
    FILE *file = blit_xkb_rules_list();
    out[0] = '\0';
    json_appendf(out, capacity, &used, layout ? "{\"layout\":\"%s\",\"variants\":[" : "{\"layouts\":[",
                 layout ? layout : "");
    while (file && fgets(line, sizeof(line), file)) {
        char escaped[512];
        if (line[0] == '!') {
            section = strncmp(line, "! layout", 8) == 0 ? 1 : strncmp(line, "! variant", 9) == 0 ? 2 : 0;
            continue;
        }
        if (!blit_xkb_list_line(line, &name, &ignored, &text))
            continue;
        if (layout == NULL && section == 1) {
            json_escape(text, escaped, sizeof(escaped));
            json_appendf(out, capacity, &used, "%s{\"layout\":\"%s\",\"name\":\"%s\"}",
                         first ? "" : ",", name, escaped);
            first = 0;
        } else if (layout != NULL && section == 2 && strncmp(text, layout, n) == 0 &&
                   text[n] == ':' && text[n + 1] == ' ') {
            json_escape(text + n + 2, escaped, sizeof(escaped));
            json_appendf(out, capacity, &used, "%s{\"variant\":\"%s\",\"name\":\"%s\"}",
                         first ? "" : ",", name, escaped);
            first = 0;
        }
    }
    if (file) fclose(file);
    /* ADR 0233: Arabizi, when its method's data is installed. */
    if (layout != NULL && strcmp(layout, "ara") == 0 && blit_keyboard_method_installed("arabizi")) {
        char name[256], escaped[512];
        blit_keyboard_method_name("arabizi", name, sizeof(name));
        json_escape(name, escaped, sizeof(escaped));
        json_appendf(out, capacity, &used, "%s{\"variant\":\"arabizi\",\"name\":\"%s\"}",
                     first ? "" : ",", escaped);
        first = 0;
    }
    json_appendf(out, capacity, &used, "]}");
}

/* POST /v1/input/arabizi/convert (ADR 0233): Arabizi text through the
   engine key by key, as typing gives it -- the same path delivery uses.
   {"text": "...", "tashkeel": false} -> {"text": "..."}. The text is at
   most 4096 bytes and is never logged. 503 when the engine's rules or word
   lists are missing. */
/* The Arabizi method's data, read once on first use from <root>/arabizi,
   root blit_ime_root() (hibr-ime-arabizi's /usr/share/hibr-ime); a failure is kept and reported, not retried each request. */
static ImeData *arabizi_data(const char **problem)
{
    static ImeData *data;
    static char *failed;
    static int tried;
    if (!tried) {
        tried = 1;
        data = ime_load("arabizi", blit_ime_root(), &failed);
    }
    *problem = failed ? failed : "the Arabizi engine is unavailable";
    return data;
}

static void arabizi_convert_response(int fd, const char *payload, char *body, size_t capacity)
{
    static char text[4097], escaped[32768];
    const char *problem;
    ImeData *data;
    char *out;
    int tashkeel = 0;
    if (payload == NULL || !json_string(payload, "text", text, sizeof(text)) || strlen(text) >= 4096) {
        send_problem(fd, 400, "Bad Request", "invalid_text",
                     "text: Arabizi to convert, 1 to 4095 bytes.");
        return;
    }
    (void)json_bool(payload, "tashkeel", &tashkeel);
    if ((data = arabizi_data(&problem)) == NULL) {
        send_problem(fd, 503, "Service Unavailable", "arabizi_unavailable", problem);
        return;
    }
    if ((out = ime_convert(data, text, tashkeel ? "tashkeel" : NULL)) == NULL) {
        send_problem(fd, 503, "Service Unavailable", "arabizi_unavailable", "out of memory");
        return;
    }
    json_escape(out, escaped, sizeof(escaped));
    ime_text_free(out);
    snprintf(body, capacity, "{\"text\":\"%s\",\"tashkeel\":%s}", escaped, tashkeel ? "true" : "false");
    send_http(fd, 200, "OK", "application/json", body);
}

/* GET /v1/input/keyboards: the list and the current one. PUT: a new list
   (`keyboards`, each compiled first), a new current one (`current`), or
   both; 400 for a malformed body, 422 for a keyboard the system does not
   have. GET /v1/input/keyboards/available[?layout=]: what the system has. */
static void keyboards_response(int fd, BlitRuntime *runtime, const char *method, const char *path,
                               const char *payload, char *body, size_t capacity)
{
    static char layouts[BLIT_KEYBOARDS_MAX][BLIT_KEYBOARD_NAME], variants[BLIT_KEYBOARDS_MAX][BLIT_KEYBOARD_NAME];
    char problem[256];
    int n = 0, current = 0, has_list = 0, has_current = 0;
    if (strncmp(path, "/v1/input/keyboards/available", 29) == 0) {
        const char *q = strstr(path, "layout=");
        char layout[BLIT_KEYBOARD_NAME] = "";
        if (q != NULL) {
            size_t k = 0;
            q += 7;
            while (*q && *q != '&' && k + 1 < sizeof(layout)) layout[k++] = *q++;
            layout[k] = '\0';
            if (!blit_keyboard_name_ok(layout, 0)) {
                send_problem(fd, 400, "Bad Request", "invalid_keyboard", "layout is an xkb name.");
                return;
            }
        }
        keyboards_available_json(q != NULL ? layout : NULL, body, capacity);
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
    if (strcmp(method, "PUT") == 0) {
        int before = blit_keyboard_current;
        if (payload == NULL || !keyboards_parse(payload, "keyboards", layouts, variants, &n, &current,
                                                &has_list, &has_current, problem, sizeof(problem))) {
            send_problem(fd, 400, "Bad Request", "invalid_keyboards",
                         payload == NULL ? "A JSON body is required." : problem);
            return;
        }
        if (!has_list && !has_current) {
            send_problem(fd, 400, "Bad Request", "invalid_keyboards", "keyboards or current is required.");
            return;
        }
        if (has_list) {
            if (!blit_keyboards_set(layouts, variants, n, has_current ? current : 0, problem,
                                    sizeof(problem))) {
                send_problem(fd, 422, "Unprocessable Entity", "keyboard_not_available", problem);
                return;
            }
            keyboards_changed(runtime);
        } else {
            if (current < 0 || current >= blit_keyboard_count) {
                snprintf(problem, sizeof(problem), "current: %d is not one of the %d keyboards",
                         current, blit_keyboard_count);
                send_problem(fd, 422, "Unprocessable Entity", "keyboard_not_available", problem);
                return;
            }
            if (current != before) {
                blit_keyboards_use(current);
                keyboards_changed(runtime);
            }
        }
    }
    keyboards_json(body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}


/* -1: preserve legacy encoding; 0: no bytes for this event; positive: length.
   Only advertise enhancements this physical-key path actually implements. */
/* Flag 16's text: what the key types, as legacy input would have typed it.
   A text key's is evdev_key_character's (the device keymap's level for
   Shift, AltGr and CapsLock, else the US table), the same text the legacy
   encoder sends. A keypad key types its operator always and its digit or
   point only with NumLock on, when the keypad is not a cursor block.
   Returns the length, 0 when the key types nothing. */
static int kitty_key_text(const BlitInputDevice *keyboard, unsigned short code,
                          int text_key, char *out, size_t capacity)
{
    const char *keypad;
    int length;
    if (capacity == 0) return 0;
    out[0] = '\0';
    if (text_key) return evdev_key_character(keyboard, code, out, capacity);
    switch (code) {
    case KEY_KPSLASH: keypad = "/"; break;
    case KEY_KPASTERISK: keypad = "*"; break;
    case KEY_KPMINUS: keypad = "-"; break;
    case KEY_KPPLUS: keypad = "+"; break;
    case KEY_KPEQUAL: keypad = "="; break;
    case KEY_KP0: keypad = "0"; break;
    case KEY_KP1: keypad = "1"; break;
    case KEY_KP2: keypad = "2"; break;
    case KEY_KP3: keypad = "3"; break;
    case KEY_KP4: keypad = "4"; break;
    case KEY_KP5: keypad = "5"; break;
    case KEY_KP6: keypad = "6"; break;
    case KEY_KP7: keypad = "7"; break;
    case KEY_KP8: keypad = "8"; break;
    case KEY_KP9: keypad = "9"; break;
    case KEY_KPDOT: keypad = "."; break;
    default: return 0;
    }
    if (!keyboard->num_lock && (code == KEY_KPDOT || (keypad[0] >= '0' && keypad[0] <= '9')))
        return 0;
    /* A device keymap may say what a keypad key types (a comma for the
       point, say); it is consulted first, as for any key. */
    length = evdev_key_character(keyboard, code, out, capacity);
    if (length > 0) return length;
    snprintf(out, capacity, "%s", keypad);
    return (int)strlen(out);
}

static int encode_kitty_key(const BlitSession *session,
                             const BlitInputDevice *keyboard,
                             unsigned short code, int value,
                             char *out, size_t capacity)
{
    unsigned flags = session->terminal_keyboard_flags[session->terminal_alternate ? 1 : 0];
    unsigned key = 0, modifiers;
    /* Flag 4's alternates: the shifted key and the key the same physical key
       is on the US PC-101 layout, which is evdev_us_unshifted -- the one
       table Blit has for that, since evdev codes name physical positions. */
    unsigned shifted_key = 0, base_key = 0;
    char alternates[32] = "";
    char text_field[96] = "";
    int role = input_device_modifier_role(keyboard, code);
    int modifier_key = 0, number = 0, text_key = 0;
    char final = 'u';
    size_t consumed;
    uint32_t scalar;
    int super = evdev_super_held(keyboard);
    if (!flags) return value ? -1 : 0;
    if (!value && !(flags & 2)) return 0;
    /* A modifier or lock key is the one the keymap makes it, after the
       device's role (ADR 0231): Right Alt is Right Alt in `us` and AltGr
       (ISO_Level3_Shift) where the layout says so. `none` is no key. */
    if (role == BLIT_MODIFIER_NONE) return 0;
    key = input_xkb_modifier_key(keyboard, code);
    if (key != 0) modifier_key = 1;
    else switch (code) {
    case KEY_SCROLLLOCK: key = 57359; break;
    case KEY_SYSRQ: key = 57361; break;
    case KEY_PAUSE: key = 57362; break;
    case KEY_MENU: case KEY_COMPOSE: key = 57363; break;
    case KEY_ESC: key = 27; break;
    case KEY_ENTER: key = 13; break;
    case KEY_TAB: key = 9; break;
    case KEY_BACKSPACE: key = 127; break;
    case KEY_LEFT: number = 1; final = 'D'; break;
    case KEY_RIGHT: number = 1; final = 'C'; break;
    case KEY_UP: number = 1; final = 'A'; break;
    case KEY_DOWN: number = 1; final = 'B'; break;
    case KEY_HOME: number = 1; final = 'H'; break;
    case KEY_END: number = 1; final = 'F'; break;
    case KEY_INSERT: number = 2; final = '~'; break;
    case KEY_DELETE: number = 3; final = '~'; break;
    case KEY_PAGEUP: number = 5; final = '~'; break;
    case KEY_PAGEDOWN: number = 6; final = '~'; break;
    case KEY_F1: number = 1; final = 'P'; break;
    case KEY_F2: number = 1; final = 'Q'; break;
    case KEY_F3: number = 13; final = '~'; break;
    case KEY_F4: number = 1; final = 'S'; break;
    case KEY_F5: number = 15; final = '~'; break;
    case KEY_F6: number = 17; final = '~'; break;
    case KEY_F7: number = 18; final = '~'; break;
    case KEY_F8: number = 19; final = '~'; break;
    case KEY_F9: number = 20; final = '~'; break;
    case KEY_F10: number = 21; final = '~'; break;
    case KEY_F11: number = 23; final = '~'; break;
    case KEY_F12: number = 24; final = '~'; break;
    case KEY_KP0: key = 57399; break;
    case KEY_KP1: key = 57400; break;
    case KEY_KP2: key = 57401; break;
    case KEY_KP3: key = 57402; break;
    case KEY_KP4: key = 57403; break;
    case KEY_KP5: key = 57404; break;
    case KEY_KP6: key = 57405; break;
    case KEY_KP7: key = 57406; break;
    case KEY_KP8: key = 57407; break;
    case KEY_KP9: key = 57408; break;
    case KEY_KPDOT: key = 57409; break;
    case KEY_KPSLASH: key = 57410; break;
    case KEY_KPASTERISK: key = 57411; break;
    case KEY_KPMINUS: key = 57412; break;
    case KEY_KPPLUS: key = 57413; break;
    case KEY_KPENTER: key = 57414; break;
    case KEY_KPEQUAL: key = 57415; break;
    default:
        if (code >= KEY_F13 && code <= KEY_F24) key = 57376 + code - KEY_F13;
        else {
            /* The key's own character on its plain and Shift levels in the
               keymap (ADR 0231); the base key stays the US key at the same
               position, kitty's base layout. */
            uint32_t plain = input_xkb_level(keyboard, code, 0);
            int us = code >= BLIT_KEY_TABLE_FIRST && code <= BLIT_KEY_TABLE_LAST;
            if (plain >= 32 && plain != 127 && !(plain >= 128 && plain < 160)) {
                key = plain;
                shifted_key = input_xkb_level(keyboard, code, 1);
            }
            if (code == KEY_SPACE) base_key = 32;
            else if (us) base_key = (unsigned char)evdev_us_unshifted[code - BLIT_KEY_TABLE_FIRST];
            text_key = key != 0;
        }
        break;
    }
    if (!keyboard->num_lock) {
        switch (code) {
        case KEY_KP0: key = 57425; break;
        case KEY_KP1: key = 57424; break;
        case KEY_KP2: key = 57420; break;
        case KEY_KP3: key = 57422; break;
        case KEY_KP4: key = 57417; break;
        case KEY_KP5: key = 0; number = 1; final = 'E'; break;
        case KEY_KP6: key = 57418; break;
        case KEY_KP7: key = 57423; break;
        case KEY_KP8: key = 57419; break;
        case KEY_KP9: key = 57421; break;
        case KEY_KPDOT: key = 57426; break;
        default: break;
        }
    }
    if (modifier_key && !(flags & 8)) return 0;
    /* Preserve the three recovery keys without all-key reporting. */
    if (!(flags & 8) && (code == KEY_ENTER || code == KEY_TAB || code == KEY_BACKSPACE))
        return value ? -1 : 0;
    if (key == 0 && number == 0) return 0;
    /* Event-type reporting does not turn plain text into CSI on its own. */
    if (!(flags & 8) && key >= 32 && key < 57344 &&
        !keyboard->ctrl && !keyboard->alt && !super) return value ? -1 : 0;
    if (!(flags & (1|8)) && !super && !((flags & 2) && value != 1)) return value ? -1 : 0;
    modifiers = 1u + (keyboard->shift ? 1u : 0u) +
        (keyboard->alt ? 2u : 0u) + (keyboard->ctrl ? 4u : 0u) + (super ? 8u : 0u);
    if (flags & 8) modifiers += (keyboard->caps_lock ? 64u : 0u) + (keyboard->num_lock ? 128u : 0u);
    /* Kitty's `key:shifted:base`: the shifted key only while Shift is held,
       each field left out when it is the key itself, an empty shifted field
       kept so the base stays third. Text keys only: functional keys have no
       alternates. */
    if ((flags & 4) && text_key) {
        if (!keyboard->shift || shifted_key == key) shifted_key = 0;
        if (base_key == key) base_key = 0;
        if (shifted_key && base_key)
            snprintf(alternates, sizeof(alternates), ":%u:%u", shifted_key, base_key);
        else if (shifted_key)
            snprintf(alternates, sizeof(alternates), ":%u", shifted_key);
        else if (base_key)
            snprintf(alternates, sizeof(alternates), "::%u", base_key);
    }
    /* Flag 16, report associated text (with flag 8; undefined without it):
       a press or repeat that types text carries it as a third field, its
       code points joined by colons -- the text a program reading flag 8
       cannot work out from the key, such as AltGr's level on a non-US
       layout. Ctrl, Alt or Super held means the key is a chord and types
       nothing; a release types nothing; control characters are not text. */
    if ((flags & 24) == 24 && value != 0 && final == 'u' &&
        !keyboard->ctrl && !keyboard->alt && !super) {
        char typed[32];
        int typed_length = kitty_key_text(keyboard, code, text_key, typed, sizeof(typed));
        size_t at = 0, used = 0;
        while (typed_length > 0 && at < (size_t)typed_length) {
            if (!utf8_decode((const unsigned char *)typed + at, (size_t)typed_length - at,
                             &consumed, &scalar) || scalar < 32 || scalar == 127 ||
                (scalar >= 128 && scalar < 160)) {
                used = 0;
                break;
            }
            used += (size_t)snprintf(text_field + used, sizeof(text_field) - used, "%s%u",
                                     used ? ":" : ";", (unsigned)scalar);
            if (used >= sizeof(text_field)) { used = 0; break; }
            at += consumed;
        }
        text_field[used] = '\0';
    }
    if ((flags & 2) && value != 1)
        return snprintf(out, capacity, "\033[%u%s;%u:%d%s%c", key ? key : (unsigned)number,
                        alternates, modifiers, value == 2 ? 2 : 3, text_field, final);
    return snprintf(out, capacity, "\033[%u%s;%u%s%c", key ? key : (unsigned)number, alternates,
                    modifiers, text_field, final);
}

/* Returns 1 when the key was written to a session PTY and 0 when it was
   not, so the caller can count delivered against undelivered presses. */
static int send_evdev_key(BlitRuntime *runtime, unsigned short code, int value)
{
    BlitSession *session = keyboard_target(runtime);
    BlitInputDevice *keyboard = keyboard_state(runtime);
    char sequence[64];
    int length = 0;
    int modifier = evdev_modifier_parameter(keyboard);
    int control_byte = 0;
    /* A key xterm spells as a control sequence: `final` is its last
       character, `number` the parameter of the CSI n ~ forms, and `ss3` marks
       the ones that use SS3 rather than CSI when unmodified. */
    char final = '\0';
    char character[8];
    int character_length;
    int number = 0;
    int ss3 = 0;
    if (session == NULL || session->pty_fd < 0) return 0;
    /* ADR 0057: an owned surface is not an interactive terminal. The key
       already reaches the owner over the input stream (ADR 0034); writing
       it to the PTY as well gets it echoed back by the line discipline and
       rendered into the surface the owner is drawing, and turns Page
       Up/Down into scrollback navigation that replaces the owner's content
       with terminal history. The caller broadcasts the stream event after
       this returns, so the key is not lost. */
    if (session_surface_is_owner_authored(session)) return 0;
    length = encode_kitty_key(session, keyboard, code, value, sequence, sizeof(sequence));
    if (length >= 0) {
        if (!length || length >= (int)sizeof(sequence)) return 0;
        terminal_scrollback_show_live(find_surface_id(runtime, session->id));
        return write_input_bytes(session, sequence, (size_t)length,
                                 &runtime->diagnostic_input_keys_dropped);
    }
    if (!value) return 0;
    character_length = evdev_key_character(keyboard, code, character,
                                           sizeof(character));
    if (keyboard->ctrl && evdev_control_byte(code, &control_byte)) {
        sequence[0] = (char)control_byte;
        length = 1;
    } else if (keyboard->ctrl && code >= BLIT_KEY_TABLE_FIRST && code <= BLIT_KEY_TABLE_LAST &&
               evdev_us_unshifted[code - BLIT_KEY_TABLE_FIRST] >= 'a' &&
               evdev_us_unshifted[code - BLIT_KEY_TABLE_FIRST] <= 'z') {
        /* Control plus a letter key is that letter's control byte, by the
           base key -- the US key at the same position -- so Ctrl+C is 0x03
           in every layout, Arabic included, as a terminal program expects
           (ADR 0231). */
        sequence[0] = (char)(evdev_us_unshifted[code - BLIT_KEY_TABLE_FIRST] - 'a' + 1);
        length = 1;
    } else if (character_length > 0) {
        /* A keymap level is UTF-8 and may be more than one byte. */
        memcpy(sequence, character, (size_t)character_length);
        length = character_length;
    } else if ((code == KEY_KP0 || code == KEY_KP1 || code == KEY_KP2 ||
                code == KEY_KP3 || code == KEY_KP4 || code == KEY_KP5 ||
                code == KEY_KP6 || code == KEY_KP7 || code == KEY_KP8 ||
                code == KEY_KP9 || code == KEY_KPDOT) &&
               !keyboard->num_lock) {
        /* With NumLock off the keypad is a cursor and editing block, which is
           what the keycaps say and what it did on a VT. */
        switch (code) {
        case KEY_KP8: final = 'A'; ss3 = session->terminal_application_cursor; break;
        case KEY_KP2: final = 'B'; ss3 = session->terminal_application_cursor; break;
        case KEY_KP6: final = 'C'; ss3 = session->terminal_application_cursor; break;
        case KEY_KP4: final = 'D'; ss3 = session->terminal_application_cursor; break;
        case KEY_KP7: final = 'H'; ss3 = session->terminal_application_cursor; break;
        case KEY_KP1: final = 'F'; ss3 = session->terminal_application_cursor; break;
        case KEY_KP5: number = 0; final = 'E'; break;   /* Begin */
        case KEY_KP9: number = 5; final = '~'; break;   /* Page Up */
        case KEY_KP3: number = 6; final = '~'; break;   /* Page Down */
        case KEY_KP0: number = 2; final = '~'; break;   /* Insert */
        default: number = 3; final = '~'; break;        /* KPDOT: Delete */
        }
    } else if (code == KEY_KP0 || code == KEY_KP1 || code == KEY_KP2 ||
               code == KEY_KP3 || code == KEY_KP4 || code == KEY_KP5 ||
               code == KEY_KP6 || code == KEY_KP7 || code == KEY_KP8 ||
               code == KEY_KP9) {
        int digit = code == KEY_KP0 ? 0 : code == KEY_KP1 ? 1 :
            code == KEY_KP2 ? 2 : code == KEY_KP3 ? 3 : code == KEY_KP4 ? 4 :
            code == KEY_KP5 ? 5 : code == KEY_KP6 ? 6 : code == KEY_KP7 ? 7 :
            code == KEY_KP8 ? 8 : 9;
        if (session->terminal_application_keypad) {
            sequence[0] = '\033'; sequence[1] = 'O';
            sequence[2] = (char)('p' + digit);
            length = 3;
        } else {
            sequence[0] = (char)('0' + digit);
            length = 1;
        }
    } else if (code == KEY_KPENTER || code == KEY_KPPLUS ||
               code == KEY_KPMINUS || code == KEY_KPASTERISK ||
               code == KEY_KPSLASH || code == KEY_KPDOT) {
        if (session->terminal_application_keypad) {
            sequence[0] = '\033'; sequence[1] = 'O';
            sequence[2] = code == KEY_KPENTER ? 'M' :
                code == KEY_KPPLUS ? 'k' : code == KEY_KPMINUS ? 'm' :
                code == KEY_KPASTERISK ? 'j' : code == KEY_KPSLASH ? 'o' : 'n';
            length = 3;
        } else {
            sequence[0] = code == KEY_KPENTER ? '\r' :
                code == KEY_KPPLUS ? '+' : code == KEY_KPMINUS ? '-' :
                code == KEY_KPASTERISK ? '*' : code == KEY_KPSLASH ? '/' : '.';
            length = 1;
        }
    } else if (code == KEY_ENTER) {
        sequence[0] = '\r'; length = 1;
    } else if (code == KEY_BACKSPACE) {
        sequence[0] = 0x7f; length = 1;
    } else if (code == KEY_TAB) {
        /* Shift+Tab is a back-tab, which has its own sequence rather than
           being a tab with a modifier parameter. */
        if (keyboard->shift)
            final = 'Z';
        else {
            sequence[0] = '\t';
            length = 1;
        }
    } else if (code == KEY_ESC) {
        sequence[0] = 0x1b; length = 1;
    } else if (code == KEY_HOME || code == KEY_END) {
        final = code == KEY_HOME ? 'H' : 'F';
        ss3 = session->terminal_application_cursor;
    } else if (code == KEY_INSERT || code == KEY_DELETE ||
               code == KEY_PAGEUP || code == KEY_PAGEDOWN) {
        number = code == KEY_INSERT ? 2 : code == KEY_DELETE ? 3 :
            code == KEY_PAGEUP ? 5 : 6;
        final = '~';
    } else if (code == KEY_KPCOMMA || code == KEY_KPEQUAL ||
               code == KEY_KPLEFTPAREN || code == KEY_KPRIGHTPAREN) {
        sequence[0] = code == KEY_KPCOMMA ? ',' :
            code == KEY_KPEQUAL ? '=' :
            code == KEY_KPLEFTPAREN ? '(' : ')';
        length = 1;
    } else if (code == KEY_MENU || code == KEY_COMPOSE) {
        number = 29;
        final = '~';
    } else if (code >= KEY_F13 && code <= KEY_F20) {
        static const int high_function_numbers[] = {
            25, 26, 28, 29, 31, 32, 33, 34
        };
        number = high_function_numbers[code - KEY_F13];
        final = '~';
    } else if (code >= KEY_F1 && code <= KEY_F10) {
        /* F1-F10 are contiguous evdev codes; F11 and F12 are not, and are
           nineteen codes further along with the keypad and the lock keys in
           between. Treating KEY_F1..KEY_F12 as one range indexed a
           twelve-entry table with up to 29, which read past it. */
        if (code <= KEY_F4) {
            /* F1-F4 are SS3 P..S unmodified and CSI 1;M P..S with a
               modifier, which is why they need the descriptor rather than a
               literal table. */
            final = (char)('P' + (code - KEY_F1));
            ss3 = 1;
        } else {
            static const int function_numbers[] = { 15, 17, 18, 19, 20, 21 };
            number = function_numbers[code - KEY_F5];
            final = '~';
        }
    } else if (code == KEY_F11 || code == KEY_F12) {
        number = code == KEY_F11 ? 23 : 24;
        final = '~';
    } else if (code == KEY_UP || code == KEY_DOWN || code == KEY_LEFT ||
               code == KEY_RIGHT) {
        final = code == KEY_UP ? 'A' : code == KEY_DOWN ? 'B' :
            code == KEY_RIGHT ? 'C' : 'D';
        ss3 = session->terminal_application_cursor;
    }
    /* Build the control sequence, carrying the modifier parameter.  Without
       this every modified cursor key, function key and editing key reached the
       application as its unmodified self: Ctrl+Right was Right. */
    if (final == 'Z') {
        length = (int)snprintf(sequence, sizeof(sequence), "\033[Z");
    } else if (final == '~') {
        length = modifier > 1 ?
            (int)snprintf(sequence, sizeof(sequence), "\033[%d;%d~", number,
                          modifier) :
            (int)snprintf(sequence, sizeof(sequence), "\033[%d~", number);
    } else if (final != '\0') {
        length = modifier > 1 ?
            (int)snprintf(sequence, sizeof(sequence), "\033[1;%d%c", modifier,
                          final) :
            (int)snprintf(sequence, sizeof(sequence), "\033%c%c",
                          ss3 ? 'O' : '[', final);
    }
    if (length > 0) {
        /* Meta-sends-escape applies to a literal character.  A control
           sequence already carries Alt in its modifier parameter, and
           prefixing it as well produced an ESC followed by an unmodified
           key -- which is how Alt+Left arrived as a bare Left. */
        if (keyboard->alt && final == '\0' && sequence[0] != 0x1b &&
            length < (int)sizeof(sequence) - 1) {
            memmove(sequence + 1, sequence, (size_t)length);
            sequence[0] = 0x1b;
            ++length;
        }
        terminal_scrollback_show_live(find_surface_id(runtime, session->id));
        if (!write_input_bytes(session, sequence, (size_t)length,
                               &runtime->diagnostic_input_keys_dropped))
            return 0;
    }
    return length > 0;
}

/* One physical key event: the modifier state, the counters, the PTY write and
   the stream broadcast. A real device and POST /v1/input/inject share this, so
   an injected key cannot take a different path from a real one -- which is the
   only thing that makes injection worth having. */
/* Every modifier the chord names has to be held on the keyboard the key came
   from. Per keyboard, not pooled, for the reason evdev_sync_modifiers gives:
   Control held on one keyboard says nothing about a key pressed on another,
   and a chord that accepted that would fire on a stray combination.

   Only the modifiers the server actually tracks can be named. Meta is not one
   of them -- evdev_refresh_modifiers does not derive it -- so the API refuses
   it rather than accepting a chord that could never match. */
static int shutdown_chord_held(const BlitRuntime *runtime,
                               const BlitInputDevice *keyboard)
{
    unsigned wanted = runtime->shutdown_key_modifiers;

    if (keyboard == NULL)
        return 0;
    if ((wanted & (1u << BLIT_MODIFIER_CTRL)) && !keyboard->ctrl)
        return 0;
    if ((wanted & (1u << BLIT_MODIFIER_ALT)) && !keyboard->alt)
        return 0;
    if ((wanted & (1u << BLIT_MODIFIER_SHIFT)) && !keyboard->shift)
        return 0;
    if ((wanted & (1u << BLIT_MODIFIER_ALTGR)) && !keyboard->altgr)
        return 0;
    return 1;
}

static size_t shutdown_key_json(const BlitRuntime *runtime, char *body,
                                size_t capacity)
{
    size_t used = 0;
    int role;
    int first = 1;

    json_appendf(body, capacity, &used,
                 "{\"enabled\":%s,\"code\":%d,\"modifiers\":[",
                 runtime->shutdown_key_enabled ? "true" : "false",
                 runtime->shutdown_key_code);
    for (role = BLIT_MODIFIER_SHIFT; role <= BLIT_MODIFIER_ALTGR; ++role)
        if (runtime->shutdown_key_modifiers & (1u << role)) {
            json_appendf(body, capacity, &used, "%s\"%s\"",
                         first ? "" : ",", input_modifier_role_name(role));
            first = 0;
        }
    json_appendf(body, capacity, &used, "]}");
    return used;
}

static void dispatch_evdev_key_event(BlitRuntime *runtime,
                                     const struct input_event *event,
                                     const char *device_id)
{
    int modifier_only = 0;
    /* The keyboard this event came from: its held set, its locks and its
       layout. The source is set for every keyboard drain and every keyed
       injection, so the fallback is reached only when the device table is
       full. */
    BlitInputDevice *keyboard = keyboard_state(runtime);

    int role, logical;

    if (event->type != EV_KEY)
        return;
    /* ADR 0228: a press on another keyboard makes it the keymap's default,
       and blit-compositor is told before the key reaches it. */
    if (event->value == 1 && runtime->input_source != NULL &&
        input_device_supports(runtime->input_source, BLIT_INPUT_KIND_KEYBOARD) &&
        strcmp(runtime->keymap_device_id, runtime->input_source->id) != 0) {
        const BlitInputDevice *before = input_keymap_device(runtime);
        snprintf(runtime->keymap_device_id, sizeof(runtime->keymap_device_id), "%s",
                 runtime->input_source->id);
        if (input_keymap_device(runtime) != before)
            frame_input_keymap_changed(runtime);
    }
    /* ADR 0231: the keyboard's xkb state told first (its roles applied, a
       logical key once however many physical keys hold it), then the held
       set. `logical` is what a compositor is told, -1 when nothing changed
       for it. Autorepeat changes neither. */
    logical = event->value != 2 ?
        input_device_xkb_key(keyboard, event->code, event->value != 0) : -1;
    if (event->value != 2)
        evdev_key_set_held(keyboard, event->code, event->value != 0);
    /* ADR 0231 step 3: a press or repeat through the keyboard's compose
       state, once, before anything reads what the key types. */
    if (event->value != 0)
        input_device_compose_feed(keyboard, event->code);
    /* K_OFF leaves VT switching to the owner. Recovery uses physical key
       identities on THIS keyboard, not application remaps or API injection. */
    if (blit_vt_owned() && device_id &&
        strcmp(device_id, "evdev-keyboard") == 0) {
        int number = event->code >= KEY_F1 && event->code <= KEY_F10 ?
            event->code - KEY_F1 + 1 :
            event->code == KEY_F11 ? 11 : event->code == KEY_F12 ? 12 : 0;
        if (keyboard->console_switch_key == event->code) {
            if (event->value == 0) keyboard->console_switch_key = 0;
            return;
        }
        if (number && event->value == 1 &&
            (evdev_key_is_held(keyboard, KEY_LEFTCTRL) ||
             evdev_key_is_held(keyboard, KEY_RIGHTCTRL)) &&
            evdev_key_is_held(keyboard, KEY_LEFTALT)) {
            keyboard->console_switch_key = event->code;
            if (blit_vt_switch(number) < 0)
                diagnostic_log(runtime, "error", "console_switch_failed", strerror(errno));
            return;
        }
    }
    /* Before anything else does something with this key. On press only: a
       chord that also fired on release would stop the server twice, and on
       autorepeat it would fire for as long as the operator held it. */
    if (event->value == 1 && runtime->shutdown_key_enabled &&
        runtime->shutdown_key_code > 0 &&
        event->code == (unsigned short)runtime->shutdown_key_code &&
        shutdown_chord_held(runtime, keyboard)) {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "code=%d device=%s; stopping the server", event->code,
                 device_id != NULL ? device_id : "unknown");
        fprintf(stderr, "blit: shutdown key pressed: %s\n", detail);
        diagnostic_log(runtime, "warning", "shutdown_key_pressed", detail);
        blit_running = 0;
        return;
    }
    /* ADR 0228: the key, press and release, to a live input route (the
       compositor makes its own repeats), as the keymap reads it -- the
       logical key, with this keyboard's modifiers after it (ADR 0231). The
       session still gets it. */
    if (frame_input_routes && logical >= 0)
        frame_input_key(runtime, keyboard, event->code, (unsigned int)logical, event->value != 0);
    /* Issue #66. The remap decides what this code *is*, and takes precedence
       over what the code would otherwise mean: a CapsLock remapped to Control
       must not also toggle CapsLock. A code with a role never reaches the
       keymap, because a modifier is not a character and no keymap entry could
       have expressed one. */
    /* The state above has already held the modifier or toggled the lock.
       A key with a role is a modifier (or, `none`, nothing), and so is a
       key the keymap makes one: neither types. */
    role = input_device_modifier_role(keyboard, event->code);
    if (role != BLIT_MODIFIER_UNMAPPED ||
        input_xkb_modifier_key(keyboard, event->code) != 0)
        modifier_only = 1;
    if (event->value != 0) {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "code=%u value=%d shift=%d ctrl=%d alt=%d super=%d device=%s",
                 (unsigned int)event->code, event->value,
                 keyboard->shift, keyboard->ctrl, keyboard->alt, evdev_super_held(keyboard),
                 device_id != NULL ? device_id : "evdev-keyboard");
        diagnostic_trace(runtime, "keyboard_key", detail);
        if (getenv("BLIT_TRACE_KEYS") != NULL)
            fprintf(stderr, "blit: key %s\n", detail);
        /* A legacy modifier press is not a key for counting purposes: it produces no
           bytes, so calling it undelivered made the counter that distinguishes
           a dead input path from an owned surface (ADR 0057) tick on every
           Shift press of an ordinary terminal. */
        if (!modifier_only) {
            ++runtime->diagnostic_evdev_keyboard_key_presses;
            /* Delivered means the key was written to a session PTY.  An owned
               surface takes its input from the stream instead (ADR 0057), so
               undelivered is the expected state for a desktop and a fault for
               an ordinary terminal. */
            if (send_evdev_key(runtime, event->code, event->value))
                ++runtime->diagnostic_evdev_keyboard_keys_delivered;
            else
                ++runtime->diagnostic_evdev_keyboard_keys_undelivered;
        }
    }
    if (event->value == 0)
        send_evdev_key(runtime, event->code, event->value);
    else if (modifier_only) {
        /* Negotiated all-key mode is the exception: a logical modifier now
           produces bytes. Never pass a remapped printable modifier to the
           legacy text encoder. */
        BlitSession *target = keyboard_target(runtime);
        if (target &&
            (target->terminal_keyboard_flags[target->terminal_alternate ? 1 : 0] & 8) &&
            send_evdev_key(runtime, event->code, event->value)) {
            ++runtime->diagnostic_evdev_keyboard_key_presses;
            ++runtime->diagnostic_evdev_keyboard_keys_delivered;
        }
    }
    {
        char input_event[384];
        char text[8];
        char escaped_text[32];
        char text_field[64];
        int text_length = 0;
        BlitSession *target = keyboard_target(runtime);
        text_field[0] = '\0';
        if (event->value != 0 && !modifier_only)
            text_length = evdev_key_character(keyboard, event->code, text,
                                              sizeof(text));
        if (text_length > 0) {
            json_escape(text, escaped_text, sizeof(escaped_text));
            snprintf(text_field, sizeof(text_field), ",\"text\":\"%s\"",
                     escaped_text);
        }
        snprintf(input_event, sizeof(input_event),
                 "{\"type\":\"input\",\"session_id\":\"session-%llu\","
                 "\"device_id\":\"%s\",\"event\":{"
                 "\"kind\":\"key\",\"time_us\":%llu,\"code\":%u,\"pressed\":%s,"
                 "\"repeat\":%s,\"shift\":%s,\"ctrl\":%s,\"alt\":%s,\"super\":%s%s}}",
                 target != NULL ? target->id : 0ULL,
                 device_id != NULL ? device_id : "evdev-keyboard",
                 (unsigned long long)monotonic_us(),
                 (unsigned int)event->code, event->value != 0 ? "true" : "false",
                 event->value == 2 ? "true" : "false",
                 keyboard->shift ? "true" : "false",
                 keyboard->ctrl ? "true" : "false",
                 keyboard->alt ? "true" : "false",
                 evdev_super_held(keyboard) ? "true" : "false", text_field);
        broadcast_stream(runtime, input_event, BLIT_STREAM_INPUT);
    }
}

static int evdev_code_is_modifier(int code)
{
    switch (code) {
    case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT:
    case KEY_LEFTCTRL: case KEY_RIGHTCTRL:
    case KEY_LEFTALT: case KEY_RIGHTALT:
    case KEY_LEFTMETA: case KEY_RIGHTMETA:
        return 1;
    default:
        return 0;
    }
}

static void service_evdev_keyboard(BlitRuntime *runtime)
{
    struct input_event event;
    ssize_t received;
    int device_index;
    for (device_index = 0; device_index < runtime->evdev_keyboard_count;
         ++device_index) {
        int device_lost = 0;
        int serviced = 0;
        if (runtime->evdev_keyboard_fds[device_index] < 0) continue;
        runtime->input_source = input_device_for_slot(runtime,
            runtime->evdev_keyboard_paths, device_index);
        while (serviced < BLIT_EVDEV_SERVICE_BUDGET &&
               (received = read(runtime->evdev_keyboard_fds[device_index],
                                &event, sizeof(event))) ==
               (ssize_t)sizeof(event)) {
            ++serviced;
            if (!native_console_accepts_event(runtime, &event)) continue;
            uint64_t input_started_us = monotonic_us();
            ++runtime->diagnostic_evdev_keyboard_events;
            if (runtime->input_source != NULL)
                ++runtime->input_source->events;
            runtime->diagnostic_last_evdev_keyboard_event_us = input_started_us;
            snprintf(runtime->diagnostic_last_evdev_keyboard_path,
                     sizeof(runtime->diagnostic_last_evdev_keyboard_path), "%s",
                     runtime->evdev_keyboard_paths[device_index]);
            snprintf(runtime->diagnostic_last_evdev_keyboard_device_id,
                     sizeof(runtime->diagnostic_last_evdev_keyboard_device_id),
                     "%s", runtime->input_source != NULL ?
                         runtime->input_source->id : "");
            runtime->diagnostic_last_evdev_keyboard_device_present =
                runtime->input_source != NULL &&
                runtime->input_source->present;
            if (event.type != EV_KEY) continue;
            /* A key typed, held or repeating, pauses the touchpads
               (ADR 0193). Modifiers do not: Ctrl-click is one gesture. */
            if (event.value != 0 && event.code < BTN_MISC &&
                !evdev_code_is_modifier(event.code))
                runtime->typing_until_us = input_started_us +
                    BLIT_TOUCHPAD_TYPING_MS * 1000ULL;
            if (event.value != 0) {
                if (!runtime->evdev_keyboard_reported[device_index]) {
                    fprintf(stderr, "blit: evdev keyboard events received from %s\n",
                            runtime->evdev_keyboard_paths[device_index]);
                    runtime->evdev_keyboard_reported[device_index] = 1;
                }
                if (runtime->input_source != NULL)
                    ++runtime->input_source->keys;
            }
            dispatch_evdev_key_event(runtime, &event, "evdev-keyboard");
            record_input_dispatch(runtime, input_started_us);
        }
        if (serviced == BLIT_EVDEV_SERVICE_BUDGET) {
            ++runtime->diagnostic_evdev_service_budget_yields;
        }
        if (received == 0 ||
            (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
             errno != EINTR))
            device_lost = 1;
        if (device_lost) {
            fprintf(stderr, "blit: evdev keyboard disappeared: %s\n",
                    runtime->evdev_keyboard_paths[device_index]);
            broadcast_input_diagnostic(runtime, "warning", "input_device_lost",
                                        "evdev-keyboard",
                                        runtime->evdev_keyboard_paths[device_index],
                                        runtime->evdev_keyboard_count - 1);
            remove_evdev_keyboard(runtime, device_index);
            --device_index;
            /* A device that vanished while a modifier was held would leave it
               stuck down for every other keyboard. */
            evdev_sync_modifiers(runtime);
        }
        runtime->input_source = NULL;
    }
}

/* Input leaving Blit or coming back to it (a VT switch) is focus leaving or
   reaching the focused session, which a program that asked for mode 1004
   is told. Its focus flag is unchanged: it is still the pane that has focus
   inside Blit, and gets it back with the console. */
static void console_focus_report(BlitRuntime *runtime, int focused)
{
    int i;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used && runtime->sessions[i].focused)
            send_focus_report(runtime, &runtime->sessions[i], focused);
}

static void service_native_console(BlitRuntime *runtime)
{
    int request = blit_vt_pending();
    int i, button;
    /* Without an owned VT this is the BLIT_TEST_VT_SIGNALS hook: the input
       half runs, there is no DRM or console to hand over. */
    int console = blit_vt_owned();
    if (!request) return;
    if (request < 0) {
        diagnostic_log(runtime, "error", "console_ownership_lost",
                       request == -2 ? "VT descriptor or keyboard isolation lost; stopping native presentation." :
                       "Recovery process exited; stopping native presentation.");
        blit_running = 0;
        return;
    }
    if (request == 1) {
        for (i = 0; i < runtime->evdev_keyboard_count; ++i) {
            int code;
            BlitInputDevice *keyboard = input_device_for_slot(runtime,
                runtime->evdev_keyboard_paths, i);
            if (!keyboard) continue;
            runtime->input_source = keyboard;
            for (code = 1; code <= KEY_MAX; ++code) {
                struct input_event released;
                if (!evdev_key_is_held(keyboard, code)) continue;
                memset(&released, 0, sizeof(released));
                released.type = EV_KEY;
                released.code = code;
                dispatch_evdev_key_event(runtime, &released, "evdev-keyboard");
            }
        }
        runtime->input_source = NULL;
        for (i = 0; i < runtime->evdev_mouse_count; ++i)
            for (button = 0; button <= BLIT_POINTER_BUTTON_X11; ++button)
                if (pointer_button_valid(button) &&
                    (runtime->evdev_mouse_buttons[i] & (1U << button)))
                    dispatch_evdev_mouse_button(runtime, i, button, 0);
        /* After the releases, so a program sees its keys come up before it
           is told it lost focus. A live input route ends here too (ADR 0228). */
        console_focus_report(runtime, 0);
        runtime->console_away = 1;
        frame_input_reconcile(runtime);
        if (console && (blit_kms_suspend(runtime->kms) < 0 ||
                        blit_vt_acknowledge(0) < 0)) {
            diagnostic_log(runtime, "error", "console_release_failed", strerror(errno));
            blit_running = 0;
            return;
        }
        diagnostic_log(runtime, "info", "console_released", "DRM and physical input suspended.");
    } else {
        if (console && (blit_kms_resume(runtime->kms) < 0 ||
                        blit_vt_acknowledge(1) < 0)) {
            diagnostic_log(runtime, "error", "console_acquire_failed", strerror(errno));
            blit_running = 0;
            return;
        }
        runtime->console_input_since_us = monotonic_us();
        evdev_sync_modifiers(runtime);
        console_focus_report(runtime, 1);
        runtime->console_away = 0;
        frame_input_reconcile(runtime);
        runtime->render_pending = 1;
        reset_render_schedule(runtime, monotonic_us());
        diagnostic_log(runtime, "info", "console_acquired", "DRM reacquired; full repaint requested.");
    }
}

#endif
