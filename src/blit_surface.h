#ifndef BLIT_SURFACE_H
#define BLIT_SURFACE_H

/* A surface's cells outside the terminal: damage, snapshots, API cell updates.
   Part of blit_server.c (ADR 0248). */

/* A session's default colours come from DT_INK/DT_FACE (or
   BLIT_TERMINAL_FG/BG) and apply to every cell the application left
   unstyled. They were previously only used to answer OSC 10/11, so a client
   was told one colour and shown another. */
static uint32_t session_default_foreground(const BlitSession *session)
{
    uint32_t colour;

    if (session != NULL &&
        parse_color(session->terminal_default_foreground, &colour))
        return colour;
    return BLIT_DEFAULT_FOREGROUND;
}

static uint32_t session_default_background(const BlitSession *session)
{
    uint32_t colour;

    if (session != NULL &&
        parse_color(session->terminal_default_background, &colour))
        return colour;
    return 0;
}

static int utf8_decode(const unsigned char *text, size_t length,
                       size_t *consumed, uint32_t *codepoint)
{
    unsigned char first;
    uint32_t value;

    if (length == 0)
        return 0;
    first = text[0];
    if (first < 0x80) {
        *consumed = 1;
        *codepoint = first;
        return 1;
    }
    if (first >= 0xc2 && first <= 0xdf) {
        if (length < 2 || (text[1] & 0xc0) != 0x80)
            return 0;
        *consumed = 2;
        *codepoint = ((uint32_t)(first & 0x1f) << 6) |
            (text[1] & 0x3f);
        return 1;
    }
    if (first >= 0xe0 && first <= 0xef) {
        if (length < 3 || (text[1] & 0xc0) != 0x80 ||
            (text[2] & 0xc0) != 0x80 ||
            (first == 0xe0 && text[1] < 0xa0) ||
            (first == 0xed && text[1] >= 0xa0))
            return 0;
        value = ((uint32_t)(first & 0x0f) << 12) |
            ((uint32_t)(text[1] & 0x3f) << 6) | (text[2] & 0x3f);
        *consumed = 3;
        *codepoint = value;
        return 1;
    }
    if (first >= 0xf0 && first <= 0xf4) {
        if (length < 4 || (text[1] & 0xc0) != 0x80 ||
            (text[2] & 0xc0) != 0x80 || (text[3] & 0xc0) != 0x80 ||
            (first == 0xf0 && text[1] < 0x90) ||
            (first == 0xf4 && text[1] >= 0x90))
            return 0;
        value = ((uint32_t)(first & 0x07) << 18) |
            ((uint32_t)(text[1] & 0x3f) << 12) |
            ((uint32_t)(text[2] & 0x3f) << 6) | (text[3] & 0x3f);
        *consumed = 4;
        *codepoint = value;
        return 1;
    }
    return 0;
}

static int utf8_prefix_is_incomplete(const unsigned char *text, size_t length)
{
    size_t expected;
    size_t i;

    if (text == NULL || length == 0 || length >= 4)
        return 0;
    if (text[0] >= 0xc2 && text[0] <= 0xdf)
        expected = 2;
    else if (text[0] >= 0xe0 && text[0] <= 0xef)
        expected = 3;
    else if (text[0] >= 0xf0 && text[0] <= 0xf4)
        expected = 4;
    else
        return 0;
    if (length >= expected)
        return 0;
    for (i = 1; i < length; ++i)
        if ((text[i] & 0xc0) != 0x80)
            return 0;
    return 1;
}

static int unicode_cell_width(uint32_t codepoint)
{
    size_t low = 0;
    size_t high = BLIT_UNICODE_WIDTH_COUNT;

    if (codepoint < 0x20 ||
        (codepoint >= 0x7f && codepoint < 0xa0))
        return 0;
    if (codepoint < 0x0300)
        return 1;
    while (low < high) {
        size_t middle = (low + high) / 2;
        const BlitUnicodeWidthRange *range =
            &blit_unicode_width_table[middle];
        if (codepoint < range->first)
            high = middle;
        else if (codepoint > range->last)
            low = middle + 1;
        else
            return range->width;
    }
    return 1;
}

static int decode_text_cells(const char *text, uint32_t *codepoints,
                             unsigned char *widths, uint32_t *combining,
                             unsigned char *combining_counts, size_t *count,
                             int emoji_layout)
{
    size_t offset = 0;
    size_t length = strlen(text);

    *count = 0;
    while (offset < length) {
        size_t consumed;
        uint32_t codepoint;

        if (!utf8_decode((const unsigned char *)text + offset,
                         length - offset, &consumed, &codepoint))
            return 0;
        if (codepoint == '\n' || codepoint == '\r' || codepoint < 0x20 ||
            codepoint == 0x7f)
            return 0;
        {
            int width = unicode_cell_width(codepoint);
            if (emoji_layout && *count) {
                size_t last = *count - 1;
                unsigned node = blit_emoji_extend(codepoints[last],
                    &combining[last * BLIT_MAX_COMBINING], combining_counts[last], codepoint);
                if (node) {
                    combining[last * BLIT_MAX_COMBINING + combining_counts[last]++] = codepoint;
                    if (blit_emoji_nodes[node].terminal) widths[last] = 2;
                    offset += consumed;
                    continue;
                }
            }
            if (width == 0) {
                if (*count == 0 ||
                    combining_counts[*count - 1] >= BLIT_MAX_COMBINING)
                    return 0;
                combining[(*count - 1) * BLIT_MAX_COMBINING +
                          combining_counts[*count - 1]++] = codepoint;
            } else {
                if (*count >= BLIT_MAX_CELL_COLS || (width != 1 && width != 2))
                    return 0;
                codepoints[*count] = codepoint;
                widths[*count] = (unsigned char)width;
                combining_counts[*count] = 0;
                ++*count;
            }
        }
        offset += consumed;
    }
    return *count > 0;
}

static size_t utf8_encode(uint32_t codepoint, char output[5])
{
    if (codepoint < 0x80) {
        output[0] = (char)codepoint;
        output[1] = '\0';
        return 1;
    }
    if (codepoint < 0x800) {
        output[0] = (char)(0xc0 | (codepoint >> 6));
        output[1] = (char)(0x80 | (codepoint & 0x3f));
        output[2] = '\0';
        return 2;
    }
    if (codepoint < 0x10000) {
        output[0] = (char)(0xe0 | (codepoint >> 12));
        output[1] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        output[2] = (char)(0x80 | (codepoint & 0x3f));
        output[3] = '\0';
        return 3;
    }
    output[0] = (char)(0xf0 | (codepoint >> 18));
    output[1] = (char)(0x80 | ((codepoint >> 12) & 0x3f));
    output[2] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
    output[3] = (char)(0x80 | (codepoint & 0x3f));
    output[4] = '\0';
    return 4;
}

static BlitSurface *find_surface_id(BlitRuntime *runtime,
                                    unsigned long long surface_id)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        if (runtime->surfaces[i] != NULL && runtime->surfaces[i]->used &&
            runtime->surfaces[i]->id == surface_id)
            return runtime->surfaces[i];
    }
    return NULL;
}

static BlitSurface *find_surface(BlitRuntime *runtime, const char *path)
{
    const char *prefix = "/v1/surfaces/";
    const char *id;
    unsigned long long surface_id;

    if (strncmp(path, prefix, strlen(prefix)) != 0)
        return NULL;
    id = path + strlen(prefix);
    if (sscanf(id, "surface-%llu/cells", &surface_id) != 1)
        return NULL;
    return find_surface_id(runtime, surface_id);
}

static BlitSurface *find_surface_summary(BlitRuntime *runtime,
                                         const char *path)
{
    const char *prefix = "/v1/surfaces/";
    const char *id;
    unsigned long long surface_id;

    if (strncmp(path, prefix, strlen(prefix)) != 0)
        return NULL;
    id = path + strlen(prefix);
    if (sscanf(id, "surface-%llu/summary", &surface_id) != 1)
        return NULL;
    return find_surface_id(runtime, surface_id);
}

static BlitSurface *find_scrollback_surface(BlitRuntime *runtime,
                                            const char *path)
{
    const char *prefix = "/v1/surfaces/";
    const char *id;
    unsigned long long surface_id;

    if (strncmp(path, prefix, strlen(prefix)) != 0)
        return NULL;
    id = path + strlen(prefix);
    if (sscanf(id, "surface-%llu/scrollback", &surface_id) != 1)
        return NULL;
    if (strstr(id, "/scrollback") == NULL)
        return NULL;
    return find_surface_id(runtime, surface_id);
}

static int build_frame_plan(BlitRuntime *runtime, const char *json,
                            unsigned long long revision, BlitFramePlan *plan,
                            unsigned long long *conflict_revision)
{
    const char *cursor = json;
    int found = 0;

    memset(plan, 0, sizeof(*plan));
    plan->revision = revision;

    while ((cursor = strstr(cursor, "\"surface-")) != NULL) {
        char id[64];
        const char *end = strchr(cursor + 1, '"');
        size_t length;
        unsigned long long surface_id;
        BlitSurface *surface;

        if (end == NULL)
            return 0;
        length = (size_t)(end - (cursor + 1));
        if (length >= sizeof(id))
            return 0;
        memcpy(id, cursor + 1, length);
        id[length] = '\0';
        if (sscanf(id, "surface-%llu", &surface_id) != 1)
            return 0;
        surface = find_surface_id(runtime, surface_id);
        if (surface == NULL || plan->surface_count >= BLIT_MAX_FRAME_SURFACES)
            return 0;
        if (surface->revision != revision) {
            *conflict_revision = surface->revision;
            return -1;
        }
        plan->surfaces[plan->surface_count].surface_id = surface_id;
        plan->surfaces[plan->surface_count].surface_revision =
            surface->revision;
        plan->surfaces[plan->surface_count].damage_valid =
            surface->damage_valid;
        plan->surfaces[plan->surface_count].damage_x = surface->damage_x;
        plan->surfaces[plan->surface_count].damage_y = surface->damage_y;
        plan->surfaces[plan->surface_count].damage_width =
            surface->damage_width;
        plan->surfaces[plan->surface_count].damage_height =
            surface->damage_height;
        ++plan->surface_count;
        found = 1;
        cursor = end + 1;
    }
    return found;
}

static void mutation_receipt_json(const BlitSurface *surface, char *body,
                                  size_t capacity)
{
    snprintf(body, capacity, "{\"revision\":%llu,\"accepted\":true}",
             surface->revision);
}

static size_t cell_text_utf8(char *text, size_t capacity, uint32_t codepoint,
                             const uint32_t *combining,
                             unsigned combining_count)
{
    size_t used = 0;
    unsigned index;
    char glyph[5];
    size_t glyph_length;

    if (capacity == 0) return 0;
    glyph_length = utf8_encode(codepoint ? codepoint : ' ', glyph);
    if (glyph_length + 1 > capacity) return 0;
    memcpy(text + used, glyph, glyph_length);
    used += glyph_length;
    for (index = 0; index < combining_count && index < BLIT_MAX_COMBINING;
         ++index) {
        glyph_length = utf8_encode(combining[index], glyph);
        if (used + glyph_length + 1 > capacity) break;
        memcpy(text + used, glyph, glyph_length);
        used += glyph_length;
    }
    text[used] = '\0';
    return used;
}

static void surface_delta_json(const BlitSurface *surface, char *body,
                               size_t capacity)
{
    size_t used;

    snprintf(body, capacity,
             "{\"type\":\"surface_delta\",\"surface_id\":"
             "\"surface-%llu\",\"revision\":%llu,"
             "\"cursor\":{\"x\":%d,\"y\":%d,\"visible\":%s,"
             "\"style\":%d}",
             surface->id, surface->revision, surface->cursor_x,
             surface->cursor_y, surface->cursor_visible ? "true" : "false",
             surface->cursor_style);
    used = strlen(body);
    if (surface->damage_valid) {
        used += (size_t)snprintf(body + used, capacity - used,
                                 ",\"damage\":{\"x\":%d,\"y\":%d,"
                                 "\"width\":%d,\"height\":%d}",
                                 surface->damage_x, surface->damage_y,
                                 surface->damage_width, surface->damage_height);
    }
    snprintf(body + used, capacity - used, "}");
}

static int surface_snapshot_json(const BlitSurface *surface,
                                 const BlitSession *session, char *body,
                                 size_t capacity)
{
    size_t used;
    int x;
    int y;
    int first = 1;

    used = 0;
    if (!json_appendf(body, capacity, &used,
        "{\"id\":\"surface-%llu\",\"revision\":%llu,"
        "\"width\":%d,\"height\":%d,\"cursor\":{\"x\":%d,"
        "\"y\":%d,\"visible\":%s,\"style\":%d},\"cells\":[",
        surface->id, surface->revision, surface->width, surface->height,
        surface->cursor_x, surface->cursor_y,
        surface->cursor_visible ? "true" : "false", surface->cursor_style))
        return 0;
    for (y = 0; y < surface->height; ++y) {
        for (x = 0; x < surface->width; ++x) {
            char text[5 + BLIT_MAX_COMBINING * 4];
            char escaped[256];
            uint32_t codepoint = surface->rows[y].cells[x].codepoint;
            unsigned combining_count = surface->rows[y].cells[x].combining_count;
            uint32_t attributes = surface->rows[y].cells[x].attributes;
            uint16_t link = surface->rows[y].cells[x].link;
            int cell_width = (attributes & BLIT_ATTR_CONTINUATION) ? 0 :
                ((attributes & BLIT_ATTR_WIDE) ? 2 : 1);
            int styled = surface->rows[y].cells[x].foreground != 0 ||
                surface->rows[y].cells[x].background != 0 ||
                surface->rows[y].cells[x].underline_color != 0 || attributes != 0;

            if (codepoint == 0 && combining_count == 0 && !styled && link == 0)
                continue;
            cell_text_utf8(text, sizeof(text), codepoint,
                           blit_row_marks(&surface->rows[y], x), combining_count);
            json_escape(text, escaped, sizeof(escaped));
            if (!json_appendf(body, capacity, &used,
                "%s{\"x\":%d,\"y\":%d,\"width\":%d,\"text\":\"%s\"",
                first ? "" : ",", x, y, cell_width, escaped))
                return 0;
            first = 0;
            if (styled) {
                char shadow[24];
                uint32_t foreground = surface->rows[y].cells[x].foreground ?
                    surface->rows[y].cells[x].foreground - 1 :
                    session_default_foreground(session);
                uint32_t background = surface->rows[y].cells[x].background ?
                    surface->rows[y].cells[x].background - 1 :
                    session_default_background(session);
                shadow_name(attributes, shadow, sizeof(shadow));
                if (!json_appendf(body, capacity, &used,
                    ",\"style\":{\"foreground\":\"#%06x\","
                    "\"background\":\"#%06x\",\"bold\":%s,"
                    "\"dim\":%s,\"italic\":%s,\"underline\":%s,"
                    "\"blink\":%s,\"inverse\":%s,\"strike\":%s,"
                    "\"concealed\":%s,\"framed\":\"%s\",\"shadow\":\"%s\","
                    "\"icon_pen\":\"%s\",\"underline_color\":\"#%06x\"}",
                    (unsigned int)foreground, (unsigned int)background,
                    attributes & BLIT_ATTR_BOLD ? "true" : "false",
                    attributes & BLIT_ATTR_DIM ? "true" : "false",
                    attributes & BLIT_ATTR_ITALIC ? "true" : "false",
                    attributes & BLIT_ATTR_UNDERLINE ? "true" : "false",
                    attributes & BLIT_ATTR_BLINK ? "true" : "false",
                    attributes & BLIT_ATTR_INVERSE ? "true" : "false",
                    attributes & BLIT_ATTR_STRIKE ? "true" : "false",
                    attributes & BLIT_ATTR_CONCEAL ? "true" : "false",
                    framed_name(attributes), shadow,
                    blit_icon_pen_names[BLIT_ICON_PEN(attributes)],
                    (unsigned int)(surface->rows[y].cells[x].underline_color ?
                        surface->rows[y].cells[x].underline_color - 1 : 0)))
                    return 0;
                /* Gitea #212: the cell's face, where it is not the primary. */
                if (BLIT_ATTR_FACE(attributes)) {
                    used -= 1;   /* inside the style object */
                    if (!json_appendf(body, capacity, &used, ",\"face\":%u}",
                                      (unsigned)BLIT_ATTR_FACE(attributes)))
                        return 0;
                }
            }
            if (link != 0 && session != NULL && link <= session->terminal_link_count) {
                char escaped_link[512];
                json_escape(session->terminal_link_uris[link - 1],
                            escaped_link, sizeof(escaped_link));
                if (!json_appendf(body, capacity, &used,
                                  ",\"link\":\"%s\"", escaped_link))
                    return 0;
            }
            if (!json_appendf(body, capacity, &used, "}"))
                return 0;
        }
    }
    if (!json_appendf(body, capacity, &used, "]}"))
        return 0;
    return 1;
}

static void surface_summary_json(const BlitSurface *surface,
                                 const BlitSession *session, char *body,
                                 size_t capacity)
{
    int x;
    int y;
    int non_empty = 0;
    int codepoint_cells = 0;
    int printable_cells = 0;
    int graphics = 0;

    for (y = 0; y < surface->height; ++y)
        for (x = 0; x < surface->width; ++x)
            if (surface->rows[y].cells[x].codepoint != 0)
                ++codepoint_cells;
    for (y = 0; y < surface->height; ++y)
        for (x = 0; x < surface->width; ++x)
            if (surface->rows[y].cells[x].codepoint >= 0x20 &&
                surface->rows[y].cells[x].codepoint != 0x7f)
                ++printable_cells;
    for (y = 0; y < surface->height; ++y)
        for (x = 0; x < surface->width; ++x)
            if (surface->rows[y].cells[x].codepoint != 0 ||
                surface->rows[y].cells[x].combining_count != 0 ||
                surface->rows[y].cells[x].attributes != 0 ||
                surface->rows[y].cells[x].foreground != 0 ||
                surface->rows[y].cells[x].background != 0 ||
                surface->rows[y].cells[x].underline_color != 0 ||
                surface->rows[y].cells[x].link != 0)
                ++non_empty;
    if (session != NULL)
        for (x = 0; x < session->graphics_count; ++x)
            if (session->graphics[x]->used && session->graphics[x]->complete &&
                blit_graphics_shown(session->graphics[x]))
                ++graphics;
    snprintf(body, capacity,
             "{\"id\":\"surface-%llu\",\"revision\":%llu,"
             "\"width\":%d,\"height\":%d,\"non_empty_cells\":%d,"
             "\"codepoint_cells\":%d,\"printable_cells\":%d,"
             "\"cursor\":{\"x\":%d,\"y\":%d,\"visible\":%s,"
             "\"style\":%d},\"graphics_images\":%d,"
             "\"frame_open\":%s,"
             "\"damage\":{\"valid\":%s,\"x\":%d,\"y\":%d,"
             "\"width\":%d,\"height\":%d}}",
             surface->id, surface->revision, surface->width, surface->height,
             non_empty, codepoint_cells, printable_cells,
             surface->cursor_x, surface->cursor_y,
             surface->cursor_visible ? "true" : "false", surface->cursor_style,
             graphics,
             /* A client that coalesces frames needs to see that its last
                request closed the frame; an open frame withholds the surface
                from the renderer and is otherwise invisible. */
             surface->frame_open ? "true" : "false",
             surface->damage_valid ? "true" : "false",
             surface->damage_x, surface->damage_y, surface->damage_width,
             surface->damage_height);
}

static void surface_scrollback_json(const BlitSurface *surface, char *body,
                                    size_t capacity)
{
    size_t used;
    int line_index;
    int first = 1;

    used = (size_t)snprintf(body, capacity,
                            "{\"id\":\"surface-%llu\","
                            "\"count\":%d,\"view\":%d,\"lines\":[",
                            surface->id, surface->scrollback_count,
                            surface->scrollback_view);
    for (line_index = 0; line_index < surface->scrollback_count;
         ++line_index) {
        int index = (surface->scrollback_start + line_index) %
            BLIT_MAX_SCROLLBACK_LINES;
        const BlitRow *line = &surface->scrollback[index];
        int last = line->capacity;
        int column;
        char text[32768];
        char escaped[65536];
        size_t text_used = 0;

        while (last > 0 && line->cells[last - 1].codepoint == 0) --last;
        for (column = 0; column < last && text_used + 5 < sizeof(text);
             ++column) {
            char cell_text[5 + BLIT_MAX_COMBINING * 4];
            size_t cell_length = cell_text_utf8(
                cell_text, sizeof(cell_text), line->cells[column].codepoint,
                blit_row_marks(line, column),
                line->cells[column].combining_count);
            if (text_used + cell_length + 1 >= sizeof(text)) break;
            memcpy(text + text_used, cell_text, cell_length);
            text_used += cell_length;
        }
        text[text_used] = '\0';
        json_escape(text, escaped, sizeof(escaped));
        used += (size_t)snprintf(body + used, capacity - used,
                                 "%s{\"index\":%d,\"width\":%d,"
                                 "\"text\":\"%s\"}",
                                 first ? "" : ",", line_index, line->capacity,
                                 escaped);
        first = 0;
    }
    snprintf(body + used, capacity - used, "]}");
}

static void mark_surface_area(BlitSurface *surface, int x, int y, int width, int height)
{
    blit_damage_include(&surface->damage_valid, &surface->damage_x,
                        &surface->damage_y, &surface->damage_width,
                        &surface->damage_height, x, y, width, height);
    surface->damage_marked += (unsigned long long)width * (unsigned long long)height;
}

static void mark_surface_damage(BlitSurface *surface, int x, int y)
{
    mark_surface_area(surface, x, y, 1, 1);
}

static void mark_surface_damage_width(BlitSurface *surface, int x, int y,
                                      int width)
{
    mark_surface_area(surface, x, y, width > 0 ? width : 1, 1);
}

static void mark_surface_full_damage(BlitSurface *surface)
{
    surface->damage_valid = 1;
    surface->damage_x = 0;
    surface->damage_y = 0;
    surface->damage_width = surface->width;
    surface->damage_height = surface->height;
    surface->damage_marked = (unsigned long long)surface->width *
        (unsigned long long)surface->height;
}

static void mark_surface_damage_rect(BlitSurface *surface, int x, int y,
                                     int width, int height)
{
    int right;
    int bottom;

    if (surface == NULL || width <= 0 || height <= 0)
        return;
    right = x + width;
    bottom = y + height;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (right > surface->width) right = surface->width;
    if (bottom > surface->height) bottom = surface->height;
    if (x >= right || y >= bottom)
        return;
    mark_surface_area(surface, x, y, right - x, bottom - y);
}

/* A frame drew the surface's damage: counted, and cleared. A cell marked twice
   counts twice, so the changed cells are never understated. */
static void consume_surface_damage(BlitRuntime *runtime, BlitSurface *surface)
{
    unsigned long long whole = (unsigned long long)surface->width * (unsigned long long)surface->height;
    unsigned long long covered = (unsigned long long)surface->damage_width *
        (unsigned long long)surface->damage_height;
    unsigned long long changed = surface->damage_marked < covered ? surface->damage_marked : covered;
    if (surface->damage_valid) {
        ++runtime->diagnostic_damage_frames;
        runtime->diagnostic_damage_cells_covered += covered;
        runtime->diagnostic_damage_cells_changed += changed;
        if (covered * 4 >= whole && changed * 4 < covered)
            ++runtime->diagnostic_damage_frames_spread;
    }
    surface->damage_valid = 0;
    surface->damage_marked = 0;
}

static BlitCursorDrawn cursor_drawn(const BlitSurface *surface, int x, int y,
                                    int visible, int style)
{
    BlitCursorDrawn drawn = {0};
    uint32_t attributes;
    if (!visible || x < 0 || y < 0 || y >= surface->height || surface->width < 1)
        return drawn;
    if (x >= surface->width) x = surface->width - 1;
    attributes = surface->rows[y].cells[x].attributes;
    if ((attributes & BLIT_ATTR_CONTINUATION) && x > 0)
        attributes = surface->rows[y].cells[--x].attributes;
    drawn.visible = 1;
    drawn.x = x; drawn.y = y;
    drawn.cells = (attributes & BLIT_ATTR_WIDE) ? 2 : 1;
    drawn.style = style;
    return drawn;
}

/* Called where a change to the surface ends: the cells the last frame's
   cursor covers and the ones it covers now are damage if it moved, changed or
   was hidden or shown. No command marks the cursor itself, and one that stays
   hidden, as Hibr's does while it paints, is no damage at all. */
static void settle_cursor_damage(BlitSurface *surface)
{
    const BlitCursorDrawn *was = &surface->cursor_presented;
    BlitCursorDrawn now = cursor_drawn(surface, surface->cursor_x, surface->cursor_y,
                                       surface->cursor_visible, surface->cursor_style);
    if (now.visible == was->visible && now.x == was->x && now.y == was->y &&
        now.cells == was->cells && now.style == was->style)
        return;
    if (was->visible)
        mark_surface_damage_rect(surface, was->x, was->y, was->cells, 1);
    if (now.visible)
        mark_surface_damage_rect(surface, now.x, now.y, now.cells, 1);
}

static void mark_graphics_damage(BlitSurface *surface, int x, int y,
                                 int width, int height, int cell_width,
                                 int cell_height)
{
    int pixel_right;
    int pixel_bottom;
    int cell_x;
    int cell_y;
    int cell_right;
    int cell_bottom;

    if (surface == NULL || width <= 0 || height <= 0 || cell_width < 1 ||
        cell_height < 1)
        return;
    pixel_right = x + width;
    pixel_bottom = y + height;
    x = x < 0 ? 0 : x;
    y = y < 0 ? 0 : y;
    if (pixel_right <= 0 || pixel_bottom <= 0)
        return;
    cell_x = x / cell_width;
    cell_y = y / cell_height;
    cell_right = (pixel_right + cell_width - 1) / cell_width;
    cell_bottom = (pixel_bottom + cell_height - 1) / cell_height;
    mark_surface_damage_rect(surface, cell_x, cell_y,
                              cell_right - cell_x, cell_bottom - cell_y);
}

/* Wake the existing surface scheduler with current placement coverage. The
   shared last-composed scene delta adds any old/revealed coverage before
   either renderer runs; never acknowledge that snapshot at protocol time. */
static void mark_graphics_image_damage(BlitSurface *surface,
                                       const BlitGraphicsImage *image,
                                       int cell_width, int cell_height)
{
    static BlitGraphicsDrawList list;
    BlitGraphicsImage *one = (BlitGraphicsImage *)image;
    BlitGraphicsDraw *draws;
    int i;
    int count = blit_graphics_collect(&one, 1, &list);
    draws = list.draws;
    for (i = 0; i < count; ++i)
        mark_graphics_damage(surface, draws[i].x, draws[i].y,
            draws[i].width, draws[i].height, cell_width, cell_height);
    /* Offscreen/unplaced changes still need scene identity acknowledgement. */
    if (!surface->damage_valid) mark_surface_damage(surface, 0, 0);
}

/* ADR 0200: only the cells an edited rectangle of the image (x, y, w, h in
   its own pixels) lands on, through each placement's source rectangle and
   scale, rounded out to whole pixels. */
static void mark_graphics_rect_damage(BlitSurface *surface,
                                      const BlitGraphicsImage *image,
                                      int x, int y, int w, int h,
                                      int cell_width, int cell_height)
{
    static BlitGraphicsDrawList list;
    BlitGraphicsImage *one = (BlitGraphicsImage *)image;
    BlitGraphicsDraw *draws;
    int i;
    int count = blit_graphics_collect(&one, 1, &list);
    draws = list.draws;
    for (i = 0; i < count; ++i) {
        const BlitGraphicsDraw *d = &draws[i];
        int x0 = x > d->src_x ? x : d->src_x;
        int y0 = y > d->src_y ? y : d->src_y;
        int x1 = x + w < d->src_x + d->src_w ? x + w : d->src_x + d->src_w;
        int y1 = y + h < d->src_y + d->src_h ? y + h : d->src_y + d->src_h;
        long long left, top, right, bottom;
        if (x1 <= x0 || y1 <= y0 || d->src_w <= 0 || d->src_h <= 0) continue;
        left = d->x + (long long)(x0 - d->src_x) * d->width / d->src_w;
        top = d->y + (long long)(y0 - d->src_y) * d->height / d->src_h;
        right = d->x + ((long long)(x1 - d->src_x) * d->width + d->src_w - 1) / d->src_w;
        bottom = d->y + ((long long)(y1 - d->src_y) * d->height + d->src_h - 1) / d->src_h;
        mark_graphics_damage(surface, (int)left, (int)top, (int)(right - left),
                             (int)(bottom - top), cell_width, cell_height);
    }
    if (!surface->damage_valid) mark_surface_damage(surface, 0, 0);
}

/* Issue #48. A cell's colours and attributes belong under `style`, and this
   parser finds keys by search, so a cell that carried them at the top level
   was accepted with 200 and no style applied. The schema says
   additionalProperties is false for a cell, so that spelling was never valid
   -- it was silently ignored, which is how render_state_agreement_gate came
   to assert that blank cells were black on a screen that was already black
   for its whole life. Returns the offending key so the refusal can name it. */
static const char *cell_misplaced_style_key(const char *cell_json)
{
    static const char *const style_keys[] = {
        "foreground", "background", "underline_color", "bold", "dim",
        "italic", "underline", "blink", "inverse", "strike", "concealed",
        "framed", "shadow", "icon_pen", "face"
    };
    size_t i;

    /* With a style object present the keys found by search are its own. */
    if (json_key_cursor(cell_json, "style") != NULL)
        return NULL;
    for (i = 0; i < sizeof(style_keys) / sizeof(style_keys[0]); ++i)
        if (json_key_cursor(cell_json, style_keys[i]) != NULL)
            return style_keys[i];
    return NULL;
}

/* Copy the balanced JSON object that starts at or after `cursor` into `out`.
 *
 * The request parsers in this file find keys by searching forward, which is
 * fine for a flat object and wrong for a nested one: a search started inside
 * a sub-object happily finds a key that comes after the sub-object closes, so
 * {"configuration":{},"enabled":true} would read as an enabled device. A
 * configuration object is written, not just read, so its boundary has to be
 * real. Returns 0 when there is no balanced object or it does not fit. */
/* One member of a JSON object: its key and the text of its value. Returns the
   cursor to continue from, or NULL at the end of the object. The repo has no
   JSON parser and does not need one; the document's shape is Blit's own and
   one level of nesting per class is all of it. */
static const char *json_next_member(const char *cursor, char *key,
                                    size_t key_capacity, char *value,
                                    size_t value_capacity)
{
    size_t used = 0;
    int depth = 0;

    if (cursor == NULL || key_capacity == 0 || value_capacity == 0)
        return NULL;
    key[0] = '\0';
    value[0] = '\0';
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' ||
           *cursor == '\r' || *cursor == ',' || *cursor == '{')
        ++cursor;
    if (*cursor != '"')
        return NULL;
    ++cursor;
    while (*cursor != '\0' && *cursor != '"') {
        if (used + 1 >= key_capacity)
            return NULL;
        key[used++] = *cursor++;
    }
    if (*cursor != '"')
        return NULL;
    key[used] = '\0';
    ++cursor;
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' ||
           *cursor == '\r')
        ++cursor;
    if (*cursor != ':')
        return NULL;
    ++cursor;
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' ||
           *cursor == '\r')
        ++cursor;
    used = 0;
    for (; *cursor != '\0'; ++cursor) {
        if (used + 2 >= value_capacity)
            return NULL;
        if (*cursor == '"') {
            value[used++] = *cursor++;
            while (*cursor != '\0' && *cursor != '"') {
                if (used + 3 >= value_capacity)
                    return NULL;
                value[used++] = *cursor;
                if (*cursor == '\\' && cursor[1] != '\0')
                    value[used++] = *++cursor;
                ++cursor;
            }
            if (*cursor != '"')
                return NULL;
            value[used++] = '"';
            if (depth == 0) {
                value[used] = '\0';
                return cursor + 1;
            }
            continue;
        }
        if (*cursor == '{' || *cursor == '[')
            ++depth;
        else if (*cursor == '}' || *cursor == ']') {
            if (depth == 0) {
                /* The end of the enclosing object with no value read. */
                value[used] = '\0';
                return used > 0 ? cursor : NULL;
            }
            if (--depth == 0) {
                value[used++] = *cursor;
                value[used] = '\0';
                return cursor + 1;
            }
        } else if (depth == 0 && (*cursor == ',' || *cursor == '}')) {
            value[used] = '\0';
            return cursor;
        }
        value[used++] = *cursor;
    }
    return NULL;
}

static int json_object_slice(const char *cursor, char *out, size_t capacity)
{
    size_t used = 0;
    int depth = 0;

    if (cursor == NULL || capacity == 0)
        return 0;
    out[0] = '\0';
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor != '{')
        return 0;
    for (; *cursor != '\0'; ++cursor) {
        if (used + 1 >= capacity)
            return 0;
        out[used++] = *cursor;
        if (*cursor == '"') {
            /* Copy the whole string, so a brace inside it cannot change the
               depth and end the object early. */
            ++cursor;
            while (*cursor != '\0' && *cursor != '"') {
                if (used + 2 >= capacity)
                    return 0;
                out[used++] = *cursor;
                if (*cursor == '\\' && cursor[1] != '\0')
                    out[used++] = *++cursor;
                ++cursor;
            }
            if (*cursor != '"')
                return 0;
            out[used++] = '"';
            continue;
        }
        if (*cursor == '{' || *cursor == '[')
            ++depth;
        else if (*cursor == '}' || *cursor == ']') {
            if (--depth == 0) {
                out[used] = '\0';
                return 1;
            }
        }
    }
    return 0;
}

/* Copy only an object's own scalar members, dropping every nested object and
   array.
 *
 * json_bool and json_int find a key by searching forward at any depth, so
 * reading "enabled" from {"route":{"target_session_id":"s","enabled":false}}
 * finds the *route's* enabled and disables the device. Bounding the outer
 * object was not enough: the boundary has to be the object's own level. The
 * route gate caught exactly this, by injecting through a device that a
 * route-only PATCH had silently disabled. */
static int json_object_scalars_with_nested(const char *object, char *out,
                                            size_t capacity, int placeholders)
{
    const char *cursor = object;
    size_t used = 0;
    int first = 1;

    if (capacity < 3)
        return 0;
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor != '{')
        return 0;
    ++cursor;
    out[used++] = '{';
    while (*cursor != '\0' && *cursor != '}') {
        const char *name;
        size_t name_length = 0;
        const char *value;
        size_t value_length = 0;
        int nested = 0;

        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
               *cursor == '\n' || *cursor == ',')
            ++cursor;
        if (*cursor != '"')
            break;
        name = ++cursor;
        while (*cursor != '\0' && *cursor != '"') {
            if (*cursor == '\\' && cursor[1] != '\0') {
                ++cursor;
                ++name_length;
            }
            ++cursor;
            ++name_length;
        }
        if (*cursor != '"')
            return 0;
        ++cursor;
        cursor = json_space(cursor);
        if (*cursor != ':')
            return 0;
        ++cursor;
        cursor = json_space(cursor);
        value = cursor;
        if (*cursor == '{' || *cursor == '[') {
            int depth = 0;
            nested = 1;
            for (; *cursor != '\0'; ++cursor) {
                if (*cursor == '"') {
                    ++cursor;
                    while (*cursor != '\0' && *cursor != '"') {
                        if (*cursor == '\\' && cursor[1] != '\0')
                            ++cursor;
                        ++cursor;
                    }
                    if (*cursor != '"')
                        return 0;
                    continue;
                }
                if (*cursor == '{' || *cursor == '[')
                    ++depth;
                else if (*cursor == '}' || *cursor == ']') {
                    if (--depth == 0) {
                        ++cursor;
                        break;
                    }
                }
            }
        } else if (*cursor == '"') {
            ++cursor;
            while (*cursor != '\0' && *cursor != '"') {
                if (*cursor == '\\' && cursor[1] != '\0')
                    ++cursor;
                ++cursor;
            }
            if (*cursor != '"')
                return 0;
            ++cursor;
            value_length = (size_t)(cursor - value);
        } else {
            while (*cursor != '\0' && *cursor != ',' && *cursor != '}')
                ++cursor;
            value_length = (size_t)(cursor - value);
            while (value_length > 0 &&
                   (value[value_length - 1] == ' ' ||
                    value[value_length - 1] == '\t' ||
                    value[value_length - 1] == '\r' ||
                    value[value_length - 1] == '\n'))
                --value_length;
        }
        if (nested) {
            if (!placeholders) continue;
            value = "null";
            value_length = 4;
        }
        if (used + name_length + value_length + 6 >= capacity)
            return 0;
        if (!first)
            out[used++] = ',';
        first = 0;
        out[used++] = '"';
        memcpy(out + used, name, name_length);
        used += name_length;
        out[used++] = '"';
        out[used++] = ':';
        memcpy(out + used, value, value_length);
        used += value_length;
    }
    if (used + 2 > capacity)
        return 0;
    out[used++] = '}';
    out[used] = '\0';
    return 1;
}

static int json_object_scalars(const char *object, char *out, size_t capacity)
{ return json_object_scalars_with_nested(object, out, capacity, 0); }

/* The name of the first property in `object` that is not in `writable`, or
   NULL when every one of them is.
 *
 * Accepting an unknown property silently is how a controller comes to believe
 * it has set something it has not -- the same failure as issue #48, where a
 * cell carrying its colours at the top level was answered with 200 and no
 * style applied. Every writable object in the device API is checked through
 * here, so a refusal always names the property.
 *
 * Only the object's own keys are considered: a quoted token is a property
 * name when a colon follows it and it sits at depth one, which is what keeps
 * a nested object's keys from being judged against the outer object's
 * writable set. */
static const char *json_rejected_property(const char *object,
                                          const char *const *writable,
                                          size_t writable_count)
{
    static char rejected[96];
    const char *cursor = object;
    int depth = 0;

    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor != '{')
        return NULL;
    for (; *cursor != '\0'; ++cursor) {
        if (*cursor == '"') {
            const char *name = cursor + 1;
            size_t length = 0;
            const char *after;
            size_t i;
            int known = 0;

            while (name[length] != '\0' && name[length] != '"') {
                if (name[length] == '\\' && name[length + 1] != '\0')
                    ++length;
                ++length;
            }
            if (name[length] != '"')
                return NULL;
            after = name + length + 1;
            cursor = after - 1;
            after = json_space(after);
            if (*after != ':' || depth != 1)
                continue;
            for (i = 0; i < writable_count; ++i)
                if (strlen(writable[i]) == length &&
                    strncmp(name, writable[i], length) == 0) {
                    known = 1;
                    break;
                }
            if (!known) {
                size_t copy = length < sizeof(rejected) - 1 ?
                    length : sizeof(rejected) - 1;
                memcpy(rejected, name, copy);
                rejected[copy] = '\0';
                return rejected;
            }
            continue;
        }
        if (*cursor == '{' || *cursor == '[')
            ++depth;
        else if (*cursor == '}' || *cursor == ']') {
            if (--depth == 0)
                break;
        }
    }
    return NULL;
}


static const char *input_route_rejected_property(const char *route)
{
    static const char *const writable[] = { "target_session_id", "enabled" };

    return json_rejected_property(route, writable,
                                  sizeof(writable) / sizeof(writable[0]));
}

static const char *middle_button_emulation_rejected_property(
    const char *configuration)
{
    static const char *const writable[] = { "enabled", "window_ms" };

    return json_rejected_property(configuration, writable,
                                  sizeof(writable) / sizeof(writable[0]));
}

enum {
    BLIT_INPUT_PROPERTY_ENABLED = 0,
    BLIT_INPUT_PROPERTY_SENSITIVITY,
    BLIT_INPUT_PROPERTY_NATURAL_SCROLL,
    BLIT_INPUT_PROPERTY_ROUTE,
    BLIT_INPUT_PROPERTY_REPEAT_DELAY,
    BLIT_INPUT_PROPERTY_REPEAT_RATE,
    BLIT_INPUT_PROPERTY_CAPS_LOCK_BOOT,
    BLIT_INPUT_PROPERTY_NUM_LOCK_BOOT,
    BLIT_INPUT_PROPERTY_MODIFIERS,
    BLIT_INPUT_PROPERTY_BUTTONS,
    BLIT_INPUT_PROPERTY_SCROLL_STEP,
    BLIT_INPUT_PROPERTY_ACCELERATION,
    BLIT_INPUT_PROPERTY_MIDDLE_BUTTON_EMULATION,
    BLIT_INPUT_PROPERTY_DEADZONE,
    BLIT_INPUT_PROPERTY_INVERT_AXES,
    BLIT_INPUT_PROPERTY_TAP_TO_CLICK,
    BLIT_INPUT_PROPERTY_TAP_AND_DRAG,
    BLIT_INPUT_PROPERTY_DISABLE_WHILE_TYPING,
    BLIT_INPUT_PROPERTY_COUNT
};

/* One vocabulary for validation and persistence. If these were two lists, a
   property added to PATCH but not to the settings merge would become immortal
   the first time a controller tried to reset it to its default (issue #75). */
static const char *const blit_input_device_properties[] = {
    "enabled", "sensitivity_percent", "natural_scroll", "route",
    "repeat_delay_ms", "repeat_rate_hz", "caps_lock_boot",
    "num_lock_boot", "modifiers", "buttons", "scroll_step",
    "acceleration", "middle_button_emulation", "deadzone_percent",
    "invert_axes", "tap_to_click", "tap_and_drag",
    "disable_while_typing"
};

static int input_device_property_index(const char *property)
{
    int index;

    for (index = 0; index < BLIT_INPUT_PROPERTY_COUNT; ++index)
        if (strcmp(property, blit_input_device_properties[index]) == 0)
            return index;
    return -1;
}

/* -1 is unknown and must survive a downgrade rewrite; 0 is known but not
   applicable to what this device currently reports and therefore remains
   dormant; 1 means the live device owns the value. A live-owned property
   absent from its serialised configuration has deliberately returned to its
   default and must not be copied back from the old document. */
static int input_device_property_applicability(const BlitInputDevice *device,
                                               const char *property)
{
    switch (input_device_property_index(property)) {
    case BLIT_INPUT_PROPERTY_ENABLED:
    case BLIT_INPUT_PROPERTY_ROUTE:
        return 1;
    case BLIT_INPUT_PROPERTY_SENSITIVITY:
    case BLIT_INPUT_PROPERTY_NATURAL_SCROLL:
    case BLIT_INPUT_PROPERTY_BUTTONS:
    case BLIT_INPUT_PROPERTY_SCROLL_STEP:
    case BLIT_INPUT_PROPERTY_ACCELERATION:
    case BLIT_INPUT_PROPERTY_MIDDLE_BUTTON_EMULATION:
        return input_device_supports(device, BLIT_INPUT_KIND_POINTER);
    case BLIT_INPUT_PROPERTY_CAPS_LOCK_BOOT:
    case BLIT_INPUT_PROPERTY_NUM_LOCK_BOOT:
    case BLIT_INPUT_PROPERTY_MODIFIERS:
        return input_device_supports(device, BLIT_INPUT_KIND_KEYBOARD);
    case BLIT_INPUT_PROPERTY_REPEAT_DELAY:
    case BLIT_INPUT_PROPERTY_REPEAT_RATE:
        return (device->capabilities & BLIT_INPUT_CAP_REPEAT) != 0;
    case BLIT_INPUT_PROPERTY_DEADZONE:
    case BLIT_INPUT_PROPERTY_INVERT_AXES:
        return input_device_supports(device, BLIT_INPUT_KIND_GAMEPAD);
    case BLIT_INPUT_PROPERTY_TAP_TO_CLICK:
    case BLIT_INPUT_PROPERTY_TAP_AND_DRAG:
    case BLIT_INPUT_PROPERTY_DISABLE_WHILE_TYPING:
        return (device->capabilities & BLIT_INPUT_CAP_TOUCHPAD) != 0;
    default:
        return -1;
    }
}

static const char *input_device_rejected_property(const char *configuration)
{
    return json_rejected_property(configuration,
                                  blit_input_device_properties,
                                  BLIT_INPUT_PROPERTY_COUNT);
}

/* Parse the button map, and refuse one that sends two codes to one button.
 *
 * That refusal is the whole reason this is not a two-line parse. The aggregate
 * mouse report holds one state per logical button, so two codes aliased onto
 * one of them means pressing both and releasing one reports released while
 * the other is still down -- the same defect the modifier remap avoids by
 * keying its held set on the physical code (issue #66), but here the state
 * belongs to the terminal protocol and cannot be re-derived.
 *
 * The check is on the *effective* map, defaults included, which is what makes
 * the common mistake catchable: mapping BTN_LEFT to right and leaving
 * BTN_RIGHT alone leaves both producing right. */
/* The integers of a JSON array value. json_object_scalars drops arrays, so
   this reads the one place a configuration needs a list of numbers. */
static int json_int_array(const char *json, const char *key, int *out,
                          int capacity, int *count)
{
    const char *cursor = json_key_cursor(json, key);

    *count = 0;
    if (cursor == NULL)
        return 0;
    while (*cursor != '\0' && *cursor != '[' && *cursor != ',' &&
           *cursor != '}')
        ++cursor;
    if (*cursor != '[')
        return -1;
    ++cursor;
    for (;;) {
        char *end = NULL;
        long value;
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' ||
               *cursor == '\r' || *cursor == ',')
            ++cursor;
        if (*cursor == ']')
            return 1;
        if (*cursor < '0' || *cursor > '9')
            return -1;
        value = strtol(cursor, &end, 10);
        if (end == cursor || *count >= capacity)
            return -1;
        out[(*count)++] = (int)value;
        cursor = end;
    }
}

static int parse_input_buttons(const char *buttons, BlitInputDevice *parsed,
                               const char **reason)
{
    static char detail[256];
    const char *cursor = buttons;
    char key[32];
    char value[64];
    unsigned short effective_codes[BLIT_MAX_BUTTON_OVERRIDES + 3];
    int effective_targets[BLIT_MAX_BUTTON_OVERRIDES + 3];
    int effective_count = 0;
    int i;
    int j;

    parsed->button_count = 0;
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor != '{') {
        *reason = "buttons must be a JSON object of evdev code to button.";
        return 0;
    }
    ++cursor;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        char *end = NULL;
        long code = strtol(key, &end, 10);
        int target;
        char name[32];
        size_t length;
        if (end == key || (end != NULL && *end != '\0') || code < 1 ||
            code > KEY_MAX) {
            *reason = "every key of buttons must be an evdev code from 1 "
                      "through KEY_MAX.";
            return 0;
        }
        length = strlen(value);
        if (value[0] != '"' || length < 2 || value[length - 1] != '"' ||
            length - 2 >= sizeof(name)) {
            *reason = "every value of buttons must be left, middle, right or "
                      "none.";
            return 0;
        }
        memcpy(name, value + 1, length - 2);
        name[length - 2] = '\0';
        target = input_pointer_button_from_name(name);
        if (target == BLIT_POINTER_BUTTON_UNMAPPED) {
            *reason = "a button must be one of left, middle, right, none.";
            return 0;
        }
        if (parsed->button_count >= BLIT_MAX_BUTTON_OVERRIDES) {
            *reason = "too many button overrides for one device.";
            return 0;
        }
        parsed->button_codes[parsed->button_count] = (unsigned short)code;
        parsed->button_targets[parsed->button_count] = (unsigned char)target;
        ++parsed->button_count;
    }
    /* The effective map: every overridden code, plus the three defaults that
       no override has claimed. */
    for (i = 0; i < parsed->button_count; ++i) {
        effective_codes[effective_count] = parsed->button_codes[i];
        effective_targets[effective_count] = (int)parsed->button_targets[i];
        ++effective_count;
    }
    {
        static const unsigned short defaults[3] = {
            BTN_LEFT, BTN_MIDDLE, BTN_RIGHT
        };
        static const int default_targets[3] = {
            BLIT_POINTER_BUTTON_LEFT, BLIT_POINTER_BUTTON_MIDDLE,
            BLIT_POINTER_BUTTON_RIGHT
        };
        for (i = 0; i < 3; ++i) {
            int overridden = 0;
            for (j = 0; j < parsed->button_count; ++j)
                if (parsed->button_codes[j] == defaults[i])
                    overridden = 1;
            if (overridden)
                continue;
            effective_codes[effective_count] = defaults[i];
            effective_targets[effective_count] = default_targets[i];
            ++effective_count;
        }
    }
    for (i = 0; i < effective_count; ++i)
        for (j = i + 1; j < effective_count; ++j)
            if (effective_targets[i] == effective_targets[j] &&
                effective_targets[i] != BLIT_POINTER_BUTTON_NONE) {
                snprintf(detail, sizeof(detail),
                         "codes %u and %u would both produce the %s button, "
                         "and one state cannot be held by two codes. Map the "
                         "other one too, or map it to none.",
                         (unsigned)effective_codes[i],
                         (unsigned)effective_codes[j],
                         input_pointer_button_name(effective_targets[i]));
                *reason = detail;
                return 0;
            }
    return 1;
}

static int parse_input_modifiers(const char *modifiers,
                                 BlitInputDevice *parsed,
                                 const char **reason)
{
    const char *cursor = modifiers;
    char key[32];
    char value[64];

    parsed->modifier_count = 0;
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor != '{') {
        *reason = "modifiers must be a JSON object of evdev code to role.";
        return 0;
    }
    ++cursor;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        char *end = NULL;
        long code = strtol(key, &end, 10);
        int role;
        char name[32];
        size_t length;
        if (end == key || (end != NULL && *end != '\0') || code < 1 ||
            code > KEY_MAX) {
            *reason = "every key of modifiers must be an evdev code from 1 "
                      "through KEY_MAX.";
            return 0;
        }
        if (value[0] != '"') {
            *reason = "every value of modifiers must be a role name.";
            return 0;
        }
        length = strlen(value);
        if (length < 2 || value[length - 1] != '"' || length - 2 >= sizeof(name)) {
            *reason = "every value of modifiers must be a role name.";
            return 0;
        }
        memcpy(name, value + 1, length - 2);
        name[length - 2] = '\0';
        role = input_modifier_role_from_name(name);
        if (role == BLIT_MODIFIER_UNMAPPED) {
            *reason = "a modifier role must be one of none, shift, control, "
                      "alt, altgr, meta, caps_lock, num_lock.";
            return 0;
        }
        if (parsed->modifier_count >= BLIT_MAX_MODIFIER_OVERRIDES) {
            *reason = "too many modifier overrides for one device.";
            return 0;
        }
        parsed->modifier_codes[parsed->modifier_count] =
            (unsigned short)code;
        parsed->modifier_roles[parsed->modifier_count] = (unsigned char)role;
        ++parsed->modifier_count;
    }
    return 1;
}

static int text_layout_from_json(const char *json, int *emoji_layout)
{
    char scalars[1024], layout[16];
    *emoji_layout = 0;
    if (!json_key_cursor(json, "text_layout")) return 1;
    if (!json_object_scalars_with_nested(json, scalars, sizeof(scalars), 1)) return 0;
    if (!json_key_cursor(scalars, "text_layout")) return 1;
    if (!json_string(scalars, "text_layout", layout, sizeof(layout))) return 0;
    if (!strcmp(layout, "emoji")) *emoji_layout = 1;
    else if (strcmp(layout, "scalar")) return 0;
    return 1;
}

/* A wide character's second cell looks as its first does: colours, link and
   attributes, so its background is one piece, inverse too. */
static BlitCell wide_tail_of(const BlitCell *owner)
{
    BlitCell tail = *owner;
    tail.codepoint = 0;
    tail.combining_count = 0;
    tail.attributes = (owner->attributes & ~(uint32_t)BLIT_ATTR_WIDE) | BLIT_ATTR_CONTINUATION;
    return tail;
}

/* The one way a second cell is made: beside a wide character just written at
   X, whose cell is complete. */
static void surface_wide_tail(BlitSurface *surface, int x, int y)
{
    terminal_clear_wide_overlap(surface, x + 1, y);
    surface->rows[y].cells[x + 1] = wide_tail_of(&surface->rows[y].cells[x]);
}

static int apply_cell_update(BlitSurface *surface, const char *json,
                             const char **rejected)
{
    /* The update's own members, each cell an element of the cells array
       and its style that cell's own object (security review SR-20). */
    const char *cursor = json_key_cursor(json, "cells");
    char cursor_state[512];
    int cursor_present = json_object_member(json, "cursor", cursor_state,
                                            sizeof(cursor_state));
    int updated = 0;
    int emoji_layout = 0;

    if (rejected != NULL)
        *rejected = NULL;
    if (!text_layout_from_json(json, &emoji_layout)) return -2;
    if (cursor == NULL)
        return 0;
    cursor += strlen("\"cells\"");
    cursor = json_space(cursor);
    if (*cursor == ':') ++cursor;
    cursor = json_space(cursor);
    if (*cursor == '[') ++cursor;
    else cursor = NULL;
    while (cursor != NULL) {
        char cell_json[4096];
        char style_json[4096];
        char text[BLIT_MAX_CELL_COLS];
        char color_text[32];
        uint32_t foreground = 0;
        uint32_t background = 0;
        uint32_t underline_color = 0;
        uint32_t attributes = 0;
        int foreground_set = 0;
        int background_set = 0;
        int underline_color_set = 0;
        const char *next_cell;
        int style_seen;
        int style_valid = 1;
        int flag;
        int x, y;
        uint32_t decoded[BLIT_MAX_CELL_COLS];
        unsigned char decoded_widths[BLIT_MAX_CELL_COLS];
        uint32_t decoded_combining[BLIT_MAX_CELL_COLS * BLIT_MAX_COMBINING];
        unsigned char decoded_combining_counts[BLIT_MAX_CELL_COLS];
        size_t decoded_count;
        size_t i;

        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
               *cursor == '\n' || *cursor == ',') ++cursor;
        if (*cursor != '{' ||
            !json_object_slice(cursor, cell_json, sizeof(cell_json)))
            break;
        /* The slice is the element's text as sent, so its length is how far
           the array has been read. */
        next_cell = cursor + strlen(cell_json);
        {
            const char *misplaced = cell_misplaced_style_key(cell_json);
            if (misplaced != NULL) {
                if (rejected != NULL)
                    *rejected = misplaced;
                return -1;
            }
        }
        /* A style that is not an object (null) is a style with nothing
           set, as it always read. */
        style_seen = json_object_member(cell_json, "style", style_json,
                                        sizeof(style_json));
        if (style_seen < 0)
            snprintf(style_json, sizeof(style_json), "{}");
        if (!json_int(cell_json, "x", &x) ||
            !json_int(cell_json, "y", &y) ||
            !json_string(cell_json, "text", text, sizeof(text)))
            break;
        if (style_seen) {
            if (json_string(style_json, "foreground", color_text,
                            sizeof(color_text))) {
                foreground_set = 1;
                if (!parse_color(color_text, &foreground))
                    style_valid = 0;
            }
            if (json_string(style_json, "background", color_text,
                            sizeof(color_text))) {
                background_set = 1;
                if (!parse_color(color_text, &background))
                    style_valid = 0;
            }
            if (json_bool(style_json, "bold", &flag) && flag)
                attributes |= BLIT_ATTR_BOLD;
            if (json_bool(style_json, "dim", &flag) && flag)
                attributes |= BLIT_ATTR_DIM;
            if (json_bool(style_json, "italic", &flag) && flag)
                attributes |= BLIT_ATTR_ITALIC;
            if (json_bool(style_json, "underline", &flag) && flag)
                attributes |= BLIT_ATTR_UNDERLINE;
            if (json_bool(style_json, "blink", &flag) && flag)
                attributes |= BLIT_ATTR_BLINK;
            if (json_bool(style_json, "inverse", &flag) && flag)
                attributes |= BLIT_ATTR_INVERSE;
            if (json_bool(style_json, "strike", &flag) && flag)
                attributes |= BLIT_ATTR_STRIKE;
            if (json_bool(style_json, "concealed", &flag) && flag)
                attributes |= BLIT_ATTR_CONCEAL;
            if (json_string(style_json, "framed", color_text, sizeof(color_text))) {
                unsigned kind;
                for (kind = 0; kind < 7 && strcmp(color_text, blit_framed_names[kind]) != 0; ++kind)
                    ;
                /* Before ADR 0211 the bar was two kinds; both names still
                   mean the one bar. */
                if (strcmp(color_text, "slate-light-bar") == 0 ||
                    strcmp(color_text, "slate-dark-bar") == 0)
                    kind = 2;
                if (kind < 7)
                    attributes |= (uint32_t)(BLIT_ATTR_FRAMED | (kind << BLIT_ATTR_FRAMED_SHIFT));
                else if (strcmp(color_text, "none") != 0)
                    style_valid = 0;
            }
            if (json_string(style_json, "shadow", color_text, sizeof(color_text)) &&
                !shadow_parse(color_text, &attributes))
                style_valid = 0;
            if (json_string(style_json, "icon_pen", color_text, sizeof(color_text))) {
                unsigned pen;
                for (pen = 0; pen < 4 && strcmp(color_text, blit_icon_pen_names[pen]) != 0; ++pen)
                    ;
                if (pen < 4) attributes |= (uint32_t)pen << BLIT_ATTR_ICON_PEN_SHIFT;
                else style_valid = 0;
            }
            {
                /* Gitea #212: a selectable registry face's number, or 0. */
                int face;
                if (json_key_cursor(style_json, "face") != NULL) {
                    if (json_int(style_json, "face", &face) && (face == 0 || font_registry_selectable(face)))
                        attributes |= (uint32_t)face << BLIT_ATTR_FACE_SHIFT;
                    else
                        style_valid = 0;
                }
            }
            if (json_string(style_json, "underline_color", color_text,
                            sizeof(color_text))) {
                underline_color_set = parse_color(color_text, &underline_color);
                if (!underline_color_set)
                    style_valid = 0;
            }
        }
        if (!style_valid)
            break;
        memset(decoded_combining_counts, 0, sizeof(decoded_combining_counts));
        memset(decoded_combining, 0, sizeof(decoded_combining));
        if (!decode_text_cells(text, decoded, decoded_widths,
                               decoded_combining, decoded_combining_counts,
                               &decoded_count, emoji_layout))
            break;
        if (x >= 0 && y >= 0 && x < BLIT_MAX_CELL_COLS &&
            y < BLIT_MAX_CELL_ROWS) {
            int target_x = x;
            for (i = 0; i < decoded_count && target_x < surface->width;
                 ++i) {
                int width = decoded_widths[i];
                if (target_x + width > surface->width)
                    break;
                terminal_clear_wide_overlap(surface, target_x, y);
                terminal_clear_cell(surface, target_x, y);
                surface->rows[y].cells[target_x].codepoint = decoded[i];
                blit_row_set_marks(&surface->rows[y], target_x,
                                   &decoded_combining[i * BLIT_MAX_COMBINING],
                                   decoded_combining_counts[i]);
                surface->rows[y].cells[target_x].attributes =
                    attributes | (width == 2 ? BLIT_ATTR_WIDE : 0);
                if (style_seen) {
                    if (foreground_set)
                        surface->rows[y].cells[target_x].foreground = foreground + 1;
                    if (background_set)
                        surface->rows[y].cells[target_x].background = background + 1;
                    if (underline_color_set)
                        surface->rows[y].cells[target_x].underline_color = underline_color + 1;
                }
                if (width == 2)
                    surface_wide_tail(surface, target_x, y);
                mark_surface_damage_width(surface, target_x, y, width);
                target_x += width;
            }
            updated += 1;
        }
        cursor = next_cell;
    }
    if (cursor_present < 0)
        return -1;
    if (cursor_present) {
        int x;
        int y;
        int visible;
        int style = surface->cursor_style;

        if (!json_int(cursor_state, "x", &x) ||
            !json_int(cursor_state, "y", &y) ||
            !json_bool(cursor_state, "visible", &visible) ||
            x < 0 || y < 0 || x >= surface->width || y >= surface->height)
            return -1;
        if (json_key_cursor(cursor_state, "style") != NULL &&
            (!json_int(cursor_state, "style", &style) || style < 0 || style > 6))
            return -1;
        surface->cursor_x = x;
        surface->cursor_y = y;
        surface->cursor_visible = visible;
        surface->cursor_style = style;
        settle_cursor_damage(surface);
        if (updated == 0)
            updated = 1;
    }
    return updated;
}

/* API-owned providers such as console-blit have a live desktop theme but no
   PTY escape sequence through which to negotiate the terminal's default pen.
   Keep that negotiation on the same revisioned surface update as the cells:
   one request is the source of truth, and changing the floor invalidates the
   whole surface because unstyled cells intentionally have no per-cell colour. */
static int terminal_defaults_from_update(const char *json,
                                         char *foreground,
                                         size_t foreground_capacity,
                                         int *foreground_present,
                                         char *background,
                                         size_t background_capacity,
                                         int *background_present)
{
    char value[32];
    uint32_t colour;

    *foreground_present = 0;
    *background_present = 0;
    if (json_string(json, "terminal_default_foreground", value,
                    sizeof(value))) {
        if (!parse_color(value, &colour))
            return 0;
        snprintf(foreground, foreground_capacity, "#%06x",
                 (unsigned)(colour & 0xffffffU));
        *foreground_present = 1;
    }
    if (json_string(json, "terminal_default_background", value,
                    sizeof(value))) {
        if (!parse_color(value, &colour))
            return 0;
        snprintf(background, background_capacity, "#%06x",
                 (unsigned)(colour & 0xffffffU));
        *background_present = 1;
    }
    return 1;
}

#endif
