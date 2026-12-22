#ifndef BLIT_SESSIONS_H
#define BLIT_SESSIONS_H

/* Sessions: input routes to them, their processes, login, Hibr's desktop.
   Part of blit_server.c (ADR 0248). */

static BlitSession *find_session_id(BlitRuntime *runtime,
                                    unsigned long long session_id)
{
    int i;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        if (runtime->sessions[i].used && runtime->sessions[i].id == session_id)
            return &runtime->sessions[i];
    }
    return NULL;
}

static void retire_session_surface(BlitRuntime *runtime,
                                   BlitSession *session)
{
    BlitSurface *surface;
    char target_id[128];

    if (runtime == NULL || session == NULL)
        return;
    if (session->surface_retired)
        return;
    surface = find_surface_id(runtime, session->id);
    if (surface != NULL && surface->used) {
        terminal_clear_active_screen(surface);
        surface->frame_open = 0;
        surface->cursor_visible = 0;
        ++surface->revision;
    }
    snprintf(target_id, sizeof(target_id), "session-%llu", session->id);
    disable_input_routes_for_target(runtime, target_id);
    session->focused = 0;
    session->surface_retired = 1;
    runtime->render_pending = 1;
}

static BlitInputRoute *find_input_route(BlitRuntime *runtime,
                                        const char *route_id)
{
    int i;

    for (i = 0; i < 16; ++i)
        if (runtime->input_routes[i].used &&
            strcmp(runtime->input_routes[i].id, route_id) == 0)
            return &runtime->input_routes[i];
    return NULL;
}

/* Resolve where this input goes.
 *
 * The order is: the physical device's own route, then the aggregate route for
 * its kind, then the caller's own fallback (focus, or the surface under the
 * pointer). A device route that exists but is disabled falls through rather
 * than blocking, so disabling a route restores the previous behaviour instead
 * of dropping the device's input.
 *
 * `device_id` remains the aggregate identity -- "evdev-keyboard",
 * "evdev-pointer", "evdev-gamepad" -- because that string is also what the
 * event stream publishes. The per-device decision comes from
 * runtime->input_source, not from this argument. */
static BlitSession *input_route_target(BlitRuntime *runtime,
                                       const char *device_id)
{
    int i;

    if (runtime->input_source != NULL &&
        runtime->input_source->route_enabled &&
        strncmp(runtime->input_source->route_target, "session-", 8) == 0) {
        BlitSession *session = find_session_id(runtime,
            strtoull(runtime->input_source->route_target + 8, NULL, 10));
        if (session != NULL && session->pty_fd >= 0)
            return session;
    }
    for (i = 0; i < 16; ++i) {
        BlitInputRoute *route = &runtime->input_routes[i];
        BlitSession *session;
        if (!route->used || !route->enabled ||
            strcmp(route->device_id, device_id) != 0)
            continue;
        if (strncmp(route->target_session_id, "session-", 8) != 0)
            continue;
        session = find_session_id(runtime,
            strtoull(route->target_session_id + 8, NULL, 10));
        if (session != NULL && session->pty_fd >= 0)
            return session;
    }
    return NULL;
}

static void input_routes_json(const BlitRuntime *runtime, char *body,
                              size_t capacity)
{
    size_t used = 0;
    int i;
    int first = 1;

    used += (size_t)snprintf(body + used, capacity - used,
                             "{\"revision\":%llu,\"routes\":[",
                             runtime->input_routes_revision);
    for (i = 0; i < 16 && used < capacity; ++i) {
        const BlitInputRoute *route = &runtime->input_routes[i];
        if (!route->used)
            continue;
        used += (size_t)snprintf(body + used, capacity - used,
            "%s{\"id\":\"%s\",\"device_id\":\"%s\","
            "\"target_session_id\":\"%s\",\"enabled\":%s}",
            first ? "" : ",",
            route->id, route->device_id, route->target_session_id,
            route->enabled ? "true" : "false");
        first = 0;
    }
    snprintf(body + used, capacity - used, "]}");
}

static void disable_input_routes_for_target(BlitRuntime *runtime,
                                            const char *target_id)
{
    int i;
    int changed = 0;

    if (runtime == NULL || target_id == NULL || target_id[0] == '\0')
        return;
    for (i = 0; i < 16; ++i) {
        BlitInputRoute *route = &runtime->input_routes[i];
        if (route->used && route->enabled &&
            strcmp(route->target_session_id, target_id) == 0) {
            route->enabled = 0;
            changed = 1;
        }
    }
    if (changed)
        ++runtime->input_routes_revision;
    /* A per-device route to a session that is gone has to be disabled by the
       same rule, and the controller told -- otherwise a device is routed at a
       dead session and its input silently goes nowhere. The target is kept so
       a panel can still show what it was pointed at. */
    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i) {
        BlitInputDevice *device = &runtime->input_devices[i];
        if (!device->used || !device->route_enabled ||
            strcmp(device->route_target, target_id) != 0)
            continue;
        device->route_enabled = 0;
        ++device->revision;
        ++runtime->input_devices_revision;
        broadcast_input_device_changed(runtime, device, "configured");
    }
}

static unsigned int evdev_mouse_button_aggregate(const BlitRuntime *runtime)
{
    unsigned int buttons = 0;
    int i;

    for (i = 0; i < runtime->evdev_mouse_count; ++i)
        buttons |= runtime->evdev_mouse_buttons[i];
    return buttons;
}

static void dispatch_evdev_mouse_button(BlitRuntime *runtime, int device_index,
                                        int button, int pressed);

/* A touchpad's buttons, as blit_touchpad.h answered them: a press or
   release, then any whole click from a tap. */
static void dispatch_touchpad_buttons(BlitRuntime *runtime, int device_index,
                                      BlitInputDevice *configuration,
                                      const BlitTouchpadOut *pad)
{
    if (pad->button_changed) {
        ++runtime->diagnostic_evdev_mouse_button_events;
        if (configuration != NULL)
            ++configuration->pointer_buttons;
        dispatch_evdev_mouse_button(runtime, device_index, pad->button,
                                    pad->button_pressed);
    }
    if (pad->tap_button >= 0) {
        ++runtime->diagnostic_evdev_mouse_button_events;
        if (configuration != NULL)
            configuration->pointer_buttons += 2;
        dispatch_evdev_mouse_button(runtime, device_index, pad->tap_button, 1);
        dispatch_evdev_mouse_button(runtime, device_index, pad->tap_button, 0);
    }
}

/* ADR 0193: a held tap that no touch came for is let go at its deadline.
   Called every pass; the loop's wait is clamped to the nearest one. */
static void service_touchpad_deadlines(BlitRuntime *runtime, uint64_t now)
{
    int i;
    for (i = 0; i < runtime->evdev_mouse_count; ++i) {
        BlitTouchpadOut pad;
        if (!runtime->evdev_touchpads[i].active ||
            !blit_touchpad_tick(&runtime->evdev_touchpads[i], (long long)now,
                                &pad))
            continue;
        runtime->input_source = input_device_for_slot(
            runtime, runtime->evdev_mouse_paths, i);
        dispatch_touchpad_buttons(runtime, i, runtime->input_source, &pad);
        update_evdev_pointer(runtime);
    }
}

/* Milliseconds until the nearest touchpad deadline, or -1 for none. */
static int touchpad_deadline_wait_ms(const BlitRuntime *runtime, uint64_t now)
{
    int i, wait = -1;
    for (i = 0; i < runtime->evdev_mouse_count; ++i) {
        const BlitTouchpad *t = &runtime->evdev_touchpads[i];
        int ms;
        if (!t->active || !t->tap_held || t->dragging || t->due_us == 0)
            continue;
        ms = (long long)now >= t->due_us ? 0 :
            (int)((t->due_us - (long long)now + 999LL) / 1000LL);
        if (wait < 0 || ms < wait) wait = ms;
    }
    return wait;
}

static void dispatch_evdev_mouse_button(BlitRuntime *runtime, int device_index,
                                        int button, int pressed)
{
    unsigned int bit;
    unsigned int before;
    unsigned int after;

    if (runtime == NULL || device_index < 0 ||
        device_index >= runtime->evdev_mouse_count ||
        !pointer_button_valid(button))
        return;
    bit = 1U << button;
    /* The per-device masks are the authoritative evdev state.  Do not use
       the logical mask here: API input may update that mask between two
       evdev devices, which can suppress a transition without recording the
       duplicate as a coalesced multi-device event. */
    before = evdev_mouse_button_aggregate(runtime);
    if (pressed)
        runtime->evdev_mouse_buttons[device_index] |= bit;
    else
        runtime->evdev_mouse_buttons[device_index] &= ~bit;
    after = evdev_mouse_button_aggregate(runtime);
    if (getenv("BLIT_TRACE_MOUSE_BUTTONS") != NULL)
        fprintf(stderr,
                "blit: evdev button device=%d path=%s button=%d pressed=%d "
                "before=0x%x after=0x%x\n",
                device_index, runtime->evdev_mouse_paths[device_index],
                button, pressed, before, after);
    if ((before & bit) == (after & bit)) {
        ++runtime->diagnostic_evdev_mouse_button_state_coalesced;
        return;
    }
    dispatch_pointer_button(runtime, button, pressed, "evdev-pointer");
}

static void remove_evdev_mouse(BlitRuntime *runtime, int index)
{
    int i;
    unsigned int released;
    unsigned int to_release;
    if (index < 0 || index >= runtime->evdev_mouse_count)
        return;
    if (runtime->evdev_mouse_fds[index] >= 0)
        close(runtime->evdev_mouse_fds[index]);
    released = runtime->evdev_mouse_buttons[index];
    for (i = index; i + 1 < runtime->evdev_mouse_count; ++i) {
        runtime->evdev_mouse_fds[i] = runtime->evdev_mouse_fds[i + 1];
        snprintf(runtime->evdev_mouse_paths[i],
                 sizeof(runtime->evdev_mouse_paths[i]), "%s",
                 runtime->evdev_mouse_paths[i + 1]);
        runtime->evdev_mouse_reported[i] = runtime->evdev_mouse_reported[i + 1];
        runtime->evdev_mouse_buttons[i] = runtime->evdev_mouse_buttons[i + 1];
        runtime->evdev_touchpads[i] = runtime->evdev_touchpads[i + 1];
    }
    --runtime->evdev_mouse_count;
    runtime->evdev_mouse_fds[runtime->evdev_mouse_count] = -1;
    runtime->evdev_mouse_paths[runtime->evdev_mouse_count][0] = '\0';
    runtime->evdev_mouse_reported[runtime->evdev_mouse_count] = 0;
    runtime->evdev_mouse_buttons[runtime->evdev_mouse_count] = 0;
    memset(&runtime->evdev_touchpads[runtime->evdev_mouse_count], 0,
           sizeof(runtime->evdev_touchpads[0]));
    /* Keep the configured route across hotplug.  Device availability is
       reported independently; a reconnect should resume the same route
       without requiring a controller to recreate it. */
    runtime->evdev_rescan_requested = 1;
    to_release = released & ~evdev_mouse_button_aggregate(runtime);
    for (i = 0; i < 3; ++i)
        if (to_release & (1U << i))
            dispatch_pointer_button(runtime, i, 0, "evdev-pointer");
}

static void remove_evdev_keyboard(BlitRuntime *runtime, int index)
{
    int i;
    if (index < 0 || index >= runtime->evdev_keyboard_count)
        return;
    if (runtime->evdev_keyboard_fds[index] >= 0)
        close(runtime->evdev_keyboard_fds[index]);
    for (i = index; i + 1 < runtime->evdev_keyboard_count; ++i) {
        runtime->evdev_keyboard_fds[i] = runtime->evdev_keyboard_fds[i + 1];
        snprintf(runtime->evdev_keyboard_paths[i],
                 sizeof(runtime->evdev_keyboard_paths[i]), "%s",
                 runtime->evdev_keyboard_paths[i + 1]);
        runtime->evdev_keyboard_reported[i] =
            runtime->evdev_keyboard_reported[i + 1];
        /* The per-device counters are indexed by slot, so they must follow
           the device when the array is compacted or a hotplug would
           attribute one keyboard's events to another. */
    }
    --runtime->evdev_keyboard_count;
    runtime->evdev_keyboard_fds[runtime->evdev_keyboard_count] = -1;
    runtime->evdev_keyboard_paths[runtime->evdev_keyboard_count][0] = '\0';
    runtime->evdev_keyboard_reported[runtime->evdev_keyboard_count] = 0;
    /* Keep the configured route across hotplug; it becomes effective again
       when a keyboard is discovered. */
    runtime->evdev_rescan_requested = 1;
}

static void remove_evdev_gamepad(BlitRuntime *runtime, int index)
{
    int i;
    if (index < 0 || index >= runtime->evdev_gamepad_count)
        return;
    if (runtime->evdev_gamepad_fds[index] >= 0)
        close(runtime->evdev_gamepad_fds[index]);
    for (i = index; i + 1 < runtime->evdev_gamepad_count; ++i) {
        runtime->evdev_gamepad_fds[i] = runtime->evdev_gamepad_fds[i + 1];
        snprintf(runtime->evdev_gamepad_paths[i],
                 sizeof(runtime->evdev_gamepad_paths[i]), "%s",
                 runtime->evdev_gamepad_paths[i + 1]);
        runtime->evdev_gamepad_reported[i] =
            runtime->evdev_gamepad_reported[i + 1];
    }
    --runtime->evdev_gamepad_count;
    runtime->evdev_gamepad_fds[runtime->evdev_gamepad_count] = -1;
    runtime->evdev_gamepad_paths[runtime->evdev_gamepad_count][0] = '\0';
    runtime->evdev_gamepad_reported[runtime->evdev_gamepad_count] = 0;
    /* Keep the configured route across hotplug; availability is observable
       through the device inventory and diagnostics. */
    runtime->evdev_rescan_requested = 1;
}

/* Release every fd the poll set holds for one node.
 *
 * Disabling a device has to actually let go of it, not merely stop reading:
 * an fd Blit keeps open is a device the rest of the system still sees as
 * taken. The removals request a rescan, and evdev_register_path refuses to
 * re-claim a device whose configuration says disabled, so the next scan
 * leaves it alone. */
static int release_input_device_fds(BlitRuntime *runtime, const char *node)
{
    int released = 0;
    int i;
    int keyboard_released = 0;

    for (i = runtime->evdev_mouse_count - 1; i >= 0; --i)
        if (strcmp(runtime->evdev_mouse_paths[i], node) == 0) {
            remove_evdev_mouse(runtime, i);
            ++released;
        }
    for (i = runtime->evdev_keyboard_count - 1; i >= 0; --i)
        if (strcmp(runtime->evdev_keyboard_paths[i], node) == 0) {
            remove_evdev_keyboard(runtime, i);
            keyboard_released = 1;
            ++released;
        }
    for (i = runtime->evdev_gamepad_count - 1; i >= 0; --i)
        if (strcmp(runtime->evdev_gamepad_paths[i], node) == 0) {
            remove_evdev_gamepad(runtime, i);
            ++released;
        }
    /* A keyboard that went away while a modifier was held would leave it
       stuck down for every other keyboard. The device-lost path does this at
       its call site rather than inside remove_evdev_keyboard, so this does
       too. */
    if (keyboard_released)
        evdev_sync_modifiers(runtime);
    return released;
}

static int display_id_is_known(const BlitRuntime *runtime, const char *display_id)
{
    char expected[128];
    int i;

    if (display_id == NULL || display_id[0] == '\0')
        return 1;
    for (i = 0; i < runtime->display_count; ++i) {
        snprintf(expected, sizeof(expected), "display-%llu",
                 runtime->displays[i].id);
        if (strcmp(display_id, expected) == 0)
            return 1;
    }
    return 0;
}

static int display_index_for_id(const BlitRuntime *runtime,
                                const char *display_id)
{
    char expected[128];
    int i;

    for (i = 0; i < runtime->display_count; ++i) {
        snprintf(expected, sizeof(expected), "display-%llu",
                 runtime->displays[i].id);
        if (strcmp(display_id, expected) == 0)
            return i;
    }
    return -1;
}

static int display_index_at(const BlitRuntime *runtime, float x, float y)
{
    int i;

    for (i = 0; i < runtime->display_count; ++i) {
        const BlitRect *bounds = &runtime->displays[i].bounds;
        if (x >= bounds->x && x < bounds->x + bounds->w &&
            y >= bounds->y && y < bounds->y + bounds->h)
            return i;
    }
    return -1;
}

/* ADR 0204: relative motion is physical. On a zoomed display a count moves
   the logical pointer 100 / zoom of a pixel, so the pointer crosses that
   panel at the speed it crosses any other. */
static float pointer_zoom_scale(const BlitRuntime *runtime)
{
    int display = display_index_at(runtime, runtime->evdev_mouse_x, runtime->evdev_mouse_y);
    return display >= 0 && runtime->displays[display].zoom > 100 ?
        100.0f / (float)runtime->displays[display].zoom : 1.0f;
}

static void apply_display_placements(BlitRuntime *runtime,
                                     char ids[][128], int *xs, int *ys,
                                     int count)
{
    int i;
    int output_index;

    for (i = 0; i < count; ++i) {
        int display_index = display_index_for_id(runtime, ids[i]);
        if (display_index < 0) continue;
        runtime->displays[display_index].bounds.x = xs[i];
        runtime->displays[display_index].bounds.y = ys[i];
        blit_kms_set_display_position(runtime->kms, display_index,
                                      xs[i], ys[i]);
    }
    for (output_index = 0; output_index < runtime->output_count;
         ++output_index)
        runtime->outputs[output_index].initialized = 0;
    runtime->pointer_output = output_index_for_display_index(runtime,
            display_index_at(runtime, runtime->pointer_x,
                             runtime->pointer_y));
    runtime->pointer_dirty_outputs = all_output_mask(runtime);
    runtime->pointer_dirty = runtime->pointer_dirty_outputs != 0;
    runtime->render_pending = 1;
}

static BlitPane *find_pane_id(BlitRuntime *runtime, const char *pane_id)
{
    int i;

    if (pane_id == NULL || pane_id[0] == '\0')
        return NULL;
    for (i = 0; i < runtime->pane_count; ++i)
        if (runtime->panes[i].used && strcmp(runtime->panes[i].id, pane_id) == 0)
            return &runtime->panes[i];
    return NULL;
}

static BlitSession *find_session(BlitRuntime *runtime, const char *path)
{
    const char *prefix = "/v1/terminal-sessions/";
    const char *id;
    unsigned long long session_id;

    if (strncmp(path, prefix, strlen(prefix)) != 0)
        return NULL;
    id = path + strlen(prefix);
    session_id = strtoull(id, NULL, 10);
    return find_session_id(runtime, session_id);
}

static void refresh_session_state(BlitRuntime *runtime, BlitSession *session)
{
    int status;
    pid_t result;
    char target_id[128];

    if (!session->used ||
        (strcmp(session->state, "running") != 0))
        return;
    snprintf(target_id, sizeof(target_id), "session-%llu", session->id);
    result = waitpid(session->process_id, &status, WNOHANG);
    if (result == session->process_id) {
        if (WIFEXITED(status)) {
            session->exit_code = WEXITSTATUS(status);
            if (session->login_manager || !session->hibr_process ||
                session->hibr_desktop_join)
                snprintf(session->state, sizeof(session->state),
                         session->exit_code == 0 ? "stopped" : "failed");
        } else if (WIFSIGNALED(status)) {
            session->exit_code = 128 + WTERMSIG(status);
            if (session->login_manager || !session->hibr_process ||
                session->hibr_desktop_join)
                snprintf(session->state, sizeof(session->state), "failed");
        } else {
            session->exit_code = -1;
            if (session->login_manager || !session->hibr_process ||
                session->hibr_desktop_join)
                snprintf(session->state, sizeof(session->state), "failed");
        }
        session->child_exited = 1;
        session->terminal_pointer_lock = 0;
        session->terminal_pointer_depth = 0;
        /* Keep the PTY readable after waitpid reaps the child.  The child may
           have emitted final terminal bytes (including an OSC title or a
           protocol reply) immediately before exit.  Do not retire the
           surface here: service_session_output must drain those bytes before
           it observes EOF and closes the PTY. */
        if (session->login_manager || !session->hibr_process ||
            session->hibr_desktop_join) {
            disable_input_routes_for_target(runtime, target_id);
            remove_session_streams(runtime, target_id);
        }
    } else if (result < 0 && errno != EINTR) {
        session->exit_code = -1;
        if (session->login_manager || !session->hibr_process ||
            session->hibr_desktop_join)
            snprintf(session->state, sizeof(session->state), "failed");
        session->child_exited = 1;
        if (session->pty_fd >= 0) {
            close(session->pty_fd);
            session->pty_fd = -1;
        }
        if (session->login_manager || !session->hibr_process ||
            session->hibr_desktop_join) {
            retire_session_surface(runtime, session);
            disable_input_routes_for_target(runtime, target_id);
            remove_session_streams(runtime, target_id);
        }
    }
}

/* Hibr's ordinary desktop path deliberately creates a detached `hold`
   owner.  The process initially launched by Blit is then only the attach
   client; its desktop and hold supervisor are reparented to init.  A PTY
   resize delivered to the attach client therefore cannot wake the actual
   desktop. Hibr inherits BLIT_SESSION_TOKEN through that handoff, which gives
   Blit a unique, ownership-scoped way to finish the resize contract without
   modifying Hibr or signalling stale/unrelated processes. */
static int process_has_blit_session(pid_t pid, const char *session_token)
{
    char path[64];
    char needle[64];
    unsigned char environment[16384];
    ssize_t length;
    size_t offset;

    snprintf(path, sizeof(path), "/proc/%ld/environ", (long)pid);
    snprintf(needle, sizeof(needle), "BLIT_SESSION_TOKEN=%s", session_token);
    {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return 0;
        length = read(fd, environment, sizeof(environment) - 1);
        close(fd);
    }
    if (length <= 0)
        return 0;
    environment[length] = '\0';
    offset = 0;
    while (offset < (size_t)length) {
        size_t entry_length = strlen((char *)environment + offset);
        if (entry_length == strlen(needle) &&
            memcmp(environment + offset, needle, entry_length) == 0)
            return 1;
        offset += entry_length + 1;
    }
    return 0;
}

static pid_t process_parent_pid(pid_t pid)
{
    char path[64];
    char stat_line[4096];
    char *close_paren;
    char state;
    long parent;
    int fd;
    ssize_t length;

    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return (pid_t)-1;
    length = read(fd, stat_line, sizeof(stat_line) - 1);
    close(fd);
    if (length <= 0)
        return (pid_t)-1;
    stat_line[length] = '\0';
    close_paren = strrchr(stat_line, ')');
    if (close_paren == NULL ||
        sscanf(close_paren + 2, "%c %ld", &state, &parent) != 2 ||
        parent < 1 || parent > INT_MAX)
        return (pid_t)-1;
    return (pid_t)parent;
}

static int process_is_descendant(pid_t pid, pid_t ancestor)
{
    int depth;

    for (depth = 0; depth < 8 && pid > 1; ++depth) {
        pid = process_parent_pid(pid);
        if (pid == ancestor)
            return 1;
    }
    return 0;
}

static int signal_process_group(pid_t pid)
{
    /* Hibr's desktop parent is the process-group leader. Use the exact
       negative-PID operation that the kernel exposes for that group; a
       getpgid() round trip is unnecessary and obscures failures on older
       libc/TCC combinations. */
    if (pid > 1 && kill(-pid, SIGWINCH) == 0)
        return 1;
    return kill(pid, SIGWINCH) == 0;
}

static void force_resize_fd(int fd, const struct winsize *size)
{
    struct winsize kick;

    if (fd < 0 || size == NULL)
        return;
    kick = *size;
    if (kick.ws_row > 1)
        --kick.ws_row;
    else if (kick.ws_col > 1)
        --kick.ws_col;
    else
        return;
    if (size->ws_ypixel > 0 && size->ws_row > 0)
        kick.ws_ypixel = (unsigned short)((unsigned long long)size->ws_ypixel *
                                          kick.ws_row / size->ws_row);
    if (kick.ws_xpixel > 0 && size->ws_xpixel > 0 && size->ws_col > 0 &&
        kick.ws_col != size->ws_col)
        kick.ws_xpixel = (unsigned short)((unsigned long long)size->ws_xpixel *
                                          kick.ws_col / size->ws_col);
    ioctl(fd, TIOCSWINSZ, &kick);
    ioctl(fd, TIOCSWINSZ, size);
}

static void force_resize_process_fds(pid_t pid, const struct winsize *size)
{
    char path[64];
    int stream;
    int fd;

    for (stream = 0; stream < 3; ++stream) {
        snprintf(path, sizeof(path), "/proc/%ld/fd/%d", (long)pid, stream);
        fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            force_resize_fd(fd, size);
            close(fd);
        }
    }
}

static int reassert_hibr_session_processes(BlitSession *session,
                                           const struct winsize *size)
{
    DIR *directory;
    struct dirent *entry;
    int matched = 0;

    directory = opendir("/proc");
    if (directory == NULL)
        return 0;
    while ((entry = readdir(directory)) != NULL) {
        char *end;
        unsigned long value;
        pid_t pid;

        if (entry->d_name[0] < '1' || entry->d_name[0] > '9')
            continue;
        value = strtoul(entry->d_name, &end, 10);
        if (*end != '\0' || value == 0 || value > (unsigned long)INT_MAX)
            continue;
        pid = (pid_t)value;
        if (pid == getpid() ||
            (session->hibr_owner_registered && pid != session->hibr_owner_pid) ||
            !process_has_blit_session(pid, session->hibr_session_token))
            continue;
        force_resize_process_fds(pid, size);
        if (signal_process_group(pid))
            ++matched;
        /* Hibr's hold layer may retain the exported token on its owner while
           launching the actual desktop in a fresh process group. Follow only
           that bounded descendant tree so stale sessions and unrelated users
           cannot receive Blit's resize signal. */
        {
            DIR *children = opendir("/proc");
            struct dirent *child_entry;
            if (children != NULL) {
                while ((child_entry = readdir(children)) != NULL) {
                    char *child_end;
                    unsigned long child_value;
                    pid_t child_pid;

                    if (child_entry->d_name[0] < '1' ||
                        child_entry->d_name[0] > '9')
                        continue;
                    child_value = strtoul(child_entry->d_name, &child_end, 10);
                    if (*child_end != '\0' || child_value == 0 ||
                        child_value > (unsigned long)INT_MAX)
                        continue;
                    child_pid = (pid_t)child_value;
                    if (child_pid == pid ||
                        !process_is_descendant(child_pid, pid))
                        continue;
                    force_resize_process_fds(child_pid, size);
                    /* Some Hibr desktop generations install the resize
                       handler only in the child, not in the process-group
                       leader. Deliver both forms to make the PTY boundary
                       deterministic across those generations. */
                    if (signal_process_group(child_pid))
                        ++matched;
                    if (kill(child_pid, SIGWINCH) == 0)
                        ++matched;
                }
                closedir(children);
            }
        }
    }
    closedir(directory);
    return matched;
}

/* TIOCSWINSZ is permitted to suppress SIGWINCH when the geometry is already
   equal to the requested value.  A held Hibr desktop can start on its
   24-row fallback, while Blit's canonical pane is already installed on the
   attach PTY; repeating the canonical size then leaves Hibr's first layout
   at the fallback height.  Use one bounded, ownership-scoped geometry
   transition to force the hold client to publish the canonical size.  The
   surface never exposes the temporary size; this is only a PTY notification
   transaction and is used after Hibr's token-bearing processes are found. */
static int force_hibr_session_resize(BlitSession *session,
                                      const struct winsize *size)
{
    struct winsize kick;

    if (session == NULL || size == NULL || session->pty_fd < 0)
        return 0;
    kick = *size;
    if (kick.ws_row > 1)
        --kick.ws_row;
    else if (kick.ws_col > 1)
        --kick.ws_col;
    else
        return 0;
    if (size->ws_ypixel > 0 && size->ws_row > 0)
        kick.ws_ypixel = (unsigned short)((unsigned long long)size->ws_ypixel *
                                          kick.ws_row / size->ws_row);
    if (kick.ws_xpixel > 0 && size->ws_xpixel > 0 && size->ws_col > 0 &&
        kick.ws_col != size->ws_col)
        kick.ws_xpixel = (unsigned short)((unsigned long long)size->ws_xpixel *
                                          kick.ws_col / size->ws_col);
    if (ioctl(session->pty_fd, TIOCSWINSZ, &kick) < 0 ||
        ioctl(session->pty_fd, TIOCSWINSZ, size) < 0)
        return 0;
    return 1;
}

/* Issue #32. An owner that registered and then never painted leaves a desktop
   that every status check calls healthy and that shows nothing.
   Deliberately its own pass rather than part of the reassert loop: that loop
   stops re-arming after its bounded window -- about eight seconds on a host
   where the owner group is found immediately -- so a check inside it never
   runs long enough to see this. That is exactly how an earlier version of
   this passed its gate and reported nothing on the live host.
   Not fatal, unlike an owner that never registers at all: a slow desktop is
   still a desktop, and killing one for being slow would be worse than the
   blankness it prevents. */
static void service_unpainted_desktops(BlitRuntime *runtime, uint64_t now)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        char detail[256];

        if (!session->used || session->hibr_desktop_join ||
            session->hibr_unpainted_reported ||
            !session->hibr_owner_registered ||
            session->hibr_owner_writes != 0 ||
            session->hibr_owner_registered_us == 0 ||
            now <= session->hibr_owner_registered_us + BLIT_HIBR_UNPAINTED_US)
            continue;
        session->hibr_unpainted_reported = 1;
        snprintf(detail, sizeof(detail),
                 "session-%llu registered a Hibr owner %llu seconds ago and "
                 "has had no cell request accepted%s; the surface holds "
                 "whatever it did, which on a reattachment is nothing",
                 session->id,
                 (unsigned long long)(BLIT_HIBR_UNPAINTED_US / 1000000ULL),
                 session->hibr_resume_requested ?
                     " (--resume: the held session's own provider did not "
                     "survive this server)" : "");
        diagnostic_log(runtime, "error", "hibr_desktop_unpainted", detail);
    }
}

/* A layout resize of a Hibr session -- a font change reflowing the pane, a
   new grid. Until the startup/attach loop has settled it starts that loop
   again, as it always did, since the desktop may not be listening yet. Once
   settled, a resize that changed the geometry already signalled the desktop
   through TIOCSWINSZ, and starting the loop again only kicked a running
   desktop one row shorter and back every 250 ms for eight seconds, each
   kick a clear and a repaint (blit#136); one that changed nothing gets a
   single pass. While a startup or attach repair is still running it is
   left to finish its own window, rather than started again from nothing,
   which stretched it by eight seconds per font change. */
static void arm_layout_reassert(BlitSession *session, int changed)
{
    if (!session->hibr_process)
        return;
    if (session->attach_unsettled) {
        if (session->attach_reassert_pending)
            return;
        session->attach_reassert_pending = 1;
        session->attach_reassert_due_us = monotonic_us();
        session->attach_reassert_attempts = 0;
        session->attach_reassert_max_attempts = 32;
        return;
    }
    if (changed)
        return;
    session->attach_reassert_pending = 1;
    session->attach_reassert_due_us = monotonic_us();
    session->attach_reassert_attempts = 0;
    session->attach_reassert_max_attempts = 1;
}

static void service_attach_reasserts(BlitRuntime *runtime, uint64_t now)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        BlitSurface *surface;
        struct winsize size;
        int signalled = 0;
        int signal_errno = 0;
        int hibr_matches;
        char discovery_detail[160];

        if (!session->used || !session->attach_reassert_pending ||
            now < session->attach_reassert_due_us)
            continue;
        session->attach_reassert_pending = 0;
        if (session->pty_fd < 0 && !session->hibr_process)
            continue;
        /* A PTY program's geometry is reasserted once it has written
           (output_seen, #155); Hibr's own process from the start. */
        if (strcmp(session->state, "running") != 0 ||
            (!session->hibr_process && !session->output_seen)) {
            if (session->hibr_process) {
                session->attach_reassert_pending = 1;
                session->attach_reassert_due_us = now + 250000ULL;
            }
            continue;
        }
        surface = find_surface_id(runtime, session->id);
        if (surface == NULL)
            continue;
        memset(&size, 0, sizeof(size));
        size.ws_col = (unsigned short)surface->width;
        size.ws_row = (unsigned short)surface->height;
        size.ws_xpixel = (unsigned short)(surface->width *
                                          session->terminal_cell_width);
        size.ws_ypixel = (unsigned short)(surface->height *
                                           session->terminal_cell_height);
        if (session->pty_fd >= 0 && ioctl(session->pty_fd, TIOCSWINSZ, &size) < 0) {
            fprintf(stderr, "blit: attach reassert resize for session %llu failed: %s\n",
                    session->id, strerror(errno));
            continue;
        }
        /* forkpty makes the child the PTY foreground process group.  The
           explicit signal is intentional: it makes the PTY resize/reassert
           contract deterministic for hosts whose kernel/PTY path does not
           deliver SIGWINCH from the master ioctl. */
        /* A Hibr session's own process may have exited while the session
           runs on (the hold keeps it): then there is no process to signal,
           and that is not a failure to report (Gitea #218). */
        if (!session->child_exited) {
            if (kill(-session->process_id, SIGWINCH) == 0 ||
                kill(session->process_id, SIGWINCH) == 0)
                signalled = 1;
            else
                signal_errno = errno;
        }
        hibr_matches = reassert_hibr_session_processes(session, &size);
        /* The attach PTY itself is the authoritative Hibr client boundary.
           Force one real geometry transition even when the detached hold
           owner cannot yet be discovered; same-size TIOCSWINSZ is allowed to
           suppress SIGWINCH, which is exactly the partial-first-layout case
           this bounded transaction repairs. */
        if (force_hibr_session_resize(session, &size)) {
            signalled = 1;
        }
        if (hibr_matches > 0)
            ++session->attach_reassert_hibr_matches;
        snprintf(discovery_detail, sizeof(discovery_detail),
             "session=%llu attempt=%d matches=%d groups=%d exited=%d", session->id,
                 session->attach_reassert_attempts + 1, hibr_matches,
             session->attach_reassert_hibr_matches, session->child_exited);
        diagnostic_log(runtime, "info", "hibr_resize_discovery",
                       discovery_detail);
        if (!signalled && signal_errno != 0)
            fprintf(stderr, "blit: attach reassert signal for session %llu failed: %s\n",
                    session->id, strerror(signal_errno));

        ++session->attach_reassert_attempts;
        /* An explicitly external Hibr provider must complete the adapter
           ownership handshake.  The packaged desktop uses Hibr's native
           console and its PTY is the source of truth, so it must not be
           rejected for lacking an API owner. */
        if (session->hibr_process && !session->hibr_desktop_join &&
            session_surface_is_owner_authored(session) &&
            !session->hibr_owner_registered &&
            session->attach_reassert_attempts >=
                session->attach_reassert_max_attempts &&
            session->attach_reassert_hibr_matches == 0 &&
            !session->hibr_attach_unresolved) {
            session->hibr_attach_unresolved = 1;
            diagnostic_log(runtime, "error", "hibr_attach_unresolved",
                           "Hibr desktop adapter owner was not registered; refusing a misleading running session");
            terminate_session_process(session->process_id);
            session->exit_code = 78;
            session->child_exited = 1;
            snprintf(session->state, sizeof(session->state), "failed");
            if (session->pty_fd >= 0) {
                close(session->pty_fd);
                session->pty_fd = -1;
            }
            retire_session_surface(runtime, session);
            {
                char target_id[128];
                snprintf(target_id, sizeof(target_id), "session-%llu",
                         session->id);
                disable_input_routes_for_target(runtime, target_id);
            }
        }
        /* Startup output can arrive before Hibr has installed its resize
           handling.  A single SIGWINCH is therefore not a reliable attach
           contract.  Retry for a bounded two-and-a-half second window; this
           remains Blit's PTY boundary and never injects user input. Keep
           discovering the detached owner for a bounded startup window, then
           stop after eight successful owner-group reassertions. */
        if (session->attach_reassert_attempts <
            session->attach_reassert_max_attempts &&
            (session->attach_reassert_hibr_matches < 8 ||
             session->attach_reassert_hibr_matches == 0)) {
            session->attach_reassert_pending = 1;
            session->attach_reassert_due_us = now +
                (hibr_matches > 0 ? 2000000ULL : 250000ULL);
        } else {
            session->attach_unsettled = 0;
        }
    }
}

static const char *surface_mode_name(int mode)
{
    if (mode == BLIT_SURFACE_EXTERNAL) return "external";
    if (mode == BLIT_SURFACE_MIRROR) return "mirror";
    return "terminal";
}

/* Cut `body` back to `mark`: a member that did not fit whole is left out,
   never left half written. */
static void json_rewind(char *body, size_t *used, size_t mark)
{
    *used = mark;
    body[mark] = '\0';
}

/* Room session_json keeps, while it writes a program's own text (title,
   clipboard, notification), for the members that follow it -- every one of
   them fixed in size but for the picture, input and status lists, which stop
   on their own when they do not fit. */
#define BLIT_SESSION_JSON_TAIL 4096U

/* A session as JSON, in `capacity` bytes, always whole: every member is
   written with json_appendf, which never writes past its bound, and one that
   does not fit is left out (a list stops at the last entry that fits). The
   closing brace is held back from the start, and each list's or object's
   closer from where it opens. It used to add snprintf's return values with no
   bound: an OSC 52 clipboard of quotes (8 KB escaped) and a notification
   carried `used` past GET /v1/login's 8 KB buffer, `capacity - used` wrapped,
   and the rest of the object was written past the end of that buffer on the
   stack (security review SR-6). */
static void session_json(BlitRuntime *runtime, BlitSession *session,
                         char *body, size_t capacity)
{
    BlitSurface *surface = find_surface_id(runtime, session->id);
    const char *route_id = NULL;
    int route_index;
    size_t used = 0;
    size_t limit;
    size_t text_limit;
    size_t mark;
    int whole;
    char escaped_title[256];
    char escaped_clipboard[8192];
    char escaped_notification[2048];
    char escaped_terminal_term[128];
    int native_ready;

    if (capacity < 2) {
        if (capacity > 0) body[0] = '\0';
        return;
    }
    body[0] = '\0';
    /* One byte held back for the object's closing brace. */
    limit = capacity - 1;
    text_limit = limit > BLIT_SESSION_JSON_TAIL ? limit - BLIT_SESSION_JSON_TAIL : 0;
    refresh_session_state(runtime, session);
    native_ready = native_login_ready(session, monotonic_us());

    for (route_index = 0; route_index < 16; ++route_index)
        if (runtime->input_routes[route_index].used &&
            runtime->input_routes[route_index].enabled &&
            strcmp(runtime->input_routes[route_index].target_session_id,
                   "session-") != 0) {
            char target[128];
            snprintf(target, sizeof(target), "session-%llu", session->id);
            if (strcmp(runtime->input_routes[route_index].target_session_id,
                       target) == 0) {
                route_id = runtime->input_routes[route_index].id;
                break;
            }
        }

    json_escape(session->terminal_title, escaped_title,
                sizeof(escaped_title));
    json_escape(session->terminal_clipboard, escaped_clipboard,
                sizeof(escaped_clipboard));
    json_escape(session->terminal_notification, escaped_notification,
                sizeof(escaped_notification));
    json_escape(session->terminal_term, escaped_terminal_term,
                sizeof(escaped_terminal_term));
    json_appendf(body, limit, &used,
             "{\"id\":\"%llu\",\"revision\":%llu,"
             "\"state\":\"%s\",\"surface_id\":\"%s\","
             "\"process_id\":%ld,\"surface_revision\":%llu,"
             "\"focused\":%s,\"surface_mode\":\"%s\"",
             session->id, session->revision, session->state,
             session->surface_id, (long)session->process_id,
             surface != NULL ? surface->revision : 0,
             session->focused ? "true" : "false",
             surface_mode_name(session->surface_mode));
    if (used == 0) {
        /* Not even the identity fits: an empty object, still JSON. */
        json_appendf(body, capacity, &used, "{}");
        return;
    }
    json_appendf(body, limit, &used, ",\"login_manager\":%s",
                 session->login_manager ? "true" : "false");
    json_appendf(body, limit, &used, ",\"text_layout\":\"%s\"",
                 session->terminal_emoji_layout ? "emoji" : "scalar");
    /* A program's own text: written whole while the fixed members after it
       still fit, else left out. */
    json_appendf(body, text_limit, &used, ",\"title\":\"%s\"", escaped_title);
    if (session->terminal_clipboard[0] != '\0')
        json_appendf(body, text_limit, &used, ",\"clipboard\":\"%s\"",
                     escaped_clipboard);
    if (session->terminal_notification[0] != '\0')
        json_appendf(body, text_limit, &used, ",\"notification\":\"%s\"",
                     escaped_notification);
    if (strcmp(session->state, "running") != 0)
        json_appendf(body, limit, &used, ",\"exit_code\":%d", session->exit_code);
    if (session->display_id[0])
        json_appendf(body, limit, &used, ",\"display_id\":\"%s\"",
                     session->display_id);
    if (session->pane_id[0])
        json_appendf(body, limit, &used, ",\"pane_id\":\"%s\"", session->pane_id);
    if (route_id != NULL)
        json_appendf(body, limit, &used, ",\"input_route\":\"%s\"", route_id);
    if (surface != NULL)
        json_appendf(body, limit, &used,
                     ",\"cursor\":{\"x\":%d,\"y\":%d,"
                     "\"visible\":%s,\"style\":%d}", surface->cursor_x,
                     surface->cursor_y,
                     surface->cursor_visible ? "true" : "false",
                     surface->cursor_style);
    json_appendf(body, limit, &used,
        ",\"hibr_attachment\":{\"resume_requested\":%s,"
        "\"reassert_attempts\":%d,\"owner_matches\":%d,"
        "\"unresolved\":%s,\"owner_registered\":%s,"
        "\"owner_pid\":%ld,\"owner_writes\":%llu,"
        "\"owner_painted\":%s,\"settled\":%s}",
        session->hibr_resume_requested ? "true" : "false",
        session->attach_reassert_attempts,
        session->attach_reassert_hibr_matches,
        session->hibr_attach_unresolved ? "true" : "false",
        session->hibr_owner_registered ? "true" : "false",
        (long)session->hibr_owner_pid,
        session->hibr_owner_writes,
        session->hibr_owner_writes > 0 ? "true" : "false",
        session->attach_unsettled ? "false" : "true");
    json_appendf(body, limit, &used,
        ",\"hibr_desktop\":{\"role\":\"%s\",\"session\":\"%s\"}",
        (session->hibr_desktop_primary || native_ready) ? "primary" :
            (session->hibr_desktop_join ? "join" : "none"),
        native_ready ? "desktop" : session->hibr_desktop_session);
    json_appendf(body, limit, &used,
        ",\"terminal_capabilities\":{\"term\":\"%s\","
        "\"cell_pixels\":{\"width\":%d,\"height\":%d},"
        "\"graphics\":[\"kitty\",\"sixel\"],"
        "\"keyboard\":{\"protocol\":\"kitty\",\"supported_flags\":31,"
        "\"active_flags\":%u,\"stack_depth\":%u}}",
        escaped_terminal_term, session->terminal_cell_width,
        session->terminal_cell_height,
        session->terminal_keyboard_flags[session->terminal_alternate ? 1 : 0],
        session->terminal_keyboard_depth[session->terminal_alternate ? 1 : 0]);
    json_appendf(body, limit, &used,
        ",\"terminal_defaults\":{"
        "\"foreground\":\"#%06x\","
        "\"background\":\"#%06x\","
        "\"foreground_configured\":%s,"
        "\"background_configured\":%s}",
        (unsigned)(session_default_foreground(session) & 0xffffffU),
        (unsigned)(session_default_background(session) & 0xffffffU),
        session->terminal_default_foreground[0] != '\0' ? "true" : "false",
        session->terminal_default_background[0] != '\0' ? "true" : "false");
    /* Mouse reporting is a terminal mode the application turns on, and
       every pointer report Blit sends is gated on it. Without it in the
       response there is no way to tell "the client never enabled mouse
       reporting" from "Blit is dropping the events", which are opposite
       faults with the same symptom. */
    json_appendf(body, limit, &used,
        ",\"mouse_reporting\":{\"mode\":%d,\"sgr\":%s,\"pixels\":%s,"
        "\"pointer_lock\":%s,\"pointer_lock_refusals\":%lu}",
        session->terminal_mouse_mode,
        session->terminal_mouse_sgr ? "true" : "false",
        session->terminal_mouse_pixels ? "true" : "false",
        session->terminal_pointer_lock ? "true" : "false",
        session->terminal_pointer_lock_refusals);
    /* OSC 22 names are [a-z0-9_-] only, so they need no JSON escaping. */
    json_appendf(body, limit, &used,
        ",\"pointer_shape\":{\"requested\":%s%s%s,\"depth\":%d}",
        session->terminal_pointer_depth > 0 ? "\"" : "",
        session->terminal_pointer_depth > 0 ?
            session->terminal_pointer_stack[session->terminal_pointer_depth - 1] :
            "null",
        session->terminal_pointer_depth > 0 ? "\"" : "",
        session->terminal_pointer_depth);
    /* The list holds back its "]" while it is written; each picture, its
       "]}" as well while its placements are. */
    if (json_appendf(body, limit - 1, &used, ",\"graphics\":[")) {
        int graphics_index;
        int first_graphics = 1;
        for (graphics_index = 0; graphics_index < session->graphics_count;
             ++graphics_index) {
            BlitGraphicsImage *image = session->graphics[graphics_index];
            if (!image->used) continue;
            /* ADR 0226: a session may hold thousands of pictures; the list
               stops while the rest of the object still fits. */
            if (used + 8192 > limit) break;
            /* A checksum of the decoded samples, so a test can assert that
               two transmissions of the same picture produced the same
               picture.  Dimensions and byte counts agree for images that
               differ, which is exactly the case a compression or placement
               change has to be checked against.  zlib's crc32 is already
               linked (ADR 0056) and the name says what it is: a checksum for
               comparison, not a digest for trust.  Zero while a payload is
               still a staged container rather than samples. */
            unsigned long pixel_crc = 0;
            if (image->complete && image->pixels != NULL && image->bytes > 0)
                pixel_crc = (unsigned long)crc32(
                    crc32(0UL, NULL, 0), image->pixels,
                    (uInt)image->bytes);
            int top_width = image->placement_width;
            int top_height = image->placement_height;
            {
                BlitGraphicsDraw top;
                if (image->complete && image->visible &&
                    blit_graphics_draw_resolve(
                        image, image->x, image->y, image->placement_width,
                        image->placement_height, image->z, image->src_x,
                        image->src_y, image->src_w, image->src_h, &top)) {
                    top_width = top.width;
                    top_height = top.height;
                }
            }
            mark = used;
            whole = json_appendf(body, limit - 3, &used,
                "%s{\"id\":%u,\"protocol\":\"%s\",\"complete\":%s,\"visible\":%s,"
                "\"width\":%d,\"height\":%d,\"format\":%d,"
                "\"bytes\":%lu,\"pixel_crc32\":%lu,\"x\":%d,\"y\":%d,"
                "\"placement_width\":%d,\"placement_height\":%d,"
                "\"z\":%d,\"revision\":%llu,\"dmabuf\":%s,\"sequence\":%llu,"
                "\"frame_us\":%llu",
                first_graphics ? "" : ",", image->id, image->protocol,
                image->complete ? "true" : "false",
                image->visible ? "true" : "false", image->width,
                image->height, image->format, (unsigned long)image->bytes,
                pixel_crc,
                image->x, image->y, top_width, top_height, image->z,
                image->revision,
                /* ADR 0223: the picture is a dmabuf frame on the GPU. */
                image->dmabuf != NULL && image->dmabuf->shown.used ? "true" : "false",
                image->descriptor_sequence, image->descriptor_accepted_us);
            /* The same record carries the placements: the default one as id
               0, then each numbered one, with their source rectangles. A
               placement whose rectangle starts outside the image is listed
               with the stored values rather than resolved ones. */
            whole = whole && json_appendf(body, limit - 3, &used, ",\"placements\":[");
            if (!whole) {
                json_rewind(body, &used, mark);
                break;
            }
            {
                int slot;
                int first_placement = 1;
                for (slot = -1; slot < image->placement_capacity &&
                     used + 8192 <= limit; ++slot) {
                    BlitGraphicsPlacement placed;
                    BlitGraphicsDraw draw;
                    unsigned int placed_id = slot < 0 ? 0U :
                        image->placements[slot].id;
                    if (slot >= 0 && !image->placements[slot].used) continue;
                    if (!kitty_placement_get(image, placed_id, &placed)) continue;
                    if (image->complete && blit_graphics_draw_resolve(
                            image, placed.x, placed.y, placed.width,
                            placed.height, placed.z, placed.src_x,
                            placed.src_y, placed.src_w, placed.src_h, &draw)) {
                        placed.width = draw.width;
                        placed.height = draw.height;
                        placed.src_w = draw.src_w;
                        placed.src_h = draw.src_h;
                    }
                    if (!json_appendf(body, limit - 3, &used,
                        "%s{\"id\":%u,\"x\":%d,\"y\":%d,\"width\":%d,"
                        "\"height\":%d,\"z\":%d,\"source\":{\"x\":%d,"
                        "\"y\":%d,\"width\":%d,\"height\":%d}}",
                        first_placement ? "" : ",", placed_id, placed.x,
                        placed.y, placed.width, placed.height, placed.z,
                        placed.src_x, placed.src_y, placed.src_w,
                        placed.src_h))
                        break;
                    first_placement = 0;
                }
            }
            json_appendf(body, limit - 1, &used, "]}");
            first_graphics = 0;
        }
        json_appendf(body, limit, &used, "]");
    }
    /* Always present: a session nothing went wrong in says so with zeros. */
    {
        char escaped_graphics_error[128];
        int kind;
        json_escape(session->graphics_last_error, escaped_graphics_error,
                    sizeof(escaped_graphics_error));
        mark = used;
        whole = json_appendf(body, limit, &used,
            ",\"graphics_memory\":{\"bytes\":%llu,\"budget\":%llu,"
            "\"images\":%d,\"placements\":%d,"
            "\"freed\":{\"unshown\":%lu,\"budget\":%lu},"
            "\"refused\":{\"ceiling\":%lu,\"budget\":%lu}}"
            ",\"graphics_diagnostics\":{\"rejected\":%lu,"
            "\"evicted\":%lu,\"last_error\":\"%s\",\"deletes\":{",
            /* ADR 0226: what its pictures are charged, and why pictures
               were freed or refused. */
            session->graphics_budget.used, graphics_session_limit(),
            session_graphics_in_use(session), graphics_placements_in_use(session),
            session->graphics_freed_unshown, session->graphics_freed_budget,
            session->graphics_refused_ceiling, session->graphics_refused_budget,
            session->graphics_rejected, session->graphics_evicted,
            escaped_graphics_error);
        for (kind = 0; kind < 16 && whole; ++kind)
            whole = json_appendf(body, limit, &used, "%s\"%c\":%lu",
                                 kind ? "," : "", kitty_delete_kinds[kind],
                                 session->kitty_deletes[kind]);
        whole = whole && json_appendf(body, limit, &used,
                                      "},\"delete_freed\":%lu}",
                                      session->kitty_delete_freed);
        if (!whole)
            json_rewind(body, &used, mark);
    }
    /* ADR 0202: frames by descriptor into this session's images. The
       object's "}" is held back while its input routes are written. */
    mark = used;
    if (json_appendf(body, limit - 1, &used,
        ",\"frames\":{\"accepted\":%lu,\"refused\":%lu,\"stale\":%lu,"
        "\"superseded\":%lu,\"last_error\":\"%s\","
        /* ADR 0223: those that came as dmabufs. */
        "\"dmabuf\":{\"accepted\":%lu,\"released\":%lu,\"refused\":{"
        "\"unavailable\":%lu,\"format\":%lu,\"import\":%lu,\"invalid\":%lu}}",
        session->frames_accepted, session->frames_refused, session->frames_stale,
        session->frames_superseded, session->frames_last_error,
        session->dmabuf_accepted, session->dmabuf_released,
        session->dmabuf_refused_unavailable, session->dmabuf_refused_format,
        session->dmabuf_refused_import, session->dmabuf_refused_invalid)) {
        /* ADR 0228: its input routes to blit-compositor; routes that do not
           fit are left out, and the member is left out if its head does
           not. */
        size_t input = frame_input_json(runtime, session, body + used,
                                        limit - 1 - used);
        if (input == 0)
            body[used] = '\0';
        used += input;
        if (!json_appendf(body, limit, &used, "}"))
            json_rewind(body, &used, mark);
    }
    /* ADR 0203: the latest STA1 lines from its frame client, while they are
       younger than the five seconds the panel shows them for. The list's
       "]" and the age after it are held back while its lines are written. */
    {
        uint64_t now = monotonic_us();
        if (session->status_count > 0 && now >= session->status_us &&
            now - session->status_us < BLIT_HUD_STATUS_US &&
            limit > 48) {
            int line;
            mark = used;
            whole = json_appendf(body, limit - 48, &used, ",\"status\":{\"lines\":[");
            for (line = 0; line < session->status_count && whole; ++line) {
                char escaped[BLIT_HUD_STATUS_BYTES * 6 + 1];
                json_escape(session->status_lines[line], escaped, sizeof(escaped));
                if (!json_appendf(body, limit - 48, &used, "%s\"%s\"",
                                  line ? "," : "", escaped))
                    break;
            }
            whole = whole && json_appendf(body, limit, &used, "],\"age_ms\":%llu}",
                (unsigned long long)((now - session->status_us) / 1000ULL));
            if (!whole) {
                json_rewind(body, &used, mark);
                json_appendf(body, limit, &used, ",\"status\":null");
            }
        } else {
            json_appendf(body, limit, &used, ",\"status\":null");
        }
    }
    json_appendf(body, capacity, &used, "}");
}

static const char *pane_surface_id(const BlitRuntime *runtime,
                                   const BlitPane *pane)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used &&
            strcmp(runtime->sessions[i].pane_id, pane->id) == 0)
            return runtime->sessions[i].surface_id;
    return NULL;
}

/* The session collection is shared by its inventory endpoint and the
   aggregate observation. Keeping one serializer is important: a diagnostic
   client must not receive a different answer merely because it asked for the
   state bundle instead of the focused resource. */
static void terminal_sessions_json(BlitRuntime *runtime, char *body,
                                   size_t capacity)
{
    size_t used = 0;
    int session_index;
    int session_count = 0;
    int first = 1;

    json_appendf(body, capacity, &used, "{\"sessions\":[");
    for (session_index = 0; session_index < BLIT_MAX_SESSIONS;
         ++session_index) {
        BlitSession *session = &runtime->sessions[session_index];
        char session_body[65536];

        if (!session->used)
            continue;
        session_json(runtime, session, session_body, sizeof(session_body));
        json_appendf(body, capacity, &used, "%s%s", first ? "" : ",",
                     session_body);
        first = 0;
        ++session_count;
    }
    json_appendf(body, capacity, &used, "],\"count\":%d}", session_count);
}

static void send_problem(int fd, int status, const char *reason,
                         const char *code, const char *detail)
{
    char body[1024];
    char escaped_detail[768];

    /* A detail is prose and may legitimately quote the thing it is refusing.
       Interpolated raw, one quotation mark made the whole problem document
       invalid JSON, so a client trying to read why its request failed got a
       parse error instead of the reason. */
    json_escape(detail != NULL ? detail : "", escaped_detail,
                sizeof(escaped_detail));
    snprintf(body, sizeof(body),
             "{\"type\":\"about:blank\",\"title\":\"%s\","
             "\"status\":%d,\"code\":\"%s\",\"detail\":\"%s\"}",
             reason, status, code, escaped_detail);
    send_http(fd, status, reason, "application/problem+json", body);
}

/* A refusal sent before the request was authorized: a 401, a request with
   no valid request line or a Transfer-Encoding, an update upload without
   its tokens, no slot (SR-17). It does not carry X-Blit-Version, so a
   caller without the token is not told which Blit, and so which fixes, it
   reached (security review SR-23). */
static void send_problem_unauthenticated(int fd, int status, const char *reason,
                                         const char *code, const char *detail)
{
    http_withhold_version = 1;
    send_problem(fd, status, reason, code, detail);
    http_withhold_version = 0;
}

static int command_allowed(const BlitRuntime *runtime, const char *command)
{
    const char *cursor = runtime->command_allowlist;

    /* An unset policy preserves local development and test behavior. */
    if (*cursor == '\0')
        return 1;
    while (*cursor != '\0') {
        const char *candidate = cursor;
        size_t length = 0;
        char value[256];

        while (*candidate == ' ' || *candidate == '\t')
            ++candidate;
        while (candidate[length] != '\0' && candidate[length] != ',')
            ++length;
        while (length > 0 &&
               (candidate[length - 1] == ' ' ||
                candidate[length - 1] == '\t'))
            --length;
        if (length > 0 && length < sizeof(value)) {
            memcpy(value, candidate, length);
            value[length] = '\0';
            if (strcmp(value, command) == 0)
                return 1;
        }
        cursor = candidate + length;
        while (*cursor != '\0' && *cursor != ',')
            ++cursor;
        if (*cursor == ',')
            ++cursor;
    }
    return 0;
}

static int idempotency_replay(BlitRuntime *runtime, int fd,
                              const char *request, const char *method,
                              const char *path, const char *payload)
{
    char key[129];
    size_t payload_length = strlen(payload);
    int i;

    if (!request_header(request, "Idempotency-Key:", key, sizeof(key)))
        return 0;
    for (i = 0; i < BLIT_MAX_IDEMPOTENCY; ++i) {
        BlitIdempotency *record = &runtime->idempotency[i];
        if (!record->used || strcmp(record->key, key) != 0 ||
            strcmp(record->method, method) != 0 ||
            strcmp(record->path, path) != 0)
            continue;
        if (payload_length >= sizeof(record->payload) ||
            strcmp(record->payload, payload) != 0) {
            send_problem(fd, 409, "Conflict", "idempotency_conflict",
                         "The idempotency key was reused with a different request.");
            return 1;
        }
        send_http(fd, record->status, record->reason, record->content_type,
                  record->response);
        return 1;
    }
    return 0;
}

static void idempotency_store(BlitRuntime *runtime, const char *request,
                              const char *method, const char *path,
                              const char *payload, int status,
                              const char *reason, const char *content_type,
                              const char *response)
{
    char key[129];
    int i;

    if (!request_header(request, "Idempotency-Key:", key, sizeof(key)) ||
        strlen(payload) >= sizeof(runtime->idempotency[0].payload) ||
        strlen(response) >= sizeof(runtime->idempotency[0].response))
        return;
    for (i = 0; i < BLIT_MAX_IDEMPOTENCY; ++i)
        if (!runtime->idempotency[i].used)
            break;
    if (i == BLIT_MAX_IDEMPOTENCY)
        return;
    {
        BlitIdempotency *record = &runtime->idempotency[i];
        record->used = 1;
        snprintf(record->key, sizeof(record->key), "%s", key);
        snprintf(record->method, sizeof(record->method), "%s", method);
        snprintf(record->path, sizeof(record->path), "%s", path);
        snprintf(record->payload, sizeof(record->payload), "%s", payload);
        record->status = status;
        snprintf(record->reason, sizeof(record->reason), "%s", reason);
        snprintf(record->content_type, sizeof(record->content_type), "%s",
                 content_type);
        snprintf(record->response, sizeof(record->response), "%s", response);
    }
}

static void send_revision_problem(int fd, const char *code,
                                  const char *detail,
                                  unsigned long long revision)
{
    char body[1024];

    snprintf(body, sizeof(body),
             "{\"type\":\"about:blank\",\"title\":\"Conflict\","
             "\"status\":409,\"code\":\"%s\",\"detail\":\"%s\","
             "\"revision\":%llu}", code, detail, revision);
    send_http(fd, 409, "Conflict", "application/problem+json", body);
}

static int if_match_revision(int fd, const char *request,
                             unsigned long long current)
{
    char value[96];
    const char *cursor;
    char *end;
    unsigned long long expected;
    if (!request_header(request, "If-Match:", value, sizeof(value)))
        return 1;
    cursor = value;
    if (*cursor == '*') return 1;
    if (*cursor == '"') {
        ++cursor;
        expected = strtoull(cursor, &end, 10);
        if (end == cursor || *end != '"') {
            send_problem(fd, 400, "Bad Request", "invalid_if_match",
                         "If-Match must contain a numeric resource revision.");
            return 0;
        }
    } else {
        expected = strtoull(cursor, &end, 10);
        if (end == cursor || *end != '\0') {
            send_problem(fd, 400, "Bad Request", "invalid_if_match",
                         "If-Match must contain a numeric resource revision.");
            return 0;
        }
    }
    if (expected != current) {
        send_revision_problem(fd, "revision_conflict",
                              "If-Match does not identify the current resource revision.",
                              current);
        return 0;
    }
    return 1;
}

/* A Hibr desktop is one logical held session.  The primary and --join
   clients are separate PTYs, but only the primary may own the named desktop.
   Keep this policy in Blit so callers cannot accidentally create two primary
   desktops by issuing two otherwise-valid generic session requests. */
static int hibr_desktop_request(const char *command,
                                char *const *argument_storage,
                                int argument_count,
                                int *is_primary, int *is_join,
                                char *session_name, size_t session_capacity)
{
    const char *command_name = strrchr(command, '/');
    int desktop_invocation = 0;
    int i;

    command_name = command_name == NULL ? command : command_name + 1;
    if (strcmp(command_name, "desktop") == 0) {
        desktop_invocation = 1;
    } else if (strcmp(command_name, "hibr") == 0) {
        if (argument_count > 0 &&
            (strcmp(argument_storage[0], "desktop") == 0 ||
             strcmp(argument_storage[0], "desktop.hibr") == 0 ||
             strstr(argument_storage[0], "/blit-session.hibr") != NULL ||
             strstr(argument_storage[0], "/session.hibr") != NULL))
            desktop_invocation = 1;
    } else if (strcmp(command_name, "blit-session.hibr") == 0) {
        desktop_invocation = 1;
    }
    if (!desktop_invocation)
        return 0;

    *is_primary = 1;
    *is_join = 0;
    snprintf(session_name, session_capacity, "%s", "blit");
    for (i = 0; i < argument_count; ++i) {
        const char *argument = argument_storage[i];
        if (strcmp(argument, "--join") == 0 || strcmp(argument, "-j") == 0 ||
            strcmp(argument, "--standby") == 0 || strcmp(argument, "-w") == 0)
            *is_join = 1;
        else if (strcmp(argument, "--session") == 0 ||
                 strcmp(argument, "-s") == 0) {
            if (i + 1 >= argument_count || argument_storage[i + 1][0] == '\0')
                return -1;
            snprintf(session_name, session_capacity, "%s",
                     argument_storage[++i]);
        } else if (strncmp(argument, "--session=", 10) == 0) {
            if (argument[10] == '\0') return -1;
            snprintf(session_name, session_capacity, "%s", argument + 10);
        }
    }
    *is_primary = *is_join ? 0 : 1;
    return 1;
}

static BlitSession *hibr_desktop_owner(BlitRuntime *runtime,
                                       const char *session_name)
{
    int i;
    BlitSession *login = find_session_id(runtime, runtime->login_session_id);

    if (strcmp(session_name, "desktop") == 0 &&
        native_login_ready(login, monotonic_us()))
        return login;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        if (!session->used || !session->hibr_desktop_primary ||
            strcmp(session->hibr_desktop_session, session_name) != 0)
            continue;
        refresh_session_state(runtime, session);
        if (strcmp(session->state, "running") == 0)
            return session;
    }
    return NULL;
}

/* Native hold clients own their input and output PTY. Hibr alone
   rewrites client-local input into its current 2-D union. */
static BlitSession *hibr_render_source(BlitRuntime *runtime,
                                       BlitSession *session)
{
    (void)runtime;
    return session;
}

/* A native Hibr desktop is one logical scene even though its primary and
   joined hold clients arrive over separate PTYs.  The PTYs do not provide a
   shared read boundary, so one member can become dirty a few milliseconds
   before another.  Treat the members on one output as a bounded
   presentation unit: if one has damage, wait for the others to arrive, or
   until the one-refresh deadline expires (ADR 0082).

   Revised: the unit is one output, because two monitors flip at their own
   vblanks and could never show a frame together; and a member that let the
   last barrier time out is not waited for again until it draws again, so a
   view nobody is drawing on does not hold every frame of the one in use.

   This is a presentation rule only.  It does not merge the terminal grids,
   mirror a join, or invent a missing Kitty/Sixel picture.  Each viewport
   remains authoritative for its own PTY output. */
static int session_output_index(const BlitRuntime *runtime,
                                const BlitSession *session)
{
    int display = session->display_id[0] == '\0' ? 0 :
        display_index_by_id(runtime, session->display_id);
    return output_index_for_display_index(runtime, display);
}

static int hibr_frame_barrier_member(const BlitSession *session,
                                     const char *desktop_name, uint64_t now)
{
    int native_ready = native_login_ready(session, now);
    return session->used && !session->surface_retired &&
        (native_ready || session->hibr_desktop_primary || session->hibr_desktop_join) &&
        strcmp(native_ready ? "desktop" : session->hibr_desktop_session, desktop_name) == 0;
}

static int hibr_frame_barrier_dirty(const BlitRuntime *runtime,
                                    const BlitSession *session)
{
    BlitSurface *surface = find_surface_id((BlitRuntime *)runtime, session->id);
    return surface != NULL && surface->used && surface->damage_valid &&
        !surface->frame_open;
}

static void hibr_frame_barrier_group_state(const BlitRuntime *runtime,
                                           const char *desktop_name,
                                           int output, int *members, int *dirty)
{
    uint64_t now = monotonic_us();
    int i;

    *members = 0;
    *dirty = 0;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        const BlitSession *session = &runtime->sessions[i];
        int is_dirty;
        if (!hibr_frame_barrier_member(session, desktop_name, now) ||
            session_output_index(runtime, session) != output)
            continue;
        is_dirty = hibr_frame_barrier_dirty(runtime, session);
        if (session->hibr_frame_barrier_excluded && !is_dirty)
            continue;
        ++*members;
        *dirty += is_dirty;
    }
}

static const char *hibr_frame_barrier_group(const BlitSession *session,
                                            uint64_t now)
{
    if (!session->used)
        return NULL;
    if (native_login_ready(session, now))
        return "desktop";
    if ((session->hibr_desktop_primary || session->hibr_desktop_join) &&
        session->hibr_desktop_session[0] != '\0')
        return session->hibr_desktop_session;
    return NULL;
}

static int hibr_frame_barrier_is_incomplete(const BlitRuntime *runtime,
                                            int output)
{
    uint64_t now = monotonic_us();
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        const BlitSession *session = &runtime->sessions[i];
        const char *group = hibr_frame_barrier_group(session, now);
        int members;
        int dirty;

        if (group == NULL || session_output_index(runtime, session) != output)
            continue;
        hibr_frame_barrier_group_state(runtime, group, output, &members, &dirty);
        if (members > 1 && dirty > 0 && dirty < members)
            return 1;
    }
    return 0;
}

/* The outputs whose scene a barrier holds right now. */
static uint32_t hibr_frame_barrier_held(const BlitRuntime *runtime,
                                        uint64_t now)
{
    uint32_t held = 0;
    int o;

    for (o = 0; o < runtime->output_count && o < BLIT_MAX_DISPLAYS; ++o)
        if (runtime->hibr_frame_barrier_until_us[o] > now &&
            hibr_frame_barrier_is_incomplete(runtime, o))
            held |= 1U << o;
    return held;
}

static void arm_hibr_frame_barrier(BlitRuntime *runtime,
                                   const BlitSession *session,
                                   uint64_t now)
{
    int members;
    int dirty;
    uint64_t deadline;
    const char *group;
    int output;
    int i;

    if (session == NULL)
        return;
    group = hibr_frame_barrier_group(session, now);
    output = session_output_index(runtime, session);
    if (group == NULL || output < 0 || output >= BLIT_MAX_DISPLAYS)
        return;
    /* Drawing again puts a view back in its barrier. After a quiet spell on
       this output, every view is waited for again: a redraw of the whole
       desktop after a pause is the case the barrier exists for. */
    ((BlitSession *)session)->hibr_frame_barrier_excluded = 0;
    if (now - runtime->hibr_frame_barrier_activity_us[output] >
        BLIT_HIBR_FRAME_BARRIER_FORGIVE_US)
        for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
            if (session_output_index(runtime, &runtime->sessions[i]) == output)
                runtime->sessions[i].hibr_frame_barrier_excluded = 0;
    runtime->hibr_frame_barrier_activity_us[output] = now;
    hibr_frame_barrier_group_state(runtime, group, output, &members, &dirty);
    if (members < 2 || dirty < 1)
        return;
    /* Never extend an open barrier.  A producer that continually writes
       chunks must not turn this bounded coalescing rule into a hang. */
    if (runtime->hibr_frame_barrier_until_us[output] != 0)
        return;
    deadline = now + output_render_period_us(runtime, output);
    runtime->hibr_frame_barrier_until_us[output] = deadline;
    {
        char detail[224];
        snprintf(detail, sizeof(detail),
                 "desktop=%s output=%d members=%d dirty=%d deadline_us=%llu period_us=%llu",
                 group, output, members, dirty, (unsigned long long)deadline,
                 (unsigned long long)(deadline - now));
        diagnostic_trace(runtime, "hibr_frame_barrier", detail);
        ++graphics_ledger.barrier_holds;
        graphics_ledger_append(BLIT_LEDGER_BARRIER, 0, output, 0, 0, "hold");
    }
}

/* Each loop pass: a barrier whose members have all arrived releases; one
   past its deadline times out, and the members that did not arrive are not
   waited for again until they draw. */
static void service_hibr_frame_barriers(BlitRuntime *runtime, uint64_t now)
{
    int o;

    for (o = 0; o < runtime->output_count && o < BLIT_MAX_DISPLAYS; ++o) {
        char detail[96];
        int excluded = 0;
        int i;
        if (runtime->hibr_frame_barrier_until_us[o] == 0)
            continue;
        if (!hibr_frame_barrier_is_incomplete(runtime, o)) {
            snprintf(detail, sizeof(detail), "output=%d all_active_members_dirty", o);
            diagnostic_trace(runtime, "hibr_frame_barrier_release", detail);
            graphics_ledger_append(BLIT_LEDGER_BARRIER, 0, o, 0, 0, "release");
            runtime->hibr_frame_barrier_until_us[o] = 0;
            continue;
        }
        if (now < runtime->hibr_frame_barrier_until_us[o])
            continue;
        for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
            BlitSession *session = &runtime->sessions[i];
            if (hibr_frame_barrier_group(session, now) != NULL &&
                session_output_index(runtime, session) == o &&
                !hibr_frame_barrier_dirty(runtime, session) &&
                !session->hibr_frame_barrier_excluded) {
                session->hibr_frame_barrier_excluded = 1;
                ++excluded;
            }
        }
        snprintf(detail, sizeof(detail),
                 "output=%d deadline_expired_bounded_release excluded=%d", o, excluded);
        diagnostic_trace(runtime, "hibr_frame_barrier_timeout", detail);
        ++graphics_ledger.barrier_timeouts;
        graphics_ledger_append(BLIT_LEDGER_BARRIER, 0, o, 0, 0, "timeout");
        runtime->hibr_frame_barrier_until_us[o] = 0;
    }
}

static int create_session(BlitRuntime *runtime, const char *json,
                           BlitSession **created, int inherited_fd)
{
    struct winsize size;
    char command[256];
    char string_bytes[BLIT_REQUEST_SIZE];
    JsonStringPool strings = {string_bytes, sizeof(string_bytes), 0};
    char *arguments[BLIT_SESSION_STRINGS + 2];
    char **argument_storage = arguments + 1;
    char *environment_keys[BLIT_SESSION_STRINGS];
    char *environment_values[BLIT_SESSION_STRINGS];
    char hibr_log_dir[PATH_MAX];
    int argument_count;
    int environment_count;
    char display_id[128];
    char pane_id[128];
    BlitPane *pane = NULL;
    int width = 0;
    int height = 0;
    int surface_present;
    char surface_object[512];
    char surface_mode[32];
    char run_user[128];
    struct passwd *run_pw = NULL;
    int run_as_user = 0;
    uid_t run_uid = (uid_t)-1;
    gid_t run_gid = (gid_t)-1;
    int master_fd;
    pid_t process_id;
    unsigned long long session_id;
    char session_token[64];
    char frame_token[40];
    int hibr_resume_requested = 0;
    int hibr_process = 0;
    int hibr_desktop_primary = 0;
    int hibr_desktop_join = 0;
    int hibr_desktop_result;
    char hibr_desktop_session[128];
    BlitSession *hibr_owner = NULL;
    int join_position_present = 0;
    int join_position[2] = {0, 0};
    int emoji_layout;
    const char *command_name;
    int i;

    if (!text_layout_from_json(json, &emoji_layout)) return -7;
    memset(arguments, 0, sizeof(arguments));
    if (!json_string(json, "command", command, sizeof(command)))
        return 0;
    /* The geometry is the surface object's own (SR-20). */
    surface_present = json_object_member(json, "surface", surface_object,
                                         sizeof(surface_object));
    if (surface_present < 0 || (surface_present &&
        (!json_int(surface_object, "width", &width) ||
         !json_int(surface_object, "height", &height))))
        return 0;
    arguments[0] = command;
    argument_count = json_string_array(json, "arguments", &strings,
                                       arguments + 1, BLIT_SESSION_STRINGS);
    if (argument_count < 0)
        return -8;
    environment_count = json_string_object(json, "environment", &strings,
                                           environment_keys,
                                           environment_values,
                                           BLIT_SESSION_STRINGS);
    if (environment_count < 0)
        return -8;
    memset(run_user, 0, sizeof(run_user));
    if (json_string(json, "user", run_user, sizeof(run_user))) {
        if (geteuid() != 0 || run_user[0] == '\0')
            return 0;
        run_pw = getpwnam(run_user);
        if (run_pw == NULL)
            return 0;
        run_uid = run_pw->pw_uid;
        run_gid = run_pw->pw_gid;
        run_as_user = 1;
    }
    /* argument_count stays the client's arguments: argument_storage starts
       after the command, and arguments[] ends with execve's NULL. */
    arguments[argument_count + 1] = NULL;
    command_name = strrchr(command, '/');
    command_name = command_name == NULL ? command : command_name + 1;
    if (strcmp(command_name, "hibr") == 0 ||
        strcmp(command_name, "desktop") == 0 ||
        strcmp(command_name, "blit-session.hibr") == 0) {
        hibr_process = 1;
    }
    hibr_desktop_result = hibr_desktop_request(
        command, argument_storage, argument_count, &hibr_desktop_primary,
        &hibr_desktop_join, hibr_desktop_session,
        sizeof(hibr_desktop_session));
    if (hibr_desktop_result < 0)
        return -1;
    if (hibr_desktop_result > 0 && hibr_desktop_primary &&
        hibr_desktop_owner(runtime, hibr_desktop_session) != NULL)
        return -2;
    if (hibr_desktop_result > 0 && hibr_desktop_join) {
        hibr_owner = hibr_desktop_owner(runtime, hibr_desktop_session);
        if (hibr_owner == NULL)
            return -3;
        if (hibr_owner->login_manager) {
            /* A native login's namespace belongs to the authenticated user,
               not the root service. An explicit different account is rejected. */
            if (run_as_user && (run_uid != hibr_owner->login_identity_uid ||
                               run_gid != hibr_owner->login_identity_gid))
                return -4;
            if (!run_as_user) {
                run_as_user = 2; /* NSS lookup and groups happen in the child. */
                run_uid = hibr_owner->login_identity_uid;
                run_gid = hibr_owner->login_identity_gid;
            }
        }
    }
    {
        const char *cursor = json;
        char key[128], number_text[256];
        static char value[BLIT_SETTINGS_CAPACITY];
        while ((cursor = json_next_member(cursor, key, sizeof(key), value, sizeof(value))) != NULL) {
            if (strcmp(key, "hibr_join_position") == 0) {
                const char *member;
                unsigned seen = 0;
                if (join_position_present || !hibr_desktop_join || value[0] != '{') return -1;
                join_position_present = 1;
                member = value + 1;
                while ((member = json_next_member(member, key, sizeof(key), number_text, sizeof(number_text))) != NULL) {
                    char *end;
                    long number;
                    unsigned bit;
                    int index;
                    if (strcmp(key, "row") == 0) { bit = 1; index = 0; }
                    else if (strcmp(key, "column") == 0) { bit = 2; index = 1; }
                    else return -1;
                    if (seen & bit) return -1;
                    seen |= bit;
                    if (!(number_text[0] == '-' || (number_text[0] >= '0' && number_text[0] <= '9'))) return -1;
                    errno = 0; number = strtol(number_text, &end, 10);
                    while (*end == ' ' || *end == '\n' || *end == '\t' || *end == '\r') ++end;
                    if (errno || *end || number < -32767 || number > 32767) return -1;
                    join_position[index] = (int)number;
                }
                if (seen != 3) return -1;
            }
        }
        if (join_position_present)
            for (i = 0; i < argument_count; ++i)
                if (strcmp(argument_storage[i], "--standby") == 0 ||
                    strcmp(argument_storage[i], "-w") == 0) return -1;
    }
    /* The deployed launcher is blit-session.hibr, not `desktop`, so looking
       only at `desktop` meant a resumed desktop did not report itself as one
       -- the one fact a blank reattachment most needed to state. */
    if (hibr_desktop_result > 0 || strcmp(command_name, "desktop") == 0)
        for (i = 0; i < argument_count; ++i)
            if (strcmp(argument_storage[i], "--resume") == 0 ||
                strcmp(argument_storage[i], "-r") == 0) {
                hibr_resume_requested = 1;
                break;
            }
    memset(surface_mode, 0, sizeof(surface_mode));
    if (json_string(json, "surface_mode", surface_mode, sizeof(surface_mode)) &&
        strcmp(surface_mode, "terminal") != 0 &&
        strcmp(surface_mode, "external") != 0 &&
        strcmp(surface_mode, "mirror") != 0)
        return 0;
    memset(display_id, 0, sizeof(display_id));
    json_string(json, "display_id", display_id, sizeof(display_id));
    if (!display_id_is_known(runtime, display_id))
        return 0;
    memset(pane_id, 0, sizeof(pane_id));
    if (json_string(json, "pane_id", pane_id, sizeof(pane_id))) {
        pane = find_pane_id(runtime, pane_id);
        if (pane == NULL)
            return 0;
        if (display_id[0] != '\0' && strcmp(display_id, pane->display_id) != 0)
            return 0;
        snprintf(display_id, sizeof(display_id), "%s", pane->display_id);
        width = pane->width;
        height = pane->height;
    } else if (!surface_present) {
        int display_index = display_id[0] != '\0' ?
            display_index_for_id(runtime, display_id) : 0;
        int cell_width;
        int cell_height;
        if (display_index < 0 || display_index >= runtime->display_count)
            return 0;
        cell_width = runtime_terminal_cell_width(runtime);
        cell_height = runtime_terminal_cell_height(runtime);
        width = runtime->displays[display_index].bounds.w / cell_width;
        height = runtime->displays[display_index].bounds.h / cell_height;
    }
    if (width < 1 || height < 1 || width > BLIT_MAX_CELL_COLS ||
        height > BLIT_MAX_CELL_ROWS)
        return 0;
    if (hibr_desktop_join && hibr_owner != NULL && hibr_owner->login_manager &&
        (pane == NULL || pane_surface_id(runtime, pane) != NULL))
        return -5;
    if (!surface_present && pane == NULL && display_id[0] == '\0')
        return 0;
    memset(&size, 0, sizeof(size));
    size.ws_col = (unsigned short)width;
    size.ws_row = (unsigned short)height;
    size.ws_xpixel = (unsigned short)(width * runtime_terminal_cell_width(runtime));
    size.ws_ypixel = (unsigned short)(height * runtime_terminal_cell_height(runtime));
    /* Gitea #157: a full table is refused before anything is started.
       Started first, the command ran and was killed again when no slot
       was found, and the answer blamed the command, the surface or the PTY. */
    for (i = 0; i < BLIT_MAX_SESSIONS && runtime->sessions[i].used; ++i) {}
    if (i == BLIT_MAX_SESSIONS) return -9;
    session_id = runtime->next_session_id;
    snprintf(session_token, sizeof(session_token), "%llu-%llu",
             (unsigned long long)runtime->started_us, session_id);
    {
        /* ADR 0202: BLIT_SESSION_TOKEN is not a secret; the frame socket's
           credential is random. */
        unsigned char random_bytes[16];
        int k;
        frame_token[0] = '\0';
        if (getrandom(random_bytes, sizeof(random_bytes), 0) == (ssize_t)sizeof(random_bytes))
            for (k = 0; k < 16; ++k)
                snprintf(frame_token + k * 2, 3, "%02x", random_bytes[k]);
    }
    /* ADR 0167: a Hibr session's private log directory, unless the request
       names DT_LOG. Made here rather than in the child so the server knows
       it and can remove it, empty, when the session ends; owned by the
       session's user, mode 0700, under TMPDIR (a gate run's own) or /tmp. */
    hibr_log_dir[0] = '\0';
    if (hibr_process) {
        int named = 0, k;
        const char *base = getenv("TMPDIR");
        for (k = 0; k < environment_count; ++k)
            if (strcmp(environment_keys[k], "DT_LOG") == 0) named = 1;
        if (!named) {
            snprintf(hibr_log_dir, sizeof(hibr_log_dir), "%s/blit-hibr-XXXXXX",
                     base != NULL && base[0] == '/' ? base : "/tmp");
            if (mkdtemp(hibr_log_dir) == NULL ||
                (run_as_user && chown(hibr_log_dir, run_uid, run_gid) != 0)) {
                if (hibr_log_dir[0] != '\0' && strstr(hibr_log_dir, "XXXXXX") == NULL)
                    rmdir(hibr_log_dir);
                hibr_log_dir[0] = '\0';
            }
        }
    }
    process_id = forkpty(&master_fd, NULL, NULL, &size);
    /* The master stays this process's alone: without FD_CLOEXEC every
       later session's child -- one run as another user too -- inherited
       every earlier session's terminal, to read and type into (security
       review SR-7). forkpty's child closes its copy itself. */
    if (process_id > 0 && master_fd >= 0)
        (void)fcntl(master_fd, F_SETFD, fcntl(master_fd, F_GETFD) | FD_CLOEXEC);
    if (process_id < 0) {
        fprintf(stderr, "blit: forkpty failed: %s\n", strerror(errno));
        if (hibr_log_dir[0] != '\0') rmdir(hibr_log_dir);
        return 0;
    }
    if (process_id == 0) {
        int environment_index;
        char session_text[32];
        char surface_text[64];
        char port_text[16];
        char hibr_log_path[PATH_MAX + 16];
        char run_home[512];
        if (run_as_user == 2) {
            run_pw = getpwuid(run_uid);
            if (run_pw == NULL || strlen(run_pw->pw_name) >= sizeof(run_user)) _exit(126);
            snprintf(run_user, sizeof(run_user), "%s", run_pw->pw_name);
        }
        if (run_as_user) {
            if (strlen(run_pw->pw_dir) >= sizeof(run_home)) _exit(126);
            snprintf(run_home, sizeof(run_home), "%s", run_pw->pw_dir);
        }
        if (hibr_desktop_join && hibr_owner != NULL && hibr_owner->login_manager) {
            DIR *directory;
            struct dirent *entry;
            if (clearenv() != 0) _exit(126);
            directory = opendir("/proc/self/fd");
            if (directory == NULL) _exit(126);
            while ((entry = readdir(directory)) != NULL) {
                int fd = atoi(entry->d_name);
                if (fd > 2 && fd != dirfd(directory)) close(fd);
            }
            closedir(directory);
        }
        if (inherited_fd >= 0 && fcntl(inherited_fd, F_SETFD, 0) < 0)
            _exit(126);
        snprintf(session_text, sizeof(session_text), "%llu", session_id);
        snprintf(surface_text, sizeof(surface_text), "surface-%llu", session_id);
        snprintf(port_text, sizeof(port_text), "%d", runtime->listen_port);
        if (runtime->frame_fd >= 0 && frame_token[0] != '\0') {
            char frame_socket[80];
            snprintf(frame_socket, sizeof(frame_socket), "@%s", runtime->frame_name);
            if (setenv("BLIT_FRAME_SOCKET", frame_socket, 1) != 0 ||
                setenv("BLIT_FRAME_TOKEN", frame_token, 1) != 0)
                _exit(126);
        }
        if (setenv("BLIT_SESSION_ID", session_text, 1) != 0 ||
            setenv("BLIT_SESSION_TOKEN", session_token, 1) != 0 ||
            setenv("BLIT_SURFACE_ID", surface_text, 1) != 0 ||
            setenv("BLIT_SERVER_PORT", port_text, 1) != 0 ||
            /* What a child can key Blit-only features on (ADR 0196: the
               battery and volume icons arrived in 0.2.38) without a token
               or a request. Not TERM_PROGRAM: Hibr names a display after
               that, and it would rename every display "blit". */
            setenv("BLIT_VERSION", blit_version, 1) != 0 ||
            setenv("TERM", "xterm-kitty", 1) != 0 ||
            setenv("COLORTERM", "truecolor", 1) != 0 ||
            /* Hibr's auto bidi probe treats xterm-kitty as a terminal
               that reorders RTL text. Blit preserves cell order, so Hibr
               must own bidi ordering while its console selects Kitty
               graphics. API environment entries below can override either
               integration default explicitly. */
            setenv("DT_BIDI", "on", 1) != 0 ||
            setenv("HIBR_GFX", "kitty", 1) != 0)
                _exit(126);
        /* Authentication is checked before route dispatch, so a configured
           token also protects the owner handshake and the stream upgrade
           that the Hibr adapter needs. Supply the credential through the
           environment Blit already owns rather than making a working
           desktop depend on the operator configuring the same value twice.
           ADR 0055 records the consequence: every child run as the
           server's own user sees it. The API's own environment entries are
           applied after this and overwrite, so a client may set it empty to
           opt a child out.
           A child run as another user ("user", or a login's desktop) gets
           no root secret at all (security review SR-8): not BLIT_API_TOKEN,
           and not the server's own BLIT_AUTH_TOKEN or BLIT_UPDATE_TOKEN,
           which systemd's EnvironmentFile puts in this process's
           environment and execve passed on. The token is a root shell
           (SR-9), so the drop would gain nothing. Unset here, in the child
           only: the server keeps them for its own re-exec on a restart.
           The frame token stays: it is this session's own, accepted only
           from the session's uid. */
        if (run_as_user && run_uid != geteuid()) {
            if (unsetenv("BLIT_AUTH_TOKEN") != 0 ||
                unsetenv("BLIT_UPDATE_TOKEN") != 0 ||
                unsetenv("BLIT_UPDATE_TOKEN_FILE") != 0 ||
                unsetenv("BLIT_API_TOKEN") != 0)
                _exit(126);
        } else if (!(hibr_desktop_join && hibr_owner != NULL && hibr_owner->login_manager) &&
            runtime->auth_token[0] != '\0' &&
            setenv("BLIT_API_TOKEN", runtime->auth_token, 1) != 0)
                _exit(126);
        if (pane_id[0] != '\0' && setenv("BLIT_PANE_ID", pane_id, 1) != 0)
            _exit(126);
        /* The VT this display owns, for a login screen running here: a pty
           says no seat and no VT, so without it logind registered every
           login on a Blit display as a remote session with no seat, and
           WirePlumber, NetworkManager's policy and logind's own brightness
           would not serve the person at the machine (hibr #367). */
        if (blit_vt_number() > 0) {
            char vt_text[16];
            snprintf(vt_text, sizeof(vt_text), "%d", blit_vt_number());
            if (setenv("BLIT_VTNR", vt_text, 1) != 0)
                _exit(126);
        }
        /* Native hold alone owns the 2-D union. Optional initial placement
           is explicit; never infer horizontal slots or move the primary. */
        if (join_position_present) {
            char pane_row[32];
            char pane_column[32];
            snprintf(pane_row, sizeof(pane_row), "%d", join_position[0]);
            snprintf(pane_column, sizeof(pane_column), "%d", join_position[1]);
            if (setenv("BLIT_HIBR_PANE_ROW", pane_row, 1) != 0 ||
                setenv("BLIT_HIBR_PANE_COL", pane_column, 1) != 0)
                _exit(126);
        }
        /* ADR 0064 stage 5. A chosen default PCM reaches a child as ALSA's
           own environment variables, which is the whole of what Blit can
           honour: it has no audio engine, so it cannot route a stream, and
           execve means the choice reaches only children launched after it was
           made -- never a session already running. */
        {
            const BlitAudioDevice *playback = default_audio_device(runtime, 1);
            const BlitAudioDevice *capture = default_audio_device(runtime, 0);
            char number[16];
            if (playback != NULL) {
                snprintf(number, sizeof(number), "%d", playback->card);
                if (setenv("ALSA_CARD", playback->card_id, 1) != 0 ||
                    setenv("ALSA_PCM_CARD", number, 1) != 0)
                    _exit(126);
                snprintf(number, sizeof(number), "%d", playback->device);
                if (setenv("ALSA_PCM_DEVICE", number, 1) != 0 ||
                    setenv("BLIT_AUDIO_PLAYBACK", playback->id, 1) != 0)
                    _exit(126);
            }
            if (capture != NULL &&
                setenv("BLIT_AUDIO_CAPTURE", capture->id, 1) != 0)
                _exit(126);
        }
        if (run_as_user) {
            if (initgroups(run_user, run_gid) != 0 ||
                setgid(run_gid) != 0 || setuid(run_uid) != 0 ||
                setenv("HOME", run_home, 1) != 0 ||
                setenv("USER", run_user, 1) != 0 ||
                setenv("LOGNAME", run_user, 1) != 0)
                _exit(126);
        }
        if (hibr_desktop_join && hibr_owner != NULL && hibr_owner->login_manager &&
            setenv("PATH", "/usr/bin:/bin", 1) != 0) _exit(126);
        for (environment_index = 0; environment_index < environment_count;
             ++environment_index)
            if (setenv(environment_keys[environment_index],
                       environment_values[environment_index], 1) != 0)
                _exit(126);
        /* Shared /tmp is required for ordinary user hold/control clients.
           Never replace its old namespace isolation with a predictable
           privileged log filename. Allocate as the final session user,
           after credential drop and explicit environment overrides. */
        if (hibr_process && getenv("DT_LOG") == NULL) {
            char log_directory[] = "/tmp/blit-hibr-XXXXXX";
            /* The server's directory, made before the fork; this one only
               if that could not be made. */
            if (hibr_log_dir[0] != '\0')
                snprintf(hibr_log_path, sizeof(hibr_log_path), "%s/desktop.log",
                         hibr_log_dir);
            else if (mkdtemp(log_directory) == NULL) _exit(126);
            else
                snprintf(hibr_log_path, sizeof(hibr_log_path), "%s/desktop.log",
                         log_directory);
            if (setenv("DT_LOG", hibr_log_path, 0) != 0) _exit(126);
        }
        execve(command, arguments, environ);
        _exit(127);
    }
    fcntl(master_fd, F_SETFL, O_NONBLOCK);
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        if (!runtime->sessions[i].used) {
            BlitSession *session = &runtime->sessions[i];
            memset(session, 0, sizeof(*session));
            session->used = 1;
            session->id = session_id;
            snprintf(session->hibr_session_token,
                     sizeof(session->hibr_session_token), "%s", session_token);
            snprintf(session->frame_token, sizeof(session->frame_token), "%s", frame_token);
            session->frame_uid = run_as_user ? run_uid : geteuid();
            ++runtime->next_session_id;
            session->process_id = process_id;
            session->pty_fd = master_fd;
            session->login_identity_fd = -1;
            session->revision = 1;
            session->exit_code = -1;
            session->hibr_resume_requested = hibr_resume_requested;
            session->hibr_process = hibr_process;
            snprintf(session->hibr_log_dir, sizeof(session->hibr_log_dir), "%s", hibr_log_dir);
            session->hibr_desktop_primary = hibr_desktop_primary;
            session->hibr_desktop_join = hibr_desktop_join;
            if (hibr_desktop_join && hibr_owner != NULL && hibr_owner->login_manager) {
                session->native_login_id = hibr_owner->id;
                session->native_owner_pid = hibr_owner->login_desktop_pid;
                session->native_owner_start_ticks = hibr_owner->login_desktop_start_ticks;
            }
            if (hibr_desktop_result > 0)
                snprintf(session->hibr_desktop_session,
                         sizeof(session->hibr_desktop_session), "%s",
                         hibr_desktop_session);
            session->terminal_autowrap = 1;
            session->terminal_emoji_layout = emoji_layout;
            session->terminal_cell_width = runtime_terminal_cell_width(runtime);
            session->terminal_cell_height = runtime_terminal_cell_height(runtime);
            snprintf(session->terminal_term, sizeof(session->terminal_term),
                     "xterm-kitty");
            {
                int environment_index;
                for (environment_index = 0;
                     environment_index < environment_count;
                     ++environment_index) {
                    const char *key = environment_keys[environment_index];
                    const char *value = environment_values[environment_index];
                    if (strcmp(key, "TERM") == 0)
                        snprintf(session->terminal_term,
                                 sizeof(session->terminal_term), "%s", value);
                    else if (strcmp(key, "DT_INK") == 0 ||
                        strcmp(key, "BLIT_TERMINAL_FG") == 0)
                        snprintf(session->terminal_default_foreground,
                                 sizeof(session->terminal_default_foreground),
                                 "%s", value);
                    else if (strcmp(key, "DT_FACE") == 0 ||
                             strcmp(key, "BLIT_TERMINAL_BG") == 0)
                        snprintf(session->terminal_default_background,
                                 sizeof(session->terminal_default_background),
                                 "%s", value);
                }
            }
            /* A Hibr --join process is not a second desktop writer.  It is a
               real hold client whose PTY carries its own viewport, so Blit
               parses that stream into this pane.  The packaged primary uses
               the same native Hibr PTY path; an explicitly external provider
               is the only API-owned exception. */
            session->surface_mode = hibr_desktop_join ? BLIT_SURFACE_TERMINAL :
                (strcmp(surface_mode, "external") == 0 ?
                 BLIT_SURFACE_EXTERNAL :
                 (strcmp(surface_mode, "mirror") == 0 ?
                  BLIT_SURFACE_MIRROR : BLIT_SURFACE_TERMINAL));
            /* #155: running from the fork. Its first output is
               `output_seen`, which arms the pane's geometry reassert below;
               a program that runs silently is running all the same. */
            snprintf(session->state, sizeof(session->state), "running");
            if (hibr_process && !hibr_desktop_join &&
                session_surface_is_owner_authored(session)) {
                /* An external Hibr provider publishes through the API rather
                   than the PTY. Arm its ownership-scoped geometry reassert;
                   native Hibr terminal sessions use the normal PTY path. */
                session->attach_reassert_pending = 1;
                session->attach_reassert_attempts = 0;
                session->attach_reassert_max_attempts = 32;
                session->attach_unsettled = 1;
                session->attach_reassert_hibr_matches = 0;
                session->attach_reassert_due_us = monotonic_us() + 250000ULL;
            }
            snprintf(session->surface_id, sizeof(session->surface_id),
                     "surface-%llu", session->id);
            snprintf(session->display_id, sizeof(session->display_id), "%s",
                     display_id);
            snprintf(session->pane_id, sizeof(session->pane_id), "%s", pane_id);
            {
                BlitSurface *surface = (BlitSurface *)calloc(1, sizeof(*surface));
                if (surface == NULL) {
                    terminate_session_process(process_id);
                    close(master_fd);
                    memset(session, 0, sizeof(*session));
                    return 0;
                }
                runtime->surfaces[i] = surface;
                surface_grid_init(surface);
                surface->used = 1;
                surface->id = session->id;
                surface->revision = 1;
                surface->owner_session_id = session->id;
                surface->width = width;
                surface->height = height;
                surface->cursor_visible = 1;
                surface->cursor_style = 1;
                surface->scroll_top = 0;
                surface->scroll_bottom = height - 1;
                surface->lrmm_enabled = 0;
                surface->left_margin = 0;
                surface->right_margin = width - 1;
                terminal_reset_tabs(surface);
                snprintf(surface->state, sizeof(surface->state), "available");
            }
            ++runtime->session_count;
            if (pane != NULL)
                ++runtime->topology_revision;
            /* Session creation can succeed before the PTY has produced its
               first byte.  The newly attached pane still needs a complete
               first frame and must not wait for a later terminal write. */
            runtime->render_pending = 1;
            *created = session;
            return 1;
        }
    }
    kill(process_id, SIGTERM);
    close(master_fd);
    return 0;
}

/* Blit owns the login-manager lifecycle, while Hibr owns authentication and
   the per-user session.  Keep the login command construction here rather than
   teaching the generic session API about a second command vocabulary. */
static int native_client_name_for_target(BlitRuntime *, const char *, const char *, char *, size_t);

static int create_login_session(BlitRuntime *runtime, BlitSession **created)
{
    char command[512];
    char request[2048];
    char script[512];
    char session_command[1024];
    char pane_id[256];
    char escaped_command[512];
    char escaped_script[512];
    char escaped_session_command[1024];
    char escaped_pane_id[256];
    int written;
    int result;
    int pane_index;
    int handoff[2] = {-1, -1};
    int identity_available = 0;
    char client_name[64] = "";

    if (geteuid() != 0)
        return -1;
    snprintf(command, sizeof(command), "%s", runtime->login_command);
    snprintf(script, sizeof(script), "%s", runtime->login_script);
    snprintf(session_command, sizeof(session_command), "%s",
             runtime->login_session_command);
    if (command[0] == '\0' || access(command, X_OK) != 0)
        return -2;
    if (script[0] != '\0' && access(script, R_OK) != 0)
        return -2;

    pane_id[0] = '\0';
    if (runtime->login_preferred_pane_id[0] != '\0' &&
        find_pane_id(runtime, runtime->login_preferred_pane_id) != NULL) {
        runtime->login_preferred_missing_us = 0;
        snprintf(pane_id, sizeof(pane_id), "%s", runtime->login_preferred_pane_id);
    } else if (runtime->login_preferred_pane_id[0] != '\0' &&
               runtime->login_fallback_wait) {
        return -3;
    } else if (runtime->login_preferred_pane_id[0] != '\0' &&
               (runtime->login_preferred_missing_us == 0 ||
                monotonic_us() - runtime->login_preferred_missing_us <
                    BLIT_LOGIN_PREFERRED_GRACE_US)) {
        /* The preferred pane is not there yet: give it a moment, since its
           monitor may still be waking, rather than making another primary. */
        if (runtime->login_preferred_missing_us == 0) {
            char detail[256];
            runtime->login_preferred_missing_us = monotonic_us();
            snprintf(detail, sizeof(detail),
                     "preferred login pane %s is not present yet; waiting up to %llu s before the first available",
                     runtime->login_preferred_pane_id,
                     (unsigned long long)(BLIT_LOGIN_PREFERRED_GRACE_US / 1000000ULL));
            diagnostic_log(runtime, "info", "login_preferred_pane_waiting", detail);
        }
        return -3;
    } else if (runtime->pane_count > 0) {
        for (pane_index = 0; pane_index < runtime->pane_count; ++pane_index)
            if (runtime->panes[pane_index].used) {
                if (runtime->login_preferred_pane_id[0] == '\0' &&
                    runtime->login_display_id[0] != '\0' &&
                    strcmp(runtime->panes[pane_index].display_id,
                           runtime->login_display_id) != 0)
                    continue;
                snprintf(pane_id, sizeof(pane_id), "%s",
                         runtime->panes[pane_index].id);
                break;
            }
    }
    if (pane_id[0] == '\0' && runtime->login_display_id[0] == '\0' &&
        runtime->display_count > 0)
        snprintf(runtime->login_display_id, sizeof(runtime->login_display_id),
                 "display-%llu", runtime->displays[0].id);
    if (pane_id[0] == '\0' && runtime->login_display_id[0] == '\0')
        return -3;
    if (pane_id[0] != '\0') {
        BlitPane *login_pane = find_pane_id(runtime, pane_id);
        snprintf(runtime->login_pane_id, sizeof(runtime->login_pane_id),
                 "%s", pane_id);
        if (runtime->login_display_id[0] == '\0' && login_pane != NULL)
            snprintf(runtime->login_display_id,
                     sizeof(runtime->login_display_id), "%s",
                     login_pane->display_id);
    }

    /* Decorate only the packaged hook. An operator's custom command has no
       implicit FD protocol. Fail closed for automation, not ordinary login. */
    if (strcmp(session_command, BLIT_DEFAULT_LOGIN_SESSION_COMMAND) == 0) {
        int yes = 1;
        struct timeval receive_timeout = {5, 0};
        if (!native_client_name_for_target(runtime, pane_id, runtime->login_display_id,
                                           client_name, sizeof(client_name))) {
            diagnostic_log(runtime, "error", "stable_client_name_unavailable",
                           "Login target has ambiguous or occupied native client identity.");
            return -4;
        }
        if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, handoff) == 0 &&
            handoff[0] < FD_SETSIZE && handoff[1] < FD_SETSIZE &&
            setsockopt(handoff[0], SOL_SOCKET, SO_PASSCRED, &yes, sizeof(yes)) == 0 &&
            fcntl(handoff[0], F_SETFL, O_NONBLOCK) == 0 &&
            setsockopt(handoff[1], SOL_SOCKET, SO_RCVTIMEO,
                       &receive_timeout, sizeof(receive_timeout)) == 0) {
            identity_available = 1;
            snprintf(session_command, sizeof(session_command),
                     "%s --blit-handoff-fd %d --blit-client-name %s",
                     BLIT_DEFAULT_LOGIN_SESSION_COMMAND, handoff[1], client_name);
        } else {
            if (handoff[0] >= 0) close(handoff[0]);
            if (handoff[1] >= 0) close(handoff[1]);
            handoff[0] = handoff[1] = -1;
            fprintf(stderr, "blit: login identity handoff unavailable\n");
        }
    }
    json_escape(command, escaped_command, sizeof(escaped_command));
    json_escape(script, escaped_script, sizeof(escaped_script));
    json_escape(session_command, escaped_session_command,
                sizeof(escaped_session_command));
    json_escape(pane_id, escaped_pane_id, sizeof(escaped_pane_id));
    if (script[0] != '\0') {
        if (pane_id[0] != '\0') {
            written = snprintf(request, sizeof(request),
                "{\"command\":\"%s\",\"arguments\":[\"%s\"],"
                "\"pane_id\":\"%s\",\"environment\":{"
                "\"LG_SESSIONCMD\":\"%s\"}}",
                escaped_command, escaped_script, escaped_pane_id,
                escaped_session_command);
        } else {
            written = snprintf(request, sizeof(request),
                "{\"command\":\"%s\",\"arguments\":[\"%s\"],"
                "\"display_id\":\"%s\",\"environment\":{"
                "\"LG_SESSIONCMD\":\"%s\"}}",
                escaped_command, escaped_script, runtime->login_display_id,
                escaped_session_command);
        }
    } else if (pane_id[0] != '\0') {
        written = snprintf(request, sizeof(request),
            "{\"command\":\"%s\",\"pane_id\":\"%s\","
            "\"environment\":{\"LG_SESSIONCMD\":\"%s\"}}",
            escaped_command, escaped_pane_id, escaped_session_command);
    } else {
        written = snprintf(request, sizeof(request),
            "{\"command\":\"%s\",\"display_id\":\"%s\","
            "\"environment\":{\"LG_SESSIONCMD\":\"%s\"}}",
            escaped_command, runtime->login_display_id,
            escaped_session_command);
    }
    if (written < 0 || (size_t)written >= sizeof(request)) {
        if (handoff[0] >= 0) close(handoff[0]);
        if (handoff[1] >= 0) close(handoff[1]);
        return -4;
    }
    result = create_session(runtime, request, created, handoff[1]);
    if (handoff[1] >= 0) close(handoff[1]);
    if (result != 1) {
        if (handoff[0] >= 0) close(handoff[0]);
        return -4;
    }
    (*created)->login_identity_fd = handoff[0];
    snprintf((*created)->login_client_name, sizeof((*created)->login_client_name), "%s", client_name);
    snprintf((*created)->login_desktop_reason, sizeof((*created)->login_desktop_reason), "awaiting_native_query");
    (*created)->login_identity_state = identity_available ? 1 : 0;
    snprintf((*created)->login_identity_reason,
             sizeof((*created)->login_identity_reason), "%s",
             identity_available ? "awaiting_authenticated_hook" :
             (strcmp(runtime->login_session_command,
                     BLIT_DEFAULT_LOGIN_SESSION_COMMAND) == 0 ?
              "handoff_setup_failed" : "custom_session_command"));
    /* The login resource is the owner of the requested pane.  Keep the
       session metadata on that same canonical id before topology derives its
       surface assignment.  This closes the otherwise ambiguous state where
       GET /v1/login reports the requested pane while the returned session
       remains attached to a different pane after a backend handoff. */
    if (pane_id[0] != '\0') {
        snprintf((*created)->pane_id, sizeof((*created)->pane_id), "%s",
                 pane_id);
        {
            BlitPane *login_pane = find_pane_id(runtime, pane_id);
            if (login_pane != NULL)
                snprintf((*created)->display_id,
                         sizeof((*created)->display_id), "%s",
                         login_pane->display_id);
        }
    }
    (*created)->login_manager = 1;
    runtime->login_session_id = (*created)->id;
    runtime->login_restart_due_us = 0;
    return 1;
}

static void service_login_identity(BlitSession *session)
{
    char payload[32];
    struct iovec vector;
    struct msghdr message;
    union {
        struct cmsghdr alignment;
        unsigned char bytes[CMSG_SPACE(sizeof(struct ucred)) +
                            CMSG_SPACE(sizeof(int) * 8)];
    } control;
    struct cmsghdr *header;
    struct ucred credential;
    ssize_t length;
    int credential_count = 0;
    int unexpected_control = 0;
    const char *reason = "invalid_message";
    const char *kind = NULL;

    if (session->login_identity_fd < 0 || session->login_identity_state != 1)
        return;
    memset(&message, 0, sizeof(message));
    memset(&credential, 0, sizeof(credential));
    vector.iov_base = payload;
    vector.iov_len = sizeof(payload);
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control.bytes;
    message.msg_controllen = sizeof(control.bytes);
    length = recvmsg(session->login_identity_fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (length < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    if (length >= 0) {
        for (header = CMSG_FIRSTHDR(&message); header != NULL;
             header = CMSG_NXTHDR(&message, header)) {
            if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS) {
                size_t count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                size_t i;
                int *fds = (int *)CMSG_DATA(header);
                for (i = 0; i < count; ++i) close(fds[i]);
                unexpected_control = 1;
            } else if (header->cmsg_level == SOL_SOCKET &&
                       header->cmsg_type == SCM_CREDENTIALS &&
                       header->cmsg_len == CMSG_LEN(sizeof(credential))) {
                memcpy(&credential, CMSG_DATA(header), sizeof(credential));
                ++credential_count;
            } else {
                unexpected_control = 1;
            }
        }
        if (length == 7 && memcmp(payload, "desktop", 7) == 0) kind = "desktop";
        if (length == 5 && memcmp(payload, "shell", 5) == 0) kind = "shell";
    }
    if (length < 0) reason = "receive_failed";
    else if (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) reason = "truncated_message";
    else if (unexpected_control || credential_count != 1) reason = "invalid_credentials";
    else if (credential.uid == 0) reason = "root_sender";
    else if (!process_is_descendant(credential.pid, session->process_id)) reason = "foreign_sender";
    else if (kind != NULL) reason = "kernel_credentials_verified";
    session->login_identity_state = strcmp(reason, "kernel_credentials_verified") == 0 ? 2 : 3;
    snprintf(session->login_identity_reason, sizeof(session->login_identity_reason), "%s", reason);
    if (session->login_identity_state == 2) {
        session->login_identity_uid = credential.uid;
        session->login_identity_gid = credential.gid;
        session->login_identity_pid = credential.pid;
        snprintf(session->login_identity_kind, sizeof(session->login_identity_kind), "%s", kind);
    }
    /* One bounded response to the waiting hook. Never block the render loop
       or accept a second identity from this login lifetime. */
    send(session->login_identity_fd,
         session->login_identity_state == 2 ? "ok" : "rejected",
         session->login_identity_state == 2 ? 2 : 8,
         MSG_DONTWAIT | MSG_NOSIGNAL);
    close(session->login_identity_fd);
    session->login_identity_fd = -1;
}

static void login_identity_json(BlitSession *session, char *body, size_t capacity)
{
    static const char *states[] = {"unavailable", "waiting", "verified", "rejected"};
    if (session != NULL && !session->child_exited && session->login_identity_state == 2) {
        snprintf(body, capacity,
                 "{\"state\":\"verified\",\"reason\":\"kernel_credentials_verified\","
                 "\"uid\":%lu,\"gid\":%lu,\"sender_pid\":%ld,\"session_kind\":\"%s\"}",
                 (unsigned long)session->login_identity_uid,
                 (unsigned long)session->login_identity_gid,
                 (long)session->login_identity_pid, session->login_identity_kind);
    } else {
        int active = session != NULL && !session->child_exited;
        snprintf(body, capacity,
                 "{\"state\":\"%s\",\"reason\":\"%s\",\"uid\":null,\"gid\":null,"
                 "\"sender_pid\":null,\"session_kind\":null}",
                 active ? states[session->login_identity_state] : "unavailable",
                 active ? session->login_identity_reason : "no_active_login");
    }
}

static unsigned long long native_process_start_ticks(pid_t pid)
{
    char path[64], data[4096], *cursor, *end;
    ssize_t length;
    int fd, field;
    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    length = read(fd, data, sizeof(data)-1);
    close(fd);
    if (length <= 0) return 0;
    data[length] = '\0';
    cursor = strrchr(data, ')');
    if (cursor == NULL || cursor[1] != ' ') return 0;
    cursor += 2;
    if (*cursor == 'Z' || *cursor == 'X' || *cursor == 'x') return 0;
    for (field = 3; field < 22; ++field) {
        cursor = strchr(cursor, ' ');
        if (cursor == NULL) return 0;
        while (*cursor == ' ') ++cursor;
    }
    errno = 0;
    {
        unsigned long long ticks = strtoull(cursor, &end, 10);
        return !errno && end != cursor && (*end == ' ' || *end == '\n') ? ticks : 0;
    }
}

static unsigned long long native_owner_identity(pid_t pid, uid_t uid)
{
    char path[64], data[4096], *line;
    unsigned long ids[4];
    unsigned long long ticks = native_process_start_ticks(pid);
    int fd;
    ssize_t length;
    if (ticks == 0) return 0;
    snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    length = read(fd, data, sizeof(data)-1);
    close(fd);
    if (length <= 0) return 0;
    data[length] = '\0';
    line = strstr(data, "\nUid:");
    if (line == NULL || sscanf(line+5, "%lu %lu %lu %lu", &ids[0], &ids[1], &ids[2], &ids[3]) != 4)
        return 0;
    if (ids[0] != uid || ids[1] != uid || ids[2] != uid || ids[3] != uid)
        return 0;
    return native_process_start_ticks(pid) == ticks ? ticks : 0;
}

static void cancel_login_observer(BlitRuntime *runtime)
{
    if (runtime->login_observer_pid <= 0 || runtime->login_observer_cancelled)
        return;
    if (kill(-runtime->login_observer_pid, SIGKILL) < 0)
        kill(runtime->login_observer_pid, SIGKILL);
    if (runtime->login_observer_fd >= 0) close(runtime->login_observer_fd);
    runtime->login_observer_fd = -1;
    runtime->login_observer_cancelled = 1;
    /* Reaped by service_login_desktop, never a blocking render-loop wait. */
}

static void native_observation_result(BlitRuntime *runtime, BlitSession *session,
                                      uint64_t now, int status)
{
    long pid = 0;
    int g[7], valid = 0;
    const char *reason = "invalid_native_observation";
    unsigned long long ticks = 0;
    BlitSurface *surface = find_surface_id(runtime, session->id);
    char *output = runtime->login_observer_output;
    BlitNativeDesktopClient clients[BLIT_MAX_NATIVE_CLIENTS];
    int client_count = 0;
    output[runtime->login_observer_length] = '\0';
    session->login_desktop_client_count = 0;
    if (runtime->login_observer_length >= sizeof(runtime->login_observer_output)-1) {
        session->login_desktop_state = 2;
        snprintf(session->login_desktop_reason, sizeof(session->login_desktop_reason), "native_output_limit");
        return;
    }
    if (memchr(output, '\0', runtime->login_observer_length) != NULL) {
        session->login_desktop_state = 2;
        snprintf(session->login_desktop_reason, sizeof(session->login_desktop_reason), "invalid_native_observation");
        return;
    }
    if (strncmp(output, "ready ", 6) == 0) {
        char *cursor = output+6, *end;
        int i;
        valid = 1;
        for (i = 0; i < 8; ++i) {
            long number;
            if (*cursor < '0' || *cursor > '9') { valid = 0; break; }
            errno = 0;
            number = strtol(cursor, &end, 10);
            if (errno || number < 0 || number > INT_MAX ||
                *end != (i == 7 ? '\n' : ' ')) { valid = 0; break; }
            if (i == 0) pid = number; else g[i-1] = (int)number;
            cursor = end+1;
        }
        if (valid && strncmp(cursor, "clients ", 8) == 0) {
            long count;
            count = strtol(cursor + 8, &end, 10);
            if (end == cursor + 8 || count < 1 ||
                count > BLIT_MAX_NATIVE_CLIENTS || *end != '\n') {
                valid = 0;
            } else {
                client_count = (int)count;
                cursor = end + 1;
                for (i = 0; i < client_count; ++i) {
                    char client_name[64];
                    int row, column, rows, columns, primary, consumed = 0;
                    int j;
                    if (sscanf(cursor,
                               "client %63s %d %d %d %d %d%n",
                               client_name, &row, &column, &rows, &columns,
                               &primary, &consumed) != 6 || consumed <= 0 ||
                        cursor[consumed] != '\n') {
                        valid = 0;
                        break;
                    }
                    for (j = 0; client_name[j] != '\0'; ++j) {
                        unsigned char c = (unsigned char)client_name[j];
                        if (!((c >= 'a' && c <= 'z') ||
                              (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9') || c == '_' ||
                              c == '.' || c == ':' || c == '#' || c == '-'))
                            valid = 0;
                    }
                    if (row < -32767 || row > 32767 ||
                        column < -32767 || column > 32767 ||
                        rows < 1 || rows > 32767 ||
                        columns < 1 || columns > 32767 ||
                        (primary != 0 && primary != 1))
                        valid = 0;
                    for (j = 0; j < i; ++j)
                        if (strcmp(clients[j].name, client_name) == 0)
                            valid = 0;
                    snprintf(clients[i].name, sizeof(clients[i].name),
                             "%s", client_name);
                    clients[i].row = row;
                    clients[i].column = column;
                    clients[i].rows = rows;
                    clients[i].columns = columns;
                    clients[i].primary = primary;
                    cursor += consumed + 1;
                }
                if (*cursor != '\0') valid = 0;
            }
        } else {
            valid = 0;
        }
    }
    session->login_desktop_state = 2;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        reason = "native_query_failed";
    } else if (strcmp(output, "waiting client_name_in_use\n") == 0) {
        reason = "native_client_name_in_use";
        session->login_desktop_observed_us = now;
    } else if (strcmp(output, "waiting owner_missing\n") == 0 ||
               strcmp(output, "waiting client_missing\n") == 0 ||
               strcmp(output, "waiting owner_changed\n") == 0) {
        session->login_desktop_state = 0;
        reason = output[8] == 'c' ? "client_missing" :
                 strcmp(output, "waiting owner_changed\n") == 0 ? "owner_changed" : "owner_missing";
        session->login_desktop_observed_us = now;
    } else if (valid &&
               pid > 1 && pid <= INT_MAX && g[0] > 0 && g[1] > 0 &&
               g[2] >= 0 && g[3] >= 0 && g[4] > 0 && g[5] > 0 &&
               g[4] <= g[0] && g[5] <= g[1] &&
               g[2] <= g[0]-g[4] && g[3] <= g[1]-g[5] &&
               (g[6] == 0 || g[6] == 1)) {
        ticks = native_owner_identity((pid_t)pid, session->login_identity_uid);
        if (ticks == 0) reason = "owner_identity_mismatch";
        else if (surface == NULL || surface->height != g[4] || surface->width != g[5])
            reason = "client_geometry_mismatch";
        else {
            int i;
            int named_client_found = 0;
            for (i = 0; i < client_count; ++i) {
                if (strcmp(clients[i].name, session->login_client_name) != 0)
                    continue;
                if (clients[i].row != g[2] || clients[i].column != g[3] ||
                    clients[i].rows != g[4] ||
                    clients[i].columns != g[5] ||
                    clients[i].primary != g[6])
                    break;
                named_client_found = 1;
            }
            if (!named_client_found) {
                reason = "native_client_list_mismatch";
                session->login_desktop_state = 2;
                snprintf(session->login_desktop_reason,
                         sizeof(session->login_desktop_reason), "%s", reason);
                return;
            }
            session->login_desktop_state = 1;
            reason = "native_client_verified";
            session->login_desktop_pid = (pid_t)pid;
            session->login_desktop_start_ticks = ticks;
            memcpy(session->login_desktop_geometry, g, sizeof(g));
            session->login_desktop_client_count = client_count;
            memcpy(session->login_desktop_clients, clients,
                   (size_t)client_count * sizeof(clients[0]));
            session->login_desktop_observed_us = now;
        }
    }
    snprintf(session->login_desktop_reason, sizeof(session->login_desktop_reason), "%s", reason);
}

static void service_login_desktop(BlitRuntime *runtime, uint64_t now)
{
    BlitSession *session = find_session_id(runtime, runtime->login_session_id);
    int eligible = session != NULL && !session->child_exited &&
        session->login_identity_state == 2 &&
        strcmp(session->login_identity_kind, "desktop") == 0 && session->login_client_name[0];
    if (runtime->login_observer_pid > 0) {
        int status = 0;
        pid_t result;
        siginfo_t info;
        if (!eligible || session->id != runtime->login_observer_session)
            cancel_login_observer(runtime);
        if (!runtime->login_observer_cancelled && runtime->login_observer_fd >= 0) {
            ssize_t length = read(runtime->login_observer_fd,
                runtime->login_observer_output + runtime->login_observer_length,
                sizeof(runtime->login_observer_output)-1-runtime->login_observer_length);
            if (length > 0) runtime->login_observer_length += (size_t)length;
            if (length == 0) {
                close(runtime->login_observer_fd);
                runtime->login_observer_fd = -1;
            }
            if (runtime->login_observer_length >= sizeof(runtime->login_observer_output)-1) {
                session->login_desktop_state = 2;
                snprintf(session->login_desktop_reason, sizeof(session->login_desktop_reason), "native_output_limit");
                cancel_login_observer(runtime);
            }
        }
        if (!runtime->login_observer_cancelled && now >= runtime->login_observer_deadline_us) {
            session->login_desktop_state = 2;
            snprintf(session->login_desktop_reason, sizeof(session->login_desktop_reason), "native_query_timeout");
            cancel_login_observer(runtime);
        }
        memset(&info, 0, sizeof(info));
        if (waitid(P_PID, runtime->login_observer_pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
            info.si_pid != 0) {
            /* The worker PID is still reserved by this unreaped child.
               Remove any worker descendants before releasing that identity. */
            kill(-runtime->login_observer_pid, SIGKILL);
        }
        result = waitpid(runtime->login_observer_pid, &status, WNOHANG);
        if (result == 0 || (result < 0 && errno == EINTR)) return;
        if (!runtime->login_observer_cancelled && eligible &&
            session->id == runtime->login_observer_session && result > 0) {
            /* A child may exit before all its final pipe bytes were read.
               Keep draining before interpreting even a successful exit. */
            if (runtime->login_observer_fd >= 0) {
                ssize_t length;
                while ((length = read(runtime->login_observer_fd,
                    runtime->login_observer_output + runtime->login_observer_length,
                    sizeof(runtime->login_observer_output)-1-runtime->login_observer_length)) > 0)
                    runtime->login_observer_length += (size_t)length;
            }
            native_observation_result(runtime, session, now, status);
        }
        if (runtime->login_observer_fd >= 0) close(runtime->login_observer_fd);
        runtime->login_observer_fd = -1;
        runtime->login_observer_pid = 0;
        runtime->login_observer_due_us = now + BLIT_NATIVE_QUERY_INTERVAL_US;
        return;
    }
    if (!eligible || now < runtime->login_observer_due_us) return;
    {
        int pipes[2];
        pid_t pid;
        int previous_state = session->login_desktop_state;
        char previous_reason[64];
        snprintf(previous_reason, sizeof(previous_reason), "%s", session->login_desktop_reason);
        runtime->login_observer_due_us = now + BLIT_NATIVE_QUERY_INTERVAL_US;
        session->login_desktop_state = 2;
        snprintf(session->login_desktop_reason, sizeof(session->login_desktop_reason), "native_query_setup_failed");
        if (pipe2(pipes, O_CLOEXEC) < 0) return;
        if (pipes[0] >= FD_SETSIZE || fcntl(pipes[0], F_SETFL, O_NONBLOCK) < 0) {
            close(pipes[0]); close(pipes[1]); return;
        }
        pid = fork();
        if (pid == 0) {
            struct passwd *account;
            DIR *directory;
            struct dirent *entry;
            const char *observer = getenv("BLIT_HIBR_OBSERVER");
            char helper[512], account_home[512], account_name[128];
            int null_fd = open("/dev/null", O_RDWR);
            snprintf(helper, sizeof(helper), "%s", observer && *observer ? observer :
                     "/usr/share/blit/hibr/blit-desktop-observe.hibr");
            setpgid(0,0);
            if (null_fd < 0 || dup2(pipes[1], STDOUT_FILENO) < 0 ||
                dup2(null_fd, STDIN_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0) _exit(126);
            directory = opendir("/proc/self/fd");
            if (directory == NULL) _exit(126);
            while ((entry = readdir(directory)) != NULL) {
                int fd = atoi(entry->d_name);
                if (fd > 2 && fd != dirfd(directory)) close(fd);
            }
            closedir(directory);
            account = getpwuid(session->login_identity_uid);
            if (account == NULL || account->pw_uid != session->login_identity_uid ||
                strlen(account->pw_dir) >= sizeof(account_home) ||
                strlen(account->pw_name) >= sizeof(account_name)) _exit(126);
            snprintf(account_home, sizeof(account_home), "%s", account->pw_dir);
            snprintf(account_name, sizeof(account_name), "%s", account->pw_name);
            if (initgroups(account_name, session->login_identity_gid) != 0 ||
                setgid(session->login_identity_gid) != 0 || setuid(session->login_identity_uid) != 0)
                _exit(126);
            if (clearenv() != 0 || setenv("HOME", account_home, 1) != 0 ||
                setenv("USER", account_name, 1) != 0 || setenv("LOGNAME", account_name, 1) != 0 ||
                setenv("PATH", "/usr/bin:/bin", 1) != 0 || setenv("TERM", "xterm-kitty", 1) != 0)
                _exit(126);
            execl("/usr/bin/hibr", "hibr", helper, "desktop", session->login_client_name, (char *)NULL);
            _exit(127);
        }
        close(pipes[1]);
        if (pid < 0) { close(pipes[0]); return; }
        runtime->login_observer_fd = pipes[0];
        runtime->login_observer_pid = pid;
        runtime->login_observer_session = session->id;
        runtime->login_observer_deadline_us = now + BLIT_NATIVE_QUERY_DEADLINE_US;
        runtime->login_observer_length = 0;
        runtime->login_observer_cancelled = 0;
        /* Query activity does not invalidate a still-fresh previous result. */
        session->login_desktop_state = previous_state;
        snprintf(session->login_desktop_reason, sizeof(session->login_desktop_reason), "%s", previous_reason);
    }
}

static void login_desktop_json(BlitRuntime *runtime, BlitSession *session,
                                char *body, size_t capacity)
{
    const char *state = "inactive", *reason = "authentication_required";
    char owner[256] = "null", client[384] = "null", name[80] = "null";
    char clients[6144] = "[]";
    int active = session != NULL && !session->child_exited;
    uint64_t observed = active ? session->login_desktop_observed_us : 0;
    if (active && session->login_client_name[0])
        snprintf(name, sizeof(name), "\"%s\"", session->login_client_name);
    if (active && session->login_identity_state == 2) {
        if (strcmp(session->login_identity_kind, "desktop") != 0) reason = "shell_selected";
        else if (!session->login_client_name[0]) reason = "client_name_unavailable";
        else {
            state = session->login_desktop_state == 1 ? "ready" : session->login_desktop_state == 2 ? "error" : "waiting";
            reason = session->login_desktop_reason;
            if (session->login_desktop_state == 1 && monotonic_us()-observed > BLIT_NATIVE_OBSERVATION_TTL_US) {
                state = "waiting"; reason = "observation_expired";
            }
            if (strcmp(state, "ready") == 0) {
                int *g = session->login_desktop_geometry;
                size_t used = 0;
                int i;
                snprintf(owner, sizeof(owner), "{\"pid\":%ld,\"uid\":%lu,\"starttime_ticks\":%llu,\"rows\":%d,\"columns\":%d}",
                    (long)session->login_desktop_pid, (unsigned long)session->login_identity_uid,
                    session->login_desktop_start_ticks, g[0], g[1]);
                snprintf(client, sizeof(client), "{\"name\":%s,\"row\":%d,\"column\":%d,\"rows\":%d,\"columns\":%d,\"primary\":%s}",
                    name, g[2], g[3], g[4], g[5], g[6] ? "true" : "false");
                clients[0] = '[';
                clients[1] = '\0';
                used = 1;
                for (i = 0; i < session->login_desktop_client_count; ++i) {
                    BlitNativeDesktopClient *native = &session->login_desktop_clients[i];
                    int written = snprintf(clients + used, sizeof(clients) - used,
                        "%s{\"name\":\"%s\",\"row\":%d,\"column\":%d,\"rows\":%d,\"columns\":%d,\"primary\":%s}",
                        i ? "," : "", native->name, native->row, native->column,
                        native->rows, native->columns, native->primary ? "true" : "false");
                    if (written < 0 || (size_t)written >= sizeof(clients) - used) {
                        snprintf(clients, sizeof(clients), "[]");
                        used = 0;
                        break;
                    }
                    used += (size_t)written;
                }
                if (used > 0 && used < sizeof(clients) - 1) {
                    clients[used++] = ']';
                    clients[used] = '\0';
                }
            }
        }
    }
    snprintf(body, capacity, "{\"state\":\"%s\",\"reason\":\"%s\",\"session_name\":\"desktop\",\"client_name\":%s,"
        "\"query_in_flight\":%s,\"observed_monotonic_us\":%llu,\"owner\":%s,\"client\":%s,\"clients\":%s}",
        state, reason, name, active && runtime->login_observer_pid > 0 &&
        !runtime->login_observer_cancelled && runtime->login_observer_session == session->id ? "true" : "false",
        (unsigned long long)observed, owner, client, clients);
}

static int login_observer_wait_ms(BlitRuntime *runtime, uint64_t now)
{
    BlitSession *session;
    uint64_t due;
    if (runtime->login_observer_pid > 0) {
        if (runtime->login_observer_cancelled) return 100;
        if (runtime->login_observer_fd < 0) return 10;
        due = runtime->login_observer_deadline_us;
    } else {
        session = find_session_id(runtime, runtime->login_session_id);
        if (session == NULL || session->child_exited || session->login_identity_state != 2 ||
            strcmp(session->login_identity_kind, "desktop") != 0 || !session->login_client_name[0])
            return -1;
        due = runtime->login_observer_due_us;
    }
    return now >= due ? 0 : (int)((due-now+999ULL)/1000ULL);
}

/* A login-owned client must never outlive its authentication generation or
   follow a replacement native owner silently. Temporary query errors are not
   proof of logout. Cancellation/reaping is asynchronous, with no frame-loop
   waitpid sleep and no signal to the detached desktop owner. */
static void service_native_join_lifetimes(BlitRuntime *runtime, uint64_t now)
{
    int i;
    BlitSession *login = find_session_id(runtime, runtime->login_session_id);
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *join = &runtime->sessions[i];
        int invalid;
        if (!join->used || join->native_login_id == 0) continue;
        invalid = login == NULL || login->child_exited || login->id != join->native_login_id ||
            login->login_identity_state != 2 || strcmp(login->login_identity_kind, "desktop") != 0;
        if (!invalid && native_login_ready(login, now))
            invalid = login->login_desktop_pid != join->native_owner_pid ||
                login->login_desktop_start_ticks != join->native_owner_start_ticks;
        if (invalid && join->native_retire_due_us == 0) {
            char target[64];
            if (!join->child_exited) {
                if (kill(-join->process_id, SIGTERM) < 0) kill(join->process_id, SIGTERM);
            }
            join->native_retire_due_us = now + 100000ULL;
            snprintf(target, sizeof(target), "session-%llu", join->id);
            disable_input_routes_for_target(runtime, target);
        }
        if (join->native_retire_due_us == 0) continue;
        join->focused = 0;
        if (join->child_exited) { destroy_session(runtime, join); continue; }
        if (now >= join->native_retire_due_us) {
            if (kill(-join->process_id, SIGKILL) < 0) kill(join->process_id, SIGKILL);
            join->native_retire_due_us = UINT64_MAX;
        }
    }
}

static void login_manager_json(BlitRuntime *runtime, char *body,
                               size_t capacity)
{
    BlitSession *session = runtime->login_session_id != 0 ?
        find_session_id(runtime, runtime->login_session_id) : NULL;
    const char *state = runtime->login_enabled ? "starting" : "disabled";
    /* As large as every other caller's: a login session's clipboard alone
       is 8 KB escaped (security review SR-6). */
    char session_body[65536];
    char escaped_command[512];
    char escaped_script[512];
    char escaped_display[256];
    char escaped_pane[256];
    char display_value[300];
    char pane_value[300];
    char preferred[256];
    char preferred_value[300];
    char identity_body[512];
    char desktop_body[8192];

    json_escape(runtime->login_command, escaped_command,
                sizeof(escaped_command));
    json_escape(runtime->login_script, escaped_script, sizeof(escaped_script));
    json_escape(runtime->login_display_id, escaped_display,
                sizeof(escaped_display));
    json_escape(runtime->login_pane_id, escaped_pane, sizeof(escaped_pane));
    json_escape(runtime->login_preferred_pane_id, preferred, sizeof(preferred));
    if (preferred[0])
        snprintf(preferred_value, sizeof(preferred_value), "\"%s\"", preferred);
    else
        snprintf(preferred_value, sizeof(preferred_value), "null");
    if (runtime->login_display_id[0] != '\0')
        snprintf(display_value, sizeof(display_value), "\"%s\"",
                 escaped_display);
    else
        snprintf(display_value, sizeof(display_value), "null");
    if (runtime->login_pane_id[0] != '\0')
        snprintf(pane_value, sizeof(pane_value), "\"%s\"", escaped_pane);
    else
        snprintf(pane_value, sizeof(pane_value), "null");

    if (session != NULL) {
        refresh_session_state(runtime, session);
        state = session->state;
        session_json(runtime, session, session_body, sizeof(session_body));
    } else if (runtime->login_enabled) {
        state = runtime->login_restart_due_us != 0 ? "backoff" : "stopped";
    }
    login_identity_json(session, identity_body, sizeof(identity_body));
    login_desktop_json(runtime, session, desktop_body, sizeof(desktop_body));
    snprintf(body, capacity,
             "{\"state\":\"%s\",\"enabled\":%s,"
             "\"command\":\"%s\",\"script\":\"%s\","
             "\"display_id\":%s,\"pane_id\":%s,\"session\":%s,"
             "\"preferred_pane_id\":%s,\"fallback\":\"%s\",\"identity\":%s,\"desktop\":%s}",
             state, runtime->login_enabled ? "true" : "false",
             escaped_command, escaped_script,
             display_value, pane_value,
             session != NULL ? session_body : "null", preferred_value,
             runtime->login_fallback_wait ? "wait" : "first_available", identity_body, desktop_body);
}

static void service_login_manager(BlitRuntime *runtime, uint64_t now)
{
    BlitSession *session;
    char detail[256];
    int result;

    if (!runtime->login_enabled)
        return;
    session = runtime->login_session_id != 0 ?
        find_session_id(runtime, runtime->login_session_id) : NULL;
    if (session != NULL) {
        refresh_session_state(runtime, session);
        if (strcmp(session->state, "running") == 0)
            return;
        if (session->login_manager && !session->login_exit_reported) {
            snprintf(detail, sizeof(detail),
                     "session=%llu state=%s exit_code=%d child_exited=%s",
                     session->id, session->state, session->exit_code,
                     session->child_exited ? "true" : "false");
            diagnostic_log(runtime, "error", "login_session_exit", detail);
            session->login_exit_reported = 1;
        }
        if (runtime->login_restart_due_us == 0)
            runtime->login_restart_due_us = now + BLIT_LOGIN_RESTART_DELAY_US;
        if (now < runtime->login_restart_due_us)
            return;
        destroy_session(runtime, session);
        session = NULL;
    }
    if (runtime->login_restart_due_us != 0 &&
        now < runtime->login_restart_due_us)
        return;
    result = create_login_session(runtime, &session);
    if (result == 1) {
        runtime->login_start_reported = 0;
        return;
    }
    if (!runtime->login_start_reported) {
        snprintf(detail, sizeof(detail),
                 "login manager start failed: result=%d command=%s",
                 result, runtime->login_command);
        diagnostic_log(runtime, "error", "login_manager_start_failed", detail);
        runtime->login_start_reported = 1;
    }
    runtime->login_restart_due_us = now + 5000000ULL;
}

static int resize_session_surface(BlitSession *session, BlitSurface *surface,
                                  int width, int height)
{
    struct winsize size;
    int screen, y;

    if (width < 1 || height < 1 || width > BLIT_MAX_CELL_COLS ||
        height > BLIT_MAX_CELL_ROWS)
        return 0;
    terminal_scrollback_show_live(surface);
    memset(&size, 0, sizeof(size));
    size.ws_col = (unsigned short)width;
    size.ws_row = (unsigned short)height;
    size.ws_xpixel = (unsigned short)(width * session->terminal_cell_width);
    size.ws_ypixel = (unsigned short)(height * session->terminal_cell_height);
    if (session->pty_fd >= 0 && ioctl(session->pty_fd, TIOCSWINSZ, &size) < 0)
        return 0;

    /* Resize is a grid operation, not a terminal reset.  Preserve the
       overlapping whole cells on both screens, and blank cells which are no
       longer visible, including wide anchors cut by the new right edge.
       Hibr relies on this while resizing an attached
       desktop: clearing the whole grid here causes a blank frame and leaves
       stale combining/underline data to reappear after a later redraw. */
    for (screen = 0; screen < 2; ++screen) {
        BlitRow *rows = screen ? surface->saved_rows : surface->rows;
        for (y = 0; y < surface->height; ++y) {
            int keep = y >= height ? 0 :
                rows[y].cells[width - 1].attributes & BLIT_ATTR_WIDE ? width - 1 : width;
            blit_row_clear(&rows[y], keep, BLIT_MAX_CELL_COLS - keep);
        }
    }
    surface->width = width;
    surface->height = height;
    if (surface->cursor_x >= width)
        surface->cursor_x = width - 1;
    if (surface->cursor_y >= height)
        surface->cursor_y = height - 1;
    surface->scroll_top = 0;
    surface->scroll_bottom = height - 1;
    /* A resize resets the horizontal margins with the vertical ones: columns
       chosen for one width mean nothing at another. */
    surface->lrmm_enabled = 0;
    surface->left_margin = 0;
    surface->right_margin = width - 1;
    surface->scrollback_view = 0;
    terminal_reset_tabs(surface);
    session->terminal_wrap_pending = 0;
    session->terminal_cluster_active = 0;
    surface->damage_valid = 1;
    surface->damage_x = 0;
    surface->damage_y = 0;
    surface->damage_width = width;
    surface->damage_height = height;
    ++surface->revision;
    return 1;
}

#endif
