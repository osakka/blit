#ifndef BLIT_EVDEV_H
#define BLIT_EVDEV_H

/* Input nodes opened, watched and retired.
   Part of blit_server.c (ADR 0248). */

static int evdev_has_gamepad(int fd)
{
    unsigned long keys[32];
    unsigned long absolute[4];
    int has_axis;
    int has_button;
    memset(keys, 0, sizeof(keys));
    memset(absolute, 0, sizeof(absolute));
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absolute)), absolute) < 0)
        return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0)
        return 0;
    has_axis = input_bit(absolute, ABS_X) || input_bit(absolute, ABS_Y) ||
        input_bit(absolute, ABS_RX) || input_bit(absolute, ABS_RY);
    has_button = input_bit(keys, BTN_GAMEPAD) ||
        input_bit(keys, BTN_SOUTH) || input_bit(keys, BTN_EAST) ||
        input_bit(keys, BTN_NORTH) || input_bit(keys, BTN_WEST);
    return has_axis && has_button;
}

/* A pointer slot's touchpad state, from the device itself: its finger tool
   and the ranges and resolutions of its X and Y. A mouse, a fabricated node
   (whose ioctls fail) and a gamepad leave it inactive, read as before. */
static void evdev_touchpad_setup(BlitRuntime *runtime, int slot, int fd,
                                 const char *path)
{
    unsigned long keys[32];
    unsigned long absolute[4];
    struct input_absinfo ax;
    struct input_absinfo ay;
    BlitTouchpad *t = &runtime->evdev_touchpads[slot];

    memset(t, 0, sizeof(*t));
    memset(keys, 0, sizeof(keys));
    memset(absolute, 0, sizeof(absolute));
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0 ||
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absolute)), absolute) < 0)
        return;
    if (!blit_touchpad_caps(input_bit(absolute, ABS_X),
                            input_bit(absolute, ABS_Y),
                            input_bit(keys, BTN_TOOL_FINGER),
                            input_bit(keys, BTN_TOUCH),
                            evdev_has_gamepad(fd)))
        return;
    memset(&ax, 0, sizeof(ax));
    memset(&ay, 0, sizeof(ay));
    if (ioctl(fd, EVIOCGABS(ABS_X), &ax) < 0 ||
        ioctl(fd, EVIOCGABS(ABS_Y), &ay) < 0)
        return;
    blit_touchpad_init(t, ax.minimum, ax.maximum, ax.resolution,
                       ay.minimum, ay.maximum, ay.resolution);
    if (input_bit(absolute, ABS_MT_SLOT) &&
        input_bit(absolute, ABS_MT_POSITION_X) &&
        input_bit(absolute, ABS_MT_POSITION_Y)) {
        struct input_absinfo slots;
        memset(&slots, 0, sizeof(slots));
        if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slots) == 0)
            blit_touchpad_multitouch(t, slots.maximum + 1);
    }
    fprintf(stderr, "blit: evdev touchpad: %s x=%d..%d/%d y=%d..%d/%d slots=%d\n",
            path, ax.minimum, ax.maximum, ax.resolution, ay.minimum,
            ay.maximum, ay.resolution, t->slot_count);
}

static int evdev_path_open(const int *fds, char paths[][128], int count,
                           const char *path)
{
    int i;
    for (i = 0; i < count; ++i)
        if (fds[i] >= 0 && strcmp(paths[i], path) == 0)
            return 1;
    return 0;
}

/* Open one device node. The single place that does, so that the fixture hook
 * below applies wherever the open happens -- on the opener thread or, when
 * there is no thread, on the loop.
 *
 * `BLIT_INPUT_OPEN_DELAY_US` makes an open take a known amount of time. It
 * exists because the property under test -- that a slow open does not stall
 * the loop -- cannot otherwise be produced: O_NONBLOCK makes a FIFO open
 * return immediately, and creating a character device whose driver blocks in
 * open needs root. A fixture hook in shipped code is the price of the
 * assertion being measurable rather than argued, and a hook that only the
 * fixed path honoured would have made the gate pass against the defect. */
static int evdev_open_node(const char *path)
{
    const char *delay_text = getenv("BLIT_INPUT_OPEN_DELAY_US");
    unsigned long delay_us = delay_text != NULL ?
        strtoul(delay_text, NULL, 10) : 0UL;

    if (delay_us > 0)
        usleep((useconds_t)delay_us);
    {
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        int clock_id = CLOCK_MONOTONIC;
        if (fd >= 0 && ioctl(fd, EVIOCSCLOCKID, &clock_id) < 0 &&
            blit_vt_owned()) {
            /* Native VT handover relies on event timestamps to discard
               queued input typed on another VT. Fail closed, not silently
               interpret a realtime timestamp as monotonic. */
            close(fd);
            return -1;
        }
        return fd;
    }
}

static int native_console_accepts_event(const BlitRuntime *runtime,
                                       const struct input_event *event)
{
    uint64_t timestamp;
    if (!blit_vt_owned() || !blit_vt_active()) return 0;
    timestamp = (uint64_t)event->time.tv_sec * 1000000ULL +
        (uint64_t)event->time.tv_usec;
    return timestamp >= runtime->console_input_since_us;
}

/* Open a node and find out all there is to know about it: the classifier's
   probes, its identity, and a descriptor per kind. One fd per kind, because
   each kind drains its own to exhaustion and a shared open file description
   would let whichever read first consume the other's events; the first kind
   takes the probe's, so an ordinary mouse or keyboard costs one open. All of
   the device I/O of a scan, and nothing of the runtime: the opener thread
   runs it, or the loop where there is no thread. */
static void open_input_device(const char *path, BlitOpenedDevice *opened)
{
    static const unsigned masks[3] = {
        BLIT_INPUT_KIND_KEYBOARD, BLIT_INPUT_KIND_POINTER, BLIT_INPUT_KIND_GAMEPAD
    };
    int probe, claimed = 0, kind;

    memset(opened, 0, sizeof(*opened));
    snprintf(opened->path, sizeof(opened->path), "%s", path);
    opened->fd[0] = opened->fd[1] = opened->fd[2] = -1;
    probe = evdev_open_node(path);
    if (probe < 0)
        return;
    opened->opened = 1;
    probe_input_device(probe, &opened->kinds, &opened->capabilities);
    read_opened_device_identity(probe, opened);
    for (kind = 0; kind < 3; ++kind) {
        if ((opened->kinds & masks[kind]) == 0)
            continue;
        opened->fd[kind] = claimed ? evdev_open_node(path) : probe;
        claimed = 1;
    }
    if (!claimed)
        close(probe);
}

/* The opener thread. It does the device I/O and nothing else. */
static void *evdev_opener(void *argument)
{
    BlitRuntime *runtime = argument;

    for (;;) {
        char path[128];
        BlitOpenedDevice opened;
        int kind;

        pthread_mutex_lock(&runtime->opener_lock);
        while (runtime->opener_running && runtime->opener_request_count == 0)
            pthread_cond_wait(&runtime->opener_wake, &runtime->opener_lock);
        if (!runtime->opener_running) {
            pthread_mutex_unlock(&runtime->opener_lock);
            return NULL;
        }
        snprintf(path, sizeof(path), "%s", runtime->opener_requests[0]);
        --runtime->opener_request_count;
        memmove(runtime->opener_requests, runtime->opener_requests + 1,
                (size_t)runtime->opener_request_count *
                sizeof(runtime->opener_requests[0]));
        pthread_mutex_unlock(&runtime->opener_lock);

        open_input_device(path, &opened);

        pthread_mutex_lock(&runtime->opener_lock);
        if (runtime->opener_result_count < BLIT_MAX_OPEN_QUEUE)
            runtime->opener_results[runtime->opener_result_count++] = opened;
        else
            for (kind = 0; kind < 3; ++kind)
                if (opened.fd[kind] >= 0)
                    close(opened.fd[kind]);
        pthread_mutex_unlock(&runtime->opener_lock);
        loop_wake();
    }
}

static void start_evdev_opener(BlitRuntime *runtime)
{
    if (runtime->opener_running)
        return;
    pthread_mutex_init(&runtime->opener_lock, NULL);
    pthread_cond_init(&runtime->opener_wake, NULL);
    runtime->opener_running = 1;
    if (pthread_create(&runtime->opener_thread, NULL, evdev_opener,
                       runtime) != 0) {
        /* No thread means the scan opens inline, as it did before: slower in
           the worst case, never wrong. */
        runtime->opener_running = 0;
        fprintf(stderr, "blit: evdev opener thread unavailable; device opens "
                        "run on the event loop\n");
    }
}

static int opener_path_pending(const BlitRuntime *runtime, const char *path)
{
    int i;

    for (i = 0; i < runtime->opener_pending_count; ++i)
        if (strcmp(runtime->opener_pending[i], path) == 0)
            return 1;
    return 0;
}

static void opener_forget_pending(BlitRuntime *runtime, const char *path)
{
    int i;

    for (i = 0; i < runtime->opener_pending_count; ++i)
        if (strcmp(runtime->opener_pending[i], path) == 0) {
            --runtime->opener_pending_count;
            memmove(runtime->opener_pending + i, runtime->opener_pending + i + 1,
                    (size_t)(runtime->opener_pending_count - i) *
                    sizeof(runtime->opener_pending[0]));
            return;
        }
}

/* Ask the opener for a path. Returns 1 when the request was queued, so the
   caller knows not to open it itself. */
static int request_evdev_open(BlitRuntime *runtime, const char *path)
{
    int queued = 0;

    if (!runtime->opener_running)
        return 0;
    if (opener_path_pending(runtime, path))
        return 1;
    pthread_mutex_lock(&runtime->opener_lock);
    if (runtime->opener_request_count < BLIT_MAX_OPEN_QUEUE) {
        snprintf(runtime->opener_requests[runtime->opener_request_count],
                 sizeof(runtime->opener_requests[0]), "%s", path);
        ++runtime->opener_request_count;
        queued = 1;
    }
    pthread_cond_signal(&runtime->opener_wake);
    pthread_mutex_unlock(&runtime->opener_lock);
    if (!queued) {
        ++runtime->diagnostic_open_requests_dropped;
        return 0;
    }
    ++runtime->diagnostic_open_requests;
    if (runtime->opener_pending_count < BLIT_MAX_OPEN_QUEUE)
        snprintf(runtime->opener_pending[runtime->opener_pending_count++],
                 sizeof(runtime->opener_pending[0]), "%s", path);
    return 1;
}

static void adopt_opened_device(BlitRuntime *runtime,
                                const BlitOpenedDevice *opened, int announce);

/* Open one evdev path and register it for every kind it turns out to be
 * (open_input_device, adopt_opened_device).
 *
 * This replaced three separate per-kind scans, each of which opened all 32
 * paths. A device therefore got three open() calls and three EVIOCGBIT
 * probes, and 32 paths cost 96 of each whether or not anything was there.
 * The live host recorded a single scan taking 3.456 seconds with the whole
 * event loop stalled behind it (issue #16), and nothing in the scan needs to
 * touch a device more than once to find out what it is.
 */
static void evdev_register_path(BlitRuntime *runtime, const char *path,
                                int announce)
{
    BlitOpenedDevice opened;
    int mouse_wanted;
    int keyboard_wanted;
    int gamepad_wanted;

    /* The poll set stores a node path in 128 bytes and matches devices by it,
       so a path that would be truncated is refused rather than registered
       under a name that collides with another device's. */
    if (strlen(path) >= 128)
        return;
    mouse_wanted = runtime->evdev_mouse_count < BLIT_MAX_INPUT_DEVICES &&
        !evdev_path_open(runtime->evdev_mouse_fds, runtime->evdev_mouse_paths,
                         runtime->evdev_mouse_count, path);
    keyboard_wanted = runtime->evdev_keyboard_count < BLIT_MAX_INPUT_DEVICES &&
        !evdev_path_open(runtime->evdev_keyboard_fds,
                         runtime->evdev_keyboard_paths,
                         runtime->evdev_keyboard_count, path);
    gamepad_wanted = runtime->evdev_gamepad_count < BLIT_MAX_INPUT_DEVICES &&
        !evdev_path_open(runtime->evdev_gamepad_fds,
                         runtime->evdev_gamepad_paths,
                         runtime->evdev_gamepad_count, path);
    if (!mouse_wanted && !keyboard_wanted && !gamepad_wanted)
        return;

    /* Issue #16: hand the open to the opener thread and come back when it
       answers. The loop never calls open() on a device node, so a device that
       takes seconds to open costs this iteration nothing. With no thread --
       pthread_create failed -- the open happens here, as it always did. */
    ++runtime->diagnostic_evdev_scan_opens;
    if (request_evdev_open(runtime, path))
        return;
    open_input_device(path, &opened);
    adopt_opened_device(runtime, &opened, announce);
}


/* Take one answer from the opener and register it. The ioctls are already
   done; this is bookkeeping and the poll set, which is the half that belongs
   on the loop thread. */
static void adopt_opened_device(BlitRuntime *runtime,
                                const BlitOpenedDevice *opened, int announce)
{
    BlitInputDevice *device;
    int discovered = 0;
    int kind;

    opener_forget_pending(runtime, opened->path);
    /* An open that failed says nothing about a device; there may not be one.
       An open that succeeded is a device, even when it is of no kind the poll
       loop reads -- the inventory lists such a device rather than omitting
       it, which is how the old inventory came to disagree with the poll
       set. */
    if (!opened->opened)
        return;
    device = record_opened_device(runtime, opened, &discovered);
    if (discovered != 0 && device != NULL) {
        ++runtime->input_devices_revision;
        if (announce)
            broadcast_input_device_changed(runtime, device,
                discovered > 0 ? "discovered" : "reconnected");
    }
    if (device != NULL && !device->enabled) {
        for (kind = 0; kind < 3; ++kind)
            if (opened->fd[kind] >= 0)
                close(opened->fd[kind]);
        return;
    }
    if (opened->fd[0] >= 0) {
        if (runtime->evdev_keyboard_count < BLIT_MAX_INPUT_DEVICES &&
            !evdev_path_open(runtime->evdev_keyboard_fds,
                             runtime->evdev_keyboard_paths,
                             runtime->evdev_keyboard_count, opened->path)) {
            int slot = runtime->evdev_keyboard_count++;
            if (runtime->evdev_keyboard_count > runtime->evdev_keyboard_peak)
                runtime->evdev_keyboard_peak = runtime->evdev_keyboard_count;
            runtime->evdev_keyboard_fds[slot] = opened->fd[0];
            snprintf(runtime->evdev_keyboard_paths[slot], 128, "%s",
                     opened->path);
            runtime->evdev_keyboard_reported[slot] = 0;
            evdev_sync_modifiers(runtime);
            if (announce) {
                fprintf(stderr, "blit: evdev keyboard reconnected: %s fd=%d\n",
                        opened->path, opened->fd[0]);
                broadcast_input_diagnostic(runtime, "info",
                                           "input_device_reconnected",
                                           "evdev-keyboard", opened->path,
                                           runtime->evdev_keyboard_count);
            }
        } else {
            close(opened->fd[0]);
        }
    }
    if (opened->fd[1] >= 0) {
        if (runtime->evdev_mouse_count < BLIT_MAX_INPUT_DEVICES &&
            !evdev_path_open(runtime->evdev_mouse_fds,
                             runtime->evdev_mouse_paths,
                             runtime->evdev_mouse_count, opened->path)) {
            int slot = runtime->evdev_mouse_count++;
            if (runtime->evdev_mouse_count > runtime->evdev_mouse_peak)
                runtime->evdev_mouse_peak = runtime->evdev_mouse_count;
            runtime->evdev_mouse_fds[slot] = opened->fd[1];
            snprintf(runtime->evdev_mouse_paths[slot], 128, "%s",
                     opened->path);
            runtime->evdev_mouse_reported[slot] = 0;
            runtime->evdev_mouse_buttons[slot] = 0;
            evdev_touchpad_setup(runtime, slot, opened->fd[1], opened->path);
            if (announce) {
                fprintf(stderr, "blit: evdev mouse reconnected: %s fd=%d\n",
                        opened->path, opened->fd[1]);
                broadcast_input_diagnostic(runtime, "info",
                                           "input_device_reconnected",
                                           "evdev-pointer", opened->path,
                                           runtime->evdev_mouse_count);
            }
        } else {
            close(opened->fd[1]);
        }
    }
    if (opened->fd[2] >= 0) {
        if (runtime->evdev_gamepad_count < BLIT_MAX_INPUT_DEVICES &&
            !evdev_path_open(runtime->evdev_gamepad_fds,
                             runtime->evdev_gamepad_paths,
                             runtime->evdev_gamepad_count, opened->path)) {
            int slot = runtime->evdev_gamepad_count++;
            if (runtime->evdev_gamepad_count > runtime->evdev_gamepad_peak)
                runtime->evdev_gamepad_peak = runtime->evdev_gamepad_count;
            runtime->evdev_gamepad_fds[slot] = opened->fd[2];
            snprintf(runtime->evdev_gamepad_paths[slot], 128, "%s",
                     opened->path);
            runtime->evdev_gamepad_reported[slot] = 0;
            if (announce) {
                fprintf(stderr, "blit: evdev gamepad reconnected: %s fd=%d\n",
                        opened->path, opened->fd[2]);
                broadcast_input_diagnostic(runtime, "info",
                                           "input_device_reconnected",
                                           "evdev-gamepad", opened->path,
                                           runtime->evdev_gamepad_count);
            }
        } else {
            close(opened->fd[2]);
        }
    }
}

static void service_evdev_opener(BlitRuntime *runtime, int announce)
{
    BlitOpenedDevice batch[BLIT_MAX_OPEN_QUEUE];
    int count = 0;
    int i;

    if (!runtime->opener_running)
        return;
    pthread_mutex_lock(&runtime->opener_lock);
    count = runtime->opener_result_count;
    for (i = 0; i < count; ++i)
        batch[i] = runtime->opener_results[i];
    runtime->opener_result_count = 0;
    pthread_mutex_unlock(&runtime->opener_lock);
    for (i = 0; i < count; ++i)
        adopt_opened_device(runtime, &batch[i], announce);
    /* The scan's own second half, run once every path it asked about has been
       answered for. */
    if (runtime->scan_sweep_pending && runtime->opener_pending_count == 0) {
        runtime->scan_sweep_pending = 0;
        retire_absent_input_devices(runtime, runtime->scan_sweep_announce);
    }
}

static void broadcast_input_diagnostic(BlitRuntime *runtime,
                                       const char *severity,
                                       const char *code,
                                       const char *device_id,
                                       const char *path,
                                       int active_devices);

/* Where the evdev nodes live. It is /dev/input everywhere this ships; the
   override exists because the gate environment has no /dev/input at all, and
   because a container may have the nodes bind-mounted elsewhere. The inotify
   watch uses the same root, so a hotplug under an overridden root is still
   noticed. */
static const char *evdev_root(void)
{
    const char *root = getenv("BLIT_INPUT_ROOT");

    return (root != NULL && root[0] != '\0') ? root : "/dev/input";
}

static void open_evdev_watch(BlitRuntime *runtime)
{
    int fd;

    if (runtime->evdev_watch_fd >= 0)
        return;
    fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return;
    if (inotify_add_watch(fd, evdev_root(),
                          IN_CREATE | IN_DELETE | IN_MOVED_TO |
                          IN_MOVED_FROM | IN_ATTRIB) < 0) {
        close(fd);
        return;
    }
    runtime->evdev_watch_fd = fd;
}

static void service_evdev_watch(BlitRuntime *runtime)
{
    char buffer[4096];
    ssize_t received;

    if (runtime->evdev_watch_fd < 0)
        return;
    for (;;) {
        received = read(runtime->evdev_watch_fd, buffer, sizeof(buffer));
        if (received > 0) {
            runtime->evdev_rescan_requested = 1;
            runtime->evdev_resettle_us = monotonic_us() +
                BLIT_EVDEV_RESETTLE_US;
            continue;
        }
        if (received < 0 && (errno == EINTR || errno == EAGAIN ||
                             errno == EWOULDBLOCK))
            return;
        close(runtime->evdev_watch_fd);
        runtime->evdev_watch_fd = -1;
        return;
    }
}

/* Walk every evdev path once.  `announce` reports a discovery as a reconnect,
   which is right for a hotplug and noise at boot. */
/* Retire whatever the last scan did not account for.
 *
 * Separate from the scan, and deferred until the opener has answered for
 * everything it was asked about, because since issue #16 the scan does not
 * open anything itself: it posts requests. "Did this scan see the device?"
 * cannot be answered at the end of a scan that has not happened yet, and
 * answering it there marked every device present forever -- which is what two
 * gates caught the moment the opener landed. */
static void retire_absent_input_devices(BlitRuntime *runtime, int announce)
{
    int index;

    for (index = 0; index < BLIT_MAX_INPUT_DEVICES; ++index) {
        BlitInputDevice *device = &runtime->input_devices[index];
        if (!device->used)
            continue;
        /* A device the poll loop still holds open is present whatever the
           scan saw: a fully claimed device is not re-probed. */
        if (input_device_open_kinds(runtime, device) != 0)
            device->seen = 1;
        if (device->seen)
            continue;
        if (device->present) {
            device->present = 0;
            ++device->revision;
            ++runtime->input_devices_revision;
            if (announce)
                broadcast_input_device_changed(runtime, device, "absent");
        }
        /* A configured device stays in the table while it is unplugged, so
           its configuration is still there when it comes back. An
           unconfigured one has nothing worth remembering. */
        if (input_device_configured(device))
            continue;
        if (announce)
            broadcast_input_device_changed(runtime, device, "removed");
        /* A reused record's xkb state is the old keyboard's (ADR 0231). */
        if (device->xkb_state != NULL)
            xkb_state_unref(device->xkb_state);
        if (device->compose != NULL)
            xkb_compose_state_unref(device->compose);
        memset(device, 0, sizeof(*device));
        ++runtime->input_devices_revision;
    }
}

static void scan_evdev_devices(BlitRuntime *runtime, int announce)
{
    int index;

    for (index = 0; index < BLIT_MAX_INPUT_DEVICES; ++index)
        runtime->input_devices[index].seen = 0;
    for (index = 0; index < 32; ++index) {
        char path[192];
        snprintf(path, sizeof(path), "%s/event%d", evdev_root(), index);
        evdev_register_path(runtime, path, announce);
    }
    if (runtime->opener_running && runtime->opener_pending_count > 0) {
        /* The answers are still coming. service_evdev_opener runs the sweep
           when the last one lands. */
        runtime->scan_sweep_pending = 1;
        runtime->scan_sweep_announce = announce;
        return;
    }
    retire_absent_input_devices(runtime, announce);
}

static void reconnect_evdev_devices(BlitRuntime *runtime)
{
    /* The second look after a burst. Whatever the first scan caught
       mid-removal is caught here, and this is the only path that retires a
       device nothing else will ever ask about again. */
    if (runtime->evdev_resettle_us != 0 &&
        monotonic_us() >= runtime->evdev_resettle_us) {
        runtime->evdev_resettle_us = 0;
        runtime->evdev_rescan_requested = 1;
    }
    if (!runtime->evdev_rescan_requested)
        return;
    runtime->evdev_rescan_requested = 0;
    scan_evdev_devices(runtime, 1);
}

#endif
