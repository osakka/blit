#ifndef BLIT_SCHEDULE_H
#define BLIT_SCHEDULE_H

/* When each output draws: refresh periods, deadlines, frame barriers' waits, the
   start guards.
   Part of blit_server.c (ADR 0248). */

static double output_refresh_hz(const BlitRuntime *runtime, int output_index)
{
    int display_index = display_index_for_output(runtime, output_index);
    return display_index >= 0 ? runtime->displays[display_index].refresh_hz : 60.0;
}

static void apply_test_refresh_override(BlitRuntime *runtime)
{
    const char *configured = getenv("BLIT_TEST_REFRESH_HZ");
    const char *cursor;
    int count = 0;
    double values[BLIT_MAX_DISPLAYS];

    if (getenv("BLIT_TEST_MODE") == NULL ||
        strcmp(getenv("BLIT_TEST_MODE"), "1") != 0 ||
        configured == NULL || configured[0] == '\0')
        return;
    cursor = configured;
    while (*cursor != '\0' && count < runtime->display_count) {
        char *end;
        while (*cursor == ' ' || *cursor == '\t') ++cursor;
        values[count] = strtod(cursor, &end);
        if (end == cursor || values[count] < 1.0)
            return;
        cursor = end;
        while (*cursor == ' ' || *cursor == '\t') ++cursor;
        ++count;
        if (*cursor == ',') ++cursor;
        else if (*cursor != '\0') return;
    }
    if (count != runtime->display_count || *cursor != '\0')
        return;
    for (count = 0; count < runtime->display_count; ++count)
        runtime->displays[count].refresh_hz = values[count];
    runtime->test_refresh_override = 1;
    fprintf(stderr, "blit: test refresh override active: %s\n", configured);
}

static int output_render_period_ms(const BlitRuntime *runtime, int output_index)
{
    int refresh_period;

    refresh_period = refresh_period_ms(output_refresh_hz(runtime, output_index));
    /* The configured interval may make us render more often, but must never
       impose a slower cadence than the selected display mode. */
    return runtime->render_interval_ms < refresh_period ?
        runtime->render_interval_ms : refresh_period;
}

static uint64_t monotonic_us(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000000ULL +
        (uint64_t)now.tv_nsec / 1000ULL;
}

/* ADR 0213: the ledger and its append. */
static BlitGraphicsLedger graphics_ledger;

/* ADR 0226: the server's picture budget and the limits from the settings
   (zero: the default). `sessions` lets the server budget free pictures in
   any session -- the parsers that make pictures have no runtime -- and
   `kms` lets a freed picture's GPU texture go with it. `clock` orders the
   last-shown stamps. */
static struct {
    BlitGraphicsBudget budget;
    unsigned long long session_limit, server_limit, texture_limit;
    BlitSession *sessions;
    int session_count;
    BlitFrameClient *frame_clients;
    int frame_client_count;
    BlitKms *kms;
    unsigned long long clock;
} graphics_memory;

#define BLIT_GRAPHICS_SESSION_BUDGET (256ULL * 1024ULL * 1024ULL)
#define BLIT_GRAPHICS_SERVER_BUDGET_CAP (2048ULL * 1024ULL * 1024ULL)
#define BLIT_GRAPHICS_TEXTURE_BUDGET (512ULL * 1024ULL * 1024ULL)
/* The largest budget a setting may name, in MiB (64 GiB). */
#define BLIT_GRAPHICS_BUDGET_MAX_MIB 65536

static unsigned long long graphics_session_limit(void)
{
    return graphics_memory.session_limit > 0 ? graphics_memory.session_limit :
        BLIT_GRAPHICS_SESSION_BUDGET;
}

/* A quarter of physical memory, at most 2 GiB, unless the settings say. */
static unsigned long long graphics_server_limit(void)
{
    static unsigned long long physical;
    if (graphics_memory.server_limit > 0) return graphics_memory.server_limit;
    if (physical == 0) {
        long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGE_SIZE);
        physical = pages > 0 && size > 0 ?
            (unsigned long long)pages * (unsigned long long)size : 4ULL << 30;
    }
    return physical / 4 < BLIT_GRAPHICS_SERVER_BUDGET_CAP ? physical / 4 :
        BLIT_GRAPHICS_SERVER_BUDGET_CAP;
}

static unsigned long long graphics_texture_limit(void)
{
    return graphics_memory.texture_limit > 0 ? graphics_memory.texture_limit :
        BLIT_GRAPHICS_TEXTURE_BUDGET;
}

static const char *const graphics_ledger_kinds[] = {
    "transmit", "place", "delete", "free", "reset", "blink", "barrier"
};

/* The output a session shows on, as the presented-frame counters index it.
   An unknown or unset display is output 0, as a session's is elsewhere. */
static int graphics_ledger_output(const char *display_id)
{
    unsigned long long id;
    int index;

    if (display_id == NULL || display_id[0] == '\0')
        return 0;
    id = strtoull(display_id + (strncmp(display_id, "display-", 8) == 0 ? 8 : 0),
                  NULL, 10);
    for (index = 0; index < graphics_ledger.output_count; ++index)
        if (graphics_ledger.display_ids[index] == id)
            return index;
    return 0;
}

static BlitGraphicsLedgerEntry *graphics_ledger_append(
    int kind, unsigned long long session, int output, unsigned int image_id,
    unsigned int placement_id, const char *reason)
{
    BlitGraphicsLedgerEntry *entry = &graphics_ledger.entries[
        (graphics_ledger.sequence + 1) % BLIT_GRAPHICS_LEDGER_ENTRIES];

    memset(entry, 0, sizeof(*entry));
    entry->sequence = ++graphics_ledger.sequence;
    entry->time_us = monotonic_us();
    entry->session = session;
    entry->output = output;
    entry->frame = output >= 0 && output < BLIT_MAX_DISPLAYS ?
        graphics_ledger.present_frames[output] : 0;
    entry->kind = kind;
    entry->image_id = image_id;
    entry->placement_id = placement_id;
    snprintf(entry->reason, sizeof(entry->reason), "%s",
             reason != NULL ? reason : "");
    return entry;
}

static void graphics_ledger_rect(BlitGraphicsLedgerEntry *entry, int cw, int ch,
                                 int x, int y, int width, int height)
{
    int first_column, first_row;

    if (cw < 1) cw = 8;
    if (ch < 1) ch = 16;
    entry->x = x;
    entry->y = y;
    entry->width = width;
    entry->height = height;
    first_column = x >= 0 ? x / cw : -((-x + cw - 1) / cw);
    first_row = y >= 0 ? y / ch : -((-y + ch - 1) / ch);
    entry->cell_x = first_column;
    entry->cell_y = first_row;
    entry->cell_width = width > 0 ? (x - first_column * cw + width + cw - 1) / cw : 0;
    entry->cell_height = height > 0 ? (y - first_row * ch + height + ch - 1) / ch : 0;
}

/* One picture event of a session. `draw` is the placement's resolved
   rectangle, or NULL when the event has none. */
static void graphics_ledger_note(const BlitSession *session, int kind,
                                 unsigned int image_id, unsigned int placement_id,
                                 const BlitGraphicsDraw *draw,
                                 unsigned long long bytes, const char *reason)
{
    BlitGraphicsLedgerEntry *entry = graphics_ledger_append(
        kind, session->id, graphics_ledger_output(session->display_id),
        image_id, placement_id, reason);

    entry->bytes = bytes;
    if (draw != NULL)
        graphics_ledger_rect(entry, session->terminal_cell_width,
                             session->terminal_cell_height,
                             draw->x, draw->y, draw->width, draw->height);
}

static uint64_t output_render_period_us(const BlitRuntime *runtime,
                                        int output_index)
{
    double refresh_hz = output_refresh_hz(runtime, output_index);
    double period_us;
    uint64_t configured_period_us;

    if (refresh_hz < 1.0)
        refresh_hz = 60.0;
    period_us = 1000000.0 / refresh_hz;
    configured_period_us = (uint64_t)runtime->render_interval_ms * 1000ULL;
    /* A configured interval may request more work, never less.  Flooring the
       hardware period avoids an intentional under-run caused by fractional
       millisecond refresh periods; the page-flip/vblank remains authoritative
       for visible presentation. */
    if (configured_period_us < (uint64_t)period_us)
        period_us = (double)configured_period_us;
    if (period_us < 1.0)
        period_us = 1.0;
    return (uint64_t)period_us;
}

/* Late compose. A frame composed right after a flip completes -- right after
   a vblank -- waits most of a refresh to be shown, so input that arrives in
   that time is a frame late. On direct KMS, delay each output's compose to
   `lead` before its next vblank, predicted from the kernel's own vblank
   timestamps: the earliest time the schedule already allows, moved to the
   first such point at or after it. Before an output has flipped twice, or
   with immediate timing (the default), the schedule is unchanged. */
#define KMS_LEAD_MIN_US 2000ULL
#define KMS_LEAD_START_US 4000ULL
static uint64_t kms_aligned_due(BlitRuntime *runtime, int output_index,
                                uint64_t earliest)
{
    BlitKmsDisplayInfo info;
    double refresh;
    uint64_t period, lead, vblank, k;
    int display_index;
    if (runtime->kms_frame_timing_immediate ||
        output_index < 0 || output_index >= BLIT_MAX_DISPLAYS)
        return earliest;
    display_index = display_index_for_output(runtime, output_index);
    if (display_index < 0 ||
        blit_kms_display_info(runtime->kms, display_index, &info) != 0 ||
        info.flip_completions < 2 || info.vblank_timestamp_us == 0)
        return earliest;
    /* The mode's refresh, refined by the measured one only when they agree:
       the measurement divides vblank numbers by time, and a source whose
       numbers do not count vblanks would otherwise set a period of seconds. */
    refresh = info.refresh_hz;
    if (refresh < 1.0) return earliest;
    if (info.observed_refresh_hz > refresh * 0.98 && info.observed_refresh_hz < refresh * 1.02)
        refresh = info.observed_refresh_hz;
    period = (uint64_t)(1000000.0 / refresh);
    if (runtime->kms_lead_us[output_index] == 0)
        runtime->kms_lead_us[output_index] = KMS_LEAD_START_US;
    lead = runtime->kms_lead_us[output_index];
    if (lead > period / 2) lead = period / 2;
    vblank = info.vblank_timestamp_us;
    if (earliest + lead <= vblank) return earliest;
    k = (earliest + lead - vblank + period - 1) / period;
    return vblank + k * period - lead;
}

/* A frame that missed its vblank -- its flip landed a refresh late, or it
   was composed after the vblank it aimed at because the loop was busy
   through the slot -- lengthens the lead by 1 ms (up to half a refresh);
   240 flips on time shorten it by 0.25 ms (down to 2 ms). Called once per
   composed frame. */
static void kms_adapt_lead(BlitRuntime *runtime, int output_index)
{
    BlitKmsDisplayInfo info;
    int display_index = display_index_for_output(runtime, output_index);
    uint64_t lead;
    int missed;
    if (output_index < 0 || output_index >= BLIT_MAX_DISPLAYS ||
        display_index < 0 ||
        blit_kms_display_info(runtime->kms, display_index, &info) != 0)
        return;
    lead = runtime->kms_lead_us[output_index] ?
        runtime->kms_lead_us[output_index] : KMS_LEAD_START_US;
    missed = info.flips_late > runtime->kms_late_seen[output_index];
    if (runtime->kms_slot_missed[output_index]) {
        runtime->kms_slot_missed[output_index] = 0;
        ++runtime->kms_slot_misses[output_index];
        missed = 1;
    }
    if (missed) {
        double refresh = info.refresh_hz >= 1.0 ? info.refresh_hz : 60.0;
        uint64_t limit = (uint64_t)(500000.0 / refresh);
        lead += 1000ULL;
        if (lead > limit) lead = limit;
        runtime->kms_on_time_at_change[output_index] = info.flips_on_time;
    } else if (info.flips_on_time >= runtime->kms_on_time_at_change[output_index] + 240ULL) {
        lead = lead > KMS_LEAD_MIN_US + 250ULL ? lead - 250ULL : KMS_LEAD_MIN_US;
        runtime->kms_on_time_at_change[output_index] = info.flips_on_time;
    }
    runtime->kms_lead_us[output_index] = lead;
    runtime->kms_late_seen[output_index] = info.flips_late;
    runtime->kms_on_time_seen[output_index] = info.flips_on_time;
}

/* Once per loop pass: a frame was waiting, nothing held the scene, and the
   loop's previous pass came before an output's compose slot while this one
   comes after that slot's vblank -- the loop was busy through it. */
static void kms_check_slots(BlitRuntime *runtime, uint64_t now, uint32_t held)
{
    int i;
    uint64_t previous = runtime->kms_slot_checked_us;
    runtime->kms_slot_checked_us = now;
    if (!runtime->render_pending || previous == 0) return;
    for (i = 0; i < runtime->output_count && i < BLIT_MAX_DISPLAYS; ++i) {
        uint64_t due = runtime->render_next_us[i];
        uint64_t slot, lead;
        if (due == 0 || (held & (1U << i))) continue;
        slot = kms_aligned_due(runtime, i, due);
        lead = runtime->kms_lead_us[i] ? runtime->kms_lead_us[i] : KMS_LEAD_START_US;
        if (slot != due && previous < slot && now > slot + lead)
            runtime->kms_slot_missed[i] = 1;
    }
}

static void reset_render_schedule(BlitRuntime *runtime, uint64_t now)
{
    int i;
    int minimum = 0;
    runtime->kms_retry_outputs = 0;

    for (i = 0; i < BLIT_MAX_DISPLAYS; ++i)
        runtime->render_next_us[i] = 0;
    for (i = 0; i < runtime->output_count; ++i) {
        int period = output_render_period_ms(runtime, i);
        runtime->render_next_us[i] = now;
        if (minimum == 0 || period < minimum)
            minimum = period;
    }
    runtime->render_effective_interval_ms = minimum > 0 ? minimum :
        runtime->render_interval_ms;
}

static void rephase_idle_render_schedule(BlitRuntime *runtime, uint64_t now)
{
    int i;

    /* A new event after a genuinely idle period should not inherit a large
       stale deadline debt.  A short idle gap is different: preserving the
       already scheduled deadline coalesces producer bursts into the display
       refresh cadence instead of presenting once for every PTY or mouse
       event. */
    for (i = 0; i < runtime->output_count; ++i) {
        uint64_t period = output_render_period_us(runtime, i);
        if (runtime->render_next_us[i] == 0 ||
            (now > runtime->render_next_us[i] &&
             now - runtime->render_next_us[i] >= period))
            runtime->render_next_us[i] = now;
    }
}

static uint32_t all_output_mask(const BlitRuntime *runtime)
{
    if (runtime->output_count >= 32)
        return 0xffffffffU;
    return runtime->output_count > 0 ?
        (1U << runtime->output_count) - 1U : 0;
}

static void mark_pointer_dirty_outputs(BlitRuntime *runtime,
                                       int previous_output,
                                       int current_output)
{
    if (previous_output >= 0 && previous_output < 32)
        runtime->pointer_dirty_outputs |= 1U << previous_output;
    if (current_output >= 0 && current_output < 32)
        runtime->pointer_dirty_outputs |= 1U << current_output;
    runtime->pointer_dirty = runtime->pointer_dirty_outputs != 0;
}

static uint32_t due_output_mask(BlitRuntime *runtime, uint64_t now)
{
    uint32_t mask = 0;
    int i;

    for (i = 0; i < runtime->output_count; ++i) {
        /* 0 means "now" (a capture, a reset): render at once, unaligned.
           Aligning `now` itself would chase the next slot forever. */
        uint64_t aligned = runtime->render_next_us[i] == 0 ? now :
            kms_aligned_due(runtime, i, runtime->render_next_us[i]);
        if (now >= aligned)
            mask |= 1U << i;
    }
    return mask;
}

static void retry_ready_kms_outputs(BlitRuntime *runtime, uint32_t ready,
                                    uint64_t now)
{
    uint32_t retry = runtime->kms_retry_outputs & ready;
    int i;
    for (i = 0; i < runtime->output_count; ++i)
        if (retry & (1U << i))
            runtime->render_next_us[i] = now;
    runtime->kms_retry_outputs &= ~retry;
    if (retry) {
        char detail[96];
        runtime->render_pending = 1;
        snprintf(detail, sizeof(detail), "ready_retry_mask=0x%x", retry);
        diagnostic_trace(runtime, "kms_frame_retry", detail);
    }
}

static void trace_kms_vblank(BlitRuntime *runtime)
{
    int i;
    for (i = 0; i < runtime->output_count; ++i) {
        BlitKmsDisplayInfo info;
        char detail[320];
        if (blit_kms_display_info(runtime->kms, i, &info) != 0 ||
            info.flip_completions == 0 ||
            info.flip_completions == runtime->kms_vblank_traced[i] ||
            (info.flip_completions != 1 && info.flip_completions % 60 != 0))
            continue;
        runtime->kms_vblank_traced[i] = info.flip_completions;
        snprintf(detail, sizeof(detail),
                 "display=display-%llu completions=%llu vblank_sequence=%u "
                 "timestamp_us=%llu span_vblanks=%llu span_us=%llu "
                 "observed_refresh_hz=%.6f nominal_refresh_hz=%.6f",
                 info.id, info.flip_completions, info.vblank_sequence,
                 info.vblank_timestamp_us, info.vblank_span_count,
                 info.vblank_span_us, info.observed_refresh_hz, info.refresh_hz);
        diagnostic_trace(runtime, "kms_vblank", detail);
    }
}

static void advance_render_schedule(BlitRuntime *runtime, uint64_t now,
                                    uint32_t output_mask)
{
    int i;
    for (i = 0; i < runtime->output_count; ++i) {
        uint64_t period;
        uint64_t late;
        uint64_t missed;
        if (!(output_mask & (1U << i)))
            continue;
        kms_adapt_lead(runtime, i);
        period = output_render_period_us(runtime, i);
        if (runtime->render_next_us[i] == 0 ||
            now < runtime->render_next_us[i]) {
            runtime->render_next_us[i] = now + period;
            continue;
        }
        late = now - runtime->render_next_us[i];
        missed = late / period;
        runtime->render_missed_deadlines[i] += (unsigned long)missed;
        /* Blit's own: without what the thread waited for a processor since
           it last went to sleep. */
        if (missed != 0)
            runtime->own.missed += own_time_us(late, runtime->own.select_from, own_time_waited_us()) / period;
        /* Late compose takes its phase from the vblanks: allow the next
           frame half a refresh from now and let kms_aligned_due pick the
           point before the next vblank. Stepping the configured interval
           instead drifts against the refresh and skips a vblank whenever
           it lands between that point and the vblank. */
        if (kms_aligned_due(runtime, i, now + period / 2) != now + period / 2) {
            runtime->render_next_us[i] = now + period / 2;
            continue;
        }
        /* Preserve the output's phase.  Advancing from `now` would make every
           late frame permanently shift the cadence and amplify jitter. */
        runtime->render_next_us[i] += (missed + 1) * period;
    }
}

static int render_wait_ms(BlitRuntime *runtime, uint64_t now)
{
    int wait_ms = BLIT_IDLE_WAIT_MS;
    int i;
    uint32_t held;
    uint64_t not_before = now;

    /* Wake for an animation tick when it is due. */
    for (i = 0; i < runtime->output_count && i < BLIT_MAX_DISPLAYS; ++i) {
        uint64_t next = runtime->animation_next_us[i];
        if (next == 0) continue;
        if (next <= now) { wait_ms = 0; break; }
        if ((int)((next - now + 999ULL) / 1000ULL) < wait_ms)
            wait_ms = (int)((next - now + 999ULL) / 1000ULL);
    }
    /* ADR 0235: the busy pointer's next step, only while it is shown. */
    if (runtime->spin_next_us != 0) {
        if (runtime->spin_next_us <= now)
            wait_ms = 0;
        else if ((int)((runtime->spin_next_us - now + 999ULL) / 1000ULL) < wait_ms)
            wait_ms = (int)((runtime->spin_next_us - now + 999ULL) / 1000ULL);
    }
    /* ADR 0234: a shaken pointer's next step, only while it is grown. */
    if (runtime->shake_next_us != 0) {
        if (runtime->shake_next_us <= now)
            wait_ms = 0;
        else if ((int)((runtime->shake_next_us - now + 999ULL) / 1000ULL) < wait_ms)
            wait_ms = (int)((runtime->shake_next_us - now + 999ULL) / 1000ULL);
    }
    /* The performance panel's next update, only while it is on. */
    if (runtime->hud_next_us != 0) {
        if (runtime->hud_next_us <= now)
            wait_ms = 0;
        else if ((int)((runtime->hud_next_us - now + 999ULL) / 1000ULL) < wait_ms)
            wait_ms = (int)((runtime->hud_next_us - now + 999ULL) / 1000ULL);
    }
    /* A frame barrier ends at its deadline, drawn or not. */
    for (i = 0; i < runtime->output_count && i < BLIT_MAX_DISPLAYS; ++i) {
        uint64_t until = runtime->hibr_frame_barrier_until_us[i];
        if (until == 0) continue;
        if (until <= now) { wait_ms = 0; break; }
        if ((int)((until - now + 999ULL) / 1000ULL) < wait_ms)
            wait_ms = (int)((until - now + 999ULL) / 1000ULL);
    }
    if (!runtime->render_pending)
        return wait_ms;
    if (runtime->terminal_frame_quiet_until_us > not_before)
        not_before = runtime->terminal_frame_quiet_until_us;
    held = hibr_frame_barrier_held(runtime, now);
    for (i = 0; i < runtime->output_count; ++i) {
        uint64_t delta;
        uint64_t due = runtime->render_next_us[i];
        uint64_t fence = not_before;
        if ((held & (1U << i)) && i < BLIT_MAX_DISPLAYS &&
            runtime->hibr_frame_barrier_until_us[i] > fence)
            fence = runtime->hibr_frame_barrier_until_us[i];
        /* Scene fences hold terminal pixels, not the software cursor over
           the last committed scene. Retain each output's refresh deadline. */
        if (!(runtime->pointer_dirty_outputs & (1U << i)) && due < fence)
            due = fence;
        if (due != 0) due = kms_aligned_due(runtime, i, due);
        if (due <= now)
            return 0;
        delta = due - now;
        if ((int)((delta + 999ULL) / 1000ULL) < wait_ms)
            wait_ms = (int)((delta + 999ULL) / 1000ULL);
    }
    return wait_ms;
}

static void update_pointer_shape(BlitRuntime *runtime);
static int pointer_shake_master(BlitRuntime *runtime, const BlitPointerConfig *config);
static BlitSession *pointer_lock_session(BlitRuntime *runtime);

/* The display start's phase, written over the marker (startup only, before
   the loop runs: a write here waits on nothing else). */
static void display_guard_set(BlitRuntime *runtime, const char *phase)
{
    int fd;
    if (!runtime->display_guard_active) return;
    fd = open(runtime->display_guard_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    if (write(fd, phase, strlen(phase)) < 0) { /* the marker is best effort */ }
    close(fd);
}

static void display_guard_hook(void *ctx, const char *phase)
{
    display_guard_set(ctx, phase);
}

/* Before the displays start: a marker left by a start that hung in the
   display device or the outputs (the console watchdog ended it) makes this
   one serve the API with no displays, saying why, so the box is reachable;
   the next deliberate restart tries the displays again. A hang in the GPU
   start ("gles") is the GLES guard's: the CPU next, as before. */
static void display_guard_start(BlitRuntime *runtime)
{
    char phase[16] = "";
    int fd;
    if (!runtime->settings_enabled || runtime->settings_path[0] == '\0') return;
    snprintf(runtime->display_guard_path, sizeof(runtime->display_guard_path), "%s.display-starting",
             runtime->settings_path);
    if ((fd = open(runtime->display_guard_path, O_RDONLY | O_CLOEXEC)) >= 0) {
        ssize_t n = read(fd, phase, sizeof(phase) - 1);
        close(fd);
        phase[n > 0 ? n : 0] = '\0';
        unlink(runtime->display_guard_path);
        if (strcmp(phase, "gles") != 0) {
            runtime->display_guard_skip = 1;
            snprintf(runtime->display_guard_phase, sizeof(runtime->display_guard_phase), "%s",
                     phase[0] ? phase : "drm");
            return;
        }
    }
    runtime->display_guard_active = 1;
    runtime->display_guard_since_us = monotonic_us();
    display_guard_set(runtime, "drm");
}

/* Healthy: every display has flipped (or there are none), or the loop has
   run 30 s -- a display that never flips is not a start that hangs, and its
   marker must not cost the next start its displays. Tests can hold it. */
static void display_guard_check(BlitRuntime *runtime)
{
    int i;
    if (!runtime->display_guard_active) return;
    if (getenv("BLIT_TEST_DISPLAY_GUARD_HOLD") != NULL && getenv("BLIT_TEST_MODE") != NULL &&
        strcmp(getenv("BLIT_TEST_MODE"), "1") == 0)
        return;
    if (monotonic_us() - runtime->display_guard_since_us < 30000000ULL)
        for (i = 0; i < runtime->display_count && runtime->kms; ++i) {
            BlitKmsDisplayInfo info;
            if (blit_kms_display_info(runtime->kms, i, &info) != 0) continue;
            if (info.flip_completions == 0) return;
        }
    runtime->display_guard_active = 0;
    if (runtime->settings_writer_running) {
        pthread_mutex_lock(&runtime->settings_writer_lock);
        runtime->display_guard_clear = 1;
        pthread_cond_signal(&runtime->settings_writer_wake);
        pthread_mutex_unlock(&runtime->settings_writer_lock);
    } else {
        unlink(runtime->display_guard_path);
    }
}

static void gles_guard_start(BlitRuntime *runtime)
{
    int fd;
    unsetenv("BLIT_KMS_GLES_BLOCKED");
    if (!runtime->kms_compositor_gles || !runtime->settings_enabled ||
        runtime->settings_path[0] == '\0')
        return;
    snprintf(runtime->gles_guard_path, sizeof(runtime->gles_guard_path),
             "%s.gles-starting", runtime->settings_path);
    if (access(runtime->gles_guard_path, F_OK) == 0) {
        /* Retried at the next deliberate restart, not on this one. */
        unlink(runtime->gles_guard_path);
        setenv("BLIT_KMS_GLES_BLOCKED", "previous GLES start did not complete", 1);
        diagnostic_log(runtime, "error", "gles_start_guard",
                       "The previous start with the GLES compositor did not reach a healthy state; this run uses the CPU compositor. Restart to try GLES again.");
        return;
    }
    fd = open(runtime->gles_guard_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    close(fd);
    runtime->gles_guard_active = 1;
    runtime->gles_guard_since_us = monotonic_us();
}

/* Healthy: every output on GLES has drawn and flipped, for long enough. An
   output that fell back to CPU on its own did not crash, and counts too. */
static void gles_guard_check(BlitRuntime *runtime)
{
    const char *configured = getenv("BLIT_GLES_GUARD_SECONDS");
    uint64_t hold = (uint64_t)(configured ? atoi(configured) : 30) * 1000000ULL;
    int i;
    if (!runtime->gles_guard_active ||
        monotonic_us() - runtime->gles_guard_since_us < hold)
        return;
    for (i = 0; i < runtime->display_count; ++i) {
        BlitKmsDisplayInfo info;
        if (blit_kms_display_info(runtime->kms, i, &info) != 0) continue;
        if (strcmp(info.compositor, "gles") == 0 &&
            (info.gles_frames + info.gles_composed_frames == 0 ||
             info.flip_completions == 0))
            return;
    }
    runtime->gles_guard_active = 0;
    if (runtime->settings_writer_running) {
        pthread_mutex_lock(&runtime->settings_writer_lock);
        runtime->gles_guard_clear = 1;
        pthread_cond_signal(&runtime->settings_writer_wake);
        pthread_mutex_unlock(&runtime->settings_writer_lock);
    } else {
        unlink(runtime->gles_guard_path);
    }
}

static int render_work_remains(const BlitRuntime *runtime)
{
    int i;
    if (runtime->pointer_dirty)
        return 1;
    for (i = 0; i < runtime->output_count; ++i)
        if (runtime->pixel_frames_pending[i] > 0)
            return 1;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->surfaces[i] != NULL &&
            runtime->surfaces[i]->used && !runtime->surfaces[i]->frame_open &&
            runtime->surfaces[i]->damage_valid)
            return 1;
    return 0;
}

static void expire_pixel_frame_pending(BlitRuntime *runtime, uint64_t now)
{
    int i;
    if (runtime->pixel_frames_last_accepted_us == 0 ||
        now < runtime->pixel_frames_last_accepted_us ||
        now - runtime->pixel_frames_last_accepted_us <
            BLIT_PIXEL_FRAME_QUIET_US)
        return;
    for (i = 0; i < runtime->output_count; ++i)
        runtime->pixel_frames_pending[i] = 0;
}

static void render_current_surfaces(BlitRuntime *runtime,
                                    uint32_t output_mask, int hold_scene)
{
    BlitFramePlan plan;
    int i;

    update_pointer_shape(runtime);
    memset(&plan, 0, sizeof(plan));
    plan.revision = runtime->frame_revision;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSurface *surface = runtime->surfaces[i];
        if (surface == NULL || !surface->used ||
            plan.surface_count >= BLIT_MAX_FRAME_SURFACES)
            continue;
        plan.surfaces[plan.surface_count].surface_id = surface->id;
        plan.surfaces[plan.surface_count].surface_revision = surface->revision;
        plan.surfaces[plan.surface_count].damage_valid = surface->damage_valid;
        plan.surfaces[plan.surface_count].damage_x = surface->damage_x;
        plan.surfaces[plan.surface_count].damage_y = surface->damage_y;
        plan.surfaces[plan.surface_count].damage_width = surface->damage_width;
        plan.surfaces[plan.surface_count].damage_height = surface->damage_height;
        ++plan.surface_count;
    }
    render_outputs(runtime, &plan, output_mask, hold_scene);
}

#endif
