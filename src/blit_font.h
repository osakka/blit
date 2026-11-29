#ifndef BLIT_FONT_H
#define BLIT_FONT_H

#include <stddef.h>
#include <stdint.h>
#include "blit_cell_cluster.h"

struct BlitRasterGlyph;
struct BlitCellWord;            /* blit_cell_word.h (ADR 0241) */

/* ADR 0245 section 1: whose installed glyph sets a cell may draw. A
   session's view is the shipped sets, the system sets and its own uid's;
   NULL is the system view (shipped and system sets only), which is what
   anything drawn outside a session's cells gets. */
typedef struct BlitGlyphView {
    long uid;
} BlitGlyphView;

typedef struct BlitFont {
    unsigned char *data;
    size_t size;
    size_t glyph_offset;
    size_t glyph_bytes;
    size_t glyph_count;
    int width;
    int height;
    uint32_t *codepoints;
    uint32_t *row_cache;
    size_t row_cache_count;
    int ascii_glyph[256];
    struct BlitFontGlyphMap *unicode_map;
    size_t unicode_count;
    size_t unicode_capacity;
    struct BlitFontGlyphMap *unicode_lookup;
    size_t unicode_lookup_capacity;
    char path[256];
    /* Optional shared native-size rasterizer. Function pointers keep the PSF
       loader and standalone legacy KMS gates independent of FreeType. */
    void *raster_state;
    /* scalar, columns, the cell's icon pen (ADR 0221: BlitRasterIconPen),
       bold (ADR 0240), the view the cell is drawn in (ADR 0245; NULL: the
       system view), glyph. */
    /* ... and the cell's face (Gitea #212: a registry face's number, 0 the
       primary). */
    int (*raster_get)(void *, uint32_t, int, int, int, int, const BlitGlyphView *, struct BlitRasterGlyph *);
    int (*raster_cluster_get)(void *, const BlitCellCluster *, int, int, const BlitGlyphView *,
                              struct BlitRasterGlyph *);
    /* ADR 0211: one pen's plane of a Slate window glyph. */
    int (*raster_plane_get)(void *, uint32_t, int, struct BlitRasterGlyph *);
    /* ADR 0241: cell `index` (-1: whole) of a run shaped as a word, bold,
       glyph, the canvas's serial; NULL without a word face. */
    int (*raster_word_get)(void *, const struct BlitCellWord *, int, int,
                           struct BlitRasterGlyph *, unsigned long long *);
    void (*raster_free)(void *);
    uint32_t (*raster_blend)(const struct BlitRasterGlyph *, int, int,
                            uint32_t, uint32_t);
    int raster_cell_width, raster_cell_height;
    int raster_max_width, raster_max_height;
    /* Maximum ink outside the advance rectangle, in whole cells. */
    int raster_ink_left, raster_ink_right, raster_ink_top, raster_ink_bottom;
} BlitFont;

void blit_font_load(BlitFont *font);
/* Load the 16x16 font used for wide cells (ADR 0062). Returns 0 on success;
   a failure is not fatal and leaves wide cells on the primary font. */
int blit_font_load_wide(BlitFont *font);
int blit_font_load_path(BlitFont *font, const char *path);
void blit_font_free(BlitFont *font);
/* ADR 0195: the font list is discovered from the fonts root (see
   blit_font.c). blit_font_discover rescans; the other calls read the last
   scan, scanning once if none was made. */
const char *blit_font_root(void);
const char *blit_font_root_file(const char *name);
/* An outline text font: a .ttf or .otf file, or a directory of masters
   (ADR 0227). */
int blit_font_is_outline(const char *path);
void blit_font_discover(void);
/* ADR 0227: a pixel-grid font's design cell, in its own pixels: 8x16 for
   Spleen 8x16. */
typedef struct { int width, height; } BlitFontGrid;
/* Reads an outline font: 1 with its family name when it is a usable text
   font, else 0 with the reason. With grid, the font must also be drawn on a
   pixel grid, whose design cell it fills in (a master, ADR 0227); NULL asks
   nothing of it. Set by the native raster's owner; without one, outline
   files are listed as rejected. */
typedef int (*BlitFontOutlineInspector)(const char *path, char *family, size_t family_size,
                                        BlitFontGrid *grid, char *reason, size_t reason_size);
void blit_font_set_outline_inspector(BlitFontOutlineInspector inspector);
/* ADR 0227: a text font made of masters, a directory in text/. Each master
   is a pixel-grid font crisp at its design cell height and its multiples. */
#define BLIT_FONT_MAX_MASTERS 8
typedef struct { const char *path; BlitFontGrid grid; } BlitFontMaster;
/* The usable masters of the font at path, smallest design cell first; 0
   when path is not a font of masters. Paths stay valid until the next
   discovery. */
int blit_font_masters(const char *path, BlitFontMaster *masters, int capacity);
/* The one rule for which master draws a cell height (index into masters):
   1. the largest whose design height divides it (crisp); else
   2. the largest whose design height is below it (scaled); else
   3. the smallest. */
int blit_font_master_choose(const BlitFontMaster *masters, int count, int cell_height);
const char *blit_font_profile_title(int index);
int blit_font_profile_local(int index);
int blit_font_rejected_count(void);
const char *blit_font_rejected(int index, const char **reason);
int blit_font_profile_count(void);
const char *blit_font_profile_id(int index);
const char *blit_font_profile_path(int index);
int blit_font_profile_available(int index);
const char *blit_font_arabic_words_path(void);
const char *blit_font_profile_for_path(const char *path);
int blit_font_has_glyph(const BlitFont *font, uint32_t codepoint);
/* Pass wide only for a two-cell character. Prefer a real native outline or
   colour raster; retain the wide bitmap for genuinely unsupported scalars. */
const BlitFont *blit_font_cell_source(const BlitFont *font,
                                     const BlitFont *wide, uint32_t codepoint, int face);
size_t blit_font_glyph_index(const BlitFont *font, uint32_t codepoint);
uint32_t blit_font_glyph_row(const BlitFont *font, size_t glyph,
                             uint32_t codepoint, int row);
int blit_font_glyph_pixel(const BlitFont *font, size_t glyph,
                          uint32_t codepoint, int row, int column);
int blit_font_width(const BlitFont *font);
int blit_font_height(const BlitFont *font);
int blit_font_pixel(const BlitFont *font, uint32_t codepoint,
                    int row, int column);
/* ADR 0245: how often what the installed glyph sets draw has changed.
   src/blit_raster.c moves it on (blit_raster_installed_changed); every
   cache of drawn glyphs -- a raster's, the GLES atlas -- compares it. */
void blit_font_installed_changed(void);
unsigned long blit_font_installed_generation(void);
/* ADR 0245 section 1: may a cell in VIEW draw CODEPOINT? 0 only for a
   codepoint an installed set of a scope outside the view draws; such a
   cell is drawn as an uncovered codepoint is, and every cache of drawn
   glyphs keys it apart (the view is checked before the cache). The glyph
   store answers (blit_font_set_installed_visible); with none, 1. */
typedef int (*BlitFontInstalledVisible)(const BlitGlyphView *view, uint32_t codepoint);
void blit_font_set_installed_visible(BlitFontInstalledVisible visible);
int blit_font_installed_visible(const BlitGlyphView *view, uint32_t codepoint);

#endif
