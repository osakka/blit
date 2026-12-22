#ifndef BLIT_INPUT_DEVICES_H
#define BLIT_INPUT_DEVICES_H

/* Input devices: what a node is, the table of them, its document.
   Part of blit_server.c (ADR 0248). */

/* Probe one open evdev fd for the kinds and capabilities it reports.
 *
 * This is the single classifier (ADR 0064). The kinds are exactly the
 * predicates the poll loop uses to decide whether to read a device, so a
 * device the inventory calls a keyboard is a device the runtime reads as a
 * keyboard -- which was not true of the two classifiers this replaced. */
static void probe_input_device(int fd, unsigned *kinds,
                               unsigned *capabilities)
{
    unsigned long key_bits[32];
    unsigned long rel_bits[4];
    unsigned long abs_bits[4];
    int keyboard;
    int pointer;
    int gamepad;
    int touchpad;
    int has_axis;

    *kinds = 0;
    *capabilities = 0;
    memset(key_bits, 0, sizeof(key_bits));
    memset(rel_bits, 0, sizeof(rel_bits));
    memset(abs_bits, 0, sizeof(abs_bits));
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits);
    ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits);
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits);
    keyboard = input_bit(key_bits, KEY_A) && input_bit(key_bits, KEY_ENTER);
    pointer = input_bit(rel_bits, REL_X) && input_bit(rel_bits, REL_Y);
    has_axis = input_bit(abs_bits, ABS_X) || input_bit(abs_bits, ABS_Y) ||
        input_bit(abs_bits, ABS_RX) || input_bit(abs_bits, ABS_RY);
    gamepad = has_axis &&
        (input_bit(key_bits, BTN_GAMEPAD) || input_bit(key_bits, BTN_SOUTH) ||
         input_bit(key_bits, BTN_EAST) || input_bit(key_bits, BTN_NORTH) ||
         input_bit(key_bits, BTN_WEST));
    /* A touchpad reports where the finger is, not how far it moved, and is a
       pointer all the same -- a MacBook's bcm5974 has no EV_REL at all. */
    touchpad = blit_touchpad_caps(input_bit(abs_bits, ABS_X),
                                  input_bit(abs_bits, ABS_Y),
                                  input_bit(key_bits, BTN_TOOL_FINGER),
                                  input_bit(key_bits, BTN_TOUCH), gamepad);
    if (touchpad) pointer = 1;
    if (keyboard) *kinds |= BLIT_INPUT_KIND_KEYBOARD;
    if (pointer) *kinds |= BLIT_INPUT_KIND_POINTER;
    if (gamepad) *kinds |= BLIT_INPUT_KIND_GAMEPAD;
    if (input_bit(rel_bits, REL_X)) *capabilities |= BLIT_INPUT_CAP_REL_X;
    if (input_bit(rel_bits, REL_Y)) *capabilities |= BLIT_INPUT_CAP_REL_Y;
    if (input_bit(key_bits, BTN_LEFT)) *capabilities |= BLIT_INPUT_CAP_BUTTONS;
    if (keyboard) *capabilities |= BLIT_INPUT_CAP_KEYS;
    if (has_axis) *capabilities |= BLIT_INPUT_CAP_AXES;
    if (gamepad) *capabilities |= BLIT_INPUT_CAP_GAMEPAD_BUTTONS;
    if (touchpad) *capabilities |= BLIT_INPUT_CAP_TOUCHPAD;
    if (touchpad && input_bit(abs_bits, ABS_MT_SLOT) &&
        input_bit(abs_bits, ABS_MT_POSITION_X) &&
        input_bit(abs_bits, ABS_MT_POSITION_Y))
        *capabilities |= BLIT_INPUT_CAP_MULTITOUCH;
    {
        unsigned long event_bits[2];
        memset(event_bits, 0, sizeof(event_bits));
        ioctl(fd, EVIOCGBIT(0, sizeof(event_bits)), event_bits);
        if (input_bit(event_bits, EV_REP))
            *capabilities |= BLIT_INPUT_CAP_REPEAT;
    }
}

/* The identity ioctls, into the record the opener thread hands back. It does
   not touch runtime state, which is what lets it run off the loop thread. */
static void read_opened_device_identity(int fd, BlitOpenedDevice *opened)
{
    struct input_id identity;
    char text[256];

    memset(&identity, 0, sizeof(identity));
    if (ioctl(fd, EVIOCGID, &identity) == 0) {
        opened->bustype = identity.bustype;
        opened->vendor = identity.vendor;
        opened->product = identity.product;
        opened->version = identity.version;
    }
    memset(text, 0, sizeof(text));
    if (ioctl(fd, EVIOCGNAME(sizeof(text) - 1), text) >= 0 && text[0] != '\0')
        snprintf(opened->name, sizeof(opened->name), "%s", text);
    memset(text, 0, sizeof(text));
    if (ioctl(fd, EVIOCGUNIQ(sizeof(text) - 1), text) >= 0)
        snprintf(opened->uniq, sizeof(opened->uniq), "%s", text);
    memset(text, 0, sizeof(text));
    if (ioctl(fd, EVIOCGPHYS(sizeof(text) - 1), text) >= 0)
        snprintf(opened->phys, sizeof(opened->phys), "%s", text);
}

/* A fabricated node is a regular file, so every ioctl against it fails and
   the device reports nothing at all -- no identity, no kinds, no
   capabilities. That is precisely the case ADR 0064 gives an
   `input-node-<basename>` id and ADR 0067 refuses to persist, so a gate could
   not fabricate a device with a *stable* id, nor one Blit reads as a
   keyboard, and so could not test either distinction.

   A sidecar beside the node supplies what the ioctls would have, as
   `key=value` lines:

       <node>.identity:
           bustype=3
           vendor=046d
           product=c52b
           version=0111
           uniq=
           phys=usb-0000:00:14.0-3/input0
           name=Fabricated Pointer
           kinds=pointer
           capabilities=rel-x,rel-y,buttons
           repeat=250,33

   Every field is optional. `kinds` and `capabilities` override what the probe
   found, and are re-read on every scan because the probe runs on every scan;
   the rest is identity and is read once, when the device enters the table.

   One line per field rather than a `:`-separated record, which was the first
   shape and was wrong: every USB `phys` contains colons, so the field split
   cut `usb-0000:00:14.0-3/input0` after `usb-0000` and swallowed the name.

   Read only when BLIT_INPUT_ROOT is set, so it cannot exist in a deployment:
   a real /dev/input has no such files and the seam is not looked for. */
static unsigned input_sidecar_kinds(const char *text)
{
    unsigned kinds = 0;

    if (strstr(text, "keyboard") != NULL) kinds |= BLIT_INPUT_KIND_KEYBOARD;
    if (strstr(text, "pointer") != NULL) kinds |= BLIT_INPUT_KIND_POINTER;
    if (strstr(text, "gamepad") != NULL) kinds |= BLIT_INPUT_KIND_GAMEPAD;
    return kinds;
}

static unsigned input_sidecar_capabilities(const char *text)
{
    unsigned capabilities = 0;

    if (strstr(text, "rel-x") != NULL) capabilities |= BLIT_INPUT_CAP_REL_X;
    if (strstr(text, "rel-y") != NULL) capabilities |= BLIT_INPUT_CAP_REL_Y;
    if (strstr(text, "buttons") != NULL) capabilities |= BLIT_INPUT_CAP_BUTTONS;
    if (strstr(text, "keys") != NULL) capabilities |= BLIT_INPUT_CAP_KEYS;
    if (strstr(text, "axes") != NULL) capabilities |= BLIT_INPUT_CAP_AXES;
    if (strstr(text, "repeat") != NULL) capabilities |= BLIT_INPUT_CAP_REPEAT;
    if (strstr(text, "touchpad") != NULL) capabilities |= BLIT_INPUT_CAP_TOUCHPAD;
    if (strstr(text, "multitouch") != NULL) capabilities |= BLIT_INPUT_CAP_MULTITOUCH;
    return capabilities;
}

/* `identity` fills the device's identity fields; `kinds` and `capabilities`,
   when given, are overridden by the sidecar if it names them. Returns whether
   a sidecar was found at all. */
static int read_input_sidecar(BlitInputDevice *device, int identity,
                              unsigned *kinds, unsigned *capabilities,
                              int *repeat_delay, int *repeat_period)
{
    char path[320];
    char line[640];
    FILE *file;

    if (getenv("BLIT_INPUT_ROOT") == NULL)
        return 0;
    snprintf(path, sizeof(path), "%s.identity", device->node);
    file = fopen(path, "r");
    if (file == NULL)
        return 0;
    while (fgets(line, (int)sizeof(line), file) != NULL) {
        char *value = strchr(line, '=');
        size_t length;
        if (value == NULL)
            continue;
        *value++ = '\0';
        length = strlen(value);
        while (length > 0 && (value[length - 1] == '\n' ||
                              value[length - 1] == '\r'))
            value[--length] = '\0';
        if (identity && strcmp(line, "bustype") == 0)
            device->bustype = (unsigned)strtoul(value, NULL, 16);
        else if (identity && strcmp(line, "vendor") == 0)
            device->vendor = (unsigned)strtoul(value, NULL, 16);
        else if (identity && strcmp(line, "product") == 0)
            device->product = (unsigned)strtoul(value, NULL, 16);
        else if (identity && strcmp(line, "version") == 0)
            device->version = (unsigned)strtoul(value, NULL, 16);
        else if (identity && strcmp(line, "uniq") == 0)
            snprintf(device->uniq, sizeof(device->uniq), "%s", value);
        else if (identity && strcmp(line, "phys") == 0)
            snprintf(device->phys, sizeof(device->phys), "%s", value);
        else if (identity && strcmp(line, "name") == 0 && value[0] != '\0')
            snprintf(device->name, sizeof(device->name), "%s", value);
        else if (kinds != NULL && strcmp(line, "kinds") == 0)
            *kinds = input_sidecar_kinds(value);
        else if (capabilities != NULL && strcmp(line, "capabilities") == 0)
            *capabilities = input_sidecar_capabilities(value);
        else if (repeat_delay != NULL && strcmp(line, "repeat") == 0) {
            char *comma = strchr(value, ',');
            *repeat_delay = (int)strtol(value, NULL, 10);
            if (comma != NULL && repeat_period != NULL)
                *repeat_period = (int)strtol(comma + 1, NULL, 10);
        }
    }
    fclose(file);
    return 1;
}

static BlitInputDevice *find_input_device_node(BlitRuntime *runtime,
                                               const char *node)
{
    int i;

    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i)
        if (runtime->input_devices[i].used &&
            strcmp(runtime->input_devices[i].node, node) == 0)
            return &runtime->input_devices[i];
    return NULL;
}

static BlitInputDevice *find_input_device_id(BlitRuntime *runtime,
                                             const char *id)
{
    int i;

    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i)
        if (runtime->input_devices[i].used &&
            strcmp(runtime->input_devices[i].id, id) == 0)
            return &runtime->input_devices[i];
    return NULL;
}

/* The configuration of the device behind a poll slot, by node path. Resolved
   once per drain rather than per event: the table's slots do not move while a
   drain is in flight -- the scan and its sweep run on the same thread,
   between drains -- and a per-event lookup would put a linear search in the
   motion path. */
static BlitInputDevice *input_device_for_slot(BlitRuntime *runtime,
                                              const char (*paths)[128],
                                              int slot)
{
    return find_input_device_node(runtime, paths[slot]);
}

/* Assign the device its id, raising the discriminator until the id is free.
   The device's own name is the first discriminator and a scan-order ordinal
   the last, because on real hardware one HID interface commonly presents
   several event nodes that report the same bus id and the same phys and
   differ only in their name. */
static void assign_input_device_id(BlitRuntime *runtime,
                                   BlitInputDevice *device)
{
    int discriminator;

    for (discriminator = 0; discriminator <= BLIT_MAX_INPUT_DEVICES;
         ++discriminator) {
        char candidate[BLIT_INPUT_ID_CAPACITY];
        BlitInputDevice *existing;

        blit_input_device_id(device->bustype, device->vendor, device->product,
                             device->uniq, device->phys, device->name,
                             device->node, discriminator, candidate,
                             sizeof(candidate));
        existing = find_input_device_id(runtime, candidate);
        if (existing == NULL || existing == device) {
            snprintf(device->id, sizeof(device->id), "%s", candidate);
            return;
        }
    }
    snprintf(device->id, sizeof(device->id), "input-node-%s",
             strrchr(device->node, '/') != NULL ?
                 strrchr(device->node, '/') + 1 : device->node);
}

/* The modifier and layout state used when a key arrives from a keyboard with
   no table entry -- which happens only when the table is full, since every
   drain and every keyed injection sets the source. It is a real device
   structure rather than a special case in the translator, so there is one
   code path and not two. */
static BlitInputDevice default_keyboard_state;

static BlitInputDevice *keyboard_state(BlitRuntime *runtime)
{
    return runtime->input_source != NULL ? runtime->input_source :
        &default_keyboard_state;
}

/* Whether a property or an event of `kind` applies to this device.
 *
 * One rule for both the PATCH and the injection, because they reached
 * different answers: `keymap` was accepted on any device on the grounds that
 * POST /v1/input/inject delivers a key through any device id, while
 * sensitivity_percent was refused on a non-pointer -- and a pointer_relative
 * injection through a keyboard then used a sensitivity the API would not let
 * anyone set. So: a device of no known kind accepts anything, because Blit
 * has made no claim about what it is; a device of a known kind refuses what
 * contradicts its kinds. A controller can set exactly what it can see, and
 * an injection can deliver exactly what the device could have delivered. */
static int input_device_supports(const BlitInputDevice *device, unsigned kind)
{
    return device->kinds == 0 || (device->kinds & kind) != 0;
}

/* True when a controller has changed something about this device. An absent
   device that carries configuration is kept in the table rather than
   retired: a stable id is worthless if what is attached to it evaporates
   while the device is unplugged. */
static const char *input_pointer_button_name(int target)
{
    switch (target) {
    case BLIT_POINTER_BUTTON_LEFT: return "left";
    case BLIT_POINTER_BUTTON_MIDDLE: return "middle";
    case BLIT_POINTER_BUTTON_RIGHT: return "right";
    case BLIT_POINTER_BUTTON_NONE: return "none";
    default: return "";
    }
}

static int input_pointer_button_from_name(const char *name)
{
    int target;

    for (target = BLIT_POINTER_BUTTON_LEFT;
         target <= BLIT_POINTER_BUTTON_NONE; ++target)
        if (strcmp(input_pointer_button_name(target), name) == 0)
            return target;
    return BLIT_POINTER_BUTTON_UNMAPPED;
}

/* The button an evdev code produces on this device: its override if it has
   one, the default for the three a pointer always has, and otherwise nothing
   -- a code neither mapped nor default is not a button and must not be
   dispatched as one. */
static int input_device_button_target(const BlitInputDevice *device,
                                      unsigned short code)
{
    int i;

    if (device != NULL)
        for (i = 0; i < device->button_count; ++i)
            if (device->button_codes[i] == code)
                return (int)device->button_targets[i];
    if (code == BTN_LEFT) return BLIT_POINTER_BUTTON_LEFT;
    if (code == BTN_MIDDLE) return BLIT_POINTER_BUTTON_MIDDLE;
    if (code == BTN_RIGHT) return BLIT_POINTER_BUTTON_RIGHT;
    if (code == BTN_SIDE) return 8;
    if (code == BTN_EXTRA) return 9;
    if (code == BTN_FORWARD) return 10;
    if (code == BTN_BACK) return 11;
    return BLIT_POINTER_BUTTON_UNMAPPED;
}

/* The curve and the scale live in blit_input_pointer.h, as a pure function a
   gate can assert exactly at its boundaries without a server (issue #67). */
static float scale_pointer_delta(int value, int sensitivity_percent,
                                 int adaptive)
{
    return blit_scale_pointer_delta(value, sensitivity_percent, adaptive);
}

static int input_device_configured(const BlitInputDevice *device)
{
    return !device->enabled ||
        device->sensitivity_percent != BLIT_INPUT_SENSITIVITY_DEFAULT ||
        device->natural_scroll || device->route_target[0] != '\0' ||
        device->modifier_count > 0 ||
        device->button_count > 0 || device->acceleration_adaptive ||
        device->middle_button_emulation_enabled ||
        device->middle_button_window_ms != BLIT_MIDDLE_BUTTON_WINDOW_DEFAULT ||
        device->scroll_step > BLIT_INPUT_SCROLL_STEP_DEFAULT ||
        device->tap_to_click || device->tap_drag_off || device->dwt_off ||
        device->deadzone_percent > 0 || device->invert_axis_count > 0 ||
        device->repeat_configured || device->caps_lock_boot >= 0 ||
        device->num_lock_boot >= 0;
}

/* Record what open_input_device found. Returns the table entry, or NULL when
   the table is full. A device already in the table keeps its id: the id is
   what a controller saves configuration against, and re-deriving it on every
   scan would let an ordinal move under a client. */
static BlitInputDevice *record_opened_device(BlitRuntime *runtime,
                                             const BlitOpenedDevice *opened,
                                             int *discovered)
{
    BlitInputDevice *device = find_input_device_node(runtime, opened->path);
    unsigned kinds, capabilities;
    int created = 0;
    int i;

    if (discovered != NULL)
        *discovered = 0;
    if (device == NULL) {
        for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i)
            if (!runtime->input_devices[i].used) {
                device = &runtime->input_devices[i];
                break;
            }
        if (device == NULL)
            return NULL;
        /* A reused record's xkb state is the old keyboard's (ADR 0231). */
        if (device->xkb_state != NULL)
            xkb_state_unref(device->xkb_state);
        if (device->compose != NULL)
            xkb_compose_state_unref(device->compose);
        memset(device, 0, sizeof(*device));
        device->used = 1;
        device->enabled = 1;
        device->sensitivity_percent = BLIT_INPUT_SENSITIVITY_DEFAULT;
        device->scroll_step = BLIT_INPUT_SCROLL_STEP_DEFAULT;
        device->middle_button_window_ms = BLIT_MIDDLE_BUTTON_WINDOW_DEFAULT;
        device->middle_pending_button = -1;
        device->middle_suppressed_buttons = 0;
        /* Until EVIOCGLED reports this keyboard's own LED, assume its keypad
           types digits -- what it did before NumLock was honoured at all. */
        device->num_lock = 1;
        device->caps_lock_boot = -1;
        device->num_lock_boot = -1;
        snprintf(device->node, sizeof(device->node), "%s", opened->path);
        snprintf(device->name, sizeof(device->name), "%s",
                 opened->name[0] != '\0' ? opened->name : opened->path);
        device->bustype = opened->bustype;
        device->vendor = opened->vendor;
        device->product = opened->product;
        device->version = opened->version;
        snprintf(device->uniq, sizeof(device->uniq), "%s", opened->uniq);
        snprintf(device->phys, sizeof(device->phys), "%s", opened->phys);
        read_input_sidecar(device, 1, NULL, NULL,
                           &device->simulated_repeat_delay_ms,
                           &device->simulated_repeat_period_ms);
        assign_input_device_id(runtime, device);
        device->first_seen_us = monotonic_us();
        /* A device starts at revision 1, not 0: the revision is what a
           configuring PATCH will carry in If-Match, and a resource that
           exists at revision 0 has no first value to match against. */
        device->revision = 1;
        if (discovered != NULL)
            *discovered = 1;
        created = 1;
    }
    kinds = opened->kinds;
    capabilities = opened->capabilities;
    read_input_sidecar(device, 0, &kinds, &capabilities, NULL, NULL);
    /* A probe that learned nothing is not the same as a device that is
       nothing. Opening a node that is being torn down succeeds while every
       EVIOC* ioctl on it fails, so `kinds` comes back zero -- and writing that
       zero over a known device demotes a keyboard to `other`. Measured on a
       node removed mid-scan: kinds went from `pointer` to `other` and stayed
       there.

       An existing device keeps what it was until a probe actually contradicts
       it. A newly created one has nothing to keep, so zero is its honest
       answer and `other` is what the inventory should say. */
    if (kinds != 0 || capabilities != 0 || created) {
        if (device->kinds != kinds || device->capabilities != capabilities)
            ++device->revision;
        device->kinds = kinds;
        device->capabilities = capabilities;
    }
    /* ADR 0067, and *after* the kinds and capabilities are known: with them
       still zero, a keyboard property gated on EV_REP was refused by the same
       422 that protects a live PATCH. This is the only place a device
       acquires its id, so the boot scan and a hotplug an hour later come
       through here alike. */
    if (created) {
        settings_apply_input_device(runtime, device);
        /* Read back whatever is now in force: for a device with no descriptor
           yet that is the simulated pair, and for a real one the modifier
           sync replaces it as soon as the descriptor registers. */
        input_device_apply_repeat(runtime, device);
    }
    device->seen = 1;
    device->last_seen_us = monotonic_us();
    /* A device that was absent and is back. Configuration survives the gap,
       which is the point of deriving the id from the device rather than from
       its node number. */
    if (!device->present) {
        device->present = 1;
        if (discovered != NULL && !*discovered)
            *discovered = -1;
    }
    return device;
}

/* How many of a device's kinds the poll loop currently holds open. The fd
   arrays are keyed by path and compacted on removal, so this is a lookup
   rather than a stored index: a stored index would be a second source of
   truth that goes stale on the next hotplug. */
static int input_device_open_kinds(const BlitRuntime *runtime,
                                   const BlitInputDevice *device)
{
    int open_kinds = 0;
    int i;

    for (i = 0; i < runtime->evdev_keyboard_count; ++i)
        if (runtime->evdev_keyboard_fds[i] >= 0 &&
            strcmp(runtime->evdev_keyboard_paths[i], device->node) == 0)
            open_kinds |= BLIT_INPUT_KIND_KEYBOARD;
    for (i = 0; i < runtime->evdev_mouse_count; ++i)
        if (runtime->evdev_mouse_fds[i] >= 0 &&
            strcmp(runtime->evdev_mouse_paths[i], device->node) == 0)
            open_kinds |= BLIT_INPUT_KIND_POINTER;
    for (i = 0; i < runtime->evdev_gamepad_count; ++i)
        if (runtime->evdev_gamepad_fds[i] >= 0 &&
            strcmp(runtime->evdev_gamepad_paths[i], device->node) == 0)
            open_kinds |= BLIT_INPUT_KIND_GAMEPAD;
    return open_kinds;
}

/* The descriptor Blit holds for this device as a keyboard, or -1. The repeat
   ioctls go through the descriptor the poll set already owns rather than
   opening the node again: it is the one Blit knows it can read from, and
   EVIOCSREP needs no more than that. */
static const char *input_modifier_role_name(int role)
{
    switch (role) {
    case BLIT_MODIFIER_NONE: return "none";
    case BLIT_MODIFIER_SHIFT: return "shift";
    case BLIT_MODIFIER_CTRL: return "control";
    case BLIT_MODIFIER_ALT: return "alt";
    case BLIT_MODIFIER_ALTGR: return "altgr";
    case BLIT_MODIFIER_META: return "meta";
    case BLIT_MODIFIER_CAPS_LOCK: return "caps_lock";
    case BLIT_MODIFIER_NUM_LOCK: return "num_lock";
    default: return "";
    }
}

static int input_modifier_role_from_name(const char *name)
{
    int role;

    for (role = BLIT_MODIFIER_NONE; role <= BLIT_MODIFIER_NUM_LOCK; ++role)
        if (strcmp(input_modifier_role_name(role), name) == 0)
            return role;
    return BLIT_MODIFIER_UNMAPPED;
}

static int input_device_keyboard_fd(const BlitRuntime *runtime,
                                    const BlitInputDevice *device)
{
    int i;

    for (i = 0; i < runtime->evdev_keyboard_count; ++i)
        if (runtime->evdev_keyboard_fds[i] >= 0 &&
            strcmp(runtime->evdev_keyboard_paths[i], device->node) == 0)
            return runtime->evdev_keyboard_fds[i];
    return -1;
}

/* What the kernel has. A fabricated node fails the ioctl, and under
   BLIT_INPUT_ROOT the device's own simulated pair stands in for the kernel --
   which is faithful rather than merely convenient: a real kernel also keeps
   its value across a Blit restart, and so does this. */
static int input_device_repeat_get(const BlitRuntime *runtime,
                                   const BlitInputDevice *device,
                                   int *delay_ms, int *period_ms)
{
    unsigned int values[2];
    int fd = input_device_keyboard_fd(runtime, device);

    if (fd >= 0 && ioctl(fd, EVIOCGREP, values) == 0) {
        *delay_ms = (int)values[0];
        *period_ms = (int)values[1];
        return 1;
    }
    if (getenv("BLIT_INPUT_ROOT") != NULL &&
        device->simulated_repeat_delay_ms > 0) {
        *delay_ms = device->simulated_repeat_delay_ms;
        *period_ms = device->simulated_repeat_period_ms;
        return 1;
    }
    return 0;
}

static int input_device_repeat_set(const BlitRuntime *runtime,
                                   BlitInputDevice *device, int delay_ms,
                                   int period_ms)
{
    unsigned int values[2];
    int fd = input_device_keyboard_fd(runtime, device);

    values[0] = (unsigned int)delay_ms;
    values[1] = (unsigned int)period_ms;
    if (fd >= 0 && ioctl(fd, EVIOCSREP, values) == 0)
        return 1;
    if (getenv("BLIT_INPUT_ROOT") != NULL) {
        device->simulated_repeat_delay_ms = delay_ms;
        device->simulated_repeat_period_ms = period_ms;
        return 1;
    }
    return 0;
}

/* A rate in hertz is what a person adjusts; the kernel takes a period in
   whole milliseconds. The conversion is lossy in both directions, which is
   exactly why what gets reported is the read-back and not the request. */
static int input_repeat_period_for_rate(int rate_hz)
{
    int period = rate_hz > 0 ? 1000 / rate_hz : 0;

    return period < 1 ? 1 : period;
}

static int input_repeat_rate_for_period(int period_ms)
{
    int rate = period_ms > 0 ? 1000 / period_ms : 0;

    return rate < 1 ? 1 : rate;
}

/* Put the device's configured repeat into the kernel and read back what the
   kernel made of it. Called wherever a keyboard descriptor is registered, so
   a hotplug re-applies it with no extra state to carry. */
static void input_device_apply_repeat(BlitRuntime *runtime,
                                      BlitInputDevice *device)
{
    int delay = 0;
    int period = 0;

    if (device->repeat_configured && device->repeat_delay_ms > 0 &&
        device->repeat_period_ms > 0)
        input_device_repeat_set(runtime, device, device->repeat_delay_ms,
                                device->repeat_period_ms);
    if (input_device_repeat_get(runtime, device, &delay, &period)) {
        device->repeat_delay_ms = delay;
        device->repeat_period_ms = period;
    }
}

/* A lock state the operator chose, applied over the kernel's LED. This runs
   after evdev_sync_modifiers has adopted the LED, because the sync is the
   authority when nothing has been configured and would otherwise undo this.
   The LED is written so the light and the behaviour agree -- a Num Lock lamp
   that disagrees with what the keypad types is worse than no lamp. */
static void input_device_apply_locks(BlitRuntime *runtime,
                                     BlitInputDevice *device)
{
    int fd;

    if (device->caps_lock_boot < 0 && device->num_lock_boot < 0)
        return;
    if (device->caps_lock_boot >= 0)
        device->caps_lock = device->caps_lock_boot;
    if (device->num_lock_boot >= 0)
        device->num_lock = device->num_lock_boot;
    /* Into the keyboard's state, which is what decides (ADR 0231). */
    if (device->xkb_state != NULL)
        input_device_xkb_locks(device, device->caps_lock, device->num_lock);
    /* The LED needs a writable descriptor, which the poll set's read-only one
       is not. A momentary open is bounded and fails cleanly where the node is
       not writable; it is skipped for a fabricated node, which is a regular
       file that would simply accumulate event structs. */
    if (getenv("BLIT_INPUT_ROOT") != NULL)
        return;
    fd = open(device->node, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    {
        struct input_event events[2];
        int count = 0;
        memset(events, 0, sizeof(events));
        if (device->caps_lock_boot >= 0) {
            events[count].type = EV_LED;
            events[count].code = LED_CAPSL;
            events[count].value = device->caps_lock_boot;
            ++count;
        }
        if (device->num_lock_boot >= 0) {
            events[count].type = EV_LED;
            events[count].code = LED_NUML;
            events[count].value = device->num_lock_boot;
            ++count;
        }
        if (count > 0 &&
            write(fd, events, sizeof(events[0]) * (size_t)count) < 0)
            /* A device that will not take an LED write is not an error worth
               reporting on every hotplug; the state above is what decides
               behaviour. */
            (void)0;
    }
    close(fd);
}

static size_t input_device_item_json(const BlitRuntime *runtime,
                                     const BlitInputDevice *device,
                                     char *body, size_t capacity)
{
    char escaped_name[512];
    char escaped_phys[256];
    char escaped_uniq[128];
    int open_kinds = input_device_open_kinds(runtime, device);
    uint64_t now = monotonic_us();
    size_t used = 0;
    int complete = 1;
    int first = 1;

    json_escape(device->name, escaped_name, sizeof(escaped_name));
    json_escape(device->phys, escaped_phys, sizeof(escaped_phys));
    json_escape(device->uniq, escaped_uniq, sizeof(escaped_uniq));
    complete &= json_appendf(body, capacity, &used,
        "{\"id\":\"%s\",\"class\":\"input\",\"name\":\"%s\","
        "\"node\":\"%s\",\"kinds\":[", device->id, escaped_name,
        device->node);
    if (device->kinds & BLIT_INPUT_KIND_KEYBOARD) {
        complete &= json_appendf(body, capacity, &used, "\"keyboard\"");
        first = 0;
    }
    if (device->kinds & BLIT_INPUT_KIND_POINTER) {
        complete &= json_appendf(body, capacity, &used, "%s\"pointer\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->kinds & BLIT_INPUT_KIND_GAMEPAD) {
        complete &= json_appendf(body, capacity, &used, "%s\"gamepad\"",
                            first ? "" : ",");
        first = 0;
    }
    /* A node Blit probed but reads under no kind. It is listed because a
       control panel showing a device Blit ignores is more useful than a
       device that is simply absent -- the live host's remote presents a
       consumer-control node that the old inventory called a keyboard and the
       poll loop never read. */
    if (first)
        complete &= json_appendf(body, capacity, &used, "\"other\"");
    complete &= json_appendf(body, capacity, &used, "],\"route_ids\":[");
    first = 1;
    if (device->kinds & BLIT_INPUT_KIND_KEYBOARD) {
        complete &= json_appendf(body, capacity, &used, "\"evdev-keyboard\"");
        first = 0;
    }
    if (device->kinds & BLIT_INPUT_KIND_POINTER) {
        complete &= json_appendf(body, capacity, &used, "%s\"evdev-pointer\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->kinds & BLIT_INPUT_KIND_GAMEPAD)
        complete &= json_appendf(body, capacity, &used, "%s\"evdev-gamepad\"",
                            first ? "" : ",");
    complete &= json_appendf(body, capacity, &used, "],\"capabilities\":[");
    first = 1;
    if (device->capabilities & BLIT_INPUT_CAP_REL_X) {
        complete &= json_appendf(body, capacity, &used, "\"rel-x\"");
        first = 0;
    }
    if (device->capabilities & BLIT_INPUT_CAP_REL_Y) {
        complete &= json_appendf(body, capacity, &used, "%s\"rel-y\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->capabilities & BLIT_INPUT_CAP_BUTTONS) {
        complete &= json_appendf(body, capacity, &used, "%s\"buttons\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->capabilities & BLIT_INPUT_CAP_REPEAT) {
        complete &= json_appendf(body, capacity, &used, "%s\"repeat\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->capabilities & BLIT_INPUT_CAP_KEYS) {
        complete &= json_appendf(body, capacity, &used, "%s\"keys\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->capabilities & BLIT_INPUT_CAP_AXES) {
        complete &= json_appendf(body, capacity, &used, "%s\"axes\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->capabilities & BLIT_INPUT_CAP_GAMEPAD_BUTTONS) {
        complete &= json_appendf(body, capacity, &used, "%s\"gamepad-buttons\"",
                            first ? "" : ",");
        first = 0;
    }
    if (device->capabilities & BLIT_INPUT_CAP_TOUCHPAD)
        complete &= json_appendf(body, capacity, &used, "%s\"touchpad\"",
                            first ? "" : ",");
    if (device->capabilities & BLIT_INPUT_CAP_MULTITOUCH)
        complete &= json_appendf(body, capacity, &used, ",\"multitouch\"");
    complete &= json_appendf(body, capacity, &used,
        "],\"identity\":{\"bustype\":%u,\"vendor\":%u,\"product\":%u,"
        "\"version\":%u,\"uniq\":\"%s\",\"phys\":\"%s\"},"
        "\"state\":{\"present\":%s,\"open\":%s,\"polled_kinds\":%d,"
        "\"last_seen_ms\":%llu,\"uptime_ms\":%llu",
        device->bustype, device->vendor, device->product, device->version,
        escaped_uniq, escaped_phys,
        device->present ? "true" : "false",
        open_kinds != 0 ? "true" : "false", open_kinds,
        (unsigned long long)((now - device->last_seen_us) / 1000ULL),
        (unsigned long long)((now - device->first_seen_us) / 1000ULL));
    /* Per-device counters (#17, #57). On the device itself now, so there is
       no slot to look up and nothing to copy when the poll set compacts. */
    if (device->kinds & BLIT_INPUT_KIND_KEYBOARD)
        complete &= json_appendf(body, capacity, &used,
            ",\"events\":%llu,\"keys\":%llu", device->events, device->keys);
    /* The repeat period the kernel holds is a reading, not a setting:
       configuration carries only what may be written back, so a controller
       that returns a device's configuration as it read it is not refused. */
    if (input_device_supports(device, BLIT_INPUT_KIND_KEYBOARD) &&
        (device->capabilities & BLIT_INPUT_CAP_REPEAT) &&
        device->repeat_period_ms > 0)
        complete &= json_appendf(body, capacity, &used,
            ",\"repeat_period_ms\":%d", device->repeat_period_ms);
    if (device->kinds & BLIT_INPUT_KIND_POINTER)
        complete &= json_appendf(body, capacity, &used,
            ",\"pointer_events\":%llu,\"pointer_syncs\":%llu,"
            "\"pointer_motion\":%llu,\"pointer_wheel\":%llu,"
            "\"pointer_buttons\":%llu",
            device->events, device->pointer_syncs, device->pointer_motion,
            device->pointer_wheel, device->pointer_buttons);
    complete &= json_appendf(body, capacity, &used,
        "},\"configuration\":{\"enabled\":%s",
        device->enabled ? "true" : "false");
    /* Reported wherever they can be set, which is the same rule
       input_device_supports applies to the PATCH: a control panel sees
       exactly the properties it may write. A keyboard does not get a
       scroll-direction toggle it cannot use. */
    if (input_device_supports(device, BLIT_INPUT_KIND_POINTER)) {
        complete &= json_appendf(body, capacity, &used,
            ",\"sensitivity_percent\":%d,\"natural_scroll\":%s,"
            "\"scroll_step\":%d,\"acceleration\":{\"profile\":\"%s\"}",
            device->sensitivity_percent,
            device->natural_scroll ? "true" : "false",
            device->scroll_step > 0 ? device->scroll_step :
                BLIT_INPUT_SCROLL_STEP_DEFAULT,
            device->acceleration_adaptive ? "adaptive" : "flat");
        if (device->capabilities & BLIT_INPUT_CAP_TOUCHPAD)
            complete &= json_appendf(body, capacity, &used,
                ",\"tap_to_click\":%s,\"tap_and_drag\":%s,"
                "\"disable_while_typing\":%s",
                device->tap_to_click ? "true" : "false",
                device->tap_drag_off ? "false" : "true",
                device->dwt_off ? "false" : "true");
        if (device->button_count > 0) {
            int button_index;
            complete &= json_appendf(body, capacity, &used, ",\"buttons\":{");
            for (button_index = 0; button_index < device->button_count;
                 ++button_index)
                complete &= json_appendf(body, capacity, &used,
                    "%s\"%u\":\"%s\"", button_index == 0 ? "" : ",",
                    (unsigned)device->button_codes[button_index],
                    input_pointer_button_name(
                        (int)device->button_targets[button_index]));
            complete &= json_appendf(body, capacity, &used, "}");
        }
        complete &= json_appendf(body, capacity, &used,
            ",\"middle_button_emulation\":{\"enabled\":%s,"
            "\"window_ms\":%d}",
            device->middle_button_emulation_enabled ? "true" : "false",
            device->middle_button_window_ms > 0 ?
                device->middle_button_window_ms :
                BLIT_MIDDLE_BUTTON_WINDOW_DEFAULT);
    }
    if (input_device_supports(device, BLIT_INPUT_KIND_GAMEPAD)) {
        if (device->deadzone_percent > 0)
            complete &= json_appendf(body, capacity, &used,
                ",\"deadzone_percent\":%d", device->deadzone_percent);
        if (device->invert_axis_count > 0) {
            int axis_index;
            complete &= json_appendf(body, capacity, &used,
                                     ",\"invert_axes\":[");
            for (axis_index = 0; axis_index < device->invert_axis_count;
                 ++axis_index)
                complete &= json_appendf(body, capacity, &used, "%s%u",
                    axis_index == 0 ? "" : ",",
                    (unsigned)device->invert_axes[axis_index]);
            complete &= json_appendf(body, capacity, &used, "]");
        }
    }
    /* The keyboard properties, by the same rule. repeat is reported only
       where the kernel autorepeats -- a device without EV_REP has no rate to
       show and none to set (issue #66) -- and the values are what the last
       read from the kernel found, not what Blit last asked for: the rate is
       quantised to a whole-millisecond period on the way in (the period
       itself is in state). */
    if (input_device_supports(device, BLIT_INPUT_KIND_KEYBOARD)) {
        if ((device->capabilities & BLIT_INPUT_CAP_REPEAT) &&
            device->repeat_period_ms > 0)
            complete &= json_appendf(body, capacity, &used,
                ",\"repeat_delay_ms\":%d,\"repeat_rate_hz\":%d",
                device->repeat_delay_ms,
                input_repeat_rate_for_period(device->repeat_period_ms));
        if (device->caps_lock_boot >= 0)
            complete &= json_appendf(body, capacity, &used,
                ",\"caps_lock_boot\":%s",
                device->caps_lock_boot ? "true" : "false");
        if (device->num_lock_boot >= 0)
            complete &= json_appendf(body, capacity, &used,
                ",\"num_lock_boot\":%s",
                device->num_lock_boot ? "true" : "false");
        if (device->modifier_count > 0) {
            int modifier_index;
            complete &= json_appendf(body, capacity, &used, ",\"modifiers\":{");
            for (modifier_index = 0; modifier_index < device->modifier_count;
                 ++modifier_index)
                complete &= json_appendf(body, capacity, &used,
                    "%s\"%u\":\"%s\"", modifier_index == 0 ? "" : ",",
                    (unsigned)device->modifier_codes[modifier_index],
                    input_modifier_role_name(
                        (int)device->modifier_roles[modifier_index]));
            complete &= json_appendf(body, capacity, &used, "}");
        }
    }
    if (device->route_target[0] != '\0')
        complete &= json_appendf(body, capacity, &used,
            ",\"route\":{\"target_session_id\":\"%s\",\"enabled\":%s}",
            device->route_target, device->route_enabled ? "true" : "false");
    complete &= json_appendf(body, capacity, &used,
        "},\"revision\":%llu}", device->revision);
    /* One test, at the end: json_appendf leaves `used` alone when a field
       does not fit, so a truncated item is a complete prefix rather than a
       buffer overrun -- but it is still not an item, and the collection
       serialiser must be able to tell. `capacity` is the sentinel. */
    return complete ? used : capacity;
}

/* Serialise the table. A device is dropped only when it does not fit, and
   dropping one is reported rather than silently truncating: every other
   *_json helper in this server breaks out of its loop on overflow and emits a
   truncated-but-closed object, which is indistinguishable from a host that
   has fewer devices. */
static void input_devices_json(const BlitRuntime *runtime, char *body,
                               size_t capacity)
{
    size_t used = 0;
    int count = 0;
    int dropped = 0;
    int i;

    used += (size_t)snprintf(body + used, capacity - used,
                             "{\"revision\":%llu,\"devices\":[",
                             runtime->input_devices_revision);
    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i) {
        const BlitInputDevice *device = &runtime->input_devices[i];
        char item[4096];
        size_t length;

        if (!device->used)
            continue;
        length = input_device_item_json(runtime, device, item, sizeof(item));
        if (length >= sizeof(item) ||
            used + length + (size_t)(count > 0 ? 1 : 0) + 40 >= capacity) {
            ++dropped;
            continue;
        }
        if (count > 0)
            body[used++] = ',';
        memcpy(body + used, item, length);
        used += length;
        ++count;
    }
    /* `pending`: device opens still under way (the opener thread's, #16):
       0 once a scan's results are all in, so a client can tell "not yet
       discovered" from "not there" (Gitea #124). */
    snprintf(body + used, capacity - used, "],\"count\":%d,\"dropped\":%d,\"pending\":%d}",
             count, dropped, runtime->opener_pending_count);
}

#endif
