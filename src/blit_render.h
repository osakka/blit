#ifndef BLIT_RENDER_H
#define BLIT_RENDER_H

/* A frame: what changed, composed and presented on each output.
   Part of blit_server.c (ADR 0248). */

static int surface_targets_output(BlitRuntime *runtime,
                                  BlitSurface *surface, int output_index)
{
    BlitSession *session = find_session_id(runtime, surface->owner_session_id);
    char display_id[128];

    if (session == NULL)
        return 0;
    if (session->display_id[0] == '\0')
        return output_index == 0;
    snprintf(display_id, sizeof(display_id), "display-%llu",
             runtime->outputs[output_index].display_id);
    return strcmp(session->display_id, display_id) == 0;
}

/* Output identity detects graphics-only updates. Prepared descriptor deltas
 * cover old/new placement pixels; unknown callers still require the full
 * rebuild fallback when hiding/replacing exposes untracked coverage. */
static unsigned long long graphics_scene_signature(const BlitRuntime *runtime,
                                                   int output_index)
{
    unsigned long long signature = 1469598103934665603ULL;
    int session_index;
    int image_index;
    int placement_index;

    if (runtime == NULL || output_index < 0 ||
        output_index >= runtime->output_count)
        return signature;
    for (session_index = 0; session_index < BLIT_MAX_SESSIONS;
         ++session_index) {
        const BlitSession *session = &runtime->sessions[session_index];
        const BlitSession *graphics_session;
        BlitSurface *surface;
        if (!session->used)
            continue;
        surface = find_surface_id((BlitRuntime *)runtime, session->id);
        if (surface == NULL || !surface_targets_output((BlitRuntime *)runtime,
                                                        surface, output_index))
            continue;
        graphics_session = hibr_render_source((BlitRuntime *)runtime,
                                               (BlitSession *)session);
        if (graphics_session == NULL)
            graphics_session = session;
        for (image_index = 0; image_index < graphics_session->graphics_count;
             ++image_index) {
            const BlitGraphicsImage *image =
                graphics_session->graphics[image_index];
            if (!image->used)
                continue;
            /* The signature describes the graphics scene, not session
             * membership. A session with no images must contribute nothing;
             * otherwise an ordinary surface/session transition is reported
             * as graphics_changed and forces a full redraw. */
            signature ^= graphics_session->id;
            signature *= 1099511628211ULL;
            signature ^= image->id;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->width;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->height;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->format;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->opaque;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->scroll_anchored;
            signature *= 1099511628211ULL;
            {
                int protocol_index;
                for (protocol_index = 0;
                     protocol_index < (int)sizeof(image->protocol);
                     ++protocol_index) {
                    signature ^= (unsigned long long)(unsigned char)
                        image->protocol[protocol_index];
                    signature *= 1099511628211ULL;
                }
            }
            signature ^= (unsigned long long)(image->complete != 0);
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(image->visible != 0);
            signature *= 1099511628211ULL;
            signature ^= image->generation;
            signature *= 1099511628211ULL;
            signature ^= image->revision;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->x;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->y;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->placement_width;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->placement_height;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->z;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->src_x;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->src_y;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->src_w;
            signature *= 1099511628211ULL;
            signature ^= (unsigned long long)(unsigned int)image->src_h;
            signature *= 1099511628211ULL;
            for (placement_index = 0;
                 placement_index < image->placement_capacity;
                 ++placement_index) {
                const BlitGraphicsPlacement *placed =
                    &image->placements[placement_index];
                if (!placed->used) continue;
                signature ^= placed->id;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->x;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->y;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->width;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->height;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->z;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->src_x;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->src_y;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->src_w;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->src_h;
                signature *= 1099511628211ULL;
                signature ^= (unsigned long long)(unsigned int)placed->scroll_anchored;
                signature *= 1099511628211ULL;
            }
        }
    }
    return signature;
}

/* Kitty z bands: below -2^30 is under cell backgrounds, [-2^30, 0) is over
   backgrounds but under text, and 0 or more is over text. */
enum {
    BLIT_GRAPHICS_LAYER_OVER_TEXT = 0,
    BLIT_GRAPHICS_LAYER_UNDER_BACKGROUND = 1,
    BLIT_GRAPHICS_LAYER_UNDER_TEXT = 2
};

/* ADR 0061: a surface's pixel origin on an output, computed in one place.
   A surface attached to a pane sits at its pane's cell position; a surface
   with no pane is stacked below the other pane-less surfaces of the same
   display, in surface-array order. Both are inset by BLIT_SURFACE_INSET_PX,
   which is the part the hit test used to omit.

   `cell_width`/`cell_height` are the caller's metrics, so a renderer working
   in scaled device pixels and a hit test working in unscaled surface pixels
   both get the same rule. ADR 0123 removes the redundant fixed margin;
   complete-cell centering supplies the only pane padding at every scale. */
static void surface_origin_px(BlitRuntime *runtime, const BlitSurface *surface,
                              const BlitSession *session, int output_index,
                              int cell_width, int cell_height,
                              int *origin_x, int *origin_y)
{
    const BlitPane *pane = session != NULL && session->pane_id[0] != '\0' ?
        find_pane_id(runtime, session->pane_id) : NULL;
    int display_index = display_index_for_output(runtime, output_index);
    BlitCellGeometry geometry;
    int index;

    if (display_index >= 0)
        runtime_display_cell_geometry(runtime, &runtime->displays[display_index],
                                      &geometry);
    else
        blit_cell_geometry_compute(0, 0, cell_width, cell_height, &geometry);
    *origin_x = geometry.origin_x + BLIT_SURFACE_INSET_PX;
    *origin_y = geometry.origin_y + BLIT_SURFACE_INSET_PX;
    if (pane != NULL) {
        /* Pane grids are centred inside their own physical regions. Using
           the enclosing display grid here would put a 22-row pane at 1056px
           on a 1080px physical half and make its first row cross the hinge. */
        *origin_x = pane->pixel_grid_origin_x + BLIT_SURFACE_INSET_PX;
        *origin_y = pane->pixel_grid_origin_y + BLIT_SURFACE_INSET_PX;
        return;
    }
    for (index = 0; index < BLIT_MAX_SESSIONS; ++index) {
        BlitSurface *other = runtime->surfaces[index];
        BlitSession *owner;
        if (other == NULL || !other->used)
            continue;
        if (other == surface)
            return;
        owner = find_session_id(runtime, other->owner_session_id);
        if (owner == NULL || owner->pane_id[0] != '\0')
            continue;
        if (!surface_targets_output(runtime, other, output_index))
            continue;
        *origin_y += other->height * cell_height + BLIT_SURFACE_INSET_PX;
    }
}

static void finish_render_diagnostics(BlitRuntime *runtime,
                                      uint64_t diagnostic_render_started,
                                      uint64_t render_waited)
{
    uint64_t now = monotonic_us();
    uint64_t elapsed = now - diagnostic_render_started;
    double milliseconds = (double)elapsed / 1000.0;
    double own = (double)own_time_us(elapsed, render_waited, own_time_waited_us()) / 1000.0;

    if (own > runtime->own.window_render_ms)
        runtime->own.window_render_ms = own;
    runtime->diagnostic_last_render_ms = milliseconds;
    if (milliseconds > runtime->diagnostic_max_render_ms)
        runtime->diagnostic_max_render_ms = milliseconds;
    if (milliseconds > runtime->diagnostic_frame_rate_window_max_render_ms)
        runtime->diagnostic_frame_rate_window_max_render_ms = milliseconds;
    runtime->diagnostic_frame_rate_last_us = now;
    if (runtime->diagnostic_frame_rate_last_us >=
            runtime->diagnostic_frame_rate_started_us &&
        runtime->diagnostic_frame_rate_last_us -
            runtime->diagnostic_frame_rate_started_us >= 500000ULL) {
        unsigned long long missed = diagnostic_missed_deadlines(runtime);
        uint64_t window_elapsed = runtime->diagnostic_frame_rate_last_us -
            runtime->diagnostic_frame_rate_started_us;
        runtime->diagnostic_frame_rate_hz =
            (double)runtime->diagnostic_frame_rate_frames * 1000000.0 /
            (double)window_elapsed;
        runtime->diagnostic_frame_rate_window_ms = window_elapsed / 1000ULL;
        runtime->diagnostic_frame_rate_last_frames =
            runtime->diagnostic_frame_rate_frames;
        runtime->diagnostic_frame_rate_max_render_ms =
            runtime->diagnostic_frame_rate_window_max_render_ms;
        runtime->diagnostic_frame_rate_missed_deadlines =
            missed >= runtime->diagnostic_frame_rate_window_missed_start ?
            missed - runtime->diagnostic_frame_rate_window_missed_start : 0;
        runtime->own.render_ms = runtime->own.window_render_ms;
        runtime->own.window_render_ms = 0.0;
        runtime->own.window_missed = runtime->own.missed - runtime->own.window_missed_start;
        runtime->own.window_missed_start = runtime->own.missed;
        ++runtime->diagnostic_frame_rate_window_sequence;
        runtime->diagnostic_frame_rate_started_us =
            runtime->diagnostic_frame_rate_last_us;
        runtime->diagnostic_frame_rate_frames = 0;
        runtime->diagnostic_frame_rate_window_missed_start = missed;
        runtime->diagnostic_frame_rate_window_max_render_ms = 0.0;
    }
}

static void record_kms_frame_submission(BlitRuntime *runtime,
                                         uint32_t submitted, uint32_t hud_only)
{
    int i;
    /* The window was incremented on entry to render_outputs. A deferred or
       unchanged attempt is not a presented frame. Count each actual output
       submission in present_calls, and one successful composition in FPS.
       A frame presented only for the performance panel is left out of FPS,
       which the panel shows (ADR 0203); present_calls keeps it. */
    if ((submitted & ~hud_only) == 0 && runtime->diagnostic_frame_rate_frames > 0)
        --runtime->diagnostic_frame_rate_frames;
    for (i = 0; i < runtime->output_count; ++i)
        if (submitted & (1U << i))
            ++runtime->diagnostic_present_calls;
}

typedef struct {
    BlitSurface *surface;
    int cw, ch;
} GraphicsDamageOwner;

static void graphics_stamp_damage(void *owner, const BlitGraphicsStamp *stamp)
{
    GraphicsDamageOwner *d = owner;
    mark_graphics_damage(d->surface, stamp->x, stamp->y, stamp->width,
                          stamp->height, d->cw, d->ch);
}

/* ADR 0213: the blink detector. After each presented frame of a surface it
   is given the scene that frame drew. A picture shown in the frame before
   and absent from this one starts being watched; if the same image, or one
   covering at least half of its rectangle, is shown again within
   BLIT_BLINK_WINDOW_FRAMES presented frames the gap was a blink, and the
   frames it was gone are counted. A picture that never returns was deleted,
   and is not a blink. */
static unsigned int graphics_blink_successor(const BlitGraphicsScene *scene,
                                             unsigned int image_id,
                                             int x, int y, int width, int height)
{
    long long area = (long long)width * height;
    int index;

    for (index = 0; index < scene->count; ++index) {
        const BlitGraphicsStamp *stamp = &scene->items[index];
        long long overlap_x, overlap_y;
        int left = x > stamp->x ? x : stamp->x;
        int top = y > stamp->y ? y : stamp->y;
        int right = x + width < stamp->x + stamp->width ?
            x + width : stamp->x + stamp->width;
        int bottom = y + height < stamp->y + stamp->height ?
            y + height : stamp->y + stamp->height;
        if (stamp->image_id == image_id)
            return image_id;
        overlap_x = right - left;
        overlap_y = bottom - top;
        if (overlap_x > 0 && overlap_y > 0 && overlap_x * overlap_y * 2 >= area)
            return stamp->image_id;
    }
    return 0;
}

/* What removed an image, as the ledger last heard it. */
static void graphics_blink_cause(unsigned long long session_id,
                                 unsigned int image_id, char *out, size_t size)
{
    unsigned long long sequence = graphics_ledger.sequence;
    unsigned long long oldest = sequence > BLIT_GRAPHICS_LEDGER_ENTRIES ?
        sequence - BLIT_GRAPHICS_LEDGER_ENTRIES + 1 : 1;

    snprintf(out, size, "unknown");
    for (; sequence >= oldest && sequence > 0; --sequence) {
        const BlitGraphicsLedgerEntry *entry = &graphics_ledger.entries[
            sequence % BLIT_GRAPHICS_LEDGER_ENTRIES];
        if (entry->session == session_id && entry->image_id == image_id &&
            (entry->kind == BLIT_LEDGER_DELETE || entry->kind == BLIT_LEDGER_FREE ||
             entry->kind == BLIT_LEDGER_RESET)) {
            snprintf(out, size, "%s", entry->reason);
            return;
        }
    }
}

static void graphics_blink_present(BlitSurface *surface, const BlitSession *session,
                                   int output, const BlitGraphicsScene *scene)
{
    int index, other;

    for (index = 0; index < BLIT_BLINK_TRACKS; ++index) {
        BlitBlinkTrack *track = &surface->blink_track[index];
        unsigned int back;
        if (!track->used)
            continue;
        back = graphics_blink_successor(scene, track->image_id, track->x,
                                        track->y, track->width, track->height);
        if (back != 0) {
            BlitGraphicsLedgerEntry *entry;
            char reason[48];
            snprintf(reason, sizeof(reason), back == track->image_id ?
                     "%.30s;returned" : "%.24s;successor=%u",
                     track->reason, back);
            entry = graphics_ledger_append(BLIT_LEDGER_BLINK, session->id, output,
                                           track->image_id, 0, reason);
            entry->frames = track->frames;
            graphics_ledger_rect(entry, session->terminal_cell_width,
                                 session->terminal_cell_height, track->x,
                                 track->y, track->width, track->height);
            ++graphics_ledger.blink_events;
            graphics_ledger.blink_frames += (unsigned long long)track->frames;
            track->used = 0;
        } else if (++track->frames > BLIT_BLINK_WINDOW_FRAMES) {
            track->used = 0;
        }
    }
    for (index = 0; surface->blink_shown_valid && index < surface->blink_shown_count;
         ++index) {
        const BlitBlinkShown *was = &surface->blink_shown[index];
        BlitBlinkTrack *free_track = NULL;
        int tracked = 0;
        for (other = 0; other < index; ++other)
            if (surface->blink_shown[other].image_id == was->image_id)
                tracked = 1;
        for (other = 0; !tracked && other < BLIT_BLINK_TRACKS; ++other) {
            if (surface->blink_track[other].used &&
                surface->blink_track[other].image_id == was->image_id)
                tracked = 1;
            else if (!surface->blink_track[other].used && free_track == NULL)
                free_track = &surface->blink_track[other];
        }
        if (tracked || free_track == NULL ||
            graphics_blink_successor(scene, was->image_id, was->x, was->y,
                                     was->width, was->height) != 0)
            continue;
        free_track->used = 1;
        free_track->image_id = was->image_id;
        free_track->x = was->x;
        free_track->y = was->y;
        free_track->width = was->width;
        free_track->height = was->height;
        free_track->frames = 1;
        graphics_blink_cause(session->id, was->image_id, free_track->reason,
                             sizeof(free_track->reason));
    }
    if (scene->count > surface->blink_shown_capacity) {
        int capacity = surface->blink_shown_capacity > 0 ? surface->blink_shown_capacity : 16;
        BlitBlinkShown *grown;
        while (capacity < scene->count) capacity *= 2;
        grown = (BlitBlinkShown *)realloc(surface->blink_shown,
                                          (size_t)capacity * sizeof(*grown));
        if (grown == NULL) {
            /* Nothing remembered: the next frame starts watching afresh. */
            surface->blink_shown_valid = 0;
            surface->blink_shown_count = 0;
            return;
        }
        surface->blink_shown = grown;
        surface->blink_shown_capacity = capacity;
    }
    surface->blink_shown_count = scene->count;
    for (index = 0; index < scene->count; ++index) {
        surface->blink_shown[index].image_id = scene->items[index].image_id;
        surface->blink_shown[index].x = scene->items[index].x;
        surface->blink_shown[index].y = scene->items[index].y;
        surface->blink_shown[index].width = scene->items[index].width;
        surface->blink_shown[index].height = scene->items[index].height;
    }
    surface->blink_shown_valid = 1;
}

static void prepare_graphics_damage(BlitRuntime *runtime, BlitFramePlan *plan)
{
    int i;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->surfaces[i]) runtime->surfaces[i]->graphics_damage_prepared = 0;
    for (i = 0; i < plan->surface_count; ++i) {
        BlitSurface *v = find_surface_id(runtime, plan->surfaces[i].surface_id);
        BlitSession *s, *source;
        GraphicsDamageOwner damage;
        int changed;
        if (!v || v->revision != plan->surfaces[i].surface_revision || v->frame_open) continue;
        s = find_session_id(runtime, v->owner_session_id);
        if (!s || s->terminal_synchronized) continue;
        source = hibr_render_source(runtime, s);
        if (!source) source = s;
        blit_graphics_scene_build(&v->graphics_prepared, source->graphics,
                                  source->graphics_count);
        damage.surface = v;
        damage.cw = runtime_terminal_cell_width(runtime);
        damage.ch = runtime_terminal_cell_height(runtime);
        if (!v->graphics_presented.valid) {
            mark_surface_full_damage(v);
        } else {
            changed = blit_graphics_scene_delta(&v->graphics_presented,
                &v->graphics_prepared, graphics_stamp_damage, &damage);
            if (changed && !v->damage_valid) mark_surface_damage(v, 0, 0);
        }
        v->graphics_damage_prepared = 1;
        plan->surfaces[i].damage_valid = v->damage_valid;
        plan->surfaces[i].damage_x = v->damage_x;
        plan->surfaces[i].damage_y = v->damage_y;
        plan->surfaces[i].damage_width = v->damage_width;
        plan->surfaces[i].damage_height = v->damage_height;
    }
}

static void render_outputs(BlitRuntime *runtime, const BlitFramePlan *input_plan,
                           uint32_t output_mask, int hold_scene)
{
    BlitFramePlan prepared_plan = *input_plan;
    uint64_t diagnostic_render_started = monotonic_us();
    uint64_t render_waited = own_time_waited_us();
    BlitKmsSurfaceView views[BLIT_MAX_SESSIONS];
    BlitKmsOverlay kms_overlays[BLIT_MAX_OVERLAYS];
    int damage_consumed[BLIT_MAX_SESSIONS];
    int synchronized_drawn[BLIT_MAX_SESSIONS];
    int view_output[BLIT_MAX_SESSIONS];
    int view_count = 0;
    int kms_overlay_count = 0;
    uint64_t kms_present_started;
    double kms_present_ms;
    uint32_t kms_submitted_output_mask = 0;
    uint32_t kms_deferred_output_mask = 0;
    unsigned long long hud_frames[BLIT_MAX_DISPLAYS];
    uint32_t hud_only_mask = 0;
    int surface_index;
    int overlay_index;
    unsigned long long visual_revision;

    if (runtime->render_last_us != 0) {
        double gap = (double)(diagnostic_render_started -
                              runtime->render_last_us) / 1000.0;
        runtime->diagnostic_last_frame_gap_ms = gap;
        if (gap > runtime->diagnostic_max_frame_gap_ms)
            runtime->diagnostic_max_frame_gap_ms = gap;
    }
    ++runtime->diagnostic_frames;
    if (runtime->diagnostic_frame_rate_started_us == 0) {
        runtime->diagnostic_frame_rate_started_us = diagnostic_render_started;
        runtime->diagnostic_frame_rate_window_missed_start =
            diagnostic_missed_deadlines(runtime);
        runtime->diagnostic_frame_rate_window_max_render_ms = 0.0;
    }
    ++runtime->diagnostic_frame_rate_frames;

    /* Shared preparation is real frame work: include it in the aggregate
       rather than reporting only the compositor's drawing. */
    prepare_graphics_damage(runtime, &prepared_plan);

    visual_revision = runtime->effects_revision ^ runtime->next_overlay_id;
    memset(damage_consumed, 0, sizeof(damage_consumed));
    memset(synchronized_drawn, 0, sizeof(synchronized_drawn));
    memset(kms_overlays, 0, sizeof(kms_overlays));
    for (overlay_index = 0; overlay_index < BLIT_MAX_OVERLAYS;
         ++overlay_index) {
        BlitOverlay *overlay = &runtime->overlays[overlay_index];
        if (!overlay->used || kms_overlay_count >= BLIT_MAX_OVERLAYS)
            continue;
        kms_overlays[kms_overlay_count].display_id = strtoull(
            overlay->display_id +
                (strncmp(overlay->display_id, "display-", 8) == 0 ? 8 : 0),
            NULL, 10);
        kms_overlays[kms_overlay_count].x = overlay->x;
        kms_overlays[kms_overlay_count].y = overlay->y;
        kms_overlays[kms_overlay_count].width = overlay->width;
        kms_overlays[kms_overlay_count].height = overlay->height;
        kms_overlays[kms_overlay_count].color = overlay->color;
        kms_overlays[kms_overlay_count].opacity = overlay->opacity;
        visual_revision ^= overlay->id * 11400714819323198485ULL;
        visual_revision ^= overlay->revision +
            ((unsigned long long)overlay->opacity << 32);
        ++kms_overlay_count;
    }
    for (surface_index = 0; surface_index < BLIT_MAX_SESSIONS &&
         view_count < BLIT_MAX_SESSIONS; ++surface_index) {
        BlitSurface *surface = runtime->surfaces[surface_index];
        BlitSession *session;
        BlitSession *render_source;
        BlitPane *pane;
        int output_index_for_surface = 0;
        if (surface == NULL || !surface->used) continue;
        session = find_session_id(runtime, surface->owner_session_id);
        if (session == NULL) continue;
        render_source = hibr_render_source(runtime, session);
        if (render_source == NULL)
            render_source = session;
        pane = find_pane_id(runtime, session->pane_id);
        if (session->display_id[0] != '\0') {
            for (output_index_for_surface = 0;
                 output_index_for_surface < runtime->output_count;
                 ++output_index_for_surface) {
                char display_id[128];
                snprintf(display_id, sizeof(display_id), "display-%llu",
                         runtime->outputs[output_index_for_surface].display_id);
                if (strcmp(display_id, session->display_id) == 0) break;
            }
            if (output_index_for_surface >= runtime->output_count) continue;
        }
        memset(&views[view_count], 0, sizeof(views[view_count]));
        views[view_count].surface_id = surface->id;
        views[view_count].surface_revision = surface->revision;
        views[view_count].display_id = runtime->outputs[output_index_for_surface].display_id;
        {
            int origin_x;
            int origin_y;
            surface_origin_px(runtime, surface, session,
                              output_index_for_surface,
                              runtime_terminal_cell_width(runtime),
                              runtime_terminal_cell_height(runtime),
                              &origin_x, &origin_y);
            views[view_count].origin_x = origin_x;
            views[view_count].origin_y = origin_y;
        }
        views[view_count].cell_width =
            runtime_terminal_cell_width(runtime);
        views[view_count].cell_height =
            runtime_terminal_cell_height(runtime);
        views[view_count].columns = surface->width;
        views[view_count].rows = surface->height;
        views[view_count].grid = surface->rows;
        views[view_count].cursor_x = surface->cursor_x;
        views[view_count].cursor_y = surface->cursor_y;
        views[view_count].cursor_visible = surface->cursor_visible;
        views[view_count].cursor_style = surface->cursor_style;
        views[view_count].damage_valid = surface->damage_valid;
        views[view_count].damage_x = surface->damage_x;
        views[view_count].damage_y = surface->damage_y;
        views[view_count].damage_width = surface->damage_width;
        views[view_count].damage_height = surface->damage_height;
        views[view_count].damage_consumed =
            &damage_consumed[view_count];
        views[view_count].synchronized_drawn =
            &synchronized_drawn[view_count];
        view_output[view_count] = output_index_for_surface;
        /* Synchronized output retains its last presented frame.  The view
           is submitted so the output's view count does not move -- a
           count change is a full redraw, which clears the frame being
           held -- and blit_kms_present leaves its pixels alone. */
        views[view_count].synchronized = session->terminal_synchronized;
        views[view_count].default_foreground =
            session_default_foreground(render_source);
        views[view_count].default_background =
            session_default_background(render_source);
        views[view_count].graphics = render_source->graphics;
        views[view_count].graphics_count = render_source->graphics_count;
        /* Per-surface identity avoids redrawing unrelated panes. Shared
           descriptor preparation covers graphics-only mutations even
           when the producer changed no terminal cell/revision. */
        views[view_count].graphics_signature =
            surface->graphics_damage_prepared ?
                surface->graphics_prepared.signature :
                graphics_scene_signature(runtime, output_index_for_surface);
        views[view_count].graphics_damage_complete = surface->graphics_damage_prepared;
        views[view_count].glyph_view = session_glyph_view(render_source);
        if (pane != NULL) {
            views[view_count].effects = pane_effect_set(runtime, pane);
            views[view_count].effect_x = pane->pixel_region_x;
            views[view_count].effect_y = pane->pixel_region_y;
            views[view_count].effect_width = pane->pixel_region_width;
            views[view_count].effect_height = pane->pixel_region_height;
        }
        ++view_count;
    }
    for (surface_index = 0; runtime->hud_enabled && surface_index < runtime->output_count &&
         surface_index < BLIT_MAX_DISPLAYS; ++surface_index)
        hud_frames[surface_index] = blit_kms_hud_frames(
            runtime->kms, display_index_for_output(runtime, surface_index));
    kms_present_started = monotonic_us();
    if (blit_kms_present(runtime->kms, views, view_count,
                         runtime->pointer_x, runtime->pointer_y,
                         runtime->pointer_valid && !runtime->pointer_hidden,
                         output_mask,
                         kms_overlays, kms_overlay_count,
                         visual_revision,
                         hold_scene,
                         runtime->screenshot_requested_mask,
                         &kms_submitted_output_mask,
                         &kms_deferred_output_mask) < 0)
        fprintf(stderr, "blit: direct KMS present failed\n");
    /* ADR 0223: a dmabuf frame drawn in what was just presented frees the
       one before it. */
    frame_dmabuf_presented(runtime);
    kms_present_ms = (double)(monotonic_us() - kms_present_started) /
        1000.0;
    /* ADR 0213: the ledger counts frames per output, and knows which display
       each is, so a session's events carry the frame they happened in. */
    graphics_ledger.output_count = runtime->output_count < BLIT_MAX_DISPLAYS ?
        runtime->output_count : BLIT_MAX_DISPLAYS;
    for (surface_index = 0; surface_index < graphics_ledger.output_count;
         ++surface_index) {
        graphics_ledger.display_ids[surface_index] =
            runtime->outputs[surface_index].display_id;
        if (kms_submitted_output_mask & (1U << surface_index))
            ++graphics_ledger.present_frames[surface_index];
    }
    runtime->kms_retry_outputs |= kms_deferred_output_mask;
    runtime->kms_retry_outputs &= ~kms_submitted_output_mask;
    /* A capture asks for one frame: once it is submitted the request
       waits for its flip. Forcing every later frame too kept a flip
       pending at each check whenever frames came slower than their
       deadline, and the capture was never answered. */
    runtime->screenshot_requested_mask &= ~kms_submitted_output_mask;
    runtime->diagnostic_last_kms_present_ms = kms_present_ms;
    if (kms_present_ms > runtime->diagnostic_max_kms_present_ms)
        runtime->diagnostic_max_kms_present_ms = kms_present_ms;
    {
        char detail[768];
        size_t detail_used = 0;
        int trace_view_count = view_count < 4 ? view_count : 4;
        int trace_view;
        int written;

        written = snprintf(detail, sizeof(detail),
                           "backend=kms path=direct-kms output_mask=0x%x "
                           "submitted_mask=0x%x deferred_mask=0x%x "
                           "views=%d overlays=%d present_ms=%.3f "
                           "pointer=%.1f,%.1f valid=%d hold_scene=%d",
                           output_mask, kms_submitted_output_mask,
                           kms_deferred_output_mask, view_count,
                           kms_overlay_count, kms_present_ms,
                           runtime->pointer_x, runtime->pointer_y,
                           runtime->pointer_valid, hold_scene);
        if (written > 0)
            detail_used = (size_t)written < sizeof(detail) ?
                (size_t)written : sizeof(detail) - 1;
        for (trace_view = 0; trace_view < trace_view_count &&
             detail_used + 96 < sizeof(detail); ++trace_view) {
            const BlitKmsSurfaceView *view = &views[trace_view];
            written = snprintf(detail + detail_used,
                               sizeof(detail) - detail_used,
                               " view%d=surface-%llu/rev-%llu/"
                               "damage-%d,%d,%dx%d/%d/"
                               "cursor-%d,%d,%d/sync-%d",
                               trace_view, view->surface_id,
                               view->surface_revision,
                               view->damage_x, view->damage_y,
                               view->damage_width, view->damage_height,
                               view->damage_valid, view->cursor_x,
                               view->cursor_y, view->cursor_visible,
                               view->synchronized);
            if (written > 0)
                detail_used += (size_t)written <
                    sizeof(detail) - detail_used ?
                    (size_t)written : sizeof(detail) - detail_used - 1;
        }
        diagnostic_trace(runtime, "render_path", detail);
    }
    for (surface_index = 0; surface_index < view_count; ++surface_index)
        if (damage_consumed[surface_index]) {
            BlitSurface *surface = find_surface_id(
                runtime, views[surface_index].surface_id);
            /* ADR 0213: a synchronized view is held, unless the frame was a
               whole redraw, which draws it as it is now -- then the blink
               detector is shown that, built from the live pictures. */
            if (surface != NULL && views[surface_index].synchronized &&
                synchronized_drawn[surface_index]) {
                BlitSession *held = find_session_id(runtime, surface->owner_session_id);
                if (held != NULL) {
                    BlitSession *source = hibr_render_source(runtime, held);
                    static BlitGraphicsScene live;
                    ++graphics_ledger.synchronized_live_draws;
                    blit_graphics_scene_build(&live,
                        (source != NULL ? source : held)->graphics,
                        (source != NULL ? source : held)->graphics_count);
                    graphics_blink_present(surface, held, view_output[surface_index], &live);
                }
            }
            if (surface != NULL && !views[surface_index].synchronized) {
                BlitSession *session = find_session_id(
                    runtime, surface->owner_session_id);
                if (session != NULL) {
                    /* The scene the frame drew: the prepared one, or, for a
                       surface the plan did not carry, the live pictures. */
                    static BlitGraphicsScene shown;
                    const BlitGraphicsScene *scene = &surface->graphics_prepared;
                    if (!surface->graphics_damage_prepared) {
                        BlitSession *source = hibr_render_source(runtime, session);
                        blit_graphics_scene_build(&shown,
                            (source != NULL ? source : session)->graphics,
                            (source != NULL ? source : session)->graphics_count);
                        scene = &shown;
                    }
                    graphics_blink_present(surface, session,
                                           view_output[surface_index], scene);
                    /* ADR 0226: what the frame drew was shown now. */
                    {
                        BlitSession *source = hibr_render_source(runtime, session);
                        graphics_stamp_shown(source != NULL ? source : session);
                    }
                }
                consume_surface_damage(runtime, surface);
                surface->cursor_presented = cursor_drawn(surface,
                    views[surface_index].cursor_x, views[surface_index].cursor_y,
                    views[surface_index].cursor_visible,
                    views[surface_index].cursor_style);
                if (surface->graphics_damage_prepared)
                    blit_graphics_scene_assign(&surface->graphics_presented,
                                               &surface->graphics_prepared);
                surface->presented_revision =
                    views[surface_index].surface_revision;
                if (session != NULL)
                    session->terminal_frame_batch = 0;
            }
        }
    for (surface_index = 0; surface_index < runtime->output_count;
         ++surface_index)
        if (!hold_scene && (kms_submitted_output_mask & (1U << surface_index)) &&
            runtime->pixel_frames_pending[surface_index] > 0)
            --runtime->pixel_frames_pending[surface_index];
    /* Retain pointer damage for outputs whose refresh deadline has not
       arrived yet. A single global clear used to lose the cursor on a
       differently phased secondary output. */
    runtime->pointer_dirty_outputs &= ~kms_submitted_output_mask;
    runtime->pointer_dirty = runtime->pointer_dirty_outputs != 0;
    for (surface_index = 0; runtime->hud_enabled && surface_index < runtime->output_count &&
         surface_index < BLIT_MAX_DISPLAYS; ++surface_index) {
        int display_index = display_index_for_output(runtime, surface_index);
        if (blit_kms_hud_frames(runtime->kms, display_index) != hud_frames[surface_index])
            hud_only_mask |= 1U << surface_index;
    }
    record_kms_frame_submission(runtime, kms_submitted_output_mask, hud_only_mask);
    finish_render_diagnostics(runtime, diagnostic_render_started, render_waited);
}

#endif
