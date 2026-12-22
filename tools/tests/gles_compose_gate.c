/* ADR 0181 step 3: the GPU view compositor against the CPU one. Each scene
   is drawn by the real draw_view (the reference) and by the GLES compositor
   on Mesa's surfaceless platform, read back, and compared pixel by pixel,
   allowing 1 per channel for blend rounding (ADR 0181). Uses the packaged
   Terminus and wide fonts, so glyphs are the ones the host draws. */
#include "../../src/blit_kms.c"
#include "../../src/blit_raster.h"
#include "gate_grid.h"

#define W 320
#define H 160
#define COLS 40
#define ROWS 10
#define CW 8
#define CH 16

static uint32_t codepoints[COLS * ROWS], foreground[COLS * ROWS],
    background[COLS * ROWS];
static uint32_t attributes[COLS * ROWS];
static uint32_t reference[W * H], gpu[W * H], retained[W * H];
/* ADR 0226: a session's pictures are a table of records, each with its own
   placement table; the fixture keeps sixteen of each. */
#define GATE_IMAGES 16
static BlitGraphicsImage images[GATE_IMAGES];
static BlitGraphicsImage *image_table[GATE_IMAGES];
static BlitGraphicsPlacement image_placements[GATE_IMAGES][8];

static void fixture_reset(void)
{
    int i;
    memset(images, 0, sizeof(images));
    memset(image_placements, 0, sizeof(image_placements));
    for (i = 0; i < GATE_IMAGES; ++i) {
        images[i].placements = image_placements[i];
        images[i].placement_capacity = 8;
        image_table[i] = &images[i];
    }
}
static unsigned char image_rgb[16 * 16 * 3], image_rgba[12 * 12 * 4];
static BlitFont font, wide;
static int max_diff, damage_scenes, scenes;

static void text(int x, int y, const char *s, uint32_t fg, uint32_t bg, uint32_t attr)
{
    for (; *s && x < COLS; ++s, ++x) {
        int i = y * COLS + x;
        codepoints[i] = (unsigned char)*s;
        foreground[i] = fg ? fg + 1 : 0;
        background[i] = bg ? bg + 1 : 0;
        attributes[i] = attr;
    }
}

static void reset(void)
{
    memset(codepoints, 0, sizeof(codepoints));
    memset(foreground, 0, sizeof(foreground));
    memset(background, 0, sizeof(background));
    memset(attributes, 0, sizeof(attributes));
    fixture_reset();
}

static void image(int slot, int x, int y, int z, int rgba)
{
    BlitGraphicsImage *im = &images[slot];
    im->used = im->complete = im->visible = 1;
    im->width = rgba ? 12 : 16;
    im->height = rgba ? 12 : 16;
    im->format = rgba ? 32 : 24;
    im->pixels = rgba ? image_rgba : image_rgb;
    im->opaque = !rgba;
    im->x = x; im->y = y; im->z = z;
    im->generation = (unsigned long long)slot + 1;
}

static void diff(const char *scene, const BlitKmsSurfaceView *view);

static void compare(const char *scene, BlitKms *kms, KmsOutput *out, BlitKmsSurfaceView *view)
{
    KmsOutput ref;
    memset(&ref, 0, sizeof(ref));
    ref.mode = out->mode;
    ref.back.map = reference;
    ref.back.pitch = W * 4;
    ref.back.size = sizeof(reference);
    memset(reference, 0, sizeof(reference));
    draw_view(&ref, &font, &wide, view);
    memset(gpu, 0x55, sizeof(gpu));
    if (kms_gles_compose(kms, out, view, 1, 0, 1, NULL, 0, 0, 0, 0, gpu) < 0) {
        fprintf(stderr, "GLES_COMPOSE_FAIL %s: GPU composition failed: %s\n", scene,
                out->info.compositor_reason);
        exit(1);
    }
    remember_output_views(out, view, 1, 1);
    memcpy(retained, reference, sizeof(retained));
    diff(scene, view);
}

/* A damage frame, as the present path makes one: the CPU clears the damage
   rectangle and redraws the view limited to it over the frame it retained;
   the GPU recomposes only that damage into its persistent scene. Cells that
   changed outside the damage must stay stale on both. */
static void compare_damage(const char *scene, BlitKms *kms, KmsOutput *out,
                           BlitKmsSurfaceView *view, int dx, int dy, int dw, int dh)
{
    KmsOutput ref;
    memset(&ref, 0, sizeof(ref));
    ref.mode = out->mode;
    ref.back.map = retained;
    ref.back.pitch = W * 4;
    ref.back.size = sizeof(retained);
    view->damage_valid = 1;
    view->damage_x = dx; view->damage_y = dy;
    view->damage_width = dw; view->damage_height = dh;
    fill_rect(&ref, view->origin_x + dx * view->cell_width,
              view->origin_y + dy * view->cell_height,
              dw * view->cell_width, dh * view->cell_height, 0);
    draw_view(&ref, &font, &wide, view);
    memcpy(reference, retained, sizeof(reference));
    memset(gpu, 0x55, sizeof(gpu));
    out->info.drawn_cells = 0;
    if (kms_gles_compose(kms, out, view, 1, 0, 0, NULL, 0, 0, 0, 0, gpu) < 0) {
        fprintf(stderr, "GLES_COMPOSE_FAIL %s: GPU composition failed: %s\n", scene,
                out->info.compositor_reason);
        exit(1);
    }
    remember_output_views(out, view, 1, 1);
    view->damage_valid = 0;
    if (out->info.drawn_cells >= (unsigned long long)view->columns * view->rows) {
        fprintf(stderr, "GLES_COMPOSE_FAIL %s: the GPU recomposed the whole view (%llu cells)\n",
                scene, out->info.drawn_cells);
        exit(1);
    }
    diff(scene, view);
    ++damage_scenes;
}

static void diff(const char *scene, const BlitKmsSurfaceView *view)
{
    int i, bad = 0;
    ++scenes;
    for (i = 0; i < W * H; ++i) {
        uint32_t a = reference[i] & 0xffffffU, b = gpu[i] & 0xffffffU;
        int c, worst = 0;
        for (c = 0; c < 24; c += 8) {
            int d = (int)((a >> c) & 255) - (int)((b >> c) & 255);
            if (d < 0) d = -d;
            if (d > worst) worst = d;
        }
        if (worst > max_diff) max_diff = worst;
        /* Bold is two strikes on the CPU, each rounded, and one blend of
           their combined coverage on the GPU: up to 2 on its antialiased
           edges. Everywhere else the contract is 1. */
        {
            int cx = (i % W - view->origin_x) / view->cell_width;
            int cy = (i / W - view->origin_y) / view->cell_height;
            if (worst == 2 && cx >= 0 && cy >= 0 && cx < view->columns && cy < view->rows &&
                (gate_cells.attributes[cy * gate_cells.stride + cx] & 1))
                worst = 1;
        }
        if (worst > 1) {
            if (bad < 3)
                fprintf(stderr, "GLES_COMPOSE_FAIL %s at %d,%d: cpu %06x gpu %06x\n",
                        scene, i % W, i / W, a, b);
            ++bad;
        }
    }
    if (bad) {
        fprintf(stderr, "GLES_COMPOSE_FAIL %s: %d pixels differ by more than 1\n", scene, bad);
        exit(1);
    }
}

int main(void)
{
    fixture_reset();
    BlitKms kms;
    KmsOutput *out;
    BlitKmsSurfaceView view;
    char error[160];
    int i;
    memset(&kms, 0, sizeof(kms));
    if (blit_font_load_path(&font, "assets/fonts/Blit-Terminus16.psf") < 0 ||
        blit_font_load_wide(&wide) < 0) {
        fprintf(stderr, "GLES_COMPOSE_FAIL fonts do not load\n");
        return 1;
    }
    kms.font = &font;
    kms.wide_font = &wide;
    kms.gles = blit_gles_open_surfaceless(error, sizeof(error));
    if (kms.gles == NULL) { fprintf(stderr, "GLES_COMPOSE_FAIL %s\n", error); return 1; }
    kms.output_count = 1;
    out = &kms.outputs[0];
    out->info.id = 7;
    out->mode.hdisplay = W; out->mode.vdisplay = H;
    out->back.pitch = W * 4;
    out->gles_target = blit_gles_target_open(kms.gles, W, H, error, sizeof(error));
    if (out->gles_target == NULL) { fprintf(stderr, "GLES_COMPOSE_FAIL %s\n", error); return 1; }
    for (i = 0; i < 16 * 16; ++i) {
        image_rgb[i * 3] = (unsigned char)(i * 7);
        image_rgb[i * 3 + 1] = (unsigned char)(255 - i);
        image_rgb[i * 3 + 2] = (unsigned char)(i * 3);
    }
    for (i = 0; i < 12 * 12; ++i) {
        image_rgba[i * 4] = 250; image_rgba[i * 4 + 1] = 40;
        image_rgba[i * 4 + 2] = (unsigned char)(i * 5);
        image_rgba[i * 4 + 3] = (unsigned char)(i * 255 / 143);
    }

    memset(&view, 0, sizeof(view));
    view.display_id = 7; view.surface_id = 1;
    view.columns = COLS; view.rows = ROWS; gate_cells.stride = COLS;
    view.cell_width = CW; view.cell_height = CH;
    gate_cells.codepoints = codepoints; gate_cells.foreground = foreground;
    gate_cells.background = background; gate_cells.attributes = attributes;
    view.default_foreground = 0xd0d0d0; view.default_background = 0x101820;
    view.graphics = image_table; view.graphics_count = GATE_IMAGES;

    reset();
    text(0, 0, "plain text on the default background", 0, 0, 0);
    text(0, 1, "colours", 0xff8040, 0x204060, 0);
    text(9, 1, "explicit black", 0xffffff, 0x000000, 0);
    text(0, 2, "bold", 0, 0, 1);
    text(6, 2, "italic", 0, 0, 128);
    text(14, 2, "underline", 0x40ff40, 0, 4);
    text(25, 2, "strike", 0, 0, 512);
    text(0, 3, "dim", 0, 0, 2);
    text(5, 3, "reverse", 0x80ff80, 0x302010, 8);
    text(0, 4, "box \xe2\x94\x80", 0, 0, 0);
    codepoints[4 * COLS + 4] = 0x2500; codepoints[4 * COLS + 5] = 0x2588;
    codepoints[4 * COLS + 6] = 0x2580;
    codepoints[5 * COLS + 0] = 0x4e2d; attributes[5 * COLS + 0] = KMS_ATTR_WIDE;
    attributes[5 * COLS + 1] = KMS_ATTR_CONTINUATION;
    view.cursor_visible = 1; view.cursor_x = 3; view.cursor_y = 0; view.cursor_style = 1;
    compare("text", &kms, out, &view);

    view.cursor_style = 4; view.cursor_x = 8; view.surface_revision = 2;
    compare("underline cursor", &kms, out, &view);
    view.cursor_style = 6; view.surface_revision = 3;
    compare("bar cursor", &kms, out, &view);

    /* Damage: rewrite part of row 2 and move the cursor inside the damage;
       also change a cell outside it, which both must leave stale. */
    view.cursor_style = 1; view.cursor_x = 3; view.cursor_y = 0; view.surface_revision = 30;
    compare("damage base", &kms, out, &view);
    text(2, 2, "NEW ital", 0xffe000, 0x402040, 128);
    text(30, 6, "stale", 0, 0, 0);
    view.cursor_x = 5; view.cursor_y = 2; view.surface_revision = 31;
    compare_damage("damage: italic run and cursor", &kms, out, &view, 0, 0, 12, 3);
    text(14, 2, "UNDER", 0x40ff40, 0, 4 | 1);
    view.surface_revision = 32;
    compare_damage("damage: bold underline mid-row", &kms, out, &view, 14, 2, 5, 1);

    reset();
    text(0, 2, "text over, under and between images", 0xffffff, 0, 0);
    text(2, 3, "coloured cell", 0, 0x0000c0, 0);
    image(0, 4, 20, -1073741825, 0);
    image(1, 40, 36, -1, 1);
    image(2, 90, 40, 5, 1);
    view.cursor_visible = 0;
    view.surface_revision = 4; ++view.graphics_signature;
    compare("image bands", &kms, out, &view);

    /* The host's font: Hack at 11x22 with colour emoji and the Arabic word
       face, whose words' ink overhangs their row (ADR 0241). */
    {
        BlitRaster *raster = blit_raster_open(&font, "assets/fonts/text/Hack-Regular.ttf",
                                              "assets/fonts/NotoColorEmoji.ttf", 11, 22);
        if (raster == NULL ||
            !blit_raster_set_arabic_words(raster, "assets/fonts/NotoNaskhArabic-Regular.ttf")) {
            fprintf(stderr, "GLES_COMPOSE_FAIL the Hack/Arabic raster does not open\n");
            return 1;
        }
        blit_raster_attach(&font, raster);
    }
    reset();
    view.cell_width = 11; view.cell_height = 22;
    view.columns = 29; view.rows = 7;
    text(0, 0, "Modern text, 11x22", 0, 0, 0);
    text(0, 1, "bold", 0, 0, 1);
    text(6, 1, "italic", 0xffd080, 0x203040, 128);
    codepoints[2 * COLS + 0] = 0x1F600; attributes[2 * COLS + 0] = KMS_ATTR_WIDE;
    attributes[2 * COLS + 1] = KMS_ATTR_CONTINUATION;
    codepoints[2 * COLS + 3] = 0x2764;
    codepoints[3 * COLS + 4] = 0xfeb2;
    codepoints[3 * COLS + 5] = 0xfe92;
    {
        static uint32_t combining[COLS * ROWS * BLIT_MAX_COMBINING];
        static unsigned char counts[COLS * ROWS];
        memset(combining, 0, sizeof(combining));
        memset(counts, 0, sizeof(counts));
        combining[(3 * COLS + 5) * BLIT_MAX_COMBINING] = 0x0650;
        counts[3 * COLS + 5] = 1;
        gate_cells.combining = combining;
        gate_cells.combining_count = counts;
        view.cursor_visible = 0;
        view.surface_revision = 10;
        compare("hack, emoji, arabic", &kms, out, &view);
        view.cursor_visible = 1; view.cursor_style = 1;
        view.cursor_x = 5; view.cursor_y = 3; view.surface_revision = 11;
        compare("block cursor on overhanging ink", &kms, out, &view);
        /* Damage on the overhanging font: the region widens for ink, and
           sources outside it redraw clipped. */
        codepoints[3 * COLS + 6] = 0xfeb3;
        codepoints[1 * COLS + 20] = 'Q';
        view.cursor_x = 6; view.surface_revision = 13;
        compare_damage("damage: arabic neighbour under the cursor, overhang", &kms, out,
                       &view, 6, 3, 1, 1);
        text(0, 4, "wide damage", 0xffffff, 0x305030, 1);
        view.cursor_visible = 0; view.surface_revision = 14;
        compare_damage("damage: bold row on overhanging font", &kms, out, &view, 0, 4, 11, 1);
        /* hibr's title bar, brackets style, against the view's right edge:
           a tee, "_ <white square> x", a tee, on the bar's colour. */
        {
            static const uint32_t bar[] = { 0x2524, '_', ' ', 0x25a1, ' ', 'x', 0x251c };
            int k, start = view.columns - 7;
            view.cursor_visible = 0;
            for (k = 0; k < view.columns; ++k) {
                codepoints[5 * COLS + k] = ' ';
                background[5 * COLS + k] = 0x3a3f48 + 1;
                foreground[5 * COLS + k] = 0xe0e0e0 + 1;
                attributes[5 * COLS + k] = 0;
            }
            for (k = 0; k < 7; ++k) codepoints[5 * COLS + start + k] = bar[k];
            foreground[5 * COLS + start + 5] = 0xff5050 + 1;
            view.surface_revision = 12;
            compare("title bar buttons at the right edge", &kms, out, &view);
        }
    }
    /* ADR 0241: Arabic words, shaped and drawn as slices of one sprite per
       word: a clean frame (bold, italic and a colour change mid-word), the
       block cursor mid-word, and damage on one letter -- changed, then
       turned into a space -- which widens to its whole word. */
    {
        static uint32_t combining[COLS * ROWS * BLIT_MAX_COMBINING];
        static unsigned char counts[COLS * ROWS];
        /* the bismillah, and "al-salamu alaykum", in Hibr's visual cells */
        static const uint32_t line1[][3] = {
            {0xfee2,0x650,0},{0xfef4,0,0},{0xfea3,0x650,0},{0xfeae,0x64e,0x651},{0xfedf,0,0},{0xfe8d,0,0},
            {0x20,0,0},{0xfee6,0x650,0},{0xfee4,0x670,0},{0xfea3,0x652,0},{0xfeae,0x64e,0x651},{0xfedf,0,0},
            {0xfe8d,0,0},{0x20,0,0},{0xfeea,0x650,0},{0xfee0,0,0},{0xfedf,0,0},{0xfe8d,0,0},{0x20,0,0},
            {0xfee2,0x650,0},{0xfeb4,0x652,0},{0xfe91,0x650,0} };
        static const uint32_t line2[] = { 0xfee2,0xfedc,0xfef4,0xfee0,0xfecb,0x20,0xfee1,0xfefc,0xfeb4,0xfedf,0xfe8d };
        BlitRaster *raster = blit_raster_open(&font, "assets/fonts/text/Hack-Regular.ttf",
                                              "assets/fonts/NotoColorEmoji.ttf", 11, 22);
        int k, m;
        if (raster == NULL ||
            !blit_raster_set_arabic_words(raster, "assets/fonts/NotoNaskhArabic-Regular.ttf")) {
            fprintf(stderr, "GLES_COMPOSE_FAIL the Arabic words raster does not open\n");
            return 1;
        }
        blit_raster_attach(&font, raster);
        reset();
        memset(combining, 0, sizeof(combining));
        memset(counts, 0, sizeof(counts));
        view.cell_width = 11; view.cell_height = 22; view.columns = 29; view.rows = 7;
        gate_cells.combining = combining; gate_cells.combining_count = counts;
        for (k = 0; k < 22; ++k) {
            int i = 1 * COLS + 2 + k;
            codepoints[i] = line1[k][0] == 0x20 ? 0 : line1[k][0];
            for (m = 1; m < 3 && line1[k][m]; ++m) {
                combining[i * BLIT_MAX_COMBINING + m - 1] = line1[k][m];
                counts[i] = (unsigned char)m;
            }
        }
        for (k = 0; k < 11; ++k) codepoints[3 * COLS + 2 + k] = line2[k] == 0x20 ? 0 : line2[k];
        for (k = 2; k < 7; ++k) attributes[3 * COLS + k] = 1;                 /* bold word */
        for (k = 8; k < 13; ++k) attributes[5 * COLS + k] = 128;               /* italic word */
        for (k = 0; k < 5; ++k) codepoints[5 * COLS + 8 + k] = line2[6 + k];
        foreground[1 * COLS + 10] = 0xff8040 + 1;                              /* colour mid-word */
        text(14, 3, "Latin", 0, 0, 0);
        /* ADR 0243: a run the word face refuses (a Latin acute on a beh) is
           drawn cell by cell from the glyph stack, beside a word. */
        codepoints[5 * COLS + 16] = 0xfe8f;
        combining[(5 * COLS + 16) * BLIT_MAX_COMBINING] = 0x0301;
        counts[5 * COLS + 16] = 1;
        codepoints[5 * COLS + 18] = 0xfe91; codepoints[5 * COLS + 19] = 0xfe90;
        view.cursor_visible = 0; view.surface_revision = 30;
        compare("arabic words", &kms, out, &view);
        view.cursor_visible = 1; view.cursor_style = 1;
        view.cursor_x = 9; view.cursor_y = 1; view.surface_revision = 31;
        compare("block cursor mid-word", &kms, out, &view);
        view.cursor_visible = 0;
        codepoints[1 * COLS + 11] = 0xfeb3;
        view.surface_revision = 32;
        compare_damage("damage: one letter of a word", &kms, out, &view, 11, 1, 1, 1);
        codepoints[3 * COLS + 4] = 0;
        view.surface_revision = 33;
        compare_damage("damage: a letter becomes a space", &kms, out, &view, 4, 3, 1, 1);
        /* The far end of a six-cell word, beyond any ink margin: only the
           word's widening redraws its other end. */
        codepoints[1 * COLS + 7] = 0xfe8e;
        view.surface_revision = 34;
        compare_damage("damage: the far end of a long word", &kms, out, &view, 7, 1, 1, 1);
        codepoints[5 * COLS + 17] = 0xfe92;
        view.surface_revision = 35;
        compare_damage("damage: a letter beside a refused run", &kms, out, &view, 17, 5, 1, 1);
        gate_cells.combining = NULL; gate_cells.combining_count = NULL;
    }
    /* Scaled images, as a wallpaper is: odd ratios up and down. */
    {
        static const int sizes[][2] = { {37, 23}, {9, 41}, {200, 120}, {13, 13} };
        int k;
        reset();
        view.cell_width = 11; view.cell_height = 22; view.columns = 29; view.rows = 7;
        gate_cells.combining = NULL; gate_cells.combining_count = NULL; view.cursor_visible = 0;
        text(0, 1, "text over a scaled wallpaper", 0xffffff, 0, 0);
        for (k = 0; k < 4; ++k) {
            image(0, 3 + k * 50, 5, -1073741825, 0);
            images[0].placement_width = sizes[k][0];
            images[0].placement_height = sizes[k][1];
            image(1, 60, 70, -1, 1);
            images[1].placement_width = 31 + k * 17;
            images[1].placement_height = 5 + k * 9;
            view.surface_revision = 20 + k; ++view.graphics_signature;
            compare("scaled images", &kms, out, &view);
        }
    }
    printf("GLES_COMPOSE_PASS scenes=%d damage_scenes=%d max_channel_diff=%d overhang=%s "
           "renderer=\"%s\"\n", scenes, damage_scenes, max_diff, blit_font_has_overhang(&font) ? "yes" : "no", blit_gles_identity(kms.gles));
    return 0;
}
