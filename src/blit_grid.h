#ifndef BLIT_GRID_H
#define BLIT_GRID_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "blit_cell_cluster.h"

/* The one cell store (ADR 0246): the live screen, the saved screen, the
   scrollback and the renderers' views are all rows of these. A field added
   here is cleared, copied, scrolled and saved with the rest.

   Colours are 0 for the session's default, else the colour plus one. */
typedef struct {
    uint32_t codepoint;
    uint32_t foreground;
    uint32_t background;
    uint32_t underline_color;
    uint32_t attributes;
    uint16_t link;
    unsigned char combining_count;
} BlitCell;

/* A row is reached through its table entry, so moving a row moves the entry
   and not the cells. `marks` is NULL until a cell of the row has a combining
   mark; only a cell's first combining_count marks mean anything. */
typedef uint32_t BlitMarks[BLIT_MAX_COMBINING];
typedef struct {
    BlitCell *cells;
    BlitMarks *marks;
    int capacity;
} BlitRow;

static const uint32_t *blit_row_marks(const BlitRow *row, int x)
{
    return row->cells[x].combining_count ? row->marks[x] : NULL;
}

static int blit_row_marks_ready(BlitRow *row)
{
    if (row->marks == NULL)
        row->marks = (BlitMarks *)malloc((size_t)row->capacity * sizeof(*row->marks));
    return row->marks != NULL;
}

/* A cell's marks, all of them. Without memory the cell keeps its base
   character and has none. */
static void blit_row_set_marks(BlitRow *row, int x, const uint32_t *marks, unsigned count)
{
    row->cells[x].combining_count = 0;
    if (count == 0 || count > BLIT_MAX_COMBINING || !blit_row_marks_ready(row)) return;
    memcpy(row->marks[x], marks, count * sizeof(uint32_t));
    row->cells[x].combining_count = (unsigned char)count;
}

/* One more mark on a cell that has room for it. */
static int blit_row_add_mark(BlitRow *row, int x, uint32_t mark)
{
    unsigned count = row->cells[x].combining_count;
    if (count >= BLIT_MAX_COMBINING || !blit_row_marks_ready(row)) return 0;
    row->marks[x][count] = mark;
    row->cells[x].combining_count = (unsigned char)(count + 1U);
    return 1;
}

static void blit_row_clear(BlitRow *row, int from, int count)
{
    if (count > 0) memset(row->cells + from, 0, (size_t)count * sizeof(BlitCell));
}

/* COUNT cells from SOURCE at FROM to DESTINATION at TO. The two may be the
   same row and the ranges may overlap. */
static void blit_row_copy(BlitRow *destination, int to, const BlitRow *source, int from, int count)
{
    int i;
    if (count <= 0) return;
    memmove(destination->cells + to, source->cells + from, (size_t)count * sizeof(BlitCell));
    if (source->marks == NULL) return;
    for (i = 0; i < count && destination->cells[to + i].combining_count == 0; ++i) {}
    if (i == count) return;
    if (blit_row_marks_ready(destination))
        memmove(destination->marks + to, source->marks + from, (size_t)count * sizeof(BlitMarks));
    else
        for (; i < count; ++i) destination->cells[to + i].combining_count = 0;
}

/* Rows TOP to BOTTOM move by one, up (-1) or down (1); the row that leaves
   one end comes back at the other, its cells as they were. */
static void blit_rows_rotate(BlitRow *rows, int top, int bottom, int direction)
{
    BlitRow moved;
    if (bottom <= top) return;
    if (direction < 0) {
        moved = rows[top];
        memmove(rows + top, rows + top + 1, (size_t)(bottom - top) * sizeof(*rows));
        rows[bottom] = moved;
    } else {
        moved = rows[bottom];
        memmove(rows + top + 1, rows + top, (size_t)(bottom - top) * sizeof(*rows));
        rows[top] = moved;
    }
}

#endif
