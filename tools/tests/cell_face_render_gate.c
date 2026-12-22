/* Gitea #212 (ADR 0243 step 4): a cell's face, drawn. The face is the cell's
   attributes' bits 23-29, a registry face's number (0 the primary); the
   real draw_view (the CPU compositor) and the real GLES compositor on Mesa's
   surfaceless platform draw one row, under the pixel font (Terminus, as Blit
   starts) and an outline (Hack), and each frame is checked:

     - a letter in a selected text face (IBM Plex Mono, Fira Code) and an
       arrow in a symbols face (Noto Sans Math) are not the primary's;
     - geometry and icons ignore the face: box drawing U+2500, a block
       U+2588, Nerd's U+F015 draw exactly as in face 0;
     - a glyph the face lacks (U+4E2D in IBM Plex Mono) is drawn as the
       primary draws it: the stack, unchanged;
     - an unknown face number (a cell can only hold one a program bound, but
       the renderer is held to it anyway) draws as face 0;
     - bold in a face is that face's, not the primary's bold;
     - order: a face's 'A' drawn before the primary's 'A' on one raster and
       atlas leaves the primary's exactly as drawn alone (no cache entry is
       the other's), and the reverse;
     - the GPU's frame is the CPU's, within 1 per channel (ADR 0181; 2 on a
       bold cell's edges, as gles_compose_gate allows). */
#include "../../src/blit_kms.c"
#include "../../src/blit_raster.h"
#include "gate_grid.h"

#define W 160
#define H 32
#define COLS 20
#define ROWS 2
#define CW 8
#define CH 16

/* The registry's numbers (assets/fonts/fonts.source.json). */
#define FACE_PLEX 5
#define FACE_FIRA 4
#define FACE_MATH 15
#define FACE(n) ((uint32_t)(n) << 23)

static uint32_t codepoints[COLS * ROWS], foreground[COLS * ROWS], background[COLS * ROWS];
static uint32_t attributes[COLS * ROWS];
static uint32_t reference[W * H], gpu[W * H];
static BlitFont font, wide;
static int frames, max_diff;

static void fail(const char *what)
{
    fprintf(stderr, "CELL_FACE_RENDER_FAIL %s\n", what);
    exit(1);
}

static void cell(const uint32_t *frame, int column, uint32_t out[CW * CH])
{
    int x, y;
    for (y = 0; y < CH; ++y)
        for (x = 0; x < CW; ++x) out[y * CW + x] = frame[y * W + column * CW + x];
}

static int cell_ink(const uint32_t *frame, int column)
{
    uint32_t c[CW * CH];
    int i, ink = 0;
    cell(frame, column, c);
    for (i = 0; i < CW * CH; ++i) ink += (c[i] & 0xffffff) != 0x101820;
    return ink;
}

static int same(const uint32_t *a, int ca, const uint32_t *b, int cb)
{
    uint32_t x[CW * CH], y[CW * CH];
    cell(a, ca, x);
    cell(b, cb, y);
    return memcmp(x, y, sizeof(x)) == 0;
}

static void compose(const char *label, BlitKms *kms, KmsOutput *out, BlitKmsSurfaceView *view)
{
    KmsOutput ref;
    int i, c;
    char what[200];
    memset(&ref, 0, sizeof(ref));
    ref.mode = out->mode;
    ref.back.map = reference;
    ref.back.pitch = W * 4;
    ref.back.size = sizeof(reference);
    memset(reference, 0, sizeof(reference));
    draw_view(&ref, &font, &wide, view);
    memset(gpu, 0x55, sizeof(gpu));
    ++view->surface_revision;
    if (kms_gles_compose(kms, out, view, 1, 0, 1, NULL, 0, 0, 0, 0, gpu) < 0) {
        snprintf(what, sizeof(what), "%s: GPU composition failed: %s", label, out->info.compositor_reason);
        fail(what);
    }
    remember_output_views(out, view, 1, 1);
    for (i = 0; i < W * H; ++i)
        for (c = 0; c < 24; c += 8) {
            int d = (int)((reference[i] >> c) & 255) - (int)((gpu[i] >> c) & 255);
            if (d < 0) d = -d;
            if (d > max_diff) max_diff = d;
            /* Bold is two strikes on the CPU, each rounded, and one blend
               on the GPU: up to 2 on its edges (gles_compose_gate's rule). */
            if (d == 2 && (gate_cells.attributes[(i / W / CH) * gate_cells.stride + (i % W) / CW] & 1)) d = 1;
            if (d > 1) {
                snprintf(what, sizeof(what), "%s: GPU differs from CPU at (%d,%d): %06x vs %06x",
                         label, i % W, i / W, reference[i] & 0xffffff, gpu[i] & 0xffffff);
                fail(what);
            }
        }
    ++frames;
}

/* Row 0: pairs of cells, the same codepoint in face 0 and in a face. */
static const struct { uint32_t cp; int face; const char *what; int differs; } pairs[] = {
    { 'A', FACE_PLEX, "a letter in IBM Plex Mono", 1 },
    { 'g', FACE_FIRA, "a letter in Fira Code", 1 },
    { 0x2192, FACE_MATH, "an arrow in Noto Sans Math", 1 },
    { 0x2500, FACE_PLEX, "box drawing (geometry ignores the face)", 0 },
    { 0x2588, FACE_FIRA, "a block (geometry ignores the face)", 0 },
    { 0xf015, FACE_PLEX, "a Nerd icon (icons ignore the face)", 0 },
    { 0x4e2d, FACE_PLEX, "a glyph the face lacks (the stack draws it)", 0 },
    { 'A', 99, "an unknown face number", 0 },
};
#define PAIRS (int)(sizeof(pairs) / sizeof(pairs[0]))

static BlitRaster *open_raster(const char *outline)
{
    BlitRaster *raster = outline ?
        blit_raster_open(&font, outline, "assets/fonts/NotoColorEmoji.ttf", CW, CH) :
        blit_raster_open_pixel(&font, "assets/fonts/NotoColorEmoji.ttf", CW, CH);
    if (!raster) fail("the raster does not open");
    blit_raster_attach(&font, raster);
    return raster;
}

static void view_init(BlitKmsSurfaceView *view)
{
    memset(view, 0, sizeof(*view));
    view->display_id = 7; view->surface_id = 1;
    view->columns = COLS; view->rows = ROWS; gate_cells.stride = COLS;
    view->cell_width = CW; view->cell_height = CH;
    gate_cells.codepoints = codepoints; gate_cells.foreground = foreground;
    gate_cells.background = background; gate_cells.attributes = attributes;
    view->default_foreground = 0xd0d0d0; view->default_background = 0x101820;
}

static void run(const char *font_label, const char *outline, BlitKms *kms, KmsOutput *out)
{
    BlitKmsSurfaceView view;
    static uint32_t alone[W * H];
    char label[200];
    int i;

    /* The pairs, and bold in a face. */
    open_raster(outline);
    if (kms->gles_resources) kms_atlas_reset(kms->gles_resources);
    view_init(&view);
    memset(codepoints, 0, sizeof(codepoints));
    memset(attributes, 0, sizeof(attributes));
    for (i = 0; i < PAIRS; ++i) {
        codepoints[2 * i] = codepoints[2 * i + 1] = pairs[i].cp;
        attributes[2 * i + 1] = FACE(pairs[i].face);
    }
    /* Row 1: the arrow bold, in face 0 and in Noto Sans Math; then U+4E2D
       as a wide cell (the wide PSF's under Terminus) in face 0 and in IBM
       Plex Mono, which lacks it. */
    codepoints[COLS] = codepoints[COLS + 1] = 0x2192;
    attributes[COLS] = 1;
    attributes[COLS + 1] = 1 | FACE(FACE_MATH);
    codepoints[COLS + 4] = codepoints[COLS + 6] = 0x4e2d;
    attributes[COLS + 4] = KMS_ATTR_WIDE;
    attributes[COLS + 5] = KMS_ATTR_CONTINUATION;
    attributes[COLS + 6] = KMS_ATTR_WIDE | FACE(FACE_PLEX);
    attributes[COLS + 7] = KMS_ATTR_CONTINUATION | FACE(FACE_PLEX);
    snprintf(label, sizeof(label), "%s: the pairs", font_label);
    compose(label, kms, out, &view);
    for (i = 0; i < PAIRS; ++i) {
        int differs = !same(reference, 2 * i, reference, 2 * i + 1);
        if (differs != pairs[i].differs || (pairs[i].differs && !cell_ink(reference, 2 * i + 1))) {
            snprintf(label, sizeof(label), "%s: %s %s the primary's", font_label, pairs[i].what,
                     differs ? "differs from" : "is");
            fail(label);
        }
    }
    {
        uint32_t x[CW * CH], y[CW * CH];
        int k, same_rows = 1;
        for (k = 0; k < CH; ++k)
            for (i = 0; i < CW; ++i) {
                x[k * CW + i] = reference[(CH + k) * W + i];
                y[k * CW + i] = reference[(CH + k) * W + CW + i];
            }
        same_rows = memcmp(x, y, sizeof(x)) == 0;
        if (same_rows) {
            snprintf(label, sizeof(label), "%s: bold in Noto Sans Math is the primary's bold", font_label);
            fail(label);
        }
        for (k = 0; k < CH; ++k)
            if (memcmp(&reference[(CH + k) * W + 4 * CW], &reference[(CH + k) * W + 6 * CW],
                       2 * CW * sizeof(uint32_t)) != 0) {
                snprintf(label, sizeof(label), "%s: a wide cell the face lacks is not drawn as in face 0", font_label);
                fail(label);
            }
    }

    /* Order: the primary's 'A' alone; then on a fresh raster and atlas the
       face's 'A' first and the primary's after; and the reverse. */
    open_raster(outline);
    if (kms->gles_resources) kms_atlas_reset(kms->gles_resources);
    view_init(&view);
    memset(codepoints, 0, sizeof(codepoints));
    memset(attributes, 0, sizeof(attributes));
    codepoints[0] = 'A';
    snprintf(label, sizeof(label), "%s: the primary's A alone", font_label);
    compose(label, kms, out, &view);
    memcpy(alone, reference, sizeof(alone));
    open_raster(outline);
    if (kms->gles_resources) kms_atlas_reset(kms->gles_resources);
    attributes[0] = FACE(FACE_PLEX);
    snprintf(label, sizeof(label), "%s: the face's A first", font_label);
    compose(label, kms, out, &view);
    attributes[0] = 0;
    snprintf(label, sizeof(label), "%s: then the primary's A", font_label);
    compose(label, kms, out, &view);
    if (!same(reference, 0, alone, 0)) {
        snprintf(label, sizeof(label), "%s: the primary's A after the face's is not as drawn alone", font_label);
        fail(label);
    }
    attributes[0] = FACE(FACE_PLEX);
    snprintf(label, sizeof(label), "%s: and the face's A again", font_label);
    compose(label, kms, out, &view);
    if (same(reference, 0, alone, 0)) {
        snprintf(label, sizeof(label), "%s: the face's A after the primary's is the primary's", font_label);
        fail(label);
    }
    blit_raster_attach(&font, NULL);
}

int main(void)
{
    BlitKms kms;
    KmsOutput *out;
    char error[160];
    memset(&kms, 0, sizeof(kms));
    if (blit_font_load_path(&font, "assets/fonts/Blit-Terminus16.psf") < 0 || blit_font_load_wide(&wide) < 0)
        fail("fonts do not load");
    kms.font = &font;
    kms.wide_font = &wide;
    kms.gles = blit_gles_open_surfaceless(error, sizeof(error));
    if (kms.gles == NULL) fail(error);
    kms.output_count = 1;
    out = &kms.outputs[0];
    out->info.id = 7;
    out->mode.hdisplay = W; out->mode.vdisplay = H;
    out->back.pitch = W * 4;
    out->gles_target = blit_gles_target_open(kms.gles, W, H, error, sizeof(error));
    if (out->gles_target == NULL) fail(error);
    run("Terminus (pixel)", NULL, &kms, out);
    run("Hack (outline)", "assets/fonts/text/Hack-Regular.ttf", &kms, out);
    printf("CELL_FACE_RENDER_PASS frames=%d fonts=terminus,hack faces=plex,fira,math scope=box,block,nerd "
           "fallback=stack+wide unknown=primary bold=own order=both cpu=gpu max_diff=%d\n", frames, max_diff);
    return 0;
}
