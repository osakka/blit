/* The renderer gates' cells (ADR 0246). A gate keeps plain arrays, one per
   field, and changes them between frames; `gate_cells` says where they are,
   and every draw below loads them into rows as the server's grid holds them.
   Include after the renderer's source. */
#ifndef BLIT_GATE_GRID_H
#define BLIT_GATE_GRID_H

typedef struct {
    int stride;
    const uint32_t *codepoints, *foreground, *background, *underline_color, *attributes;
    const uint32_t *combining;          /* BLIT_MAX_COMBINING a cell */
    const unsigned char *combining_count;
} GateCells;

static GateCells gate_cells;

static BlitKmsSurfaceView *gate_load(const BlitKmsSurfaceView *drawn)
{
    static BlitRow *rows;
    static int row_count, column_count;
    BlitKmsSurfaceView *view = (BlitKmsSurfaceView *)drawn;
    const GateCells *from = &gate_cells;
    int x, y;
    if (view == NULL || from->codepoints == NULL) return view;
    if (view->rows > row_count || view->columns > column_count) {
        for (y = 0; y < row_count; ++y) { free(rows[y].cells); free(rows[y].marks); }
        free(rows);
        row_count = view->rows > row_count ? view->rows : row_count;
        column_count = view->columns > column_count ? view->columns : column_count;
        rows = (BlitRow *)calloc((size_t)row_count, sizeof(*rows));
        for (y = 0; rows != NULL && y < row_count; ++y) {
            rows[y].cells = (BlitCell *)calloc((size_t)column_count, sizeof(BlitCell));
            rows[y].capacity = column_count;
        }
    }
    for (y = 0; y < view->rows; ++y)
        for (x = 0; x < view->columns; ++x) {
            int i = y * from->stride + x;
            BlitCell *cell = &rows[y].cells[x];
            memset(cell, 0, sizeof(*cell));
            cell->codepoint = from->codepoints[i];
            if (from->foreground) cell->foreground = from->foreground[i];
            if (from->background) cell->background = from->background[i];
            if (from->underline_color) cell->underline_color = from->underline_color[i];
            if (from->attributes) cell->attributes = from->attributes[i];
            if (from->combining && from->combining_count)
                blit_row_set_marks(&rows[y], x, from->combining + i * BLIT_MAX_COMBINING,
                                   from->combining_count[i]);
        }
    view->grid = rows;
    return view;
}

#define draw_view(output, font, wide, view) draw_view(output, font, wide, gate_load(view))
#define kms_gles_compose(kms, output, view, ...) kms_gles_compose(kms, output, gate_load(view), __VA_ARGS__)
#define blit_kms_present(kms, view, ...) blit_kms_present(kms, gate_load(view), __VA_ARGS__)

#endif
