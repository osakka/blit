#ifndef BLIT_POINTER_INPUT_H
#define BLIT_POINTER_INPUT_H

/* The pointer: where it is, whose it is, mouse reports, gamepads.
   Part of blit_server.c (ADR 0248). */

static int mouse_output_index(const BlitRuntime *runtime)
{
    /* With one output the target is unambiguous; otherwise the pointer is
       on the output the server placed it on. */
    if (runtime->output_count == 1)
        return 0;
    if (runtime->pointer_output >= 0 &&
        runtime->pointer_output < runtime->output_count)
        return runtime->pointer_output;
    return -1;
}

/* ADR 0061: where a session's surface is on an output, in that display's
   pixels, its origin and its size; 0 when it is not shown there. The hit
   test's rule, and the confined pointer's (ADR 0225). */
static int session_surface_px(BlitRuntime *runtime, const BlitSession *session,
                              int output_index, BlitRect *rect)
{
    char display_id[128];
    BlitSurface *surface;
    int cell_width = runtime_terminal_cell_width(runtime);
    int cell_height = runtime_terminal_cell_height(runtime);

    if (output_index < 0 || output_index >= runtime->output_count)
        return 0;
    snprintf(display_id, sizeof(display_id), "display-%llu",
             runtime->outputs[output_index].display_id);
    if (session->pane_id[0] != '\0') {
        BlitPane *pane = find_pane_id(runtime, session->pane_id);
        /* A pane can remain in the topology after its session is
           released; it is free layout, not an input sink. */
        if (pane == NULL || strcmp(pane->display_id, display_id) != 0)
            return 0;
    } else if (session->display_id[0] == '\0') {
        /* A session with no display is rendered on the first one. */
        if (output_index != 0)
            return 0;
    } else if (strcmp(session->display_id, display_id) != 0) {
        return 0;
    }
    surface = find_surface_id(runtime, session->id);
    if (surface == NULL || !surface->used)
        return 0;
    surface_origin_px(runtime, surface, session, output_index,
                      cell_width, cell_height, &rect->x, &rect->y);
    rect->w = surface->width * cell_width;
    rect->h = surface->height * cell_height;
    return 1;
}

static BlitSession *mouse_target_px(BlitRuntime *runtime, int output_index,
                                   float pixel_x, float pixel_y,
                                   int *column, int *row, int *px, int *py)
{
    int cell_width;
    int cell_height;
    int pass;

    if (output_index < 0 || output_index >= runtime->output_count)
        return NULL;
    {
        int display_index = display_index_for_output(runtime, output_index);
        if (display_index < 0)
            return NULL;
        pixel_x -= runtime->displays[display_index].bounds.x;
        pixel_y -= runtime->displays[display_index].bounds.y;
    }
    cell_width = runtime_terminal_cell_width(runtime);
    cell_height = runtime_terminal_cell_height(runtime);
    /* Surfaces in a pane are tested first.  A pane-less surface stacks from
       the same corner as pane (0,0), so without this a desktop could shadow
       a pane that is drawn on top of it. */
    for (pass = 0; pass < 2; ++pass) {
        int session_index;
        for (session_index = 0; session_index < BLIT_MAX_SESSIONS;
             ++session_index) {
            BlitSession *session = &runtime->sessions[session_index];
            BlitRect at;
            int paned;
            int origin_x;
            int origin_y;
            int width;
            int height;
            float hit_x = pixel_x, hit_y = pixel_y;
            if (!session->used || session->native_retire_due_us != 0)
                continue;
            paned = session->pane_id[0] != '\0';
            if (paned != (pass == 0))
                continue;
            if (!session_surface_px(runtime, session, output_index, &at))
                continue;
            if (paned) {
                BlitPane *pane = find_pane_id(runtime, session->pane_id);
                /* ADR 0187: under curvature the screen shows the content of
                   the warped point, so a click goes where the user sees it.
                   The same registry warp the shader draws with; the black
                   margin clamps to the edge, like the inset below. */
                if (pixel_x >= pane->pixel_region_x &&
                    pixel_y >= pane->pixel_region_y &&
                    pixel_x < pane->pixel_region_x + pane->pixel_region_width &&
                    pixel_y < pane->pixel_region_y + pane->pixel_region_height) {
                    BlitEffectSet set = pane_effect_set(runtime, pane);
                    double k = blit_effect_curvature_k(&set), sx, sy;
                    if (k > 0 && pane_presentation_unavailable(runtime, pane)[0] == '\0') {
                        double w = pane->pixel_region_width, h = pane->pixel_region_height;
                        blit_effect_warp(k, (pixel_x - pane->pixel_region_x) / w * 2.0 - 1.0,
                                         (pixel_y - pane->pixel_region_y) / h * 2.0 - 1.0,
                                         &sx, &sy);
                        if (sx < -1.0) sx = -1.0;
                        if (sx > 1.0) sx = 1.0;
                        if (sy < -1.0) sy = -1.0;
                        if (sy > 1.0) sy = 1.0;
                        hit_x = (float)(pane->pixel_region_x + (sx + 1.0) * 0.5 * w);
                        hit_y = (float)(pane->pixel_region_y + (sy + 1.0) * 0.5 * h);
                    }
                }
            }
            origin_x = at.x;
            origin_y = at.y;
            width = at.w;
            height = at.h;
            /* The inset belongs to the surface it surrounds: a click in it
               reports the nearest edge cell rather than being discarded. */
            if (hit_x < origin_x - BLIT_SURFACE_INSET_PX ||
                hit_y < origin_y - BLIT_SURFACE_INSET_PX ||
                hit_x >= origin_x + width + BLIT_SURFACE_INSET_PX ||
                hit_y >= origin_y + height + BLIT_SURFACE_INSET_PX)
                continue;
            *column = (int)((hit_x - origin_x) / (float)cell_width) + 1;
            *row = (int)((hit_y - origin_y) / (float)cell_height) + 1;
            if (*column < 1) *column = 1;
            if (*row < 1) *row = 1;
            if (*column > width / cell_width) *column = width / cell_width;
            if (*row > height / cell_height) *row = height / cell_height;
            if (px != NULL && py != NULL) {
                /* One-based like a cell, and clamped to the surface the
                   same way, so the inset reports the nearest edge pixel. */
                *px = (int)(hit_x - origin_x) + 1;
                *py = (int)(hit_y - origin_y) + 1;
                if (*px < 1) *px = 1;
                if (*py < 1) *py = 1;
                if (*px > width) *px = width;
                if (*py > height) *py = height;
            }
            return session;
        }
    }
    return NULL;
}


/* OSC 22 (#138). The pointer takes the shape asked for by the program under
   it, and only there: another surface, or no surface, shows the display's
   own. An exited program's request is not honoured even if its last bytes
   are still being drained. Palette, size and shadow stay the API's. */
/* ADR 0234: the art at the shake's largest size for `config`'s shape,
   palette and shadow, built when it is not: once, here or in a quiet moment
   (pointer_shake_tick). 0 when it cannot be had. */
static int pointer_shake_master(BlitRuntime *runtime, const BlitPointerConfig *config)
{
    BlitPointerConfig want = *config;
    want.size = runtime->shake_config.max_px;
    if (want.size > BLIT_POINTER_MAX - 8) want.size = BLIT_POINTER_MAX - 8;
    if (want.size <= runtime->pointer_art.config.size) return 0;
    if (runtime->shake_master && !memcmp(&runtime->shake_master->config, &want, sizeof(want)))
        return 1;
    if (runtime->shake_master == NULL &&
        (runtime->shake_master = calloc(1, sizeof(*runtime->shake_master))) == NULL)
        return 0;
    blit_pointer_build(runtime->shake_master, want);
    return runtime->shake_master->revision != 0 &&
        !memcmp(&runtime->shake_master->config, &want, sizeof(want));
}

static void update_pointer_shape(BlitRuntime *runtime)
{
    BlitPointerConfig config = runtime->pointer_art.config;
    int shape = BLIT_POINTER_SHAPE_DEFAULT;
    int hidden;

    if (!runtime->pointer_art.revision)
        return;
    if (runtime->pointer_valid && runtime->pointer_output >= 0) {
        int column, row;
        BlitSession *session = mouse_target_px(runtime,
            runtime->pointer_output, runtime->pointer_x, runtime->pointer_y,
            &column, &row, NULL, NULL);
        if (session != NULL && session->terminal_pointer_depth > 0 &&
            !session->child_exited && session->pty_fd >= 0) {
            shape = blit_pointer_name_shape(session->terminal_pointer_stack[
                session->terminal_pointer_depth - 1]);
            if (shape == -1)
                shape = BLIT_POINTER_SHAPE_DEFAULT;
        }
    }
    /* A locked pointer is hidden wherever it is (ADR 0198), unless a route
       confines it to its picture, where it stays shown (ADR 0225). */
    if (pointer_lock_session(runtime) != NULL && !frame_input_confined(runtime, NULL))
        shape = BLIT_POINTER_SHAPE_HIDDEN;
    hidden = shape == BLIT_POINTER_SHAPE_HIDDEN;
    if (shape >= 0)
        config.shape = shape;
    /* ADR 0234: a shaken pointer is drawn bigger, resampled from the art
       built once at its largest. */
    {
        int size = hidden ? config.size : blit_shake_size(&runtime->shake, config.size);
        if (size > config.size && pointer_shake_master(runtime, &config))
            config.size = size;
    }
    if (!runtime->pointer_shown_art.revision ||
        memcmp(&config, &runtime->pointer_shown_art.config, sizeof(config))) {
        if (config.size > runtime->pointer_art.config.size)
            blit_pointer_resample(&runtime->pointer_shown_art, runtime->shake_master, config.size);
        else
            blit_pointer_build(&runtime->pointer_shown_art, config);
    } else if (hidden == runtime->pointer_hidden) {
        return;
    }
    runtime->pointer_hidden = hidden;
    /* The art drawn: the shown art, or the busy pointer at the phase now,
       stepped from here by pointer_spin_tick (ADR 0235). */
    runtime->pointer_spin_phase = -1;
    pointer_art_present(runtime);
    pointer_spin_tick(runtime, monotonic_us());
    mark_pointer_dirty_outputs(runtime, runtime->pointer_output,
                               runtime->pointer_output);
    runtime->render_pending = 1;
}

static BlitSession *mouse_target(BlitRuntime *runtime, int output_index,
                                float pixel_x, float pixel_y,
                                int *column, int *row)
{
    return mouse_target_px(runtime, output_index, pixel_x, pixel_y,
                           column, row, NULL, NULL);
}

static int write_input_bytes(BlitSession *session, const char *bytes,
                             size_t length, unsigned long long *dropped);

static int active_mouse_button(const BlitRuntime *runtime);
static int mouse_modifier_bits(const BlitRuntime *runtime);

/* The session holding the pointer, if any. Only a focused session can hold
   it, so there is at most one. */
static BlitSession *pointer_lock_session(BlitRuntime *runtime)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used && runtime->sessions[i].terminal_pointer_lock)
            return &runtime->sessions[i];
    return NULL;
}

/* A report to the locked program. */
static void pointer_lock_write(BlitRuntime *runtime, BlitSession *session,
                               const char *report)
{
    if (write_input_bytes(session, report, strlen(report),
                          &runtime->diagnostic_input_reports_dropped))
        ++runtime->diagnostic_pointer_lock_reports;
}

/* Bytes sent to the program and not yet read by it: what waits in its
   terminal's input, seen from the terminal side. A write to the PTY would
   only fail once tens of kilobytes had queued, about a minute of motion, so
   that is no test of a stuck program; this is. -1 when it can't be told. */
static int pty_unread_input(const BlitSession *session)
{
    char name[64];
    int fd, unread = -1;

    if (session->pty_fd < 0 || ptsname_r(session->pty_fd, name, sizeof(name)) != 0)
        return -1;
    fd = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (ioctl(fd, FIONREAD, &unread) != 0)
        unread = -1;
    close(fd);
    return unread;
}

/* The desktop a session is a view of, or NULL: the login desktop's own
   session and every primary or join of one name are views of it, as the
   frame barrier counts them. */
static const char *pointer_lock_desktop(const BlitSession *session, uint64_t now)
{
    if (native_login_ready(session, now))
        return "desktop";
    if ((session->hibr_desktop_primary || session->hibr_desktop_join) &&
        session->hibr_desktop_session[0] != '\0')
        return session->hibr_desktop_session;
    return NULL;
}

/* A desktop's views are one program to the person at it, so `?7701l` on any
   of them gives back a lock another of them holds. The give-back otherwise
   reached only the view that sent it, and a lock held by a different view
   (the one the game's window was on) stayed on with nothing left to end it:
   the pointer is still while locked, so focus cannot move away either. */
static void pointer_lock_givebacks(BlitRuntime *runtime, uint64_t now)
{
    BlitSession *holder = pointer_lock_session(runtime);
    const char *held = holder != NULL ? pointer_lock_desktop(holder, now) : NULL;
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        const char *desktop;
        if (!session->used || !session->terminal_pointer_lock_giveback)
            continue;
        session->terminal_pointer_lock_giveback = 0;
        if (holder == NULL || holder == session || held == NULL)
            continue;
        desktop = pointer_lock_desktop(session, now);
        if (desktop == NULL || strcmp(desktop, held) != 0)
            continue;
        diagnostic_trace(runtime, "pointer_lock_released", "reason=desktop_view");
        terminal_drop_pointer_lock(holder, "desktop-view");
        holder = NULL;
    }
}

/* Every engage and release, once each, to the journal and the trace, and
   counted by reason. */
static void pointer_lock_log(BlitRuntime *runtime)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        char detail[160];
        const char *reason;
        if (!session->used)
            continue;
        if (session->terminal_pointer_lock && !session->terminal_pointer_lock_logged) {
            session->terminal_pointer_lock_logged = 1;
            ++runtime->diagnostic_pointer_lock_engages;
            snprintf(detail, sizeof(detail), "session=%llu display=%s",
                     session->id, session->display_id);
            diagnostic_trace(runtime, "pointer_lock_engaged", detail);
            fprintf(stderr, "blit: pointer lock engaged: %s\n", detail);
        } else if (!session->terminal_pointer_lock && session->terminal_pointer_lock_logged) {
            session->terminal_pointer_lock_logged = 0;
            reason = session->terminal_pointer_lock_reason != NULL ?
                session->terminal_pointer_lock_reason : "program";
            session->terminal_pointer_lock_reason = NULL;
            if (strcmp(reason, "program") == 0)
                ++runtime->diagnostic_pointer_lock_released_program;
            else if (strcmp(reason, "desktop-view") == 0)
                ++runtime->diagnostic_pointer_lock_released_desktop_view;
            else if (strcmp(reason, "focus") == 0)
                ++runtime->diagnostic_pointer_lock_released_focus;
            else if (strcmp(reason, "stall") == 0)
                ++runtime->diagnostic_pointer_lock_released_stall;
            else if (strcmp(reason, "reset") == 0)
                ++runtime->diagnostic_pointer_lock_released_reset;
            else
                ++runtime->diagnostic_pointer_lock_released_exit;
            snprintf(detail, sizeof(detail), "session=%llu display=%s reason=%s",
                     session->id, session->display_id, reason);
            if (strcmp(reason, "program") == 0)
                diagnostic_trace(runtime, "pointer_lock_released", detail);
            fprintf(stderr, "blit: pointer lock released: %s\n", detail);
        }
    }
}

/* Each pass: the Kitty deletes and image frees the parser noted, to the
   trace, in the order they happened. */
static void service_graphics_trace(BlitRuntime *runtime)
{
    int i, n;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        if (!session->used)
            continue;
        for (n = 0; n < session->graphics_trace_pending_count; ++n) {
            char *note = session->graphics_trace_pending[n];
            char *space = strchr(note, ' ');
            if (space == NULL)
                continue;
            *space = '\0';
            diagnostic_trace(runtime, note, space + 1);
        }
        session->graphics_trace_pending_count = 0;
        if (session->graphics_trace_dropped > 0) {
            char detail[96];
            snprintf(detail, sizeof(detail), "session=session-%llu dropped=%lu",
                     session->id, session->graphics_trace_dropped);
            diagnostic_trace(runtime, "graphics_trace_dropped", detail);
            session->graphics_trace_dropped = 0;
        }
    }
}

/* Each pass: a lock whose session has lost focus, exited or closed is given
   back, and a notice the program could not take before is tried again. A
   few times a second, the holder is checked for reading: input left unread
   for two seconds means the program is stuck, and a stuck program must not
   keep the pointer. A program reading normally empties its input within
   milliseconds of a report. */
static void service_pointer_lock(BlitRuntime *runtime)
{
    static const char notice[] = "\033[?7701;2$y";
    BlitSession *holder = pointer_lock_session(runtime);
    uint64_t now = monotonic_us();
    int i;

    if (holder == NULL)
        runtime->pointer_lock_stalled_us = 0;
    else if (now - runtime->pointer_lock_checked_us >= 250000ULL) {
        runtime->pointer_lock_checked_us = now;
        if (pty_unread_input(holder) <= 0)
            runtime->pointer_lock_stalled_us = 0;
        else if (runtime->pointer_lock_stalled_us == 0)
            runtime->pointer_lock_stalled_us = now;
        else if (now - runtime->pointer_lock_stalled_us >= 2000000ULL) {
            diagnostic_trace(runtime, "pointer_lock_released",
                             "reason=program_not_reading");
            terminal_drop_pointer_lock(holder, "stall");
            ++runtime->diagnostic_pointer_lock_releases;
            runtime->pointer_lock_stalled_us = 0;
        }
    }

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        if (!session->used)
            continue;
        if (session->terminal_pointer_lock &&
            (!session->focused || session->child_exited || session->pty_fd < 0)) {
            diagnostic_trace(runtime, "pointer_lock_released",
                             !session->focused ? "reason=focus_moved" : "reason=program_ended");
            terminal_drop_pointer_lock(session, !session->focused ? "focus" : "exit");
            ++runtime->diagnostic_pointer_lock_releases;
        }
        if (session->terminal_pointer_lock_notice && session->pty_fd >= 0 &&
            !session->child_exited &&
            write(session->pty_fd, notice, sizeof(notice) - 1) ==
                (ssize_t)(sizeof(notice) - 1))
            session->terminal_pointer_lock_notice = 0;
    }
    pointer_lock_givebacks(runtime, now);
    pointer_lock_log(runtime);
}

/* Writes the motion report held back by the frame limit, if any. */
static void flush_mouse_motion(BlitRuntime *runtime)
{
    BlitSession *session;

    if (!runtime->motion_pending)
        return;
    runtime->motion_pending = 0;
    if ((session = pointer_lock_session(runtime)) != NULL) {
        char report[64];
        if (runtime->pointer_lock_dx == 0 && runtime->pointer_lock_dy == 0)
            return;
        snprintf(report, sizeof(report), "\033[<%d;%d;%dM",
                 active_mouse_button(runtime) + mouse_modifier_bits(runtime) + 32,
                 runtime->pointer_lock_dx, runtime->pointer_lock_dy);
        /* ADR 0225: the same raw sum, as relative motion, to a live route;
           a confined one is sent the pointer's position instead. */
        if (frame_input_routes && !frame_input_confined(runtime, NULL))
            frame_input_relative(runtime, runtime->pointer_lock_dx, runtime->pointer_lock_dy);
        runtime->pointer_lock_dx = 0;
        runtime->pointer_lock_dy = 0;
        runtime->motion_sent_us = monotonic_us();
        pointer_lock_write(runtime, session, report);
        return;
    }
    runtime->pointer_lock_dx = 0;
    runtime->pointer_lock_dy = 0;
    session = find_session_id(runtime, runtime->motion_pending_session);
    if (session == NULL || session->pty_fd < 0)
        return;
    runtime->motion_sent_us = monotonic_us();
    write_input_bytes(session, runtime->motion_pending_report,
                      strlen(runtime->motion_pending_report),
                      &runtime->diagnostic_input_reports_dropped);
}

/* How long the loop may sleep before a held motion report is due. */
static int mouse_motion_wait_ms(const BlitRuntime *runtime, uint64_t now)
{
    uint64_t due;

    if (!runtime->motion_pending)
        return -1;
    due = runtime->motion_sent_us + BLIT_MOTION_PIXEL_US;
    return now >= due ? 0 : (int)((due - now + 999ULL) / 1000ULL);
}

static const char *pointer_routing_name(const BlitSession *target,
                                        const BlitSession *routed)
{
    if (routed != NULL)
        return "explicit";
    if (target == NULL)
        return "unmatched";
    if (target->pane_id[0] == '\0')
        return "display-fallback";
    return "pane-hit-test";
}

static int active_mouse_button(const BlitRuntime *runtime)
{
    if (runtime->mouse_buttons & 1U) return 0;
    if (runtime->mouse_buttons & 2U) return 1;
    if (runtime->mouse_buttons & 4U) return 2;
    return 3;
}

/* The modifiers a mouse report carries, OR'd across every present keyboard.
 *
 * Per-device state is right for a key, because a key belongs to the keyboard
 * that produced it. It is wrong for a click: there is one cursor
 * (ADR 0064 stage 3), so a shift-click means "shift held anywhere", the same
 * way it meant that when the state was global. */
static int mouse_modifier_bits(const BlitRuntime *runtime)
{
    int modifiers = 0;
    int shift = 0;
    int alt = 0;
    int ctrl = 0;
    int i;

    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i) {
        const BlitInputDevice *device = &runtime->input_devices[i];
        if (!device->used || !device->present)
            continue;
        shift |= device->shift;
        alt |= device->alt;
        ctrl |= device->ctrl;
    }
    if (shift) modifiers |= 4;
    if (alt) modifiers |= 8;
    if (ctrl) modifiers |= 16;
    return modifiers;
}

static void terminal_scrollback_wheel(BlitRuntime *runtime,
                                      BlitSession *session, int button)
{
    BlitSurface *surface;
    int view;
    char event[512];

    if (runtime == NULL || session == NULL || session->terminal_alternate ||
        (button != 64 && button != 65))
        return;
    surface = find_surface_id(runtime, session->id);
    if (surface == NULL || surface->scrollback_count == 0)
        return;
    view = surface->scrollback_view;
    view += button == 64 ? 3 : -3;
    if (view < 0) view = 0;
    if (view > surface->scrollback_count)
        view = surface->scrollback_count;
    terminal_scrollback_show_offset(surface, view);
    ++surface->revision;
    surface_delta_json(surface, event, sizeof(event));
    broadcast_stream(runtime, event, BLIT_STREAM_SURFACES);
    runtime->render_pending = 1;
}

/* A session PTY master is nonblocking so the gateway loop cannot be held by a
   terminal that has stopped reading. Every physical-input writer therefore has
   to cope with the write being refused: a partial write is worse than none,
   because half an escape sequence parses as something else, so a short write
   counts as a drop rather than being resumed. The counter is the contract --
   the bytes are not queued -- so a client can tell input was lost instead of
   wondering why a keystroke did nothing. */
static int write_input_bytes(BlitSession *session, const char *bytes,
                             size_t length, unsigned long long *dropped)
{
    ssize_t written;

    if (session == NULL || session->pty_fd < 0 || length == 0 || session->native_retire_due_us != 0)
        return 0;
    written = write(session->pty_fd, bytes, length);
    if (written == (ssize_t)length)
        return 1;
    if (dropped != NULL)
        ++*dropped;
    return 0;
}

static void send_focus_report(BlitRuntime *runtime, BlitSession *session,
                              int focused)
{
    const char *report;
    if (session == NULL || session->pty_fd < 0 ||
        !session->terminal_focus_reporting)
        return;
    report = focused ? "\033[I" : "\033[O";
    write_input_bytes(session, report, strlen(report),
                      &runtime->diagnostic_input_reports_dropped);
}

static void focus_session(BlitRuntime *runtime, BlitSession *target)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        if (runtime->sessions[i].used &&
            runtime->sessions[i].focused !=
            (target != NULL && &runtime->sessions[i] == target))
            send_focus_report(runtime, &runtime->sessions[i],
                              target != NULL && &runtime->sessions[i] == target);
        if (runtime->sessions[i].used)
            runtime->sessions[i].focused =
                target != NULL && &runtime->sessions[i] == target;
    }
}

static void send_mouse_report(BlitRuntime *runtime,
                              float pixel_x, float pixel_y, int button,
                              int release)
{
    char report[64];
    int output_index = mouse_output_index(runtime);
    int column = 0;
    int row = 0;
    int px = 0;
    int py = 0;
    BlitSession *session = mouse_target_px(runtime, output_index, pixel_x,
                                           pixel_y, &column, &row, &px, &py);
    BlitSession *routed = input_route_target(runtime, "evdev-pointer");
    int code;

    if (routed != NULL) {
        session = routed;
        if (column == 0) column = 1;
        if (row == 0) row = 1;
        if (px == 0) px = 1;
        if (py == 0) py = 1;
    }
    session = session;
    flush_mouse_motion(runtime);
    /* Hibr #540: a further button (8..11) is xterm's 128..131, and goes to a
       terminal only when its desktop keeps that chord (INPUT keep): a reader
       that knows nothing of them would take 128 for a left click. */
    if (button >= BLIT_POINTER_BUTTON_X8 && button <= BLIT_POINTER_BUTTON_X11) {
        if (session == NULL ||
            !frame_input_kept(session, (unsigned short)frame_input_button_code(button),
                              frame_pointer_keep_mods(runtime)))
            return;
        button = 120 + button;
    }
    /* ADR 0198: while locked, buttons and the wheel go to the holder, in
       the lock's form; the deltas were just flushed, so these carry none. */
    {
        BlitSession *locked = pointer_lock_session(runtime);
        if (locked != NULL) {
            snprintf(report, sizeof(report), "\033[<%d;0;0%c",
                     button + mouse_modifier_bits(runtime), release ? 'm' : 'M');
            pointer_lock_write(runtime, locked, report);
            return;
        }
    }
    if (session != NULL && !release && button == 0)
        focus_session(runtime, session);
    if (session == NULL || session->pty_fd < 0)
        return;
    if (session->terminal_mouse_mode == 0) {
        /* ADR 0057: scrollback holds PTY history, which an owned surface's
           content never passed through, so showing it replaces the owner's
           screen with something that was never the desktop. The owner
           receives pointer events over the input stream instead. */
        if (session_surface_is_owner_authored(session))
            return;
        if (!release && (button == 64 || button == 65))
            terminal_scrollback_wheel(runtime, session, button);
        else
            terminal_scrollback_show_live(find_surface_id(runtime, session->id));
        return;
    }
    code = button + mouse_modifier_bits(runtime);
    if (session->terminal_mouse_mode == 9) {
        if (release || button >= 128) return;
        code = button;
    }
    if (session->terminal_mouse_pixels) {
        snprintf(report, sizeof(report), "\033[<%d;%d;%d%c", code, px, py,
                 release ? 'm' : 'M');
    } else if (session->terminal_mouse_sgr) {
        /* SGR mouse reports use button numbers 0..2 for press/release,
           32+button for motion, and 64+button for wheels.  The legacy
           encoding adds its protocol offset in the byte below; neither
           format uses the current button bitmask as a modifier. */
        snprintf(report, sizeof(report), "\033[<%d;%d;%d%c", code, column,
                 row, release ? 'm' : 'M');
    } else {
        /* xterm ctlseqs: the button byte is 32 + Cb for *every* button,
           including the wheel, whose Cb values 64..67 therefore go on the
           wire as 96..99.  Skipping the offset for the wheel sent 64 and 65,
           which a reader decodes as button 0 with no flags -- a left click or
           nothing at all.  Release is Cb 3.
           The coordinate bytes are 32 + position, so this encoding cannot
           address past 223; clamp rather than wrap a far-right column into
           the control range. */
        int legacy_column = column > 223 ? 223 : column;
        int legacy_row = row > 223 ? 223 : row;
        if (release && button < 64)
            code = 3 + mouse_modifier_bits(runtime);
        code += 32;
        snprintf(report, sizeof(report), "\033[M%c%c%c", code,
                 legacy_column + 32, legacy_row + 32);
    }
    write_input_bytes(session, report, strlen(report),
                      &runtime->diagnostic_input_reports_dropped);
}

static void send_mouse_motion_report(BlitRuntime *runtime,
                                     float pixel_x, float pixel_y)
{
    int output_index = mouse_output_index(runtime);
    int column = 0;
    int row = 0;
    int px = 0;
    int py = 0;
    BlitSession *session = mouse_target_px(runtime, output_index, pixel_x,
                                           pixel_y, &column, &row, &px, &py);
    BlitSession *routed = input_route_target(runtime, "evdev-pointer");
    int button = active_mouse_button(runtime);
    char report[64];

    if (routed != NULL) {
        session = routed;
        if (column == 0) column = 1;
        if (row == 0) row = 1;
        if (px == 0) px = 1;
        if (py == 0) py = 1;
    }
    session = session;
    if (session == NULL || session->pty_fd < 0)
        return;
    if (session->terminal_mouse_mode != 1002 &&
        session->terminal_mouse_mode != 1003)
        return;
    /* DEC 1002 is button-event tracking: motion is reported only while a
       button is down.  Reporting it unconditionally turned every hover into a
       drag for an application that asked for drags. DEC 1003 is any-event
       tracking and does report a bare hover. */
    if (session->terminal_mouse_mode == 1002 && runtime->mouse_buttons == 0)
        return;
    if (session->terminal_mouse_pixels) {
        /* Pixels move on every sample, so the cell test below never holds
           one back; the frame limit does instead, keeping only the newest. */
        if (runtime->motion_report_session == session->id &&
            runtime->motion_report_column == px &&
            runtime->motion_report_row == py)
            return;
        runtime->motion_report_session = session->id;
        runtime->motion_report_column = px;
        runtime->motion_report_row = py;
        snprintf(runtime->motion_pending_report,
                 sizeof(runtime->motion_pending_report), "\033[<%d;%d;%dM",
                 button + mouse_modifier_bits(runtime) + 32, px, py);
        runtime->motion_pending_session = session->id;
        runtime->motion_pending = 1;
        if (monotonic_us() >= runtime->motion_sent_us + BLIT_MOTION_PIXEL_US)
            flush_mouse_motion(runtime);
        return;
    }
    /* A terminal reports motion when the *cell* changes.  The pointer is
       sampled per evdev SYN_REPORT, so a mouse crossing one eight-pixel cell
       otherwise emits a dozen identical reports. */
    if (runtime->motion_report_session == session->id &&
        runtime->motion_report_column == column &&
        runtime->motion_report_row == row)
        return;
    runtime->motion_report_session = session->id;
    runtime->motion_report_column = column;
    runtime->motion_report_row = row;
    button += mouse_modifier_bits(runtime);
    if (session->terminal_mouse_sgr)
        snprintf(report, sizeof(report), "\033[<%d;%d;%dM", button + 32,
                 column, row);
    else
        /* 32 for motion plus the encoding's own 32 offset, and the same
           223-column ceiling as a button report. */
        snprintf(report, sizeof(report), "\033[M%c%c%c", button + 64,
                 (column > 223 ? 223 : column) + 32,
                 (row > 223 ? 223 : row) + 32);
    write_input_bytes(session, report, strlen(report),
                      &runtime->diagnostic_input_reports_dropped);
}

/* A move that is not a hand on a mouse: a warp, a zoom, an absolute
   position from the API. */
static void update_pointer_position(BlitRuntime *runtime,
                                    const char *device_id)
{
    update_pointer_position_by(runtime, device_id, 0);
}

/* by_hand: relative motion from a mouse, a physical one's or one injected
   through a device, which is what a shake is made of (ADR 0234). */
static void update_pointer_position_by(BlitRuntime *runtime, const char *device_id,
                                       int by_hand)
{
    float old_x;
    float old_y;
    int old_output;
    int old_valid;
    int changed;
    BlitRect box;
    int confined = 0;
    if (runtime->output_count <= 0)
        return;
    /* ADR 0198: a locked pointer does not move. What moved is the raw count
       already summed for the program; the visible pointer's own motion is
       undone, and nothing else hears of it. ADR 0225: unless a route
       confines it, when it moves as an unlocked pointer does, kept inside
       the picture, and only that route hears of it, as a position. */
    if (pointer_lock_session(runtime) != NULL && runtime->pointer_valid) {
        if (runtime->pointer_lock_dx != 0 || runtime->pointer_lock_dy != 0) {
            runtime->motion_pending = 1;
            if (monotonic_us() >= runtime->motion_sent_us + BLIT_MOTION_PIXEL_US)
                flush_mouse_motion(runtime);
        }
        confined = frame_input_confined(runtime, &box);
        if (!confined) {
            runtime->evdev_mouse_x = runtime->pointer_x;
            runtime->evdev_mouse_y = runtime->pointer_y;
            return;
        }
        if (runtime->evdev_mouse_x < box.x) runtime->evdev_mouse_x = (float)box.x;
        if (runtime->evdev_mouse_y < box.y) runtime->evdev_mouse_y = (float)box.y;
        if (runtime->evdev_mouse_x > box.x + box.w - 1)
            runtime->evdev_mouse_x = (float)(box.x + box.w - 1);
        if (runtime->evdev_mouse_y > box.y + box.h - 1)
            runtime->evdev_mouse_y = (float)(box.y + box.h - 1);
    } else {
        runtime->pointer_lock_dx = 0;
        runtime->pointer_lock_dy = 0;
    }
    old_x = runtime->pointer_x;
    old_y = runtime->pointer_y;
    old_output = runtime->pointer_output;
    old_valid = runtime->pointer_valid;
    if (runtime->evdev_mouse_x < 0) runtime->evdev_mouse_x = 0;
    if (runtime->evdev_mouse_y < 0) runtime->evdev_mouse_y = 0;
    {
        int min_x = runtime->displays[0].bounds.x;
        int min_y = runtime->displays[0].bounds.y;
        int max_x = min_x + runtime->displays[0].bounds.w;
        int max_y = min_y + runtime->displays[0].bounds.h;
        int display_index;
        for (display_index = 1; display_index < runtime->display_count;
             ++display_index) {
            const BlitRect *bounds = &runtime->displays[display_index].bounds;
            if (bounds->x < min_x) min_x = bounds->x;
            if (bounds->y < min_y) min_y = bounds->y;
            if (bounds->x + bounds->w > max_x) max_x = bounds->x + bounds->w;
            if (bounds->y + bounds->h > max_y) max_y = bounds->y + bounds->h;
        }
        if (runtime->evdev_mouse_x < min_x)
            runtime->evdev_mouse_x = (float)min_x;
        if (runtime->evdev_mouse_y < min_y)
            runtime->evdev_mouse_y = (float)min_y;
        if (runtime->evdev_mouse_x >= max_x)
            runtime->evdev_mouse_x = (float)(max_x - 1);
        if (runtime->evdev_mouse_y >= max_y)
            runtime->evdev_mouse_y = (float)(max_y - 1);
    }
    runtime->previous_pointer_x = runtime->pointer_x;
    runtime->previous_pointer_y = runtime->pointer_y;
    runtime->previous_pointer_output = runtime->pointer_output;
    runtime->pointer_valid = 1;
    runtime->pointer_output = output_index_for_display_index(runtime,
        display_index_at(runtime, runtime->evdev_mouse_x,
                         runtime->evdev_mouse_y));
    runtime->pointer_x = runtime->evdev_mouse_x;
    runtime->pointer_y = runtime->evdev_mouse_y;
    changed = !old_valid || old_x != runtime->pointer_x ||
        old_y != runtime->pointer_y || old_output != runtime->pointer_output;
    if (!changed)
        return;
    /* ADR 0234: only a hand on the mouse shakes: a warp (the API, a zoom),
       a button held (a drag, a slider), a locked or hidden pointer forget
       the shake instead. */
    if (by_hand && !confined && !runtime->pointer_hidden &&
        pointer_lock_session(runtime) == NULL && runtime->mouse_buttons == 0)
        blit_shake_motion(&runtime->shake, runtime->pointer_x, runtime->pointer_y, monotonic_us(),
                          &runtime->shake_config, runtime->pointer_art.config.size);
    else
        blit_shake_reset(&runtime->shake);
    ++runtime->diagnostic_pointer_position_changes;
    mark_pointer_dirty_outputs(runtime, runtime->previous_pointer_output,
                               runtime->pointer_output);
    runtime->render_pending = 1;
    /* ADR 0225: over a routed picture, its position to the compositor. */
    if (frame_input_routes)
        frame_input_pointer(runtime);
    /* Confined, the holder is sent its raw counts as before, and nothing
       else hears of the motion: a pixel report would read as a delta. */
    if (confined)
        return;
    {
        char input_event[512];
        int target_col = 0;
        int target_row = 0;
        BlitSession *routed = input_route_target(runtime, "evdev-pointer");
        BlitSession *target = mouse_target(runtime, runtime->pointer_output,
            runtime->pointer_x, runtime->pointer_y, &target_col, &target_row);
        BlitSession *input_target;
        if (routed != NULL) target = routed;
        input_target = target;
        {
            char detail[256];
            snprintf(detail, sizeof(detail),
                     "x=%.1f y=%.1f output=%d column=%d row=%d device=%s target_session=%llu input_session=%llu routing=%s",
                     runtime->pointer_x, runtime->pointer_y,
                     runtime->pointer_output,
                     target_col, target_row,
                     device_id != NULL ? device_id : "evdev-pointer",
                     target != NULL ? target->id : 0ULL,
                     input_target != NULL ? input_target->id : 0ULL,
                     pointer_routing_name(target, routed));
            diagnostic_trace(runtime, "pointer_motion", detail);
        }
        snprintf(input_event, sizeof(input_event),
                 "{\"type\":\"input\",\"session_id\":\"session-%llu\","
                 "\"device_id\":\"%s\",\"event\":{"
                 "\"kind\":\"pointer_motion\",\"time_us\":%llu,\"x\":%.1f,"
                 "\"y\":%.1f,\"output\":%d,\"column\":%d,\"row\":%d,"
                 "\"shift\":%s,\"ctrl\":%s,\"alt\":%s}}",
                 input_target != NULL ? input_target->id : 0ULL,
                 device_id != NULL ? device_id : "evdev-pointer",
                 (unsigned long long)monotonic_us(),
                 runtime->pointer_x, runtime->pointer_y,
                 runtime->pointer_output, target_col, target_row,
                 (mouse_modifier_bits(runtime) & 4) ? "true" : "false",
                 (mouse_modifier_bits(runtime) & 16) ? "true" : "false",
                 (mouse_modifier_bits(runtime) & 8) ? "true" : "false");
        broadcast_stream(runtime, input_event, BLIT_STREAM_INPUT);
    }
    /* Raw evdev is authoritative: the software cursor is composed from the
       global evdev coordinates. */
    send_mouse_motion_report(runtime, runtime->evdev_mouse_x,
                             runtime->evdev_mouse_y);
}

static void update_evdev_pointer(BlitRuntime *runtime)
{
    if (runtime->evdev_mouse_count <= 0)
        return;
    update_pointer_position_by(runtime, "evdev-pointer", 1);
}

static void broadcast_evdev_pointer(BlitRuntime *runtime, const char *kind,
                                    int button, int pressed, int delta,
                                    const char *device_id)
{
    char input_event[512];
    int column = 0;
    int row = 0;
    int modifiers = mouse_modifier_bits(runtime);
    BlitSession *routed = input_route_target(runtime, "evdev-pointer");
    BlitSession *target = mouse_target(runtime, runtime->pointer_output,
        runtime->pointer_x, runtime->pointer_y, &column, &row);
    BlitSession *input_target;
    if (routed != NULL)
        target = routed;
    input_target = target;
    if (strcmp(kind, "pointer_wheel") == 0) {
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "delta=%d x=%.1f y=%.1f target_session=%llu input_session=%llu routing=%s",
                 delta, runtime->pointer_x, runtime->pointer_y,
                 target != NULL ? target->id : 0ULL,
                 input_target != NULL ? input_target->id : 0ULL,
                 pointer_routing_name(target, routed));
        diagnostic_trace(runtime, "pointer_wheel", detail);
        snprintf(input_event, sizeof(input_event),
                 "{\"type\":\"input\",\"session_id\":\"session-%llu\","
                 "\"device_id\":\"%s\",\"event\":{"
                 "\"kind\":\"pointer_wheel\",\"time_us\":%llu,\"delta\":%d,"
                 "\"x\":%.1f,\"y\":%.1f,\"output\":%d,"
                 "\"shift\":%s,\"ctrl\":%s,\"alt\":%s}}",
                 input_target != NULL ? input_target->id : 0ULL,
                 device_id != NULL ? device_id : "evdev-pointer",
                 (unsigned long long)monotonic_us(), delta,
                 runtime->pointer_x, runtime->pointer_y,
                 runtime->pointer_output,
                 (modifiers & 4) ? "true" : "false",
                 (modifiers & 16) ? "true" : "false",
                 (modifiers & 8) ? "true" : "false");
    } else {
        snprintf(input_event, sizeof(input_event),
                 "{\"type\":\"input\",\"session_id\":\"session-%llu\","
                 "\"device_id\":\"%s\",\"event\":{"
                 "\"kind\":\"pointer_button\",\"time_us\":%llu,\"button\":%d,"
                 "\"pressed\":%s,\"x\":%.1f,\"y\":%.1f,"
                 "\"output\":%d,\"column\":%d,\"row\":%d,"
                 "\"shift\":%s,\"ctrl\":%s,\"alt\":%s}}",
                 input_target != NULL ? input_target->id : 0ULL,
                 device_id != NULL ? device_id : "evdev-pointer",
                 (unsigned long long)monotonic_us(), button,
                 pressed ? "true" : "false", runtime->pointer_x,
                 runtime->pointer_y, runtime->pointer_output, column, row,
                 (modifiers & 4) ? "true" : "false",
                 (modifiers & 16) ? "true" : "false",
                 (modifiers & 8) ? "true" : "false");
    }
    broadcast_stream(runtime, input_event, BLIT_STREAM_INPUT);
}

static void dispatch_pointer_button_raw(BlitRuntime *runtime, int button,
                                        int pressed, const char *device_id)
{
    char detail[256];
    int column = 0;
    int row = 0;
    BlitSession *target = mouse_target(runtime, runtime->pointer_output,
                                       runtime->pointer_x, runtime->pointer_y,
                                       &column, &row);
    BlitSession *routed = input_route_target(runtime, "evdev-pointer");
    BlitSession *input_target;
    if (routed != NULL)
        target = routed;
    input_target = target;
    if (!pointer_button_valid(button))
        return;
    if (frame_input_routes)
        frame_input_button(runtime, button, pressed);
    snprintf(detail, sizeof(detail),
             "button=%d pressed=%d device=%s x=%.1f y=%.1f "
             "column=%d row=%d target_session=%llu input_session=%llu routing=%s",
             button, pressed, device_id != NULL ? device_id : "unknown",
             runtime->pointer_x, runtime->pointer_y,
             column, row,
             target != NULL ? target->id : 0ULL,
             input_target != NULL ? input_target->id : 0ULL,
             pointer_routing_name(target, routed));
    diagnostic_trace(runtime, "pointer_button", detail);
    if (pressed)
        runtime->mouse_buttons |= 1U << button;
    broadcast_evdev_pointer(runtime, "pointer_button", button, pressed, 0,
                             device_id);
    send_mouse_report(runtime, runtime->pointer_x, runtime->pointer_y,
                      button, !pressed);
    if (!pressed)
        runtime->mouse_buttons &= ~(1U << button);
}

static void dispatch_pointer_button_from_device(BlitRuntime *runtime,
                                                BlitInputDevice *device,
                                                int button, int pressed,
                                                const char *device_id)
{
    BlitInputDevice *previous = runtime->input_source;

    runtime->input_source = device;
    dispatch_pointer_button_raw(runtime, button, pressed, device_id);
    runtime->input_source = previous;
}

static void flush_middle_button_pending(BlitRuntime *runtime,
                                        BlitInputDevice *device)
{
    int pending;

    if (runtime == NULL || device == NULL)
        return;
    pending = device->middle_pending_button;
    if (pending < BLIT_POINTER_BUTTON_LEFT ||
        pending > BLIT_POINTER_BUTTON_RIGHT ||
        pending == BLIT_POINTER_BUTTON_MIDDLE)
        return;
    device->middle_pending_button = -1;
    device->middle_pending_deadline_us = 0;
    dispatch_pointer_button_from_device(runtime, device, pending, 1,
                                        "evdev-pointer");
}

static void dispatch_pointer_button(BlitRuntime *runtime, int button,
                                    int pressed, const char *device_id)
{
    BlitInputDevice *device = runtime != NULL ? runtime->input_source : NULL;
    uint64_t now;

    if (runtime == NULL || !pointer_button_valid(button))
        return;
    if (device == NULL || !device->middle_button_emulation_enabled ||
        button == BLIT_POINTER_BUTTON_MIDDLE || button >= BLIT_POINTER_BUTTON_X8) {
        dispatch_pointer_button_raw(runtime, button, pressed, device_id);
        return;
    }

    now = monotonic_us();
    if (pressed) {
        if (device->middle_emulated_down) {
            /* A new physical press while the emulated button is held is a
               real button event; the chord that produced middle has already
               consumed its two constituent presses. */
            dispatch_pointer_button_raw(runtime, button, pressed, device_id);
            return;
        }
        if (device->middle_pending_button < 0) {
            device->middle_pending_button = button;
            device->middle_pending_deadline_us = now +
                (uint64_t)(device->middle_button_window_ms > 0 ?
                    device->middle_button_window_ms :
                    BLIT_MIDDLE_BUTTON_WINDOW_DEFAULT) * 1000ULL;
            return;
        }
        if (device->middle_pending_button == button) {
            flush_middle_button_pending(runtime, device);
            dispatch_pointer_button_raw(runtime, button, pressed, device_id);
            return;
        }
        device->middle_pending_button = -1;
        device->middle_pending_deadline_us = 0;
        device->middle_emulated_down = 1;
        device->middle_suppressed_buttons =
            (1U << BLIT_POINTER_BUTTON_LEFT) |
            (1U << BLIT_POINTER_BUTTON_RIGHT);
        dispatch_pointer_button_raw(runtime, BLIT_POINTER_BUTTON_MIDDLE, 1,
                                    device_id);
        return;
    }

    if (device->middle_suppressed_buttons & (1U << button)) {
        device->middle_suppressed_buttons &= ~(1U << button);
        if (device->middle_emulated_down) {
            device->middle_emulated_down = 0;
            dispatch_pointer_button_raw(runtime, BLIT_POINTER_BUTTON_MIDDLE,
                                        0, device_id);
        }
        return;
    }
    if (device->middle_pending_button == button) {
        flush_middle_button_pending(runtime, device);
        dispatch_pointer_button_raw(runtime, button, 0, device_id);
        return;
    }
    if (device->middle_pending_button >= 0)
        return;
    dispatch_pointer_button_raw(runtime, button, 0, device_id);
}

static void service_middle_button_deadlines(BlitRuntime *runtime,
                                            uint64_t now)
{
    int i;

    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i) {
        BlitInputDevice *device = &runtime->input_devices[i];
        if (!device->used || device->middle_pending_button < 0 ||
            device->middle_pending_deadline_us == 0 ||
            now < device->middle_pending_deadline_us)
            continue;
        flush_middle_button_pending(runtime, device);
    }
}

static int middle_button_wait_ms(const BlitRuntime *runtime, uint64_t now)
{
    uint64_t soonest = 0;
    int i;

    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i) {
        const BlitInputDevice *device = &runtime->input_devices[i];
        if (!device->used || device->middle_pending_button < 0 ||
            device->middle_pending_deadline_us == 0)
            continue;
        if (device->middle_pending_deadline_us <= now)
            return 0;
        if (soonest == 0 || device->middle_pending_deadline_us < soonest)
            soonest = device->middle_pending_deadline_us;
    }
    if (soonest == 0)
        return -1;
    return (int)((soonest - now + 999ULL) / 1000ULL);
}

static void broadcast_evdev_gamepad(BlitRuntime *runtime,
                                    const struct input_event *event)
{
    char input_event[384];
    BlitSession *target = input_route_target(runtime, "evdev-gamepad");
    const char *kind = event->type == EV_KEY ? "gamepad_button" :
        (event->type == EV_ABS ? "gamepad_axis" : "gamepad_event");
    snprintf(input_event, sizeof(input_event),
             "{\"type\":\"input\",\"session_id\":\"session-%llu\","
             "\"device_id\":\"evdev-gamepad\",\"event\":{"
             "\"kind\":\"%s\",\"code\":%u,\"value\":%d,"
             "\"time_us\":%llu}}",
             target != NULL ? target->id : 0ULL, kind, event->code,
             event->value, (unsigned long long)monotonic_us());
    broadcast_stream(runtime, input_event, BLIT_STREAM_INPUT);
}

static void service_evdev_gamepad(BlitRuntime *runtime)
{
    struct input_event event;
    ssize_t received;
    int device_index;

    for (device_index = 0; device_index < runtime->evdev_gamepad_count;
         ++device_index) {
        int device_lost = 0;
        int serviced = 0;
        if (runtime->evdev_gamepad_fds[device_index] < 0) continue;
        runtime->input_source = input_device_for_slot(runtime,
            runtime->evdev_gamepad_paths, device_index);
        while (serviced < BLIT_EVDEV_SERVICE_BUDGET &&
               (received = read(runtime->evdev_gamepad_fds[device_index],
                                &event, sizeof(event))) ==
               (ssize_t)sizeof(event)) {
            ++serviced;
            if (!native_console_accepts_event(runtime, &event)) continue;
            uint64_t input_started_us = monotonic_us();
            if (!runtime->evdev_gamepad_reported[device_index]) {
                fprintf(stderr, "blit: evdev gamepad events received from %s\n",
                        runtime->evdev_gamepad_paths[device_index]);
                runtime->evdev_gamepad_reported[device_index] = 1;
            }
            if (event.type == EV_KEY || event.type == EV_ABS) {
                struct input_event adjusted = event;
                BlitInputDevice *configuration = runtime->input_source;
                /* Deadzone and inversion apply to the axes and to nothing
                   else: a button is not an axis, and a deadzone on one would
                   silently swallow presses. A copy, so the raw event is never
                   mutated under the reader (issue #67). */
                if (adjusted.type == EV_ABS && configuration != NULL) {
                    int i;
                    for (i = 0; i < configuration->invert_axis_count; ++i)
                        if (configuration->invert_axes[i] == adjusted.code) {
                            adjusted.value = -adjusted.value;
                            break;
                        }
                    if (configuration->deadzone_percent > 0) {
                        int magnitude = adjusted.value < 0 ?
                            -adjusted.value : adjusted.value;
                        /* A percentage of the axis's own reported range,
                           which is what makes one setting mean the same thing
                           on a 0..255 stick and a -32768..32767 one. */
                        struct input_absinfo range;
                        int threshold = 0;
                        memset(&range, 0, sizeof(range));
                        if (ioctl(runtime->evdev_gamepad_fds[device_index],
                                  EVIOCGABS(adjusted.code), &range) == 0 &&
                            range.maximum > range.minimum)
                            threshold = (range.maximum - range.minimum) *
                                configuration->deadzone_percent / 200;
                        if (threshold > 0 && magnitude <= threshold)
                            adjusted.value = 0;
                    }
                }
                broadcast_evdev_gamepad(runtime, &adjusted);
                record_input_dispatch(runtime, input_started_us);
            }
        }
        if (serviced == BLIT_EVDEV_SERVICE_BUDGET) {
            ++runtime->diagnostic_evdev_service_budget_yields;
        }
        if (received == 0 ||
            (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
             errno != EINTR))
            device_lost = 1;
        if (device_lost) {
            fprintf(stderr, "blit: evdev gamepad disappeared: %s\n",
                    runtime->evdev_gamepad_paths[device_index]);
            broadcast_input_diagnostic(runtime, "warning", "input_device_lost",
                                        "evdev-gamepad",
                                        runtime->evdev_gamepad_paths[device_index],
                                        runtime->evdev_gamepad_count - 1);
            remove_evdev_gamepad(runtime, device_index);
            --device_index;
        }
        runtime->input_source = NULL;
    }
}


/* One notch of a wheel, a mouse's or a touchpad's two-finger scroll: the
   device's wheel step of reports, its direction turned for Natural Scroll.
   value is the notch's own sign (REL_WHEEL's: positive is up, or right for
   the horizontal wheel). */
static void evdev_emit_wheel(BlitRuntime *runtime,
                             BlitInputDevice *configuration, int horizontal,
                             int value, int natural_scroll, int scroll_step)
{
    int button;
    int emitted;
    int direction = natural_scroll ? -value : value;

    ++runtime->diagnostic_evdev_mouse_wheel_events;
    if (configuration != NULL) ++configuration->pointer_wheel;
    if (horizontal)
        button = direction > 0 ? 66 : 67;
    else
        button = direction > 0 ? 64 : 65;
    /* ADR 0228: one notch to a live input route, whatever the step. */
    if (frame_input_routes)
        frame_input_scroll(runtime, horizontal, direction);
    for (emitted = 0; emitted < scroll_step; ++emitted) {
        broadcast_evdev_pointer(runtime, "pointer_wheel", button, 1, value,
                                "evdev-pointer");
        send_mouse_report(runtime, runtime->evdev_mouse_x,
                          runtime->evdev_mouse_y, button, 0);
    }
}

static void service_evdev_mouse(BlitRuntime *runtime)
{
    struct input_event event;
    ssize_t received;
    int device_index;

    for (device_index = 0; device_index < runtime->evdev_mouse_count;
         ++device_index) {
        int device_lost = 0;
        int serviced = 0;
        BlitInputDevice *configuration;
        int sensitivity;
        int natural_scroll;
        int adaptive;
        int scroll_step;
        if (runtime->evdev_mouse_fds[device_index] < 0) continue;
        configuration = input_device_for_slot(runtime,
                                              runtime->evdev_mouse_paths,
                                              device_index);
        sensitivity = configuration != NULL ?
            configuration->sensitivity_percent :
            BLIT_INPUT_SENSITIVITY_DEFAULT;
        natural_scroll = configuration != NULL ?
            configuration->natural_scroll : 0;
        adaptive = configuration != NULL &&
            configuration->acceleration_adaptive;
        scroll_step = configuration != NULL && configuration->scroll_step > 0 ?
            configuration->scroll_step : BLIT_INPUT_SCROLL_STEP_DEFAULT;
        runtime->input_source = configuration;
        while (serviced < BLIT_EVDEV_SERVICE_BUDGET &&
               (received = read(runtime->evdev_mouse_fds[device_index],
                                &event, sizeof(event))) ==
               (ssize_t)sizeof(event)) {
            ++serviced;
            if (!native_console_accepts_event(runtime, &event)) continue;
            uint64_t input_started_us = monotonic_us();
            ++runtime->diagnostic_evdev_mouse_events;
            if (configuration != NULL) ++configuration->events;
            runtime->diagnostic_last_evdev_mouse_event_us = input_started_us;
            snprintf(runtime->diagnostic_last_evdev_mouse_path,
                     sizeof(runtime->diagnostic_last_evdev_mouse_path), "%s",
                     runtime->evdev_mouse_paths[device_index]);
            snprintf(runtime->diagnostic_last_evdev_mouse_device_id,
                     sizeof(runtime->diagnostic_last_evdev_mouse_device_id),
                     "%s", configuration != NULL ? configuration->id : "");
            runtime->diagnostic_last_evdev_mouse_device_present =
                configuration != NULL && configuration->present;
            if (!runtime->evdev_mouse_reported[device_index]) {
                fprintf(stderr, "blit: evdev mouse events received from %s\n",
                        runtime->evdev_mouse_paths[device_index]);
                runtime->evdev_mouse_reported[device_index] = 1;
            }
            /* A touchpad's own events go through blit_touchpad.h, which
               answers in the terms a mouse would have used: motion, a
               button, wheel ticks. */
            if (runtime->evdev_touchpads[device_index].active &&
                (event.type == EV_ABS ||
                 (event.type == EV_SYN && event.code == SYN_REPORT) ||
                 (event.type == EV_KEY &&
                  (event.code == BTN_LEFT || event.code == BTN_TOUCH ||
                   (event.code >= BTN_TOOL_FINGER &&
                    event.code <= BTN_TOOL_QUADTAP))))) {
                BlitTouchpadOut pad;
                int tick;
                runtime->evdev_touchpads[device_index].tap =
                    configuration != NULL && configuration->tap_to_click;
                runtime->evdev_touchpads[device_index].drag =
                    configuration != NULL && !configuration->tap_drag_off;
                runtime->evdev_touchpads[device_index].typing_until_us =
                    configuration != NULL && configuration->dwt_off ? 0 :
                    (long long)runtime->typing_until_us;
                if (blit_touchpad_event(&runtime->evdev_touchpads[device_index],
                                        (long long)input_started_us,
                                        event.type, event.code, event.value,
                                        &pad)) {
                    /* The button change first: a drag's release comes
                       before the whole click of a double tap. */
                    dispatch_touchpad_buttons(runtime, device_index,
                                              configuration, &pad);
                    if (pad.dx != 0 || pad.dy != 0) {
                        ++runtime->diagnostic_evdev_mouse_motion_events;
                        if (configuration != NULL)
                            ++configuration->pointer_motion;
                        runtime->evdev_mouse_x +=
                            scale_pointer_delta(pad.dx, sensitivity, adaptive) *
                            pointer_zoom_scale(runtime);
                        runtime->evdev_mouse_y +=
                            scale_pointer_delta(pad.dy, sensitivity, adaptive) *
                            pointer_zoom_scale(runtime);
                        runtime->pointer_lock_dx += pad.dx;
                        runtime->pointer_lock_dy += pad.dy;
                    }
                    for (tick = 0; tick < abs(pad.wheel_y); ++tick)
                        evdev_emit_wheel(runtime, configuration, 0,
                                         pad.wheel_y > 0 ? 1 : -1,
                                         natural_scroll, scroll_step);
                    for (tick = 0; tick < abs(pad.wheel_x); ++tick)
                        evdev_emit_wheel(runtime, configuration, 1,
                                         pad.wheel_x > 0 ? 1 : -1,
                                         natural_scroll, scroll_step);
                }
                if (event.type == EV_SYN) {
                    ++runtime->diagnostic_evdev_mouse_syncs;
                    if (configuration != NULL) ++configuration->pointer_syncs;
                    update_evdev_pointer(runtime);
                }
                record_input_dispatch(runtime, input_started_us);
                continue;
            }
            if (event.type == EV_REL) {
                if (event.code == REL_WHEEL || event.code == REL_HWHEEL) {
                    evdev_emit_wheel(runtime, configuration,
                                     event.code == REL_HWHEEL, event.value,
                                     natural_scroll, scroll_step);
                    record_input_dispatch(runtime, input_started_us);
                    continue;
                }
                if (event.code == REL_X) {
                    ++runtime->diagnostic_evdev_mouse_motion_events;
                    if (configuration != NULL) ++configuration->pointer_motion;
                    runtime->evdev_mouse_x +=
                        scale_pointer_delta(event.value, sensitivity, adaptive) *
                        pointer_zoom_scale(runtime);
                    runtime->pointer_lock_dx += event.value;
                } else if (event.code == REL_Y) {
                    ++runtime->diagnostic_evdev_mouse_motion_events;
                    if (configuration != NULL) ++configuration->pointer_motion;
                    runtime->evdev_mouse_y +=
                        scale_pointer_delta(event.value, sensitivity, adaptive) *
                        pointer_zoom_scale(runtime);
                    runtime->pointer_lock_dy += event.value;
                }
            } else if (event.type == EV_SYN && event.code == SYN_REPORT) {
                ++runtime->diagnostic_evdev_mouse_syncs;
                if (configuration != NULL) ++configuration->pointer_syncs;
                update_evdev_pointer(runtime);
                record_input_dispatch(runtime, input_started_us);
            } else if (event.type == EV_KEY &&
                       input_device_button_target(configuration,
                                                  event.code) !=
                           BLIT_POINTER_BUTTON_UNMAPPED) {
                /* The button this code produces on this device: its override
                   if it has one, otherwise the default for the three a
                   pointer always has. A code that is neither is not a button
                   -- the filter deliberately does not widen to all of EV_KEY,
                   or a pointer with keyboard keys would start dispatching
                   letters as clicks (issue #67). */
                int button = input_device_button_target(configuration,
                                                        event.code);
                /* Linux input_event.value is 0=release, 1=press, and
                   2=autorepeat.  Mouse-button autorepeat is not a new
                   click; forwarding it as a press creates duplicate or
                   stuck button state in terminal protocols. */
                if (event.value != 0 && event.value != 1) {
                    ++runtime->diagnostic_evdev_mouse_button_repeats_ignored;
                    continue;
                }
                if (button == BLIT_POINTER_BUTTON_NONE)
                    continue;
                ++runtime->diagnostic_evdev_mouse_button_events;
                if (configuration != NULL) ++configuration->pointer_buttons;
                int release = event.value == 0;
                dispatch_evdev_mouse_button(runtime, device_index, button,
                                            !release);
                record_input_dispatch(runtime, input_started_us);
            }
        }
        if (serviced == BLIT_EVDEV_SERVICE_BUDGET) {
            ++runtime->diagnostic_evdev_service_budget_yields;
        }
        if (received == 0 ||
            (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
             errno != EINTR))
            device_lost = 1;
        if (device_lost) {
            fprintf(stderr, "blit: evdev mouse disappeared: %s\n",
                    runtime->evdev_mouse_paths[device_index]);
            broadcast_input_diagnostic(runtime, "warning", "input_device_lost",
                                        "evdev-pointer",
                                        runtime->evdev_mouse_paths[device_index],
                                        runtime->evdev_mouse_count - 1);
            remove_evdev_mouse(runtime, device_index);
            --device_index;
        }
        runtime->input_source = NULL;
    }
}

#endif
