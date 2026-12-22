#ifndef BLIT_TERMINAL_SCREEN_H
#define BLIT_TERMINAL_SCREEN_H

/* The terminal's screen: erase, scroll, scrollback, cursor, palette, OSC.
   Part of blit_server.c (ADR 0248). */

/* Both screens' row tables over a new surface's cells. */
static void surface_grid_init(BlitSurface *surface)
{
    int y;
    for (y = 0; y < BLIT_MAX_CELL_ROWS; ++y) {
        surface->rows[y].cells = surface->storage[y];
        surface->saved_rows[y].cells = surface->storage[BLIT_MAX_CELL_ROWS + y];
        surface->rows[y].capacity = surface->saved_rows[y].capacity = BLIT_MAX_CELL_COLS;
    }
}

static void surface_grid_release(BlitSurface *surface)
{
    int y;
    for (y = 0; y < BLIT_MAX_CELL_ROWS; ++y) {
        free(surface->rows[y].marks);
        free(surface->saved_rows[y].marks);
        surface->rows[y].marks = surface->saved_rows[y].marks = NULL;
    }
}

static void terminal_clear_active_screen(BlitSurface *surface)
{
    int y;

    for (y = 0; y < surface->height; ++y)
        blit_row_clear(&surface->rows[y], 0, surface->width);
    surface->damage_valid = 1;
    surface->damage_x = 0;
    surface->damage_y = 0;
    surface->damage_width = surface->width;
    surface->damage_height = surface->height;
}

static void terminal_alignment_test(BlitSurface *surface)
{
    int x;
    int y;
    terminal_clear_active_screen(surface);
    for (y = 0; y < surface->height; ++y) {
        for (x = 0; x < surface->width; ++x) {
            surface->rows[y].cells[x].codepoint = 'E';
        }
    }
    surface->cursor_x = 0;
    surface->cursor_y = 0;
    surface->cursor_visible = 1;
    surface->cursor_style = 1;
    surface->damage_valid = 1;
    surface->damage_x = 0;
    surface->damage_y = 0;
    surface->damage_width = surface->width;
    surface->damage_height = surface->height;
}

static void terminal_store_cursor(BlitSavedCursor *saved,
                                  BlitSession *session, BlitSurface *surface);
static void terminal_apply_cursor(const BlitSavedCursor *saved,
                                  BlitSession *session, BlitSurface *surface);
static void terminal_scrollback_show_live(BlitSurface *surface);
static void terminal_scrollback_show_offset(BlitSurface *surface, int view);

static void terminal_swap_screens(BlitSurface *surface)
{
    BlitRow shown[BLIT_MAX_CELL_ROWS];

    memcpy(shown, surface->rows, sizeof(shown));
    memcpy(surface->rows, surface->saved_rows, sizeof(shown));
    memcpy(surface->saved_rows, shown, sizeof(shown));
}

static void terminal_enter_alternate(BlitSession *session,
                                     BlitSurface *surface, int mode)
{
    terminal_scrollback_show_live(surface);
    if (session->terminal_alternate)
        return;
    if (mode == 1049)
        terminal_store_cursor(&session->terminal_alternate_saved_cursor,
                              session, surface);
    terminal_swap_screens(surface);
    session->terminal_saved_x = surface->cursor_x;
    session->terminal_saved_y = surface->cursor_y;
    session->terminal_alternate = 1;
    session->terminal_alternate_mode = mode;
    session->terminal_wrap_pending = 0;
    if (mode == 1047 || mode == 1049)
        terminal_clear_active_screen(surface);
}

static void terminal_leave_alternate(BlitSession *session,
                                     BlitSurface *surface)
{
    int mode;

    if (!session->terminal_alternate)
        return;
    mode = session->terminal_alternate_mode;
    if (mode == 1047)
        terminal_clear_active_screen(surface);
    terminal_swap_screens(surface);
    session->terminal_alternate = 0;
    session->terminal_alternate_mode = 0;
    session->terminal_wrap_pending = 0;
    if (mode == 1049 && session->terminal_alternate_saved_cursor.valid) {
        BlitSavedCursor *saved = &session->terminal_alternate_saved_cursor;
        terminal_apply_cursor(saved, session, surface);
        saved->valid = 0;
    }
    if (surface->cursor_x >= surface->width)
        surface->cursor_x = surface->width - 1;
    if (surface->cursor_y >= surface->height)
        surface->cursor_y = surface->height - 1;
    /* DECSC/DECRC save the autowrap mode, not its transient pending flag. */
    session->terminal_wrap_pending = 0;
    surface->damage_valid = 1;
    surface->damage_x = 0;
    surface->damage_y = 0;
    surface->damage_width = surface->width;
    surface->damage_height = surface->height;
}

static void terminal_clear_cell(BlitSurface *surface, int x, int y)
{
    static const BlitCell blank;
    BlitCell *cell;
    if (x < 0 || y < 0 || x >= surface->width || y >= surface->height)
        return;
    cell = &surface->rows[y].cells[x];
    if (memcmp(cell, &blank, sizeof(blank)) == 0)
        return;
    *cell = blank;
    mark_surface_damage(surface, x, y);
}

static int terminal_cell_matches(const BlitSession *session,
                                 const BlitSurface *surface, int x, int y,
                                 uint32_t codepoint, int cell_width)
{
    uint32_t attributes;
    uint32_t foreground;
    uint32_t background;
    uint32_t underline_color;

    if (session == NULL || surface == NULL || x < 0 || y < 0 ||
        x >= surface->width || y >= surface->height)
        return 0;
    if (surface->rows[y].cells[x].attributes & BLIT_ATTR_CONTINUATION)
        return 0;
    attributes = session->terminal_attributes |
        (cell_width == 2 ? BLIT_ATTR_WIDE : 0);
    foreground = session->terminal_foreground_set ?
        session->terminal_foreground + 1 : 0;
    background = session->terminal_background_set ?
        session->terminal_background + 1 : 0;
    underline_color = session->terminal_underline_color_set ?
        session->terminal_underline_color + 1 : 0;
    if (surface->rows[y].cells[x].codepoint != codepoint ||
        surface->rows[y].cells[x].foreground != foreground ||
        surface->rows[y].cells[x].background != background ||
        surface->rows[y].cells[x].underline_color != underline_color ||
        surface->rows[y].cells[x].attributes != attributes ||
        surface->rows[y].cells[x].link != session->terminal_link ||
        surface->rows[y].cells[x].combining_count != 0)
        return 0;
    if (cell_width == 2) {
        if (x + 1 >= surface->width ||
            surface->rows[y].cells[x + 1].codepoint != 0 ||
            surface->rows[y].cells[x + 1].combining_count != 0 ||
            surface->rows[y].cells[x + 1].foreground != 0 ||
            surface->rows[y].cells[x + 1].background != 0 ||
            surface->rows[y].cells[x + 1].underline_color != 0 ||
            surface->rows[y].cells[x + 1].attributes != BLIT_ATTR_CONTINUATION ||
            surface->rows[y].cells[x + 1].link != session->terminal_link)
            return 0;
    } else if (x + 1 < surface->width &&
               (surface->rows[y].cells[x].attributes & BLIT_ATTR_WIDE ||
                surface->rows[y].cells[x + 1].attributes & BLIT_ATTR_CONTINUATION)) {
        return 0;
    }
    return 1;
}

static void terminal_clear_wide_overlap(BlitSurface *surface, int x, int y)
{
    uint32_t attributes;

    if (surface == NULL || x < 0 || y < 0 ||
        x >= surface->width || y >= surface->height)
        return;
    attributes = surface->rows[y].cells[x].attributes;
    /* Issue #72. Clearing the *other* half of a wide glyph changes a cell
       the caller is not writing and therefore is not marking damaged -- it
       marks only its own target. A cell emptied with no damage is never
       repainted, so its pixels stay for as long as the surface lives. Mark it
       here, where the clearing happens, rather than asking every caller to
       remember a neighbour it did not know it touched. */
    if ((attributes & BLIT_ATTR_CONTINUATION) && x > 0) {
        terminal_clear_cell(surface, x - 1, y);
        mark_surface_damage(surface, x - 1, y);
    }
    if ((attributes & BLIT_ATTR_WIDE) && x + 1 < surface->width &&
        (surface->rows[y].cells[x + 1].attributes & BLIT_ATTR_CONTINUATION)) {
        terminal_clear_cell(surface, x + 1, y);
        mark_surface_damage(surface, x + 1, y);
    }
}

static void terminal_normalize_wide_row(BlitSurface *surface, int y)
{
    int x;

    if (surface == NULL || y < 0 || y >= surface->height)
        return;
    for (x = 0; x < surface->width; ++x) {
        uint32_t attributes = surface->rows[y].cells[x].attributes;
        if ((attributes & BLIT_ATTR_CONTINUATION) &&
            (x == 0 || !(surface->rows[y].cells[x - 1].attributes & BLIT_ATTR_WIDE)))
            terminal_clear_cell(surface, x, y);
        else if ((attributes & BLIT_ATTR_WIDE) &&
                 (x + 1 >= surface->width ||
                  !(surface->rows[y].cells[x + 1].attributes & BLIT_ATTR_CONTINUATION)))
            terminal_clear_cell(surface, x, y);
    }
}

/* The columns a horizontal operation may touch on this surface.
 *
 * Every operation that used to write 0 or surface->width - 1 asks here
 * instead. That is the whole of the margin change: the operations did not
 * learn about margins, they stopped assuming the line is the width. */
static int surface_line_start(const BlitSurface *surface)
{
    return surface->lrmm_enabled ? surface->left_margin : 0;
}

static int surface_line_end(const BlitSurface *surface)
{
    return surface->lrmm_enabled ? surface->right_margin : surface->width - 1;
}

/* True when the cursor is inside the horizontal margins. Operations that move
   to the left margin -- CR, line insertion, autowrap -- move to column zero
   instead when the cursor is outside them, which is what a VT does. */
static int surface_cursor_within_margins(const BlitSurface *surface)
{
    return !surface->lrmm_enabled ||
        (surface->cursor_x >= surface->left_margin &&
         surface->cursor_x <= surface->right_margin);
}

/* Gitea #85: a sixel is paint, not an object. Whatever is written into a
   cell -- a character, the same one again, an erase -- takes the place of
   the sixel's pixels in that cell, as on every sixel terminal (and in
   Hibr's own model of one). The pixels there become transparent, kept as
   an edit so a renderer refreshes only that rectangle. One written over
   entirely shows nothing and goes as any sixel does: scrolled off, or when
   the session's picture budget needs room (ADR 0226). Kitty pictures are
   placed objects and are not touched. */
static void terminal_sixel_punch(BlitSession *session, BlitSurface *surface,
                                 int column, int row, int cells)
{
    int i;
    int cw = session->terminal_cell_width > 0 ? session->terminal_cell_width : 8;
    int ch = session->terminal_cell_height > 0 ? session->terminal_cell_height : 16;
    int left = column * cw, top = row * ch, right = (column + cells) * cw, bottom = (row + 1) * ch;

    for (i = 0; i < session->graphics_count; ++i) {
        BlitGraphicsImage *image = session->graphics[i];
        int x0, y0, x1, y1, px, py, w, h, r;
        unsigned long long from;
        if (!image->used || !image->complete || !image->visible || image->pixels == NULL ||
            image->protocol[0] != 's' || strcmp(image->protocol, "sixel") != 0)
            continue;
        x0 = left > image->x ? left : image->x;
        y0 = top > image->y ? top : image->y;
        x1 = right < image->x + image->placement_width ? right : image->x + image->placement_width;
        y1 = bottom < image->y + image->placement_height ? bottom : image->y + image->placement_height;
        if (x1 <= x0 || y1 <= y0)
            continue;
        px = x0 - image->x + image->src_x;
        py = y0 - image->y + image->src_y;
        w = x1 - x0;
        h = y1 - y0;
        if (px < 0 || py < 0 || px + w > image->width || py + h > image->height)
            continue;
        for (r = 0; r < h; ++r)
            memset(image->pixels + ((size_t)(py + r) * (size_t)image->width + (size_t)px) * 4U, 0,
                   (size_t)w * 4U);
        image->opaque = 0;
        from = image->generation;
        image->generation = next_graphics_generation();
        if (image->edit_count == BLIT_GRAPHICS_EDIT_HISTORY) {
            memmove(image->edits, image->edits + 1,
                    sizeof(image->edits[0]) * (BLIT_GRAPHICS_EDIT_HISTORY - 1));
            --image->edit_count;
        }
        image->edits[image->edit_count].from = from;
        image->edits[image->edit_count].to = image->generation;
        image->edits[image->edit_count].x = px;
        image->edits[image->edit_count].y = py;
        image->edits[image->edit_count].width = w;
        image->edits[image->edit_count].height = h;
        ++image->edit_count;
        ++image->revision;
        mark_graphics_damage(surface, x0, y0, w, h, cw, ch);
    }
}

static void terminal_erase_cell(BlitSession *session, BlitSurface *surface,
                                int x, int y)
{
    terminal_clear_wide_overlap(surface, x, y);
    terminal_clear_cell(surface, x, y);
    if (x < 0 || y < 0 || x >= surface->width || y >= surface->height)
        return;
    if (session->graphics_count > 0)
        terminal_sixel_punch(session, surface, x, y, 1);
    /* The erase colour is a change of its own. terminal_clear_cell only
       damages a cell that was not already blank, so a blank cell erased to
       an explicit background was left undamaged: the screen kept what it
       showed -- the floor, or a picture under the text -- over a cell the
       model holds opaque, until a full repaint. */
    if (session->terminal_background_set) {
        surface->rows[y].cells[x].background = session->terminal_background + 1;
        mark_surface_damage(surface, x, y);
    }
}

/* Erase a run of cells on one row. `selective` is DECSED/DECSEL/DECSERA:
   a cell DECSCA has protected is left alone. */
static void terminal_erase_span(BlitSession *session, BlitSurface *surface,
                                int y, int from, int to, int selective)
{
    int x;

    if (from < 0) from = 0;
    if (to > surface->width - 1) to = surface->width - 1;
    for (x = from; x <= to; ++x) {
        if (selective && (surface->rows[y].cells[x].attributes & BLIT_ATTR_PROTECTED))
            continue;
        terminal_erase_cell(session, surface, x, y);
    }
}

static void scrollback_line_release(BlitRow *line)
{
    free(line->cells);
    free(line->marks);
    memset(line, 0, sizeof(*line));
}


static int scrollback_capture_row(BlitRow *line, const BlitSurface *surface, int row)
{
    if (line->capacity != surface->width) {
        scrollback_line_release(line);
        line->cells = (BlitCell *)malloc((size_t)surface->width * sizeof(*line->cells));
        if (line->cells == NULL)
            return 0;
        line->capacity = surface->width;
    }
    blit_row_copy(line, 0, &surface->rows[row], 0, surface->width);
    return 1;
}

static void terminal_scrollback_push(BlitSurface *surface, int row)
{
    int index;

    if (surface->scrollback_count < BLIT_MAX_SCROLLBACK_LINES) {
        index = (surface->scrollback_start + surface->scrollback_count) %
            BLIT_MAX_SCROLLBACK_LINES;
    } else {
        index = surface->scrollback_start;
    }
    if (!scrollback_capture_row(&surface->scrollback[index], surface, row))
        return;
    if (surface->scrollback_count < BLIT_MAX_SCROLLBACK_LINES)
        ++surface->scrollback_count;
    else
        surface->scrollback_start = (surface->scrollback_start + 1) %
            BLIT_MAX_SCROLLBACK_LINES;
    surface->scrollback_view = 0;
}

static void terminal_scrollback_release(BlitSurface *surface)
{
    int index;

    for (index = 0; index < BLIT_MAX_SCROLLBACK_LINES; ++index)
        scrollback_line_release(&surface->scrollback[index]);
    surface->scrollback_count = 0;
    surface->scrollback_start = 0;
    surface->scrollback_view = 0;
    surface->scrollback_view_active = 0;
    surface->scrollback_saved_cursor_visible = 0;
}


/* Move one graphics placement with the text rows that own it. A placement
   created by Kitty or sixel is cursor/page anchored; an API pixel frame is a
   scene object and deliberately remains at its absolute coordinate. When a
   scroll crosses the active page boundary, clip the destination and source
   rectangle together. A placement that leaves the page is retained as image
   data but is no longer visible. */
static int terminal_scroll_graphics_rect(const BlitGraphicsImage *image,
                                         int *x, int *y, int *width,
                                         int *height, int *src_y, int *src_h,
                                         int *visible, int anchored,
                                         int top, int bottom, int left,
                                         int right, int delta, int cw, int ch)
{
    int page_top = top * ch;
    int page_bottom = (bottom + 1) * ch;
    int page_left = left * cw;
    int page_right = (right + 1) * cw;
    int source_height;
    int old_height;
    int new_y;
    int clip_top;
    int clip_bottom;
    int cut;

    if (image == NULL || x == NULL || y == NULL || width == NULL ||
        height == NULL || src_y == NULL || src_h == NULL || visible == NULL ||
        !*visible || !anchored)
        return 0;
    /* A zero placement width/height means "the source rectangle's edge" in
       Kitty. Resolve that protocol shorthand before applying the scroll. */
    if (*width < 1) *width = image->width;
    if (*height < 1)
        *height = *src_h > 0 ? *src_h : image->height;
    if (*width < 1 || *height < 1 ||
        *x >= page_right || *x + *width <= page_left ||
        *y >= page_bottom || *y + *height <= page_top ||
        *y / ch < top || *y / ch > bottom)
        return 0;
    source_height = *src_h > 0 ? *src_h : image->height - *src_y;
    if (source_height < 1) return 0;
    old_height = *height;
    new_y = *y + delta * ch;
    clip_top = new_y < page_top ? page_top : new_y;
    clip_bottom = new_y + old_height > page_bottom ?
        page_bottom : new_y + old_height;
    if (clip_bottom <= clip_top) {
        *visible = 0;
        return 1;
    }
    if (clip_top > new_y) {
        cut = clip_top - new_y;
        *src_y += (int)((long long)cut * source_height / old_height);
    }
    if (clip_top > new_y || clip_bottom < new_y + old_height) {
        int kept = clip_bottom - clip_top;
        int source_kept = (int)((long long)kept * source_height / old_height);
        if (source_kept < 1) source_kept = 1;
        *src_h = source_kept;
        *height = kept;
    }
    *y = clip_top;
    return 1;
}

static void terminal_scroll_graphics(BlitSession *session,
                                     BlitSurface *surface, int top, int bottom,
                                     int left, int right, int delta)
{
    int image_index;
    int moved = 0;
    int cw = session->terminal_cell_width > 0 ?
        session->terminal_cell_width : 8;
    int ch = session->terminal_cell_height > 0 ?
        session->terminal_cell_height : 16;

    for (image_index = 0; image_index < session->graphics_count;
         ++image_index) {
        BlitGraphicsImage *image = session->graphics[image_index];
        int slot;
        int image_moved = 0;
        if (!image->used || !image->complete) continue;
        if (image->visible)
            image_moved |= terminal_scroll_graphics_rect(
                image, &image->x, &image->y, &image->placement_width,
                &image->placement_height, &image->src_y, &image->src_h,
                &image->visible, image->scroll_anchored, top, bottom, left,
                right, delta, cw, ch);
        for (slot = 0; slot < image->placement_capacity; ++slot) {
            BlitGraphicsPlacement *placement = &image->placements[slot];
            if (!placement->used) continue;
            image_moved |= terminal_scroll_graphics_rect(
                image, &placement->x, &placement->y, &placement->width,
                &placement->height, &placement->src_y, &placement->src_h,
                &placement->used, placement->scroll_anchored, top, bottom,
                left, right, delta, cw, ch);
        }
        if (image_moved) {
            ++image->revision;
            moved = 1;
            /* A sixel has no id a client can place again, so once it has
               scrolled off nothing can ever show it. Keeping it only held
               one of the eight slots for good (Gitea #85). */
            if (!image->visible && strcmp(image->protocol, "sixel") == 0)
                graphics_image_free(session, image, "sixel-scrolled-off");
        }
    }
    if (moved) mark_surface_full_damage(surface);
}


static void terminal_blank_cells(const BlitSession *session,
                                 BlitSurface *surface, int row, int from,
                                 int to)
{
    BlitCell blank = {0};
    int x;

    if (session != NULL && session->terminal_background_set)
        blank.background = session->terminal_background + 1;
    if (from < 0) from = 0;
    if (to > surface->width - 1) to = surface->width - 1;
    for (x = from; x <= to; ++x)
        surface->rows[row].cells[x] = blank;
}

/* The one row move: index and reverse index, SU, SD, IL and DL. Rows TOP to
   BOTTOM move COUNT rows, up (negative) or down, within columns LEFT to
   RIGHT; the rows left behind are blank in the erase colour. The whole width
   moves by the row table, a part of it cell by cell (issue #3). */
static void terminal_move_rows(BlitSession *session, BlitSurface *surface,
                               int top, int bottom, int left, int right,
                               int count)
{
    int distance = count < 0 ? -count : count;
    int step, y;

    if (distance == 0 || bottom < top) return;
    if (distance > bottom - top + 1) distance = bottom - top + 1;
    if (left <= 0 && right >= surface->width - 1) {
        for (step = 0; step < distance; ++step)
            blit_rows_rotate(surface->rows, top, bottom, count < 0 ? -1 : 1);
    } else if (count < 0) {
        for (y = top; y <= bottom - distance; ++y)
            blit_row_copy(&surface->rows[y], left, &surface->rows[y + distance], left, right - left + 1);
    } else {
        for (y = bottom; y >= top + distance; --y)
            blit_row_copy(&surface->rows[y], left, &surface->rows[y - distance], left, right - left + 1);
    }
    for (step = 0; step < distance; ++step)
        terminal_blank_cells(session, surface, count < 0 ? bottom - step : top + step, left, right);
    mark_surface_damage_rect(surface, left, top, right - left + 1, bottom - top + 1);
    terminal_scroll_graphics(session, surface, top, bottom, left, right, count);
}

static void terminal_scroll_up(BlitSession *session, BlitSurface *surface)
{
    int top = surface->scroll_top;
    int bottom = surface->scroll_bottom;
    int left = surface_line_start(surface);
    int right = surface_line_end(surface);

    if (surface->height < 1 || top < 0 || bottom >= surface->height ||
        top >= bottom)
        return;
    if (left <= 0 && right >= surface->width - 1 &&
        session != NULL && !session->terminal_alternate && top == 0 &&
        bottom == surface->height - 1)
        terminal_scrollback_push(surface, top);
    terminal_move_rows(session, surface, top, bottom, left, right, -1);
    surface->cursor_y = bottom;
}




static void terminal_scrollback_show_live(BlitSurface *surface)
{
    int row;

    if (surface == NULL || !surface->scrollback_view_active)
        return;
    terminal_swap_screens(surface);
    /* The view was drawn over the saved screen: it holds the live one. */
    for (row = 0; row < surface->height; ++row)
        blit_row_copy(&surface->saved_rows[row], 0, &surface->rows[row], 0, surface->width);
    surface->scrollback_view_active = 0;
    surface->scrollback_view = 0;
    surface->cursor_visible = surface->scrollback_saved_cursor_visible;
    surface->damage_valid = 1;
    surface->damage_x = 0;
    surface->damage_y = 0;
    surface->damage_width = surface->width;
    surface->damage_height = surface->height;
}

static void terminal_scrollback_show_offset(BlitSurface *surface, int view)
{
    int row;
    int start;

    if (view <= 0) {
        terminal_scrollback_show_live(surface);
        return;
    }
    if (view > surface->scrollback_count)
        view = surface->scrollback_count;
    if (view < 1)
        return;
    if (!surface->scrollback_view_active) {
        terminal_swap_screens(surface);
        surface->scrollback_view_active = 1;
        surface->scrollback_saved_cursor_visible = surface->cursor_visible;
        surface->cursor_visible = 0;
    }
    start = surface->scrollback_count - view;
    for (row = 0; row < surface->height; ++row) {
        int logical = start + row;
        const BlitRow *from = NULL;
        blit_row_clear(&surface->rows[row], 0, surface->width);
        if (logical < surface->scrollback_count)
            from = &surface->scrollback[(surface->scrollback_start + logical) %
                                        BLIT_MAX_SCROLLBACK_LINES];
        else if (logical - surface->scrollback_count < surface->height)
            from = &surface->saved_rows[logical - surface->scrollback_count];
        if (from != NULL)
            blit_row_copy(&surface->rows[row], 0, from, 0,
                          from->capacity < surface->width ? from->capacity : surface->width);
    }
    surface->scrollback_view = view;
    surface->damage_valid = 1;
    surface->damage_x = 0;
    surface->damage_y = 0;
    surface->damage_width = surface->width;
    surface->damage_height = surface->height;
}

static void terminal_index(BlitSession *session, BlitSurface *surface)
{
    if (surface->cursor_y < surface->scroll_bottom)
        ++surface->cursor_y;
    else if (surface->cursor_y == surface->scroll_bottom &&
             surface_cursor_within_margins(surface))
        terminal_scroll_up(session, surface);
    else if (surface->cursor_y < surface->height - 1)
        ++surface->cursor_y;
}

static void terminal_reverse_index(BlitSession *session, BlitSurface *surface)
{
    int top = surface->scroll_top;
    int bottom = surface->scroll_bottom;
    int left = surface_line_start(surface);
    int right = surface_line_end(surface);
    if (surface->cursor_y != top) {
        if (surface->cursor_y > 0) --surface->cursor_y;
        return;
    }
    if (top >= bottom || !surface_cursor_within_margins(surface)) return;
    terminal_move_rows(session, surface, top, bottom, left, right, 1);
}

static void terminal_reset_tabs(BlitSurface *surface)
{
    int x;
    memset(surface->tab_stops, 0, sizeof(surface->tab_stops));
    for (x = 0; x < BLIT_MAX_CELL_COLS; x += 8)
        surface->tab_stops[x] = 1;
}

static int terminal_next_tab(const BlitSurface *surface, int x)
{
    ++x;
    while (x < surface->width && !surface->tab_stops[x]) ++x;
    return x < surface->width ? x : surface->width - 1;
}

static int terminal_previous_tab(const BlitSurface *surface, int x)
{
    if (x >= surface->width) x = surface->width - 1;
    --x;
    while (x > 0 && !surface->tab_stops[x]) --x;
    return x > 0 || surface->tab_stops[0] ? x : 0;
}

static int terminal_number(const char **cursor, int *value)
{
    char *end;

    if (**cursor == ';') {
        *value = 0;
        return 1;
    }
    {
        /* A count past any screen is saturated, here, once: a parameter
           near INT_MAX added to a cursor overflowed it negative and the next
           character was written before its row (security review SR-5). No
           control means anything past 65535. */
        long number = strtol(*cursor, &end, 10);
        *value = number > 65535 || number < 0 ? 65535 : (int)number;
    }
    if (end == *cursor)
        return 0;
    *cursor = end;
    return 1;
}

static uint32_t terminal_ansi_palette(int index)
{
    /* xterm's sixteen: 0-7 normal, 8-15 bright. */
    static const uint32_t colors[16] = {
        0x000000U, 0xcd0000U, 0x00cd00U, 0xcdcd00U,
        0x0000eeU, 0xcd00cdU, 0x00cdcdU, 0xe5e5e5U,
        0x7f7f7fU, 0xff0000U, 0x00ff00U, 0xffff00U,
        0x5c5cffU, 0xff00ffU, 0x00ffffU, 0xffffffU
    };

    if (index < 0 || index > 15)
        return 0;
    return colors[index];
}

/* The colour of a 256-palette index: the sixteen ANSI colours, the 6x6x6
   cube, then the grey ramp. Extracted so the sixel colour registers can
   default to the same palette the text path uses rather than inventing a
   second rule (issue #10). */
static int terminal_indexed_colour(int index, uint32_t *colour)
{
    if (index < 0 || index > 255)
        return 0;
    if (index < 16) {
        *colour = terminal_ansi_palette(index);
        return 1;
    }
    if (index < 232) {
        int cube = index - 16;
        int r = cube / 36;
        int g = (cube / 6) % 6;
        int b = cube % 6;
        *colour = (uint32_t)((r ? 55 + r * 40 : 0) << 16) |
            (uint32_t)((g ? 55 + g * 40 : 0) << 8) |
            (uint32_t)(b ? 55 + b * 40 : 0);
        return 1;
    }
    {
        int shade = 8 + (index - 232) * 10;
        *colour = (uint32_t)(shade << 16) | (uint32_t)(shade << 8) |
            (uint32_t)shade;
    }
    return 1;
}

/* The VT340's sixteen default colour registers, as the percentages the
   hardware documents. A sixel stream may select a register it never defined
   and is entitled to the terminal's default; every one of these used to be
   white, so an image that defined some colours and relied on defaults for
   the rest rendered partly correct and partly as white blocks -- harder to
   diagnose than an outright failure, because the image did appear
   (issue #10). */
static uint32_t terminal_sixel_default_colour(int index)
{
    static const unsigned char percent[16][3] = {
        {  0,  0,  0 }, { 20, 20, 80 }, { 80, 13, 13 }, { 20, 80, 20 },
        { 80, 20, 80 }, { 20, 80, 80 }, { 80, 80, 20 }, { 53, 53, 53 },
        { 26, 26, 26 }, { 33, 33, 60 }, { 60, 26, 26 }, { 33, 60, 33 },
        { 60, 33, 60 }, { 33, 60, 60 }, { 60, 60, 33 }, { 80, 80, 80 }
    };
    uint32_t colour = 0;

    if (index >= 0 && index < 16)
        return ((uint32_t)(percent[index][0] * 255 / 100) << 16) |
            ((uint32_t)(percent[index][1] * 255 / 100) << 8) |
            (uint32_t)(percent[index][2] * 255 / 100);
    /* Beyond the sixteen the VT340 defines, the documented rule is the same
       256-colour palette the text path uses: a register nobody defined reads
       as the colour that index means everywhere else in this terminal. */
    if (terminal_indexed_colour(index, &colour))
        return colour;
    return 0;
}

/* DEC's HLS, which is the VT340's own colour model: Ph is a hue angle in
   degrees where 0 is blue, Pl is lightness and Ps saturation, both
   percentages. Rejecting the image for using it was the worst available
   outcome -- an approximate conversion is visibly fine (issue #9). */
static uint32_t terminal_sixel_hls_to_rgb(int hue, int lightness,
                                          int saturation)
{
    double h;
    double l;
    double sat;
    double chroma;
    double secondary;
    double match;
    double red = 0.0;
    double green = 0.0;
    double blue = 0.0;
    int sector;

    if (hue < 0) hue = 0;
    if (hue > 360) hue = hue % 360;
    if (lightness < 0) lightness = 0;
    if (lightness > 100) lightness = 100;
    if (saturation < 0) saturation = 0;
    if (saturation > 100) saturation = 100;
    /* DEC puts blue at 0 degrees where the conventional model puts red, so
       the angle is rotated before the usual conversion. */
    h = (double)((hue + 240) % 360);
    l = (double)lightness / 100.0;
    sat = (double)saturation / 100.0;
    chroma = (1.0 - (l * 2.0 - 1.0 < 0 ? -(l * 2.0 - 1.0) : l * 2.0 - 1.0)) *
        sat;
    sector = (int)(h / 60.0);
    secondary = chroma * (1.0 - ((h / 60.0 - (double)(sector / 2 * 2) - 1.0) <
                                 0 ? -(h / 60.0 - (double)(sector / 2 * 2) -
                                       1.0) : (h / 60.0 -
                                               (double)(sector / 2 * 2) -
                                               1.0)));
    match = l - chroma / 2.0;
    switch (sector) {
    case 0: red = chroma; green = secondary; break;
    case 1: red = secondary; green = chroma; break;
    case 2: green = chroma; blue = secondary; break;
    case 3: green = secondary; blue = chroma; break;
    case 4: red = secondary; blue = chroma; break;
    default: red = chroma; blue = secondary; break;
    }
    red += match;
    green += match;
    blue += match;
    if (red < 0.0) red = 0.0;
    if (green < 0.0) green = 0.0;
    if (blue < 0.0) blue = 0.0;
    if (red > 1.0) red = 1.0;
    if (green > 1.0) green = 1.0;
    if (blue > 1.0) blue = 1.0;
    return ((uint32_t)(red * 255.0 + 0.5) << 16) |
        ((uint32_t)(green * 255.0 + 0.5) << 8) |
        (uint32_t)(blue * 255.0 + 0.5);
}

static uint32_t terminal_dec_special(uint32_t codepoint)
{
    switch (codepoint) {
    case '`': return 0x25c6; /* diamond */
    case 'a': return 0x2592; /* checkerboard */
    case 'f': return 0x00b0; /* degree */
    case 'g': return 0x00b1; /* plus/minus */
    case 'j': return 0x2518; /* lower right corner */
    case 'k': return 0x2510; /* upper right corner */
    case 'l': return 0x250c; /* upper left corner */
    case 'm': return 0x2514; /* lower left corner */
    case 'n': return 0x253c; /* crossing lines */
    case 'q': return 0x2500; /* horizontal line */
    case 't': return 0x251c; /* left tee */
    case 'u': return 0x2524; /* right tee */
    case 'v': return 0x2534; /* bottom tee */
    case 'w': return 0x252c; /* top tee */
    case 'x': return 0x2502; /* vertical line */
    case 'y': return 0x2264; /* less-than-or-equal */
    case 'z': return 0x2265; /* greater-than-or-equal */
    case '{': return 0x03c0; /* pi */
    case '|': return 0x2260; /* not equal */
    case '}': return 0x00a3; /* pound */
    case '~': return 0x00b7; /* centered dot */
    default: return codepoint;
    }
}

static void terminal_write_reply(BlitSession *session, const char *reply)
{
    if (session != NULL && session->pty_fd >= 0 && reply != NULL)
        write(session->pty_fd, reply, strlen(reply));
}

/* Pointer lock, mode ?7701 (ADR 0198). A program asks for it and may only
   have it while its session has Blit's focus; otherwise it is refused, and
   the refusal is the same report a query would give, so the program always
   learns where it stands. */
static void terminal_set_pointer_lock(BlitSession *session, int enabled)
{
    if (!enabled) {
        if (session->terminal_pointer_lock)
            session->terminal_pointer_lock_reason = "program";
        session->terminal_pointer_lock = 0;
        session->terminal_pointer_lock_giveback = 1;
        return;
    }
    if (session->focused && !session->child_exited && session->pty_fd >= 0) {
        session->terminal_pointer_lock = 1;
        return;
    }
    session->terminal_pointer_lock = 0;
    ++session->terminal_pointer_lock_refusals;
    terminal_write_reply(session, "\033[?7701;2$y");
}

/* Blit takes the lock back: on a reset, focus leaving, or a program that has
   stopped reading. The program is told, unasked, so it can show its own
   pointer again; a program that gave it back itself is not. */
static void terminal_drop_pointer_lock(BlitSession *session, const char *reason)
{
    static const char notice[] = "\033[?7701;2$y";

    if (!session->terminal_pointer_lock)
        return;
    session->terminal_pointer_lock = 0;
    session->terminal_pointer_lock_reason = reason;
    session->terminal_pointer_lock_notice = session->pty_fd < 0 ||
        write(session->pty_fd, notice, sizeof(notice) - 1) !=
            (ssize_t)(sizeof(notice) - 1);
}

static BlitSavedCursor *terminal_saved_cursor(BlitSession *session)
{
    return &session->terminal_saved_cursor[session->terminal_alternate ? 1 : 0];
}

static void terminal_store_cursor(BlitSavedCursor *saved,
                                  BlitSession *session, BlitSurface *surface)
{
    saved->valid = 1;
    saved->x = surface->cursor_x;
    saved->y = surface->cursor_y;
    saved->foreground = session->terminal_foreground;
    saved->background = session->terminal_background;
    saved->attributes = session->terminal_attributes;
    saved->foreground_set = session->terminal_foreground_set;
    saved->background_set = session->terminal_background_set;
    saved->underline_color = session->terminal_underline_color;
    saved->underline_color_set = session->terminal_underline_color_set;
    memcpy(saved->charset_dec, session->terminal_charset_dec,
           sizeof(saved->charset_dec));
    saved->charset_gl = session->terminal_charset_gl;
    saved->origin_mode = session->terminal_origin_mode;
    saved->autowrap = session->terminal_autowrap;
}

static void terminal_apply_cursor(const BlitSavedCursor *saved,
                                  BlitSession *session, BlitSurface *surface)
{
    surface->cursor_x = saved->x;
    surface->cursor_y = saved->y;
    session->terminal_foreground = saved->foreground;
    session->terminal_background = saved->background;
    session->terminal_attributes = saved->attributes;
    session->terminal_foreground_set = saved->foreground_set;
    session->terminal_background_set = saved->background_set;
    session->terminal_underline_color = saved->underline_color;
    session->terminal_underline_color_set = saved->underline_color_set;
    memcpy(session->terminal_charset_dec, saved->charset_dec,
           sizeof(session->terminal_charset_dec));
    session->terminal_charset_gl = saved->charset_gl;
    session->terminal_origin_mode = saved->origin_mode;
    session->terminal_autowrap = saved->autowrap;
}

static void terminal_save_cursor(BlitSession *session, BlitSurface *surface)
{
    terminal_store_cursor(terminal_saved_cursor(session), session, surface);
}

static void terminal_restore_cursor(BlitSession *session, BlitSurface *surface)
{
    /* DECRC without a DECSC goes home, in the defaults. */
    static const BlitSavedCursor home = {.autowrap = 1};
    const BlitSavedCursor *saved = terminal_saved_cursor(session);

    terminal_apply_cursor(saved->valid ? saved : &home, session, surface);
    if (surface->cursor_x < 0) surface->cursor_x = 0;
    if (surface->cursor_y < 0) surface->cursor_y = 0;
    if (surface->cursor_x >= surface->width)
        surface->cursor_x = surface->width - 1;
    if (surface->cursor_y >= surface->height)
        surface->cursor_y = surface->height - 1;
    session->terminal_wrap_pending = 0;
    mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
}

static int terminal_colour_reply(const char *value, char *reply,
                                 size_t capacity)
{
    int index;

    if (value == NULL || strlen(value) != 7 || value[0] != '#')
        return 0;
    for (index = 1; index < 7; ++index) {
        char digit = value[index];
        if (!((digit >= '0' && digit <= '9') ||
              (digit >= 'a' && digit <= 'f') ||
              (digit >= 'A' && digit <= 'F')))
            return 0;
    }
    snprintf(reply, capacity, "rgb:%c%c%c%c/%c%c%c%c/%c%c%c%c",
             value[1], value[2], value[1], value[2],
             value[3], value[4], value[3], value[4],
             value[5], value[6], value[5], value[6]);
    return 1;
}

static int terminal_hex_digit(char digit)
{
    return (digit >= '0' && digit <= '9') ||
        (digit >= 'a' && digit <= 'f') || (digit >= 'A' && digit <= 'F');
}

/* OSC 10/11 carry either an X colour name of the form rgb:RRRR/GGGG/BBBB (the
   spelling xterm answers with, and the one a client that read our own reply
   will echo back) or a #rrggbb literal. Both normalize to #rrggbb, which is
   what the session stores and parse_color reads. */
static int terminal_colour_value(const char *value, char *out, size_t capacity)
{
    unsigned int component[3];
    int index;

    if (value == NULL || capacity < 8)
        return 0;
    if (value[0] == '#') {
        uint32_t parsed;
        if (!parse_color(value, &parsed))
            return 0;
        snprintf(out, capacity, "#%06x", (unsigned int)parsed);
        return 1;
    }
    if (strncmp(value, "rgb:", 4) != 0)
        return 0;
    value += 4;
    for (index = 0; index < 3; ++index) {
        char digits[5];
        int length = 0;
        while (length < 4 && terminal_hex_digit(value[length])) {
            digits[length] = value[length];
            ++length;
        }
        if (length == 0)
            return 0;
        digits[length] = '\0';
        /* A component may be 1 to 4 hex digits wide; scale it to 8 bits. */
        component[index] = (unsigned int)strtoul(digits, NULL, 16);
        if (length == 1) component[index] *= 0x11U;
        else if (length == 3) component[index] >>= 4;
        else if (length == 4) component[index] >>= 8;
        value += length;
        if (index < 2) {
            if (*value != '/')
                return 0;
            ++value;
        }
    }
    if (*value != '\0')
        return 0;
    snprintf(out, capacity, "#%02x%02x%02x", component[0] & 0xffU,
             component[1] & 0xffU, component[2] & 0xffU);
    return 1;
}

static int terminal_pointer_name_valid(const char *name, size_t length)
{
    size_t i;
    if (length == 0 || length >= 32) return 0;
    for (i = 0; i < length; ++i)
        if (!((name[i] >= 'a' && name[i] <= 'z') ||
              (name[i] >= '0' && name[i] <= '9') ||
              name[i] == '_' || name[i] == '-'))
            return 0;
    return 1;
}

static void terminal_pointer_push(BlitSession *session, const char *name,
                                  size_t length)
{
    if (session->terminal_pointer_depth == BLIT_POINTER_STACK_DEPTH) {
        memmove(session->terminal_pointer_stack[0],
                session->terminal_pointer_stack[1],
                sizeof(session->terminal_pointer_stack[0]) *
                    (BLIT_POINTER_STACK_DEPTH - 1));
        --session->terminal_pointer_depth;
    }
    memcpy(session->terminal_pointer_stack[session->terminal_pointer_depth],
           name, length);
    session->terminal_pointer_stack[session->terminal_pointer_depth][length] = '\0';
    ++session->terminal_pointer_depth;
}

/* OSC 22, kitty's pointer shapes: `name` or `=name` sets, empty resets,
   `>a,b` pushes, `<` pops, `?a,b` asks. The answer is written here, in the
   same pass as DA1's, so a program that asks before DA reads it first. */
static void terminal_apply_pointer_shape(BlitSession *session,
                                         const char *payload)
{
    char operation = payload[0];
    const char *cursor;
    if (operation == '\0') {
        session->terminal_pointer_depth = 0;
        return;
    }
    if (operation == '<') {
        if (session->terminal_pointer_depth > 0)
            --session->terminal_pointer_depth;
        return;
    }
    cursor = (operation == '=' || operation == '>' || operation == '?') ?
        payload + 1 : payload;
    if (operation == '?') {
        char reply[512];
        size_t used = (size_t)snprintf(reply, sizeof(reply), "\033]22;");
        int first = 1;
        while (*cursor != '\0') {
            const char *end = strchr(cursor, ',');
            size_t length = end != NULL ? (size_t)(end - cursor) : strlen(cursor);
            char name[32];
            const char *answer = "0";
            if (terminal_pointer_name_valid(cursor, length)) {
                memcpy(name, cursor, length);
                name[length] = '\0';
                if (!strcmp(name, "__current__"))
                    answer = session->terminal_pointer_depth > 0 ?
                        session->terminal_pointer_stack[
                            session->terminal_pointer_depth - 1] : "0";
                else if (!strcmp(name, "__default__") ||
                         !strcmp(name, "__grabbed__"))
                    answer = "default";
                else if (blit_pointer_name_shape(name) != -1)
                    answer = "1";
            }
            if (used + strlen(answer) + 4 < sizeof(reply))
                used += (size_t)snprintf(reply + used, sizeof(reply) - used,
                                         "%s%s", first ? "" : ",", answer);
            first = 0;
            if (end == NULL) break;
            cursor = end + 1;
        }
        snprintf(reply + used, sizeof(reply) - used, "\033\\");
        terminal_write_reply(session, reply);
        return;
    }
    while (*cursor != '\0') {
        const char *end = strchr(cursor, ',');
        size_t length = end != NULL ? (size_t)(end - cursor) : strlen(cursor);
        if (terminal_pointer_name_valid(cursor, length)) {
            if (operation != '>' && session->terminal_pointer_depth > 0)
                --session->terminal_pointer_depth;
            terminal_pointer_push(session, cursor, length);
        }
        if (end == NULL) break;
        cursor = end + 1;
    }
}

/* OSC 4: each `n;?` pair is answered with the colour palette index n is
   painted with, in the form and terminator of the OSC 10/11 replies. A set
   (`n;spec`) is read past and ignored: an index is resolved to its colour
   when text is written, so there is no palette to change (docs/terminal.md).
   A malformed pair ends the walk; the pairs before it have been answered. */
static void terminal_palette_query(BlitSession *session, const char *payload)
{
    const char *cursor = payload;

    while (*cursor != '\0') {
        const char *spec;
        const char *end;
        char *number_end;
        long index = strtol(cursor, &number_end, 10);
        if (number_end == cursor || *number_end != ';')
            return;
        spec = number_end + 1;
        end = strchr(spec, ';');
        if (end == NULL)
            end = spec + strlen(spec);
        if (end - spec == 1 && spec[0] == '?' && index >= 0 && index <= 255) {
            uint32_t colour;
            char hex[8];
            char value[32];
            char reply[64];
            terminal_indexed_colour((int)index, &colour);
            snprintf(hex, sizeof(hex), "#%06x", (unsigned)(colour & 0xffffffU));
            terminal_colour_reply(hex, value, sizeof(value));
            snprintf(reply, sizeof(reply), "\033]4;%ld;%s\033\\", index, value);
            terminal_write_reply(session, reply);
        }
        if (*end == '\0')
            return;
        cursor = end + 1;
    }
}

/* An OSC 52 set as the API reports it: `<selection>;<data>`, the selection
   zero or more of c p q s 0-7, the data base64 (A-Z a-z 0-9 + /, at most
   two `=` at its end, and no length one more than a multiple of four) or
   empty, which clears. Not a query (`?`), not cut short, and shorter than
   `capacity`. */
static int osc52_clipboard_valid(const char *payload, int cut_short,
                                 size_t capacity)
{
    const char *data = strchr(payload, ';');
    size_t length, padding = 0, i;

    if (cut_short || data == NULL || strlen(payload) >= capacity)
        return 0;
    for (i = 0; payload + i < data; ++i)
        if (strchr("cpqs01234567", payload[i]) == NULL)
            return 0;
    ++data;
    length = strlen(data);
    while (padding < length && data[length - 1 - padding] == '=')
        ++padding;
    if (padding > 2)
        return 0;
    for (i = 0; i < length - padding; ++i) {
        char c = data[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '+' || c == '/'))
            return 0;
    }
    if (padding > 0 ? length % 4 != 0 : length % 4 == 1)
        return 0;
    return 1;
}

static void terminal_apply_osc(BlitSession *session, BlitSurface *surface)
{
    char *separator;
    const char *payload;
    int command;

    if (session->terminal_string_type != ']')
        return;
    session->terminal_string[session->terminal_string_length] = '\0';
    separator = strchr(session->terminal_string, ';');
    if (separator == NULL)
        return;
    command = atoi(session->terminal_string);
    payload = separator + 1;
    if (command == 0 || command == 1 || command == 2) {
        size_t kept, last;
        size_t consumed;
        uint32_t codepoint;
        snprintf(session->terminal_title, sizeof(session->terminal_title),
                 "%s", payload);
        /* A title longer than the field is cut at a character boundary,
           never inside one: the API returns it as JSON text. */
        kept = strlen(session->terminal_title);
        if (kept < strlen(payload)) {
            last = kept;
            while (last > 0 && ((unsigned char)session->terminal_title[last - 1] & 0xc0) == 0x80)
                --last;
            if (last > 0 && (unsigned char)session->terminal_title[last - 1] >= 0xc0 &&
                !utf8_decode((const unsigned char *)session->terminal_title + last - 1,
                             kept - (last - 1), &consumed, &codepoint))
                session->terminal_title[last - 1] = '\0';
        }
    } else if (command == 22) {
        terminal_apply_pointer_shape(session, payload);
    } else if (command == 4) {
        terminal_palette_query(session, payload);
    } else if ((command == 10 || command == 11) &&
               strcmp(payload, "?") == 0) {
        char colour[32];
        const char *configured = command == 10 ?
            session->terminal_default_foreground :
            session->terminal_default_background;
        char reply[96];
        if (!terminal_colour_reply(configured, colour, sizeof(colour))) {
            /* No configured value still has a default, and it is the one
               the renderer paints with. Staying silent made a client guess,
               and Hibr's cn_opaque guesses wrong (Gitea #84). */
            char fallback[8];
            uint32_t effective = command == 10 ?
                session_default_foreground(session) :
                session_default_background(session);
            snprintf(fallback, sizeof(fallback), "#%06x",
                     (unsigned)(effective & 0xffffffU));
            terminal_colour_reply(fallback, colour, sizeof(colour));
        }
        snprintf(reply, sizeof(reply), "\033]%d;%s\033\\", command, colour);
        terminal_write_reply(session, reply);
    } else if (command == 10 || command == 11) {
        /* A set changes what every unstyled cell is painted with, so the
           whole surface has to be repainted, not just the cursor cell. */
        char normalized[8];
        if (terminal_colour_value(payload, normalized, sizeof(normalized))) {
            char *target = command == 10 ?
                session->terminal_default_foreground :
                session->terminal_default_background;
            size_t capacity = command == 10 ?
                sizeof(session->terminal_default_foreground) :
                sizeof(session->terminal_default_background);
            snprintf(target, capacity, "%s", normalized);
            if (surface != NULL)
                mark_surface_full_damage(surface);
        }
    } else if (command == 52) {
        /* Keep OSC 52 in Hibr's canonical selection;base64 form.  A query
           (selection;?) is deliberately not answered or treated as a set.
           Only that form is kept, whole (security review SR-23): anything
           else -- a byte outside the selection letters or the base64
           alphabet, a clipboard cut short, one longer than the API holds --
           is not stored and the clipboard stays as it was. */
        if (osc52_clipboard_valid(payload, session->terminal_string_overflow,
                                  sizeof(session->terminal_clipboard)))
            snprintf(session->terminal_clipboard,
                     sizeof(session->terminal_clipboard), "%s", payload);
    } else if (command == 9) {
        /* Hibr consumes the next notification as a raw OSC payload.  A
           numeric OSC 9 progress report is not a user notification. */
        const char *cursor = payload;
        while (*cursor >= '0' && *cursor <= '9') ++cursor;
        if (*cursor != ';')
            snprintf(session->terminal_notification,
                     sizeof(session->terminal_notification), "%s", payload);
    } else if (command == 777 && strncmp(payload, "notify;", 7) == 0) {
        snprintf(session->terminal_notification,
                 sizeof(session->terminal_notification), "%s", payload + 7);
    } else if (command == 8) {
        char *uri = strchr((char *)payload, ';');
        int index;
        if (uri == NULL || uri[1] == '\0') {
            session->terminal_link = 0;
            return;
        }
        ++uri;
        for (index = 0; index < session->terminal_link_count; ++index)
            if (strcmp(session->terminal_link_uris[index], uri) == 0) {
                session->terminal_link = (uint16_t)(index + 1);
                return;
            }
        if (session->terminal_link_count >= 32) {
            session->terminal_link = 0;
            return;
        }
        snprintf(session->terminal_link_uris[session->terminal_link_count],
                 sizeof(session->terminal_link_uris[0]), "%s", uri);
        ++session->terminal_link_count;
        session->terminal_link = (uint16_t)session->terminal_link_count;
    }
}

#endif
