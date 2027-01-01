#define _GNU_SOURCE
#include "blit_kms.h"
#include "blit_font.h"
/* ADR 0181: the GLES compositor is part of the native backend's unit. */
#include "blit_gles.c"
#include "blit_raster.h"
#include "blit_damage.h"
#include "blit_ink.h"
#include "blit_cell_word.h"
#include "blit_control_glyphs.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <linux/netlink.h>
#include <libdrm/drm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define KMS_MAX_OUTPUTS 16
#define KMS_MAX_VIEWS 64
#define KMS_MAX_MODES BLIT_KMS_MAX_MODES
#define KMS_FONT_W 8
#define KMS_FONT_H 8
#define KMS_POINTER_W BLIT_POINTER_MAX
#define KMS_POINTER_H BLIT_POINTER_MAX
/* The rectangles kept under translucent layers: the server's sixteen
   overlays (BLIT_MAX_OVERLAYS) and the panel. */
#define KMS_MAX_UNDER 17
#define KMS_WHITE 0xbed2beU
#define KMS_ATTR_WIDE 16
#define KMS_ATTR_CONTINUATION 32
#define KMS_ATTR_CONCEAL 64
#define KMS_ATTR_ITALIC 128
#define KMS_ATTR_FRAMED 2048
/* The server's framing field (BLIT_FRAMED_KIND: 0 thin, 1 thick, 2 the
   Slate bar, 3 its old dark twin, 4 the bottom rule) as
   blit_window_framed_bands' kind, which is the SGR 51 sub-parameter: 1, 3,
   2, 2, 5. */
#define KMS_FRAMED_KIND(attr) ("\1\3\2\2\5\6\7\1"[((attr) >> 12) & 7U])
/* ADR 0237: a pressed key's cell (51:7) draws its glyph one pixel lower. */
#define KMS_FRAMED_PRESSED(attr) (((attr) & KMS_ATTR_FRAMED) && (((attr) >> 12) & 7U) == 6U)
/* ADR 0211: the server's shadow field, SGR 66's kind (three bits) and its
   width bit. */
#define KMS_ATTR_SHADOW_SHIFT 16
#define KMS_ATTR_SHADOW (7U << KMS_ATTR_SHADOW_SHIFT)
#define KMS_ATTR_SHADOW_THICK (1U << 19)
#define KMS_ATTR_SHADOW_FLUSH (1U << 20)
/* ADR 0221: the server's icon pen field (SGR 68), BlitRasterIconPen's values. */
#define KMS_ICON_PEN(attr) ((int)(((attr) >> 21) & 3U))
/* Gitea #212: the cell's face, a registry face's number (0 the primary),
   in the attributes' bits 23-29 (blit_server.c, BLIT_ATTR_FACE). */
#define KMS_FACE(attr) ((int)(((attr) >> 23) & 0x7fU))

typedef struct {
    uint32_t fb;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
    void *map;
    /* One byte a row: set where this buffer no longer shows the RAM scene
       (#235). NULL: not kept, every row is copied. */
    unsigned char *stale;
} KmsBuffer;

typedef struct KmsGlesResources KmsGlesResources;

typedef struct {
    BlitKmsDisplayInfo info;
    /* ADR 0181 GLES compositor. A GBM buffer is held from submission until
       the flip that replaces it completes: next is drawn, pending is
       flipping, shown is on the panel. */
    BlitGlesTarget *gles_target;
    BlitKms *owner;
    BlitGlesScene *gles_scene;
    int gles_scene_fresh;
    /* The RAM scene missed GPU-composed frames; the next CPU frame is full. */
    int cpu_scene_stale;
    void *gles_next_bo, *gles_pending_bo, *gles_shown_bo;
    uint32_t gles_next_fb, gles_pending_fb, gles_shown_fb;
    unsigned long long generation;
    int allocated;
    uint32_t connector;
    uint32_t crtc;
    drmModeModeInfo mode;
    int mode_count;
    int active_mode;
    BlitKmsMode modes[KMS_MAX_MODES];
    drmModeCrtc *old_crtc;
    KmsBuffer front;
    KmsBuffer back;
    /* Terminal glyphs and graphics are composed into ordinary RAM.  Writing
       individual pixels directly to a mapped dumb buffer is especially slow
       on the fast-changing full-screen terminal workload; a sequential copy
       into the scanout buffer is both faster and remains atomic at page flip. */
    void *scene;
    uint64_t scene_size;
    int flip_pending;
    /* The CRTC's vblank number just after the pending flip was submitted;
       the flip is on time if it completes at that vblank or the next. */
    uint64_t flip_submit_sequence;
    int flip_submit_sequence_valid;
    int flip_submit_phase;  /* ms after the previous vblank, or -1 */
    volatile int flip_done;
    long long flip_started_us;
    int modeset_fallback;
    int initialized;
    /* Last submitted cursor state belongs to this scanout, not the server.
       An unrelated output's deadline must never consume its pending motion. */
    int pointer_state_valid;
    float previous_pointer_x;
    float previous_pointer_y;
    /* The size the pointer was drawn at there: its footprint when the art's
       size has since changed (ADR 0234), so a size change repaints only the
       old and new footprints. */
    int previous_pointer_width;
    int previous_pointer_height;
    int previous_pointer_visible;
    int last_view_count;
    unsigned long long last_visual_revision;
    unsigned long long last_surface_ids[KMS_MAX_VIEWS];
    unsigned long long last_surface_revisions[KMS_MAX_VIEWS];
    unsigned long long last_surface_graphics_signatures[KMS_MAX_VIEWS];
    int last_surface_origin_x[KMS_MAX_VIEWS];
    int last_surface_origin_y[KMS_MAX_VIEWS];
    int last_surface_graphics_valid[KMS_MAX_VIEWS];
    int last_surface_graphics_x[KMS_MAX_VIEWS];
    int last_surface_graphics_y[KMS_MAX_VIEWS];
    int last_surface_graphics_width[KMS_MAX_VIEWS];
    int last_surface_graphics_height[KMS_MAX_VIEWS];
    unsigned char pointer_background[KMS_POINTER_W * KMS_POINTER_H * 4];
    int pointer_background_valid;
    int pointer_background_x;
    int pointer_background_y;
    int pointer_background_width;
    int pointer_background_height;
    int pointer_width;
    int pointer_height;
    BlitFont *font;
    int glyph_clip_active;
    int glyph_clip_x0, glyph_clip_y0, glyph_clip_x1, glyph_clip_y1;
    /* ADR 0245: while a view's cells are drawn, that view's glyph view;
       NULL (the system view) otherwise. */
    const BlitGlyphView *glyph_view;
    long long effects_frame_us;
    /* ADR 0203: the panel as last presented here (width 0: none). */
    int hud_x, hud_y, hud_width, hud_height, hud_translucent;
    unsigned long long hud_revision;
    /* A translucent panel or overlay is blended over the scene, so what
       was under it is kept, as the pointer's background is, and put back
       before the next repaint: blended again over its own last blend it
       would creep to opaque. The overlays did, on every partial frame,
       until they were kept with the panel's. under_count 0: nothing kept. */
    uint32_t *under;
    size_t under_capacity, under_used;
    int under_count;
    struct { int x, y, width, height; size_t offset; } under_rect[KMS_MAX_UNDER];
    /* ADR 0204: pixel zoom, a percentage (100 or 0: none). The views are
       composed at the logical size in `zoom_scene`, at the scanout pitch,
       then enlarged into the physical scene; `zoom_columns` maps each
       physical column to its logical one. While composing, the logical
       area drawn this frame is gathered in zoom_dirty_*. */
    int zoom, zoom_width, zoom_height, zoom_columns_width;
    void *zoom_scene;
    size_t zoom_scene_size;
    int *zoom_columns;
    int zoom_tracking, zoom_dirty_x0, zoom_dirty_y0, zoom_dirty_x1, zoom_dirty_y1;
} KmsOutput;

typedef struct {
    uint32_t id;
    char name[64];
    int mode_count;
    drmModeModeInfo modes[KMS_MAX_MODES];
    int crtc_count;
    uint32_t crtcs[KMS_MAX_OUTPUTS];
} KmsConnector;

typedef struct {
    int valid;
    int count;
    int unknown_count;
    uint32_t unknown[KMS_MAX_OUTPUTS];
    KmsConnector connectors[KMS_MAX_OUTPUTS];
} KmsSnapshot;

typedef struct {
    KmsOutput *output;
    unsigned long long generation;
    int used;
} KmsFlipCookie;

#define KMS_MAX_FLIP_COOKIES 256

struct BlitKms {
    /* ADR 0188: outputs whose next present is due to an animated effect. */
    uint32_t animation_mask;
    int fd;
    int suspended;
    int output_count;
    KmsOutput outputs[KMS_MAX_OUTPUTS];
    int slots[KMS_MAX_OUTPUTS];
    unsigned long long generation;
    unsigned long long inventory_revision;
    KmsFlipCookie flip_cookies[KMS_MAX_FLIP_COOKIES];
    pthread_t monitor_thread;
    pthread_mutex_t monitor_lock;
    int monitor_started;
    int monitor_stop[2];
    int monitor_socket;
    KmsSnapshot snapshot;
    unsigned long long snapshot_revision;
    unsigned long long applied_snapshot_revision;
    /* Gitea #60: the connectors' wished modes, and the snapshot last
       reconciled, for applying a wish between scans. */
    struct { char connector[64]; int width, height; double refresh_hz; } wishes[KMS_MAX_OUTPUTS];
    int wish_count;
    KmsSnapshot reconciled;
    int reconciled_valid;
    unsigned long long monitor_scans;
    double monitor_last_scan_ms;
    char hotplug_error[128];
    BlitFont *font;
    const BlitPointerArt *pointer_art;
    unsigned long long pointer_art_revision;
    int pointer_art_width;
    int pointer_art_height;
    /* ADR 0203: the server's panels, at most one per output. */
    BlitKmsHud huds[KMS_MAX_OUTPUTS];
    int hud_count;
    /* ADR 0062: the 16x16 font for wide cells. */
    BlitFont *wide_font;
    int cell_width_override;
    char screenshot_dir[256];
    unsigned long screenshot_frame;
    unsigned long screenshot_after;
    int screenshot_written;
    /* Outputs already captured (BLIT_KMS_SCREENSHOT_DIR). A frame presents
       only the outputs that changed, so each is captured at its own first
       presentation past the threshold, and the capture is done when every
       output that presents has one (Gitea #166). */
    unsigned int screenshot_done_mask;
    BlitGles *gles;
    KmsGlesResources *gles_resources;
    /* ADR 0226: the picture texture cache's bytes (0: the default). */
    unsigned long long texture_budget;
    int gles_requested;
    void (*phase_hook)(void *ctx, const char *phase);
    void *phase_ctx;
    char gles_error[160];
};

static KmsOutput *kms_output(const BlitKms *kms, int index)
{
    return (KmsOutput *)&kms->outputs[kms->slots[index]];
}

static long long kms_now_us(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000000LL + now.tv_nsec / 1000;
}

/* The CPU time this thread has used. A cost measured on the wall clock
   counts the time the thread was preempted, which is the machine's load,
   not the work's. */
static long long kms_thread_cpu_us(void)
{
    struct timespec now;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return (long long)now.tv_sec * 1000000LL + now.tv_nsec / 1000;
}

static int kms_flip_timeout_ms(void)
{
    const char *timeout_value = getenv("BLIT_KMS_FLIP_TIMEOUT_MS");
    int timeout_ms = 100;
    if (timeout_value != NULL && timeout_value[0] != '\0') {
        int requested = atoi(timeout_value);
        if (requested >= 1 && requested <= 1000)
            timeout_ms = requested;
    }
    return timeout_ms;
}

static void kms_gles_release_bo(BlitKms *kms, KmsOutput *output,
                               void **bo, uint32_t *fb);

static void kms_flip_handler(int fd, unsigned int frame, unsigned int sec,
                             unsigned int usec, void *data)
{
    KmsOutput *output = (KmsOutput *)data;
    (void)fd;
    if (output != NULL) {
        unsigned long long timestamp = (unsigned long long)sec * 1000000ULL + usec;
        if (output->info.flip_completions == 0) {
            output->info.vblank_sequence = frame;
            output->info.vblank_timestamp_us = timestamp;
        } else if (timestamp > output->info.vblank_timestamp_us) {
            uint32_t delta = frame - output->info.vblank_sequence;
            if (delta != 0) {
                output->info.vblank_span_count += delta;
                output->info.vblank_span_us += timestamp - output->info.vblank_timestamp_us;
                output->info.observed_refresh_hz =
                    (double)output->info.vblank_span_count * 1000000.0 /
                    (double)output->info.vblank_span_us;
                output->info.vblank_sequence = frame;
                output->info.vblank_timestamp_us = timestamp;
            }
        }
        ++output->info.flip_completions;
        if (output->flip_submit_sequence_valid) {
            uint32_t after = frame - (uint32_t)output->flip_submit_sequence;
            int late = after >= 2U && after < 0x80000000U;
            if (late) ++output->info.flips_late;
            else ++output->info.flips_on_time;
            if (output->flip_submit_phase >= 0) {
                unsigned *bucket = late ? output->info.flip_phase_late :
                    output->info.flip_phase_on_time;
                ++bucket[output->flip_submit_phase];
            }
        } else if (output->flip_started_us > 0 && output->info.refresh_hz >= 1.0) {
            /* No vblank counter: a flip event's timestamp is the start of
               the new frame's scanout, after the vblank began, so an on-time
               flip can be stamped more than a period after its submission;
               a late one is a whole period later again. */
            long long shown = (long long)timestamp - output->flip_started_us;
            if (shown > (long long)(1500000.0 / output->info.refresh_hz))
                ++output->info.flips_late;
            else
                ++output->info.flips_on_time;
        }
        output->flip_submit_sequence_valid = 0;
        if (output->flip_started_us > 0) {
            long long waited = kms_now_us() - output->flip_started_us;
            if (waited >= 0) {
                output->info.last_flip_ms = (double)waited / 1000.0;
                if (output->info.last_flip_ms > output->info.max_flip_ms)
                    output->info.max_flip_ms = output->info.last_flip_ms;
                output->info.flip_wait_total_us += (unsigned long long)waited;
                ++output->info.flip_waits;
            }
        }
        if (output->gles_pending_bo != NULL && output->owner != NULL) {
            kms_gles_release_bo(output->owner, output, &output->gles_shown_bo,
                                &output->gles_shown_fb);
            output->gles_shown_bo = output->gles_pending_bo;
            output->gles_shown_fb = output->gles_pending_fb;
            output->gles_pending_bo = NULL;
            output->gles_pending_fb = 0;
        }
        output->flip_done = 1;
        output->flip_pending = 0;
        output->flip_started_us = 0;
    }
}

static void kms_flip_event(int fd, unsigned int frame, unsigned int sec,
                            unsigned int usec, void *data)
{
    KmsFlipCookie *cookie = data;
    if (cookie == NULL || !cookie->used) return;
    if (cookie->output->generation == cookie->generation)
        kms_flip_handler(fd, frame, sec, usec, cookie->output);
    cookie->used = 0;
}

static KmsFlipCookie *kms_flip_cookie(BlitKms *kms, KmsOutput *output)
{
    int i;
    for (i = 0; i < KMS_MAX_FLIP_COOKIES; ++i) {
        KmsFlipCookie *cookie = &kms->flip_cookies[i];
        if (cookie->used) continue;
        cookie->used = 1;
        cookie->output = output;
        cookie->generation = output->generation;
        return cookie;
    }
    snprintf(kms->hotplug_error, sizeof(kms->hotplug_error),
             "page_flip_cookie_capacity_exhausted");
    return NULL;
}

static void set_error(char *error, size_t capacity, const char *message)
{
    if (error != NULL && capacity > 0)
        snprintf(error, capacity, "%s", message);
}


static double mode_refresh_hz(const drmModeModeInfo *mode)
{
    double hz;
    /* The kernel rounds vrefresh to an integer for the userspace modeinfo.
       Keep the timing fraction so 59.94 Hz is not advertised as 60.0 Hz. */
    if (mode->clock == 0 || mode->htotal == 0 || mode->vtotal == 0)
        return mode->vrefresh > 0 ? (double)mode->vrefresh : 60.0;
    hz = (double)mode->clock * 1000.0 /
        ((double)mode->htotal * (double)mode->vtotal);
    if (mode->flags & DRM_MODE_FLAG_INTERLACE) hz *= 2.0;
    if (mode->flags & DRM_MODE_FLAG_DBLSCAN) hz /= 2.0;
    if (mode->vscan > 1) hz /= (double)mode->vscan;
    return hz;
}

static int choose_mode(const drmModeConnector *connector);

/* The connector's wished mode's index, or -1 (none, or not listed). */
static int wished_mode(const BlitKms *kms, const char *name, const drmModeModeInfo *modes, int count)
{
    int i, w, best = -1;
    for (w = 0; w < kms->wish_count; ++w)
        if (strcmp(kms->wishes[w].connector, name) == 0) break;
    if (w == kms->wish_count || kms->wishes[w].width <= 0) return -1;
    for (i = 0; i < count; ++i) {
        double hz = mode_refresh_hz(&modes[i]);
        if (modes[i].hdisplay != kms->wishes[w].width || modes[i].vdisplay != kms->wishes[w].height) continue;
        if (kms->wishes[w].refresh_hz > 0) {
            double off = hz - kms->wishes[w].refresh_hz, best_off;
            if (off < 0) off = -off;
            if (off > 0.5) continue;
            best_off = best < 0 ? 1e9 : mode_refresh_hz(&modes[best]) - kms->wishes[w].refresh_hz;
            if (best_off < 0) best_off = -best_off;
            if (off < best_off) best = i;
        } else if (best < 0 || hz > mode_refresh_hz(&modes[best])) {
            best = i;
        }
    }
    return best;
}

static int choose_mode(const drmModeConnector *connector)
{
    int preferred = 0;
    int index;
    int selected;

    for (index = 0; index < connector->count_modes; ++index)
        if (connector->modes[index].type & DRM_MODE_TYPE_PREFERRED) {
            preferred = index;
            break;
        }
    selected = preferred;
    for (index = 0; index < connector->count_modes; ++index) {
        const drmModeModeInfo *candidate = &connector->modes[index];
        const drmModeModeInfo *current = &connector->modes[selected];
        if (candidate->hdisplay == current->hdisplay &&
            candidate->vdisplay == current->vdisplay &&
            candidate->vrefresh > current->vrefresh)
            selected = index;
    }
    return selected;
}

static int make_buffer(int fd, KmsOutput *output, KmsBuffer *buffer)
{
    struct drm_mode_create_dumb create;
    struct drm_mode_map_dumb map;
    memset(&create, 0, sizeof(create));
    create.width = output->mode.hdisplay;
    create.height = output->mode.vdisplay;
    create.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) < 0) return -1;
    buffer->handle = create.handle;
    buffer->pitch = create.pitch;
    buffer->size = create.size;
    if (drmModeAddFB(fd, output->mode.hdisplay, output->mode.vdisplay,
                     24, 32, buffer->pitch, buffer->handle,
                     &buffer->fb) < 0) return -1;
    memset(&map, 0, sizeof(map));
    map.handle = buffer->handle;
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) return -1;
    buffer->map = mmap(NULL, buffer->size, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, map.offset);
    if (buffer->map == MAP_FAILED) {
        buffer->map = NULL;
        return -1;
    }
    memset(buffer->map, 0, buffer->size);
    buffer->stale = malloc(output->mode.vdisplay);
    if (buffer->stale != NULL) memset(buffer->stale, 1, output->mode.vdisplay);
    return 0;
}

static void free_buffer(int fd, KmsBuffer *buffer)
{
    struct drm_mode_destroy_dumb destroy;
    if (buffer->map != NULL) munmap(buffer->map, buffer->size);
    free(buffer->stale);
    if (buffer->fb != 0) drmModeRmFB(fd, buffer->fb);
    memset(&destroy, 0, sizeof(destroy));
    destroy.handle = buffer->handle;
    if (buffer->handle != 0) drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB,
                                      &destroy);
    memset(buffer, 0, sizeof(*buffer));
}

static void swap_buffers(KmsOutput *output)
{
    KmsBuffer temporary = output->front;
    output->front = output->back;
    output->back = temporary;
}

/* After a page-flip, front is the buffer currently scanned out and back is
   the buffer that was displayed one frame earlier.  An incremental frame is
   drawn into back, so it must begin as a complete copy of front.  Copying
   only the previous damage rectangle leaves older pixels everywhere else in
   back; pointer motion and window movement then expose those pixels as
   trails. */
static void copy_front_to_back(KmsOutput *output)
{
    int row;

    if (output == NULL || output->front.map == NULL ||
        output->back.map == NULL)
        return;
    for (row = 0; row < output->mode.vdisplay; ++row)
        memcpy((unsigned char *)output->back.map +
                   (size_t)row * output->back.pitch,
               (const unsigned char *)output->front.map +
                   (size_t)row * output->front.pitch,
               output->mode.hdisplay * sizeof(uint32_t));
}

static int ensure_scene_buffer(KmsOutput *output)
{
    if (output == NULL || output->back.size == 0)
        return 0;
    if (output->scene != NULL && output->scene_size == output->back.size)
        return 1;
    free(output->scene);
    output->scene = calloc(1, (size_t)output->back.size);
    if (output->scene == NULL) {
        output->scene_size = 0;
        return 0;
    }
    output->scene_size = output->back.size;
    output->cpu_scene_stale = 1;    /* an empty one */
    return 1;
}

/* An area of the output's picture was drawn: every write to it says so here.
   While a zoomed output's views are composed (ADR 0204) the area is logical,
   and gathered to be enlarged; otherwise its rows are to be copied to both
   scanout buffers, each when it is next drawn to. */
static void note_drawn(KmsOutput *output, int x0, int y0, int x1, int y1)
{
    if (y0 < 0) y0 = 0;
    if (y1 > output->mode.vdisplay) y1 = output->mode.vdisplay;
    if (x1 <= x0 || y1 <= y0)
        return;
    if (!output->zoom_tracking) {
        if (output->front.stale != NULL) memset(output->front.stale + y0, 1, (size_t)(y1 - y0));
        if (output->back.stale != NULL) memset(output->back.stale + y0, 1, (size_t)(y1 - y0));
        return;
    }
    if (x0 < output->zoom_dirty_x0) output->zoom_dirty_x0 = x0;
    if (y0 < output->zoom_dirty_y0) output->zoom_dirty_y0 = y0;
    if (x1 > output->zoom_dirty_x1) output->zoom_dirty_x1 = x1;
    if (y1 > output->zoom_dirty_y1) output->zoom_dirty_y1 = y1;
}

/* The physical pixels that show the logical rectangle: (x, y) shows
   (x * 100 / zoom, y * 100 / zoom), so its preimage runs from the first
   multiple at or past each edge, and past the last logical row or column
   to the panel's edge. Overlays and damage both go through this, on both
   compositors, so a solid fill and the enlargement land on the same
   pixels. Called with the output's physical mode in place. */
static void zoom_physical_rect(const KmsOutput *output, int *x, int *y, int *width,
                               int *height)
{
    int x0 = (*x * output->zoom + 99) / 100, y0 = (*y * output->zoom + 99) / 100;
    int x1 = ((*x + *width) * output->zoom + 99) / 100;
    int y1 = ((*y + *height) * output->zoom + 99) / 100;
    if (*x + *width >= output->mode.hdisplay * 100 / output->zoom) x1 = output->mode.hdisplay;
    if (*y + *height >= output->mode.vdisplay * 100 / output->zoom) y1 = output->mode.vdisplay;
    *x = x0;
    *y = y0;
    *width = x1 - x0;
    *height = y1 - y0;
}

/* The rows of the scene the back buffer does not show yet. */
static void copy_scene_to_back(KmsOutput *output)
{
    int row;

    if (output == NULL || output->scene == NULL || output->back.map == NULL)
        return;
    for (row = 0; row < output->mode.vdisplay; ++row) {
        if (output->back.stale != NULL) {
            if (!output->back.stale[row]) continue;
            output->back.stale[row] = 0;
        }
        memcpy((unsigned char *)output->back.map +
                   (size_t)row * output->back.pitch,
               (const unsigned char *)output->scene +
                   (size_t)row * output->back.pitch,
               (size_t)output->mode.hdisplay * sizeof(uint32_t));
    }
}

/* ADR 0204: whether this output is zoomed, its logical size and column
   map made current for its mode. Without the memory it is drawn at 100%,
   rather than not at all. */
static int zoom_ready(KmsOutput *output)
{
    int x;
    if (output->zoom <= 100 || output->back.size == 0)
        return 0;
    output->zoom_width = output->mode.hdisplay * 100 / output->zoom;
    output->zoom_height = output->mode.vdisplay * 100 / output->zoom;
    if (output->zoom_width < 1 || output->zoom_height < 1)
        return 0;
    if (output->zoom_scene == NULL || output->zoom_scene_size != output->back.size) {
        free(output->zoom_scene);
        output->zoom_scene = calloc(1, (size_t)output->back.size);
        output->zoom_scene_size = output->zoom_scene != NULL ? output->back.size : 0;
        if (output->zoom_scene == NULL)
            return 0;
    }
    if (output->zoom_columns == NULL || output->zoom_columns_width != output->mode.hdisplay) {
        free(output->zoom_columns);
        output->zoom_columns = malloc((size_t)output->mode.hdisplay * sizeof(int));
        output->zoom_columns_width = output->zoom_columns != NULL ? output->mode.hdisplay : 0;
        if (output->zoom_columns == NULL)
            return 0;
        /* The last physical columns can map one past the logical width,
           which is rounded down: they show its last column. */
        for (x = 0; x < output->mode.hdisplay; ++x)
            output->zoom_columns[x] = x * 100 / output->zoom < output->zoom_width ?
                x * 100 / output->zoom : output->zoom_width - 1;
    }
    return 1;
}

/* Enlarge a logical rectangle into the physical scene, nearest-neighbour:
   physical (x, y) shows logical (x * 100 / zoom, y * 100 / zoom). A row is
   filled once by the column map, and the rows that show the same logical
   row are copies of it. */
static void zoom_enlarge(KmsOutput *output, void *physical, int x, int y, int width,
                         int height)
{
    int row, column, previous = -1;
    zoom_physical_rect(output, &x, &y, &width, &height);
    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > output->mode.hdisplay) width = output->mode.hdisplay - x;
    if (y + height > output->mode.vdisplay) height = output->mode.vdisplay - y;
    note_drawn(output, x, y, x + width, y + height);
    for (row = y; row < y + height && width > 0; ++row) {
        uint32_t *to = (uint32_t *)((unsigned char *)physical + (size_t)row * output->back.pitch);
        const uint32_t *from;
        int logical = row * 100 / output->zoom;
        if (logical >= output->zoom_height) logical = output->zoom_height - 1;
        if (logical == previous) {
            memcpy(to + x, (const uint32_t *)((const unsigned char *)to - output->back.pitch) + x,
                   (size_t)width * 4);
            continue;
        }
        from = (const uint32_t *)((const unsigned char *)output->zoom_scene +
                                  (size_t)logical * output->back.pitch);
        for (column = x; column < x + width; ++column)
            to[column] = from[output->zoom_columns[column]];
        previous = logical;
    }
}

static void fill_rect(KmsOutput *output, int x, int y, int width, int height,
                      uint32_t color)
{
    int row;
    int column;
    int first_x = x < 0 ? 0 : x;
    int first_y = y < 0 ? 0 : y;
    int last_x = x + width;
    int last_y = y + height;
    if (last_x > output->mode.hdisplay) last_x = output->mode.hdisplay;
    if (last_y > output->mode.vdisplay) last_y = output->mode.vdisplay;
    if (first_x >= last_x || first_y >= last_y) return;
    note_drawn(output, first_x, first_y, last_x, last_y);
    for (row = first_y; row < last_y; ++row) {
        uint32_t *pixels = (uint32_t *)((unsigned char *)output->back.map +
                                        row * output->back.pitch);
        if ((color & 0xffU) == ((color >> 8) & 0xffU) &&
            (color & 0xffU) == ((color >> 16) & 0xffU) &&
            (color & 0xffU) == ((color >> 24) & 0xffU)) {
            memset((unsigned char *)pixels + first_x * sizeof(*pixels),
                   (int)(color & 0xffU),
                   (size_t)(last_x - first_x) * sizeof(*pixels));
            continue;
        }
        column = first_x;
        if (((uintptr_t)(pixels + column) & (sizeof(uint64_t) - 1)) != 0) {
            pixels[column] = color;
            ++column;
        }
        {
            uint64_t pair = (uint64_t)color | ((uint64_t)color << 32);
            uint64_t *wide = (uint64_t *)(pixels + column);
            int pairs = (last_x - column) / 2;
            int pair_index;
            for (pair_index = 0; pair_index < pairs; ++pair_index)
                wide[pair_index] = pair;
            column += pairs * 2;
        }
        if (column < last_x)
            pixels[column] = color;
    }
}

static void blend_rect(KmsOutput *output, int x, int y, int width, int height,
                       uint32_t color, unsigned int alpha)
{
    int row;
    int column;
    int first_x = x < 0 ? 0 : x;
    int first_y = y < 0 ? 0 : y;
    int last_x = x + width;
    int last_y = y + height;

    if (alpha >= 255U) {
        fill_rect(output, x, y, width, height, color);
        return;
    }
    if (alpha == 0U)
        return;
    if (last_x > output->mode.hdisplay) last_x = output->mode.hdisplay;
    if (last_y > output->mode.vdisplay) last_y = output->mode.vdisplay;
    if (first_x >= last_x || first_y >= last_y) return;
    note_drawn(output, first_x, first_y, last_x, last_y);
    for (row = first_y; row < last_y; ++row) {
        uint32_t *pixels = (uint32_t *)((unsigned char *)output->back.map +
                                        row * output->back.pitch);
        for (column = first_x; column < last_x; ++column) {
            uint32_t old = pixels[column];
            unsigned int inverse = 255U - alpha;
            unsigned int red = (old >> 16) & 0xffU;
            unsigned int green = (old >> 8) & 0xffU;
            unsigned int blue = old & 0xffU;
            /* Rounded, as the panel's blend and the GLES compositor's:
               truncated, half the channels came out one below. */
            pixels[column] = (((((color >> 16) & 0xffU) * alpha) +
                               red * inverse + 127U) / 255U << 16) |
                (((((color >> 8) & 0xffU) * alpha) +
                  green * inverse + 127U) / 255U << 8) |
                ((((color & 0xffU) * alpha) + blue * inverse + 127U) / 255U);
        }
    }
}

/* ADR 0186: a pane's effects over a rectangle this view has just repainted.
   Only repainted pixels are touched, so an effect is applied once per pixel
   whatever the damage, and nothing outside damage is redone. The blend
   rounds as the GPU's does, so both compositors give the same pixel. */
static void effect_darken(KmsOutput *output, int x, int y, unsigned alpha)
{
    uint32_t *pixel = (uint32_t *)((unsigned char *)output->back.map +
                                   y * output->back.pitch) + x;
    unsigned inverse = 255U - alpha;
    uint32_t old = *pixel;
    *pixel = (((((old >> 16) & 0xffU) * inverse + 127U) / 255U) << 16) |
        (((((old >> 8) & 0xffU) * inverse + 127U) / 255U) << 8) |
        (((old & 0xffU) * inverse + 127U) / 255U);
}

static void apply_view_effects(KmsOutput *output, const BlitKmsSurfaceView *view,
                               int x0, int y0, int x1, int y1)
{
    const BlitEffectSet *set = &view->effects;
    int x, y, radius, corner;
    long long started;
    /* Local effects only: the CPU compositor never draws presentation
       effects (ADR 0187), so scanlines always stay here. */
    if (!blit_effect_set_has(set, BLIT_EFFECT_LOCAL)) return;
    started = kms_thread_cpu_us();
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > output->mode.hdisplay) x1 = output->mode.hdisplay;
    if (y1 > output->mode.vdisplay) y1 = output->mode.vdisplay;
    if (x1 <= x0 || y1 <= y0) return;
    if (set->value[BLIT_EFFECT_SCANLINES] > 0)
        for (y = y0; y < y1; ++y) {
            unsigned alpha = blit_effect_scanline_alpha(set, y - view->effect_y);
            if (alpha)
                for (x = x0; x < x1; ++x) effect_darken(output, x, y, alpha);
        }
    radius = blit_effect_corner_radius(set, view->effect_width, view->effect_height);
    for (corner = 0; radius > 0 && corner < 4; ++corner) {
        int right = corner & 1, bottom = corner >> 1;
        int cx = view->effect_x + (right ? view->effect_width - radius : 0);
        int cy = view->effect_y + (bottom ? view->effect_height - radius : 0);
        int ax0 = cx > x0 ? cx : x0, ay0 = cy > y0 ? cy : y0;
        int ax1 = cx + radius < x1 ? cx + radius : x1;
        int ay1 = cy + radius < y1 ? cy + radius : y1;
        for (y = ay0; y < ay1; ++y)
            for (x = ax0; x < ax1; ++x) {
                int px = x - cx, py = y - cy;
                unsigned char coverage = blit_effect_corner_coverage(radius,
                    right ? radius - 1 - px : px, bottom ? radius - 1 - py : py);
                if (coverage) effect_darken(output, x, y, coverage);
            }
    }
    output->effects_frame_us += kms_thread_cpu_us() - started;
}

/* ADR 0203: this output's panel, or NULL. */
static const BlitKmsHud *output_hud(const BlitKms *kms, const KmsOutput *output)
{
    int i;
    for (i = 0; i < kms->hud_count; ++i)
        if (kms->huds[i].display_id == output->info.id && kms->huds[i].rgba != NULL &&
            kms->huds[i].width > 0 && kms->huds[i].height > 0)
            return &kms->huds[i];
    return NULL;
}

/* Whether the panel stands where it last stood: anything else uncovers
   pixels only a full repaint restores. */
static int output_hud_in_place(const KmsOutput *output, const BlitKmsHud *hud)
{
    if (hud == NULL)
        return output->hud_width == 0;
    return hud->x == output->hud_x && hud->y == output->hud_y &&
        hud->width == output->hud_width && hud->height == output->hud_height &&
        hud->translucent == output->hud_translucent;
}

static void remember_output_hud(KmsOutput *output, const BlitKmsHud *hud)
{
    output->hud_x = hud ? hud->x : 0;
    output->hud_y = hud ? hud->y : 0;
    output->hud_width = hud ? hud->width : 0;
    output->hud_height = hud ? hud->height : 0;
    output->hud_translucent = hud ? hud->translucent : 0;
    output->hud_revision = hud ? hud->revision : 0;
}

/* Keep the scene under one translucent layer, before any is drawn: every
   rectangle kept is then the scene itself, so where two overlap they hold
   the same pixels and put back in any order. Without the memory the layer
   is still drawn, and only that one can creep. */
static void save_under(KmsOutput *output, int x, int y, int width, int height)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + width, y1 = y + height, row;
    size_t bytes;
    if (x1 > output->mode.hdisplay) x1 = output->mode.hdisplay;
    if (y1 > output->mode.vdisplay) y1 = output->mode.vdisplay;
    if (x0 >= x1 || y0 >= y1 || output->under_count >= KMS_MAX_UNDER)
        return;
    bytes = (size_t)(x1 - x0) * (size_t)(y1 - y0) * 4;
    if (output->under_used + bytes > output->under_capacity) {
        uint32_t *under = realloc(output->under, output->under_used + bytes);
        if (under == NULL)
            return;
        output->under = under;
        output->under_capacity = output->under_used + bytes;
    }
    for (row = y0; row < y1; ++row)
        memcpy((unsigned char *)output->under + output->under_used +
                   (size_t)(row - y0) * (size_t)(x1 - x0) * 4,
               (const unsigned char *)output->back.map + (size_t)row * output->back.pitch +
                   (size_t)x0 * 4, (size_t)(x1 - x0) * 4);
    output->under_rect[output->under_count].x = x0;
    output->under_rect[output->under_count].y = y0;
    output->under_rect[output->under_count].width = x1 - x0;
    output->under_rect[output->under_count].height = y1 - y0;
    output->under_rect[output->under_count].offset = output->under_used;
    output->under_used += bytes;
    ++output->under_count;
}

/* Put it all back, after the pointer's background and before anything is
   drawn: the cells repainted this frame then land on the real scene. */
static void restore_under(KmsOutput *output)
{
    int i, row;
    for (i = 0; i < output->under_count; ++i) {
        note_drawn(output, output->under_rect[i].x, output->under_rect[i].y,
                   output->under_rect[i].x + output->under_rect[i].width,
                   output->under_rect[i].y + output->under_rect[i].height);
        for (row = 0; row < output->under_rect[i].height; ++row)
            memcpy((unsigned char *)output->back.map +
                       (size_t)(output->under_rect[i].y + row) * output->back.pitch +
                       (size_t)output->under_rect[i].x * 4,
                   (const unsigned char *)output->under + output->under_rect[i].offset +
                       (size_t)row * (size_t)output->under_rect[i].width * 4,
                   (size_t)output->under_rect[i].width * 4);
    }
    output->under_count = 0;
    output->under_used = 0;
}

/* Opaque pixels are copied; the others blended over what is there, as
   (src * a + dst * (255 - a) + 127) / 255 -- the division exact as a
   multiply and shift over this whole range -- which is what the GLES
   compositor's blend gives too. A panel's translucent pixels come in two
   colours (background, graph fill), so each gets a table of its blend over
   every channel value, made when the colour is first met in a frame. */
static void draw_kms_hud(KmsOutput *output, const BlitKmsHud *hud)
{
    unsigned char table[2][3][256];
    uint32_t key[2] = {0, 0};
    int x0 = hud->x < 0 ? 0 : hud->x, y0 = hud->y < 0 ? 0 : hud->y;
    int x1 = hud->x + hud->width, y1 = hud->y + hud->height, x, y, made = 0, next = 0;
    if (x1 > output->mode.hdisplay) x1 = output->mode.hdisplay;
    if (y1 > output->mode.vdisplay) y1 = output->mode.vdisplay;
    note_drawn(output, x0, y0, x1, y1);
    for (y = y0; y < y1; ++y) {
        uint32_t *row = (uint32_t *)((unsigned char *)output->back.map +
                                     (size_t)y * output->back.pitch);
        const unsigned char *rgba = hud->rgba +
            ((size_t)(y - hud->y) * (size_t)hud->width + (size_t)(x0 - hud->x)) * 4;
        for (x = x0; x < x1; ++x, rgba += 4) {
            uint32_t a = rgba[3], colour, d;
            unsigned char (*blend)[256];
            if (a == 255) {
                row[x] = (uint32_t)rgba[0] << 16 | (uint32_t)rgba[1] << 8 | rgba[2];
                continue;
            }
            colour = (uint32_t)rgba[0] | (uint32_t)rgba[1] << 8 |
                (uint32_t)rgba[2] << 16 | a << 24;
            if ((made & 1) && key[0] == colour) {
                blend = table[0];
            } else if ((made & 2) && key[1] == colour) {
                blend = table[1];
            } else {
                int c, i;
                blend = table[next];
                for (c = 0; c < 3; ++c)
                    for (i = 0; i < 256; ++i)
                        blend[c][i] = (unsigned char)(((rgba[c] * a + (uint32_t)i * (255 - a) + 127) *
                                                       0x8081U) >> 23);
                key[next] = colour;
                made |= 1 << next;
                next ^= 1;
            }
            d = row[x];
            row[x] = (uint32_t)blend[0][(d >> 16) & 255] << 16 |
                (uint32_t)blend[1][(d >> 8) & 255] << 8 | blend[2][d & 255];
        }
    }
}

/* Overlays are placed in logical pixels; on a zoomed output each covers
   the physical pixels that show its rectangle. What is under the
   translucent ones is kept first, all of it before the first is drawn. */
static void draw_kms_overlays(KmsOutput *output,
                              const BlitKmsOverlay *overlays,
                              int overlay_count, int zoomed)
{
    int pass, index;

    if (overlays == NULL)
        return;
    for (pass = 0; pass < 2; ++pass)
        for (index = 0; index < overlay_count; ++index) {
            const BlitKmsOverlay *overlay = &overlays[index];
            int x = overlay->x, y = overlay->y;
            int width = overlay->width, height = overlay->height;
            if (overlay->display_id != output->info.id ||
                overlay->width < 1 || overlay->height < 1 ||
                overlay->opacity <= 0)
                continue;
            if (zoomed)
                zoom_physical_rect(output, &x, &y, &width, &height);
            if (pass == 0 && overlay->opacity < 100)
                save_under(output, x, y, width, height);
            else if (pass == 1)
                blend_rect(output, x, y, width, height, overlay->color,
                           (unsigned int)(overlay->opacity * 255 / 100));
        }
}

static uint32_t view_cell_background(const BlitKmsSurfaceView *view,
                                     int row, int column)
{
    const BlitCell *cell = &view->grid[row].cells[column];
    if (cell->attributes & 8)
        return cell->foreground ? cell->foreground - 1 : view->default_foreground;
    return cell->background ? cell->background - 1 : view->default_background;
}

/* The horizontal offset of one glyph row under a slant: `lean` at the top row,
   -`lean` at the bottom, so the glyph stays centred in its cell. Rounded to
   the nearest pixel: truncating toward zero moved only the first and last
   rows at a lean of 1, where most glyphs have no ink, so italic drew as
   plain in 16-pixel cells. */
static int glyph_row_lean(int lean, int row, int rows)
{
    int numerator, denominator;
    if (lean == 0 || rows < 2)
        return 0;
    numerator = lean * (rows - 1 - 2 * row);
    denominator = rows - 1;
    return numerator >= 0 ?
        (2 * numerator + denominator) / (2 * denominator) :
        -((-2 * numerator + denominator) / (2 * denominator));
}

/* `trim` drops that many destination pixels from the right edge, and the
   matching source columns with them, so bold's overstrike gives up its last
   column instead of writing into the next cell. */
static void draw_cell_raster(KmsOutput *output, const BlitFont *font,
                              const BlitRasterGlyph *raster, int x, int y,
                              int cw, int ch, uint32_t color, int lean, int trim)
{
    int row, column;
    if (trim > 0 && raster->format == BLIT_RASTER_RGBA_PREMULTIPLIED) return;
    /* Not only the cell: ink may overhang it, and a slant move it. */
    note_drawn(output, x + raster->ink_offset_x - ch, y + raster->ink_offset_y,
               x + raster->ink_offset_x + raster->width + ch,
               y + raster->ink_offset_y + raster->height);
    for (row = 0; row < raster->height; ++row) {
        int py = y + row + raster->ink_offset_y;
        uint32_t *pixels;
        if (py < 0 || py >= output->mode.vdisplay) continue;
        if (output->glyph_clip_active &&
            (py < output->glyph_clip_y0 || py >= output->glyph_clip_y1)) continue;
        pixels = (uint32_t *)((unsigned char *)output->back.map + py * output->back.pitch);
        for (column = 0; column < raster->width - trim; ++column) {
            int px = x + column + raster->ink_offset_x +
                glyph_row_lean(lean, row + raster->ink_offset_y, ch);
            if (output->glyph_clip_active &&
                (px < output->glyph_clip_x0 || px >= output->glyph_clip_x1)) continue;
            if (px >= 0 && px < output->mode.hdisplay)
                pixels[px] = font->raster_blend(raster, column, row, color, pixels[px]);
        }
    }
}

/* `bold` asks the raster for the glyph a bold cell draws (ADR 0240); the
   overstrike itself is the caller's second draw, one pixel right. */
static void draw_glyph(KmsOutput *output, const BlitFont *font,
                       uint32_t codepoint, int x, int y, int cw, int ch,
                       uint32_t color, int lean, int trim, int pen, int bold, int face)
{
    int glyph_row;
    int glyph_column;
    size_t glyph;
    int font_width = font != NULL && font->data ? font->width : 5;
    int font_height = font != NULL && font->data ? font->height : 7;
    if (font && font->raster_get && font->raster_blend) {
        BlitRasterGlyph raster;
        int columns = cw > font->raster_cell_width ? 2 : 1;
        if (font->raster_get(font->raster_state, codepoint, columns, pen, bold, face, output->glyph_view, &raster)) {
            draw_cell_raster(output, font, &raster, x, y, cw, ch, color, lean, trim);
            return;
        }
    }
    glyph = blit_font_glyph_index(font, codepoint);
    if (trim > 0) {
        if (trim >= cw) return;
        cw -= trim;
    }
    note_drawn(output, x - ch, y, x + cw + ch, y + ch);
    /* The unscaled fast path writes without a per-pixel bounds test, which a
       slant's overhang would break; a slanted glyph takes the general path. */
    if (!output->glyph_clip_active && lean == 0 && trim == 0 && font != NULL && font->data != NULL &&
        cw == font_width &&
        ch == font_height && x >= 0 && y >= 0 &&
        x + cw <= output->mode.hdisplay && y + ch <= output->mode.vdisplay) {
        /* The bundled PSF is used at native size in the normal KMS path.
           Avoid the general scaler's per-pixel divisions and clipping
           branches when no scaling is required. */
        for (glyph_row = 0; glyph_row < font_height; ++glyph_row) {
            uint32_t *pixels = (uint32_t *)((unsigned char *)output->back.map +
                                            (y + glyph_row) * output->back.pitch);
            uint32_t row_bits = blit_font_glyph_row(font, glyph, codepoint,
                                                    glyph_row);
            uint32_t bit = 1U << (font_width - 1);
            for (glyph_column = 0; glyph_column < font_width;
                 ++glyph_column, bit >>= 1)
                if (row_bits & bit)
                    pixels[x + glyph_column] = color;
        }
        return;
    }
    for (glyph_row = 0; glyph_row < ch; ++glyph_row) {
        uint32_t *pixels;
        int py = y + glyph_row;
        int source_row = glyph_row * font_height / ch;
        uint32_t row_bits = blit_font_glyph_row(font, glyph, codepoint,
                                                source_row);
        if (py < 0 || py >= output->mode.vdisplay) continue;
        if (output->glyph_clip_active &&
            (py < output->glyph_clip_y0 || py >= output->glyph_clip_y1)) continue;
        if (source_row < 0 || source_row >= font_height) continue;
        pixels = (uint32_t *)((unsigned char *)output->back.map +
                              py * output->back.pitch);
        for (glyph_column = 0; glyph_column < cw; ++glyph_column) {
            int source_column = glyph_column * font_width / cw;
            int px = x + glyph_column + glyph_row_lean(lean, glyph_row, ch);
            if (output->glyph_clip_active &&
                (px < output->glyph_clip_x0 || px >= output->glyph_clip_x1)) continue;
            if ((row_bits & (1U << (font_width - source_column - 1))) &&
                px >= 0 && px < output->mode.hdisplay)
                pixels[px] = color;
        }
    }
}

/* ADR 0211: a Slate window glyph in the cell's pens -- its FG, LINE and MIX
   planes, each drawn as coverage in its pen. Without the planes (no
   raster) it falls back to one colour, as Chalk draws. Bold and italic do
   not apply to window chrome. */
static void draw_window_cell(KmsOutput *output, const BlitFont *font, uint32_t cp,
                             int x, int y, int cw, int ch, const BlitWindowPens *pens)
{
    static const int planes[3] = { WR_FG, WR_LINE, WR_MIX };
    BlitRasterGlyph raster;
    int i;
    if (!font || !font->raster_plane_get || !font->raster_blend) {
        draw_glyph(output, font, cp, x, y, cw, ch, pens->fg, 0, 0, 0, 0, 0);
        return;
    }
    for (i = 0; i < 3; ++i)
        if (font->raster_plane_get(font->raster_state, cp, planes[i], &raster))
            draw_cell_raster(output, font, &raster, x, y, cw, ch,
                             planes[i] == WR_FG ? pens->fg :
                             planes[i] == WR_LINE ? pens->line : pens->mix, 0, 0);
}

/* ADR 0211: SGR 66's shadow, under the glyph, clipped like the underline. */
static void draw_shadow(KmsOutput *output, uint32_t attr, int x, int y, int w, int ch,
                        uint32_t colour, int clip_x0, int clip_y0, int clip_x1, int clip_y1)
{
    BlitWindowRect rect[2];
    int count = blit_window_shadow_rects((int)((attr & KMS_ATTR_SHADOW) >> KMS_ATTR_SHADOW_SHIFT),
                                         (attr & KMS_ATTR_SHADOW_THICK) != 0,
                                         (attr & KMS_ATTR_SHADOW_FLUSH) != 0, w, ch, rect), i;
    for (i = 0; i < count; ++i) {
        int left = x + rect[i].x0, right = x + rect[i].x1;
        int top = y + rect[i].y0, bottom = y + rect[i].y1;
        if (left < clip_x0) left = clip_x0;
        if (right > clip_x1) right = clip_x1;
        if (top < clip_y0) top = clip_y0;
        if (bottom > clip_y1) bottom = clip_y1;
        if (right > left && bottom > top)
            fill_rect(output, left, top, right - left, bottom - top, colour);
    }
}

/* Kitty z bands (issue #84, #88): below
   -2^30 an image is under cell backgrounds, from there up to zero it is over
   backgrounds and under text, and from zero up it is over text. */
/* One cell path for normal text and block-cursor repaint. Unsupported
   combining text retains its established scalar overlays. */
static void draw_cell_glyphs(KmsOutput *output, const BlitFont *font,
                              const BlitFont *wide_font, uint32_t cp,
                              const uint32_t *marks, unsigned count,
                              int x, int y, int cw, int ch, uint32_t fg,
                              int lean, int bold, int pen, int face)
{
    /* Gitea #212: the wide PSF draws a wide cell's glyph only where the
       cell's face (or, in face 0, the primary's raster) does not have it. */
    const BlitFont *glyph_font = blit_font_cell_source(font, wide_font, cp, face);
    BlitCellCluster key;
    BlitRasterGlyph raster;
    unsigned i;
    if (count && font && font->raster_cluster_get && font->raster_blend &&
        blit_cell_cluster_init(&key, cp, marks, count,
                               cw > font->raster_cell_width ? 2 : 1) &&
        font->raster_cluster_get(font->raster_state, &key, bold, face, output->glyph_view, &raster)) {
        draw_cell_raster(output, font, &raster, x, y, cw, ch, fg, lean, 0);
        if (bold) draw_cell_raster(output, font, &raster, x + 1, y, cw, ch, fg, lean, 1);
        return;
    }
    draw_glyph(output, glyph_font, cp, x, y, cw, ch, fg, lean, 0, pen, bold, face);
    if (bold) draw_glyph(output, glyph_font, cp, x + 1, y, cw, ch, fg, lean, 1, pen, 1, face);
    if (marks) for (i = 0; i < count && i < BLIT_MAX_COMBINING; ++i)
        draw_glyph(output, font, marks[i], x, y, cw, ch, fg, lean, 0, 0, 0, face);
}

/* ADR 0241: a row's runs of Arabic cells, made once per row and frame, and
   the key of the run being drawn, made once per run. */
typedef struct {
    int row, columns, run_count, word_run;
    BlitCellCluster *clusters;            /* one per column */
    const BlitCellCluster **cells;        /* NULL: not Arabic */
    int *run_of;                          /* column -> run, -1 */
    BlitWordRun *runs;
    BlitCellWord word;                    /* runs[word_run]'s key */
} KmsRowWords;

static void kms_row_words_free(KmsRowWords *rw)
{
    free(rw->clusters); free(rw->cells); free(rw->run_of); free(rw->runs);
    memset(rw, 0, sizeof(*rw));
}

/* Fill rw for `row` (no-op when it already holds it). 0 on failure, when
   the caller draws cell by cell. */
static int kms_row_words(const BlitKmsSurfaceView *view, int row, KmsRowWords *rw)
{
    int column;
    if (rw->clusters && rw->row == row && rw->columns == view->columns) return 1;
    if (!rw->clusters || rw->columns != view->columns) {
        kms_row_words_free(rw);
        rw->clusters = calloc((size_t)view->columns, sizeof(*rw->clusters));
        rw->cells = calloc((size_t)view->columns, sizeof(*rw->cells));
        rw->run_of = calloc((size_t)view->columns, sizeof(*rw->run_of));
        rw->runs = calloc((size_t)view->columns, sizeof(*rw->runs));
        if (!rw->clusters || !rw->cells || !rw->run_of || !rw->runs) { kms_row_words_free(rw); return 0; }
        rw->columns = view->columns;
    }
    rw->row = row;
    rw->word_run = -1;
    for (column = 0; column < view->columns; ++column) {
        const BlitCell *cell = &view->grid[row].cells[column];
        uint32_t cp = cell->codepoint, attr = cell->attributes;
        unsigned count = cell->combining_count;
        rw->cells[column] = NULL;
        rw->run_of[column] = -1;
        if (!cp || cp == ' ' || (attr & (KMS_ATTR_WIDE | KMS_ATTR_CONTINUATION))) continue;
        if (blit_cell_cluster_init(&rw->clusters[column], cp,
                                   blit_row_marks(&view->grid[row], column),
                                   count, 1) &&
            blit_cell_word_kind(&rw->clusters[column]) != BLIT_WORD_NONE)
            rw->cells[column] = &rw->clusters[column];
    }
    rw->run_count = blit_cell_word_runs(rw->cells, view->columns, rw->runs, view->columns);
    {
        /* Gitea #212: a run ends where the cells' face changes. Each part is
           still shaped in the Arabic word face; only the run is cut. */
        int r, c, n = rw->run_count;
        for (r = 0; r < n && rw->run_count < view->columns; ++r)
            for (c = rw->runs[r].start + 1; c < rw->runs[r].start + rw->runs[r].count; ++c)
                if (KMS_FACE(view->grid[row].cells[c].attributes) !=
                    KMS_FACE(view->grid[row].cells[c - 1].attributes) && rw->run_count < view->columns) {
                    int moved = rw->runs[r].start + rw->runs[r].count - c, k;
                    for (k = rw->run_count; k > r + 1; --k) rw->runs[k] = rw->runs[k - 1];
                    rw->runs[r + 1] = rw->runs[r];
                    rw->runs[r + 1].start = c;
                    rw->runs[r + 1].count = moved;
                    rw->runs[r].count -= moved;
                    ++rw->run_count;
                    ++n;
                    break;
                }
    }
    {
        int r, c;
        for (r = 0; r < rw->run_count; ++r)
            for (c = rw->runs[r].start; c < rw->runs[r].start + rw->runs[r].count; ++c) rw->run_of[c] = r;
    }
    return 1;
}

/* Widen [*x0, *x1) so that, on rows [y0, y1), it holds every run of Arabic
   cells it contains or touches (a cell that stopped being a letter changes
   the words beside it). A no-op without a word face or Arabic. */
static void kms_words_widen(const BlitFont *font, const BlitKmsSurfaceView *view, KmsRowWords *rw,
                            int *x0, int *x1, int y0, int y1)
{
    int changed = 1, row, r;
    if (!font || !font->raster_word_get) return;
    while (changed) {
        changed = 0;
        for (row = y0; row < y1; ++row) {
            if (!kms_row_words(view, row, rw)) return;
            for (r = 0; r < rw->run_count; ++r) {
                int start = rw->runs[r].start, end = start + rw->runs[r].count;
                if (end < *x0 || start > *x1) continue;       /* not touching */
                if (start < *x0) { *x0 = start; changed = 1; }
                if (end > *x1) { *x1 = end; changed = 1; }
            }
        }
    }
}

/* The one dispatch for a cell's ink, the cell loop's and the block
   cursor's: a cell in a run of Arabic draws its slice of the shaped word
   (bold made on the word, drawn upright: a Latin slant has no meaning for
   Naskh and leaning slices apart would break the word), anything else
   draw_cell_glyphs. */
static void draw_cell_ink(KmsOutput *output, const BlitFont *font, const BlitFont *wide_font,
                          const BlitKmsSurfaceView *view, KmsRowWords *rw, int row, int column,
                          int x, int y, int cw, int ch, uint32_t fg, int lean, int bold, int pen)
{
    const BlitCell *cell = &view->grid[row].cells[column];
    uint32_t cp = cell->codepoint ? cell->codepoint : ' ';
    uint32_t attr = cell->attributes;
    if (font && font->raster_word_get && font->raster_blend && rw &&
        kms_row_words(view, row, rw) && rw->run_of[column] >= 0) {
        int r = rw->run_of[column];
        BlitRasterGlyph slice;
        if (rw->word_run != r) {
            memset(&rw->word, 0, sizeof(rw->word));
            rw->word.kind = rw->runs[r].kind;
            rw->word.count = rw->runs[r].count;
            memcpy(rw->word.cells, &rw->clusters[rw->runs[r].start],
                   (size_t)rw->word.count * sizeof(BlitCellCluster));
            rw->word_run = r;
        }
        if (font->raster_word_get(font->raster_state, &rw->word, column - rw->runs[r].start,
                                  bold, &slice, NULL)) {
            if (slice.height) draw_cell_raster(output, font, &slice, x, y, cw, ch, fg, 0, 0);
            return;
        }
    }
    draw_cell_glyphs(output, font, (attr & KMS_ATTR_WIDE) ? wide_font : NULL, cp,
                     blit_row_marks(&view->grid[row], column),
                     cell->combining_count,
                     x, y, (attr & KMS_ATTR_WIDE) ? cw * 2 : cw, ch, fg, lean, bold, pen, KMS_FACE(attr));
}

#define KMS_GRAPHICS_Z_UNDER_BACKGROUND (-1073741824)

/* The image is clipped to [clip_x0,clip_x1) x [clip_y0,clip_y1), an absolute
   rectangle, so an image drawn below the text on a damaged redraw cannot
   paint over text outside the damage. */
static void draw_graphic(KmsOutput *output, const BlitGraphicsDraw *draw,
                         int origin_x, int origin_y, int clip_x0, int clip_y0,
                         int clip_x1, int clip_y1)
{
    const BlitGraphicsImage *image = draw->image;
    int width = draw->width;
    int height = draw->height;
    int bytes_per_pixel = image->format == 24 ? 3 : 4;
    int destination_y;

    /* ADR 0223: a dmabuf frame lives on the GPU only; the CPU compositor
       never reads one back. */
    if (width < 1 || height < 1 || draw->src_w < 1 || draw->src_h < 1 ||
        image->pixels == NULL)
        return;
    /* Emulator frames normally arrive at their presentation size.  Keep the
       native-size path free of the scaler's two integer divisions and
       per-pixel source-coordinate calculation.  Clipping is still applied so
       a canvas may safely extend beyond a pane or output. Opaque pictures
       only: what blends is drawn below, in one place. */
    if (width == draw->src_w && height == draw->src_h &&
        (image->format == 24 || image->opaque)) {
        int destination_x = origin_x + draw->x;
        int destination_y = origin_y + draw->y;
        int first_x = destination_x > clip_x0 ? destination_x : clip_x0;
        int first_y = destination_y > clip_y0 ? destination_y : clip_y0;
        int last_x = destination_x + width;
        int last_y = destination_y + height;
        int y;

        if (last_x > clip_x1) last_x = clip_x1;
        if (last_y > clip_y1) last_y = clip_y1;
        if (first_x < 0) first_x = 0;
        if (first_y < 0) first_y = 0;
        if (last_x > output->mode.hdisplay) last_x = output->mode.hdisplay;
        if (last_y > output->mode.vdisplay) last_y = output->mode.vdisplay;
        if (first_x >= last_x || first_y >= last_y)
            return;
        for (y = first_y; y < last_y; ++y) {
            int x;
            int source_y = draw->src_y + (y - destination_y);
            int source_x = draw->src_x + (first_x - destination_x);
            const unsigned char *source = image->pixels +
                ((size_t)source_y * (size_t)image->width +
                 (size_t)source_x) * (size_t)bytes_per_pixel;
            uint32_t *destination = (uint32_t *)((unsigned char *)output->back.map +
                (size_t)y * output->back.pitch) + first_x;
            if (image->format == 32 && image->opaque) {
                const uint32_t *source_pixels = (const uint32_t *)source;
                for (x = first_x; x < last_x; ++x) {
                    uint32_t rgba = *source_pixels++;
                    *destination++ = ((rgba & 0x000000ffU) << 16) |
                        (rgba & 0x0000ff00U) |
                        ((rgba & 0x00ff0000U) >> 16);
                }
                continue;
            }
            for (x = first_x; x < last_x; ++x) {
                *destination++ = ((uint32_t)source[0] << 16) |
                    ((uint32_t)source[1] << 8) | source[2];
                source += bytes_per_pixel;
            }
        }
        return;
    }

    /* Hibr wallpapers commonly arrive as an opaque RGB image and are placed
       at an exact integer scale (for example 960x1080 -> 1920x2160).  The
       general scaler below is correct, but its destination-pixel divisions
       make every damaged redraw needlessly expensive.  Replicate each source
       pixel over its integer destination rectangle instead.  Keep this path
       deliberately bounded and opaque-only: filtered and alpha images retain
       the general compositor semantics below. */
    if ((image->format == 24 || (image->format == 32 && image->opaque)) &&
        width % draw->src_w == 0 && height % draw->src_h == 0 &&
        width / draw->src_w <= 8 && height / draw->src_h <= 8) {
        int scale_x = width / draw->src_w;
        int scale_y = height / draw->src_h;
        int destination_x = origin_x + draw->x;
        int destination_y = origin_y + draw->y;
        int first_x = destination_x > clip_x0 ? destination_x : clip_x0;
        int first_y = destination_y > clip_y0 ? destination_y : clip_y0;
        int last_x = destination_x + width;
        int last_y = destination_y + height;
        int source_y;

        if (last_x > clip_x1) last_x = clip_x1;
        if (last_y > clip_y1) last_y = clip_y1;
        if (first_x < 0) first_x = 0;
        if (first_y < 0) first_y = 0;
        if (last_x > output->mode.hdisplay) last_x = output->mode.hdisplay;
        if (last_y > output->mode.vdisplay) last_y = output->mode.vdisplay;
        if (first_x >= last_x || first_y >= last_y)
            return;

        for (source_y = 0; source_y < draw->src_h; ++source_y) {
            int row_y = destination_y + source_y * scale_y;
            int row_last_y = row_y + scale_y;
            int visible_y0 = row_y > first_y ? row_y : first_y;
            int visible_y1 = row_last_y < last_y ? row_last_y : last_y;
            int source_x;
            if (visible_y0 >= visible_y1)
                continue;
            for (source_x = 0; source_x < draw->src_w; ++source_x) {
                int column_x = destination_x + source_x * scale_x;
                int column_last_x = column_x + scale_x;
                int visible_x0 = column_x > first_x ? column_x : first_x;
                int visible_x1 = column_last_x < last_x ? column_last_x : last_x;
                const unsigned char *source;
                uint32_t colour;
                int y;
                if (visible_x0 >= visible_x1)
                    continue;
                source = image->pixels +
                    ((size_t)(draw->src_y + source_y) * (size_t)image->width +
                     (size_t)(draw->src_x + source_x)) *
                    (size_t)bytes_per_pixel;
                if (image->format == 32) {
                    uint32_t rgba;
                    memcpy(&rgba, source, sizeof(rgba));
                    colour = ((rgba & 0x000000ffU) << 16) |
                        (rgba & 0x0000ff00U) |
                        ((rgba & 0x00ff0000U) >> 16);
                } else {
                    colour = ((uint32_t)source[0] << 16) |
                        ((uint32_t)source[1] << 8) | source[2];
                }
                for (y = visible_y0; y < visible_y1; ++y) {
                    uint32_t *destination =
                        (uint32_t *)((unsigned char *)output->back.map +
                                     (size_t)y * output->back.pitch) +
                        visible_x0;
                    int x;
                    for (x = visible_x0; x < visible_x1; ++x)
                        *destination++ = colour;
                }
            }
        }
        return;
    }

    /* Bound iteration itself to the intersection. Testing the clip inside
       a full-image loop made a tiny pointer repaint scan millions of pixels
       on fractionally scaled wallpapers (ADR0132). Keep source coordinates
       relative to the original placement so clipping cannot change sampling. */
    {
    int left = origin_x + draw->x;
    int top = origin_y + draw->y;
    int first_x = clip_x0 > left ? clip_x0 : left;
    int first_y = clip_y0 > top ? clip_y0 : top;
    int last_x = clip_x1 < left + width ? clip_x1 : left + width;
    int last_y = clip_y1 < top + height ? clip_y1 : top + height;
    if (first_x < 0) first_x = 0;
    if (first_y < 0) first_y = 0;
    if (last_x > output->mode.hdisplay) last_x = output->mode.hdisplay;
    if (last_y > output->mode.vdisplay) last_y = output->mode.vdisplay;
    if (first_x >= last_x || first_y >= last_y) return;
    /* The source column of destination column d is floor(d * src_w / width),
       stepped with its remainder: one division a row, not one a pixel. */
    int whole = draw->src_w / width;
    int part = draw->src_w % width;
    for (destination_y = first_y - top; destination_y < last_y - top; ++destination_y) {
        int source_y = draw->src_y + destination_y * draw->src_h / height;
        int start = (first_x - left) * draw->src_w;
        int remainder = start % width;
        const unsigned char *source = image->pixels +
            ((size_t)source_y * (size_t)image->width +
             (size_t)(draw->src_x + start / width)) * (size_t)bytes_per_pixel;
        uint32_t *destination = (uint32_t *)((unsigned char *)output->back.map +
            (size_t)(top + destination_y) * output->back.pitch) + first_x;
        uint32_t *end = destination + (last_x - first_x);
        while (destination < end) {
            /* One source pixel, over every destination pixel it covers. */
            unsigned int alpha = image->format == 32 ? source[3] : 255U;
            uint32_t colour = ((uint32_t)source[0] << 16) |
                ((uint32_t)source[1] << 8) | source[2];
            uint32_t red_blue = (colour & 0xff00ffU) * alpha;
            uint32_t green = ((colour >> 8) & 0xffU) * alpha;
            uint32_t inverse = 255U - alpha;
            uint32_t under = 0, over = 0;
            int known = 0;
            int step;
            do {
                if (alpha == 255U) {
                    *destination = colour;
                } else if (alpha != 0U) {
                    /* Often the same as the pixel before it. v / 255 is
                       (v + 1 + (v >> 8)) >> 8 for every v up to 255 * 255,
                       red and blue side by side in one word. */
                    if (!known || *destination != under) {
                        uint32_t rb, g;
                        under = *destination;
                        rb = (under & 0xff00ffU) * inverse + red_blue;
                        g = ((under >> 8) & 0xffU) * inverse + green;
                        rb = (rb + 0x10001U + ((rb >> 8) & 0xff00ffU)) >> 8;
                        g = (g + 1U + (g >> 8)) >> 8;
                        over = (rb & 0xff00ffU) | (g << 8);
                        known = 1;
                    }
                    *destination = over;
                }
                ++destination;
                step = whole;
                remainder += part;
                if (remainder >= width) { remainder -= width; ++step; }
            } while (step == 0 && destination < end);
            source += (size_t)step * (size_t)bytes_per_pixel;
        }
    }
    }
}

/* What the parts of one view's drawing share: its cells' size, the
   rectangle it repaints and its pictures. */
typedef struct {
    KmsOutput *output;
    const BlitFont *font;
    const BlitFont *wide_font;
    const BlitKmsSurfaceView *view;
    BlitGraphicsDraw *draws;
    int draw_count;
    int cw, ch;
    int first_row, last_row, first_column, last_column;
    int clip_x0, clip_y0, clip_x1, clip_y1;
    int italic_lean;
    uint32_t floor_colour;
    BlitInkRegion ink;
} KmsViewDraw;

/* Read by the cells and the cursor; reset at the start of every view. */
static KmsRowWords kms_view_words;

/* Sets up the drawing of a view and fills its floor: the rectangle it
   repaints, the pictures it holds. 0 when there is nothing to repaint. */
static int view_begin(KmsViewDraw *v, KmsOutput *output, const BlitFont *font,
                      const BlitFont *wide_font,
                      const BlitKmsSurfaceView *view)
{
    int cw = view->cell_width > 0 ? view->cell_width :
        (font != NULL && font->width > 0 ? font->width : KMS_FONT_W);
    int ch = view->cell_height > 0 ? view->cell_height :
        (font != NULL && font->height > 0 ? font->height : KMS_FONT_H);
    int first_row = 0;
    int last_row = view->rows;
    int first_column = 0;
    int last_column = view->columns;
    int italic_lean = (ch + 15) / 16;
    uint32_t floor_colour = view->default_background;
    /* ADR 0226: the frame's draw list grows with the pictures; kept. */
    static BlitGraphicsDrawList list;
    BlitGraphicsDraw *draws = NULL;
    int draw_count = 0;
    int clip_x0;
    int clip_y0;
    int clip_x1;
    int clip_y1;
    BlitInkRegion ink;
    if (view->damage_valid) {
        first_row = view->damage_y;
        last_row = view->damage_y + view->damage_height;
        first_column = view->damage_x;
        last_column = view->damage_x + view->damage_width;
        if (first_row < 0) first_row = 0;
        if (first_column < 0) first_column = 0;
        if (last_row > view->rows) last_row = view->rows;
        if (last_column > view->columns) last_column = view->columns;
    }
    if (last_row <= first_row || last_column <= first_column) return 0;
    kms_view_words.row = -1;     /* the last frame's, or another view's */
    /* ADR 0241: a word's slices change together. */
    kms_words_widen(font, view, &kms_view_words, &first_column, &last_column, first_row, last_row);
    ink = blit_ink_region(font, first_column, first_row, last_column, last_row,
                           view->columns, view->rows);
    first_column = ink.x0; first_row = ink.y0;
    last_column = ink.x1; last_row = ink.y1;
    clip_x0 = view->origin_x + first_column * cw;
    clip_y0 = view->origin_y + first_row * ch;
    clip_x1 = view->origin_x + last_column * cw;
    clip_y1 = view->origin_y + last_row * ch;
    if (clip_x1 > view->origin_x + view->columns * cw)
        clip_x1 = view->origin_x + view->columns * cw;
    if (clip_y1 > view->origin_y + view->rows * ch)
        clip_y1 = view->origin_y + view->rows * ch;
    if (last_row <= first_row || last_column <= first_column)
        return 0;
    /* ADR 0245: the session's view while its cells are drawn; off again at
       the end of draw_view, the only way out from here. */
    output->glyph_view = view->glyph_view;
    output->info.drawn_cells += (unsigned long long)(last_column-first_column) *
                                 (last_row-first_row);
    /* The terminal's default background is the floor of the view, not a quad
       drawn over whatever is below it: a cell that resolves to the default
       colour is transparent to an image under the text, and an explicit
       colour -- explicit black included -- is opaque. It covers the whole
       clip, so it is also what says this area was drawn. */
    fill_rect(output, clip_x0, clip_y0, clip_x1 - clip_x0,
              clip_y1 - clip_y0, floor_colour);
    if (view->graphics != NULL) {
        draw_count = blit_graphics_collect(view->graphics,
                                           view->graphics_count, &list);
        draws = list.draws;
    }
    v->output = output; v->font = font; v->wide_font = wide_font;
    v->view = view; v->draws = draws; v->draw_count = draw_count;
    v->cw = cw; v->ch = ch;
    v->first_row = first_row; v->last_row = last_row;
    v->first_column = first_column; v->last_column = last_column;
    v->clip_x0 = clip_x0; v->clip_y0 = clip_y0;
    v->clip_x1 = clip_x1; v->clip_y1 = clip_y1;
    v->italic_lean = italic_lean; v->floor_colour = floor_colour;
    v->ink = ink;
    return 1;
}

/* Which of the three layers of pictures a z belongs to: under the
   backgrounds, between them and the text, over the text. */
static int view_layer_of(int z)
{
    if (z < KMS_GRAPHICS_Z_UNDER_BACKGROUND) return 0;
    return z < 0 ? 1 : 2;
}

/* The pictures of one layer, once a view. */
static void view_layer(const KmsViewDraw *v, int layer)
{
    int draw_index;
    for (draw_index = 0; draw_index < v->draw_count; ++draw_index)
        if (view_layer_of(v->draws[draw_index].z) == layer)
            draw_graphic(v->output, &v->draws[draw_index], v->view->origin_x,
                         v->view->origin_y, v->clip_x0, v->clip_y0,
                         v->clip_x1, v->clip_y1);
}

/* The cells' backgrounds, over the floor. */
static void view_backgrounds(const KmsViewDraw *v)
{
    KmsOutput *output = v->output;
    const BlitKmsSurfaceView *view = v->view;
    int cw = v->cw, ch = v->ch;
    int first_row = v->first_row, last_row = v->last_row;
    int first_column = v->first_column, last_column = v->last_column;
    uint32_t floor_colour = v->floor_colour;
    int row;
    int column;
    int background_uniform = 1;
    int background_seen = 0;
    uint32_t uniform_background = 0;
    /* Hibr themes commonly paint a single background across a complete
       surface.  Detect that case once so the hot cell loop does not invoke
       fill_rect for every cell; mixed backgrounds retain the exact old path. */
    for (row = first_row; row < last_row && background_uniform; ++row) {
        for (column = first_column; column < last_column; ++column) {
            uint32_t background = view_cell_background(view, row, column);
            if (!background_seen) {
                uniform_background = background;
                background_seen = 1;
            } else if (background != uniform_background) {
                background_uniform = 0;
                break;
            }
        }
    }
    if (background_uniform && background_seen &&
        uniform_background != floor_colour)
        fill_rect(output, view->origin_x + first_column * cw,
                  view->origin_y + first_row * ch,
                  (last_column - first_column) * cw,
                  (last_row - first_row) * ch, uniform_background);
    else if (!background_uniform) {
        /* Mixed Hibr surfaces often use long runs of the same background
           color.  Fill those runs once per row; a rectangle per cell makes
           a full-screen redraw needlessly expensive on a dumb KMS buffer. */
        for (row = first_row; row < last_row; ++row) {
            int run_column = first_column;
            while (run_column < last_column) {
                int run_end = run_column + 1;
                uint32_t run_background = view_cell_background(view, row, run_column);
                while (run_end < last_column &&
                       view_cell_background(view, row, run_end) ==
                       run_background)
                    ++run_end;
                if (run_background != floor_colour) {
                    fill_rect(output,
                              view->origin_x + run_column * cw,
                              view->origin_y + row * ch,
                              (run_end - run_column) * cw, ch,
                              run_background);
                }
                run_column = run_end;
            }
        }
    }
}

/* The cells' glyphs, shadows, lines and frames, one cell after another. */
static void view_cells(const KmsViewDraw *v)
{
    KmsOutput *output = v->output;
    const BlitFont *font = v->font;
    const BlitFont *wide_font = v->wide_font;
    const BlitKmsSurfaceView *view = v->view;
    int cw = v->cw, ch = v->ch;
    int clip_x0 = v->clip_x0, clip_y0 = v->clip_y0;
    int clip_x1 = v->clip_x1, clip_y1 = v->clip_y1;
    int italic_lean = v->italic_lean;
    uint32_t floor_colour = v->floor_colour;
    BlitInkRegion ink = v->ink;
    int row;
    int column;
    output->glyph_clip_active = blit_font_has_overhang(font);
    output->glyph_clip_x0 = clip_x0; output->glyph_clip_y0 = clip_y0;
    output->glyph_clip_x1 = clip_x1; output->glyph_clip_y1 = clip_y1;
    for (row = ink.source_y0; row < ink.source_y1; ++row) {
        for (column = ink.source_x0; column < ink.source_x1; ++column) {
            const BlitCell *cell = &view->grid[row].cells[column];
            uint32_t fg = cell->foreground ?
                cell->foreground - 1 : view->default_foreground;
            uint32_t bg = cell->background ?
                cell->background - 1 : view->default_background;
            int line_set = cell->underline_color != 0;
            uint32_t underline = line_set ? cell->underline_color - 1 : fg;
            uint32_t cp = cell->codepoint ? cell->codepoint : ' ';
            uint32_t attr = cell->attributes;
            int glyph_width = (attr & KMS_ATTR_WIDE) ? cw * 2 : cw;
            int lean = (attr & KMS_ATTR_ITALIC) ? italic_lean : 0;
            int x = view->origin_x + column * cw;
            int y = view->origin_y + row * ch;
            BlitWindowPens pens;
            if (attr & 8) { uint32_t t = fg; fg = bg; bg = t; }
            if (attr & 2) fg = (fg & 0xfefefeU) >> 1;
            if (cp == ' ' && bg == floor_colour &&
                !(attr & (4 | KMS_ATTR_FRAMED | KMS_ATTR_SHADOW)) &&
                cell->combining_count == 0)
                continue;
            pens = blit_window_pens(fg, bg, line_set, underline);
            /* ADR 0211: the shadow is under whatever the cell holds. */
            if (!(attr & KMS_ATTR_CONTINUATION) && (attr & KMS_ATTR_SHADOW))
                draw_shadow(output, attr, x, y, glyph_width, ch, underline,
                            clip_x0, clip_y0, clip_x1, clip_y1);
            /* ADR 0062: a wide character's glyph is 16 pixels wide and lives
               in the wide font; a codepoint that font does not map stays on
               the primary one, whose substitute is the visible marker. */
            if (!(attr & KMS_ATTR_CONTINUATION) && blit_chrome_colour(cp))
                draw_window_cell(output, font, cp, x, y, glyph_width, ch, &pens);
            else if (!(attr & KMS_ATTR_CONTINUATION))
                draw_cell_ink(output, font, wide_font, view, &kms_view_words, row, column,
                    x, y + (KMS_FRAMED_PRESSED(attr) ? 1 : 0), cw, ch, fg, lean, (attr & 1) != 0,
                    KMS_ICON_PEN(attr));
            if (!(attr & KMS_ATTR_CONTINUATION) && (attr & 4))
                if (y + ch - 1 >= clip_y0 && y + ch - 1 < clip_y1) {
                    int left = x > clip_x0 ? x : clip_x0;
                    int right = x + glyph_width < clip_x1 ? x + glyph_width : clip_x1;
                    fill_rect(output, left, y + ch - 1, right - left, 1, underline);
                }
            if (!(attr & KMS_ATTR_CONTINUATION) && (attr & 512))
                if (y + ch / 2 >= clip_y0 && y + ch / 2 < clip_y1) {
                    int left = x > clip_x0 ? x : clip_x0;
                    int right = x + glyph_width < clip_x1 ? x + glyph_width : clip_x1;
                    fill_rect(output, left, y + ch / 2, right - left, 1, fg);
                }
            /* ADR 0210: framed (SGR 51) is lines along the cell's top and
               bottom: the underline colour's, 3 px for 51:3 (the default
               button's ring), or a Slate title bar's rows for 51:2/51:4. */
            if (!(attr & KMS_ATTR_CONTINUATION) && (attr & KMS_ATTR_FRAMED)) {
                BlitWindowBand band[4];
                int left = x > clip_x0 ? x : clip_x0;
                int right = x + glyph_width < clip_x1 ? x + glyph_width : clip_x1;
                int bands = blit_window_framed_bands(KMS_FRAMED_KIND(attr), ch, underline, &pens, band), b;
                for (b = 0; b < bands; ++b) {
                    int top = y + band[b].top, bottom = y + band[b].bottom;
                    if (top < clip_y0) top = clip_y0;
                    if (bottom > clip_y1) bottom = clip_y1;
                    if (right > left && bottom > top)
                        fill_rect(output, left, top, right - left, bottom - top, band[b].colour);
                }
            }
        }
    }
    output->glyph_clip_active = 0;
}

/* The cursor, over everything else in the view. */
static void view_cursor(const KmsViewDraw *v)
{
    KmsOutput *output = v->output;
    const BlitFont *font = v->font;
    const BlitFont *wide_font = v->wide_font;
    const BlitKmsSurfaceView *view = v->view;
    int cw = v->cw, ch = v->ch;
    int first_row = v->first_row, last_row = v->last_row;
    int first_column = v->first_column, last_column = v->last_column;
    int clip_x0 = v->clip_x0, clip_y0 = v->clip_y0;
    int clip_x1 = v->clip_x1, clip_y1 = v->clip_y1;
    int italic_lean = v->italic_lean;
    /* The cursor is part of the terminal view, not an output-wide overlay.
       A partial repaint may only write inside its cell damage rectangle;
       drawing the cursor outside that rectangle corrupts the retained scene
       and produces a moving block/trail on the next page flip. */
    if (view->cursor_visible && view->cursor_x >= 0 && view->cursor_y >= 0 &&
        view->cursor_y < view->rows && view->cursor_y >= first_row &&
        view->cursor_y < last_row) {
        int cursor_column = view->cursor_x < view->columns ?
            view->cursor_x : view->columns - 1;
        int cursor_cells = 1;
        const BlitCell *cursor_cell;
        uint32_t cursor_attr;
        int cursor_x;
        int cursor_y = view->origin_y + view->cursor_y * ch;
        if (cursor_column < 0) cursor_column = 0;
        cursor_cell = &view->grid[view->cursor_y].cells[cursor_column];
        cursor_attr = cursor_cell->attributes;
        /* A wide character owns both of its cells, so the cursor covers the
           pair rather than half a glyph. */
        if ((cursor_attr & KMS_ATTR_CONTINUATION) && cursor_column > 0) {
            --cursor_column;
            cursor_cell = &view->grid[view->cursor_y].cells[cursor_column];
            cursor_attr = cursor_cell->attributes;
        }
        if (cursor_attr & KMS_ATTR_WIDE) cursor_cells = 2;
        if (cursor_column >= last_column ||
            cursor_column + cursor_cells <= first_column)
            return;
        cursor_x = view->origin_x + cursor_column * cw;
        if (view->cursor_style == 3 || view->cursor_style == 4)
            fill_rect(output, cursor_x, cursor_y + ch - 1,
                      cw * cursor_cells, 1, KMS_WHITE);
        else if (view->cursor_style == 5 || view->cursor_style == 6)
            fill_rect(output, cursor_x, cursor_y, 1, ch, KMS_WHITE);
        else {
            uint32_t cursor_cp = cursor_cell->codepoint;
            uint32_t cursor_bg = view_cell_background(view, view->cursor_y, cursor_column);
            fill_rect(output, cursor_x, cursor_y, cw * cursor_cells, ch,
                      KMS_WHITE);
            if (blit_font_has_overhang(font)) {
                /* Recolour every source whose ink enters the cursor cell,
                   not just its owner. Keep outside marks in normal colours. */
                BlitInkRegion sources = blit_ink_region(font, cursor_column,
                    view->cursor_y, cursor_column + cursor_cells,
                    view->cursor_y + 1, view->columns, view->rows);
                int sy, sx;
                output->glyph_clip_active = 1;
                output->glyph_clip_x0 = cursor_x > clip_x0 ? cursor_x : clip_x0;
                output->glyph_clip_x1 = cursor_x + cursor_cells*cw < clip_x1 ?
                    cursor_x + cursor_cells*cw : clip_x1;
                output->glyph_clip_y0 = cursor_y > clip_y0 ? cursor_y : clip_y0;
                output->glyph_clip_y1 = cursor_y + ch < clip_y1 ? cursor_y + ch : clip_y1;
                for (sy=sources.source_y0; sy<sources.source_y1; ++sy)
                    for (sx=sources.source_x0; sx<sources.source_x1; ++sx) {
                        const BlitCell *from = &view->grid[sy].cells[sx];
                        uint32_t a=from->attributes;
                        uint32_t cp=from->codepoint;
                        if (!cp || (a & (KMS_ATTR_CONTINUATION|KMS_ATTR_CONCEAL))) continue;
                        draw_cell_ink(output,font,wide_font,view,&kms_view_words,sy,sx,
                            view->origin_x+sx*cw,view->origin_y+sy*ch,cw,ch,cursor_bg,
                            (a & KMS_ATTR_ITALIC)?italic_lean:0,(a & 1)!=0,KMS_ICON_PEN(a));
                    }
                output->glyph_clip_active = 0;
            }
            /* A block cursor is an inverse cell, not an eraser: the
               character under it is what the user is about to overwrite and
               has to stay readable. */
            if (!blit_font_has_overhang(font) && cursor_cp != 0 && cursor_cp != ' ' &&
                !(cursor_attr & KMS_ATTR_CONCEAL))
                draw_cell_glyphs(output, font, (cursor_attr & KMS_ATTR_WIDE) ? wide_font : NULL,
                    cursor_cp, blit_row_marks(&view->grid[view->cursor_y], cursor_column),
                    cursor_cell->combining_count,
                    cursor_x, cursor_y, cw * cursor_cells, ch, cursor_bg,
                    (cursor_attr & KMS_ATTR_ITALIC) ? italic_lean : 0, (cursor_attr & 1) != 0,
                    KMS_ICON_PEN(cursor_attr), KMS_FACE(cursor_attr));
        }
    }
}

static void draw_view(KmsOutput *output, const BlitFont *font,
                      const BlitFont *wide_font,
                      const BlitKmsSurfaceView *view)
{
    KmsViewDraw v;
    if (!view_begin(&v, output, font, wide_font, view)) return;
    view_layer(&v, 0);
    view_backgrounds(&v);
    view_layer(&v, 1);
    view_cells(&v);
    view_layer(&v, 2);
    view_cursor(&v);
    output->glyph_view = NULL;
    /* ADR 0186: last, over the rectangle repainted above. */
    apply_view_effects(output, view, v.clip_x0, v.clip_y0, v.clip_x1, v.clip_y1);
}

static int wait_flip(BlitKms *kms, KmsOutput *output)
{
    drmEventContext context;
    fd_set set;
    struct timeval timeout;
    int result;
    long long deadline;
    int timeout_ms = kms_flip_timeout_ms();
    if (!output->flip_pending) return 0;
    memset(&context, 0, sizeof(context));
    context.version = DRM_EVENT_CONTEXT_VERSION;
    context.page_flip_handler = kms_flip_event;
    output->flip_done = 0;
    deadline = kms_now_us() + (long long)timeout_ms * 1000LL;
    while (!output->flip_done) {
        long long remaining = deadline - kms_now_us();
        if (remaining <= 0) return -2;
        FD_ZERO(&set); FD_SET(kms->fd, &set);
        timeout.tv_sec = (long)(remaining / 1000000LL);
        timeout.tv_usec = (long)(remaining % 1000000LL);
        result = select(kms->fd + 1, &set, NULL, NULL, &timeout);
        if (result == 0) return -2;
        if (result < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (drmHandleEvent(kms->fd, &context) < 0) return -1;
    }
    return 0;
}

static void write_screenshot(BlitKms *kms, const KmsOutput *output)
{
    char path[512];
    FILE *file;
    unsigned char *rgb_row;
    size_t row_bytes;
    int y;

    if (kms == NULL || output == NULL || kms->screenshot_dir[0] == '\0')
        return;
    snprintf(path, sizeof(path), "%s/display-%llu.ppm",
             kms->screenshot_dir, output->info.id);
    file = fopen(path, "wb");
    if (file == NULL)
        return;
    row_bytes = (size_t)output->mode.hdisplay * 3U;
    rgb_row = (unsigned char *)malloc(row_bytes);
    if (rgb_row == NULL) {
        fclose(file);
        return;
    }
    fprintf(file, "P6\n%d %d\n255\n", output->mode.hdisplay,
            output->mode.vdisplay);
    for (y = 0; y < output->mode.vdisplay; ++y) {
        int x;
        const unsigned char *row = (const unsigned char *)output->back.map +
            (size_t)y * output->back.pitch;
        for (x = 0; x < output->mode.hdisplay; ++x) {
            rgb_row[x * 3 + 0] = row[x * 4 + 2];
            rgb_row[x * 3 + 1] = row[x * 4 + 1];
            rgb_row[x * 3 + 2] = row[x * 4 + 0];
        }
        if (fwrite(rgb_row, 1, row_bytes, file) != row_bytes)
            break;
    }
    free(rgb_row);
    fclose(file);
}

static int output_view_unchanged(const KmsOutput *output,
                                 const BlitKmsSurfaceView *view)
{
    int i;
    for (i = 0; i < output->last_view_count && i < KMS_MAX_VIEWS; ++i)
        if (output->last_surface_ids[i] == view->surface_id)
            return output->last_surface_revisions[i] == view->surface_revision &&
                output->last_surface_origin_x[i] == view->origin_x &&
                output->last_surface_origin_y[i] == view->origin_y &&
                output->last_surface_graphics_signatures[i] ==
                    view->graphics_signature;
    return 0;
}

static int output_view_origin_changed(const KmsOutput *output,
                                      const BlitKmsSurfaceView *view)
{
    int i;
    if (output == NULL || view == NULL)
        return 0;
    for (i = 0; i < output->last_view_count && i < KMS_MAX_VIEWS; ++i)
        if (output->last_surface_ids[i] == view->surface_id)
            return output->last_surface_origin_x[i] != view->origin_x ||
                output->last_surface_origin_y[i] != view->origin_y;
    return 0;
}

static int output_graphics_unchanged(const KmsOutput *output,
                                     const BlitKmsSurfaceView *view)
{
    int i;
    for (i = 0; i < output->last_view_count && i < KMS_MAX_VIEWS; ++i)
        if (output->last_surface_ids[i] == view->surface_id)
            return output->last_surface_graphics_signatures[i] ==
                view->graphics_signature;
    return 0;
}

static int graphics_floor_div(int value, int divisor)
{
    if (value >= 0) return value / divisor;
    return -(((-value) + divisor - 1) / divisor);
}

static int graphics_ceil_div(int value, int divisor)
{
    if (value >= 0) return (value + divisor - 1) / divisor;
    return -((-value) / divisor);
}

/* Convert all visible retained graphics in a view into the smallest complete
   cell rectangle that contains them. The KMS renderer's damage unit is a
   cell, while Kitty placements may begin or end at a pixel offset. */
static int graphics_bounds_for_view(const BlitKmsSurfaceView *view,
                                    int *x, int *y, int *width, int *height)
{
    static BlitGraphicsDrawList list;
    BlitGraphicsDraw *draws;
    int draw_count;
    int draw_index;
    int cell_width;
    int cell_height;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int have_bounds = 0;

    if (view == NULL || view->graphics == NULL ||
        view->columns < 1 || view->rows < 1 ||
        view->cell_width < 1 || view->cell_height < 1)
        return 0;
    cell_width = view->cell_width;
    cell_height = view->cell_height;
    draw_count = blit_graphics_collect(view->graphics, view->graphics_count,
                                       &list);
    draws = list.draws;
    for (draw_index = 0; draw_index < draw_count; ++draw_index) {
        const BlitGraphicsDraw *draw = &draws[draw_index];
        int draw_right = draw->x + draw->width;
        int draw_bottom = draw->y + draw->height;
        if (!have_bounds || draw->x < left) left = draw->x;
        if (!have_bounds || draw->y < top) top = draw->y;
        if (!have_bounds || draw_right > right) right = draw_right;
        if (!have_bounds || draw_bottom > bottom) bottom = draw_bottom;
        have_bounds = 1;
    }
    if (!have_bounds) return 0;
    *x = graphics_floor_div(left, cell_width);
    *y = graphics_floor_div(top, cell_height);
    right = graphics_ceil_div(right, cell_width);
    bottom = graphics_ceil_div(bottom, cell_height);
    if (*x < 0) *x = 0;
    if (*y < 0) *y = 0;
    if (right > view->columns) right = view->columns;
    if (bottom > view->rows) bottom = view->rows;
    if (right <= *x || bottom <= *y) return 0;
    *width = right - *x;
    *height = bottom - *y;
    return 1;
}

static void include_cell_damage(int *damage_valid, int *damage_x,
                                int *damage_y, int *damage_width,
                                int *damage_height, int x, int y, int width,
                                int height)
{
    blit_damage_include(damage_valid, damage_x, damage_y, damage_width,
                        damage_height, x, y, width, height);
}

static int output_previous_graphics_bounds(const KmsOutput *output,
                                           const BlitKmsSurfaceView *view,
                                           int *x, int *y, int *width,
                                           int *height)
{
    int i;
    if (output == NULL || view == NULL) return 0;
    for (i = 0; i < output->last_view_count && i < KMS_MAX_VIEWS; ++i)
        if (output->last_surface_ids[i] == view->surface_id) {
            if (!output->last_surface_graphics_valid[i]) return 0;
            *x = output->last_surface_graphics_x[i];
            *y = output->last_surface_graphics_y[i];
            *width = output->last_surface_graphics_width[i];
            *height = output->last_surface_graphics_height[i];
            return 1;
        }
    return 0;
}

static void remember_output_views(KmsOutput *output,
                                  const BlitKmsSurfaceView *views,
                                  int view_count, int output_view_count)
{
    unsigned long long previous_ids[KMS_MAX_VIEWS];
    unsigned long long previous_revisions[KMS_MAX_VIEWS];
    unsigned long long previous_graphics_signatures[KMS_MAX_VIEWS];
    int previous_graphics_valid[KMS_MAX_VIEWS];
    int previous_graphics_x[KMS_MAX_VIEWS];
    int previous_graphics_y[KMS_MAX_VIEWS];
    int previous_graphics_width[KMS_MAX_VIEWS];
    int previous_graphics_height[KMS_MAX_VIEWS];
    int previous_count = output->last_view_count < KMS_MAX_VIEWS ?
        output->last_view_count : KMS_MAX_VIEWS;
    int view_index;
    int stored = 0;
    int i;

    if (previous_count < 0) previous_count = 0;
    for (i = 0; i < previous_count; ++i) {
        previous_ids[i] = output->last_surface_ids[i];
        previous_revisions[i] = output->last_surface_revisions[i];
        previous_graphics_signatures[i] =
            output->last_surface_graphics_signatures[i];
        previous_graphics_valid[i] =
            output->last_surface_graphics_valid[i];
        previous_graphics_x[i] = output->last_surface_graphics_x[i];
        previous_graphics_y[i] = output->last_surface_graphics_y[i];
        previous_graphics_width[i] =
            output->last_surface_graphics_width[i];
        previous_graphics_height[i] =
            output->last_surface_graphics_height[i];
    }
    output->last_view_count = output_view_count;
    for (view_index = 0; view_index < view_count &&
         stored < KMS_MAX_VIEWS; ++view_index) {
        if (views[view_index].display_id != output->info.id)
            continue;
        output->last_surface_ids[stored] = views[view_index].surface_id;
        output->last_surface_revisions[stored] =
            views[view_index].surface_revision;
        output->last_surface_graphics_signatures[stored] =
            views[view_index].graphics_signature;
        output->last_surface_origin_x[stored] = views[view_index].origin_x;
        output->last_surface_origin_y[stored] = views[view_index].origin_y;
        output->last_surface_graphics_valid[stored] =
            graphics_bounds_for_view(&views[view_index],
                                     &output->last_surface_graphics_x[stored],
                                     &output->last_surface_graphics_y[stored],
                                     &output->last_surface_graphics_width[stored],
                                     &output->last_surface_graphics_height[stored]);
        /* A synchronized view was not drawn.  Remembering the revision it
           carries mid-batch would make the release frame look like one that
           had already been presented, and it would never be drawn.  Keep the
           revision this output last actually put on screen. */
        if (views[view_index].synchronized) {
            for (i = 0; i < previous_count; ++i) {
                if (previous_ids[i] != views[view_index].surface_id)
                    continue;
                output->last_surface_revisions[stored] =
                    previous_revisions[i];
                output->last_surface_graphics_signatures[stored] =
                    previous_graphics_signatures[i];
                output->last_surface_graphics_valid[stored] =
                    previous_graphics_valid[i];
                output->last_surface_graphics_x[stored] = previous_graphics_x[i];
                output->last_surface_graphics_y[stored] = previous_graphics_y[i];
                output->last_surface_graphics_width[stored] =
                    previous_graphics_width[i];
                output->last_surface_graphics_height[stored] =
                    previous_graphics_height[i];
                break;
            }
        }
        ++stored;
    }
}

/* Whether a pointer of width x height at (x, y) shows on the output. */
static int pointer_rect_intersects_output(const KmsOutput *output, float x, float y,
                                          int visible, int width, int height)
{
    int local_x;
    int local_y;
    if (!visible) return 0;
    local_x = (int)x - output->info.x;
    local_y = (int)y - output->info.y;
    return local_x < output->mode.hdisplay && local_x + (width ? width : 12) > 0 &&
        local_y < output->mode.vdisplay && local_y + (height ? height : 18) > 0;
}

static int pointer_intersects_output(const KmsOutput *output,
                                     float x, float y, int visible)
{
    return pointer_rect_intersects_output(output, x, y, visible,
                                          output->pointer_width, output->pointer_height);
}

/* The previous pointer, at the size it was drawn at. */
static int previous_pointer_intersects_output(const KmsOutput *output)
{
    return pointer_rect_intersects_output(output, output->previous_pointer_x,
                                          output->previous_pointer_y,
                                          output->previous_pointer_visible,
                                          output->previous_pointer_width,
                                          output->previous_pointer_height);
}

static void restore_pointer_background(KmsOutput *output)
{
    int row;

    if (output == NULL || !output->pointer_background_valid)
        return;
    note_drawn(output, output->pointer_background_x, output->pointer_background_y,
               output->pointer_background_x + output->pointer_background_width,
               output->pointer_background_y + output->pointer_background_height);
    for (row = 0; row < output->pointer_background_height; ++row) {
        unsigned char *destination =
            (unsigned char *)output->back.map +
            (size_t)(output->pointer_background_y + row) * output->back.pitch +
            (size_t)output->pointer_background_x * 4;
        memcpy(destination, output->pointer_background +
               (size_t)row * KMS_POINTER_W * 4,
               (size_t)output->pointer_background_width * 4);
    }
    output->pointer_background_valid = 0;
}

/* The software pointer is composed into the persistent scene, but its
   underlying pixels are retained separately so pointer motion can repaint
   only the old and new footprints. Any non-full scene repaint must restore
   those pixels first, even when the pointer itself did not move. Otherwise an
   unrelated terminal update leaves the pointer in the scene and the next
   pointer move saves/restores that already-drawn pointer as if it were
   background, producing a cursor-shaped trail. */
static void prepare_repaint_buffer(KmsOutput *output, int full_redraw,
                                   int render_scene)
{
    if (full_redraw) {
        memset(output->back.map, 0, output->back.size);
        note_drawn(output, 0, 0, output->mode.hdisplay, output->mode.vdisplay);
        output->pointer_background_valid = 0;
    } else {
        if (!render_scene)
            copy_front_to_back(output);
        restore_pointer_background(output);
    }
}

static void save_pointer_background(KmsOutput *output, float x, float y)
{
    int left = (int)x - output->info.x;
    int top = (int)y - output->info.y;
    int right = left + (output->pointer_width ? output->pointer_width : 12);
    int bottom = top + (output->pointer_height ? output->pointer_height : 18);
    int row;

    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > output->mode.hdisplay) right = output->mode.hdisplay;
    if (bottom > output->mode.vdisplay) bottom = output->mode.vdisplay;
    if (left >= right || top >= bottom) {
        output->pointer_background_valid = 0;
        return;
    }
    output->pointer_background_x = left;
    output->pointer_background_y = top;
    output->pointer_background_width = right - left;
    output->pointer_background_height = bottom - top;
    for (row = 0; row < output->pointer_background_height; ++row) {
        const unsigned char *source =
            (const unsigned char *)output->back.map +
            (size_t)(top + row) * output->back.pitch + (size_t)left * 4;
        memcpy(output->pointer_background +
               (size_t)row * KMS_POINTER_W * 4, source,
               (size_t)output->pointer_background_width * 4);
    }
    output->pointer_background_valid = 1;
}

static void include_pointer_damage(const KmsOutput *output,
                                   const BlitKmsSurfaceView *view,
                                   float x, float y, int visible,
                                   int pointer_width, int pointer_height,
                                   int *damage_valid, int *damage_x,
                                   int *damage_y, int *damage_width,
                                   int *damage_height)
{
    int local_x;
    int local_y;
    int left;
    int top;
    int right;
    int bottom;
    int first_column;
    int first_row;
    int last_column;
    int last_row;
    int cw;
    int ch;
    if (!pointer_rect_intersects_output(output, x, y, visible, pointer_width, pointer_height)) return;
    local_x = (int)x - output->info.x;
    local_y = (int)y - output->info.y;
    cw = view->cell_width > 0 ? view->cell_width : KMS_FONT_W;
    ch = view->cell_height > 0 ? view->cell_height : KMS_FONT_H;
    left = local_x > view->origin_x ? local_x : view->origin_x;
    top = local_y > view->origin_y ? local_y : view->origin_y;
    right = local_x + (pointer_width ? pointer_width : 12);
    if (right > view->origin_x + view->columns*cw) right=view->origin_x+view->columns*cw;
    bottom = local_y + (pointer_height ? pointer_height : 18);
    if (bottom > view->origin_y + view->rows*ch) bottom=view->origin_y+view->rows*ch;
    if (left >= right || top >= bottom) return;
    first_column = (left - view->origin_x) / cw;
    first_row = (top - view->origin_y) / ch;
    last_column = (right - view->origin_x + cw - 1) / cw;
    last_row = (bottom - view->origin_y + ch - 1) / ch;
    if (first_column < 0) first_column = 0;
    if (first_row < 0) first_row = 0;
    if (last_column > view->columns) last_column = view->columns;
    if (last_row > view->rows) last_row = view->rows;
    if (first_column >= last_column || first_row >= last_row) return;
    include_cell_damage(damage_valid, damage_x, damage_y, damage_width,
                        damage_height, first_column, first_row,
                        last_column - first_column, last_row - first_row);
}

static int view_has_content(const BlitKmsSurfaceView *view)
{
    int y;
    int x;
    if (view == NULL || view->grid == NULL)
        return 0;
    for (y = 0; y < view->rows; ++y)
        for (x = 0; x < view->columns; ++x)
            if (view->grid[y].cells[x].codepoint > 32)
                return 1;
    return 0;
}

static int all_outputs_have_content(const BlitKms *kms,
                                    const BlitKmsSurfaceView *views,
                                    int view_count)
{
    int output_index;
    int view_index;
    if (kms == NULL || views == NULL || view_count < 1)
        return 0;
    for (output_index = 0; output_index < kms->output_count; ++output_index) {
        int found = 0;
        for (view_index = 0; view_index < view_count; ++view_index) {
            if (views[view_index].display_id !=
                kms_output(kms, output_index)->info.id)
                continue;
            if (view_has_content(&views[view_index])) {
                found = 1;
                break;
            }
        }
        if (!found) return 0;
    }
    return 1;
}

static void kms_gles_detach(BlitKms *kms, KmsOutput *output, const char *reason);
static void kms_gles_attach(BlitKms *kms, KmsOutput *output);
#include "blit_kms_hotplug.h"

static void kms_gles_detach(BlitKms *kms, KmsOutput *output, const char *reason);
#include "blit_kms_gles.c"

static void kms_gles_release_bo(BlitKms *kms, KmsOutput *output,
                               void **bo, uint32_t *fb)
{
    if (*fb != 0) drmModeRmFB(kms->fd, *fb);
    if (*bo != NULL) blit_gles_release(kms->gles, output->gles_target, *bo);
    *bo = NULL;
    *fb = 0;
}

/* Back to the CPU compositor for this output, keeping the reason. The CPU
   frame is composed regardless, so the next flip simply uses it. */
static void kms_gles_detach(BlitKms *kms, KmsOutput *output, const char *reason)
{
    if (output->gles_target != NULL) {
        kms_gles_release_bo(kms, output, &output->gles_next_bo, &output->gles_next_fb);
        kms_gles_release_bo(kms, output, &output->gles_pending_bo, &output->gles_pending_fb);
        kms_gles_release_bo(kms, output, &output->gles_shown_bo, &output->gles_shown_fb);
        blit_gles_scene_close(kms->gles, output->gles_scene);
        output->gles_scene = NULL;
        blit_gles_target_close(kms->gles, output->gles_target);
        output->gles_target = NULL;
        output->cpu_scene_stale = 1;
    }
    /* ADR 0208: no history, so nothing fading and no frame clock for it. */
    output->info.effects_burn_in_panes = 0;
    output->info.effects_burn_in_fading = 0;
    output->info.effects_burn_in_faded = 255;
    snprintf(output->info.compositor, sizeof(output->info.compositor), "cpu");
    snprintf(output->info.presentation_unavailable,
             sizeof(output->info.presentation_unavailable), "cpu compositor");
    if (reason != NULL) {
        snprintf(output->info.compositor_reason,
                 sizeof(output->info.compositor_reason), "%s", reason);
        if (kms->gles_requested)
            fprintf(stderr, "blit: GLES compositor off for connector=%u: %s\n",
                    output->connector, reason);
    }
}

static void kms_gles_attach(BlitKms *kms, KmsOutput *output)
{
    char error[160];
    snprintf(output->info.compositor_requested,
             sizeof(output->info.compositor_requested), "%s",
             kms->gles_requested ? "gles" : "cpu");
    snprintf(output->info.compositor, sizeof(output->info.compositor), "cpu");
    output->info.compositor_reason[0] = '\0';
    snprintf(output->info.presentation_unavailable,
             sizeof(output->info.presentation_unavailable), "cpu compositor");
    if (!kms->gles_requested) return;
    if (kms->gles == NULL) {
        kms_gles_detach(kms, output, kms->gles_error);
        return;
    }
    /* Tests only: one connector composed by the CPU beside GPU-composed
       ones, the mix ADR 0223's all-or-nothing rule is about. */
    if (getenv("BLIT_TEST_MODE") != NULL && strcmp(getenv("BLIT_TEST_MODE"), "1") == 0 &&
        getenv("BLIT_TEST_GLES_CPU_CONNECTOR") != NULL &&
        strtoul(getenv("BLIT_TEST_GLES_CPU_CONNECTOR"), NULL, 10) == output->connector) {
        kms_gles_detach(kms, output, "test: this connector is composed by the CPU");
        return;
    }
    error[0] = '\0';
    output->gles_target = blit_gles_target_open(kms->gles, output->mode.hdisplay,
                                                output->mode.vdisplay,
                                                error, sizeof(error));
    if (output->gles_target == NULL) {
        kms_gles_detach(kms, output, error);
        return;
    }
    snprintf(output->info.compositor, sizeof(output->info.compositor), "gles");
    snprintf(output->info.presentation_unavailable,
             sizeof(output->info.presentation_unavailable), "%s",
             blit_gles_presents(kms->gles) ? "" : "no highp fragment precision");
    snprintf(output->info.compositor_renderer,
             sizeof(output->info.compositor_renderer), "%s",
             blit_gles_identity(kms->gles));
}

/* GBM: the buffer GLES just drew becomes the next scanout buffer. */
static int kms_gles_lock_scanout(BlitKms *kms, KmsOutput *output)
{
    uint32_t handle = 0, pitch = 0;
    output->gles_next_bo = blit_gles_lock_front(kms->gles, output->gles_target,
                                                &handle, &pitch);
    if (output->gles_next_bo == NULL ||
        drmModeAddFB(kms->fd, output->mode.hdisplay, output->mode.vdisplay, 24, 32,
                     pitch, handle, &output->gles_next_fb) < 0) {
        output->gles_next_fb = 0;
        kms_gles_detach(kms, output, "GBM buffer cannot be scanned out");
        return -1;
    }
    return 0;
}

static int kms_gles_surfaceless(void)
{
    const char *platform = getenv("BLIT_GLES_PLATFORM");
    return platform != NULL && strcmp(platform, "surfaceless") == 0;
}

/* Step 2: the CPU frame in back is drawn by GLES. Surfaceless (tests) reads
   the result back into back, so every screenshot shows GLES output; GBM
   locks the drawn buffer for the flip. */
static int kms_gles_frame(BlitKms *kms, KmsOutput *output)
{
    char error[160];
    uint32_t handle = 0, pitch = 0;
    if (output->gles_target == NULL) return 0;
    error[0] = '\0';
    /* The RAM scene, never the scanout buffer: that mapping is
       write-combined, and reading it back cost ~69 ms a frame on the host. */
    if (blit_gles_draw_frame(kms->gles, output->gles_target,
                             output->scene != NULL &&
                                 output->scene_size == output->back.size ?
                                 output->scene : output->back.map,
                             (int)output->back.pitch, error, sizeof(error)) < 0) {
        kms_gles_detach(kms, output, error);
        return -1;
    }
    if (getenv("BLIT_GLES_PLATFORM") != NULL &&
        strcmp(getenv("BLIT_GLES_PLATFORM"), "surfaceless") == 0) {
        if (blit_gles_read_frame(kms->gles, output->gles_target, output->back.map,
                                 (int)output->back.pitch) < 0) {
            kms_gles_detach(kms, output, "GLES readback failed");
            return -1;
        }
        if (output->back.stale != NULL)     /* GLES's rendering of it, not the scene */
            memset(output->back.stale, 1, output->mode.vdisplay);
        ++output->info.gles_frames;
        output->info.gles_uploaded_rows =
            blit_gles_uploaded_rows(output->gles_target);
        return 0;
    }
    (void)handle; (void)pitch;
    if (kms_gles_lock_scanout(kms, output) < 0) return -1;
    ++output->info.gles_frames;
    output->info.gles_uploaded_rows =
        blit_gles_uploaded_rows(output->gles_target);
    return 0;
}

BlitKms *blit_kms_new(BlitFont *font, BlitFont *wide_font)
{
    BlitKms *kms = (BlitKms *)calloc(1, sizeof(BlitKms));
    if (kms != NULL) { kms->fd = -1; kms->font = font;
    kms->monitor_socket = kms->monitor_stop[0] = kms->monitor_stop[1] = -1;
    pthread_mutex_init(&kms->monitor_lock, NULL);
    kms->wide_font = wide_font; }
    return kms;
}

void blit_kms_set_phase_hook(BlitKms *kms, void (*hook)(void *ctx, const char *phase), void *ctx)
{
    if (kms == NULL) return;
    kms->phase_hook = hook;
    kms->phase_ctx = ctx;
}

static void kms_phase(BlitKms *kms, const char *phase)
{
    if (kms->phase_hook) kms->phase_hook(kms->phase_ctx, phase);
}

int blit_kms_open(BlitKms *kms, char *error, size_t error_capacity)
{
    KmsSnapshot snapshot;
    const char *configured;
    if (kms == NULL) return -1;
    /* Tests only: a display device whose open hangs (Gitea #162). */
    if (getenv("BLIT_TEST_DRM_HANG_MS") != NULL && getenv("BLIT_TEST_MODE") != NULL &&
        strcmp(getenv("BLIT_TEST_MODE"), "1") == 0)
        usleep((useconds_t)atoi(getenv("BLIT_TEST_DRM_HANG_MS")) * 1000U);
    kms->fd = open(getenv("BLIT_DRM_DEVICE") ? getenv("BLIT_DRM_DEVICE") :
                   "/dev/dri/card0", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (kms->fd < 0) { set_error(error, error_capacity, strerror(errno)); return -1; }
    configured = getenv("BLIT_KMS_COMPOSITOR");
    kms->gles_requested = configured != NULL && strcmp(configured, "gles") == 0;
    if (kms->gles_requested && getenv("BLIT_KMS_GLES_BLOCKED") != NULL) {
        snprintf(kms->gles_error, sizeof(kms->gles_error), "%s",
                 getenv("BLIT_KMS_GLES_BLOCKED"));
        fprintf(stderr, "blit: GLES compositor not started: %s\n", kms->gles_error);
    } else if (kms->gles_requested) {
        const char *platform = getenv("BLIT_GLES_PLATFORM");
        kms_phase(kms, "gles");
        /* Tests only: a GPU start that hangs rather than fails (issue #109).
           The console watchdog ends such a start; the guard marker written
           before it sends the next start to the CPU. */
        if (getenv("BLIT_TEST_GLES_HANG_MS") != NULL && getenv("BLIT_TEST_MODE") != NULL &&
            strcmp(getenv("BLIT_TEST_MODE"), "1") == 0)
            usleep((useconds_t)atoi(getenv("BLIT_TEST_GLES_HANG_MS")) * 1000U);
        kms->gles = platform != NULL && strcmp(platform, "surfaceless") == 0 ?
            blit_gles_open_surfaceless(kms->gles_error, sizeof(kms->gles_error)) :
            blit_gles_open_gbm(kms->fd, kms->gles_error, sizeof(kms->gles_error));
        kms_phase(kms, "drm");
        if (kms->gles != NULL)
            fprintf(stderr, "blit: GLES compositor: %s\n", blit_gles_identity(kms->gles));
        else
            fprintf(stderr, "blit: GLES compositor unavailable, using CPU: %s\n",
                    kms->gles_error);
    }
    configured = getenv("BLIT_KMS_SCREENSHOT_DIR");
    if (configured != NULL) snprintf(kms->screenshot_dir, sizeof(kms->screenshot_dir), "%s", configured);
    configured = getenv("BLIT_KMS_SCREENSHOT_AFTER");
    kms->screenshot_after = configured ? strtoul(configured, NULL, 10) : 30;
    configured = getenv("BLIT_KMS_CELL_WIDTH");
    if (configured != NULL) kms->cell_width_override = atoi(configured);
    if (kms->cell_width_override < 5 || kms->cell_width_override > 32) kms->cell_width_override = 0;
    if (kms_read_snapshot(kms, &snapshot) < 0) {
        set_error(error, error_capacity, "DRM connector snapshot unavailable"); return -1;
    }
    if (kms_start_monitor(kms) < 0) {
        set_error(error, error_capacity, "DRM connector monitor unavailable"); return -1;
    }
    kms_reconcile_snapshot(kms, &snapshot);
    return 0;
}

int blit_kms_suspend(BlitKms *kms)
{
    int i;
    if (kms == NULL) return -1;
    if (kms->suspended) return 0;
    for (i = 0; i < kms->output_count; ++i) {
        KmsOutput *output = kms_output(kms, i);
        if (wait_flip(kms, output) < 0) return -1;
        if (output->old_crtc && output->old_crtc->mode_valid &&
            drmModeSetCrtc(kms->fd, output->old_crtc->crtc_id,
                output->old_crtc->buffer_id, output->old_crtc->x,
                output->old_crtc->y, &output->connector, 1,
                &output->old_crtc->mode) < 0) return -1;
    }
    if (drmDropMaster(kms->fd) < 0) return -1;
    kms->suspended = 1;
    return 0;
}

int blit_kms_resume(BlitKms *kms)
{
    int i;
    if (kms == NULL) return -1;
    if (!kms->suspended) return 0;
    if (drmSetMaster(kms->fd) < 0) return -1;
    for (i = 0; i < kms->output_count; ++i) {
        KmsOutput *output = kms_output(kms, i);
        /* Existing buffers remain allocated. Repaint and modeset once;
           damage accumulated while another VT owned scanout is not enough. */
        output->last_view_count = -1;
        output->modeset_fallback = 1;
        output->pointer_state_valid = 0;
        output->pointer_background_valid = 0;
        output->under_count = 0;
        /* What the buffers held may be gone too. */
        note_drawn(output, 0, 0, output->mode.hdisplay, output->mode.vdisplay);
    }
    kms->suspended = 0;
    return 0;
}

int blit_kms_display_count(const BlitKms *kms) { return kms ? kms->output_count : 0; }

unsigned long long blit_kms_inventory_revision(const BlitKms *kms)
{
    return kms ? kms->inventory_revision : 0;
}

void blit_kms_hotplug_info(BlitKms *kms, BlitKmsHotplugInfo *info)
{
    memset(info, 0, sizeof(*info));
    if (kms == NULL) return;
    info->inventory_revision = kms->inventory_revision;
    info->observer = kms->monitor_started;
    snprintf(info->error, sizeof(info->error), "%s", kms->hotplug_error);
    pthread_mutex_lock(&kms->monitor_lock);
    info->uevents = kms->monitor_socket >= 0;
    info->scans = kms->monitor_scans;
    info->last_scan_ms = kms->monitor_last_scan_ms;
    pthread_mutex_unlock(&kms->monitor_lock);
}

int blit_kms_fd(const BlitKms *kms)
{
    return kms != NULL ? kms->fd : -1;
}

int blit_kms_service(BlitKms *kms, int readable)
{
    drmEventContext context;
    int i;
    int changed = 0;
    long long now;
    long long timeout_us;

    if (kms == NULL) return -1;
    if (kms->suspended) return 0;
    if (readable) {
        memset(&context, 0, sizeof(context));
        context.version = DRM_EVENT_CONTEXT_VERSION;
        context.page_flip_handler = kms_flip_event;
        if (drmHandleEvent(kms->fd, &context) < 0) return -1;
        for (i = 0; i < kms->output_count; ++i)
            if (!kms_output(kms, i)->flip_pending)
                changed = 1;
    }
    if (kms->monitor_started) {
        KmsSnapshot snapshot;
        int available = 0;
        pthread_mutex_lock(&kms->monitor_lock);
        if (kms->snapshot_revision != kms->applied_snapshot_revision) {
            snapshot = kms->snapshot;
            kms->applied_snapshot_revision = kms->snapshot_revision;
            available = 1;
        }
        pthread_mutex_unlock(&kms->monitor_lock);
        if (available && kms_reconcile_snapshot(kms, &snapshot)) changed = 1;
    }
    now = kms_now_us();
    timeout_us = (long long)kms_flip_timeout_ms() * 1000LL;
    for (i = 0; i < kms->output_count; ++i) {
        KmsOutput *output = kms_output(kms, i);
        if (output->info.presentation_state == BLIT_KMS_PRESENTATION_FAILED)
            continue;
        if (!output->flip_pending || output->flip_started_us <= 0 ||
            now - output->flip_started_us < timeout_us)
            continue;
        output->modeset_fallback = 1;
        output->flip_pending = 0;
        output->flip_started_us = 0;
        output->info.presentation_state = BLIT_KMS_PRESENTATION_RECOVERING;
        fprintf(stderr,
                "blit: KMS page-flip timeout on connector=%u; entering modeset recovery\n",
                output->connector);
        changed = 1;
    }
    return changed;
}

int blit_kms_display_info(const BlitKms *kms, int index, BlitKmsDisplayInfo *info)
{
    if (kms == NULL || info == NULL || index < 0 || index >= kms->output_count) return -1;
    *info = kms_output(kms, index)->info;
    return 0;
}

void blit_kms_request_animation(BlitKms *kms, uint32_t output_mask)
{
    if (kms != NULL) kms->animation_mask |= output_mask;
}

unsigned long long blit_kms_hud_frames(const BlitKms *kms, int index)
{
    if (kms == NULL || index < 0 || index >= kms->output_count) return 0;
    return kms_output(kms, index)->info.hud_frames;
}

int blit_kms_output_presenting(const BlitKms *kms, int index)
{
    if (kms == NULL || index < 0 || index >= kms->output_count) return 0;
    return kms_output(kms, index)->info.presentation_state == BLIT_KMS_PRESENTATION_PRESENTING;
}

int blit_kms_output_failed(const BlitKms *kms, int index)
{
    if (kms == NULL || index < 0 || index >= kms->output_count) return 0;
    return kms_output(kms, index)->info.presentation_state == BLIT_KMS_PRESENTATION_FAILED;
}

const char *blit_kms_burn_in_unavailable(const BlitKms *kms, int index)
{
    const char *reason = blit_kms_presentation_unavailable(kms, index);
    if (reason[0] != '\0') return reason;
    return blit_gles_burns(kms->gles) ? "" : "no blend minmax";
}

int blit_kms_burn_in_fading(const BlitKms *kms, int index)
{
    if (kms == NULL || index < 0 || index >= kms->output_count) return 0;
    return kms_output(kms, index)->info.effects_burn_in_fading;
}

const char *blit_kms_presentation_unavailable(const BlitKms *kms, int index)
{
    if (kms == NULL || index < 0 || index >= kms->output_count) return "cpu compositor";
    return kms_output(kms, index)->info.presentation_unavailable;
}

uint32_t blit_kms_ready_output_mask(const BlitKms *kms)
{
    uint32_t mask = 0;
    int i;
    if (kms == NULL) return 0;
    for (i = 0; i < kms->output_count; ++i)
        if (!kms_output(kms, i)->flip_pending &&
            kms_output(kms, i)->info.presentation_state != BLIT_KMS_PRESENTATION_FAILED)
            mask |= 1U << i;
    return mask;
}

int blit_kms_set_display_position(BlitKms *kms, int index, int x, int y)
{
    if (kms == NULL || index < 0 || index >= kms->output_count) return -1;
    kms_output(kms, index)->info.x = x;
    kms_output(kms, index)->info.y = y;
    return 0;
}

/* ADR 0204: an output's zoom. A change repaints it in full, at a size the
   GPU's scene is made again for, and moves its pointer. */
int blit_kms_wish_mode(BlitKms *kms, const char *connector, int width, int height, double refresh_hz)
{
    int w;
    if (kms == NULL || connector == NULL || connector[0] == '\0') return -1;
    for (w = 0; w < kms->wish_count; ++w)
        if (strcmp(kms->wishes[w].connector, connector) == 0) break;
    if (w == kms->wish_count) {
        if (kms->wish_count == KMS_MAX_OUTPUTS) return -1;
        ++kms->wish_count;
        snprintf(kms->wishes[w].connector, sizeof(kms->wishes[w].connector), "%s", connector);
    }
    kms->wishes[w].width = width > 0 ? width : 0;
    kms->wishes[w].height = width > 0 ? height : 0;
    kms->wishes[w].refresh_hz = width > 0 && refresh_hz > 0 ? refresh_hz : 0;
    return 0;
}

void blit_kms_keep_order(BlitKms *kms, const uint32_t *connectors, int count)
{
    int i, j, k, placed = 0;
    if (kms == NULL) return;
    for (i = 0; i < count; ++i)
        for (j = placed; j < kms->output_count; ++j)
            if (kms_output(kms, j)->connector == connectors[i]) {
                int slot = kms->slots[j];
                for (k = j; k > placed; --k) kms->slots[k] = kms->slots[k - 1];
                kms->slots[placed++] = slot;
                break;
            }
}

int blit_kms_apply_modes(BlitKms *kms, char *error, size_t error_capacity)
{
    uint32_t order[KMS_MAX_OUTPUTS];
    int count, i, j, w;
    if (kms == NULL || !kms->reconciled_valid) return 0;
    count = kms->output_count;
    for (i = 0; i < count; ++i) order[i] = kms_output(kms, i)->connector;
    kms_reconcile_snapshot(kms, &kms->reconciled);
    /* A rebuilt output comes back last; it goes back to its place, so the
       first display stays the first. */
    blit_kms_keep_order(kms, order, count);
    /* Every wished connector that is connected is live, at its wish. */
    for (w = 0; w < kms->wish_count; ++w) {
        const KmsConnector *c = NULL;
        int m;
        for (j = 0; j < kms->reconciled.count; ++j)
            if (strcmp(kms->reconciled.connectors[j].name, kms->wishes[w].connector) == 0)
                c = &kms->reconciled.connectors[j];
        if (c == NULL) continue;
        m = wished_mode(kms, c->name, c->modes, c->mode_count);
        for (j = 0; j < kms->output_count; ++j)
            if (kms_output(kms, j)->connector == c->id) break;
        if (j == kms->output_count) {
            set_error(error, error_capacity, kms->hotplug_error[0] ? kms->hotplug_error : "output not brought up");
            return -1;
        }
        if (m >= 0 && memcmp(&c->modes[m], &kms_output(kms, j)->mode, sizeof(c->modes[m])) != 0) {
            set_error(error, error_capacity, "output not at the mode asked for");
            return -1;
        }
    }
    return 0;
}

int blit_kms_set_zoom(BlitKms *kms, int index, int zoom)
{
    KmsOutput *output;
    if (kms == NULL || index < 0 || index >= kms->output_count) return -1;
    output = kms_output(kms, index);
    if (zoom <= 100) zoom = 100;
    if ((output->zoom <= 100 ? 100 : output->zoom) == zoom) return 0;
    output->zoom = zoom;
    free(output->zoom_columns);
    output->zoom_columns = NULL;
    output->zoom_columns_width = 0;
    output->initialized = 0;
    output->pointer_state_valid = 0;
    output->pointer_background_valid = 0;
    output->under_count = 0;
    output->gles_scene_fresh = 1;
    if (output->gles_scene != NULL && kms->gles != NULL) {
        blit_gles_scene_close(kms->gles, output->gles_scene);
        output->gles_scene = NULL;
    }
    return 0;
}

int blit_kms_cell_width(const BlitKms *kms)
{
    if (kms != NULL && kms->cell_width_override > 0)
        return kms->cell_width_override;
    return kms != NULL ? blit_font_width(kms->font) : KMS_FONT_W;
}

int blit_kms_cell_height(const BlitKms *kms)
{
    return kms != NULL ? blit_font_height(kms->font) : KMS_FONT_H;
}

void blit_kms_set_pointer_art(BlitKms *kms, const BlitPointerArt *art)
{
    int i;
    if (kms == NULL || art == NULL || !art->revision) return;
    kms->pointer_art = art;
    if (kms->pointer_art_revision == art->revision) return;
    kms->pointer_art_revision = art->revision;
    /* A new size, as a new shape, stays incremental: the saved background
       restores the old footprint at the size it was saved at, and the old
       footprint's damage is taken at the size it was drawn at
       (previous_pointer_width; ADR 0234). */
    kms->pointer_art_width = art->width;
    kms->pointer_art_height = art->height;
    for (i = 0; i < kms->output_count; ++i)
        kms_output(kms,i)->pointer_state_valid = 0;
}

void blit_kms_set_hud(BlitKms *kms, const BlitKmsHud *huds, int count)
{
    if (kms == NULL) return;
    if (count < 0 || huds == NULL) count = 0;
    if (count > KMS_MAX_OUTPUTS) count = KMS_MAX_OUTPUTS;
    if (count > 0) memcpy(kms->huds, huds, sizeof(huds[0]) * (size_t)count);
    kms->hud_count = count;
}

/* One blit_kms_present call, as its outputs see it. */
typedef struct {
    const BlitKmsSurfaceView *views;
    int view_count;
    const BlitKmsOverlay *overlays;
    int overlay_count;
    /* Where the pointer's picture starts: its position less its hotspot. */
    float x, y, hotspot_x, hotspot_y;
    int pointer_visible;
    unsigned long long visual_revision;
    int hold_scene;
    int capture;
    uint32_t output_mask, screenshot_output_mask;
    uint32_t *submitted, *deferred;     /* either may be NULL */
} KmsPresentRequest;

/* One output's frame, from the decision to draw it to its submission. */
typedef struct {
    const BlitKmsHud *hud;
    float pointer_x, pointer_y;         /* request's, placed on a zoomed output */
    int pointer_changed, pointer_affects;
    int full_redraw;
    int view_count;                     /* the views on this output */
    int modeset;
    int trace;
    long long started, draw_started, flip_started;
} KmsFrame;

/* Whether the output at `index` is to be drawn now, and what about it changed.
   An output waiting for its flip is deferred. */
static int kms_frame_due(BlitKms *kms, KmsOutput *output, int index,
                         const KmsPresentRequest *request, KmsFrame *frame)
{
    int view_index, output_changed, animated_only, hud_only;
    /* ADR 0203: what changed, for why this frame is presented. */
    int scene_changed = 0, pictures_changed = 0, reason_counted = 0;
    /* ADR 0204: the pointer's position is logical; on a zoomed output it
       is drawn at its normal size where that position shows, so here it
       is offset from the output in physical pixels, hotspot kept. */
    frame->pointer_x = request->x;
    frame->pointer_y = request->y;
    if (output->zoom > 100) {
        frame->pointer_x = output->info.x + (request->x + request->hotspot_x - output->info.x) *
            (float)output->zoom / 100.0f - request->hotspot_x;
        frame->pointer_y = output->info.y + (request->y + request->hotspot_y - output->info.y) *
            (float)output->zoom / 100.0f - request->hotspot_y;
    }
    output->pointer_width = kms->pointer_art ? kms->pointer_art->width : 12;
    output->pointer_height = kms->pointer_art ? kms->pointer_art->height : 18;
    if (output->info.presentation_state == BLIT_KMS_PRESENTATION_FAILED)
        return 0;
    if (!(request->output_mask & (1U << index)))
        return 0;
    frame->pointer_changed = !output->pointer_state_valid ||
        output->previous_pointer_x != frame->pointer_x ||
        output->previous_pointer_y != frame->pointer_y ||
        output->previous_pointer_visible != request->pointer_visible;
    frame->pointer_affects = frame->pointer_changed &&
        (previous_pointer_intersects_output(output) ||
         pointer_intersects_output(output, frame->pointer_x, frame->pointer_y,
                                   request->pointer_visible));
    if (frame->pointer_affects)
        ++output->info.pointer_change_requests;
    /* A scene fence permits only cursor composition over an already
       committed buffer. No first frame or invalidated cache is safe. */
    if (request->hold_scene && !output->initialized) {
        if (frame->pointer_affects)
            ++output->info.pointer_frame_deferred;
        return 0;
    }
    frame->started = kms_now_us();
    frame->hud = output_hud(kms, output);
    frame->full_redraw = !output->initialized ||
        output->last_visual_revision != request->visual_revision ||
        !output_hud_in_place(output, frame->hud);
    for (view_index = 0; view_index < request->view_count; ++view_index)
        if (request->views[view_index].display_id == output->info.id)
            ++frame->view_count;
    if (frame->view_count != output->last_view_count)
        frame->full_redraw = 1;
    output_changed = frame->full_redraw ||
        (request->capture && !(kms->screenshot_done_mask & (1U << index))) ||
        (request->screenshot_output_mask & (1U << index)) != 0 ||
        frame->pointer_affects;
    /* An animated effect due on this output: presented with the scene as
       it is (ADR 0188). Counted only when nothing else asked for it. */
    animated_only = !output_changed && (kms->animation_mask & (1U << index)) != 0;
    /* ADR 0203: the panel changed and nothing else did; counted apart,
       so the frame rate it shows leaves its own frames out. */
    hud_only = !output_changed && !request->hold_scene && frame->hud != NULL &&
        frame->hud->revision != output->hud_revision;
    /* Inspect scene changes even when pointer/capture work has already
       scheduled this output. Relocation must clear the old bounds. */
    for (view_index = 0; !request->hold_scene && view_index < request->view_count; ++view_index) {
        if (request->views[view_index].display_id != output->info.id ||
            request->views[view_index].synchronized)
            continue;
        if (!output_view_unchanged(output, &request->views[view_index])) {
            if (output_view_origin_changed(output, &request->views[view_index]))
                frame->full_redraw = 1;
            output_changed = 1;
            scene_changed = 1;
            if (!output_graphics_unchanged(output, &request->views[view_index]))
                pictures_changed = 1;
        }
    }
    /* A page-flipped buffer is owned by the CRTC until its event arrives.
       Do not block the gateway waiting for it: leave this output intact
       and retry it after the main loop services the DRM event. */
    if (output->flip_pending && getenv("BLIT_KMS_MODESET") == NULL &&
        !output->modeset_fallback) {
        if (frame->pointer_affects)
            ++output->info.pointer_frame_deferred;
        if (request->deferred != NULL)
            *request->deferred |= 1U << index;
        return 0;
    }
    /* A render request can be generated by a PTY or control event that
       does not alter this output.  Do not submit a page flip in that
       case: page flips are not a heartbeat, and repeatedly submitting
       unchanged buffers makes a slow KMS driver look hung while wasting
       a CPU and event slot on every display. */
    if (animated_only && !output_changed) {
        output_changed = 1;
        reason_counted = 1;
        ++output->info.effects_animation_frames;
    }
    if (hud_only && !output_changed) {
        output_changed = 1;
        reason_counted = 1;
        ++output->info.hud_frames;
    }
    kms->animation_mask &= ~(1U << index);
    if (!output_changed)
        return 0;
    /* One reason a frame, the first that applies: an animation tick or
       the panel (above), new picture pixels, the pointer alone, changed
       cells. Frames for anything else -- a full redraw, a capture -- are
       the rest of present_calls. */
    if (!reason_counted && pictures_changed)
        ++output->info.picture_frames;
    else if (!reason_counted && frame->pointer_affects && !scene_changed && !frame->full_redraw)
        ++output->info.pointer_frames;
    else if (!reason_counted && scene_changed && !frame->full_redraw)
        ++output->info.text_frames;
    if (request->hold_scene)
        frame->full_redraw = 0;
    /* A timeout requests one recovery modeset.  It must not turn the
       normal frame path into a modeset-per-frame loop: that produces
       visible blanking and can make a slow KMS driver appear frozen. */
    frame->modeset = getenv("BLIT_KMS_MODESET") != NULL ||
        output->modeset_fallback;
    if (frame->modeset)
        output->flip_pending = 0;
    return 1;
}

/* One view, drawn into the scene over the cells that changed, the pointer's old
   and new places and its moved pictures; all of it in a full redraw. */
static void kms_compose_view(BlitKms *kms, KmsOutput *output, const KmsPresentRequest *request,
                             const KmsFrame *frame, const BlitKmsSurfaceView *view, int zoomed)
{
    BlitKmsSurfaceView draw = *view;
    int pointer_damage = 0;
    int graphics_view_changed = 0;
    /* Hold the last presented pixels.  They are already in this
       buffer: a non-full frame is rebuilt from the front buffer
       above, so leaving the view undrawn preserves it.  A genuine
       full redraw started from a cleared buffer and has nothing
       left to hold, so the current cells are drawn -- one tear
       rather than a hole. */
    if (view->synchronized && !frame->full_redraw)
        return;
    if (view->synchronized &&
        view->synchronized_drawn != NULL)
        *view->synchronized_drawn = 1;
    /* A zoomed output's pointer is outside the logical scene. */
    if (frame->pointer_changed && !zoomed) {
        int pointer_x0 = 0, pointer_y0 = 0;
        int pointer_width = 0, pointer_height = 0;
        include_pointer_damage(output, view,
                               output->previous_pointer_x,
                               output->previous_pointer_y,
                               output->previous_pointer_visible,
                               output->previous_pointer_width,
                               output->previous_pointer_height,
                               &pointer_damage, &pointer_x0,
                               &pointer_y0, &pointer_width,
                               &pointer_height);
        include_pointer_damage(output, view,
                               frame->pointer_x, frame->pointer_y,
                               request->pointer_visible, output->pointer_width,
                               output->pointer_height, &pointer_damage,
                               &pointer_x0, &pointer_y0,
                               &pointer_width, &pointer_height);
        if (pointer_damage)
            include_cell_damage(&draw.damage_valid,
                                &draw.damage_x, &draw.damage_y,
                                &draw.damage_width,
                                &draw.damage_height, pointer_x0,
                                pointer_y0, pointer_width,
                                pointer_height);
    }
    if (pointer_damage) draw.damage_valid = 1;
    /* The server supplies complete old/new descriptor damage.
       Unknown callers retain the conservative union of all old
       and current graphics; never trust a partial cell-only
       rectangle to cover a graphics deletion by itself. */
    graphics_view_changed = !frame->full_redraw &&
        !output_graphics_unchanged(output, view);
    if (graphics_view_changed && !view->graphics_damage_complete) {
        int current_x;
        int current_y;
        int current_width;
        int current_height;
        int previous_x;
        int previous_y;
        int previous_width;
        int previous_height;
        int bounds_valid = 0;
        if (graphics_bounds_for_view(view,
                                     &current_x, &current_y,
                                     &current_width,
                                     &current_height)) {
            include_cell_damage(&draw.damage_valid,
                                &draw.damage_x, &draw.damage_y,
                                &draw.damage_width,
                                &draw.damage_height, current_x,
                                current_y, current_width,
                                current_height);
            bounds_valid = 1;
        }
        if (output_previous_graphics_bounds(
                output, view, &previous_x,
                &previous_y, &previous_width, &previous_height)) {
            include_cell_damage(&draw.damage_valid,
                                &draw.damage_x, &draw.damage_y,
                                &draw.damage_width,
                                &draw.damage_height, previous_x,
                                previous_y, previous_width,
                                previous_height);
            bounds_valid = 1;
        }
        /* If a scene mutation cannot be bounded, preserve the
           old correctness contract and repaint the whole view. */
        if (!bounds_valid) {
            draw.damage_valid = 1;
            draw.damage_x = 0;
            draw.damage_y = 0;
            draw.damage_width = draw.columns;
            draw.damage_height = draw.rows;
        }
    }
    if (!frame->full_redraw && output_view_unchanged(output,
                                               view) &&
        !pointer_damage)
        return;
    if (pointer_damage) draw.damage_valid = 1;
    if (!frame->full_redraw && (view->damage_valid ||
                         graphics_view_changed)) {
        int damage_x = draw.damage_x;
        int damage_y = draw.damage_y;
        int damage_right = damage_x + draw.damage_width;
        int damage_bottom = damage_y + draw.damage_height;
        int cw = view->cell_width > 0 ?
            view->cell_width : KMS_FONT_W;
        int ch = view->cell_height > 0 ?
            view->cell_height : KMS_FONT_H;
        if (!draw.damage_valid) {
            damage_x = view->damage_x;
            damage_y = view->damage_y;
            damage_right = damage_x + view->damage_width;
            damage_bottom = damage_y + view->damage_height;
        }
        fill_rect(output,
                  view->origin_x + damage_x * cw,
                  view->origin_y + damage_y * ch,
                  (damage_right - damage_x) * cw,
                  (damage_bottom - damage_y) * ch, 0);
    }
    if (frame->full_redraw)
        draw.damage_valid = 0;
    draw_view(output, kms->font, kms->wide_font, &draw);
}

static void draw_pointer(const BlitKms *kms, KmsOutput *output, float pointer_x, float pointer_y)
{
    int x = (int)pointer_x - output->info.x;
    int y = (int)pointer_y - output->info.y;
    if (kms->pointer_art) {
        const BlitPointerArt *art = kms->pointer_art;
        int px, py;
        note_drawn(output, x, y, x + art->width, y + art->height);
        for (py=0; py<art->height; ++py) for (px=0; px<art->width; ++px) {
            int dx=x+px, dy=y+py;
            uint32_t *pixel;
            const unsigned char *rgba;
            if (dx<0 || dy<0 || dx>=output->mode.hdisplay || dy>=output->mode.vdisplay) continue;
            rgba=art->rgba+(py*art->width+px)*4;
            if (!rgba[3]) continue;
            pixel=(uint32_t *)((unsigned char *)output->back.map+(size_t)dy*output->back.pitch)+dx;
            *pixel=blit_pointer_blend(*pixel,rgba);
        }
    } else {
        fill_rect(output, x, y, 2, 18, 0xffffffU);
        fill_rect(output, x, y, 12, 2, 0xffffffU);
    }
}

/* The frame composed by the CPU, in the RAM scene where there is one, and
   copied to the back buffer. */
static void kms_compose_cpu(BlitKms *kms, KmsOutput *output, const KmsPresentRequest *request,
                            KmsFrame *frame, int render_scene)
{
    void *scanout_map = output->back.map;
    int physical_width = output->mode.hdisplay, physical_height = output->mode.vdisplay;
    int view_index, zoomed;
    if (render_scene)
        output->back.map = output->scene;
    /* ADR 0204: a zoomed output's views are composed at the logical
       size and enlarged into this scene; the panel, the overlays'
       place and the pointer stay physical. */
    zoomed = render_scene && zoom_ready(output);
    if (frame->trace)
        fprintf(stderr, "blit: KMS phase connector=%u wait_us=%lld\n",
                output->connector, kms_now_us() - frame->started);
    /* Fallback for an allocation failure: preserve the complete
       displayed scene before applying smaller damage. The pointer
       background is restored for every non-full repaint, not only when
       the pointer moved; terminal damage can otherwise preserve a
       pointer-shaped hole in the scene cache. */
    if (frame->full_redraw)
        ++output->info.full_repaints;
    prepare_repaint_buffer(output, frame->full_redraw, render_scene);
    /* A held scene keeps its panel and overlays as drawn, and what was
       under them. */
    if (frame->full_redraw)
        output->under_count = 0;
    else if (!request->hold_scene)
        restore_under(output);
    if (zoomed && !request->hold_scene) {
        output->back.map = output->zoom_scene;
        output->mode.hdisplay = (uint16_t)output->zoom_width;
        output->mode.vdisplay = (uint16_t)output->zoom_height;
        if (frame->full_redraw)
            memset(output->zoom_scene, 0, output->zoom_scene_size);
        output->zoom_tracking = 1;
        output->zoom_dirty_x0 = output->zoom_width;
        output->zoom_dirty_y0 = output->zoom_height;
        output->zoom_dirty_x1 = output->zoom_dirty_y1 = 0;
    }
    frame->draw_started = kms_now_us();
    output->info.drawn_cells = 0;
    output->effects_frame_us = 0;
    for (view_index = 0; !request->hold_scene && view_index < request->view_count; ++view_index)
        if (request->views[view_index].display_id == output->info.id)
            kms_compose_view(kms, output, request, frame, &request->views[view_index], zoomed);
    if (zoomed && !request->hold_scene) {
        /* Back to the physical scene, and the logical area drawn this
           frame enlarged into it: the whole of it after a full redraw. */
        output->zoom_tracking = 0;
        output->mode.hdisplay = (uint16_t)physical_width;
        output->mode.vdisplay = (uint16_t)physical_height;
        output->back.map = output->scene;
        if (frame->full_redraw)
            zoom_enlarge(output, output->scene, 0, 0, output->zoom_width,
                         output->zoom_height);
        else if (output->zoom_dirty_x1 > output->zoom_dirty_x0 &&
                 output->zoom_dirty_y1 > output->zoom_dirty_y0)
            zoom_enlarge(output, output->scene, output->zoom_dirty_x0,
                         output->zoom_dirty_y0,
                         output->zoom_dirty_x1 - output->zoom_dirty_x0,
                         output->zoom_dirty_y1 - output->zoom_dirty_y0);
    }
    if (!request->hold_scene) {
        /* Kept before any is drawn: they are drawn again each frame. */
        output->under_count = 0;
        output->under_used = 0;
        if (frame->hud != NULL && frame->hud->translucent)
            save_under(output, frame->hud->x, frame->hud->y, frame->hud->width, frame->hud->height);
        draw_kms_overlays(output, request->overlays, request->overlay_count, zoomed);
        if (frame->hud != NULL)
            draw_kms_hud(output, frame->hud);
    }
    if (pointer_intersects_output(output, frame->pointer_x, frame->pointer_y, request->pointer_visible)) {
        save_pointer_background(output, frame->pointer_x, frame->pointer_y);
        draw_pointer(kms, output, frame->pointer_x, frame->pointer_y);
    } else {
        output->pointer_background_valid = 0;
    }
    frame->flip_started = kms_now_us();
    output->info.draw_ms = (double)(frame->flip_started - frame->draw_started) / 1000.0;
    output->info.effects_last_ms = (double)output->effects_frame_us / 1000.0;
    if (output->info.effects_last_ms > output->info.effects_max_ms)
        output->info.effects_max_ms = output->info.effects_last_ms;
    output->info.effects_quads = 0;
    if (render_scene) {
        output->back.map = scanout_map;
        copy_scene_to_back(output);
    }
    kms_gles_frame(kms, output);
    output->cpu_scene_stale = 0;
    output->info.copy_ms = (double)(kms_now_us() - frame->flip_started) / 1000.0;
}

/* 0 when there is nothing safe to show: the last frame stays. */
static int kms_compose_frame(BlitKms *kms, KmsOutput *output, int index,
                             const KmsPresentRequest *request, KmsFrame *frame)
{
    int render_scene = ensure_scene_buffer(output);
    int gpu_composed = 0;
    /* ADR 0181: the GPU composes this frame when it can; otherwise
       the CPU does, and GLES uploads its result. */
    if (output->gles_target != NULL) {
        const char *why = kms_gles_unsupported(kms, output, request->views, request->view_count);
        if (why == NULL) {
            int readback = kms_gles_surfaceless() || request->capture ||
                (request->screenshot_output_mask & (1U << index)) != 0;
            frame->draw_started = kms_now_us();
            output->info.drawn_cells = 0;
            gpu_composed = kms_gles_compose(kms, output, request->views, request->view_count,
                request->hold_scene, frame->full_redraw, request->overlays, request->overlay_count,
                frame->pointer_x, frame->pointer_y, request->pointer_visible,
                readback ? output->back.map : NULL) == 0;
            if (gpu_composed && !kms_gles_surfaceless() &&
                kms_gles_lock_scanout(kms, output) < 0)
                gpu_composed = 0;
            if (!gpu_composed)
                frame->full_redraw = 1;
        } else {
            snprintf(output->info.gles_cpu_reason,
                     sizeof(output->info.gles_cpu_reason), "%s", why);
        }
    }
    if (gpu_composed) {
        output->cpu_scene_stale = 1;
        output->pointer_background_valid = 0;
        output->under_count = 0;
        frame->flip_started = kms_now_us();
        output->info.draw_ms = (double)(frame->flip_started - frame->draw_started) / 1000.0;
        output->info.copy_ms = 0;
    } else {
        if (output->cpu_scene_stale) {
            /* Held content is not in the RAM scene; keep the last
               GPU frame on screen rather than compose a hole. */
            if (request->hold_scene) return 0;
            frame->full_redraw = 1;
        }
        if (output->gles_target != NULL) {
            ++output->info.gles_cpu_frames;
            output->gles_scene_fresh = 1;
        }
    }
    if (!gpu_composed)
        kms_compose_cpu(kms, output, request, frame, render_scene);
    return 1;
}

/* The back buffer given to the kernel: by modeset when asked for or recovering,
   else by a page flip that completes later. -1 when it is refused; the output
   is then out of use, and what it shows and has recorded stays as it was. */
static int kms_submit_frame(BlitKms *kms, KmsOutput *output, KmsFrame *frame)
{
    unsigned int flags = DRM_MODE_PAGE_FLIP_EVENT;
    int flip_result;
    long long submit_started = kms_now_us();
    if (frame->modeset) {
        flip_result = drmModeSetCrtc(kms->fd, output->crtc,
                                     output->gles_next_fb ?
                                         output->gles_next_fb :
                                         output->back.fb, 0, 0,
                                     &output->connector, 1,
                                     &output->mode);
        if (flip_result < 0)
            kms_gles_release_bo(kms, output, &output->gles_next_bo,
                                &output->gles_next_fb);
        else if (output->gles_next_bo != NULL) {
            kms_gles_release_bo(kms, output, &output->gles_shown_bo,
                                &output->gles_shown_fb);
            kms_gles_release_bo(kms, output, &output->gles_pending_bo,
                                &output->gles_pending_fb);
            output->gles_shown_bo = output->gles_next_bo;
            output->gles_shown_fb = output->gles_next_fb;
            output->gles_next_bo = NULL;
            output->gles_next_fb = 0;
        }
        output->info.submit_ms = (double)(kms_now_us() - submit_started) / 1000.0;
        if (flip_result < 0) {
            output->info.presentation_state =
                BLIT_KMS_PRESENTATION_FAILED;
            return -1;
        }
        if (output->modeset_fallback) {
            fprintf(stderr,
                    "blit: KMS modeset recovery complete on connector=%u; resuming page flips\n",
                    output->connector);
            output->modeset_fallback = 0;
            output->info.presentation_state =
                BLIT_KMS_PRESENTATION_PRESENTING;
        }
        output->generation = ++kms->generation;
        output->flip_pending = 0;
        output->flip_started_us = 0;
        return 0;
    }
    if (getenv("BLIT_KMS_ASYNC_PAGEFLIP") != NULL)
        flags |= DRM_MODE_PAGE_FLIP_ASYNC;
    KmsFlipCookie *cookie = kms_flip_cookie(kms, output);
    if (cookie == NULL) {
        output->info.presentation_state = BLIT_KMS_PRESENTATION_FAILED;
        return -1;
    }
    output->flip_done = 0;
    {
        uint32_t scanout_fb = output->gles_next_fb ?
            output->gles_next_fb : output->back.fb;
        flip_result = drmModePageFlip(kms->fd, output->crtc,
                                      scanout_fb, flags, cookie);
        if (flip_result < 0 && (flags & DRM_MODE_PAGE_FLIP_ASYNC))
            flip_result = drmModePageFlip(kms->fd, output->crtc,
                                          scanout_fb,
                                          DRM_MODE_PAGE_FLIP_EVENT,
                                          cookie);
    }
    if (flip_result < 0)
        kms_gles_release_bo(kms, output, &output->gles_next_bo,
                            &output->gles_next_fb);
    else if (output->gles_next_bo != NULL) {
        output->gles_pending_bo = output->gles_next_bo;
        output->gles_pending_fb = output->gles_next_fb;
        output->gles_next_bo = NULL;
        output->gles_next_fb = 0;
    }
    output->info.submit_ms = (double)(kms_now_us() - submit_started) / 1000.0;
    if (flip_result < 0) {
        cookie->used = 0;
        output->info.presentation_state =
            BLIT_KMS_PRESENTATION_FAILED;
        return -1;
    }
    output->flip_pending = 1;
    output->flip_started_us = kms_now_us();
    {
        uint64_t sequence = 0, ns = 0;
        output->flip_submit_sequence_valid =
            drmCrtcGetSequence(kms->fd, output->crtc, &sequence, &ns) == 0;
        output->flip_submit_sequence = sequence;
        /* ns is the previous vblank, on CLOCK_MONOTONIC like kms_now_us. */
        output->flip_submit_phase = -1;
        if (output->flip_submit_sequence_valid && ns > 0) {
            long long since = output->flip_started_us - (long long)(ns / 1000ULL);
            /* A vblank between the submission and this read makes the
               flip look submitted after it; it came just before, so it
               counts from the vblank before that. */
            if (since < 0 && output->info.refresh_hz >= 1.0)
                since += (long long)(1000000.0 / output->info.refresh_hz);
            if (since < 0) since = 0;
            output->flip_submit_phase = since / 1000 < BLIT_KMS_FLIP_PHASE_BUCKETS - 1 ?
                (int)(since / 1000) : BLIT_KMS_FLIP_PHASE_BUCKETS - 1;
        }
    }
    return 0;
}

/* What was submitted is what this output shows: the buffers change places, and
   the next frame is compared with this one. A held scene's views, panel and
   damage are not in it. */
static void kms_finish_frame(KmsOutput *output, int index, const KmsPresentRequest *request,
                             const KmsFrame *frame)
{
    int view_index;
    if (request->submitted != NULL)
        *request->submitted |= 1U << index;
    swap_buffers(output);
    for (view_index = 0; !request->hold_scene && view_index < request->view_count; ++view_index)
        if (request->views[view_index].display_id == output->info.id &&
            request->views[view_index].damage_consumed != NULL)
            *request->views[view_index].damage_consumed = 1;
    output->initialized = 1;
    if (!request->hold_scene) {
        output->last_visual_revision = request->visual_revision;
        remember_output_hud(output, frame->hud);
        remember_output_views(output, request->views, request->view_count, frame->view_count);
    }
    if (frame->trace)
        fprintf(stderr,
                "blit: KMS phase connector=%u draw_us=%lld flip_us=%lld total_us=%lld\n",
                output->connector, frame->flip_started - frame->draw_started,
                kms_now_us() - frame->flip_started, kms_now_us() - frame->started);
    output->info.last_present_ms = (double)(kms_now_us() - frame->started) / 1000.0;
    if (output->info.last_present_ms > output->info.max_present_ms)
        output->info.max_present_ms = output->info.last_present_ms;
    ++output->info.present_calls;
    output->pointer_state_valid = 1;
    output->previous_pointer_x = frame->pointer_x;
    output->previous_pointer_y = frame->pointer_y;
    output->previous_pointer_visible = request->pointer_visible;
    output->previous_pointer_width = output->pointer_width;
    output->previous_pointer_height = output->pointer_height;
    if (frame->pointer_affects)
        ++output->info.pointer_frame_submissions;
}

int blit_kms_present(BlitKms *kms, const BlitKmsSurfaceView *views, int view_count,
                     float global_pointer_x, float global_pointer_y, int pointer_visible,
                     uint32_t output_mask, const BlitKmsOverlay *overlays,
                     int overlay_count, unsigned long long visual_revision,
                     int hold_scene,
                     uint32_t screenshot_output_mask,
                     uint32_t *submitted_output_mask,
                     uint32_t *deferred_output_mask)
{
    int i;
    int capture;
    int failed = 0;
    int expected_captures = 0;
    int completed_captures = 0;
    long long started = 0;
    const char *screenshot_ready_file = getenv("BLIT_KMS_SCREENSHOT_READY_FILE");
    float hotspot_x = kms != NULL && kms->pointer_art ? (float)kms->pointer_art->hotspot_x : 0;
    float hotspot_y = kms != NULL && kms->pointer_art ? (float)kms->pointer_art->hotspot_y : 0;
    KmsPresentRequest request;
    if (kms == NULL) return -1;
    if (kms->suspended) return 0;
    /* The canonical state/hit-testing coordinates stay at the hotspot.
       Only the compositing coordinates are translated to the stamp origin. */
    global_pointer_x -= hotspot_x;
    global_pointer_y -= hotspot_y;
    if (submitted_output_mask != NULL) *submitted_output_mask = 0;
    if (deferred_output_mask != NULL) *deferred_output_mask = 0;
    for (i = 0; i < view_count; ++i) {
        if (views[i].damage_consumed != NULL)
            *views[i].damage_consumed = 0;
        if (views[i].synchronized_drawn != NULL)
            *views[i].synchronized_drawn = 0;
    }
    if (getenv("BLIT_KMS_TRACE_TIMING") != NULL)
        started = kms_now_us();

    capture = kms->screenshot_dir[0] != '\0' && !kms->screenshot_written &&
        kms->screenshot_frame >= kms->screenshot_after &&
        (screenshot_ready_file == NULL ||
         access(screenshot_ready_file, F_OK) == 0) &&
        all_outputs_have_content(kms, views, view_count);
    if (capture) {
        for (i = 0; i < kms->output_count; ++i)
            if ((output_mask & (1U << i)) &&
                !(kms->screenshot_done_mask & (1U << i)) &&
                kms_output(kms, i)->info.presentation_state !=
                    BLIT_KMS_PRESENTATION_FAILED)
                ++expected_captures;
    }
    memset(&request, 0, sizeof(request));
    request.views = views; request.view_count = view_count;
    request.overlays = overlays; request.overlay_count = overlay_count;
    request.x = global_pointer_x; request.y = global_pointer_y;
    request.hotspot_x = hotspot_x; request.hotspot_y = hotspot_y;
    request.pointer_visible = pointer_visible;
    request.visual_revision = visual_revision;
    request.hold_scene = hold_scene; request.capture = capture;
    request.output_mask = output_mask;
    request.screenshot_output_mask = screenshot_output_mask;
    request.submitted = submitted_output_mask; request.deferred = deferred_output_mask;
    for (i = 0; i < kms->output_count; ++i) {
        KmsOutput *output = kms_output(kms, i);
        KmsFrame frame;
        memset(&frame, 0, sizeof(frame));
        frame.trace = getenv("BLIT_KMS_TRACE_PHASES") != NULL;
        if (!kms_frame_due(kms, output, i, &request, &frame) ||
            !kms_compose_frame(kms, output, i, &request, &frame))
            continue;
        /* Capture the frame composed by this present call.  Capturing before
           the scene-buffer copy reads the previous scanout buffer and makes
           diagnostics disagree with the authoritative surface state. */
        if (capture && !(kms->screenshot_done_mask & (1U << i))) {
            write_screenshot(kms, output);
            kms->screenshot_done_mask |= 1U << i;
            ++completed_captures;
        }
        if (kms_submit_frame(kms, output, &frame) < 0)
            failed = 1;
        else
            kms_finish_frame(output, i, &request, &frame);
    }
    ++kms->screenshot_frame;
    if (capture && completed_captures >= expected_captures) {
        int pending = 0;
        for (i = 0; i < kms->output_count; ++i)
            if (!(kms->screenshot_done_mask & (1U << i)) &&
                kms_output(kms, i)->info.presentation_state !=
                    BLIT_KMS_PRESENTATION_FAILED)
                pending = 1;
        if (!pending)
            kms->screenshot_written = 1;
    }
    if (started != 0)
        fprintf(stderr, "blit: KMS present views=%d outputs=%d duration_us=%lld\n",
                view_count, kms->output_count, kms_now_us() - started);
    return failed ? -1 : 0;
}

static void kms_bmp32(unsigned char *header, uint32_t offset,
                      uint32_t file_size, int width, int height,
                      uint32_t image_size)
{
    memset(header, 0, 54);
    header[0] = 'B';
    header[1] = 'M';
    header[2] = (unsigned char)file_size;
    header[3] = (unsigned char)(file_size >> 8);
    header[4] = (unsigned char)(file_size >> 16);
    header[5] = (unsigned char)(file_size >> 24);
    header[10] = (unsigned char)offset;
    header[11] = (unsigned char)(offset >> 8);
    header[12] = (unsigned char)(offset >> 16);
    header[13] = (unsigned char)(offset >> 24);
    header[14] = 40;
    header[18] = (unsigned char)width;
    header[19] = (unsigned char)(width >> 8);
    header[20] = (unsigned char)(width >> 16);
    header[21] = (unsigned char)(width >> 24);
    header[22] = (unsigned char)height;
    header[23] = (unsigned char)(height >> 8);
    header[24] = (unsigned char)(height >> 16);
    header[25] = (unsigned char)(height >> 24);
    header[26] = 1;
    header[28] = 32;
    header[34] = (unsigned char)image_size;
    header[35] = (unsigned char)(image_size >> 8);
    header[36] = (unsigned char)(image_size >> 16);
    header[37] = (unsigned char)(image_size >> 24);
}

/* Whether the buffer a screenshot reads is the one being scanned out. The
   front buffer is the last frame submitted; until its flip completes the
   panel still shows the one before it. */
int blit_kms_front_presented(const BlitKms *kms, int index)
{
    if (kms == NULL || index < 0 || index >= kms->output_count) return 0;
    return !kms_output(kms, index)->flip_pending &&
        kms_output(kms, index)->initialized;
}

int blit_kms_screenshot(BlitKms *kms, int index,
                        unsigned char **bytes, size_t *length)
{
    KmsOutput *output;
    size_t row_bytes;
    size_t image_size;
    size_t total;
    unsigned char *result;
    int y;

    if (bytes == NULL || length == NULL) return -1;
    *bytes = NULL;
    *length = 0;
    if (kms == NULL || index < 0 || index >= kms->output_count)
        return -1;
    output = kms_output(kms, index);
    if (output->front.map == NULL || !output->initialized)
        return 0;
    if (output->mode.hdisplay <= 0 || output->mode.vdisplay <= 0)
        return -1;
    row_bytes = (size_t)output->mode.hdisplay * 4U;
    image_size = row_bytes * (size_t)output->mode.vdisplay;
    total = 54U + image_size;
    if (row_bytes / 4U != (size_t)output->mode.hdisplay ||
        image_size / row_bytes != (size_t)output->mode.vdisplay ||
        total < image_size || total > 64U * 1024U * 1024U)
        return -1;
    result = (unsigned char *)malloc(total);
    if (result == NULL) return -1;
    kms_bmp32(result, 54U, (uint32_t)total, output->mode.hdisplay,
              output->mode.vdisplay, (uint32_t)image_size);
    for (y = 0; y < output->mode.vdisplay; ++y) {
        const unsigned char *source =
            (const unsigned char *)output->front.map +
            (size_t)(output->mode.vdisplay - 1 - y) * output->front.pitch;
        memcpy(result + 54U + (size_t)y * row_bytes, source, row_bytes);
    }
    *bytes = result;
    *length = total;
    return 1;
}

/* ADR 0223: import only while the GPU composes every output. The CPU
   compositor never reads a dmabuf, so a picture on an output it composes
   would be accepted and never shown; all or nothing. */
const char *blit_kms_dmabuf_formats(const BlitKms *kms, int *fences,
                                    const char **unavailable)
{
    int i;
    if (fences != NULL) *fences = 0;
    if (unavailable != NULL) *unavailable = "no GLES compositor";
    if (kms == NULL || kms->gles == NULL)
        return NULL;
    if (kms->output_count < 1) {
        if (unavailable != NULL) *unavailable = "no output";
        return NULL;
    }
    for (i = 0; i < kms->output_count; ++i) {
        if (kms->outputs[i].gles_target == NULL) {
            if (unavailable != NULL) *unavailable = "an output is composed by the CPU";
            return NULL;
        }
        /* The one frame the GPU hands to the CPU (kms_gles_unsupported):
           a zoomed output without highp. */
        if (kms->outputs[i].zoom > 100 && !blit_gles_zooms(kms->gles)) {
            if (unavailable != NULL) *unavailable = "an output is zoomed and composed by the CPU";
            return NULL;
        }
    }
    return blit_gles_dmabuf_formats(kms->gles, fences, unavailable);
}

int blit_kms_dmabuf_accepts(const BlitKms *kms, uint32_t fourcc, uint64_t modifier)
{
    return blit_kms_dmabuf_formats(kms, NULL, NULL) != NULL &&
        blit_gles_dmabuf_accepts(kms->gles, fourcc, modifier);
}

unsigned int blit_kms_dmabuf_import(BlitKms *kms, int width, int height,
                                    uint32_t fourcc, uint64_t modifier, int planes,
                                    const int *fds, const uint32_t *offsets,
                                    const uint32_t *pitches, int fence_fd,
                                    void **image, char *error, size_t capacity)
{
    BlitGlesDmabuf d;
    int i;
    memset(&d, 0, sizeof(d));
    d.width = width;
    d.height = height;
    d.fourcc = fourcc;
    d.modifier = modifier;
    d.planes = planes;
    for (i = 0; i < planes && i < 4; ++i) {
        d.fds[i] = fds[i];
        d.offsets[i] = offsets[i];
        d.pitches[i] = pitches[i];
    }
    d.fence_fd = fence_fd;
    return blit_gles_dmabuf_import(kms != NULL ? kms->gles : NULL, &d, image,
                                   error, capacity);
}

unsigned long long blit_kms_dmabuf_fences_waited(const BlitKms *kms)
{
    return kms != NULL ? blit_gles_dmabuf_fences_waited(kms->gles) : 0ULL;
}

void blit_kms_graphics_forget(BlitKms *kms, const BlitGraphicsImage *image)
{
    KmsGlesResources *r = kms != NULL ? kms->gles_resources : NULL;
    int i;
    if (r == NULL) return;
    for (i = 0; i < r->image_count; ++i)
        if (r->images[i].image == image) {
            kms_gles_image_drop(kms, r, i);
            return;
        }
}

void blit_kms_set_texture_budget(BlitKms *kms, unsigned long long bytes)
{
    if (kms != NULL) kms->texture_budget = bytes;
}

unsigned long long blit_kms_texture_bytes(const BlitKms *kms)
{
    return kms != NULL && kms->gles_resources != NULL ?
        kms->gles_resources->image_bytes : 0;
}

void blit_kms_dmabuf_destroy(BlitKms *kms, unsigned int texture, void *image)
{
    if (kms != NULL && kms->gles != NULL)
        blit_gles_dmabuf_destroy(kms->gles, texture, image);
}

void blit_kms_close(BlitKms *kms)
{
    int i;
    if (kms == NULL) return;
    if (kms->monitor_started) {
        write(kms->monitor_stop[1], "x", 1);
        pthread_join(kms->monitor_thread, NULL);
    }
    if (kms->monitor_stop[0] >= 0) close(kms->monitor_stop[0]);
    if (kms->monitor_stop[1] >= 0) close(kms->monitor_stop[1]);
    if (kms->monitor_socket >= 0) close(kms->monitor_socket);
    for (i = 0; i < KMS_MAX_OUTPUTS; ++i) {
        KmsOutput *output = &kms->outputs[i];
        if (!output->allocated) continue;
        wait_flip(kms, output);
        if (kms->suspended || kms_release_output(kms, output, 1) < 0) {
            /* Close the DRM file before unmapping a failed teardown's buffers. */
            if (kms->fd >= 0) close(kms->fd);
            kms->fd = -1;
            kms_gles_detach(kms, output, NULL);
            free_buffer(-1, &output->front); free_buffer(-1, &output->back);
            free(output->scene);
            free(output->under);
            free(output->zoom_scene);
            free(output->zoom_columns);
            if (output->old_crtc) drmModeFreeCrtc(output->old_crtc);
        }
    }
    kms_gles_resources_free(kms);
    if (kms->gles != NULL) blit_gles_close(kms->gles);
    if (kms->fd >= 0) close(kms->fd);
    pthread_mutex_destroy(&kms->monitor_lock);
    free(kms);
}
