#include "blit_raster.h"
#include "blit_font_registry.h"
#include "blit_cell_word.h"
#include "blit_emoji_presentation.h"
#include "blit_control_glyphs.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_COLOR_H
#include FT_ADVANCES_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H
#include "../vendor/harfbuzz/hb.h"
#include "../vendor/harfbuzz/hb-ft.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define RASTER_SETS BLIT_RASTER_CACHE_SETS
#define RASTER_WAYS BLIT_RASTER_CACHE_WAYS
#define RASTER_SLOTS (RASTER_SETS * RASTER_WAYS)
#define RASTER_MAX_BYTES (4U * 1024U * 1024U)

typedef struct {
    BlitCellCluster key;
    int valid;
    unsigned age;
    unsigned char *pixels;
    BlitRasterGlyph glyph;
} RasterEntry;

/* ADR 0241: a shaped word's canvas, `width` (its cells) by `height` rows
   from `top` (rows from the cell's top; negative above it), regular and,
   once asked for, bold. `missing`: the face lacks a scalar of the word; its
   cells are drawn one by one as before. */
struct RasterWord {
    BlitCellWord *key;
    int valid, missing, width, height, top;
    unsigned age;
    unsigned long long serial;
    unsigned char *pixels[2];
};
/* 32,768 words: two displays full of distinct words (about 5,700 at 22 px
   on 3840x2160) leave every set well under its eight ways. */
#define WORD_SETS 4096
#define WORD_WAYS 8
#define WORD_MAX_BYTES (32U * 1024U * 1024U)

struct BlitRaster {
    BlitFont fallback;
    int pixel;  /* a pixel font's raster: blit_raster_open_pixel (ADR 0199) */
    FT_Library library;
    FT_Face outline, colour, text_emoji;
    /* ADR 0195: the glyph stack beside the text font. Each may be absent;
       a missing face is skipped, never fatal. */
    FT_Face icons, nerd, symbols[BLIT_FACE_SYMBOLS_COUNT], unifont[BLIT_FACE_UNIFONT_COUNT];
    int cap; /* the text font's cap height in pixels: the icons' box */
    /* Blit's icon font, in its own units (ADR 0197): one column's advance,
       and the height of the box every icon is drawn in. A part spanning
       columns has an advance of its span in columns. */
    double icon_advance, icon_cap;
    /* ADR 0237: the icon font's parts that span rows ('BLrw': glyph id,
       rows, row), sorted by glyph id; an icon spans columns by its advance
       and rows by this. */
    struct { unsigned short glyph; unsigned char rows, row; } icon_rows[512];
    int icon_row_count;
    /* ADR 0241: the face Arabic words are shaped in, unhinted, and its
       alef's top in font units (set at the text font's cap height). */
    FT_Face words;
    hb_font_t *words_font;
    hb_buffer_t *words_buffer;
    double words_alef_top;
    char words_path[1024];
    struct RasterWord *word_cache;          /* WORD_SETS x WORD_WAYS */
    size_t word_bytes;
    unsigned word_reclaim;
    unsigned long long word_serial, word_hits, word_misses, word_dropped;
    /* ADR 0218: how text glyphs are hinted. Zero is full, what text always did. */
    BlitRasterHinting hinting;
    /* ADR 0227: the master drawing a font of masters (its design cell; zero
       for a single-file font), and the whole multiple of that cell the cell
       height is, or zero when it is scaled. */
    BlitFontGrid master;
    int master_scale;
    int text_em[2];
    hb_font_t *colour_font;
    hb_buffer_t *shape_buffer;
    int width, height, em, baseline;
    size_t bytes;
    unsigned long renders;
    /* Lookups the cache answered, and those it had to raster for. */
    unsigned long long hits, misses;
    unsigned reclaim_slot;
    RasterEntry cache[RASTER_SLOTS];
    /* ADR 0211, 0212: each pen-drawn glyph's FG, LINE and MIX planes: Slate's
       window glyphs, then the controls'. */
    unsigned char *window_planes[BLIT_CHROME_PENS][3];
    /* ADR 0245: the installed sets' generation this cache was drawn at. */
    unsigned long installed_generation;
    /* Gitea #212 (ADR 0243 step 4): the registry faces a cell may select,
       by their number, opened the first time a cell asks for one: a cell
       face (a text font) fitted to the cell as the text font is, its em and
       baseline; a fitted face drawn as the symbol faces are. tried: asked
       for once, open or not. */
    struct { FT_Face face; int em, baseline, fitted, tried; } faces[BLIT_RASTER_FACES];
};

/* Gitea #212: the registry's faces by number, from the generated registry:
   file, how it is drawn, and whether a cell may select it. */
static const struct { const char *file, *draw; int number, selectable; } raster_registry[] = {
#define RASTER_REGISTRY_FACE(id, role, draw, file, family, number, selectable) {file, draw, number, selectable},
    BLIT_FONT_REGISTRY(RASTER_REGISTRY_FACE)
#undef RASTER_REGISTRY_FACE
};

/* ADR 0245: the installed sets' remap (the glyph store's). How often what
   they draw has changed is counted in src/blit_font.c, which every renderer
   links, so the GLES atlas can read it without this file. */
static BlitRasterInstalledLookup raster_installed_lookup;

void blit_raster_set_installed_lookup(BlitRasterInstalledLookup lookup)
{
    raster_installed_lookup = lookup;
    blit_font_installed_changed();
}

void blit_raster_installed_changed(void)
{
    blit_font_installed_changed();
}

static int installed_block(uint32_t scalar)
{
    return scalar >= BLIT_RASTER_INSTALLED_FIRST && scalar <= BLIT_RASTER_INSTALLED_LAST;
}

static int ceil_26_6(FT_Pos value) { return (int)((value + 63) / 64); }

/* The loaded glyph's top, in 26.6 pixels above the baseline. */
static FT_Pos face_top(FT_Face face)
{
    FT_BBox box;
    if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return 0;
    FT_Outline_Get_CBox(&face->glyph->outline, &box);
    return box.yMax;
}

void blit_raster_close(BlitRaster *raster)
{
    int i;
    if (!raster) return;
    for (i = 0; i < RASTER_SLOTS; ++i) free(raster->cache[i].pixels);
    for (i = 0; i < (int)BLIT_CHROME_PENS * 3; ++i) free(raster->window_planes[i / 3][i % 3]);
    if (raster->shape_buffer) hb_buffer_destroy(raster->shape_buffer);
    if (raster->colour_font) hb_font_destroy(raster->colour_font);
    if (raster->word_cache) {
        unsigned w;
        for (w = 0; w < WORD_SETS * WORD_WAYS; ++w) {
            free(raster->word_cache[w].key);
            free(raster->word_cache[w].pixels[0]);
            free(raster->word_cache[w].pixels[1]);
        }
        free(raster->word_cache);
    }
    if (raster->words_font) hb_font_destroy(raster->words_font);
    if (raster->words_buffer) hb_buffer_destroy(raster->words_buffer);
    if (raster->words) FT_Done_Face(raster->words);
    if (raster->icons) FT_Done_Face(raster->icons);
    if (raster->nerd) FT_Done_Face(raster->nerd);
    for (i = 0; i < BLIT_FACE_SYMBOLS_COUNT; ++i) if (raster->symbols[i]) FT_Done_Face(raster->symbols[i]);
    for (i = 0; i < BLIT_FACE_UNIFONT_COUNT; ++i) if (raster->unifont[i]) FT_Done_Face(raster->unifont[i]);
    if (raster->text_emoji) FT_Done_Face(raster->text_emoji);
    for (i = 0; i < BLIT_RASTER_FACES; ++i) if (raster->faces[i].face) FT_Done_Face(raster->faces[i].face);
    if (raster->outline) FT_Done_Face(raster->outline);
    if (raster->colour) FT_Done_Face(raster->colour);
    if (raster->library) FT_Done_FreeType(raster->library);
    free(raster);
}

/* A face from the font directory, or NULL when it is absent or unusable. */
static FT_Face stack_face(BlitRaster *raster, const char *directory, int length,
                          const char *name)
{
    char path[1024];
    FT_Face face = NULL;
    if (snprintf(path, sizeof(path), "%.*s%s", length, directory, name) >= (int)sizeof(path))
        return NULL;
    if (FT_New_Face(raster->library, path, 0, &face)) return NULL;
    if (!FT_IS_SCALABLE(face) || FT_Select_Charmap(face, FT_ENCODING_UNICODE)) {
        FT_Done_Face(face);
        return NULL;
    }
    return face;
}

/* ADR 0199: a pixel font has no metrics but its pixels. Its baseline is the
   row under its H, its cap height that H's ink, and its em the size a text
   face with that cap height would have; each scaled to the cell. */
static void pixel_metrics(BlitRaster *raster)
{
    const BlitFont *font = &raster->fallback;
    size_t index = blit_font_glyph_index(font, 'H');
    int top = -1, bottom = -1, row, column;

    for (row = 0; row < (int)font->height; ++row)
        for (column = 0; column < (int)font->width; ++column)
            if (blit_font_glyph_pixel(font, index, 'H', row, column)) {
                if (top < 0) top = row;
                bottom = row;
            }
    if (top < 0) {
        raster->baseline = raster->height * 4 / 5;
        raster->cap = raster->height * 7 / 10;
    } else {
        raster->baseline = (bottom + 1) * raster->height / (int)font->height;
        raster->cap = (bottom - top + 1) * raster->height / (int)font->height;
    }
    raster->em = raster->cap * 10 / 7;
    if (raster->em > raster->height) raster->em = raster->height;
}

/* ADR 0195: the stack's faces sit beside the colour emoji face. The icons'
   box is the text font's cap height, as the outline generator fitted them:
   OS/2 sCapHeight where the font says, else the height of its H. */
static void open_stack(BlitRaster *raster, const char *colour_path)
{
    static const char *const symbols[BLIT_FACE_SYMBOLS_COUNT] = BLIT_FACE_SYMBOLS;
    static const char *const unifont[BLIT_FACE_UNIFONT_COUNT] = BLIT_FACE_UNIFONT;
    const char *slash = strrchr(colour_path, '/');
    int length = slash ? (int)(slash - colour_path + 1) : 0, i;
    TT_OS2 *os2 = raster->outline ?
        (TT_OS2 *)FT_Get_Sfnt_Table(raster->outline, FT_SFNT_OS2) : NULL;
    raster->icons = stack_face(raster, colour_path, length, BLIT_FACE_ICONS);
    if (raster->icons) {
        FT_Fixed advance = 0;
        TT_OS2 *icon_os2 = (TT_OS2 *)FT_Get_Sfnt_Table(raster->icons, FT_SFNT_OS2);
        raster->icon_advance = !FT_Get_Advance(raster->icons, 0, FT_LOAD_NO_SCALE, &advance) &&
            advance > 0 ? (double)advance : raster->icons->units_per_EM * 0.6;
        raster->icon_cap = icon_os2 && icon_os2->sCapHeight > 0 ?
            (double)icon_os2->sCapHeight : raster->icons->units_per_EM * 0.7;
        {
            /* uint16 count, then count x {uint16 glyph, uint8 rows, uint8 row},
               big-endian, glyph ids ascending (build-blit-icons.py). */
            FT_ULong length = 0;
            unsigned char *table;
            if (!FT_Load_Sfnt_Table(raster->icons, FT_MAKE_TAG('B', 'L', 'r', 'w'), 0, NULL, &length) &&
                length >= 2 && length <= 2 + 4 * 512 && (table = malloc(length)) != NULL) {
                if (!FT_Load_Sfnt_Table(raster->icons, FT_MAKE_TAG('B', 'L', 'r', 'w'), 0, table, &length)) {
                    int count = table[0] << 8 | table[1], k;
                    if (2 + 4 * (FT_ULong)count <= length)
                        for (k = 0; k < count && k < 512; ++k) {
                            raster->icon_rows[k].glyph = (unsigned short)(table[2 + 4 * k] << 8 | table[3 + 4 * k]);
                            raster->icon_rows[k].rows = table[4 + 4 * k];
                            raster->icon_rows[k].row = table[5 + 4 * k];
                            raster->icon_row_count = k + 1;
                        }
                }
                free(table);
            }
        }
    }
    raster->nerd = stack_face(raster, colour_path, length, BLIT_FACE_NERD);
    for (i = 0; i < BLIT_FACE_SYMBOLS_COUNT; ++i)
        raster->symbols[i] = stack_face(raster, colour_path, length, symbols[i]);
    for (i = 0; i < BLIT_FACE_UNIFONT_COUNT; ++i)
        raster->unifont[i] = stack_face(raster, colour_path, length, unifont[i]);
    if (!raster->outline)
        return;  /* a pixel font's metrics come from its own H */
    if (os2 && os2->version >= 2 && os2->sCapHeight > 0)
        raster->cap = (int)((long)os2->sCapHeight * raster->em / raster->outline->units_per_EM);
    else if (!FT_Set_Pixel_Sizes(raster->outline, 0, raster->em) &&
             !FT_Load_Char(raster->outline, 'H', FT_LOAD_DEFAULT))
        raster->cap = (int)(face_top(raster->outline) + 63) / 64;
    if (raster->cap < 1 || raster->cap > raster->height) raster->cap = raster->height * 7 / 10;
}

/* ADR 0227: a pixel-grid font's design cell. Its outlines are pixel
   squares: straight segments whose every point, in each printable ASCII
   glyph, lies on a grid of units_per_EM / H font units, as does its advance.
   The font's own rounding is allowed, a sixteenth of a pixel: Spleen 6x12
   keeps a pixel of 85.33 units in whole units (off by up to 0.67), and
   Spleen 12x24 one of 42.625 (off by up to 1.5). The smallest such H up to
   64 is the design height, and the advance in those pixels the width.
   Returns 0, with no grid, for any other font. */
static double grid_pitch(const FT_Face face, int height)
{
    return (double)face->units_per_EM / height;
}

static int grid_holds(FT_Pos value, double pitch)
{
    return fabs(value - floor(value / pitch + 0.5) * pitch) <= pitch / 16;
}

static int face_pixel_grid(FT_Face face, BlitFontGrid *grid)
{
    FT_Fixed advance;
    FT_UInt zero = FT_Get_Char_Index(face, '0');
    int height;
    uint32_t c;
    if (!zero || FT_Get_Advance(face, zero, FT_LOAD_NO_SCALE, &advance) || advance <= 0)
        return 0;
    for (height = 1; height <= 64; ++height) {
        double pitch = grid_pitch(face, height);
        int on_grid = grid_holds(advance, pitch);
        for (c = 0x21; on_grid && c < 0x7f; ++c) {
            FT_UInt index = FT_Get_Char_Index(face, c);
            FT_Outline *outline;
            int i;
            if (!index) continue;
            if (FT_Load_Glyph(face, index, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING) ||
                face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return 0;
            outline = &face->glyph->outline;
            for (i = 0; on_grid && i < outline->n_points; ++i)
                on_grid = FT_CURVE_TAG(outline->tags[i]) == FT_CURVE_TAG_ON &&
                    grid_holds(outline->points[i].x, pitch) &&
                    grid_holds(outline->points[i].y, pitch);
            /* A curve fails at every height. */
            for (i = 0; i < outline->n_points; ++i)
                if (FT_CURVE_TAG(outline->tags[i]) != FT_CURVE_TAG_ON) return 0;
        }
        if (on_grid) {
            grid->height = height;
            grid->width = (int)floor(advance / pitch + 0.5);
            return grid->width > 0;
        }
    }
    return 0;
}

/* ADR 0195: what makes a file a Blit text font -- regular, scalable,
   fixed-width, with a Unicode charmap -- answered with FreeType for the font
   list (blit_font_set_outline_inspector). ADR 0227: a master must also be
   on a pixel grid, whose design cell this reads. */
int blit_raster_inspect_outline(const char *path, char *family, size_t family_size,
                                BlitFontGrid *grid, char *reason, size_t reason_size)
{
    static FT_Library library;
    FT_Face face;
    int usable = 0;
    if (!library && FT_Init_FreeType(&library)) {
        snprintf(reason, reason_size, "font engine unavailable");
        return 0;
    }
    if (FT_New_Face(library, path, 0, &face)) {
        snprintf(reason, reason_size, "not a readable font");
        return 0;
    }
    if (!FT_IS_SCALABLE(face)) snprintf(reason, reason_size, "not scalable");
    else if (!FT_IS_FIXED_WIDTH(face)) snprintf(reason, reason_size, "not monospaced");
    else if (face->style_flags & (FT_STYLE_FLAG_BOLD | FT_STYLE_FLAG_ITALIC))
        snprintf(reason, reason_size, "not a regular style");
    else if (FT_Select_Charmap(face, FT_ENCODING_UNICODE))
        snprintf(reason, reason_size, "no Unicode character map");
    else if (!face->family_name || !*face->family_name)
        snprintf(reason, reason_size, "no family name");
    else if (grid && !face_pixel_grid(face, grid))
        snprintf(reason, reason_size, "a master not on a pixel grid");
    else {
        snprintf(family, family_size, "%s", face->family_name);
        usable = 1;
    }
    FT_Done_Face(face);
    return usable;
}

BlitRaster *blit_raster_open(const BlitFont *fallback,
                            const char *outline_path, const char *colour_path,
                            int width, int height)
{
    BlitRaster *raster;
    if (!fallback || !fallback->data || width < 1 || width > 64 ||
        height < 8 || height > 64) return NULL;
    raster = calloc(1, sizeof(*raster));
    if (!raster) return NULL;
    /* Shallow immutable PSF view survives a transactional BlitFont move.
       Its backing allocations remain owned by the attached BlitFont. */
    raster->fallback = *fallback;
    raster->width = width;
    raster->height = height;
    raster->baseline = height;
    if (!outline_path && !colour_path) return raster;
    if (FT_Init_FreeType(&raster->library)) goto fail;
    if (outline_path) {
        BlitFontMaster masters[BLIT_FONT_MAX_MASTERS];
        const char *face_path = outline_path;
        int em, count;
        /* ADR 0227: a font of masters opens the one its rule picks for this
           cell height, here, where every text font is opened at a size. Its
           masters are read with this engine, the font list's own. */
        blit_font_set_outline_inspector(blit_raster_inspect_outline);
        count = blit_font_masters(outline_path, masters, BLIT_FONT_MAX_MASTERS);
        if (count) {
            const BlitFontMaster *master = &masters[blit_font_master_choose(masters, count, height)];
            face_path = master->path;
            raster->master = master->grid;
            raster->master_scale = height % master->grid.height ? 0 : height / master->grid.height;
        }
        if (FT_New_Face(raster->library, face_path, 0, &raster->outline) ||
            !FT_IS_SCALABLE(raster->outline) ||
            !FT_IS_FIXED_WIDTH(raster->outline) ||
            FT_Select_Charmap(raster->outline, FT_ENCODING_UNICODE)) goto fail;
        /* A master's em is its design cell: drawn at the cell height, its
           pixels are cell height / design height device pixels each, which
           is whole at a multiple. Its baseline is its ascender at that
           scale, on a whole pixel at a multiple. */
        if (count) {
            if (FT_Set_Pixel_Sizes(raster->outline, 0, height)) goto fail;
            raster->em = height;
            raster->baseline = (int)floor((double)raster->outline->ascender * height /
                                          raster->outline->units_per_EM + 0.5);
        }
        /* API height means exact terminal cell height, not em size. Fit both
           ascent/descent and advance; do not stretch an already made bitmap.
           The advance is the font's cell, that of its '0' (ADR 0195): a
           font's widest glyph (Iosevka has a few) is not its cell, and
           fitting that shrank all its text. An overhanging glyph is fitted
           on its own when drawn. */
        FT_UInt cell_glyph = FT_Get_Char_Index(raster->outline, '0');
        for (em = height; !count && em >= 1; --em) {
            int ascent, descent, advance;
            FT_Fixed cell_advance;
            if (FT_Set_Pixel_Sizes(raster->outline, 0, em)) goto fail;
            ascent = ceil_26_6(raster->outline->size->metrics.ascender);
            descent = ceil_26_6(-raster->outline->size->metrics.descender);
            advance = cell_glyph && !FT_Get_Advance(raster->outline, cell_glyph, FT_LOAD_DEFAULT, &cell_advance) ?
                (int)((cell_advance + 65535) / 65536) : ceil_26_6(raster->outline->size->metrics.max_advance);
            if (ascent + descent <= height && advance <= width) {
                raster->em = em;
                raster->baseline = (height - ascent - descent) / 2 + ascent;
                break;
            }
        }
        if (!raster->em) goto fail;
    }
    if (colour_path) {
        char sibling[1024];
        const char *slash = strrchr(colour_path, '/');
        int columns;
        if (snprintf(sibling, sizeof(sibling), "%.*s" BLIT_FACE_TEXT_EMOJI,
                slash ? (int)(slash - colour_path + 1) : 0, colour_path) >= (int)sizeof(sibling)) goto fail;
        if (FT_New_Face(raster->library, sibling, 0, &raster->text_emoji) ||
            !FT_IS_SCALABLE(raster->text_emoji) || FT_HAS_COLOR(raster->text_emoji) ||
            FT_Select_Charmap(raster->text_emoji, FT_ENCODING_UNICODE)) goto fail;
        for (columns = 1; columns <= 2; ++columns) {
            int em;
            for (em = height; em >= 1; --em) {
                int ascent, descent, advance;
                if (FT_Set_Pixel_Sizes(raster->text_emoji, 0, em)) goto fail;
                ascent = ceil_26_6(raster->text_emoji->size->metrics.ascender);
                descent = ceil_26_6(-raster->text_emoji->size->metrics.descender);
                advance = ceil_26_6(raster->text_emoji->size->metrics.max_advance);
                if (ascent + descent <= height && advance <= width * columns) {
                    raster->text_em[columns - 1] = em;
                    break;
                }
            }
            if (!raster->text_em[columns - 1]) goto fail;
        }
        if (!hb_version_atleast(HB_VERSION_MAJOR, HB_VERSION_MINOR, HB_VERSION_MICRO)) goto fail;
        if (FT_New_Face(raster->library, colour_path, 0, &raster->colour) ||
            !FT_HAS_COLOR(raster->colour) || raster->colour->num_fixed_sizes < 1 ||
            FT_Select_Charmap(raster->colour, FT_ENCODING_UNICODE) ||
            FT_Select_Size(raster->colour, 0)) goto fail;
        raster->colour_font = hb_ft_font_create_referenced(raster->colour);
        raster->shape_buffer = hb_buffer_create();
        if (raster->colour_font == hb_font_get_empty() ||
            !hb_buffer_pre_allocate(raster->shape_buffer, BLIT_CLUSTER_MAX_SCALARS)) goto fail;
        hb_ft_font_set_load_flags(raster->colour_font, FT_LOAD_COLOR);
    }
    if (raster->outline && colour_path) open_stack(raster, colour_path);
    return raster;
fail:
    blit_raster_close(raster);
    return NULL;
}

/* ADR 0199: a pixel font's raster. It declines every glyph the font has,
   so those keep the font's own drawing path, and draws the rest from the
   glyph stack, fitted to the font's own H. */
BlitRaster *blit_raster_open_pixel(const BlitFont *font, const char *colour_path,
                                   int width, int height)
{
    BlitRaster *raster = blit_raster_open(font, NULL, colour_path, width, height);
    if (!raster) return NULL;
    raster->pixel = 1;
    pixel_metrics(raster);
    open_stack(raster, colour_path);
    return raster;
}

/* ADR 0241: attach the face Arabic words are shaped in: once, before any
   lookup; a failure leaves the raster as it was. A proportional face: no
   fixed-width check. */
int blit_raster_set_arabic_words(BlitRaster *raster, const char *path)
{
    FT_Face face = NULL;
    hb_font_t *font = NULL;
    hb_buffer_t *buffer = NULL;
    FT_UInt alef;
    if (!raster || !path || strlen(path) >= sizeof(raster->words_path) ||
        !raster->library || raster->renders || raster->words)
        return 0;
    if (FT_New_Face(raster->library, path, 0, &face) || !FT_IS_SCALABLE(face) ||
        FT_Select_Charmap(face, FT_ENCODING_UNICODE)) goto fail;
    alef = FT_Get_Char_Index(face, 0x0627);
    if (!alef || FT_Load_Glyph(face, alef, FT_LOAD_NO_SCALE) ||
        face->glyph->metrics.horiBearingY <= 0) goto fail;
    raster->words_alef_top = (double)face->glyph->metrics.horiBearingY;
    font = hb_ft_font_create_referenced(face);
    buffer = hb_buffer_create();
    if (font == hb_font_get_empty() ||
        !hb_buffer_pre_allocate(buffer, BLIT_WORD_MAX_TEXT)) goto fail;
    hb_ft_font_set_load_flags(font, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP);
    raster->word_cache = calloc(WORD_SETS * WORD_WAYS, sizeof(*raster->word_cache));
    if (!raster->word_cache) goto fail;
    raster->words = face;
    raster->words_font = font;
    raster->words_buffer = buffer;
    strcpy(raster->words_path, path);
    return 1;
fail:
    if (buffer) hb_buffer_destroy(buffer);
    if (font) hb_font_destroy(font);
    if (face) FT_Done_Face(face);
    raster->words_alef_top = 0;
    return 0;
}

const char *blit_raster_arabic_words_path(const BlitRaster *raster)
{ return raster && raster->words ? raster->words_path : NULL; }
const char *blit_raster_arabic_words_family(const BlitRaster *raster)
{ return raster && raster->words ? raster->words->family_name : NULL; }

static int floor_26_6(long v) { return v >= 0 ? (int)(v / 64) : -(int)((-v + 63) / 64); }
static unsigned char word_over(unsigned char under, unsigned in)
{ return (unsigned char)(in + (under * (255 - in) + 127) / 255); }

/* Shape the word's text at `size` px: its glyphs, advance and ink box in
   26.6 (x from the pen's start, y up). 0 on failure; *missing when the
   face lacks a scalar. */
static int word_shape(BlitRaster *raster, const uint32_t *text, int length, int rtl, double size,
                      long *advance, long box[4], int *missing)
{
    hb_glyph_info_t *info;
    hb_glyph_position_t *pos;
    unsigned count, i;
    long pen = 0;
    if (FT_Set_Char_Size(raster->words, 0, (FT_F26Dot6)(size * 64 + 0.5), 72, 72)) return 0;
    hb_ft_font_changed(raster->words_font);
    hb_buffer_clear_contents(raster->words_buffer);
    hb_buffer_add_utf32(raster->words_buffer, text, length, 0, length);
    hb_buffer_set_direction(raster->words_buffer, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_set_script(raster->words_buffer, HB_SCRIPT_ARABIC);
    hb_buffer_set_language(raster->words_buffer, hb_language_from_string("ar", -1));
    hb_shape(raster->words_font, raster->words_buffer, NULL, 0);
    if (!hb_buffer_allocation_successful(raster->words_buffer)) return 0;
    info = hb_buffer_get_glyph_infos(raster->words_buffer, &count);
    pos = hb_buffer_get_glyph_positions(raster->words_buffer, NULL);
    *missing = 0;
    box[0] = box[1] = 1L << 40; box[2] = box[3] = -(1L << 40);
    for (i = 0; i < count; ++i) {
        hb_glyph_extents_t e;
        if (!info[i].codepoint) *missing = 1;
        if (hb_font_get_glyph_extents(raster->words_font, info[i].codepoint, &e) && e.width && e.height) {
            long gx = pen + pos[i].x_offset + e.x_bearing, gy = pos[i].y_offset + e.y_bearing;
            if (gx < box[0]) box[0] = gx;
            if (gx + e.width > box[2]) box[2] = gx + e.width;
            if (gy > box[3]) box[3] = gy;
            if (gy + e.height < box[1]) box[1] = gy + e.height;
        }
        pen += pos[i].x_advance;
    }
    if (box[2] < box[0]) box[0] = box[1] = box[2] = box[3] = 0;
    *advance = pen;
    return 1;
}

/* Draw `word` into `out`: shaped in the word face with the alef's top at
   the text font's cap height, on the text baseline; shrunk as a whole
   only if its advance or its ink is wider than its cells; its advance
   centred, then moved just enough to keep its ink inside. The canvas is
   its cells wide and three rows high (a row of overhang above and below),
   cropped to its ink; ink beyond that is counted, never drawn elsewhere. */
static int word_draw(BlitRaster *raster, const BlitCellWord *word, struct RasterWord *out)
{
    uint32_t text[BLIT_WORD_MAX_TEXT];
    int at[BLIT_WORD_MAX_TEXT];
    int length = blit_cell_word_text(word, text, at, BLIT_WORD_MAX_TEXT);
    int rtl = word->kind != BLIT_WORD_DIGITS, pass, missing = 0, i, x, y;
    int W = word->count * raster->width, H = 3 * raster->height, first = H, last = -1;
    long room = (long)W * 64, advance = 0, box[4], origin, pen = 0;
    double size;
    unsigned char *canvas;
    hb_glyph_info_t *info;
    hb_glyph_position_t *pos;
    unsigned count;
    if (length <= 0 || raster->words_alef_top <= 0) return 0;
    size = (double)raster->cap * raster->words->units_per_EM / raster->words_alef_top;
    for (pass = 0; pass < 8; ++pass) {
        long need;
        if (!word_shape(raster, text, length, rtl, size, &advance, box, &missing)) return 0;
        if (missing) { out->missing = 1; return 1; }
        need = advance > box[2] - box[0] ? advance : box[2] - box[0];
        if (need <= room) break;
        size *= (double)room / need * 0.999;
    }
    origin = (room - advance) / 2;
    if (origin + box[0] < 0) origin = -box[0];
    if (origin + box[2] > room) origin = room - box[2];
    canvas = calloc((size_t)W * H, 1);
    if (!canvas) return 0;
    info = hb_buffer_get_glyph_infos(raster->words_buffer, &count);
    pos = hb_buffer_get_glyph_positions(raster->words_buffer, NULL);
    for (i = 0; i < (int)count; ++i) {
        long px = origin + pen + pos[i].x_offset, py = pos[i].y_offset;
        int left = floor_26_6(px), top = floor_26_6(py), bx, by;
        FT_Vector delta;
        FT_Bitmap *bitmap;
        delta.x = px - left * 64L; delta.y = py - top * 64L;
        FT_Set_Transform(raster->words, NULL, &delta);
        if (FT_Load_Glyph(raster->words, info[i].codepoint,
                          FT_LOAD_RENDER | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) {
            FT_Set_Transform(raster->words, NULL, NULL);
            free(canvas);
            return 0;
        }
        FT_Set_Transform(raster->words, NULL, NULL);
        bitmap = &raster->words->glyph->bitmap;
        if (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY || bitmap->pitch < 0) { free(canvas); return 0; }
        bx = left + raster->words->glyph->bitmap_left;
        by = raster->height + raster->baseline - top - raster->words->glyph->bitmap_top;
        for (y = 0; y < (int)bitmap->rows; ++y)
            for (x = 0; x < (int)bitmap->width; ++x) {
                unsigned in = bitmap->buffer[y * bitmap->pitch + x];
                int cx = bx + x, cy = by + y;
                if (!in) continue;
                if (cx < 0 || cx >= W || cy < 0 || cy >= H) { raster->word_dropped += in; continue; }
                canvas[cy * W + cx] = word_over(canvas[cy * W + cx], in);
            }
        pen += pos[i].x_advance;
    }
    for (y = 0; y < H; ++y)
        for (x = 0; x < W; ++x)
            if (canvas[y * W + x]) { if (y < first) first = y; last = y; break; }
    if (last < 0) { first = raster->height; last = raster->height - 1; }
    out->width = W;
    out->top = first - raster->height;
    out->height = last - first + 1;
    out->pixels[0] = malloc((size_t)W * (out->height > 0 ? out->height : 1));
    if (!out->pixels[0]) { free(canvas); return 0; }
    if (out->height > 0) memcpy(out->pixels[0], canvas + (size_t)first * W, (size_t)W * out->height);
    free(canvas);
    return 1;
}

/* Bold, on the whole word: the renderer's one-pixel overstrike (ADR 0240),
   so a slice's first column takes the previous cell's ink, and nothing
   passes the word's last column. */
static unsigned char *word_bold(const struct RasterWord *w)
{
    unsigned char *bold = malloc((size_t)w->width * (w->height > 0 ? w->height : 1));
    int x, y;
    if (!bold) return NULL;
    for (y = 0; y < w->height; ++y)
        for (x = 0; x < w->width; ++x) {
            unsigned char c = w->pixels[0][y * w->width + x];
            if (x > 0) c = word_over(c, w->pixels[0][y * w->width + x - 1]);
            bold[y * w->width + x] = c;
        }
    return bold;
}

static size_t word_size(const struct RasterWord *w)
{
    size_t one = (size_t)w->width * (w->height > 0 ? w->height : 1);
    return (w->pixels[0] ? one : 0) + (w->pixels[1] ? one : 0) + sizeof(BlitCellWord);
}

static void word_free(BlitRaster *raster, struct RasterWord *w)
{
    if (!w->valid) return;
    raster->word_bytes -= word_size(w);
    free(w->key); free(w->pixels[0]); free(w->pixels[1]);
    memset(w, 0, sizeof(*w));
}

/* The cached word, drawn on a miss; NULL on failure. */
static struct RasterWord *word_find(BlitRaster *raster, const BlitCellWord *word)
{
    unsigned set = blit_cell_word_hash(word) % WORD_SETS, way, chosen = 0, other;
    struct RasterWord *ways = &raster->word_cache[set * WORD_WAYS], made, *entry;
    for (way = 0; way < WORD_WAYS; ++way)
        if (ways[way].valid && blit_cell_word_equal(ways[way].key, word)) {
            unsigned previous = ways[way].age;
            for (other = 0; other < WORD_WAYS; ++other)
                if (ways[other].valid && ways[other].age < previous) ++ways[other].age;
            ways[way].age = 0;
            ++raster->word_hits;
            return &ways[way];
        }
    ++raster->word_misses;
    memset(&made, 0, sizeof(made));
    if (!word_draw(raster, word, &made)) return NULL;
    made.key = malloc(sizeof(BlitCellWord));
    if (!made.key) { free(made.pixels[0]); return NULL; }
    *made.key = *word;
    made.valid = 1;
    made.serial = ++raster->word_serial;
    for (way = 0; way < WORD_WAYS; ++way) {
        if (!ways[way].valid) { chosen = way; break; }
        if (ways[way].age > ways[chosen].age) chosen = way;
    }
    entry = &ways[chosen];
    word_free(raster, entry);
    /* Past the byte budget, reclaim round-robin across sets, never the
       slot being filled. */
    while (raster->word_bytes + word_size(&made) > WORD_MAX_BYTES) {
        struct RasterWord *victim = &raster->word_cache[raster->word_reclaim];
        raster->word_reclaim = (raster->word_reclaim + 1) % (WORD_SETS * WORD_WAYS);
        if (victim != entry) word_free(raster, victim);
    }
    for (way = 0; way < WORD_WAYS; ++way)
        if (way != chosen && ways[way].valid) ++ways[way].age;
    *entry = made;
    raster->word_bytes += word_size(entry);
    return entry;
}

int blit_raster_get_word(BlitRaster *raster, const BlitCellWord *word, int index, int bold,
                         BlitRasterGlyph *glyph, unsigned long long *serial)
{
    struct RasterWord *w;
    if (!raster || !raster->words || !raster->word_cache || !word || !glyph ||
        word->count < 1 || word->count > BLIT_WORD_MAX_CELLS || word->kind == BLIT_WORD_NONE ||
        index < -1 || index >= word->count) return 0;
    w = word_find(raster, word);
    if (!w || w->missing) return 0;
    if (bold && !w->pixels[1]) {
        size_t before = word_size(w);
        if (!(w->pixels[1] = word_bold(w))) return 0;
        raster->word_bytes += word_size(w) - before;
    }
    memset(glyph, 0, sizeof(*glyph));
    glyph->pixels = w->height > 0 ? w->pixels[bold ? 1 : 0] + (index > 0 ? index * raster->width : 0) : NULL;
    glyph->width = index < 0 ? w->width : raster->width;
    glyph->height = w->height > 0 ? w->height : 0;
    glyph->stride = w->width;
    glyph->ink_offset_x = 0;
    glyph->ink_offset_y = w->top;
    glyph->baseline = raster->baseline - w->top;
    glyph->format = BLIT_RASTER_COVERAGE;
    if (serial) *serial = w->serial * 2 + (bold ? 1 : 0);
    return 1;
}

void blit_raster_word_counts(const BlitRaster *raster, unsigned long long *hits,
                             unsigned long long *misses, size_t *bytes,
                             unsigned long long *dropped)
{
    if (hits) *hits = raster ? raster->word_hits : 0;
    if (misses) *misses = raster ? raster->word_misses : 0;
    if (bytes) *bytes = raster ? raster->word_bytes : 0;
    if (dropped) *dropped = raster ? raster->word_dropped : 0;
}

static int protected_geometry(uint32_t scalar)
{
    /* Keep exact terminal geometry; outline fonts often leave seams here. */
    return (scalar >= 0x2500 && scalar <= 0x259f) ||
        (scalar >= 0xe0b0 && scalar <= 0xe0b3) ||
        (scalar >= 0x2800 && scalar <= 0x28ff);
}

/* ADR 0191: Block Elements (U+2580-259F) are cell geometry too -- halves,
   eighths, quadrants and shades, with every edge on a whole pixel so
   neighbouring cells meet without a seam (Claude Code's logo is ▐▛███▜▌).
   The PSF fallback they used to come from lacks the quadrants, which then
   drew as '?'. Returns 0 for a codepoint outside the block. */
static int draw_block_element(uint32_t scalar, RasterEntry *entry)
{
    /* Quadrant masks: bit 0 upper left, 1 upper right, 2 lower left,
       3 lower right; for U+2596-259F. */
    static const unsigned char quadrants[10] = { 4, 8, 1, 13, 9, 7, 11, 2, 6, 14 };
    int x, y, w = entry->glyph.width, h = entry->glyph.height;
    int x0 = 0, x1 = w, y0 = 0, y1 = h, mask = 0, shade = 255;
    /* One split per axis, shared by the halves, the eighths and the
       quadrants: the left and upper halves take the larger half of an odd
       cell, as the bitmap path always drew them. */
    int hx = (w + 1) / 2, hy = (h + 1) / 2;
    if (scalar == 0x2580) y1 = hy;
    else if (scalar >= 0x2581 && scalar <= 0x2588)
        y0 = h - (int)(((long)h * (long)(scalar - 0x2580)) / 8);
    else if (scalar >= 0x2589 && scalar <= 0x258f)
        x1 = (int)(((long)w * (long)(0x2590 - scalar) + 4) / 8);
    else if (scalar == 0x2590) x0 = hx;
    else if (scalar >= 0x2591 && scalar <= 0x2593) shade = (int)(scalar - 0x2590) * 64;
    else if (scalar == 0x2594) y1 = (h + 4) / 8;
    else if (scalar == 0x2595) x0 = w - (w + 4) / 8;
    else if (scalar >= 0x2596 && scalar <= 0x259f) mask = quadrants[scalar - 0x2596];
    else return 0;
    if (y1 < 1) y1 = 1;
    if (x1 < 1) x1 = 1;
    for (y = 0; y < h; ++y) for (x = 0; x < w; ++x) {
        int on;
        if (mask) {
            int bit = (y >= hy ? 2 : 0) + (x >= hx ? 1 : 0);
            on = (mask >> bit) & 1;
        } else {
            on = x >= x0 && x < x1 && y >= y0 && y < y1;
        }
        entry->pixels[y * entry->glyph.stride + x] = on ? (unsigned char)shade : 0;
    }
    return 1;
}

/* ADR 0195: Box Drawing (U+2500-257F) is cell geometry, as kitty, WezTerm
   and Alacritty draw it. A font's lines rarely reach the cell's edges at a
   fitted size, so frames showed gaps; this range already came from the
   16 px PSF fallback, scaled. Each codepoint is its arms -- up, right,
   down, left, each light, heavy or double -- plus a dash count, or an arc
   or a diagonal. The table is derived from the Unicode character names
   (BOX DRAWINGS DOWN LIGHT AND RIGHT HEAVY and so on), not drawn by hand.
   Arms meet on whole pixels at the cell's centre and reach its edges, so
   neighbouring cells join; double lines meet with inner and outer corners;
   arcs and diagonals are anti-aliased by 4x4 samples. */
typedef struct {
    unsigned char arms;   /* 2 bits each: up, right<<2, down<<4, left<<6 */
    unsigned char dashes; /* 0, or 2, 3 or 4 dashes along the line */
    unsigned char kind;   /* 0 lines, 1 arc, 2 diagonal */
    unsigned char diagonal; /* 1 upper right to lower left, 2 upper left to lower right, 3 both */
} BoxSpec;

static const BoxSpec box_specs[128] = {
    /* 2500 light horizontal */ {0x44, 0, 0, 0},
    /* 2501 heavy horizontal */ {0x88, 0, 0, 0},
    /* 2502 light vertical */ {0x11, 0, 0, 0},
    /* 2503 heavy vertical */ {0x22, 0, 0, 0},
    /* 2504 light triple dash horizontal */ {0x44, 3, 0, 0},
    /* 2505 heavy triple dash horizontal */ {0x88, 3, 0, 0},
    /* 2506 light triple dash vertical */ {0x11, 3, 0, 0},
    /* 2507 heavy triple dash vertical */ {0x22, 3, 0, 0},
    /* 2508 light quadruple dash horizontal */ {0x44, 4, 0, 0},
    /* 2509 heavy quadruple dash horizontal */ {0x88, 4, 0, 0},
    /* 250A light quadruple dash vertical */ {0x11, 4, 0, 0},
    /* 250B heavy quadruple dash vertical */ {0x22, 4, 0, 0},
    /* 250C light down and right */ {0x14, 0, 0, 0},
    /* 250D down light and right heavy */ {0x18, 0, 0, 0},
    /* 250E down heavy and right light */ {0x24, 0, 0, 0},
    /* 250F heavy down and right */ {0x28, 0, 0, 0},
    /* 2510 light down and left */ {0x50, 0, 0, 0},
    /* 2511 down light and left heavy */ {0x90, 0, 0, 0},
    /* 2512 down heavy and left light */ {0x60, 0, 0, 0},
    /* 2513 heavy down and left */ {0xa0, 0, 0, 0},
    /* 2514 light up and right */ {0x05, 0, 0, 0},
    /* 2515 up light and right heavy */ {0x09, 0, 0, 0},
    /* 2516 up heavy and right light */ {0x06, 0, 0, 0},
    /* 2517 heavy up and right */ {0x0a, 0, 0, 0},
    /* 2518 light up and left */ {0x41, 0, 0, 0},
    /* 2519 up light and left heavy */ {0x81, 0, 0, 0},
    /* 251A up heavy and left light */ {0x42, 0, 0, 0},
    /* 251B heavy up and left */ {0x82, 0, 0, 0},
    /* 251C light vertical and right */ {0x15, 0, 0, 0},
    /* 251D vertical light and right heavy */ {0x19, 0, 0, 0},
    /* 251E up heavy and right down light */ {0x16, 0, 0, 0},
    /* 251F down heavy and right up light */ {0x25, 0, 0, 0},
    /* 2520 vertical heavy and right light */ {0x26, 0, 0, 0},
    /* 2521 down light and right up heavy */ {0x1a, 0, 0, 0},
    /* 2522 up light and right down heavy */ {0x29, 0, 0, 0},
    /* 2523 heavy vertical and right */ {0x2a, 0, 0, 0},
    /* 2524 light vertical and left */ {0x51, 0, 0, 0},
    /* 2525 vertical light and left heavy */ {0x91, 0, 0, 0},
    /* 2526 up heavy and left down light */ {0x52, 0, 0, 0},
    /* 2527 down heavy and left up light */ {0x61, 0, 0, 0},
    /* 2528 vertical heavy and left light */ {0x62, 0, 0, 0},
    /* 2529 down light and left up heavy */ {0x92, 0, 0, 0},
    /* 252A up light and left down heavy */ {0xa1, 0, 0, 0},
    /* 252B heavy vertical and left */ {0xa2, 0, 0, 0},
    /* 252C light down and horizontal */ {0x54, 0, 0, 0},
    /* 252D left heavy and right down light */ {0x94, 0, 0, 0},
    /* 252E right heavy and left down light */ {0x58, 0, 0, 0},
    /* 252F down light and horizontal heavy */ {0x98, 0, 0, 0},
    /* 2530 down heavy and horizontal light */ {0x64, 0, 0, 0},
    /* 2531 right light and left down heavy */ {0xa4, 0, 0, 0},
    /* 2532 left light and right down heavy */ {0x68, 0, 0, 0},
    /* 2533 heavy down and horizontal */ {0xa8, 0, 0, 0},
    /* 2534 light up and horizontal */ {0x45, 0, 0, 0},
    /* 2535 left heavy and right up light */ {0x85, 0, 0, 0},
    /* 2536 right heavy and left up light */ {0x49, 0, 0, 0},
    /* 2537 up light and horizontal heavy */ {0x89, 0, 0, 0},
    /* 2538 up heavy and horizontal light */ {0x46, 0, 0, 0},
    /* 2539 right light and left up heavy */ {0x86, 0, 0, 0},
    /* 253A left light and right up heavy */ {0x4a, 0, 0, 0},
    /* 253B heavy up and horizontal */ {0x8a, 0, 0, 0},
    /* 253C light vertical and horizontal */ {0x55, 0, 0, 0},
    /* 253D left heavy and right vertical light */ {0x95, 0, 0, 0},
    /* 253E right heavy and left vertical light */ {0x59, 0, 0, 0},
    /* 253F vertical light and horizontal heavy */ {0x99, 0, 0, 0},
    /* 2540 up heavy and down horizontal light */ {0x56, 0, 0, 0},
    /* 2541 down heavy and up horizontal light */ {0x65, 0, 0, 0},
    /* 2542 vertical heavy and horizontal light */ {0x66, 0, 0, 0},
    /* 2543 left up heavy and right down light */ {0x96, 0, 0, 0},
    /* 2544 right up heavy and left down light */ {0x5a, 0, 0, 0},
    /* 2545 left down heavy and right up light */ {0xa5, 0, 0, 0},
    /* 2546 right down heavy and left up light */ {0x69, 0, 0, 0},
    /* 2547 down light and up horizontal heavy */ {0x9a, 0, 0, 0},
    /* 2548 up light and down horizontal heavy */ {0xa9, 0, 0, 0},
    /* 2549 right light and left vertical heavy */ {0xa6, 0, 0, 0},
    /* 254A left light and right vertical heavy */ {0x6a, 0, 0, 0},
    /* 254B heavy vertical and horizontal */ {0xaa, 0, 0, 0},
    /* 254C light double dash horizontal */ {0x44, 2, 0, 0},
    /* 254D heavy double dash horizontal */ {0x88, 2, 0, 0},
    /* 254E light double dash vertical */ {0x11, 2, 0, 0},
    /* 254F heavy double dash vertical */ {0x22, 2, 0, 0},
    /* 2550 double horizontal */ {0xcc, 0, 0, 0},
    /* 2551 double vertical */ {0x33, 0, 0, 0},
    /* 2552 down single and right double */ {0x1c, 0, 0, 0},
    /* 2553 down double and right single */ {0x34, 0, 0, 0},
    /* 2554 double down and right */ {0x3c, 0, 0, 0},
    /* 2555 down single and left double */ {0xd0, 0, 0, 0},
    /* 2556 down double and left single */ {0x70, 0, 0, 0},
    /* 2557 double down and left */ {0xf0, 0, 0, 0},
    /* 2558 up single and right double */ {0x0d, 0, 0, 0},
    /* 2559 up double and right single */ {0x07, 0, 0, 0},
    /* 255A double up and right */ {0x0f, 0, 0, 0},
    /* 255B up single and left double */ {0xc1, 0, 0, 0},
    /* 255C up double and left single */ {0x43, 0, 0, 0},
    /* 255D double up and left */ {0xc3, 0, 0, 0},
    /* 255E vertical single and right double */ {0x1d, 0, 0, 0},
    /* 255F vertical double and right single */ {0x37, 0, 0, 0},
    /* 2560 double vertical and right */ {0x3f, 0, 0, 0},
    /* 2561 vertical single and left double */ {0xd1, 0, 0, 0},
    /* 2562 vertical double and left single */ {0x73, 0, 0, 0},
    /* 2563 double vertical and left */ {0xf3, 0, 0, 0},
    /* 2564 down single and horizontal double */ {0xdc, 0, 0, 0},
    /* 2565 down double and horizontal single */ {0x74, 0, 0, 0},
    /* 2566 double down and horizontal */ {0xfc, 0, 0, 0},
    /* 2567 up single and horizontal double */ {0xcd, 0, 0, 0},
    /* 2568 up double and horizontal single */ {0x47, 0, 0, 0},
    /* 2569 double up and horizontal */ {0xcf, 0, 0, 0},
    /* 256A vertical single and horizontal double */ {0xdd, 0, 0, 0},
    /* 256B vertical double and horizontal single */ {0x77, 0, 0, 0},
    /* 256C double vertical and horizontal */ {0xff, 0, 0, 0},
    /* 256D light arc down and right */ {0x14, 0, 1, 0},
    /* 256E light arc down and left */ {0x50, 0, 1, 0},
    /* 256F light arc up and left */ {0x41, 0, 1, 0},
    /* 2570 light arc up and right */ {0x05, 0, 1, 0},
    /* 2571 light diagonal upper right to lower left */ {0x00, 0, 2, 1},
    /* 2572 light diagonal upper left to lower right */ {0x00, 0, 2, 2},
    /* 2573 light diagonal cross */ {0x00, 0, 2, 3},
    /* 2574 light left */ {0x40, 0, 0, 0},
    /* 2575 light up */ {0x01, 0, 0, 0},
    /* 2576 light right */ {0x04, 0, 0, 0},
    /* 2577 light down */ {0x10, 0, 0, 0},
    /* 2578 heavy left */ {0x80, 0, 0, 0},
    /* 2579 heavy up */ {0x02, 0, 0, 0},
    /* 257A heavy right */ {0x08, 0, 0, 0},
    /* 257B heavy down */ {0x20, 0, 0, 0},
    /* 257C light left and heavy right */ {0x48, 0, 0, 0},
    /* 257D light up and heavy down */ {0x21, 0, 0, 0},
    /* 257E heavy left and light right */ {0x84, 0, 0, 0},
    /* 257F heavy up and light down */ {0x12, 0, 0, 0},
};

enum { BOX_UP, BOX_RIGHT, BOX_DOWN, BOX_LEFT };

static void box_rect(RasterEntry *entry, int vertical, int a0, int a1,
                     int c0, int c1, int dashes, int length)
{
    int a, c, w = entry->glyph.width, h = entry->glyph.height;
    for (a = a0 < 0 ? 0 : a0; a < a1 && a < length; ++a) {
        if (dashes) {
            /* Dashes evenly along the whole cell, each a third gap; a part
               too short to hold both stays solid, so a tiny cell keeps ink. */
            int part = a * dashes / length;
            int p0 = part * length / dashes, p1 = (part + 1) * length / dashes;
            int gap = p1 - p0 < 2 ? 0 : (p1 - p0) / 3 > 0 ? (p1 - p0) / 3 : 1;
            if (a < p0 + gap / 2 || a >= p1 - (gap - gap / 2)) continue;
        }
        for (c = c0 < 0 ? 0 : c0; c < c1; ++c) {
            int x = vertical ? c : a, y = vertical ? a : c;
            if (x < w && y < h) entry->pixels[y * entry->glyph.stride + x] = 255;
        }
    }
}

/* One arm, along its axis from the centre to its edge. sign is +1 for the
   right and down arms, -1 for the left and up ones; lo and hi are the
   perpendicular arms on the low and high side of its cross axis. */
static void box_arm(RasterEntry *entry, int vertical, int sign, int weight,
                    int opposite, int lo, int hi, int light, int heavy,
                    int offset, int dashes)
{
    int length = vertical ? entry->glyph.height : entry->glyph.width;
    int cross = vertical ? entry->glyph.width : entry->glyph.height;
    int ca = length / 2, cc = cross / 2, k;
    int tlo = lo == 2 ? heavy : light, thi = hi == 2 ? heavy : light;
    if (!weight) return;
    if (weight == 3) {
        for (k = -1; k <= 1; k += 2) {
            int near = k < 0 ? lo : hi, far = k < 0 ? hi : lo;
            int tnear = k < 0 ? tlo : thi, tfar = k < 0 ? thi : tlo;
            int edge;
            /* Stop at the near perpendicular's line on this side; meet the
               opposite arm at the centre; round an outer corner past the
               far perpendicular; or start at the centre alone. */
            if (near) edge = sign > 0 ? (near == 3 ? ca + offset - light / 2 : ca - tnear / 2)
                                      : (near == 3 ? ca - offset - light / 2 + light : ca - tnear / 2 + tnear);
            else if (opposite) edge = ca;
            else if (far) edge = sign > 0 ? (far == 3 ? ca - offset - light / 2 : ca - tfar / 2)
                                          : (far == 3 ? ca + offset - light / 2 + light : ca - tfar / 2 + tfar);
            else edge = sign > 0 ? ca - light / 2 : ca - light / 2 + light;
            if (sign > 0) box_rect(entry, vertical, edge, length,
                                   cc + k * offset - light / 2, cc + k * offset - light / 2 + light, dashes, length);
            else box_rect(entry, vertical, 0, edge,
                          cc + k * offset - light / 2, cc + k * offset - light / 2 + light, dashes, length);
        }
    } else {
        int t = weight == 2 ? heavy : light;
        int double_perp = lo == 3 || hi == 3;
        int tp = (lo ? tlo : 0) > (hi ? thi : 0) ? tlo : (hi ? thi : 0);
        int edge;
        if (double_perp)
            edge = opposite ? ca : (sign > 0 ? ca + offset - light / 2 : ca - offset - light / 2 + light);
        else if (lo || hi) edge = sign > 0 ? ca - tp / 2 : ca - tp / 2 + tp;
        else edge = opposite ? ca : (sign > 0 ? ca - t / 2 : ca - t / 2 + t);
        if (sign > 0) box_rect(entry, vertical, edge, length, cc - t / 2, cc - t / 2 + t, dashes, length);
        else box_rect(entry, vertical, 0, edge, cc - t / 2, cc - t / 2 + t, dashes, length);
    }
}

/* Distance in pixels from (x, y) to the segment (ax, ay)-(bx, by). */
static double box_segment_distance(double x, double y, double ax, double ay, double bx, double by)
{
    double dx = bx - ax, dy = by - ay, t = 0, length = dx * dx + dy * dy;
    if (length > 0) t = ((x - ax) * dx + (y - ay) * dy) / length;
    if (t < 0) t = 0; else if (t > 1) t = 1;
    dx = x - (ax + t * dx); dy = y - (ay + t * dy);
    return sqrt(dx * dx + dy * dy);
}

static void box_curve(const BoxSpec *spec, RasterEntry *entry, int light)
{
    int x, y, sx, sy, w = entry->glyph.width, h = entry->glyph.height;
    /* The straight lines' centres, so a curve meets them exactly. */
    double lx = w / 2 - light / 2 + light / 2.0, ly = h / 2 - light / 2 + light / 2.0;
    double half = light / 2.0, r = (w < h ? w : h) / 2.0;
    int right = (spec->arms >> 2) & 3, down = (spec->arms >> 4) & 3;
    double ux = right ? 1 : -1, uy = down ? 1 : -1;
    double ox = lx + ux * r, oy = ly + uy * r;
    if (spec->kind == 1) {
        /* The straight runs to the edges are whole pixels, as in every
           other line; only the quarter circle between them is sampled. */
        int ty = (int)(down ? floor(oy) : ceil(oy)), tx = (int)(right ? floor(ox) : ceil(ox));
        box_rect(entry, 1, down ? ty : 0, down ? h : ty, w / 2 - light / 2, w / 2 - light / 2 + light, 0, h);
        box_rect(entry, 0, right ? tx : 0, right ? w : tx, h / 2 - light / 2, h / 2 - light / 2 + light, 0, w);
    }
    for (y = 0; y < h; ++y) for (x = 0; x < w; ++x) {
        int covered = 0;
        unsigned char *out = entry->pixels + y * entry->glyph.stride + x;
        for (sy = 0; sy < 4; ++sy) for (sx = 0; sx < 4; ++sx) {
            double px = x + (sx + 0.5) / 4, py = y + (sy + 0.5) / 4, d = 1e9;
            if (spec->kind == 2) {
                double d1 = box_segment_distance(px, py, w, 0, 0, h);
                double d2 = box_segment_distance(px, py, 0, 0, w, h);
                d = spec->diagonal == 1 ? d1 : spec->diagonal == 2 ? d2 : (d1 < d2 ? d1 : d2);
                covered += d <= half + 0.25;
            } else if ((px - ox) * ux <= 0 && (py - oy) * uy <= 0) {
                d = fabs(sqrt((px - ox) * (px - ox) + (py - oy) * (py - oy)) - r);
                covered += d <= half;
            }
        }
        if (covered) {
            unsigned char value = (unsigned char)((covered * 255 + 8) / 16);
            if (value > *out) *out = value;
        }
    }
}

static void draw_box_drawing(uint32_t scalar, RasterEntry *entry)
{
    const BoxSpec *spec = &box_specs[scalar - 0x2500];
    int w = entry->glyph.width;
    /* Light lines a tenth of the cell's width, at least a pixel; heavy
       about twice that; double lines light, a light line apart. */
    int light = (w + 5) / 10 > 0 ? (w + 5) / 10 : 1;
    int heavy = light * 2 > light + 1 ? light * 2 : light + 1;
    int arm[4], i;
    for (i = 0; i < 4; ++i) arm[i] = (spec->arms >> (2 * i)) & 3;
    if (spec->kind) { box_curve(spec, entry, light); return; }
    box_arm(entry, 0, +1, arm[BOX_RIGHT], arm[BOX_LEFT], arm[BOX_UP], arm[BOX_DOWN], light, heavy, light, spec->dashes);
    box_arm(entry, 0, -1, arm[BOX_LEFT], arm[BOX_RIGHT], arm[BOX_UP], arm[BOX_DOWN], light, heavy, light, spec->dashes);
    box_arm(entry, 1, +1, arm[BOX_DOWN], arm[BOX_UP], arm[BOX_LEFT], arm[BOX_RIGHT], light, heavy, light, spec->dashes);
    box_arm(entry, 1, -1, arm[BOX_UP], arm[BOX_DOWN], arm[BOX_LEFT], arm[BOX_RIGHT], light, heavy, light, spec->dashes);
}

/* ADR 0191: Braille (U+2800-28FF) is cell geometry, as terminals draw it --
   a font's dots rarely land on the cell grid, and graphs then show gaps.
   2 columns x 4 rows: bits 0-2 are dots 1-3 down the left column, bits 3-5
   dots 4-6 down the right, bits 6 and 7 dots 7 and 8 at the bottom. Column
   centres at 1/4 and 3/4 of the width, rows at (2k + 1) / 8 of the height;
   round dots of radius 0.3 x the smaller dot spacing, so they never touch,
   anti-aliased by 8x8 samples in sixteenths as the bar corners are. */
static void draw_braille(uint32_t scalar, RasterEntry *entry)
{
    static const int column[8] = { 0, 0, 0, 1, 1, 1, 0, 1 };
    static const int row[8] = { 0, 1, 2, 0, 1, 2, 3, 3 };
    int x, y, sx, sy, dot, w = entry->glyph.width, h = entry->glyph.height;
    unsigned bits = scalar - 0x2800;
    double spacing = (double)w / 2.0 < (double)h / 4.0 ? (double)w / 2.0 : (double)h / 4.0;
    long r16 = (long)(16.0 * 0.3 * spacing + 0.5), cx[8], cy[8];
    if (r16 < 8) r16 = 8;
    for (dot = 0; dot < 8; ++dot) {
        cx[dot] = 16L * w * (2 * column[dot] + 1) / 4;
        cy[dot] = 16L * h * (2 * row[dot] + 1) / 8;
    }
    for (y = 0; y < h; ++y) for (x = 0; x < w; ++x) {
        int covered = 0;
        for (sy = 0; sy < 8; ++sy) for (sx = 0; sx < 8; ++sx) {
            long qx = 16L * x + 2 * sx + 1, qy = 16L * y + 2 * sy + 1;
            for (dot = 0; dot < 8; ++dot) {
                long dx = qx - cx[dot], dy = qy - cy[dot];
                if ((bits & (1U << dot)) && dx * dx + dy * dy <= r16 * r16) {
                    ++covered;
                    break;
                }
            }
        }
        entry->pixels[y * entry->glyph.stride + x] = (unsigned char)((covered * 255 + 32) / 64);
    }
}

/* Core Powerline separators are cell geometry, not cap-height icons.
   One coverage mask feeds the existing cache and all compositors. */
static void draw_powerline(uint32_t scalar, RasterEntry *entry)
{
    int x,y,sx,sy,w=entry->glyph.width,h=entry->glyph.height;
    int thin=scalar&1,mirror=scalar>=0xe0b2,stroke=(h+15)/16;
    for(y=0;y<h;++y) for(x=0;x<w;++x) {
        int covered=0,px=mirror?w-1-x:x;
        for(sy=0;sy<8;++sy) for(sx=0;sx<8;++sx) {
            int sample_y=16*y+2*sy+1;
            int distance=abs(2*sample_y-16*h);
            int inside=w*(16*h-distance)-(16*px+2*sx+1)*h;
            covered+=inside>=0&&(!thin||inside<stroke*16*h);
        }
        /* Fully cover the solid base: no background seam at its join. */
        entry->pixels[y*entry->glyph.stride+x]=!thin&&px==0?255:
            (unsigned char)((covered*255+32)/64);
    }
}

/* Blit originals that are cell geometry (blit#140), in the catalogue's
   cell_geometry section: a cell filled except a quarter-circle cut at its
   top-left (U+101007) or top-right (U+101008), radius the cell's shorter
   side. A title bar's ends in the bar's colour: rounded top corners only,
   the bottom square where it meets the window. Edge to edge at every size,
   so neighbouring bar cells join without a seam. */
#define BLIT_BAR_CORNER_LEFT 0x101007
#define BLIT_BAR_CORNER_RIGHT 0x101008

static int bar_corner(uint32_t scalar)
{
    return scalar == BLIT_BAR_CORNER_LEFT || scalar == BLIT_BAR_CORNER_RIGHT;
}

static void draw_bar_corner(uint32_t scalar, RasterEntry *entry)
{
    int x, y, sx, sy, w = entry->glyph.width, h = entry->glyph.height;
    int mirror = scalar == BLIT_BAR_CORNER_RIGHT;
    long r = w < h ? w : h;
    for (y = 0; y < h; ++y) for (x = 0; x < w; ++x) {
        int px = mirror ? w - 1 - x : x, covered = 0;
        /* 8x8 samples per pixel, in sixteenths: centre of the arc at (r, r). */
        for (sy = 0; sy < 8; ++sy) for (sx = 0; sx < 8; ++sx) {
            long qx = 16L * px + 2 * sx + 1, qy = 16L * y + 2 * sy + 1;
            long dx = 16 * r - qx, dy = 16 * r - qy;
            covered += !(qx < 16 * r && qy < 16 * r && dx * dx + dy * dy > 256 * r * r);
        }
        entry->pixels[y * entry->glyph.stride + x] = (unsigned char)((covered * 255 + 32) / 64);
    }
}

static int invisible_format(uint32_t scalar)
{
    return scalar == 0x200c || scalar == 0x200d ||
        (scalar >= 0xfe00 && scalar <= 0xfe0f) ||
        (scalar >= 0xe0100 && scalar <= 0xe01ef);
}

static unsigned char fallback_coverage(const BlitFont *font, size_t index, uint32_t scalar,
                          int x, int y, int width, int height, int native)
{
    int sx = x * font->width / width, sy = y * font->height / height;
    /* A shrinking point sample can skip all ink of a stroke/checkbox. Native
       profiles retain source-footprint coverage rather than dropping it.
       Exact fractional/quadrant block geometry and deliberate bitmap-only
       profiles keep their existing point-sampling contract. */
    if (native && (!(scalar >= 0x2580 && scalar <= 0x259f) ||
                    (scalar >= 0x2591 && scalar <= 0x2593)) &&
        (width < font->width || height < font->height)) {
        int ex = (x + 1) * font->width / width;
        int ey = (y + 1) * font->height / height;
        int ix, iy, covered = 0;
        if (ex <= sx) ex = sx + 1;
        if (ey <= sy) ey = sy + 1;
        for (iy = sy; iy < ey; ++iy) for (ix = sx; ix < ex; ++ix)
            covered += blit_font_glyph_pixel(font, index, scalar, iy, ix) != 0;
        return (unsigned char)(covered * 255 / ((ex - sx) * (ey - sy)));
    }
    return blit_font_glyph_pixel(font, index, scalar, sy, sx) ? 255 : 0;
}

static int hinting_load_flags(BlitRasterHinting hinting)
{
    return hinting == BLIT_RASTER_HINTING_NONE ? FT_LOAD_NO_HINTING :
           hinting == BLIT_RASTER_HINTING_LIGHT ? FT_LOAD_TARGET_LIGHT :
           FT_LOAD_TARGET_NORMAL;
}

int blit_raster_set_hinting(BlitRaster *raster, BlitRasterHinting hinting)
{
    if (!raster || hinting < BLIT_RASTER_HINTING_FULL || hinting > BLIT_RASTER_HINTING_NONE)
        return 0;
    raster->hinting = hinting;
    return 1;
}

/* Text glyphs follow the hinting setting; draw_fitted keeps its own rules. */
static int draw_outline_face(FT_Face face, int baseline, uint32_t scalar, RasterEntry *entry,
                             BlitRasterHinting hinting)
{
    FT_Bitmap *bitmap;
    FT_Fixed advance;
    FT_Vector delta;
    FT_UInt index;
    int x, y, left, top, origin, failed;
    if (!face || !(index = FT_Get_Char_Index(face, scalar))) return 0;
    /* Centre the unrounded advance in the cell at 26.6 precision. Rounding
       it up first put all the slack on the right: a symbol that fills its
       advance got a hard left edge and a faint right one. Horizontal only,
       so vertical hinting is untouched. */
    if (FT_Get_Advance(face, index, FT_LOAD_NO_HINTING, &advance)) return -1;
    origin = (int)((entry->glyph.width * 65536L - advance) / 2048);
    left = origin >= 0 ? origin / 64 : -((-origin + 63) / 64);
    delta.x = origin - left * 64; delta.y = 0;
    FT_Set_Transform(face, NULL, &delta);
    failed = FT_Load_Glyph(face, index, FT_LOAD_RENDER | hinting_load_flags(hinting) |
        (entry->glyph.format == BLIT_RASTER_RGBA_PREMULTIPLIED ? FT_LOAD_COLOR : 0));
    FT_Set_Transform(face, NULL, NULL);
    if (failed) return -1;
    bitmap = &face->glyph->bitmap;
    if (bitmap->pitch < 0 ||
        (entry->glyph.format == BLIT_RASTER_COVERAGE &&
         (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY || bitmap->num_grays != 256)) ||
        (entry->glyph.format == BLIT_RASTER_RGBA_PREMULTIPLIED &&
         bitmap->pixel_mode != FT_PIXEL_MODE_BGRA)) return -1;
    left += face->glyph->bitmap_left;
    top = baseline - face->glyph->bitmap_top;
    /* Never silently clip a glyph. Caller can use the canonical fallback.
       A blank glyph has no ink to clip, wherever its origin lands. */
    if (!bitmap->width || !bitmap->rows) return 1;
    if (left < 0 || top < 0 || left + (int)bitmap->width > entry->glyph.width ||
        top + (int)bitmap->rows > entry->glyph.height) return 0;
    for (y = 0; y < (int)bitmap->rows; ++y)
        for (x = 0; x < (int)bitmap->width; ++x) {
            unsigned char *out = entry->pixels + (top + y) * entry->glyph.stride +
                (left + x) * (int)entry->glyph.format;
            const unsigned char *in = bitmap->buffer + y * bitmap->pitch +
                x * (int)entry->glyph.format;
            if (entry->glyph.format == BLIT_RASTER_COVERAGE) out[0] = in[0];
            else {
                out[0] = in[2]; out[1] = in[1]; out[2] = in[0]; out[3] = in[3];
            }
        }
    return 1;
}

/* ADR 0195: the glyph stack's two fitting rules, moved here from the
   outline generator (ADRs 0156, 0191) so any text font gets them.
   - FIT_ICON (Nerd and Blit icons): within 90% of the advance and the text
     font's cap height, centred on half the cap height, never larger than
     the icon's own one-advance design.
   - FIT_SYMBOL (Noto symbols, Unifont, an overhanging text glyph): at the
     text font's size, shrunk only to fit 90% of the advance and 95% of the
     cell, centred across the cell, on its own baseline unless that would
     leave the cell.
   - A Blit icon that spans columns (ADR 0197) is one codepoint per
     column, each drawn as its slice of the whole: the icon font gives every
     part the whole outline, shifted left by its column, and an advance of
     the whole span. Its design box -- the icon font's cap height -- is
     drawn at 80% of the cell's height, centred on the span and on half the
     text's cap height and kept inside the cell, so a family of spanning
     icons shares one scale and one line; each cell keeps its own slice.
   Returns 1 when drawn, 0 when the face has no such glyph, -1 on error.
   The face's size is left changed: only the text face is shared, and its
   caller restores it. */
enum { FIT_ICON, FIT_SYMBOL };

/* What draw_fitted fits: the glyph's outline in font units. A colour glyph
   (COLR) is drawn from its layers, which the base glyph's own outline does
   not cover (Blit's Wi-Fi bars: the base is the first bar only), so its box
   is the layers' union. Leaves the base glyph loaded. */
static int fitted_box(FT_Face face, FT_UInt index, int colour, FT_BBox *box)
{
    FT_LayerIterator iterator;
    FT_UInt layer, palette;
    int any = 0;
    if (FT_Load_Glyph(face, index, FT_LOAD_NO_SCALE)) return -1;
    if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return 0;
    FT_Outline_Get_CBox(&face->glyph->outline, box);
    if (colour && FT_HAS_COLOR(face)) {
        memset(&iterator, 0, sizeof(iterator));
        while (FT_Get_Color_Glyph_Layer(face, index, &layer, &palette, &iterator)) {
            FT_BBox part;
            if (FT_Load_Glyph(face, layer, FT_LOAD_NO_SCALE) ||
                face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) continue;
            FT_Outline_Get_CBox(&face->glyph->outline, &part);
            if (part.xMax <= part.xMin || part.yMax <= part.yMin) continue;
            if (!any || part.xMin < box->xMin) box->xMin = part.xMin;
            if (!any || part.yMin < box->yMin) box->yMin = part.yMin;
            if (!any || part.xMax > box->xMax) box->xMax = part.xMax;
            if (!any || part.yMax > box->yMax) box->yMax = part.yMax;
            any = 1;
        }
        if (FT_Load_Glyph(face, index, FT_LOAD_NO_SCALE)) return -1;
    }
    return 1;
}

/* An icon part's rows (1 unless it spans rows) and its row. */
static int icon_part_rows(const BlitRaster *raster, FT_UInt index, int *row)
{
    int lo = 0, hi = raster->icon_row_count - 1;
    *row = 0;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (raster->icon_rows[mid].glyph == index) {
            *row = raster->icon_rows[mid].row;
            return raster->icon_rows[mid].rows > 1 ? raster->icon_rows[mid].rows : 1;
        }
        if (raster->icon_rows[mid].glyph < index) lo = mid + 1;
        else hi = mid - 1;
    }
    return 1;
}

/* Where a fitted glyph's origin goes for a given scale: the glyph centred
   on the cell (or the span), icons on half the cap height, symbols on
   their own baseline unless that leaves the cell. */
static void fitted_origin(const BlitRaster *raster, int rule, int span, int column,
                          int rows, int row, const FT_BBox *box, double fit, int w, int h,
                          double *ox, double *oy)
{
    if (rows > 1) {
        /* ADR 0237: centred on the block of rows, this part its row of it:
           the upper rows move the drawing down, the lower ones up. */
        double one = raster->icon_advance, step = w * 64.0 - fit * one * 64.0;
        *ox = (floor(span / 2.0 * step + 0.5) - floor(column * step + 0.5)) / 64.0;
        *oy = raster->cap / 2.0 - fit * raster->icon_cap / 2.0 + (row - (rows - 1) / 2.0) * h;
        return;
    }
    if (span > 1) {
        /* The whole icon's origin on the 26.6 grid, and the column's shift
           from it, which the quantised scale (see draw_fitted) makes a whole
           number of 26.6 steps: every part gets the same sub-pixel phase. */
        double one = raster->icon_advance, step = w * 64.0 - fit * one * 64.0;
        *ox = (floor(span / 2.0 * step + 0.5) - floor(column * step + 0.5)) / 64.0;
        *oy = raster->cap / 2.0 - fit * raster->icon_cap / 2.0;
        if (*oy + fit * box->yMax > raster->baseline) *oy = raster->baseline - fit * box->yMax;
        if (*oy + fit * box->yMin < raster->baseline - h) *oy = raster->baseline - h - fit * box->yMin;
        return;
    }
    *ox = w / 2.0 - fit * (box->xMin + box->xMax) / 2.0;
    if (rule == FIT_ICON) *oy = raster->cap / 2.0 - fit * (box->yMin + box->yMax) / 2.0;
    else {
        double above = fit * box->yMax, below = -fit * box->yMin;
        *oy = 0;
        if (above > raster->baseline) *oy = raster->baseline - above;
        else if (below > h - raster->baseline) *oy = below - (h - raster->baseline);
    }
}

/* ADR 0215: the fitted glyph is never trimmed. A spanning icon is rendered
   unhinted, so its parts, one outline shifted by whole advances, share one
   sub-pixel phase and join; any other fitted glyph gets light (vertical)
   hinting only, which leaves its horizontal extent where its outline says.
   The bitmap is measured after the
   render: one that does not fit its cell (or its span's outer edges) is
   fitted again smaller, one that fits but sits askew is slid in, and one
   that still does not fit is declined, for the caller's visible fallback,
   as draw_outline_face does. */
static int draw_fitted_glyph(BlitRaster *raster, FT_Face face, int rule, FT_UInt index,
                             FT_UInt measure, RasterEntry *entry, int colour)
{
    FT_BBox box;
    FT_Vector delta;
    FT_Bitmap *bitmap;
    double natural, fit, bw, bh, ox, oy, limit;
    int w = entry->glyph.width, h = entry->glyph.height, left, top, x, y, failed, span = 1;
    int column = 0, attempt, found, rows = 1, row = 0;
    if (!face || !index) return 0;
    /* The glyph is placed by `measure`, which is the glyph itself unless a
       partner (an icon's monochrome shape) must sit exactly where its
       colour glyph does. */
    found = fitted_box(face, measure, colour || measure != index, &box);
    if (found < 0) return -1;
    if (!found) return 0;
    bw = (double)(box.xMax - box.xMin);
    bh = (double)(box.yMax - box.yMin);
    if (bw <= 0 || bh <= 0) return 1;
    if (rule == FIT_ICON) {
        double advance = face->glyph->metrics.horiAdvance > 0 ?
            (double)face->glyph->metrics.horiAdvance : face->units_per_EM * 0.6;
        if (face == raster->icons && raster->icon_advance > 0)
            span = (int)floor(advance / raster->icon_advance + 0.5);
        if (span > 1) {
            /* The part's span is its advance; its column is where its ink's
               centre falls, which the generator keeps near its column's
               share of the span. Every spanning icon is fitted by its design
               box -- the icon font's cap height to 80% of the cell -- so a
               family is drawn at one scale and on one line, shrunk only if
               its ink would not fit the span. */
            double one = raster->icon_advance;
            column = (int)floor((span * one / 2.0 - (box.xMin + box.xMax) / 2.0) / one + 0.5);
            if (face == raster->icons) rows = icon_part_rows(raster, measure, &row);
            /* A part of an icon over several rows is fitted to all of them. */
            fit = 0.8 * rows * h / raster->icon_cap;
            if (0.95 * span * w / bw < fit) fit = 0.95 * span * w / bw;
            goto render;
        }
        natural = w / advance;
        limit = raster->cap / bh;
    } else {
        natural = (double)raster->em / face->units_per_EM;
        limit = 0.95 * h / bh;
    }
    fit = natural;
    if (0.9 * w / bw < fit) fit = 0.9 * w / bw;
    if (limit < fit) fit = limit;
render:
    for (attempt = 0; attempt < 3; ++attempt) {
        int over_x, over_y, avail_x = span * w;
        double shrink = 1.0;
        long size = (long)(fit * face->units_per_EM * 64.0 + 0.5);
        if (span > 1) {
            /* A spanning icon's parts are one outline shifted by whole
               advances: a scale at which an advance is a whole number of
               26.6 steps keeps the parts on one phase, so they join. */
            long a = (long)(raster->icon_advance + 0.5), b = face->units_per_EM, t, g;
            while (b) { t = a % b; a = b; b = t; }
            g = face->units_per_EM / a;
            if (g > 1 && g <= 64) size = (size + g / 2) / g * g;
            if (size < 1) size = 1;
            fit = (double)size / (face->units_per_EM * 64.0);
        }
        fitted_origin(raster, rule, span, column, rows, row, &box, fit, w, h, &ox, &oy);
        if (FT_Set_Char_Size(face, 0, (FT_F26Dot6)size, 72, 72))
            return -1;
        left = (int)floor(ox);
        delta.x = (FT_Pos)((ox - left) * 64.0);
        delta.y = (FT_Pos)(oy * 64.0);
        FT_Set_Transform(face, NULL, &delta);
        failed = FT_Load_Glyph(face, index, FT_LOAD_RENDER | (span > 1 ? FT_LOAD_TARGET_NORMAL | FT_LOAD_NO_HINTING : FT_LOAD_TARGET_LIGHT) |
                               (colour ? FT_LOAD_COLOR : 0));
        FT_Set_Transform(face, NULL, NULL);
        if (failed) return -1;
        bitmap = &face->glyph->bitmap;
        if (bitmap->pitch < 0 ||
            (!colour && (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY || bitmap->num_grays != 256)) ||
            (colour && bitmap->pixel_mode != FT_PIXEL_MODE_BGRA)) return -1;
        left += face->glyph->bitmap_left;
        top = raster->baseline - face->glyph->bitmap_top;
        if (!bitmap->width || !bitmap->rows) return 1;
        /* Over the edges: a spanning part's inner sides are its neighbour's. */
        over_x = (span > 1 ? ((column == 0 ? left < 0 : 0) ||
                              (column == span - 1 ? left + (int)bitmap->width > w : 0)) :
                  left < 0 || left + (int)bitmap->width > w);
        /* Over a row's edge likewise: an inner side is its neighbour row's. */
        over_y = rows > 1 ? (row == 0 && top < 0) || (row == rows - 1 && top + (int)bitmap->rows > h) :
                 top < 0 || top + (int)bitmap->rows > h;
        if (!over_x && !over_y) break;
        if ((int)bitmap->width > avail_x) shrink = (double)avail_x / bitmap->width;
        if ((int)bitmap->rows > rows * h && (double)(rows * h) / bitmap->rows < shrink)
            shrink = (double)(rows * h) / bitmap->rows;
        if (shrink < 1.0) { fit *= shrink * 0.98; continue; }
        if (span > 1) return 0;     /* the parts of a family are not slid apart */
        /* It fits, but sits askew: slide it in, whole pixels, no ink lost. */
        if (left < 0) left = 0;
        else if (left + (int)bitmap->width > w) left = w - (int)bitmap->width;
        if (top < 0) top = 0;
        else if (top + (int)bitmap->rows > h) top = h - (int)bitmap->rows;
        break;
    }
    if (attempt == 3) return 0;
    for (y = 0; y < (int)bitmap->rows; ++y) for (x = 0; x < (int)bitmap->width; ++x) {
        int cx = left + x, cy = top + y;
        unsigned char *out;
        const unsigned char *in;
        /* Only a spanning part's inner side, the neighbour's, is left out. */
        if (cx < 0 || cy < 0 || cx >= w || cy >= h) continue;
        out = entry->pixels + cy * entry->glyph.stride + cx * (int)entry->glyph.format;
        in = bitmap->buffer + y * bitmap->pitch + x * (colour ? 4 : 1);
        if (!colour) out[0] = in[0];
        else { out[0] = in[2]; out[1] = in[1]; out[2] = in[0]; out[3] = in[3]; }
    }
    return 1;
}

static int draw_fitted(BlitRaster *raster, FT_Face face, int rule, uint32_t scalar,
                       RasterEntry *entry, int colour)
{
    FT_UInt index = face ? FT_Get_Char_Index(face, scalar) : 0;
    return draw_fitted_glyph(raster, face, rule, index, index, entry, colour);
}

/* ADR 0220, 0221: Blit's colour icons in the cell's icon pen. In colour the
   icon is drawn as ever. In the other pens its monochrome shape is drawn, and
   that shape is the font's: the glyph `<name>.mono` where the icon has levels
   or knockouts, otherwise the coverage of the colour glyph. It is placed by
   the colour glyph's box, so a level never moves. Black and white then give
   that coverage one pen (premultiplied: black is no colour, white is the
   alpha); auto keeps it as coverage for the cell's own foreground. */
static int outline_has_colour(FT_Face face, uint32_t scalar);

static FT_UInt mono_glyph(FT_Face face, FT_UInt index)
{
    char name[96];
    size_t length;
    if (!index || !FT_HAS_GLYPH_NAMES(face) ||
        FT_Get_Glyph_Name(face, index, name, sizeof(name) - 6)) return 0;
    length = strlen(name);
    memcpy(name + length, ".mono", 6);
    return FT_Get_Name_Index(face, name);
}

static int draw_blit_icon(BlitRaster *raster, uint32_t scalar, BlitRasterIconPen pen,
                          RasterEntry *entry)
{
    int rgba = entry->glyph.format == BLIT_RASTER_RGBA_PREMULTIPLIED;
    FT_UInt index = FT_Get_Char_Index(raster->icons, scalar);
    FT_UInt mono;
    RasterEntry part;
    unsigned char *coverage;
    size_t cells = (size_t)entry->glyph.width * entry->glyph.height, i;
    int result;
    if (pen == BLIT_RASTER_ICON_COLOUR)
        return draw_fitted(raster, raster->icons, FIT_ICON, scalar, entry, rgba);
    coverage = calloc(cells, 1);
    if (!coverage) return -1;
    part = *entry;
    part.glyph.format = BLIT_RASTER_COVERAGE;
    part.glyph.stride = part.glyph.width;
    part.pixels = coverage;
    mono = mono_glyph(raster->icons, index);
    if (mono) result = draw_fitted_glyph(raster, raster->icons, FIT_ICON, mono, index, &part, 0);
    else {
        /* No levels and no knockouts: the colour glyph's own coverage. */
        unsigned char *colour = calloc(cells, 4);
        if (!colour) { free(coverage); return -1; }
        part.glyph.format = BLIT_RASTER_RGBA_PREMULTIPLIED;
        part.glyph.stride = part.glyph.width * 4;
        part.pixels = colour;
        result = draw_fitted_glyph(raster, raster->icons, FIT_ICON, index, index, &part, 1);
        for (i = 0; i < cells; ++i) coverage[i] = colour[i * 4 + 3];
        free(colour);
    }
    if (result > 0) {
        for (i = 0; i < cells; ++i) {
            unsigned char a = coverage[i];
            if (!rgba) entry->pixels[i] = a;
            else {
                unsigned char v = pen == BLIT_RASTER_ICON_WHITE ? a : 0;
                entry->pixels[i * 4] = entry->pixels[i * 4 + 1] = entry->pixels[i * 4 + 2] = v;
                entry->pixels[i * 4 + 3] = a;
            }
        }
    }
    free(coverage);
    return result;
}

/* ADR 0227: a master at a whole multiple of its design cell is drawn from
   its grid. Each outline point is put on its design pixel -- the font keeps
   its pixel corners in whole font units, which Spleen 6x12 and 12x24 can
   only round -- then scaled by the multiple, so every device pixel is fully
   in or out: the author's bitmap, enlarged, with no grey. Hinting has
   nothing left to do here, and is not asked: FreeType's moves whole glyphs
   a pixel at some multiples (measured at 48 and 64 px). Returns as
   draw_outline_face does; 0 for a glyph that would leave the cell. */
static int draw_master_glyph(BlitRaster *raster, uint32_t scalar, RasterEntry *entry)
{
    FT_Face face = raster->outline;
    double pitch = grid_pitch(face, raster->master.height);
    long scale = raster->master_scale;
    FT_UInt index = FT_Get_Char_Index(face, scalar);
    FT_Outline *outline;
    FT_Bitmap bitmap;
    FT_BBox box;
    int i, x, y, left, top, failed;
    if (!index) return 0;
    if (FT_Load_Glyph(face, index, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING) ||
        face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return -1;
    outline = &face->glyph->outline;
    for (i = 0; i < outline->n_points; ++i) {
        outline->points[i].x = (FT_Pos)floor(outline->points[i].x / pitch + 0.5) * scale * 64;
        outline->points[i].y = (FT_Pos)floor(outline->points[i].y / pitch + 0.5) * scale * 64;
    }
    FT_Outline_Get_CBox(outline, &box);
    if (box.xMax <= box.xMin || box.yMax <= box.yMin) return 1;
    /* The advance is the master's design width, centred in the cell as
       draw_outline_face centres one: whole pixels, so nothing shifts. */
    left = (entry->glyph.width - raster->master.width * (int)scale) / 2 + (int)(box.xMin / 64);
    top = raster->baseline - (int)(box.yMax / 64);
    memset(&bitmap, 0, sizeof(bitmap));
    bitmap.width = (unsigned)((box.xMax - box.xMin) / 64);
    bitmap.rows = (unsigned)((box.yMax - box.yMin) / 64);
    if (left < 0 || top < 0 || left + (int)bitmap.width > entry->glyph.width ||
        top + (int)bitmap.rows > entry->glyph.height) return 0;
    bitmap.pitch = (int)bitmap.width;
    bitmap.pixel_mode = FT_PIXEL_MODE_GRAY;
    bitmap.num_grays = 256;
    bitmap.buffer = calloc(bitmap.rows, bitmap.width);
    if (!bitmap.buffer) return -1;
    FT_Outline_Translate(outline, -box.xMin, -box.yMin);
    failed = FT_Outline_Get_Bitmap(raster->library, outline, &bitmap) != 0;
    for (y = 0; !failed && y < (int)bitmap.rows; ++y)
        for (x = 0; x < (int)bitmap.width; ++x)
            entry->pixels[(top + y) * entry->glyph.stride + left + x] =
                bitmap.buffer[y * bitmap.pitch + x];
    free(bitmap.buffer);
    return failed ? -1 : 1;
}

/* The text font's glyph at the cell's size; one that would overhang the
   cell (Hack's long arrows, U+27F5-27FF) is shrunk to fit, not dropped to
   the PSF's '?'. */
static int draw_outline(BlitRaster *raster, uint32_t scalar, RasterEntry *entry)
{
    int result = raster->master_scale && entry->glyph.format == BLIT_RASTER_COVERAGE ?
        draw_master_glyph(raster, scalar, entry) :
        draw_outline_face(raster->outline, raster->baseline, scalar, entry, raster->hinting);
    if (result == 0 && raster->outline && FT_Get_Char_Index(raster->outline, scalar)) {
        result = draw_fitted(raster, raster->outline, FIT_SYMBOL, scalar, entry,
                             entry->glyph.format == BLIT_RASTER_RGBA_PREMULTIPLIED);
        if (FT_Set_Pixel_Sizes(raster->outline, 0, raster->em)) return -1;
    }
    return result;
}

static int outline_has_colour(FT_Face face, uint32_t scalar)
{
    FT_LayerIterator iterator;
    FT_UInt glyph, colour;
    if (!face || !FT_HAS_COLOR(face)) return 0;
    memset(&iterator, 0, sizeof(iterator));
    return FT_Get_Color_Glyph_Layer(face, FT_Get_Char_Index(face, scalar),
                                   &glyph, &colour, &iterator);
}

static int draw_text_emoji(BlitRaster *raster, uint32_t scalar, RasterEntry *entry)
{
    int index = entry->key.columns - 1;
    int result, em;
    if (!raster->text_emoji) return 0;
    if (!FT_Get_Char_Index(raster->text_emoji, scalar)) return 0;
    /* Advance metrics do not bound ink: hinted outlines can overhang by a
       pixel. Re-rasterize at a smaller em rather than clipping that ink. */
    for (em = raster->text_em[index]; em >= 1; --em) {
        int ascent, descent, baseline;
        if (FT_Set_Pixel_Sizes(raster->text_emoji, 0, em)) return -1;
        ascent = ceil_26_6(raster->text_emoji->size->metrics.ascender);
        descent = ceil_26_6(-raster->text_emoji->size->metrics.descender);
        baseline = (raster->height - ascent - descent) / 2 + ascent;
        result = draw_outline_face(raster->text_emoji, baseline, scalar, entry, raster->hinting);
        if (result < 0) return result;
        if (result > 0) { entry->glyph.baseline = baseline; return result; }
    }
    return 0;
}

static int draw_colour_glyph(BlitRaster *raster, unsigned glyph_index, RasterEntry *entry)
{
    FT_Bitmap *bitmap;
    FT_Face face = raster->colour;
    int width, height, limit_height, x, y, x0, y0;
    if (!face || !glyph_index || glyph_index >= (unsigned)face->num_glyphs) return 0;
    if (FT_Load_Glyph(face, glyph_index, FT_LOAD_COLOR | FT_LOAD_RENDER)) return -1;
    bitmap = &face->glyph->bitmap;
    if (bitmap->pixel_mode != FT_PIXEL_MODE_BGRA || bitmap->pitch < 0 ||
        !bitmap->width || !bitmap->rows) return -1;
    width = entry->glyph.width;
    height = (int)(bitmap->rows * width / bitmap->width);
    /* Cell height includes line spacing. Match the fitted outline em rather
       than inflating emoji into that spacing. Preserve the original cell
       allocation/advance and aspect ratio; colour-only contexts retain their
       existing cell-height bound. All adapters consume this same raster. */
    limit_height = raster->em > 0 ? raster->em : entry->glyph.height;
    if (height > limit_height) {
        height = limit_height;
        width = (int)(bitmap->width * height / bitmap->rows);
    }
    if (width < 1 || height < 1) return -1;
    x0 = (entry->glyph.width - width) / 2;
    y0 = (entry->glyph.height - height) / 2;
    /* Area averaging premultiplied channels preserves transparent edges.
       The fixed colour strike is larger than the supported destination. */
    for (y = 0; y < height; ++y) {
        int sy0 = y * bitmap->rows / height;
        int sy1 = (y + 1) * bitmap->rows / height;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (x = 0; x < width; ++x) {
            int sx0 = x * bitmap->width / width;
            int sx1 = (x + 1) * bitmap->width / width;
            unsigned sums[4] = {0, 0, 0, 0}, count;
            int sx, sy;
            unsigned char *out = entry->pixels +
                (y + y0) * entry->glyph.stride + (x + x0) * 4;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            for (sy = sy0; sy < sy1; ++sy) {
                const unsigned char *in = bitmap->buffer + sy * bitmap->pitch + sx0 * 4;
                for (sx = sx0; sx < sx1; ) {
                    int stop = sx1 - sx > 257 ? sx + 257 : sx1;
                    uint32_t lo = 0, hi = 0;
                    for (; sx < stop; ++sx, in += 4) {
                        uint32_t pixel;
                        memcpy(&pixel, in, 4); /* no alignment or aliasing assumed */
                        lo += pixel & 0xff00ffU;
                        hi += (pixel >> 8) & 0xff00ffU;
                    }
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                    sums[3] += lo & 0xffffU; sums[1] += lo >> 16;
                    sums[2] += hi & 0xffffU; sums[0] += hi >> 16;
#else
                    sums[0] += lo & 0xffffU; sums[2] += lo >> 16;
                    sums[1] += hi & 0xffffU; sums[3] += hi >> 16;
#endif
                }
            }
            count = (unsigned)((sx1 - sx0) * (sy1 - sy0));
            out[0] = (unsigned char)(sums[2] / count);
            out[1] = (unsigned char)(sums[1] / count);
            out[2] = (unsigned char)(sums[0] / count);
            out[3] = (unsigned char)(sums[3] / count);
        }
    }
    return 1;
}

static unsigned colour_cluster_glyph(BlitRaster *raster, const BlitCellCluster *key)
{
    hb_glyph_info_t *info;
    unsigned count, i;
    if (!raster->colour_font || !raster->shape_buffer) return 0;
    /* VS15 is an explicit text request, not an emoji ligature request. */
    for (i = 0; i < key->length; ++i)
        if (key->scalars[i] == 0xfe0e) return 0;
    hb_buffer_clear_contents(raster->shape_buffer);
    hb_buffer_set_flags(raster->shape_buffer, HB_BUFFER_FLAG_REMOVE_DEFAULT_IGNORABLES);
    hb_buffer_add_utf32(raster->shape_buffer, key->scalars, (int)key->length, 0, (int)key->length);
    hb_buffer_guess_segment_properties(raster->shape_buffer);
    hb_shape(raster->colour_font, raster->shape_buffer, NULL, 0);
    if (!hb_buffer_allocation_successful(raster->shape_buffer)) return 0;
    info = hb_buffer_get_glyph_infos(raster->shape_buffer, &count);
    return count == 1 && info ? info[0].codepoint : 0;
}

/* ADR 0221: a cache key above every scalar (U+10FFFF needs 21 bits) holds
   the icon pen, OR'd into the first scalar, so a colour icon has at most four
   entries. Only a Blit colour icon is keyed by its pen; for every other
   glyph the pen is not looked at, so text, chrome and emoji never fragment. */
#define RASTER_PEN_SHIFT 21

/* RASTER_WAYS bounded full-key comparisons; collisions may coexist. Ages are
   per-set ranks, not an ever-growing clock. A miss leaves the set alone. */
static int cache_hit(BlitRaster *raster, const BlitCellCluster *key, BlitRasterGlyph *glyph)
{
    unsigned slot = (unsigned)(blit_cell_cluster_hash(key) % RASTER_SETS), way;
    RasterEntry *set = &raster->cache[slot * RASTER_WAYS];
    for (way = 0; way < RASTER_WAYS; ++way) {
        RasterEntry *entry = &set[way];
        if (entry->valid && blit_cell_cluster_equal(&entry->key, key)) {
            unsigned previous_age = entry->age, other;
            for (other = 0; other < RASTER_WAYS; ++other)
                if (set[other].valid && set[other].age < previous_age)
                    ++set[other].age;
            entry->age = 0;
            *glyph = entry->glyph;
            ++raster->hits;
            return 1;
        }
    }
    ++raster->misses;
    return 0;
}

/* Keep a made glyph (its pixels pass to the cache, or are freed on
   failure) in its key's set, in place of that set's oldest. */
static int cache_store(BlitRaster *raster, RasterEntry *made, BlitRasterGlyph *glyph)
{
    unsigned slot = (unsigned)(blit_cell_cluster_hash(&made->key) % RASTER_SETS);
    RasterEntry *set = &raster->cache[slot * RASTER_WAYS], *entry;
    unsigned way, chosen = 0;
    size_t bytes = (size_t)made->glyph.stride * made->glyph.height, old_bytes;
    if (bytes > RASTER_MAX_BYTES) { free(made->pixels); return 0; }
    for (way = 0; way < RASTER_WAYS; ++way) {
        if (!set[way].valid) { chosen = way; break; }
        if (set[way].age > set[chosen].age) chosen = way;
    }
    entry = &set[chosen];
    old_bytes = entry->valid ? (size_t)entry->glyph.stride * entry->glyph.height : 0;
    /* Only after a successful raster: reclaim resident pixels round-robin
       across sets when larger glyphs exhaust the byte budget. Never reject
       a supported glyph merely because other cached glyphs occupy it. */
    while (raster->bytes - old_bytes + bytes > RASTER_MAX_BYTES) {
        unsigned victim_slot = raster->reclaim_slot;
        RasterEntry *victim = &raster->cache[victim_slot];
        raster->reclaim_slot = (victim_slot + 1) % RASTER_SLOTS;
        if (victim != entry && victim->valid) {
            unsigned other, start = victim_slot / RASTER_WAYS * RASTER_WAYS;
            for (other = start; other < start + RASTER_WAYS; ++other)
                if (raster->cache[other].valid && raster->cache[other].age > victim->age)
                    --raster->cache[other].age;
            raster->bytes -= (size_t)victim->glyph.stride * victim->glyph.height;
            free(victim->pixels);
            memset(victim, 0, sizeof(*victim));
        }
    }
    made->valid = 1;
    made->age = 0;
    made->glyph.pixels = made->pixels;
    for (way = 0; way < RASTER_WAYS; ++way)
        if (way != chosen && set[way].valid) ++set[way].age;
    free(entry->pixels);
    *entry = *made;
    raster->bytes = raster->bytes - old_bytes + bytes;
    ++raster->renders;
    *glyph = entry->glyph;
    return 1;
}

/* Gitea #212: the scalars a cell's face decides -- its text. Geometry that
   must meet its neighbours (box drawing, blocks, braille, Powerline, bar
   corners, window chrome), Blit's icons, Nerd's private-use icons, the
   installed block and format characters ignore it, so their keys stay
   face 0 and never fragment. */
static int raster_face_applies(uint32_t scalar)
{
    return !protected_geometry(scalar) && !invisible_format(scalar) && !bar_corner(scalar) &&
        !blit_chrome_glyph(scalar) && !blit_icon_codepoint(scalar) && scalar != 0x270e &&
        !installed_block(scalar) && !(scalar >= 0x2500 && scalar <= 0x259f) &&
        !(scalar >= 0x2800 && scalar <= 0x28ff) && !(scalar >= 0xe000 && scalar <= 0xf8ff) &&
        !(scalar >= 0xf0000 && scalar <= 0xffffd);
}

/* A selectable face by its number, opened the first time it is asked for:
   a cell face fitted to the cell as the text font is (the '0' advance, the
   ascent and descent), a fitted face as the symbol faces. NULL for 0, a
   number no selectable face has, or a face that does not open. */
static FT_Face raster_face(BlitRaster *raster, int number)
{
    size_t r;
    FT_Face face = NULL;
    if (number <= 0 || number >= BLIT_RASTER_FACES || !raster->library) return NULL;
    if (raster->faces[number].tried) return raster->faces[number].face;
    raster->faces[number].tried = 1;
    for (r = 0; r < sizeof(raster_registry) / sizeof(raster_registry[0]); ++r)
        if (raster_registry[r].number == number && raster_registry[r].selectable) break;
    if (r == sizeof(raster_registry) / sizeof(raster_registry[0])) return NULL;
    if (FT_New_Face(raster->library, blit_font_root_file(raster_registry[r].file), 0, &face) ||
        !FT_IS_SCALABLE(face) || FT_Select_Charmap(face, FT_ENCODING_UNICODE)) {
        if (face) FT_Done_Face(face);
        return NULL;
    }
    if (strcmp(raster_registry[r].draw, "fitted") == 0) {
        raster->faces[number].fitted = 1;
    } else {
        FT_UInt cell_glyph = FT_Get_Char_Index(face, '0');
        int em;
        for (em = raster->height; em >= 1; --em) {
            int ascent, descent, advance;
            FT_Fixed cell_advance;
            if (FT_Set_Pixel_Sizes(face, 0, em)) break;
            ascent = ceil_26_6(face->size->metrics.ascender);
            descent = ceil_26_6(-face->size->metrics.descender);
            advance = cell_glyph && !FT_Get_Advance(face, cell_glyph, FT_LOAD_DEFAULT, &cell_advance) ?
                (int)((cell_advance + 65535) / 65536) : ceil_26_6(face->size->metrics.max_advance);
            if (ascent + descent <= raster->height && advance <= raster->width) {
                raster->faces[number].em = em;
                raster->faces[number].baseline = (raster->height - ascent - descent) / 2 + ascent;
                break;
            }
        }
        if (!raster->faces[number].em) {
            FT_Done_Face(face);
            return NULL;
        }
    }
    raster->faces[number].face = face;
    return face;
}

/* The glyph a selected face draws for SCALAR into ENTRY: 1 drawn, 0 not
   (the face lacks it: the stack draws it as before), -1 an error. */
static int draw_selected_face(BlitRaster *raster, int number, uint32_t scalar, RasterEntry *entry)
{
    FT_Face face = raster_face(raster, number);
    if (!face || !FT_Get_Char_Index(face, scalar)) return 0;
    if (raster->faces[number].fitted) return draw_fitted(raster, face, FIT_SYMBOL, scalar, entry, 0);
    if (FT_Set_Pixel_Sizes(face, 0, raster->faces[number].em)) return -1;
    {
        /* A glyph wider or taller than the cell at the face's size is
           fitted on its own, as the text font's are (draw_outline). */
        int result = draw_outline_face(face, raster->faces[number].baseline, scalar, entry, raster->hinting);
        if (result == 0) {
            result = draw_fitted(raster, face, FIT_SYMBOL, scalar, entry, 0);
            if (FT_Set_Pixel_Sizes(face, 0, raster->faces[number].em)) return -1;
        }
        return result;
    }
}

#define RASTER_FACE_SHIFT 25

/* The face a lookup is drawn in: FACE when the cell is one text scalar the
   face has, else 0 (the primary, and face 0's cache key). */
static int raster_face_effective(BlitRaster *raster, const BlitCellCluster *key, int face)
{
    FT_Face f;
    if (!face || key->length != 1 || !raster_face_applies(key->scalars[0])) return 0;
    f = raster_face(raster, face);
    return f && FT_Get_Char_Index(f, key->scalars[0]) ? face : 0;
}

static int raster_get_bold_key(BlitRaster *raster, const BlitCellCluster *lookup,
                               BlitRasterIconPen pen, int face, const BlitGlyphView *view,
                               BlitRasterGlyph *glyph);

/* ADR 0245 section 1: an installed codepoint a cell's view does not hold
   is drawn as an uncovered codepoint is -- the same pixels as one never
   allocated -- and cached under its own key, so neither picture is ever
   served from the other's entry. Above the pen's and bold's bits. */
#define RASTER_HIDDEN_BIT (1U << 24)

/* HIDDEN: an installed codepoint outside the cell's view (raster_get_key
   asks, before the cache). */
static int raster_get_drawn(BlitRaster *raster, const BlitCellCluster *lookup,
                            BlitRasterIconPen pen, int hidden, int face, BlitRasterGlyph *glyph)
{
    RasterEntry next;
    BlitCellCluster pen_key;
    const BlitCellCluster *key = lookup;
    size_t bytes;
    unsigned colour_index = 0;
    uint32_t scalar = key->scalars[0];
    int columns = key->columns;
    int text_selector = key->length == 2 && key->scalars[1] == 0xfe0e && blit_emoji_variation(scalar);
    /* ADR 0195: Blit's own icons come first: its colour icons in plane 16
       and the pen at U+270E, whatever the text font has there. */
    int blit_icon = key->length == 1 && raster->icons &&
        (blit_icon_codepoint(scalar) || scalar == 0x270e) && !bar_corner(scalar) &&
        !blit_chrome_glyph(scalar) &&
        FT_Get_Char_Index(raster->icons, scalar);
    int outline_colour = !blit_icon && key->length == 1 && !installed_block(scalar) &&
        !protected_geometry(scalar) &&
        !invisible_format(scalar) && outline_has_colour(raster->outline, scalar);
    BlitRasterIconPen icon_pen = blit_icon && pen != BLIT_RASTER_ICON_COLOUR &&
        outline_has_colour(raster->icons, scalar) ? pen : BLIT_RASTER_ICON_COLOUR;
    int result = 0, x, y;
    /* Gitea #212: a selected face decides only text it has; anything else
       is drawn as the primary would draw it, under face 0's key. */
    face = raster_face_effective(raster, key, face);
    /* ADR 0199: a pixel font draws every glyph it has itself, on its own
       path and at its own pixels; the stack is only for what it lacks.
       Declining here is what sends the cell back to that path. A selected
       face that has the glyph draws it instead. */
    if (raster->pixel && key->length == 1 && !blit_icon && !face &&
        blit_font_has_glyph(&raster->fallback, scalar))
        return 0;
    if (icon_pen != BLIT_RASTER_ICON_COLOUR || hidden || face) {
        pen_key = *lookup;
        pen_key.scalars[0] |= (uint32_t)icon_pen << RASTER_PEN_SHIFT;
        if (hidden) pen_key.scalars[0] |= RASTER_HIDDEN_BIT;
        pen_key.scalars[0] |= (uint32_t)face << RASTER_FACE_SHIFT;
        key = &pen_key;
    }
    if (cache_hit(raster, key, glyph)) return 1;
    memset(&next, 0, sizeof(next));
    next.key = *key;
    next.glyph.width = raster->width * columns;
    next.glyph.height = raster->height;
    next.glyph.baseline = raster->baseline;
    next.glyph.format = raster->colour && !protected_geometry(scalar) &&
        !invisible_format(scalar) &&
        (blit_emoji_default(scalar) || (!blit_emoji_variation(scalar) &&
         (!raster->outline || !FT_Get_Char_Index(raster->outline, scalar)))) &&
        FT_Get_Char_Index(raster->colour, scalar) ?
        BLIT_RASTER_RGBA_PREMULTIPLIED : BLIT_RASTER_COVERAGE;
    if (outline_colour) next.glyph.format = BLIT_RASTER_RGBA_PREMULTIPLIED;
    if (blit_icon) next.glyph.format = outline_has_colour(raster->icons, scalar) &&
        icon_pen != BLIT_RASTER_ICON_AUTO ?
        BLIT_RASTER_RGBA_PREMULTIPLIED : BLIT_RASTER_COVERAGE;
    /* ADR 0210, 0211: the window glyphs are coverage. Chalk is drawn in the
       foreground; looked up whole, a Slate glyph is the same one-colour
       fallback, and its pens come from blit_raster_get_window_plane. */
    if (key->length == 1 && blit_chrome_glyph(scalar))
        next.glyph.format = BLIT_RASTER_COVERAGE;
    if (key->length == 1 && installed_block(scalar)) next.glyph.format = BLIT_RASTER_COVERAGE;
    if (face) next.glyph.format = BLIT_RASTER_COVERAGE;
    if (text_selector) next.glyph.format = BLIT_RASTER_COVERAGE;
    else if (key->length > 1) {
        colour_index = colour_cluster_glyph(raster, key);
        if (!colour_index) return 0;
        next.glyph.format = BLIT_RASTER_RGBA_PREMULTIPLIED;
    } else if (next.glyph.format == BLIT_RASTER_RGBA_PREMULTIPLIED)
        colour_index = FT_Get_Char_Index(raster->colour, scalar);
    next.glyph.stride = next.glyph.width * (int)next.glyph.format;
    bytes = (size_t)next.glyph.stride * next.glyph.height;
    if (bytes > RASTER_MAX_BYTES) return 0;
    next.pixels = calloc(1, bytes);
    if (!next.pixels) return 0;
    next.glyph.pixels = next.pixels;
    /* Gitea #212: the selected face, which has this text glyph (above). */
    if (face) {
        result = draw_selected_face(raster, face, scalar, &next);
        if (result <= 0) result = -1;
    } else if (key->length == 1 && scalar >= 0xe0b0 && scalar <= 0xe0b3) {
        draw_powerline(scalar,&next); result=1;
    } else if (key->length == 1 && bar_corner(scalar)) {
        draw_bar_corner(scalar, &next); result = 1;
    } else if (key->length == 1 && blit_chrome_glyph(scalar)) {
        result = blit_chrome_draw(scalar, 0, next.pixels, next.glyph.stride,
                                  next.glyph.width, next.glyph.height) ? 1 : -1;
    } else if (key->length == 1 && scalar >= 0x2500 && scalar <= 0x257f &&
               next.glyph.format == BLIT_RASTER_COVERAGE) {
        draw_box_drawing(scalar, &next); result = 1;
    } else if (key->length == 1 && scalar >= 0x2800 && scalar <= 0x28ff &&
               next.glyph.format == BLIT_RASTER_COVERAGE) {
        draw_braille(scalar, &next); result = 1;
    } else if (key->length == 1 && scalar >= 0x2580 && scalar <= 0x259f &&
               next.glyph.format == BLIT_RASTER_COVERAGE &&
               draw_block_element(scalar, &next)) {
        result = 1;
    } else if (key->length == 1 && invisible_format(scalar)) result = 1;
    else if (blit_icon)
        result = draw_blit_icon(raster, scalar, icon_pen, &next);
    else if (key->length == 1 && installed_block(scalar)) {
        /* ADR 0245: an installed set's glyph, by the store's remap table,
           fitted as a Nerd icon is; any other codepoint here is uncovered,
           and so is one outside the cell's view. */
        void *face = NULL;
        unsigned index = 0;
        if (!hidden && raster_installed_lookup && raster_installed_lookup(scalar, &face, &index))
            result = draw_fitted_glyph(raster, (FT_Face)face, FIT_ICON, index, index, &next, 0);
    }
    else if (next.glyph.format == BLIT_RASTER_RGBA_PREMULTIPLIED && !outline_colour)
        result = draw_colour_glyph(raster, colour_index, &next);
    else if (!protected_geometry(scalar)) {
        /* ADR 0195, the stack: Nerd's private-use icons from Nerd Symbols
           whatever the text font puts there; then the text font; Blit's
           monochrome text glyphs; any other Nerd icon; text emoji where
           asked for; the Noto symbol faces; and Unifont last. */
        int pua = (scalar >= 0xe000 && scalar <= 0xf8ff) ||
            (scalar >= 0xf0000 && scalar <= 0xffffd);
        int face;
        if (pua) result = draw_fitted(raster, raster->nerd, FIT_ICON, scalar, &next, 0);
        if (!result) result = draw_outline(raster, scalar, &next);
        if (!result) result = draw_fitted(raster, raster->icons, FIT_ICON, scalar, &next, 0);
        if (!result && !pua) result = draw_fitted(raster, raster->nerd, FIT_ICON, scalar, &next, 0);
        if (!result && (text_selector || blit_emoji_variation(scalar)))
            result = draw_text_emoji(raster, scalar, &next);
        for (face = 0; !result && face < BLIT_FACE_SYMBOLS_COUNT; ++face)
            result = draw_fitted(raster, raster->symbols[face], FIT_SYMBOL, scalar, &next, 0);
        /* A pixel font's wide characters stay pixels: Blit's wide PSF has
           them, so Unifont's outlines are only its one-column net. */
        for (face = 0; !result && face < BLIT_FACE_UNIFONT_COUNT && (!raster->pixel || columns == 1); ++face)
            result = draw_fitted(raster, raster->unifont[face], FIT_SYMBOL, scalar, &next, 0);
    }
    if (result < 0 || (outline_colour && !result)) { free(next.pixels); return 0; }
    if (!result && key->length > 1 && !text_selector) { free(next.pixels); return 0; }
    /* Nothing has it: a pixel font shows its own replacement, as before. */
    if (!result && raster->pixel) { free(next.pixels); return 0; }
    if (!result) {
        const BlitFont *font = &raster->fallback;
        size_t index = blit_font_glyph_index(font, scalar);
        next.glyph.fallback = 1;
        for (y = 0; y < next.glyph.height; ++y)
            for (x = 0; x < next.glyph.width; ++x)
                next.pixels[y * next.glyph.stride + x] =
                    fallback_coverage(font, index, scalar, x, y,
                        next.glyph.width, next.glyph.height, raster->outline != NULL);
    }
    return cache_store(raster, &next, glyph);
}

/* ADR 0245: drop every cached glyph in the installed block, once per
   change of the installed sets, before the lookup that follows it. The
   pen and bold bits sit above the scalar's 21. */
static void raster_installed_check(BlitRaster *raster)
{
    unsigned i;
    unsigned long generation = blit_font_installed_generation();
    if (raster->installed_generation == generation) return;
    raster->installed_generation = generation;
    for (i = 0; i < RASTER_SLOTS; ++i) {
        RasterEntry *entry = &raster->cache[i];
        if (!entry->valid || !installed_block(entry->key.scalars[0] & 0x1fffffu)) continue;
        {
            unsigned other, start = i / RASTER_WAYS * RASTER_WAYS;
            for (other = start; other < start + RASTER_WAYS; ++other)
                if (raster->cache[other].valid && raster->cache[other].age > entry->age)
                    --raster->cache[other].age;
        }
        raster->bytes -= (size_t)entry->glyph.stride * entry->glyph.height;
        free(entry->pixels);
        memset(entry, 0, sizeof(*entry));
    }
}

/* ADR 0243: every glyph lookup enters here. A cell written in the icons'
   old range (U+100000-U+100494) is drawn as its new codepoint, old + 0x1000,
   and shares its cache entry (blit_icon_codepoints.h, the transition). */
static int raster_get_key(BlitRaster *raster, const BlitCellCluster *lookup,
                          BlitRasterIconPen pen, int face, const BlitGlyphView *view, BlitRasterGlyph *glyph)
{
    BlitCellCluster moved;
    uint32_t scalar = blit_icon_scalar(lookup->scalars[0]);
    /* ADR 0245: the view, before the cache. */
    int hidden = installed_block(scalar) && !blit_font_installed_visible(view, scalar);
    raster_installed_check(raster);
    if (scalar == lookup->scalars[0]) return raster_get_drawn(raster, lookup, pen, hidden, face, glyph);
    moved = *lookup;
    moved.scalars[0] = scalar;
    return raster_get_drawn(raster, &moved, pen, hidden, face, glyph);
}

int blit_raster_get_cluster_view(BlitRaster *raster, const BlitCellCluster *cluster,
                                 int bold, int face, const BlitGlyphView *view, BlitRasterGlyph *glyph)
{
    BlitCellCluster key;
    if (!raster || !glyph || !cluster || !cluster->length ||
        cluster->length > BLIT_CLUSTER_MAX_SCALARS ||
        !blit_cell_cluster_init(&key, cluster->scalars[0], cluster->scalars + 1,
                                cluster->length - 1, cluster->columns)) return 0;
    return bold ? raster_get_bold_key(raster, &key, BLIT_RASTER_ICON_COLOUR, face, view, glyph) :
        raster_get_key(raster, &key, BLIT_RASTER_ICON_COLOUR, face, view, glyph);
}

int blit_raster_get_cluster(BlitRaster *raster, const BlitCellCluster *cluster,
                            BlitRasterGlyph *glyph)
{
    BlitCellCluster key;
    if (!raster || !glyph || !cluster || !cluster->length ||
        cluster->length > BLIT_CLUSTER_MAX_SCALARS ||
        !blit_cell_cluster_init(&key, cluster->scalars[0], cluster->scalars + 1,
                                cluster->length - 1, cluster->columns)) return 0;
    return raster_get_key(raster, &key, BLIT_RASTER_ICON_COLOUR, 0, NULL, glyph);
}

/* ADR 0211: one pen's plane of a Slate glyph -- WR_FG, WR_LINE or WR_MIX --
   as coverage, which the compositor tints with that pen. Kept beside the
   glyph cache, one entry per glyph and pen (the set is 35 glyphs), freed
   with the raster. */
int blit_raster_get_window_plane(BlitRaster *raster, uint32_t scalar, int plane,
                                 BlitRasterGlyph *glyph)
{
    unsigned index;
    unsigned char **pixels;
    scalar = blit_icon_scalar(scalar);    /* ADR 0243: the transition */
    if (!raster || !glyph || !blit_chrome_colour(scalar) || plane < WR_FG || plane > WR_MIX)
        return 0;
    index = (unsigned)blit_chrome_pen_index(scalar);
    pixels = &raster->window_planes[index][plane - WR_FG];
    if (!*pixels) {
        *pixels = calloc((size_t)raster->width, (size_t)raster->height);
        if (!*pixels) return 0;
        if (!blit_chrome_draw(scalar, plane, *pixels, raster->width, raster->width, raster->height)) {
            free(*pixels);
            *pixels = NULL;
            return 0;
        }
    }
    memset(glyph, 0, sizeof(*glyph));
    glyph->width = glyph->stride = raster->width;
    glyph->height = raster->height;
    glyph->baseline = raster->baseline;
    glyph->format = BLIT_RASTER_COVERAGE;
    glyph->pixels = *pixels;
    return 1;
}

/* ADR 0240: bold is the renderer's overstrike, the glyph again one pixel
   to the right with its last column dropped. A glyph whose ink already
   reaches its last column has no room for that: the overstrike lands on
   the soft edge and flattens it (Hack's full-width U+25CF became a D).
   Such a shape's bold form is the same glyph narrowed by area into one
   column less, so the overstrike brings it back to its own width and shape. Only shapes
   and symbols (arrows to the symbol blocks, U+2190-2BFF, and the bullets):
   text keeps the plain overstrike, whose stems stay whole pixels where a
   narrowed letter's would not (FreeType does not hint x). Cell geometry (box drawing, blocks, braille, Powerline, window
   chrome, bar corners) is meant to meet its neighbours, and Blit's icons
   span cells; they, colour glyphs and any glyph with room keep their
   regular form, so every other bold cell
   is exactly as before. */
#define RASTER_BOLD_BIT (1U << 23)
#define RASTER_BOLD_EDGE 64

static int bold_needs_room(const BlitRaster *raster, const BlitCellCluster *key,
                           const BlitRasterGlyph *g)
{
    uint32_t scalar = key->scalars[0];
    int y;
    if (!((scalar >= 0x2190 && scalar <= 0x2bff) || scalar == 0x2022 ||
          scalar == 0x2023 || scalar == 0x2043)) return 0;
    if (g->format != BLIT_RASTER_COVERAGE || g->width < 4 || g->ink_offset_x ||
        g->ink_offset_y || protected_geometry(scalar) || invisible_format(scalar) ||
        bar_corner(scalar) || blit_chrome_glyph(scalar) ||
        blit_icon_codepoint(scalar) || scalar == 0x270e) return 0;
    for (y = 0; y < g->height; ++y)
        if (g->pixels[y * g->stride + g->width - 1] >= RASTER_BOLD_EDGE) return 1;
    return 0;
}

static int raster_get_bold_key(BlitRaster *raster, const BlitCellCluster *lookup,
                               BlitRasterIconPen pen, int face, const BlitGlyphView *view,
                               BlitRasterGlyph *glyph)
{
    BlitRasterGlyph regular;
    RasterEntry made;
    int x, y, narrow;
    /* An installed codepoint never needs room (bold_needs_room), so the
       bold key below is never one whose view would matter. A selected
       face's is its own (Gitea #212: a symbols face is chosen for exactly
       the shapes that need room). */
    if (!raster_get_key(raster, lookup, pen, face, view, &regular)) return 0;
    if (!bold_needs_room(raster, lookup, &regular)) { *glyph = regular; return 1; }
    memset(&made, 0, sizeof(made));
    made.key = *lookup;
    made.key.scalars[0] |= RASTER_BOLD_BIT;
    made.key.scalars[0] |= (uint32_t)raster_face_effective(raster, lookup, face) << RASTER_FACE_SHIFT;
    if (cache_hit(raster, &made.key, glyph)) return 1;
    made.glyph = regular;
    made.pixels = calloc(1, (size_t)regular.stride * regular.height);
    if (!made.pixels) return 0;
    narrow = regular.width - 1;
    /* Narrowed by area: a shape has no stems to keep on whole pixels, and
       an outline drawn narrower leaned under light hinting. Read before
       cache_store: the regular entry may be the one it replaces. */
    for (y = 0; y < regular.height; ++y)
        for (x = 0; x < narrow; ++x) {
            /* Output column x covers source [x*w/n, (x+1)*w/n), in units of 1/n. */
            long from = (long)x * regular.width, to = (long)(x + 1) * regular.width, sum = 0, at;
            for (at = from / narrow; at < regular.width && at * narrow < to; ++at) {
                long lo = at * narrow > from ? at * narrow : from;
                long hi = (at + 1) * narrow < to ? (at + 1) * narrow : to;
                if (hi > lo) sum += (hi - lo) * regular.pixels[y * regular.stride + at];
            }
            made.pixels[y * regular.stride + x] = (unsigned char)((sum + regular.width / 2) / regular.width);
        }
    return cache_store(raster, &made, glyph);
}

int blit_raster_get_view(BlitRaster *raster, uint32_t scalar, int columns,
                         BlitRasterIconPen pen, int bold, int face, const BlitGlyphView *view,
                         BlitRasterGlyph *glyph)
{
    BlitCellCluster key;
    if (!raster || !glyph || pen < BLIT_RASTER_ICON_COLOUR || pen > BLIT_RASTER_ICON_WHITE ||
        face < 0 || face >= BLIT_RASTER_FACES ||
        !blit_cell_cluster_init(&key, scalar, NULL, 0, columns)) return 0;
    return bold ? raster_get_bold_key(raster, &key, pen, face, view, glyph) :
        raster_get_key(raster, &key, pen, face, view, glyph);
}

int blit_raster_get_styled(BlitRaster *raster, uint32_t scalar, int columns,
                           BlitRasterIconPen pen, int bold, BlitRasterGlyph *glyph)
{
    return blit_raster_get_view(raster, scalar, columns, pen, bold, 0, NULL, glyph);
}

int blit_raster_get(BlitRaster *raster, uint32_t scalar, int columns,
                    BlitRasterIconPen pen, BlitRasterGlyph *glyph)
{
    return blit_raster_get_view(raster, scalar, columns, pen, 0, 0, NULL, glyph);
}

size_t blit_raster_cached_bytes(const BlitRaster *raster)
{ return raster ? raster->bytes : 0; }
void blit_raster_cache_counts(const BlitRaster *raster, unsigned long long *hits,
                              unsigned long long *misses)
{
    *hits = raster ? raster->hits : 0;
    *misses = raster ? raster->misses : 0;
}
const BlitFontGrid *blit_raster_master(const BlitRaster *raster, int *crisp)
{
    if (!raster || !raster->master.height) return NULL;
    if (crisp) *crisp = raster->master_scale > 0;
    return &raster->master;
}

unsigned long blit_raster_render_count(const BlitRaster *raster)
{ return raster ? raster->renders : 0; }

static int attached_get(void *state, uint32_t scalar, int columns, int pen, int bold, int face,
                        const BlitGlyphView *view, BlitRasterGlyph *glyph)
{ return blit_raster_get_view((BlitRaster *)state, scalar, columns, (BlitRasterIconPen)pen, bold, face, view, glyph); }
static int attached_plane_get(void *state, uint32_t scalar, int plane,
                              BlitRasterGlyph *glyph)
{ return blit_raster_get_window_plane((BlitRaster *)state, scalar, plane, glyph); }
static void attached_free(void *state)
{ blit_raster_close((BlitRaster *)state); }
static int attached_cluster_get(void *state, const BlitCellCluster *key, int bold, int face,
                                const BlitGlyphView *view, BlitRasterGlyph *glyph)
{ return blit_raster_get_cluster_view((BlitRaster *)state, key, bold, face, view, glyph); }
static int attached_word_get(void *state, const struct BlitCellWord *word, int index, int bold,
                             BlitRasterGlyph *glyph, unsigned long long *serial)
{ return blit_raster_get_word((BlitRaster *)state, word, index, bold, glyph, serial); }
void blit_raster_attach(BlitFont *font, BlitRaster *raster)
{
    if (font->raster_state && font->raster_free)
        font->raster_free(font->raster_state);
    font->raster_state = raster;
    font->raster_get = raster ? attached_get : NULL;
    font->raster_cluster_get = raster ? attached_cluster_get : NULL;
    font->raster_plane_get = raster ? attached_plane_get : NULL;
    font->raster_free = raster ? attached_free : NULL;
    font->raster_blend = raster ? blit_raster_blend : NULL;
    font->raster_cell_width = raster ? raster->width : 0;
    font->raster_cell_height = raster ? raster->height : 0;
    font->raster_max_width = raster ? raster->width * 2 : 0;
    /* ADR 0241: a word's canvas may take a row above and below, never a
       column sideways: its ink is fitted inside its cells. No glyph leaves
       its cell sideways since the per-cell Arabic companion was retired
       (ADR 0243). */
    font->raster_max_height = raster ? raster->height * (raster->words ? 3 : 1) : 0;
    font->raster_ink_left = font->raster_ink_right = 0;
    font->raster_ink_top = font->raster_ink_bottom = raster && raster->words ? 1 : 0;
    font->raster_word_get = raster && raster->words ? attached_word_get : NULL;
}

/* ADR 0243 step 2, the Glyph Protocol's coverage query. The cell is asked
   the way the renderers draw it (blit_kms.c draw_cell_glyphs, draw_glyph and
   the Arabic word path), through the same calls, so the stack's order is
   only ever the one in raster_get_drawn. */
int blit_raster_cell_covers(const BlitFont *font, const BlitFont *wide,
                            uint32_t scalar, int columns, const BlitGlyphView *view)
{
    BlitRasterGlyph glyph;
    BlitCellCluster cell;
    if (!font || columns < 1 || columns > 2) return 0;
    /* Drawn as nothing, by design: no glyph of its own (Glyph Protocol
       §5.3 reports an emoji presentation selector asked alone as tofu). */
    if (invisible_format(scalar)) return 0;
    /* The wide PSF is chosen only for a glyph it has. */
    if (blit_font_cell_source(font, columns == 2 ? wide : NULL, scalar, 0) != font) return 1;
    if (font->raster_word_get && blit_cell_cluster_init(&cell, scalar, NULL, 0, columns)) {
        int kind = blit_cell_word_kind(&cell);
        if (kind != BLIT_WORD_NONE) {
            BlitCellWord word;
            unsigned long long serial;
            memset(&word, 0, sizeof(word));
            word.kind = kind;
            word.count = 1;
            word.cells[0] = cell;
            if (font->raster_word_get(font->raster_state, &word, 0, 0, &glyph, &serial)) return 1;
        }
    }
    /* A glyph the stack lacks is the PSF's: its own when it has one, its
       replacement otherwise. */
    if (font->raster_get && font->raster_blend &&
        font->raster_get(font->raster_state, scalar, columns, 0, 0, 0, view, &glyph) &&
        !glyph.fallback) return 1;
    return blit_font_has_glyph(font, scalar);
}

/* Exact rounded product/255 for two8-bit operands. Maximum intermediate is
   (65025+128)*257 <2^24; avoid six TCC integer divisions per coverage pixel.
   Macro keeps this bounded arithmetic inline with TCC (ADR0179). */
#define RASTER_MUL255(a, b) (((((a) * (b)) + 128U) * 257U) >> 16)
uint32_t blit_raster_blend(const BlitRasterGlyph *glyph, int x, int y,
                         uint32_t foreground, uint32_t background)
{
    const unsigned char *p;
    unsigned alpha, r, g, b;
    if (!glyph || !glyph->pixels || x < 0 || y < 0 || x >= glyph->width ||
        y >= glyph->height) return background;
    p = glyph->pixels + y * glyph->stride + x * (int)glyph->format;
    if (glyph->format == BLIT_RASTER_COVERAGE) {
        alpha = p[0];
        if (alpha == 0) return background & 0xffffffU;
        if (alpha == 255) return foreground & 0xffffffU;
        r = RASTER_MUL255((foreground >> 16) & 255, alpha);
        g = RASTER_MUL255((foreground >> 8) & 255, alpha);
        b = RASTER_MUL255(foreground & 255, alpha);
    } else if (glyph->format == BLIT_RASTER_RGBA_PREMULTIPLIED) {
        r = p[0]; g = p[1]; b = p[2]; alpha = p[3];
    } else return background;
    r += RASTER_MUL255((background >> 16) & 255, 255 - alpha);
    g += RASTER_MUL255((background >> 8) & 255, 255 - alpha);
    b += RASTER_MUL255(background & 255, 255 - alpha);
    return ((r > 255 ? 255 : r) << 16) |
        ((g > 255 ? 255 : g) << 8) | (b > 255 ? 255 : b);
}
#undef RASTER_MUL255
