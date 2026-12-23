/* What blit_kms_present leaves behind when the kernel refuses, stalls or takes
   the display away (Gitea #236). The production function runs on two outputs
   in ordinary memory; only the kernel's calls are replaced. */
#include "../../src/blit_kms.c"
#include "gate_grid.h"

#define W 96
#define H 64
#define COLS 12
#define ROWS 4
#define OUTPUTS 2

static uint32_t memory[OUTPUTS][2][W * H];
static uint32_t codepoints[COLS * ROWS], foreground[COLS * ROWS];
static uint32_t background[COLS * ROWS], attributes[COLS * ROWS];
static BlitKms kms;
static BlitKmsSurfaceView views[OUTPUTS];
static int consumed[OUTPUTS];
static uint32_t submitted, deferred;

/* The kernel. fail_crtc's calls fail; async flips can be refused alone. */
static uint32_t fail_crtc;
static int refuse_async, flips, async_flips, modesets;

int drmModePageFlip(int fd, uint32_t crtc, uint32_t fb, uint32_t flags, void *data)
{
    (void)fd; (void)fb; (void)data;
    ++flips;
    if (flags & DRM_MODE_PAGE_FLIP_ASYNC) {
        ++async_flips;
        if (refuse_async) return -1;
    }
    return crtc == fail_crtc ? -1 : 0;
}

int drmModeSetCrtc(int fd, uint32_t crtc, uint32_t fb, uint32_t x, uint32_t y,
                   uint32_t *connectors, int count, drmModeModeInfoPtr mode)
{
    (void)fd; (void)fb; (void)x; (void)y; (void)connectors; (void)count; (void)mode;
    ++modesets;
    return crtc == fail_crtc ? -1 : 0;
}

int drmSetMaster(int fd) { (void)fd; return 0; }
int drmDropMaster(int fd) { (void)fd; return 0; }

static void fail(const char *what)
{
    fprintf(stderr, "KMS_PRESENT_FAIL %s\n", what);
    exit(1);
}

static void check(int condition, const char *what) { if (!condition) fail(what); }

static void start(void)
{
    int i;
    for (i = 0; i < kms.output_count; ++i) free(kms.outputs[i].scene);
    memset(&kms, 0, sizeof(kms)); memset(views, 0, sizeof(views));
    memset(memory, 0, sizeof(memory)); memset(consumed, 0, sizeof(consumed));
    fail_crtc = 0; refuse_async = flips = async_flips = modesets = 0;
    gate_cells.stride = COLS;
    gate_cells.codepoints = codepoints; gate_cells.background = background;
    gate_cells.foreground = foreground; gate_cells.attributes = attributes;
    kms.fd = -1; kms.output_count = OUTPUTS;
    for (i = 0; i < OUTPUTS; ++i) {
        KmsOutput *output = &kms.outputs[i];
        kms.slots[i] = i;
        output->info.id = 90 + i; output->crtc = 40 + i; output->connector = 90 + i;
        output->info.x = i * W; output->info.width = W; output->info.height = H;
        output->info.presentation_state = BLIT_KMS_PRESENTATION_PRESENTING;
        output->mode.hdisplay = W; output->mode.vdisplay = H;
        output->front.map = memory[i][0]; output->back.map = memory[i][1];
        output->front.pitch = output->back.pitch = W * 4;
        output->front.size = output->back.size = sizeof(memory[i][0]);
        views[i].surface_id = 1 + i; views[i].display_id = 90 + i;
        views[i].surface_revision = 1; views[i].columns = COLS; views[i].rows = ROWS;
        views[i].cell_width = 8; views[i].cell_height = 16;
        views[i].default_background = 0x102030 + i;
        views[i].damage_consumed = &consumed[i];
    }
}

static int present(int hold)
{
    gate_load(&views[0]);
    views[1].grid = views[0].grid;   /* both show the same cells */
    return blit_kms_present(&kms, views, OUTPUTS, 0, 0, 0, 3, NULL, 0, 1, hold, 0,
                            &submitted, &deferred);
}

/* The flips submitted so far complete. */
static void complete(void)
{
    int i;
    for (i = 0; i < KMS_MAX_FLIP_COOKIES; ++i)
        if (kms.flip_cookies[i].used) kms_flip_event(-1, 1, 1, 0, &kms.flip_cookies[i]);
}

static void change(uint32_t colour)
{
    int i;
    for (i = 0; i < OUTPUTS; ++i) {
        ++views[i].surface_revision;
        views[i].default_background = colour;
        views[i].damage_valid = 1;
        views[i].damage_width = COLS; views[i].damage_height = ROWS;
    }
}

static uint32_t shown(int i) { return ((uint32_t *)kms.outputs[i].front.map)[W * 8 + 8]; }

static int cookies(void)
{
    int i, used = 0;
    for (i = 0; i < KMS_MAX_FLIP_COOKIES; ++i) used += kms.flip_cookies[i].used;
    return used;
}

/* An output the kernel refused keeps its picture, its record of it and the
   damage; it is out of use; the other one is presented. */
static void refused(const char *what, uint32_t before, void *front, unsigned long long calls)
{
    KmsOutput *output = &kms.outputs[0];
    char text[128];
    snprintf(text, sizeof(text), "%s: the refused output", what);
    check(output->info.presentation_state == BLIT_KMS_PRESENTATION_FAILED &&
          output->front.map == front && shown(0) == before && !consumed[0] &&
          output->last_surface_revisions[0] == 1 && output->info.present_calls == calls &&
          !output->flip_pending && !(submitted & 1) && !(deferred & 1), text);
    snprintf(text, sizeof(text), "%s: the other output", what);
    check((submitted & 2) && consumed[1] && shown(1) == 0x445566 &&
          kms.outputs[1].info.presentation_state == BLIT_KMS_PRESENTATION_PRESENTING, text);
    snprintf(text, sizeof(text), "%s: later frames", what);
    complete(); change(0x778899);
    present(0);
    check(!(submitted & 1) && output->front.map == front && shown(1) == 0x778899, text);
}

int main(void)
{
    KmsOutput *first = &kms.outputs[0];
    void *front;
    unsigned long long calls, repaints;
    int i;
    unsetenv("BLIT_KMS_MODESET"); unsetenv("BLIT_KMS_ASYNC_PAGEFLIP");

    /* Presented, then waiting for its flip, then changed again. */
    start();
    check(present(0) == 0 && submitted == 3 && !deferred && consumed[0] && consumed[1] &&
          flips == 2 && first->flip_pending && cookies() == 2 &&
          shown(0) == 0x102030 && shown(1) == 0x102031, "first frame");
    change(0x445566);
    present(0);
    check(!submitted && deferred == 3 && !consumed[0] && flips == 2 && shown(0) == 0x102030,
          "a frame while the flip is pending is deferred");
    complete();
    present(0);
    check(submitted == 3 && !deferred && shown(0) == 0x445566, "the deferred frame");
    complete();
    present(0);
    check(!submitted && !deferred && flips == 4, "nothing changed, nothing submitted");

    /* The kernel refuses the flip. */
    start(); present(0); complete(); change(0x445566);
    front = first->front.map; calls = first->info.present_calls;
    fail_crtc = first->crtc;
    present(0);
    check(cookies() == 1, "refused flip: its cookie is given back");
    refused("refused flip", 0x102030, front, calls);

    /* No cookie left for a flip. */
    start(); present(0); complete(); change(0x445566);
    front = first->front.map; calls = first->info.present_calls;
    for (i = 0; i < KMS_MAX_FLIP_COOKIES; ++i) kms.flip_cookies[i].used = 1;
    present(0);
    check(first->info.presentation_state == BLIT_KMS_PRESENTATION_FAILED && !submitted &&
          first->front.map == front && !consumed[0] && first->info.present_calls == calls,
          "no cookie: the output is out of use, its picture kept");

    /* An async flip the driver has no support for is asked for plainly. */
    start(); refuse_async = 1;
    setenv("BLIT_KMS_ASYNC_PAGEFLIP", "1", 1);
    present(0);
    unsetenv("BLIT_KMS_ASYNC_PAGEFLIP");
    check(submitted == 3 && flips == 4 && async_flips == 2 && cookies() == 2 &&
          shown(0) == 0x102030, "async flip refused, then plain");

    /* A flip that never completes: one modeset, then flips again. */
    start(); present(0);
    first->flip_started_us = 1;
    check(blit_kms_service(&kms, 0) == 1 && !first->flip_pending && first->modeset_fallback &&
          first->info.presentation_state == BLIT_KMS_PRESENTATION_RECOVERING, "flip timeout");
    change(0x445566);
    calls = first->generation;
    present(0);
    check((submitted & 1) && modesets == 1 && !first->modeset_fallback && !first->flip_pending &&
          first->flip_started_us == 0 && first->generation > calls && consumed[0] &&
          first->info.presentation_state == BLIT_KMS_PRESENTATION_PRESENTING &&
          shown(0) == 0x445566, "recovery modeset");
    complete();   /* the lost flip's event, late, and the other output's */
    change(0x778899);
    present(0);
    check(submitted == 3 && modesets == 1 && first->flip_pending && shown(0) == 0x778899,
          "flips again after the recovery");

    /* The recovery modeset is refused. */
    start(); present(0); complete(); change(0x445566);
    front = first->front.map; calls = first->info.present_calls;
    first->modeset_fallback = 1; fail_crtc = first->crtc;
    present(0);
    refused("refused modeset", 0x102030, front, calls);

    /* Held content that is not in the RAM scene is never composed. */
    start(); present(0); complete();
    front = first->front.map; first->cpu_scene_stale = 1;
    change(0x445566);
    kms.animation_mask = 1;
    present(1);
    check(!submitted && !deferred && !consumed[0] && first->front.map == front &&
          shown(0) == 0x102030 && first->cpu_scene_stale, "held with a stale scene");
    present(0);
    check((submitted & 1) && shown(0) == 0x445566 && !first->cpu_scene_stale, "released");

    /* Another console had the display: whole pictures again, by modeset. */
    start(); present(0); complete();
    check(blit_kms_suspend(&kms) == 0 && kms.suspended, "suspend");
    submitted = deferred = 0; consumed[0] = 0;   /* the caller's to clear */
    change(0x445566);
    present(0);
    check(!submitted && !deferred && !consumed[0], "nothing while suspended");
    memset(first->front.map, 0x11, first->front.size);
    memset(first->back.map, 0x11, first->back.size);
    repaints = first->info.full_repaints;
    check(blit_kms_resume(&kms) == 0, "resume");
    modesets = 0;
    present(0);
    check(submitted == 3 && modesets == 2 && first->info.full_repaints == repaints + 1,
          "resumed by modeset, in full");
    for (i = 0; i < W * H; ++i)
        if (((uint32_t *)first->front.map)[i] != 0x445566) fail("a pixel of the other console is left");
    puts("KMS_PRESENT_PASS deferred=kept refused=flip,modeset,cookie async=retried "
         "timeout=recovered held_stale=not_composed resume=whole");
    return 0;
}
