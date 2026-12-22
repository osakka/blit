/* ADR 0245 phase 2b, section 1: an installed codepoint is drawn only in a
   view that holds it, and the view is checked before every cache of drawn
   glyphs -- the raster's and the GLES compositor's sprite atlas.

   One raster, the real draw_view (the CPU compositor) and the real GLES
   compositor on Mesa's surfaceless platform. The store is stood in for by
   its two hooks, which are the interface the renderers ask through
   (blit_raster_set_installed_lookup, blit_font_set_installed_visible):

     U+102000  a user set's glyph, uid 1001's (Nerd's U+F015)
     U+102001  never allocated
     U+102002  a system set's glyph, every view's (Nerd's U+F021)

   A row of the three is drawn in uid 1001's view, uid 1002's and the
   system view (NULL), in both orders on a fresh raster and atlas each --
   the owner first, so the drawn glyph is cached before a stranger asks,
   and the stranger first, so the replacement is cached before the owner
   asks -- and each frame is checked:

     - in 1002's view and the system view, U+102000 is pixel for pixel the
       never-allocated U+102001 (nothing tells the two apart);
     - in 1001's view it is the glyph, not the replacement;
     - U+102002 is the same glyph in every view;
     - the GPU's frame is the CPU's, within 1 per channel (ADR 0181).

   Under the pixel font (Terminus, as Blit starts) and an outline (Hack). */
#include "../../src/blit_kms.c"
#include "../../src/blit_raster.h"
#include "gate_grid.h"
#include <ft2build.h>
#include FT_FREETYPE_H

#define W 96
#define H 32
#define COLS 12
#define ROWS 2
#define CW 8
#define CH 16

#define USER_CP 0x102000u
#define NEVER_CP 0x102001u
#define SYSTEM_CP 0x102002u
#define OWNER_UID 1001L

static uint32_t codepoints[COLS * ROWS], foreground[COLS * ROWS], background[COLS * ROWS];
static uint32_t attributes[COLS * ROWS];
static uint32_t reference[W * H], gpu[W * H];
static BlitFont font, wide;
static FT_Library library;
static FT_Face nerd;
static FT_UInt user_glyph, system_glyph;
static int frames, max_diff;

static int lookup(uint32_t codepoint, void **face, unsigned *glyph)
{
    if (codepoint != USER_CP && codepoint != SYSTEM_CP) return 0;
    *face = nerd;
    *glyph = codepoint == USER_CP ? user_glyph : system_glyph;
    return 1;
}

static int visible(const BlitGlyphView *view, uint32_t codepoint)
{
    if (codepoint != USER_CP) return 1;
    return view && view->uid == OWNER_UID;
}

static void fail(const char *what)
{
    fprintf(stderr, "GLYPH_VIEW_RENDER_FAIL %s\n", what);
    exit(1);
}

/* A cell's pixels from FRAME, as they were composed. */
static void cell(const uint32_t *frame, int column, uint32_t out[CW * CH])
{
    int x, y;
    for (y = 0; y < CH; ++y)
        for (x = 0; x < CW; ++x) out[y * CW + x] = frame[y * W + column * CW + x];
}

static int same_cell(const uint32_t *frame, int a, int b)
{
    uint32_t x[CW * CH], y[CW * CH];
    cell(frame, a, x);
    cell(frame, b, y);
    return memcmp(x, y, sizeof(x)) == 0;
}

static void compose(const char *label, BlitKms *kms, KmsOutput *out, BlitKmsSurfaceView *view)
{
    KmsOutput ref;
    int i, c;
    char what[160];
    memset(&ref, 0, sizeof(ref));
    ref.mode = out->mode;
    ref.back.map = reference;
    ref.back.pitch = W * 4;
    ref.back.size = sizeof(reference);
    memset(reference, 0, sizeof(reference));
    draw_view(&ref, &font, &wide, view);
    if (ref.glyph_view != NULL) {
        snprintf(what, sizeof(what), "%s: draw_view left the output in a session's view", label);
        fail(what);
    }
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
            if (d > 1) {
                snprintf(what, sizeof(what), "%s: GPU differs from CPU at (%d,%d): %06x vs %06x",
                         label, i % W, i / W, reference[i] & 0xffffff, gpu[i] & 0xffffff);
                fail(what);
            }
        }
    ++frames;
}

/* One view's frame, checked on the CPU's pixels (the GPU's match them). */
static void frame(const char *label, BlitKms *kms, KmsOutput *out, BlitKmsSurfaceView *view,
                  const BlitGlyphView *glyph_view, uint32_t system_cell[CW * CH])
{
    char what[200];
    uint32_t now[CW * CH];
    view->glyph_view = glyph_view;
    compose(label, kms, out, view);
    if (glyph_view && glyph_view->uid == OWNER_UID) {
        if (same_cell(reference, 0, 2)) {
            snprintf(what, sizeof(what), "%s: the owner's view draws its glyph as the replacement", label);
            fail(what);
        }
    } else if (!same_cell(reference, 0, 2)) {
        snprintf(what, sizeof(what), "%s: outside the owner's view U+102000 is not the never-allocated U+102001", label);
        fail(what);
    }
    if (same_cell(reference, 4, 2)) {
        snprintf(what, sizeof(what), "%s: the system set's glyph is the replacement", label);
        fail(what);
    }
    cell(reference, 4, now);
    if (system_cell[0] == 0xffffffffu) memcpy(system_cell, now, sizeof(now));
    else if (memcmp(system_cell, now, sizeof(now)) != 0) {
        snprintf(what, sizeof(what), "%s: the system set's glyph differs between views", label);
        fail(what);
    }
}

static void run(const char *font_label, const char *outline, int owner_first, BlitKms *kms, KmsOutput *out)
{
    static const BlitGlyphView owner = { OWNER_UID }, stranger = { 1002L };
    BlitKmsSurfaceView view;
    uint32_t system_cell[CW * CH];
    char label[96];
    BlitRaster *raster = outline ?
        blit_raster_open(&font, outline, "assets/fonts/NotoColorEmoji.ttf", CW, CH) :
        blit_raster_open_pixel(&font, "assets/fonts/NotoColorEmoji.ttf", CW, CH);
    if (!raster) fail("the raster does not open");
    blit_raster_attach(&font, raster);
    /* A fresh atlas: nothing drawn yet in either view. */
    if (kms->gles_resources) kms_atlas_reset(kms->gles_resources);
    memset(&view, 0, sizeof(view));
    view.display_id = 7; view.surface_id = 1;
    view.columns = COLS; view.rows = ROWS; gate_cells.stride = COLS;
    view.cell_width = CW; view.cell_height = CH;
    gate_cells.codepoints = codepoints; gate_cells.foreground = foreground;
    gate_cells.background = background; gate_cells.attributes = attributes;
    view.default_foreground = 0xd0d0d0; view.default_background = 0x101820;
    system_cell[0] = 0xffffffffu;
    snprintf(label, sizeof(label), "%s, %s first: ", font_label, owner_first ? "owner" : "stranger");
    {
        char a[128], b[128], c[128], d[128];
        snprintf(a, sizeof(a), "%suid 1001", label);
        snprintf(b, sizeof(b), "%suid 1002", label);
        snprintf(c, sizeof(c), "%ssystem view", label);
        snprintf(d, sizeof(d), "%suid 1001 again", label);
        if (owner_first) {
            frame(a, kms, out, &view, &owner, system_cell);
            frame(b, kms, out, &view, &stranger, system_cell);
            frame(c, kms, out, &view, NULL, system_cell);
            frame(d, kms, out, &view, &owner, system_cell);
        } else {
            frame(b, kms, out, &view, &stranger, system_cell);
            frame(c, kms, out, &view, NULL, system_cell);
            frame(a, kms, out, &view, &owner, system_cell);
            frame(d, kms, out, &view, &stranger, system_cell);
        }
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
    if (FT_Init_FreeType(&library) || FT_New_Face(library, "assets/fonts/SymbolsNerdFontMono-Regular.ttf", 0, &nerd))
        fail("the Nerd face does not open");
    user_glyph = FT_Get_Char_Index(nerd, 0xf015);
    system_glyph = FT_Get_Char_Index(nerd, 0xf021);
    if (!user_glyph || !system_glyph) fail("the Nerd face lacks U+F015 or U+F021");
    blit_raster_set_installed_lookup(lookup);
    blit_font_set_installed_visible(visible);

    memset(codepoints, 0, sizeof(codepoints));
    codepoints[0] = USER_CP;
    codepoints[2] = NEVER_CP;
    codepoints[4] = SYSTEM_CP;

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

    run("Terminus (pixel)", NULL, 1, &kms, out);
    run("Terminus (pixel)", NULL, 0, &kms, out);
    run("Hack (outline)", "assets/fonts/text/Hack-Regular.ttf", 1, &kms, out);
    run("Hack (outline)", "assets/fonts/text/Hack-Regular.ttf", 0, &kms, out);
    printf("GLYPH_VIEW_RENDER_PASS frames=%d fonts=terminus,hack orders=owner_first,stranger_first "
           "hidden=never_allocated cpu=gpu max_diff=%d\n", frames, max_diff);
    return 0;
}
