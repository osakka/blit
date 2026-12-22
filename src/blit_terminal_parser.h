#ifndef BLIT_TERMINAL_PARSER_H
#define BLIT_TERMINAL_PARSER_H

/* The terminal's byte parser: control strings, SGR, CSI, text.
   Part of blit_server.c (ADR 0248). */

/* ADR 0243 step 2: the Glyph Protocol (v1.18, pinned in docs/terminal.md),
   adopted as its specification defines it: the support check `s` and the
   coverage query `q`. Blit accepts no registrations: `s` lists no payload
   format (an empty `fmt=`, §3.3), so every `r` is rejected (§3.3, §6.2) and
   a `c` clears a glossary that is always empty (§7.2). A message is an APC
   whose body begins `25a1;` (§3.1), then `;`-separated fields: the verb,
   `key=value`s, and for `r` a payload last (§3.2). Any other APC is Kitty's,
   as before.

   Nothing a program sends is copied into a reply (SR-4): a reply is the
   framing, fixed names, and lowercase hex printed from a parsed number. A
   message with a byte outside printable ASCII, an unknown verb, or an `s`,
   `q` or `c` over BLIT_GLYPH_MESSAGE_MAX bytes is dropped with no reply.
   Replies are written as each request is read, like DA1's and XTGETTCAP's,
   so they keep request order and precede a later DA1 reply (§3.4, §5.5).
   A coverage lookup asks the raster, which may draw the glyph; a session
   gets BLIT_GLYPH_QUERY_BUDGET a second and the rest are answered
   `reason=unknown` (§5.4), so a flood is bounded work (SR-16). */
#include "blit_icon_codepoints.h"

#define BLIT_GLYPH_MESSAGE_MAX 1024
#define BLIT_GLYPH_FIELDS 64
#define BLIT_GLYPH_GRAPHEME_MAX 32
#define BLIT_GLYPH_BLOCK_FIRST 0x100000U   /* the registration block, §4 */
#define BLIT_GLYPH_BLOCK_LAST 0x1003ffU
#define BLIT_GLYPH_QUERY_BUDGET 256

typedef struct { const char *at; int length; } GlyphField;

/* A codepoint: 1-8 hex digits. §3.2 writes them lowercase; uppercase is
   read too. 0 when it is not hex. */
static int glyph_hex(const char *text, int length, uint32_t *value)
{
    uint32_t v = 0;
    int i;
    if (length < 1 || length > 8) return 0;
    for (i = 0; i < length; ++i) {
        char c = text[i];
        int digit = c >= '0' && c <= '9' ? c - '0' :
            c >= 'a' && c <= 'f' ? c - 'a' + 10 :
            c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return 0;
        v = v << 4 | (uint32_t)digit;
    }
    *value = v;
    return 1;
}

static int glyph_scalar(uint32_t v)
{
    return v <= 0x10ffffU && !(v >= 0xd800U && v <= 0xdfffU);
}

/* How many fields are `name=...`; the first one's value. */
static int glyph_key(const GlyphField *fields, int count, const char *name,
                     const char **value, int *length)
{
    int n = (int)strlen(name), found = 0, i;
    for (i = 0; i < count; ++i)
        if (fields[i].length > n && fields[i].at[n] == '=' &&
            memcmp(fields[i].at, name, (size_t)n) == 0) {
            if (!found) {
                *value = fields[i].at + n + 1;
                *length = fields[i].length - n - 1;
            }
            ++found;
        }
    return found;
}

/* `reply=` of `r` and `c` (§6.1, §7.1): 0 nothing, 2 failures only, and
   1, the default, for anything else. */
static int glyph_reply_level(const GlyphField *fields, int count)
{
    const char *value = NULL;
    int length = 0;
    if (glyph_key(fields, count, "reply", &value, &length) && length == 1 &&
        (value[0] == '0' || value[0] == '2'))
        return value[0] - '0';
    return 1;
}

static void glyph_reply(BlitSession *session, const char *body)
{
    char framed[512];
    const char *p;
    /* The fixed alphabet, checked again here: a reply can never carry a
       control, a space or anything a program sent. */
    for (p = body; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
              *p == ';' || *p == '=' || *p == ',' || *p == '_'))
            return;
    if (snprintf(framed, sizeof(framed), "\033_25a1;%s\033\\", body) >=
        (int)sizeof(framed))
        return;
    terminal_write_reply(session, framed);
}

/* `q ; cp=` (§5.2): 1 when the cell would draw a glyph of its own for cp,
   0 when nothing would, -1 when it is not looked up (the budget). */
static int glyph_covers(BlitRuntime *runtime, BlitSession *session,
                        uint32_t cp)
{
    uint64_t now;
    int width;
    /* The registration block holds no registration in Blit and nothing
       else draws there (§4). Blit's old icon range, which overlaps it and
       runs past it, still draws during the transition, as a courtesy to old
       output, not as coverage a program may use (glyph-sets.md §9). */
    if (cp >= BLIT_GLYPH_BLOCK_FIRST && cp <= BLIT_GLYPH_BLOCK_LAST) return 0;
#ifdef BLIT_ICON_OLD_FIRST
    if (cp >= BLIT_ICON_OLD_FIRST && cp <= BLIT_ICON_OLD_LAST) return 0;
#endif
    width = unicode_cell_width(cp);
    /* A control is acted on, never drawn into a cell. */
    if (width == 0 && (cp < 0x20 || (cp >= 0x7f && cp < 0xa0))) return 0;
    if (runtime == NULL) return -1;
    now = monotonic_us();
    if (now - session->terminal_glyph_window_us >= 1000000U) {
        session->terminal_glyph_window_us = now;
        session->terminal_glyph_queries = 0;
    }
    if (session->terminal_glyph_queries >= BLIT_GLYPH_QUERY_BUDGET) return -1;
    ++session->terminal_glyph_queries;
    return blit_raster_cell_covers(&runtime->font, &runtime->wide_font, cp,
                                   width == 2 ? 2 : 1, session_glyph_view(session));
}

static void glyph_query(BlitRuntime *runtime, BlitSession *session,
                        const GlyphField *fields, int count)
{
    char reply[512];
    const char *value = NULL, *cluster = NULL;
    int length = 0, cluster_length = 0, covered;
    int cps = glyph_key(fields, count, "cp", &value, &length);
    int graphemes = glyph_key(fields, count, "grapheme", &cluster, &cluster_length);
    uint32_t cp;
    if (cps + graphemes != 1) {
        glyph_reply(session, "q;reason=malformed_query");
        return;
    }
    if (graphemes) {
        /* `grapheme` is not in Blit's `cap`: answered unsupported (§5.4,
           §11 item 10), echoing the cluster only when it parsed. */
        char list[BLIT_GLYPH_GRAPHEME_MAX * 7 + 1];
        int used = 0, items = 0, start = 0, i, parsed = 1;
        list[0] = '\0';
        for (i = 0; i <= cluster_length && parsed; ++i) {
            uint32_t scalar;
            if (i < cluster_length && cluster[i] != ',') continue;
            if (items == BLIT_GLYPH_GRAPHEME_MAX ||
                !glyph_hex(cluster + start, i - start, &scalar) ||
                !glyph_scalar(scalar)) {
                parsed = 0;
                break;
            }
            used += snprintf(list + used, sizeof(list) - (size_t)used, "%s%x",
                             items ? "," : "", (unsigned)scalar);
            ++items;
            start = i + 1;
        }
        if (parsed)
            snprintf(reply, sizeof(reply), "q;grapheme=%s;reason=unsupported", list);
        else
            snprintf(reply, sizeof(reply), "q;reason=unsupported");
        glyph_reply(session, reply);
        return;
    }
    if (!glyph_hex(value, length, &cp) || !glyph_scalar(cp)) {
        /* A surrogate parsed, and is echoed; anything else is not. */
        if (glyph_hex(value, length, &cp) && cp <= 0x10ffffU)
            snprintf(reply, sizeof(reply), "q;cp=%x;reason=malformed_query", (unsigned)cp);
        else
            snprintf(reply, sizeof(reply), "q;reason=malformed_query");
        glyph_reply(session, reply);
        return;
    }
    covered = glyph_covers(runtime, session, cp);
    if (covered < 0)
        snprintf(reply, sizeof(reply), "q;cp=%x;reason=unknown", (unsigned)cp);
    else
        snprintf(reply, sizeof(reply), "q;cp=%x;status=%s", (unsigned)cp,
                 covered ? "system" : "");
    glyph_reply(session, reply);
}

/* `r` (§6) and `c` (§7) with no registration accepted. A `cp` that did not
   parse is not in the block, and is not echoed. */
static void glyph_register_or_clear(BlitSession *session, char verb,
                                    const GlyphField *fields, int count)
{
    char reply[128], echo[24] = "";
    const char *value = NULL;
    int length = 0, level = glyph_reply_level(fields, count);
    int has_cp = glyph_key(fields, count, "cp", &value, &length) > 0;
    uint32_t cp = 0;
    int parsed = has_cp && glyph_hex(value, length, &cp) && cp <= 0x10ffffU;
    int in_block = parsed && cp >= BLIT_GLYPH_BLOCK_FIRST && cp <= BLIT_GLYPH_BLOCK_LAST;
    if (parsed) snprintf(echo, sizeof(echo), "cp=%x;", (unsigned)cp);
    if (level == 0) return;
    if (verb == 'r')
        /* §6.2's order: the codepoint first, then the format, and Blit
           lists none. */
        snprintf(reply, sizeof(reply), "r;%sstatus=1;reason=%s", echo,
                 in_block ? "unsupported_format" : "out_of_namespace");
    else if (!has_cp || in_block) {
        /* Clearing an empty slot, or every slot of an empty glossary. */
        if (level == 2) return;
        snprintf(reply, sizeof(reply), "c;%sstatus=0", echo);
    } else
        snprintf(reply, sizeof(reply), "c;%sstatus=1;reason=out_of_namespace", echo);
    glyph_reply(session, reply);
}

/* 1 when the APC in the session's string is a Glyph Protocol message,
   answered or dropped; 0 for any other APC. */
static int terminal_apply_glyph_protocol(BlitRuntime *runtime, BlitSession *session)
{
    const char *body = session->terminal_string;
    int length = session->terminal_string_length;
    /* The APC collector keeps the first bytes of a longer string. */
    int truncated = length >= (int)sizeof(session->terminal_string) - 2;
    GlyphField fields[BLIT_GLYPH_FIELDS];
    int count = 0, start, i;
    if (length < 5 || memcmp(body, "25a1;", 5) != 0) return 0;
    for (i = 0; i < length; ++i)
        if ((unsigned char)body[i] < 0x20 || (unsigned char)body[i] > 0x7e) return 1;
    for (start = 5, i = 5; i <= length; ++i) {
        if (i < length && body[i] != ';') continue;
        if (count == BLIT_GLYPH_FIELDS) return 1;
        fields[count].at = body + start;
        fields[count].length = i - start;
        ++count;
        start = i + 1;
    }
    if (fields[0].length != 1) return 1;
    if (fields[0].at[0] == 'r') {
        /* The payload is the last field, by position (§3.2); kept short of
           its end when the string was longer than the buffer. Only the
           keys before it decide the rejection. */
        glyph_register_or_clear(session, 'r', fields + 1, count > 2 ? count - 2 : 0);
        return 1;
    }
    if (truncated || length > BLIT_GLYPH_MESSAGE_MAX) return 1;
    switch (fields[0].at[0]) {
    case 's':
        /* No parameters (§3.3); no format accepted, no capability. */
        glyph_reply(session, "s;fmt=");
        break;
    case 'q':
        glyph_query(runtime, session, fields + 1, count - 1);
        break;
    case 'c':
        glyph_register_or_clear(session, 'c', fields + 1, count - 1);
        break;
    default:
        break;
    }
    return 1;
}

static void terminal_apply_string(BlitRuntime *runtime, BlitSession *session,
                                  BlitSurface *surface)
{
    const char *payload = session->terminal_string;
    char reply[512];
    char header[64];
    int payload_bytes = session->terminal_string_length;
    int images_before = session_graphics_in_use(session);
    unsigned long rejected_before = session->graphics_rejected;
    int used;

    session->terminal_string[session->terminal_string_length] = '\0';
    if (session->terminal_string_overflow) {
        graphics_reject(session, "string-too-large");
        trace_graphics_payload(runtime, session, "dcs", "overflow",
                               (int)BLIT_TERMINAL_DCS_MAX, images_before,
                               rejected_before);
        return;
    }
    if (session->terminal_string_heap != NULL) {
        session->terminal_string_heap[session->terminal_string_heap_length] = '\0';
        payload = session->terminal_string_heap;
        payload_bytes = (int)session->terminal_string_heap_length;
    }
    if (session->terminal_string_type == '_') {
        if (terminal_apply_glyph_protocol(runtime, session)) return;
        graphics_payload_header(payload, header, sizeof(header));
        terminal_apply_kitty(session, surface);
        trace_graphics_payload(runtime, session, "kitty", header,
                               payload_bytes, images_before, rejected_before);
        return;
    }
    if (session->terminal_string_type != 'P')
        return;
    /* The sixel introducer is `DCS P1 ; P2 ; P3 q`. Its parameters are
       optional, so a bare `DCS q` is legal, but an encoder that emits them
       must not be discarded: P2 in particular is how a producer declares
       that unset pixels are transparent, which is the ordinary choice for
       an image with an alpha channel. Accept any digits-and-semicolons
       prefix and hand the decoder the body after the final 'q'.

       A DCS whose prefix is not followed by 'q' is deliberately left alone
       rather than rejected. `$q` (DECRQSS) and `+q` (XTGETTCAP) are handled
       below, and a parameterised DCS with some other final byte belongs to
       another device control string entirely, such as DECDLD; treating it
       as malformed sixel would diagnose the wrong thing. */
    {
        const char *introducer = payload;
        int positional[3];
        int index = 0;
        positional[0] = positional[1] = positional[2] = 0;
        while ((*introducer >= '0' && *introducer <= '9') ||
               *introducer == ';') {
            if (*introducer == ';') {
                ++introducer;
                if (index < 2) ++index;
                continue;
            }
            /* An omitted parameter keeps its default of zero, which for P2
               is "fill with the background" -- the same as a bare DCS q. */
            positional[index] = 0;
            while (*introducer >= '0' && *introducer <= '9') {
                if (positional[index] < 1000000)
                    positional[index] = positional[index] * 10 +
                        (*introducer - '0');
                ++introducer;
            }
        }
        if (*introducer == 'q') {
            /* P1 is the pixel aspect ratio and P3 the horizontal grid size,
               both of which Blit draws at 1:1 and so ignores; P2 is the
               background select the decoder needs (issue #11). */
            snprintf(header, sizeof(header), "DCS%d;%d;%dq", positional[0],
                     positional[1], positional[2]);
            terminal_apply_sixel(session, surface, introducer + 1,
                                 positional[1]);
            trace_graphics_payload(runtime, session, "sixel", header,
                                   payload_bytes, images_before,
                                   rejected_before);
            return;
        }
    }
    if (strncmp(payload, "$q", 2) == 0) {
        const char *query = payload + 2;
        if (strcmp(query, "r") == 0) {
            snprintf(reply, sizeof(reply), "\033P1$r%d;%dr\033\\",
                     surface->scroll_top + 1, surface->scroll_bottom + 1);
            terminal_write_reply(session, reply);
        } else if (strcmp(query, " q") == 0) {
            snprintf(reply, sizeof(reply), "\033P1$r%d q\033\\",
                     surface->cursor_style >= 1 && surface->cursor_style <= 6 ?
                     surface->cursor_style : 1);
            terminal_write_reply(session, reply);
        } else if (strcmp(query, "m") == 0) {
            used = snprintf(reply, sizeof(reply), "\033P1$r0");
            if (session->terminal_attributes & BLIT_ATTR_BOLD)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";1");
            if (session->terminal_attributes & BLIT_ATTR_DIM)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";2");
            if (session->terminal_attributes & BLIT_ATTR_ITALIC)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";3");
            if (session->terminal_attributes & BLIT_ATTR_UNDERLINE)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";4");
            if (session->terminal_attributes & BLIT_ATTR_BLINK)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";5");
            if (session->terminal_attributes & BLIT_ATTR_INVERSE)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";7");
            if (session->terminal_attributes & BLIT_ATTR_STRIKE)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";9");
            if (session->terminal_attributes & BLIT_ATTR_CONCEAL)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";8");
            if (session->terminal_attributes & BLIT_ATTR_FRAMED)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, "%s",
                                 framed_sgr(session->terminal_attributes));
            if (BLIT_SHADOW_KIND(session->terminal_attributes))
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";66:%u:%d%s",
                                 BLIT_SHADOW_KIND(session->terminal_attributes),
                                 (session->terminal_attributes & BLIT_ATTR_SHADOW_THICK) ? 2 : 1,
                                 (session->terminal_attributes & BLIT_ATTR_SHADOW_FLUSH) ? ":0" : "");
            if (BLIT_ICON_PEN(session->terminal_attributes))
                used += snprintf(reply + used, sizeof(reply) - (size_t)used, ";68:%u",
                                 BLIT_ICON_PEN(session->terminal_attributes));
            if (session->terminal_foreground_set)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used,
                                 ";38:2::%u:%u:%u",
                                 session->terminal_foreground >> 16 & 255U,
                                 session->terminal_foreground >> 8 & 255U,
                                 session->terminal_foreground & 255U);
            if (session->terminal_background_set)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used,
                                 ";48:2::%u:%u:%u",
                                 session->terminal_background >> 16 & 255U,
                                 session->terminal_background >> 8 & 255U,
                                 session->terminal_background & 255U);
            if (session->terminal_underline_color_set)
                used += snprintf(reply + used, sizeof(reply) - (size_t)used,
                                 ";58:2::%u:%u:%u",
                                 session->terminal_underline_color >> 16 & 255U,
                                 session->terminal_underline_color >> 8 & 255U,
                                 session->terminal_underline_color & 255U);
            snprintf(reply + used, sizeof(reply) - (size_t)used, "m\033\\");
            terminal_write_reply(session, reply);
        } else if (strcmp(query, "s") == 0) {
            /* DECSLRM. The left/right margins exist since issue #3, and a
               client that saves and restores settings around a mode switch
               has to be able to read them back. */
            snprintf(reply, sizeof(reply), "\033P1$r%d;%ds\033\\",
                     surface_line_start(surface) + 1,
                     surface_line_end(surface) + 1);
            terminal_write_reply(session, reply);
        } else if (strcmp(query, "\"q") == 0) {
            /* DECSCA, from the pen's protection bit (issue #2). 1 is
               protected, 2 is not; DEC uses 2 rather than 0 in the report. */
            snprintf(reply, sizeof(reply), "\033P1$r%d\"q\033\\",
                     (session->terminal_attributes & BLIT_ATTR_PROTECTED) ?
                     1 : 2);
            terminal_write_reply(session, reply);
        } else if (strcmp(query, "\"p") == 0) {
            /* DECSCL. Blit does not select a conformance level -- there is
               one and it is fixed -- so this reports the level DA1 reports,
               with 8-bit controls off. Reporting something DA1 contradicts
               would be worse than refusing. */
            terminal_write_reply(session, "\033P1$r62;1\"p\033\\");
        } else if (strcmp(query, "t") == 0) {
            /* DECSLPP: lines per page. The same height /v1/surfaces reports
               and the same value XTGETTCAP answers for `lines`. */
            snprintf(reply, sizeof(reply), "\033P1$r%dt\033\\",
                     surface->height);
            terminal_write_reply(session, reply);
        } else if (strcmp(query, "$|") == 0) {
            /* DECSCPP: columns per page. */
            snprintf(reply, sizeof(reply), "\033P1$r%d$|\033\\",
                     surface->width);
            terminal_write_reply(session, reply);
        } else if (strcmp(query, "*|") == 0) {
            /* DECSNLS: lines per screen. Blit has one page, so this is the
               page height. */
            snprintf(reply, sizeof(reply), "\033P1$r%d*|\033\\",
                     surface->height);
            terminal_write_reply(session, reply);
        } else if (strcmp(query, "*x") == 0) {
            /* DECSACE: the extent DECCARA and DECRARA act on (issue #2). */
            snprintf(reply, sizeof(reply), "\033P1$r%d*x\033\\",
                     session->terminal_attribute_extent_stream ? 2 : 1);
            terminal_write_reply(session, reply);
        } else {
            terminal_write_reply(session, "\033P0$r\033\\");
        }
    } else if (strncmp(payload, "+q", 2) == 0) {
        terminal_report_termcap(session, surface, payload + 2);
    }
}

static void terminal_put_codepoint(BlitSession *session, BlitSurface *surface,
                                   uint32_t codepoint, int cell_width);
static void terminal_put_cluster(BlitSession *session, BlitSurface *surface,
                                  const BlitCellCluster *cluster);

/* One SGR parameter: its value and any ':' sub-parameters. An empty field
   is -1, which is how T.416 leaves the colour space out of 38:2::r:g:b. */
typedef struct {
    int value;
    int sub[6];
    int subs;
} BlitSgrParameter;

static int sgr_rgb(int r, int g, int b, uint32_t *colour)
{
    if (r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255) return 0;
    *colour = (uint32_t)(r << 16) | (uint32_t)(g << 8) | (uint32_t)b;
    return 1;
}

static void terminal_string_reset(BlitSession *session)
{
    free(session->terminal_string_heap);
    session->terminal_string_heap = NULL;
    session->terminal_string_heap_length = 0;
    session->terminal_string_heap_capacity = 0;
    session->terminal_string_overflow = 0;
    session->terminal_string_length = 0;
}

static void terminal_string_append(BlitSession *session,
                                   const unsigned char *bytes, size_t count)
{
    /* Two bytes stay free: a terminator, and the empty data section a
       Kitty header without ';' is given. */
    size_t room = sizeof(session->terminal_string) - 2 -
        (size_t)session->terminal_string_length;
    size_t used;
    if (session->terminal_string_overflow) return;
    if (session->terminal_string_heap == NULL && count <= room) {
        memcpy(session->terminal_string + session->terminal_string_length,
               bytes, count);
        session->terminal_string_length += (int)count;
        return;
    }
    if (session->terminal_string_type != 'P') {
        /* OSC and APC stay bounded by the inline buffer, as before. An OSC
           cut short is marked, so OSC 52 never stores a clipboard cut at a
           base64 quartet that would look whole (security review SR-23). */
        if (count > room) {
            count = room;
            if (session->terminal_string_type == ']')
                session->terminal_string_overflow = 1;
        }
        memcpy(session->terminal_string + session->terminal_string_length,
               bytes, count);
        session->terminal_string_length += (int)count;
        return;
    }
    used = session->terminal_string_heap != NULL ?
        session->terminal_string_heap_length :
        (size_t)session->terminal_string_length;
    if (used + count + 1 > BLIT_TERMINAL_DCS_MAX) {
        session->terminal_string_overflow = 1;
        return;
    }
    if (used + count + 1 > session->terminal_string_heap_capacity) {
        size_t capacity = session->terminal_string_heap_capacity ?
            session->terminal_string_heap_capacity : 65536U;
        char *grown;
        while (capacity < used + count + 1) capacity *= 2;
        if (capacity > BLIT_TERMINAL_DCS_MAX) capacity = BLIT_TERMINAL_DCS_MAX;
        grown = (char *)realloc(session->terminal_string_heap, capacity);
        if (grown == NULL) {
            session->terminal_string_overflow = 1;
            return;
        }
        if (session->terminal_string_heap == NULL)
            memcpy(grown, session->terminal_string, used);
        session->terminal_string_heap = grown;
        session->terminal_string_heap_capacity = capacity;
    }
    memcpy(session->terminal_string_heap + used, bytes, count);
    session->terminal_string_heap_length = used + count;
}

static void terminal_apply_sgr(BlitSession *session, const char *sequence)
{
    BlitSgrParameter params[32];
    int count = 0;
    const char *cursor = sequence;
    int i;

    memset(params, 0, sizeof(params));
    /* An empty parameter is 0; an empty sub-parameter is -1. */
    while (*cursor != '\0' && *cursor != 'm' && count < 32) {
        BlitSgrParameter *param = &params[count++];
        char *end;
        param->value = *cursor >= '0' && *cursor <= '9' ?
            (int)strtol(cursor, &end, 10) : 0;
        if (*cursor >= '0' && *cursor <= '9') cursor = end;
        while (*cursor == ':') {
            int value = -1;
            ++cursor;
            if (*cursor >= '0' && *cursor <= '9') {
                value = (int)strtol(cursor, &end, 10);
                cursor = end;
            }
            if (param->subs < 6) param->sub[param->subs++] = value;
        }
        if (*cursor == ';') ++cursor;
        else if (*cursor != 'm' && *cursor != '\0') ++cursor;
    }
    if (count == 0)
        params[count++].value = 0;
    for (i = 0; i < count; ++i) {
        const BlitSgrParameter *param = &params[i];
        int value = param->value;
        if (value == 0) {
            session->terminal_foreground = 0;
            session->terminal_background = 0;
            session->terminal_underline_color = 0;
            session->terminal_attributes = 0;
            session->terminal_foreground_set = 0;
            session->terminal_background_set = 0;
            session->terminal_underline_color_set = 0;
        } else if (value == 1) {
            session->terminal_attributes |= BLIT_ATTR_BOLD;
        } else if (value == 2) {
            session->terminal_attributes |= BLIT_ATTR_DIM;
        } else if (value == 3) {
            session->terminal_attributes |= BLIT_ATTR_ITALIC;
        } else if (value == 4) {
            /* 4:0 is no underline; 4:1 single, 4:2 double, 4:3 curly, 4:4
               dotted and 4:5 dashed are all drawn as the one underline Blit
               has. */
            if (param->subs > 0 && param->sub[0] == 0)
                session->terminal_attributes &= (uint32_t)~BLIT_ATTR_UNDERLINE;
            else
                session->terminal_attributes |= BLIT_ATTR_UNDERLINE;
        } else if (value == 5 || value == 6) {
            session->terminal_attributes |= BLIT_ATTR_BLINK;
        } else if (value == 7) {
            session->terminal_attributes |= BLIT_ATTR_INVERSE;
        } else if (value == 10) {
            /* Gitea #212: the primary font. */
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_FACE_ALL;
        } else if (value >= 11 && value <= 19) {
            /* A bound slot's face; an unbound one changes nothing (the
               Linux console's SGR 11 is another thing, and programs written
               for it send it). */
            unsigned face = session->terminal_font_slots[value - 10];
            if (face) {
                session->terminal_attributes &= (uint32_t)~BLIT_ATTR_FACE_ALL;
                session->terminal_attributes |= (uint32_t)face << BLIT_ATTR_FACE_SHIFT;
            }
        } else if (value == 22) {
            session->terminal_attributes &=
                (uint32_t)~(BLIT_ATTR_BOLD | BLIT_ATTR_DIM);
        } else if (value == 23) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_ITALIC;
        } else if (value == 24) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_UNDERLINE;
        } else if (value == 25) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_BLINK;
        } else if (value == 27) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_INVERSE;
        } else if (value == 8) {
            session->terminal_attributes |= BLIT_ATTR_CONCEAL;
        } else if (value == 28) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_CONCEAL;
        } else if (value == 9) {
            session->terminal_attributes |= BLIT_ATTR_STRIKE;
        } else if (value == 29) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_STRIKE;
        } else if (value == 51) {
            /* ADR 0210: framed. Blit's sub-parameters: 51:3 the default
               button's thick frame, 51:2 and 51:4 a Slate light and dark
               title bar's rows, 51:5 a rule along the bottom only.
               ECMA-48 frames all four sides; Blit draws the top and
               bottom only. An unknown sub-parameter is plain 51. */
            int sub = param->subs > 0 ? param->sub[0] : 1;
            unsigned kind = sub >= 0 && sub <= 7 ? blit_framed_kind_for_sgr[sub] : 0;
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_FRAMED_ALL;
            session->terminal_attributes |= (uint32_t)(BLIT_ATTR_FRAMED |
                (kind << BLIT_ATTR_FRAMED_SHIFT));
        } else if (value == 54) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_FRAMED_ALL;
        } else if (value == 66) {
            /* ADR 0211: Blit's drop shadow, 66:kind:width:inset (width 1 or
               2 px, 2 if left out; inset 1, just outside a frame glyph's
               line, or 0, at the cell's edge; 1 if left out). Only the
               colon form: 66;1;2 would be three SGRs. 66 with no kind, or
               kind 0, ends it, as 67 does; an unknown kind, width or inset
               leaves the pen alone. */
            int kind = param->subs > 0 ? param->sub[0] : 0;
            int width = param->subs > 1 && param->sub[1] >= 0 ? param->sub[1] : 2;
            int inset = param->subs > 2 && param->sub[2] >= 0 ? param->sub[2] : 1;
            if (kind <= 0)
                session->terminal_attributes &= (uint32_t)~BLIT_ATTR_SHADOW_ALL;
            else if (kind <= 5 && (width == 1 || width == 2) && (inset == 0 || inset == 1)) {
                session->terminal_attributes &= (uint32_t)~BLIT_ATTR_SHADOW_ALL;
                session->terminal_attributes |= (uint32_t)((unsigned)kind << BLIT_ATTR_SHADOW_SHIFT) |
                    (width == 2 ? BLIT_ATTR_SHADOW_THICK : 0) |
                    (inset == 0 ? BLIT_ATTR_SHADOW_FLUSH : 0);
            }
        } else if (value == 67) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_SHADOW_ALL;
        } else if (value == 68) {
            /* ADR 0221: the icon pen of Blit's colour icons, 68:v (1 auto,
               2 black, 3 white). Only the colon form, as 66. 68 with no value,
               or 68:0, is colour, as 69 is; an unknown value leaves the pen
               alone. */
            int pen = param->subs > 0 ? param->sub[0] : 0;
            if (pen <= 0)
                session->terminal_attributes &= (uint32_t)~BLIT_ATTR_ICON_PEN_ALL;
            else if (pen <= 3) {
                session->terminal_attributes &= (uint32_t)~BLIT_ATTR_ICON_PEN_ALL;
                session->terminal_attributes |= (uint32_t)pen << BLIT_ATTR_ICON_PEN_SHIFT;
            }
        } else if (value == 69) {
            session->terminal_attributes &= (uint32_t)~BLIT_ATTR_ICON_PEN_ALL;
        } else if (value == 39) {
            session->terminal_foreground_set = 0;
        } else if (value == 49) {
            session->terminal_background_set = 0;
        } else if (value == 59) {
            session->terminal_underline_color_set = 0;
        } else if (value >= 30 && value <= 37) {
            session->terminal_foreground = terminal_ansi_palette(value - 30);
            session->terminal_foreground_set = 1;
        } else if (value >= 40 && value <= 47) {
            session->terminal_background = terminal_ansi_palette(value - 40);
            session->terminal_background_set = 1;
        } else if (value >= 90 && value <= 97) {
            session->terminal_foreground = terminal_ansi_palette(value - 90 + 8);
            session->terminal_foreground_set = 1;
        } else if (value >= 100 && value <= 107) {
            session->terminal_background = terminal_ansi_palette(value - 100 + 8);
            session->terminal_background_set = 1;
        } else if (value == 38 || value == 48 || value == 58) {
            uint32_t color = 0;
            int valid = 0;
            if (param->subs > 0) {
                /* 38:5:n, 38:2:r:g:b, or 38:2:CS:r:g:b with the colour
                   space (empty or not) before the three components. */
                const int *sub = param->sub;
                if (sub[0] == 5 && param->subs >= 2)
                    valid = terminal_indexed_colour(sub[1], &color);
                else if (sub[0] == 2 && param->subs >= 5)
                    valid = sgr_rgb(sub[2], sub[3], sub[4], &color);
                else if (sub[0] == 2 && param->subs == 4)
                    valid = sgr_rgb(sub[1], sub[2], sub[3], &color);
            } else if (i + 1 < count) {
                /* 38;5;n and 38;2;r;g;b take the parameters that follow. */
                int mode = params[++i].value;
                if (mode == 5 && i + 1 < count) {
                    valid = terminal_indexed_colour(params[++i].value, &color);
                } else if (mode == 2 && i + 3 < count) {
                    valid = sgr_rgb(params[i + 1].value, params[i + 2].value,
                                    params[i + 3].value, &color);
                    i += 3;
                }
            }
            if (valid) {
                if (value == 38) {
                    session->terminal_foreground = color;
                    session->terminal_foreground_set = 1;
                } else if (value == 48) {
                    session->terminal_background = color;
                    session->terminal_background_set = 1;
                } else {
                    session->terminal_underline_color = color;
                    session->terminal_underline_color_set = 1;
                }
            }
        }
    }
}

static int terminal_csi_has_mode(const char *sequence, int wanted)
{
    const char *cursor = sequence;
    char *end;
    int value;

    if (*cursor == '?')
        ++cursor;
    while (*cursor != '\0' && *cursor != 'h' && *cursor != 'l') {
        if (*cursor == ';') {
            ++cursor;
            continue;
        }
        value = (int)strtol(cursor, &end, 10);
        if (end == cursor) {
            ++cursor;
            continue;
        }
        if (value == wanted)
            return 1;
        cursor = end;
    }
    return 0;
}

/* The VT500 rectangular area operations (issue #2).
 *
 * All of them name a rectangle as Pt;Pl;Pb;Pr -- top, left, bottom, right,
 * one-based and inclusive. An omitted or zero coordinate is the page edge.
 * The rectangle is page-relative, *not* margin-relative: left/right margins
 * (issue #3) confine the operations that shift a line, and these do not
 * shift anything. Origin mode is the exception, and the only place margins
 * enter here: with DECOM set a coordinate is relative to the top-left of the
 * margins and clamps to them.
 *
 * Returns 0 when the rectangle is empty or inverted, in which case the whole
 * operation is ignored rather than clamped or partly applied -- the rule
 * DECSTBM and DECSLRM already follow for their own out-of-order pairs. */
typedef struct {
    int top;
    int left;
    int bottom;
    int right;
} BlitRectangle;

static int terminal_rectangle(const BlitSession *session,
                              const BlitSurface *surface, const int *params,
                              int param_count, int offset, int stream,
                              BlitRectangle *rectangle)
{
    int origin_top = 0;
    int origin_left = 0;
    int limit_bottom = surface->height - 1;
    int limit_right = surface->width - 1;
    int value;

    if (session->terminal_origin_mode) {
        origin_top = surface->scroll_top;
        origin_left = surface_line_start(surface);
        limit_bottom = surface->scroll_bottom;
        limit_right = surface_line_end(surface);
    }
    value = param_count > offset ? params[offset] : 0;
    rectangle->top = value > 0 ? origin_top + value - 1 : origin_top;
    value = param_count > offset + 1 ? params[offset + 1] : 0;
    rectangle->left = value > 0 ? origin_left + value - 1 : origin_left;
    value = param_count > offset + 2 ? params[offset + 2] : 0;
    rectangle->bottom = value > 0 ? origin_top + value - 1 : limit_bottom;
    value = param_count > offset + 3 ? params[offset + 3] : 0;
    rectangle->right = value > 0 ? origin_left + value - 1 : limit_right;
    if (rectangle->top < origin_top) rectangle->top = origin_top;
    if (rectangle->left < origin_left) rectangle->left = origin_left;
    if (rectangle->bottom > limit_bottom) rectangle->bottom = limit_bottom;
    if (rectangle->right > limit_right) rectangle->right = limit_right;
    if (rectangle->top > rectangle->bottom)
        return 0;
    /* A stream extent runs from the first corner to the last in reading
       order, so its columns need not be in order: DECSACE 2 with Pl 4 and Pr
       2 is the run from column 4 of the first row to column 2 of the last,
       which a rectangle could not express. */
    return stream || rectangle->left <= rectangle->right;
}

static void terminal_damage_rectangle(BlitSurface *surface,
                                      const BlitRectangle *rectangle)
{
    mark_surface_damage_rect(surface, rectangle->left, rectangle->top,
                             rectangle->right - rectangle->left + 1,
                             rectangle->bottom - rectangle->top + 1);
}

/* DECFRA: fill a rectangle with one character, in the current pen.
 *
 * Pc is a character code, and DEC restricts it to the printable ranges; a
 * value outside them is not a character to fill with, so the operation is
 * ignored rather than filling with something invented. */
static void terminal_fill_rectangle(BlitSession *session, BlitSurface *surface,
                                    const int *params, int param_count)
{
    BlitRectangle rectangle;
    int code = param_count > 0 ? params[0] : 0;
    int x;
    int y;

    if (!((code >= 32 && code <= 126) || (code >= 160 && code <= 255)))
        return;
    if (!terminal_rectangle(session, surface, params, param_count, 1, 0,
                            &rectangle))
        return;
    for (y = rectangle.top; y <= rectangle.bottom; ++y) {
        for (x = rectangle.left; x <= rectangle.right; ++x) {
            terminal_clear_wide_overlap(surface, x, y);
            surface->rows[y].cells[x].codepoint = (uint32_t)code;
            surface->rows[y].cells[x].combining_count = 0;
            surface->rows[y].cells[x].attributes = session->terminal_attributes;
            surface->rows[y].cells[x].foreground = session->terminal_foreground_set ?
                session->terminal_foreground + 1 : 0;
            surface->rows[y].cells[x].background = session->terminal_background_set ?
                session->terminal_background + 1 : 0;
            surface->rows[y].cells[x].underline_color = 0;
            surface->rows[y].cells[x].link = session->terminal_link;
        }
        terminal_normalize_wide_row(surface, y);
    }
    terminal_damage_rectangle(surface, &rectangle);
}

/* DECERA erases every cell in the rectangle; DECSERA erases only the cells
   DECSCA has not protected. Both leave the pen's background behind, which is
   the BCE behaviour the rest of the engine has. */
static void terminal_erase_rectangle(BlitSession *session,
                                     BlitSurface *surface, const int *params,
                                     int param_count, int selective)
{
    BlitRectangle rectangle;
    int y;

    if (!terminal_rectangle(session, surface, params, param_count, 0, 0,
                            &rectangle))
        return;
    for (y = rectangle.top; y <= rectangle.bottom; ++y) {
        terminal_erase_span(session, surface, y, rectangle.left,
                            rectangle.right, selective);
        terminal_normalize_wide_row(surface, y);
    }
    terminal_damage_rectangle(surface, &rectangle);
}

/* DECCRA: copy a rectangle.
 *
 * A complete-cell row snapshot plus vertical memmove ordering gives the
 * same result as reading the whole source before writing any destination.
 * Scratch storage is bounded by one row, allocated only for combining marks.
 * This changes cells only, not retained graphics (ADR0175). */
static void terminal_copy_rectangle(const BlitSession *session,
                                    BlitSurface *surface, const int *params,
                                    int param_count)
{
    BlitCell cells[BLIT_MAX_CELL_COLS];
    BlitRow row = {cells, NULL, BLIT_MAX_CELL_COLS};
    BlitRectangle source;
    BlitRectangle destination;
    int origin_top = session->terminal_origin_mode ? surface->scroll_top : 0;
    int origin_left = session->terminal_origin_mode ?
        surface_line_start(surface) : 0;
    int limit_bottom = session->terminal_origin_mode ?
        surface->scroll_bottom : surface->height - 1;
    int limit_right = session->terminal_origin_mode ?
        surface_line_end(surface) : surface->width - 1;
    int coordinates[4];
    int top;
    int left;
    int height;
    int width;
    int x;
    int y;
    int first, stop, step;

    /* DEC clamps page selectors to the last available page. There is only
       one active page here, regardless of the inactive alternate buffer. */
    for (x = 0; x < 4; ++x) {
        int extent = (x & 1) ? limit_right - origin_left + 1 :
                              limit_bottom - origin_top + 1;
        coordinates[x] = x < param_count ? params[x] : 0;
        if (coordinates[x] > extent) coordinates[x] = extent;
    }
    if (!terminal_rectangle(session, surface, coordinates, 4, 0, 0,
                            &source))
        return;
    top = param_count > 5 && params[5] > 0 ?
        origin_top + params[5] - 1 : origin_top;
    left = param_count > 6 && params[6] > 0 ?
        origin_left + params[6] - 1 : origin_left;
    if (top > limit_bottom) top = limit_bottom;
    if (left > limit_right) left = limit_right;
    if (top < origin_top || left < origin_left) return;
    height = source.bottom - source.top + 1;
    width = source.right - source.left + 1;
    if (top + height > limit_bottom + 1)
        height = limit_bottom + 1 - top;
    if (left + width > limit_right + 1)
        width = limit_right + 1 - left;
    if (height <= 0 || width <= 0)
        return;
    if (top == source.top && left == source.left) return;
    /* Gitea #120: what a real drag through Hibr's hold actually copies. */
    ++rectangle_copy_stats.copies;
    rectangle_copy_stats.cells += (unsigned long long)width * (unsigned long long)height;
    first = top > source.top ? height - 1 : 0;
    stop = top > source.top ? -1 : height;
    step = top > source.top ? -1 : 1;
    for (y = first; y != stop; y += step) {
        blit_row_copy(&row, 0, &surface->rows[source.top + y], source.left, width);
        /* Only old boundary partners can be outside the overwritten range.
           Do this before installing any copied owner/continuation pair. */
        terminal_clear_wide_overlap(surface, left, top + y);
        terminal_clear_wide_overlap(surface, left + width - 1, top + y);
        blit_row_copy(&surface->rows[top + y], left, &row, 0, width);
        if (cells[0].attributes & BLIT_ATTR_CONTINUATION)
            terminal_clear_cell(surface, left, top + y);
        if (cells[width - 1].attributes & BLIT_ATTR_WIDE)
            terminal_clear_cell(surface, left + width - 1, top + y);
        terminal_normalize_wide_row(surface, top + y);
    }
    free(row.marks);
    destination.top = top;
    destination.left = left;
    destination.bottom = top + height - 1;
    destination.right = left + width - 1;
    terminal_damage_rectangle(surface, &destination);
}

/* DECCARA sets attributes inside a rectangle and DECRARA toggles them.
 *
 * Only the four VT500 names are accepted -- bold, underline, blink, inverse
 * -- plus their clearing forms for DECCARA. An SGR parameter outside that set
 * is ignored rather than applied, because these operations change attributes
 * and not colours, and accepting 38;2;r;g;b here would be inventing a
 * sequence.
 *
 * DECSACE decides the extent: a rectangle by default, or the stream from the
 * first corner to the last in reading order. */
static void terminal_attribute_rectangle(BlitSession *session,
                                         BlitSurface *surface,
                                         const int *params, int param_count,
                                         int reverse)
{
    BlitRectangle rectangle;
    uint32_t set = 0;
    uint32_t clear = 0;
    int index;
    int x;
    int y;

    if (!terminal_rectangle(session, surface, params, param_count, 0,
                            session->terminal_attribute_extent_stream,
                            &rectangle))
        return;
    for (index = 4; index < param_count; ++index) {
        switch (params[index]) {
        case 0:
            /* For DECCARA, clear all four. For DECRARA, toggle all four. */
            set |= (uint32_t)(BLIT_ATTR_BOLD | BLIT_ATTR_UNDERLINE |
                              BLIT_ATTR_BLINK | BLIT_ATTR_INVERSE);
            if (!reverse) {
                clear |= set;
                set = 0;
            }
            break;
        case 1: set |= BLIT_ATTR_BOLD; break;
        case 4: set |= BLIT_ATTR_UNDERLINE; break;
        case 5: set |= BLIT_ATTR_BLINK; break;
        case 7: set |= BLIT_ATTR_INVERSE; break;
        case 22: if (!reverse) clear |= BLIT_ATTR_BOLD; break;
        case 24: if (!reverse) clear |= BLIT_ATTR_UNDERLINE; break;
        case 25: if (!reverse) clear |= BLIT_ATTR_BLINK; break;
        case 27: if (!reverse) clear |= BLIT_ATTR_INVERSE; break;
        default: break;
        }
    }
    if (set == 0 && clear == 0)
        return;
    for (y = rectangle.top; y <= rectangle.bottom; ++y) {
        int from = rectangle.left;
        int to = rectangle.right;
        if (session->terminal_attribute_extent_stream) {
            /* The stream extent runs from the first corner to the last in
               reading order, so only the first and last rows are partial. */
            from = y == rectangle.top ? rectangle.left : 0;
            to = y == rectangle.bottom ? rectangle.right : surface->width - 1;
        }
        for (x = from; x <= to; ++x) {
            uint32_t attributes = surface->rows[y].cells[x].attributes;
            if (reverse)
                attributes ^= set;
            else
                attributes = (uint32_t)((attributes & ~clear) | set);
            surface->rows[y].cells[x].attributes = attributes;
        }
    }
    if (session->terminal_attribute_extent_stream) {
        rectangle.left = 0;
        rectangle.right = surface->width - 1;
    }
    terminal_damage_rectangle(surface, &rectangle);
}

static void terminal_apply_csi(BlitSession *session, BlitSurface *surface,
                               const char *sequence)
{
    const char *cursor = sequence;
    int private_mode = 0;
    int first = 0;
    int second = 0;
    int has_first = 0;
    int has_second = 0;
    char prefix = 0;
    char command;
    /* The intermediate byte, 0x20..0x2F, which sits between the parameters
       and the final byte. It used to be invisible: `command` was the last
       byte and nothing looked at what came before it, so CSI 1;4$r
       (DECCARA) dispatched to the CSI 1;4r branch and redefined the scroll
       region instead -- a measured collision, issue #2. Every branch for a
       final byte that a VT500 also uses with an intermediate now requires
       this to be zero. */
    char intermediate = 0;
    int params[16];
    int param_count = 0;

    /* Any cursor-addressing/control sequence consumes a deferred wrap. */
    session->terminal_wrap_pending = 0;

    if (*cursor == '?' || *cursor == '>' || *cursor == '<' ||
        *cursor == '=') {
        prefix = *cursor;
        private_mode = prefix == '?';
        ++cursor;
    }
    /* The final byte is the CSI command.  SGR is allowed to carry more
       than two parameters (Hibr uses 0;38;2;r;g;b for truecolor), so do not
       infer the command from only the first two parameters. */
    command = sequence[strlen(sequence) - 1];

    /* Parse the whole parameter list once. first/second are the first two,
       so every existing branch reads what it always did; the rectangular
       operations need up to eight. An omitted parameter is recorded as 0,
       which is how each of them spells "the default". */
    {
        const char *scan = cursor;
        while (param_count < (int)(sizeof(params) / sizeof(params[0]))) {
            int value = 0;
            int present = 0;
            if (*scan >= '0' && *scan <= '9')
                present = terminal_number(&scan, &value);
            params[param_count++] = value;
            if (param_count == 1)
                has_first = present;
            else if (param_count == 2)
                has_second = present;
            if (*scan != ';')
                break;
            ++scan;
        }
        if (param_count > 0)
            first = params[0];
        if (param_count > 1)
            second = params[1];
        /* The intermediate is whatever sits between the parameters and the
           final byte. */
        if (*scan >= 0x20 && *scan <= 0x2f && scan[1] != '\0')
            intermediate = *scan;
    }
    /* Keep `cursor` where the original parse left it: after the first two
       parameters, which is what the branches that read it expect. */
    while (*cursor >= '0' && *cursor <= '9') {
        int ignored = 0;
        terminal_number(&cursor, &ignored);
        break;
    }
    if (*cursor == ';') {
        ++cursor;
        {
            int ignored = 0;
            terminal_number(&cursor, &ignored);
        }
    }
    if ((prefix == '>' || prefix == '<' || prefix == '=') &&
        intermediate == 0 && command == 'u') {
        unsigned screen = session->terminal_alternate ? 1 : 0;
        unsigned *flags = &session->terminal_keyboard_flags[screen];
        unsigned *depth = &session->terminal_keyboard_depth[screen];
        unsigned *stack = session->terminal_keyboard_stack[screen];
        unsigned requested = (unsigned)first & 31u;
        if (prefix == '>') {
            if (*depth == 16) {
                memmove(stack, stack + 1, 15 * sizeof(*stack));
                --*depth;
            }
            stack[(*depth)++] = *flags;
            *flags = requested;
        } else if (prefix == '<') {
            unsigned count = !has_first || first == 0 ? 1u : (unsigned)first;
            if (count > *depth) { *depth = 0; *flags = 0; }
            else { *depth -= count; *flags = stack[*depth]; }
        } else {
            int mode = !has_second || second == 0 ? 1 : second;
            if (mode == 1) *flags = requested;
            else if (mode == 2) *flags |= requested;
            else if (mode == 3) *flags &= ~requested;
        }
        return;
    }
    if (prefix == '>' && command == 'c' && (!has_first || first == 0)) {
        terminal_write_reply(session, "\033[>1;10;0c");
        return;
    }
    if (prefix == '>' && command == 'q') {
        terminal_write_reply(session, "\033P>|Blit(" BLIT_BUILD_VERSION ")\033\\");
        return;
    }
    if (prefix == '=' && command == 'c' && (!has_first || first == 0)) {
        /* DA3, the unit id: xterm's answer, a zero id. */
        terminal_write_reply(session, "\033P!|00000000\033\\");
        return;
    }
    if (prefix == '<' || prefix == '=')
        return;
    /* CSI > ... m is the modifyOtherKeys family, not SGR.  It changes
       keyboard encoding and must never alter the cell attributes. */
    if (prefix == '>')
        return;
    /* XTSMGRAPHICS: CSI ? Pi ; Pa ; Pv S, answered CSI ? Pi ; Ps ; Pv S.
       This is the query an application sends to decide whether to use sixel
       at all, so it has to be answered before the final byte reaches the
       scroll branch -- where it used to land, scrolling the screen by a line
       and then not replying. Issue #1. */
    if (private_mode && command == 'S') {
        char reply[64];
        int item = has_first ? first : 0;
        int action = has_second ? second : 0;
        if (item == 1) {
            /* Colour registers. The count is fixed, so a read and a read of
               the maximum are the same answer and a reset is already at its
               only value; only an attempt to set it fails. */
            if (action == 1 || action == 2 || action == 4)
                snprintf(reply, sizeof(reply), "\033[?1;0;%dS",
                         BLIT_SIXEL_COLOR_REGISTERS);
            else if (action == 3)
                snprintf(reply, sizeof(reply), "\033[?1;3;%dS",
                         BLIT_SIXEL_COLOR_REGISTERS);
            else
                snprintf(reply, sizeof(reply), "\033[?1;2;0S");
        } else if (item == 2) {
            /* Sixel geometry, reported as width then height. */
            if (action == 1 || action == 2 || action == 4)
                snprintf(reply, sizeof(reply), "\033[?2;0;%d;%dS",
                         BLIT_SIXEL_MAX_WIDTH, BLIT_SIXEL_MAX_HEIGHT);
            else if (action == 3)
                snprintf(reply, sizeof(reply), "\033[?2;3;%d;%dS",
                         BLIT_SIXEL_MAX_WIDTH, BLIT_SIXEL_MAX_HEIGHT);
            else
                snprintf(reply, sizeof(reply), "\033[?2;2;0S");
        } else {
            /* Ps=1 is "error": an unrecognised item, which includes ReGIS
               (Pi=3) because this build has no ReGIS decoder. */
            snprintf(reply, sizeof(reply), "\033[?%d;1;0S", item);
        }
        terminal_write_reply(session, reply);
        return;
    }
    /* CSI ? Ps ; Ps T is xterm's reset-title-modes, not scroll-down. It is
       not implemented, but it must not scroll. */
    if (private_mode && command == 'T')
        return;
    if (private_mode && (command == 'h' || command == 'l')) {
        int enabled = command == 'h';
        if (terminal_csi_has_mode(sequence, 47) ||
            terminal_csi_has_mode(sequence, 1047) ||
            terminal_csi_has_mode(sequence, 1049)) {
            if (enabled) {
                int alternate_mode = terminal_csi_has_mode(sequence, 1049) ?
                    1049 : terminal_csi_has_mode(sequence, 1047) ?
                    1047 : 47;
                terminal_enter_alternate(session, surface, alternate_mode);
            }
            else
                terminal_leave_alternate(session, surface);
        }
        if (terminal_csi_has_mode(sequence, 1048)) {
            if (enabled) {
                session->terminal_dec_cursor_saved = 1;
                session->terminal_dec_cursor_saved_x = surface->cursor_x;
                session->terminal_dec_cursor_saved_y = surface->cursor_y;
            } else if (session->terminal_dec_cursor_saved) {
                surface->cursor_x = session->terminal_dec_cursor_saved_x;
                surface->cursor_y = session->terminal_dec_cursor_saved_y;
                if (surface->cursor_x >= surface->width)
                    surface->cursor_x = surface->width - 1;
                if (surface->cursor_y >= surface->height)
                    surface->cursor_y = surface->height - 1;
                mark_cursor_damage(surface, surface->cursor_x,
                                   surface->cursor_y);
            }
        }
        if (terminal_csi_has_mode(sequence, 1))
            session->terminal_application_cursor = enabled;
        if (terminal_csi_has_mode(sequence, 6)) {
            session->terminal_origin_mode = enabled;
            surface->cursor_x = 0;
            surface->cursor_y = enabled ? surface->scroll_top : 0;
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
        }
        if (terminal_csi_has_mode(sequence, 66))
            session->terminal_application_keypad = enabled;
        if (terminal_csi_has_mode(sequence, 1004))
            session->terminal_focus_reporting = enabled;
        if (terminal_csi_has_mode(sequence, 2004))
            session->terminal_bracketed_paste = enabled;
        if (terminal_csi_has_mode(sequence, 1000) ||
            terminal_csi_has_mode(sequence, 1002) ||
            terminal_csi_has_mode(sequence, 1003) ||
            terminal_csi_has_mode(sequence, 9)) {
            if (enabled) {
                if (terminal_csi_has_mode(sequence, 1003))
                    session->terminal_mouse_mode = 1003;
                else if (terminal_csi_has_mode(sequence, 1002))
                    session->terminal_mouse_mode = 1002;
                else if (terminal_csi_has_mode(sequence, 1000))
                    session->terminal_mouse_mode = 1000;
                else
                    session->terminal_mouse_mode = 9;
            } else {
                session->terminal_mouse_mode = 0;
            }
        }
        if (terminal_csi_has_mode(sequence, 1006))
            session->terminal_mouse_sgr = enabled;
        if (terminal_csi_has_mode(sequence, 1016))
            session->terminal_mouse_pixels = enabled;
        if (terminal_csi_has_mode(sequence, 7701))
            terminal_set_pointer_lock(session, enabled);
        if (terminal_csi_has_mode(sequence, 2026))
            terminal_set_synchronized(session, surface, enabled);
        if (terminal_csi_has_mode(sequence, 25)) {
            int cursor_was_visible = surface->cursor_visible;
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
            surface->cursor_visible = enabled;
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
            /* The cursor is composited into the cached scene texture.  A
             * visibility transition must invalidate the complete surface:
             * the old cursor can otherwise survive as pixels even though the
             * canonical cell state and cursor state are already hidden. */
            if (cursor_was_visible != enabled)
                mark_surface_full_damage(surface);
        }
        if (terminal_csi_has_mode(sequence, 7))
            session->terminal_autowrap = enabled;
        if (terminal_csi_has_mode(sequence, 80)) {
            /* DECSDM. Set is *display* mode -- the image is homed and the
               cursor does not move; reset, the power-up default, is sixel
               scrolling. xterm carried the inverse polarity for years, so a
               client written against old xterm and one written against the
               VT330/VT340 manual ask for opposite things with the same
               sequence; DEC's reading is the one current xterm documents and
               the one Blit follows (issue #11). */
            session->terminal_sixel_display_mode = enabled;
        }
        if (terminal_csi_has_mode(sequence, 8452))
            session->terminal_sixel_cursor_right = enabled;
        if (terminal_csi_has_mode(sequence, 69)) {
            /* DECLRMM (issue #3). Turning it off restores the full width
               rather than remembering the columns, which is what a VT does
               and what makes CSI s unambiguous again. */
            surface->lrmm_enabled = enabled;
            if (!enabled) {
                surface->left_margin = 0;
                surface->right_margin = surface->width - 1;
            } else if (surface->right_margin <= surface->left_margin ||
                       surface->right_margin >= surface->width) {
                /* Enabling the mode before DECSLRM has named any columns
                   means the margins are the full width, not the zero-width
                   pair a freshly zeroed surface would otherwise carry. */
                surface->left_margin = 0;
                surface->right_margin = surface->width - 1;
            }
        }
        return;
    }
    if (private_mode && command == 'p' && has_first &&
        strstr(sequence, "$p") != NULL) {
        int state = 0;
        switch (first) {
        case 1: state = session->terminal_application_cursor ? 1 : 2; break;
        case 6: state = session->terminal_origin_mode ? 1 : 2; break;
        case 7: state = session->terminal_autowrap ? 1 : 2; break;
        case 25: state = surface->cursor_visible ? 1 : 2; break;
        case 47: case 1047: case 1049:
            state = session->terminal_alternate ? 1 : 2; break;
        case 66: state = session->terminal_application_keypad ? 1 : 2; break;
        case 9: case 1000: case 1002: case 1003:
            state = session->terminal_mouse_mode == first ? 1 : 2; break;
        case 1004: state = session->terminal_focus_reporting ? 1 : 2; break;
        case 1006: state = session->terminal_mouse_sgr ? 1 : 2; break;
        case 1016: state = session->terminal_mouse_pixels ? 1 : 2; break;
        case 7701: state = session->terminal_pointer_lock ? 1 : 2; break;
        case 80: state = session->terminal_sixel_display_mode ? 1 : 2; break;
        case 8452:
            state = session->terminal_sixel_cursor_right ? 1 : 2; break;
        case 2004: state = session->terminal_bracketed_paste ? 1 : 2; break;
        case 69: state = surface->lrmm_enabled ? 1 : 2; break;
        case 2026: state = session->terminal_synchronized ? 1 : 2; break;
        default: state = 0; break;
        }
        {
            char reply[64];
            snprintf(reply, sizeof(reply), "\033[?%d;%d$y", first, state);
            terminal_write_reply(session, reply);
        }
        return;
    }
    if (private_mode && command == 'u') {
        /* Never answer a parameterised reply echoed by the PTY. */
        if (!has_first && intermediate == 0) {
            char reply[32];
            snprintf(reply, sizeof(reply), "\033[?%uu",
                     session->terminal_keyboard_flags[session->terminal_alternate ? 1 : 0]);
            terminal_write_reply(session, reply);
        }
        return;
    }
    if (!private_mode && command == 'p' && has_first &&
        strstr(sequence, "$p") != NULL) {
        int state = 0;
        if (first == 4) state = session->terminal_insert_mode ? 1 : 2;
        else if (first == 20) state = session->terminal_newline_mode ? 1 : 2;
        {
            char reply[64];
            snprintf(reply, sizeof(reply), "\033[%d;%d$y", first, state);
            terminal_write_reply(session, reply);
        }
        return;
    }
    if (!private_mode && (command == 'h' || command == 'l') &&
        terminal_csi_has_mode(sequence, 20)) {
        session->terminal_newline_mode = command == 'h';
    }
    if (!private_mode && (command == 'h' || command == 'l') &&
        terminal_csi_has_mode(sequence, 4)) {
        session->terminal_insert_mode = command == 'h';
    } else if (!private_mode && command == 'p' &&
               strstr(sequence, "!p") != NULL) {
        session->terminal_foreground = 0;
        session->terminal_background = 0;
        session->terminal_attributes = 0;
        session->terminal_foreground_set = 0;
        session->terminal_background_set = 0;
        session->terminal_underline_color = 0;
        session->terminal_underline_color_set = 0;
        session->terminal_application_cursor = 0;
        session->terminal_application_keypad = 0;
        session->terminal_origin_mode = 0;
        session->terminal_autowrap = 1;
        session->terminal_newline_mode = 0;
        session->terminal_insert_mode = 0;
        session->terminal_focus_reporting = 0;
        session->terminal_bracketed_paste = 0;
        session->terminal_mouse_mode = 0;
        session->terminal_mouse_sgr = 0;
        session->terminal_mouse_pixels = 0;
        terminal_drop_pointer_lock(session, "reset");
        session->terminal_pointer_depth = 0;
        terminal_set_synchronized(session, surface, 0);
        terminal_sixel_reset_palette(session);
        memset(session->terminal_font_slots, 0, sizeof(session->terminal_font_slots));
        session->terminal_sixel_display_mode = 0;
        session->terminal_sixel_cursor_right = 0;
        surface->cursor_style = 1;
        surface->cursor_visible = 1;
        surface->scroll_top = 0;
        surface->scroll_bottom = surface->height - 1;
        surface->lrmm_enabled = 0;
        surface->left_margin = 0;
        surface->right_margin = surface->width - 1;
        terminal_reset_tabs(surface);
        mark_surface_damage(surface, 0, 0);
    } else if (!private_mode && command == 'b') {
        int count = has_first && first > 0 ? first : 1;
        if (count > BLIT_MAX_CELL_COLS) count = BLIT_MAX_CELL_COLS;
        while (count-- > 0 && session->terminal_last_codepoint != 0) {
            if (session->terminal_emoji_layout && session->terminal_last_cluster.length > 1)
                terminal_put_cluster(session, surface, &session->terminal_last_cluster);
            else terminal_put_codepoint(session, surface,
                                   session->terminal_last_codepoint,
                                   session->terminal_last_width > 0 ?
                                   session->terminal_last_width : 1);
        }
    } else if (!private_mode && intermediate == 0 && command == 'X') {
        int count = has_first && first > 0 ? first : 1;
        int x;
        if (count > surface->width - surface->cursor_x)
            count = surface->width - surface->cursor_x;
        for (x = 0; x < count; ++x)
            terminal_erase_cell(session, surface, surface->cursor_x + x,
                                surface->cursor_y);
        mark_surface_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (!private_mode && command == 'c') {
        if (!has_first || first == 0)
            /* Match Hibr's VT220-compatible primary device identity. */
            terminal_write_reply(session, BLIT_DA1_REPLY);
    } else if (!private_mode && command == 'n' && has_first && first == 5) {
        terminal_write_reply(session, "\033[0n");
    } else if (!private_mode && command == 'n' && has_first && first == 6) {
        char reply[64];
        snprintf(reply, sizeof(reply), "\033[%d;%dR",
                 surface->cursor_y + 1, surface->cursor_x + 1);
        terminal_write_reply(session, reply);
    } else if (!private_mode && intermediate == 0 && command == 't' &&
               has_first && (first == 14 || first == 16 || first == 18 ||
                             first == 19)) {
        char reply[64];
        int cell_w = session->terminal_cell_width > 0 ?
            session->terminal_cell_width : 8;
        int cell_h = session->terminal_cell_height > 0 ?
            session->terminal_cell_height : 16;
        if (first == 14)
            snprintf(reply, sizeof(reply), "\033[4;%d;%dt",
                     surface->height * cell_h, surface->width * cell_w);
        else if (first == 16)
            snprintf(reply, sizeof(reply), "\033[6;%d;%dt", cell_h, cell_w);
        else
            snprintf(reply, sizeof(reply), "\033[%d;%d;%dt",
                     first == 18 ? 8 : 9, surface->height, surface->width);
        terminal_write_reply(session, reply);
    } else if (!private_mode && intermediate == 0 && command == 's') {
        if (surface->lrmm_enabled) {
            /* DECSLRM. Per DEC an out-of-order or out-of-range pair is
               ignored rather than clamped, which is what DECSTBM above does
               with Pt;Pb. */
            int left = has_first && first > 0 ? first - 1 : 0;
            int right = has_second && second > 0 ? second - 1 :
                surface->width - 1;
            if (left >= 0 && right < surface->width && left < right) {
                surface->left_margin = left;
                surface->right_margin = right;
                surface->cursor_x = left;
                surface->cursor_y = session->terminal_origin_mode ?
                    surface->scroll_top : 0;
            }
        } else {
            terminal_save_cursor(session, surface);
        }
    } else if (!private_mode && command == 'u') {
        terminal_restore_cursor(session, surface);
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && (first == 1047 || first == 1049)) {
        if (command == 'h')
            terminal_enter_alternate(session, surface, first);
        else
            terminal_leave_alternate(session, surface);
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 1048) {
        if (command == 'h') {
            session->terminal_dec_cursor_saved = 1;
            session->terminal_dec_cursor_saved_x = surface->cursor_x;
            session->terminal_dec_cursor_saved_y = surface->cursor_y;
        } else if (session->terminal_dec_cursor_saved) {
            surface->cursor_x = session->terminal_dec_cursor_saved_x;
            surface->cursor_y = session->terminal_dec_cursor_saved_y;
            if (surface->cursor_x >= surface->width)
                surface->cursor_x = surface->width - 1;
            if (surface->cursor_y >= surface->height)
                surface->cursor_y = surface->height - 1;
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
        }
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 1) {
        session->terminal_application_cursor = command == 'h';
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 6) {
        session->terminal_origin_mode = command == 'h';
        surface->cursor_x = 0;
        surface->cursor_y = session->terminal_origin_mode ?
            surface->scroll_top : 0;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 66) {
        session->terminal_application_keypad = command == 'h';
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 1004) {
        session->terminal_focus_reporting = command == 'h';
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 2004) {
        session->terminal_bracketed_paste = command == 'h';
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && (first == 1000 || first == 1002 || first == 1003)) {
        session->terminal_mouse_mode = command == 'h' ? first : 0;
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 9) {
        session->terminal_mouse_mode = command == 'h' ? 9 : 0;
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 1006) {
        session->terminal_mouse_sgr = command == 'h';
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 1016) {
        session->terminal_mouse_pixels = command == 'h';
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 7701) {
        terminal_set_pointer_lock(session, command == 'h');
    } else if (private_mode && (command == 'h' || command == 'l') &&
               has_first && first == 25) {
        int cursor_was_visible = surface->cursor_visible;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
        surface->cursor_visible = command == 'h';
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
        if (cursor_was_visible != surface->cursor_visible)
            mark_surface_full_damage(surface);
    } else if (!private_mode && intermediate == '$' && command == 'x') {
        terminal_fill_rectangle(session, surface, params, param_count);
    } else if (!private_mode && intermediate == '$' && command == 'z') {
        terminal_erase_rectangle(session, surface, params, param_count, 0);
    } else if (!private_mode && intermediate == '$' && command == '{') {
        terminal_erase_rectangle(session, surface, params, param_count, 1);
    } else if (!private_mode && intermediate == '$' && command == 'v') {
        terminal_copy_rectangle(session, surface, params, param_count);
    } else if (!private_mode && intermediate == '$' && command == 'r') {
        terminal_attribute_rectangle(session, surface, params, param_count, 0);
    } else if (!private_mode && intermediate == '$' && command == 't') {
        terminal_attribute_rectangle(session, surface, params, param_count, 1);
    } else if (!private_mode && intermediate == '*' && command == 'x') {
        /* DECSACE. 0 and 1 are the rectangle, 2 is the stream; anything else
           leaves the mode alone rather than guessing. */
        if (!has_first || first == 0 || first == 1)
            session->terminal_attribute_extent_stream = 0;
        else if (first == 2)
            session->terminal_attribute_extent_stream = 1;
    } else if (!private_mode && intermediate == '"' && command == 'q') {
        /* DECSCA. 1 protects a cell from DECSERA and DECSED; 0 and 2 clear
           the protection. It applies to cells written from now on, which is
           why it lives in the pen and not on a rectangle. */
        if (has_first && first == 1)
            session->terminal_attributes |= BLIT_ATTR_PROTECTED;
        else
            session->terminal_attributes &=
                (uint32_t)~BLIT_ATTR_PROTECTED;
    } else if (!private_mode && intermediate == 0 && command == 'r') {
        int top = has_first && first > 0 ? first - 1 : 0;
        int bottom = has_second && second > 0 ? second - 1 :
            surface->height - 1;
        if (top >= 0 && bottom < surface->height && top < bottom) {
            surface->scroll_top = top;
            surface->scroll_bottom = bottom;
            surface->cursor_x = 0;
            surface->cursor_y = top;
            mark_surface_damage(surface, 0, top);
        }
    } else if (prefix == 0 && intermediate == 0 && command == 'm') {
        terminal_apply_sgr(session, sequence);
    } else if (!private_mode && intermediate == ' ' && command == 'D') {
        /* Gitea #212: FNT, ECMA-48 8.3.53, "CSI Ps1 ; Ps2 SP D": alternative
           font Ps1 (1-9) is the registry face numbered Ps2, if a cell may
           select it; anything else leaves the slot unbound. Only with both
           parameters (kitty reads one parameter as cursor-back). */
        if (has_first && has_second && first >= 1 && first <= 9)
            session->terminal_font_slots[first] =
                (unsigned char)(font_registry_selectable(second) ? second : 0);
    } else if (!private_mode && intermediate == ' ' && command == 'q') {
        int style = has_first ? first : 0;
        if (style >= 0 && style <= 6) {
            /* DECSCUSR: 0 is the terminal's default blinking block.  Blit
               records the VT style even when the backend does not animate
               the blinking variants. */
            surface->cursor_style = style == 0 ? 1 : style;
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
        }
    } else if (command == 'H' || command == 'f') {
        surface->cursor_y = has_first && first > 0 ? first - 1 : 0;
        if (session->terminal_origin_mode)
            surface->cursor_y += surface->scroll_top;
        surface->cursor_x = has_second && second > 0 ? second - 1 : 0;
        /* Origin mode makes a position relative to the margins and clamps to
           them, horizontally as well as vertically once DECLRMM is set
           (issue #3). Without DECLRMM the left margin is zero and the right
           is width-1, so this is the clamp that was already here. */
        if (session->terminal_origin_mode) {
            surface->cursor_x += surface_line_start(surface);
            if (surface->cursor_y < surface->scroll_top)
                surface->cursor_y = surface->scroll_top;
            if (surface->cursor_y > surface->scroll_bottom)
                surface->cursor_y = surface->scroll_bottom;
            if (surface->cursor_x < surface_line_start(surface))
                surface->cursor_x = surface_line_start(surface);
            if (surface->cursor_x > surface_line_end(surface))
                surface->cursor_x = surface_line_end(surface);
        } else if (surface->cursor_y >= surface->height)
            surface->cursor_y = surface->height - 1;
        if (surface->cursor_x >= surface->width)
            surface->cursor_x = surface->width - 1;
        session->terminal_wrap_pending = 0;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (intermediate == 0 && (command == 'A' || command == 'B' ||
                                     command == 'C' || command == 'D')) {
        /* Only without an intermediate: `CSI n SP A..D` are ECMA-48's
           SR, GSM, GSS and FNT, not cursor movements (FNT, font
           selection, is how a program may one day pick a face). */
        int amount = has_first && first > 0 ? first : 1;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
        if (command == 'A') surface->cursor_y -= amount;
        if (command == 'B') surface->cursor_y += amount;
        if (command == 'C') surface->cursor_x += amount;
        if (command == 'D') surface->cursor_x -= amount;
        if (surface->cursor_x < 0) surface->cursor_x = 0;
        if (session->terminal_origin_mode) {
            if (surface->cursor_y < surface->scroll_top)
                surface->cursor_y = surface->scroll_top;
            if (surface->cursor_y > surface->scroll_bottom)
                surface->cursor_y = surface->scroll_bottom;
        } else if (surface->cursor_y < 0) {
            surface->cursor_y = 0;
        }
        if (surface->cursor_x >= surface->width)
            surface->cursor_x = surface->width - 1;
        if (surface->cursor_y >= surface->height)
            surface->cursor_y = surface->height - 1;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (command == 'a') {
        int amount = has_first && first > 0 ? first : 1;
        surface->cursor_x += amount;
        if (surface->cursor_x >= surface->width)
            surface->cursor_x = surface->width - 1;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (command == 'e') {
        int amount = has_first && first > 0 ? first : 1;
        surface->cursor_y += amount;
        if (session->terminal_origin_mode) {
            if (surface->cursor_y > surface->scroll_bottom)
                surface->cursor_y = surface->scroll_bottom;
        } else if (surface->cursor_y >= surface->height) {
            surface->cursor_y = surface->height - 1;
        }
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (intermediate == 0 && (command == '@' || command == 'P')) {
        int amount = has_first && first > 0 ? first : 1;
        int left = surface_line_start(surface);
        int right = surface_line_end(surface);
        int x;
        /* Insertion and deletion shift within the horizontal margins, so
           cells beyond the right margin keep their content (issue #3).
           Without DECLRMM, right is width-1 and this is the whole line. The
           cursor outside the margins makes the operation a no-op, which is
           what a VT does rather than silently using the full width. */
        if (surface->cursor_x < left || surface->cursor_x > right) {
            amount = 0;
        } else if (amount > right - surface->cursor_x + 1) {
            amount = right - surface->cursor_x + 1;
        }
        if (amount > 0 && command == '@') {
            if (amount == 1 &&
                (surface->rows[surface->cursor_y].cells[surface->cursor_x].attributes &
                 BLIT_ATTR_CONTINUATION)) {
                /* Inserting at the second half of a wide glyph replaces the
                   glyph's two-cell footprint; it must not move the following
                   character left or manufacture an orphan continuation. */
                terminal_clear_cell(surface, surface->cursor_x - 1,
                                    surface->cursor_y);
                terminal_clear_cell(surface, surface->cursor_x,
                                    surface->cursor_y);
            } else {
                blit_row_copy(&surface->rows[surface->cursor_y], surface->cursor_x + amount,
                              &surface->rows[surface->cursor_y], surface->cursor_x,
                              right - amount - surface->cursor_x + 1);
                for (x = surface->cursor_x;
                     x < surface->cursor_x + amount && x <= right; ++x)
                    terminal_clear_cell(surface, x, surface->cursor_y);
            }
        } else if (amount > 0) {
            blit_row_copy(&surface->rows[surface->cursor_y], surface->cursor_x,
                          &surface->rows[surface->cursor_y], surface->cursor_x + amount,
                          right - amount - surface->cursor_x + 1);
            for (x = right - amount + 1; x <= right; ++x)
                terminal_clear_cell(surface, x, surface->cursor_y);
        }
        terminal_normalize_wide_row(surface, surface->cursor_y);
        mark_surface_damage_rect(surface, left, surface->cursor_y,
                                 right - left + 1, 1);
    } else if (command == 'Z') {
        int count = has_first && first > 0 ? first : 1;
        while (count-- > 0 && surface->cursor_x > 0)
            surface->cursor_x = terminal_previous_tab(surface,
                                                      surface->cursor_x);
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (command == 'I') {
        int count = has_first && first > 0 ? first : 1;
        /* CHT stops once the cursor stops moving, at the last column, as CBT
           above stops at the first: the work is bounded by the tab stops in
           the row, not by the count. It looped `count` times -- 65535 calls
           for one `CSI 65535 I`, and a program could send thousands of them
           at a time while every session and the display waited (security
           review SR-16). */
        while (count-- > 0) {
            int next = terminal_next_tab(surface, surface->cursor_x);
            if (next == surface->cursor_x)
                break;
            surface->cursor_x = next;
        }
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (intermediate == 0 && (command == 'L' || command == 'M')) {
        int count = has_first && first > 0 ? first : 1;
        int top = surface->cursor_y;
        int bottom = surface->scroll_bottom;
        int left = surface_line_start(surface);
        int right = surface_line_end(surface);
        /* With left/right margins set, insertion and deletion shift only the
           columns inside them and leave the rest of each row alone. Outside
           them -- which is every client that has not asked for DECLRMM --
           left is 0 and right is width-1, so this is the whole row.
         *
         * A cursor outside the horizontal margins makes the operation a
         * no-op, which is the rule DEC states for the scroll margins and the
         * one ICH/DCH follow above; the vertical half of it is already here
         * in the form of scroll_bottom. */
        if (!surface_cursor_within_margins(surface))
            count = 0;
        else if (count > bottom - top + 1)
            count = bottom - top + 1;
        /* VT line insertion/deletion leaves the cursor at the left margin. */
        surface->cursor_x = left;
        /* Marked even when no row moves: the cursor did. */
        mark_surface_damage_rect(surface, left, top, right - left + 1,
                                 bottom - top + 1);
        terminal_move_rows(session, surface, top, bottom, left, right,
                           command == 'L' ? count : -count);
    } else if (prefix == 0 && intermediate == 0 &&
               (command == 'S' || command == 'T')) {
        int count = has_first && first > 0 ? first : 1;
        int top = surface->scroll_top;
        int bottom = surface->scroll_bottom;
        int left = surface_line_start(surface);
        int right = surface_line_end(surface);
        /* Scrolling the region scrolls only the columns inside the
           horizontal margins (issue #3). */
        terminal_move_rows(session, surface, top, bottom, left, right,
                           command == 'S' ? -count : count);
    } else if (command == 'E' || command == 'F') {
        int count = has_first && first > 0 ? first : 1;
        surface->cursor_y += command == 'E' ? count : -count;
        if (session->terminal_origin_mode) {
            if (surface->cursor_y < surface->scroll_top)
                surface->cursor_y = surface->scroll_top;
            if (surface->cursor_y > surface->scroll_bottom)
                surface->cursor_y = surface->scroll_bottom;
        } else {
            if (surface->cursor_y < 0) surface->cursor_y = 0;
            if (surface->cursor_y >= surface->height)
                surface->cursor_y = surface->height - 1;
        }
        surface->cursor_x = 0;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (command == 'G' || command == '`') {
        surface->cursor_x = has_first && first > 0 ? first - 1 : 0;
        if (surface->cursor_x >= surface->width)
            surface->cursor_x = surface->width - 1;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (command == 'd') {
        surface->cursor_y = has_first && first > 0 ? first - 1 : 0;
        if (session->terminal_origin_mode) {
            surface->cursor_y += surface->scroll_top;
            if (surface->cursor_y > surface->scroll_bottom)
                surface->cursor_y = surface->scroll_bottom;
        } else if (surface->cursor_y >= surface->height)
            surface->cursor_y = surface->height - 1;
        mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
    } else if (command == 'g') {
        int mode = has_first ? first : 0;
        if (mode == 0 && surface->cursor_x >= 0 &&
            surface->cursor_x < surface->width)
            surface->tab_stops[surface->cursor_x] = 0;
        else if (mode == 3)
            memset(surface->tab_stops, 0, sizeof(surface->tab_stops));
    } else if (command == 'J') {
        int mode = has_first ? first : 0;
        int y;
        int start;
        /* With the private prefix this is DECSED, which leaves the cells
           DECSCA protected. It used to be executed as plain ED, erasing them
           -- the same class of collision as CSI 1;4$r being taken for
           DECSTBM, arriving through the prefix instead of the intermediate
           (issue #2). */
        int selective = private_mode;
        if (mode == 0) {
            terminal_erase_span(session, surface, surface->cursor_y,
                                surface->cursor_x, surface->width - 1,
                                selective);
            for (y = surface->cursor_y + 1; y < surface->height; ++y)
                terminal_erase_span(session, surface, y, 0,
                                    surface->width - 1, selective);
        } else if (mode == 1) {
            for (y = 0; y < surface->cursor_y; ++y)
                terminal_erase_span(session, surface, y, 0,
                                    surface->width - 1, selective);
            for (start = 0; start <= surface->cursor_x; ++start)
                terminal_erase_span(session, surface, surface->cursor_y,
                                    start, start, selective);
        } else if (mode == 2) {
            session->terminal_frame_batch = 1;
            for (y = 0; y < surface->height; ++y)
                terminal_erase_span(session, surface, y, 0,
                                    surface->width - 1, selective);
        } else if (mode == 3 && !selective) {
            terminal_scrollback_release(surface);
        }
    } else if (command == 'K') {
        int mode = has_first ? first : 0;
        /* DECSEL with the private prefix, for the same reason. */
        int selective = private_mode;
        if (mode == 0)
            terminal_erase_span(session, surface, surface->cursor_y,
                                surface->cursor_x, surface->width - 1,
                                selective);
        else if (mode == 1)
            terminal_erase_span(session, surface, surface->cursor_y, 0,
                                surface->cursor_x, selective);
        else if (mode == 2)
            terminal_erase_span(session, surface, surface->cursor_y, 0,
                                surface->width - 1, selective);
    }
}

static void terminal_add_combining(BlitSession *session, BlitSurface *surface,
                                   uint32_t codepoint)
{
    int x = session->terminal_wrap_pending ? surface->cursor_x :
        surface->cursor_x - 1;
    int y = surface->cursor_y;
    unsigned char count;
    if (x < 0) return;
    if (surface->rows[y].cells[x].attributes & BLIT_ATTR_CONTINUATION) --x;
    if (x < 0) return;
    count = surface->rows[y].cells[x].combining_count;
    if (!blit_row_add_mark(&surface->rows[y], x, codepoint)) return;
    if (session->terminal_emoji_layout && session->terminal_cluster_active &&
        session->terminal_cluster_x == x && session->terminal_cluster_y == y)
        blit_cell_cluster_init(&session->terminal_last_cluster,
            surface->rows[y].cells[x].codepoint, blit_row_marks(&surface->rows[y], x), count + 1,
            (surface->rows[y].cells[x].attributes & BLIT_ATTR_WIDE) ? 2 : 1);
    mark_surface_damage(surface, x, y);
}

static void terminal_put_codepoint(BlitSession *session, BlitSurface *surface,
                                   uint32_t codepoint, int cell_width)
{
    int glyph_x;
    int unchanged = 0;

    /* Wrapping happens at the right margin and lands on the left one
       (issue #3). Without DECLRMM those are width-1 and 0, which is what
       every one of these comparisons used to say literally. */
    int line_left = surface_line_start(surface);
    int line_right = surface_line_end(surface);

    session->terminal_cluster_active = 0;
    session->terminal_last_codepoint = codepoint;
    if (cell_width == 2 && line_right <= line_left) cell_width = 1;
    if (session->terminal_wrap_pending && session->terminal_autowrap) {
        surface->cursor_x = line_left;
        terminal_index(session, surface);
        session->terminal_wrap_pending = 0;
    }
    /* A two-cell glyph whose second half would fall outside the right margin
       wraps before it is placed, rather than being split across the margin or
       silently narrowed. */
    if (cell_width == 2 && surface->cursor_x >= line_right) {
        if (session->terminal_autowrap) {
            surface->cursor_x = line_left;
            terminal_index(session, surface);
        } else {
            cell_width = 1;
        }
    }
    if (surface->cursor_x > line_right) {
        if (session->terminal_autowrap) {
            surface->cursor_x = line_left;
            terminal_index(session, surface);
        } else {
            surface->cursor_x = line_right;
        }
    }
    session->terminal_last_width = cell_width;
    if (session->terminal_emoji_layout) {
        session->terminal_cluster_x = surface->cursor_x;
        session->terminal_cluster_y = surface->cursor_y;
        blit_cell_cluster_init(&session->terminal_last_cluster, codepoint, NULL, 0, cell_width);
        session->terminal_cluster_active = blit_emoji_child(0, codepoint) != 0;
    }
    /* Gitea #85: written over, a sixel's pixels in these cells go -- the
       same character again included, which the shortcut below skips. */
    if (session->graphics_count > 0)
        terminal_sixel_punch(session, surface, surface->cursor_x, surface->cursor_y, cell_width);
    if (!session->terminal_insert_mode)
        unchanged = terminal_cell_matches(session, surface,
                                          surface->cursor_x,
                                          surface->cursor_y, codepoint,
                                          cell_width);
    if (unchanged)
        goto advance_cursor;
    if (session->terminal_insert_mode) {
        int x;
        blit_row_copy(&surface->rows[surface->cursor_y], surface->cursor_x + cell_width,
                      &surface->rows[surface->cursor_y], surface->cursor_x,
                      surface->width - surface->cursor_x - cell_width);
        for (x = 0; x < cell_width && surface->cursor_x + x < surface->width;
             ++x)
            terminal_clear_cell(surface, surface->cursor_x + x,
                                surface->cursor_y);
    }
    glyph_x = surface->cursor_x;
    if (surface->rows[surface->cursor_y].cells[glyph_x].attributes &
        BLIT_ATTR_CONTINUATION)
        mark_surface_damage(surface, glyph_x - 1, surface->cursor_y);
    terminal_clear_wide_overlap(surface, glyph_x, surface->cursor_y);
    terminal_clear_cell(surface, glyph_x, surface->cursor_y);
    surface->rows[surface->cursor_y].cells[surface->cursor_x].codepoint = codepoint;
    if (session->terminal_foreground_set)
        surface->rows[surface->cursor_y].cells[surface->cursor_x].foreground =
            session->terminal_foreground + 1;
    if (session->terminal_background_set)
        surface->rows[surface->cursor_y].cells[surface->cursor_x].background =
            session->terminal_background + 1;
    if (session->terminal_underline_color_set)
        surface->rows[surface->cursor_y].cells[surface->cursor_x].underline_color =
            session->terminal_underline_color + 1;
    surface->rows[surface->cursor_y].cells[surface->cursor_x].attributes =
        session->terminal_attributes | (cell_width == 2 ? BLIT_ATTR_WIDE : 0);
    surface->rows[surface->cursor_y].cells[surface->cursor_x].link =
        session->terminal_link;
    if (cell_width == 2) {
        terminal_clear_cell(surface, surface->cursor_x + 1,
                            surface->cursor_y);
        surface->rows[surface->cursor_y].cells[surface->cursor_x + 1].attributes =
            BLIT_ATTR_CONTINUATION;
        surface->rows[surface->cursor_y].cells[surface->cursor_x + 1].link =
            session->terminal_link;
    }
    mark_surface_damage_width(surface, glyph_x, surface->cursor_y,
                              cell_width);
advance_cursor:
    if (surface->cursor_x + cell_width > line_right) {
        surface->cursor_x = line_right;
        session->terminal_wrap_pending = session->terminal_autowrap;
    } else {
        surface->cursor_x += cell_width;
        session->terminal_wrap_pending = 0;
    }
}

enum { BLIT_TERMINAL_PARSE_CHUNK_BYTES = 768 };

static void terminal_put_cluster(BlitSession *session, BlitSurface *surface,
                                  const BlitCellCluster *cluster)
{
    BlitCellCluster key = *cluster; /* May alias session->terminal_last_cluster. */
    int x, y;
    terminal_put_codepoint(session, surface, key.scalars[0], key.columns);
    x = session->terminal_cluster_x; y = session->terminal_cluster_y;
    blit_row_set_marks(&surface->rows[y], x, key.scalars + 1, (unsigned)(key.length - 1));
    key.columns = session->terminal_last_width;
    session->terminal_last_cluster = key;
    session->terminal_cluster_active = 1;
    mark_surface_damage_width(surface, x, y, key.columns);
}

static int terminal_extend_emoji(BlitSession *session, BlitSurface *surface,
                                  uint32_t codepoint)
{
    BlitCellCluster key, observed;
    unsigned node;
    int x, y, width, left, right;
    if (!session->terminal_emoji_layout || !session->terminal_cluster_active) return 0;
    key = session->terminal_last_cluster;
    x = session->terminal_cluster_x; y = session->terminal_cluster_y;
    left = surface_line_start(surface); right = surface_line_end(surface);
    if (x < left || x > right || y < 0 || y >= surface->height ||
        surface->cursor_y != y || surface->cursor_x !=
            (x + key.columns > right ? right : x + key.columns) ||
        !blit_cell_cluster_init(&observed, surface->rows[y].cells[x].codepoint,
            blit_row_marks(&surface->rows[y], x), surface->rows[y].cells[x].combining_count,
            (surface->rows[y].cells[x].attributes & BLIT_ATTR_WIDE) ? 2 : 1) ||
        !blit_cell_cluster_equal(&key, &observed)) return 0;
    node = blit_emoji_extend(key.scalars[0], key.scalars + 1, key.length - 1, codepoint);
    if (!node) return 0;
    key.scalars[key.length++] = codepoint;
    width = blit_emoji_nodes[node].terminal ? 2 : key.columns;
    if (width > key.columns) {
        if (right <= left || (x == right && !session->terminal_autowrap)) width = 1;
        else if (x == right) {
            terminal_clear_cell(surface, x, y);
            mark_surface_damage(surface, x, y);
            surface->cursor_x = left;
            session->terminal_wrap_pending = 0;
            terminal_index(session, surface);
            key.columns = 2;
            terminal_put_cluster(session, surface, &key);
            return 1;
        } else {
            if (session->terminal_insert_mode) {
                blit_row_copy(&surface->rows[y], x + 2, &surface->rows[y], x + 1, right - x - 1);
                mark_surface_damage_width(surface, x, y, right - x + 1);
            } else terminal_clear_wide_overlap(surface, x + 1, y);
            terminal_clear_cell(surface, x + 1, y);
            surface->rows[y].cells[x].attributes |= BLIT_ATTR_WIDE;
            surface->rows[y].cells[x + 1].attributes = BLIT_ATTR_CONTINUATION;
            surface->rows[y].cells[x + 1].link = surface->rows[y].cells[x].link;
            if (session->terminal_insert_mode) terminal_normalize_wide_row(surface, y);
            surface->cursor_x = x + 2 > right ? right : x + 2;
            session->terminal_wrap_pending = x + 2 > right && session->terminal_autowrap;
        }
    }
    key.columns = width;
    blit_row_set_marks(&surface->rows[y], x, key.scalars + 1, (unsigned)(key.length - 1));
    session->terminal_last_cluster = key;
    session->terminal_last_width = width;
    mark_surface_damage_width(surface, x, y, width);
    return 1;
}

/* The C1 controls the parser acts on (docs/terminal.md): IND, NEL, HTS,
   RI, SS2, SS3, DCS, SOS, CSI, ST, OSC, PM, APC. ST outside a string is
   read and dropped. */
static int terminal_c1_known(unsigned char c)
{
    switch (c) {
    case 0x84: case 0x85: case 0x88: case 0x8d: case 0x8e: case 0x8f:
    case 0x90: case 0x98: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
        return 1;
    default:
        return 0;
    }
}

static int terminal_consume_chunk(BlitRuntime *runtime, BlitSession *session,
                                   BlitSurface *surface,
                                   const unsigned char *data, size_t length)
{
    size_t c1_width = 1;
    unsigned char combined[sizeof(session->terminal_utf8_pending) +
                           BLIT_TERMINAL_PARSE_CHUNK_BYTES];
    size_t offset = 0;

    /* A PTY is a byte stream, not a message transport. Join a pending UTF-8
       prefix with this read before parsing controls or printable cells. */
    if (session->terminal_utf8_pending_length > 0) {
        size_t pending = (size_t)session->terminal_utf8_pending_length;
        if (pending > sizeof(session->terminal_utf8_pending) ||
            length > sizeof(combined) - pending)
            return 0;
        memcpy(combined, session->terminal_utf8_pending, pending);
        memcpy(combined + pending, data, length);
        data = combined;
        length += pending;
        session->terminal_utf8_pending_length = 0;
    }

    /* Any program output belongs to the live screen.  A historical view is
       only a presentation state and must never become the parser's target. */
    terminal_scrollback_show_live(surface);

    while (offset < length) {
        unsigned char byte = data[offset];
        if (byte < 0x20 || byte == 0x7f || (byte >= 0x80 && byte < 0xa0))
            session->terminal_cluster_active = 0;
        if (session->terminal_escape == 1) {
            session->terminal_wrap_pending = 0;
            if (byte == '[') {
                session->terminal_escape = 2;
                session->terminal_csi_length = 0;
            } else if (byte == ']' || byte == 'P' || byte == 'X' ||
                       byte == '^' || byte == '_') {
                /* String controls must never leak their payload as glyphs. */
                session->terminal_escape = 3;
                terminal_string_reset(session);
                session->terminal_string_type = byte;
            } else if (byte == '(' || byte == ')' || byte == '*' ||
                       byte == '+' || byte == '-' || byte == '.' ||
                       byte == '/') {
                /* Designate a set into G0-G3; its final byte follows. */
                session->terminal_escape = 5;
                session->terminal_charset_designating =
                    byte == '(' ? 0 : byte == ')' || byte == '-' ? 1 :
                    byte == '*' || byte == '.' ? 2 : 3;
            } else if (byte == 'N' || byte == 'O') {
                /* SS2, SS3: G2 or G3 for the next character only. */
                session->terminal_charset_single_shift = byte == 'N' ? 2 : 3;
                session->terminal_escape = 0;
            } else if (byte == 'n' || byte == 'o') {
                /* LS2, LS3: G2 or G3 into GL until shifted again. */
                session->terminal_charset_gl = byte == 'n' ? 2 : 3;
                session->terminal_escape = 0;
            } else if (byte == '=') {
                session->terminal_application_keypad = 1;
                session->terminal_escape = 0;
            } else if (byte == '>') {
                session->terminal_application_keypad = 0;
                session->terminal_escape = 0;
            } else if (byte == '#') {
                session->terminal_escape = 6;
            } else if (byte == 'H') {
                if (surface->cursor_x >= 0 &&
                    surface->cursor_x < surface->width)
                    surface->tab_stops[surface->cursor_x] = 1;
                session->terminal_escape = 0;
            } else if (byte == '7') {
                terminal_save_cursor(session, surface);
                session->terminal_escape = 0;
            } else if (byte == '8') {
                terminal_restore_cursor(session, surface);
                session->terminal_escape = 0;
            } else if (byte == 'D') {
                terminal_index(session, surface);
                session->terminal_escape = 0;
            } else if (byte == 'M') {
                terminal_reverse_index(session, surface);
                session->terminal_escape = 0;
            } else if (byte == 'E') {
                surface->cursor_x = 0;
                terminal_index(session, surface);
                session->terminal_escape = 0;
            } else if (byte == 'c') {
                memset(session->terminal_keyboard_flags, 0, sizeof(session->terminal_keyboard_flags));
                memset(session->terminal_keyboard_depth, 0, sizeof(session->terminal_keyboard_depth));
                if (session->terminal_alternate)
                    terminal_leave_alternate(session, surface);
                terminal_clear_active_screen(surface);
                session->terminal_frame_batch = 1;
                surface->cursor_x = 0;
                surface->cursor_y = 0;
                surface->cursor_visible = 1;
                surface->cursor_style = 1;
                surface->scroll_top = 0;
                surface->scroll_bottom = surface->height - 1;
                surface->lrmm_enabled = 0;
                surface->left_margin = 0;
                surface->right_margin = surface->width - 1;
                terminal_reset_tabs(surface);
                terminal_sixel_reset_palette(session);
                memset(session->terminal_font_slots, 0, sizeof(session->terminal_font_slots));
                session->terminal_sixel_display_mode = 0;
                session->terminal_sixel_cursor_right = 0;
                memset(session->terminal_charset_dec, 0,
                       sizeof(session->terminal_charset_dec));
                session->terminal_charset_gl = 0;
                session->terminal_charset_single_shift = 0;
                session->terminal_origin_mode = 0;
                session->terminal_autowrap = 1;
                session->terminal_newline_mode = 0;
                session->terminal_insert_mode = 0;
                session->terminal_title[0] = '\0';
                session->terminal_application_cursor = 0;
                session->terminal_application_keypad = 0;
                session->terminal_wrap_pending = 0;
                session->terminal_focus_reporting = 0;
                session->terminal_last_codepoint = 0;
                session->terminal_last_cluster.length = 0;
                session->terminal_bracketed_paste = 0;
                session->terminal_mouse_mode = 0;
                session->terminal_mouse_sgr = 0;
                session->terminal_mouse_pixels = 0;
                terminal_drop_pointer_lock(session, "reset");
                session->terminal_pointer_depth = 0;
                terminal_set_synchronized(session, surface, 0);
                session->terminal_alternate_mode = 0;
                terminal_scrollback_release(surface);
                session->terminal_foreground = 0;
                session->terminal_background = 0;
                session->terminal_underline_color = 0;
                session->terminal_underline_color_set = 0;
                session->terminal_attributes = 0;
                session->terminal_foreground_set = 0;
                session->terminal_background_set = 0;
                session->terminal_escape = 0;
            } else if (byte == 'Z') {
                /* VT100/VT500 DECID is the legacy spelling of DA1. */
                terminal_write_reply(session, BLIT_DA1_REPLY);
                session->terminal_escape = 0;
            } else {
                session->terminal_escape = 0;
            }
            ++offset;
            continue;
        }
        /* The fast path takes exactly the bytes its run takes (plain ASCII
           data), so a run is never empty: anything else goes to the slow
           path below, a byte at a time or a character at a time. */
        if (session->terminal_escape == 3 && byte < 0x80 && byte != 0x1b &&
            byte != 0x18 && byte != 0x1a &&
            !(byte == '\a' && session->terminal_string_type == ']')) {
            /* The body of a string control (a Kitty image chunk is 4 KB of
               base64) is copied in one run up to its next possible
               terminator, not byte by byte through the state machine. */
            /* The ESC that opened the string already ended any cluster,
               and nothing inside one starts another. */
            const unsigned char *start = data + offset, *end = data + length;
            const unsigned char *stop;
            size_t run;
            size_t space = sizeof(session->terminal_string) - 1 -
                (size_t)session->terminal_string_length;
            /* The run is plain ASCII data: it stops at ESC, CAN and SUB
               (which end a string, Gitea #179), at BEL for an OSC, and at
               any byte from 0x80, which the slow path below reads as a
               character (Gitea #181: a 0x9C inside 东, E4 B8 9C, is not ST). */
            for (stop = start; stop < end; ++stop) {
                unsigned char b = *stop;
                if (b >= 0x80 || b == 0x1b || b == 0x18 || b == 0x1a ||
                    (b == '\a' && session->terminal_string_type == ']'))
                    break;
            }
            run = (size_t)(stop - data);
            (void)space;
            terminal_string_append(session, data + offset, run - offset);
            offset = run;
            continue;
        }
        if (session->terminal_escape == 3) {
            /* A string body is read a character at a time where it is not
               ASCII (Gitea #181): ST is U+009C at a character boundary, raw
               (9C) or UTF-8 encoded (C2 9C); a 9C inside a character is
               data; an incomplete character waits for the next read, as
               text does. */
            if (byte >= 0x80 && byte != 0x9c) {
                size_t consumed;
                uint32_t codepoint;
                if (utf8_decode(data + offset, length - offset, &consumed, &codepoint)) {
                    if (codepoint == 0x009cU) {
                        if (session->terminal_string_type == ']')
                            terminal_apply_osc(session, surface);
                        else
                            terminal_apply_string(runtime, session, surface);
                        terminal_string_reset(session);
                        session->terminal_escape = 0;
                    } else {
                        terminal_string_append(session, data + offset, consumed);
                    }
                    offset += consumed;
                    continue;
                }
                if (utf8_prefix_is_incomplete(data + offset, length - offset)) {
                    size_t pending = length - offset;
                    memcpy(session->terminal_utf8_pending, data + offset, pending);
                    session->terminal_utf8_pending_length = (int)pending;
                    break;
                }
                /* Not UTF-8: kept as the byte it is, as before. */
                terminal_string_append(session, &byte, 1);
                ++offset;
                continue;
            }
            if (byte == 0x18 || byte == 0x1a) {
                /* Gitea #179: CAN and SUB end a control string without
                   acting on it (VT100, ECMA-48); what follows is text. */
                terminal_string_reset(session);
                session->terminal_escape = 0;
                ++offset;
                continue;
            }
            if (byte == 0x9c) {
                if (session->terminal_string_type == ']')
                    terminal_apply_osc(session, surface);
                else
                    terminal_apply_string(runtime, session,
                                          surface);
                terminal_string_reset(session);
                session->terminal_escape = 0;
            } else if (byte == '\a' && session->terminal_string_type == ']') {
                terminal_apply_osc(session, surface);
                session->terminal_escape = 0;
            } else if (byte == 0x1b)
                session->terminal_escape = 4;
            else
                terminal_string_append(session, &byte, 1);
            ++offset;
            continue;
        }
        if (session->terminal_escape == 4) {
            if (byte == 0x18 || byte == 0x1a) {
                terminal_string_reset(session);
                session->terminal_escape = 0;
                ++offset;
                continue;
            }
            if (byte == '\\') {
                if (session->terminal_string_type == ']')
                    terminal_apply_osc(session, surface);
                else
                    terminal_apply_string(runtime, session,
                                          surface);
                terminal_string_reset(session);
                session->terminal_escape = 0;
            } else {
                session->terminal_escape = 3;
            }
            ++offset;
            continue;
        }
        if (session->terminal_escape == 5) {
            session->terminal_charset_dec[
                session->terminal_charset_designating & 3] = byte == '0';
            session->terminal_charset_designating = 0;
            session->terminal_escape = 0;
            ++offset;
            continue;
        }
        if (session->terminal_escape == 6) {
            if (byte == '8')
                terminal_alignment_test(surface);
            session->terminal_escape = 0;
            ++offset;
            continue;
        }
        if (session->terminal_escape == 2) {
            if (byte == 0x18 || byte == 0x1a) {
                /* CAN and SUB abandon an incomplete control sequence. */
                session->terminal_escape = 0;
                session->terminal_csi_length = 0;
                ++offset;
                continue;
            }
            if (byte == '\r' || byte == '\n' || byte == '\v' || byte == '\f' ||
                byte == '\b' || byte == '\t') {
                /* ECMA-48 permits C0 controls to execute inside CSI without
                   terminating the sequence. */
                if (byte == '\r') {
                    mark_cursor_damage(surface, surface->cursor_x,
                                       surface->cursor_y);
                    surface->cursor_x = surface->cursor_x < surface_line_start(surface) ?
                        0 : surface_line_start(surface);
                    session->terminal_wrap_pending = 0;
                } else if (byte == '\n' || byte == '\v' || byte == '\f') {
                    mark_cursor_damage(surface, surface->cursor_x,
                                       surface->cursor_y);
                    if (session->terminal_newline_mode)
                        surface->cursor_x = 0;
                    terminal_index(session, surface);
                    session->terminal_wrap_pending = 0;
                } else if (byte == '\b') {
                    if (session->terminal_wrap_pending)
                        session->terminal_wrap_pending = 0;
                    else if (surface->cursor_x > 0) --surface->cursor_x;
                    mark_cursor_damage(surface, surface->cursor_x,
                                       surface->cursor_y);
                } else {
                    surface->cursor_x = terminal_next_tab(surface,
                                                          surface->cursor_x);
                    session->terminal_wrap_pending = 0;
                }
                ++offset;
                continue;
            }
            if ((byte == '?' || byte == '>' || byte == '!') &&
                session->terminal_csi_length == 0) {
                session->terminal_csi[session->terminal_csi_length++] =
                    (char)byte;
                session->terminal_csi[session->terminal_csi_length] = '\0';
            } else if (byte >= 0x40 && byte <= 0x7e) {
                if (session->terminal_csi_length <
                    (int)sizeof(session->terminal_csi) - 1)
                    session->terminal_csi[session->terminal_csi_length++] =
                        (char)byte;
                session->terminal_csi[session->terminal_csi_length] = '\0';
                terminal_apply_csi(session, surface, session->terminal_csi);
                session->terminal_escape = 0;
            } else if (session->terminal_csi_length <
                       (int)sizeof(session->terminal_csi) - 1) {
                session->terminal_csi[session->terminal_csi_length++] =
                    (char)byte;
            } else {
                session->terminal_escape = 0;
            }
            ++offset;
            continue;
        }
        /* Gitea #178: a C1 control is the same control raw (one byte) or
           UTF-8 encoded (C2 80..C2 9F): the encoded form is read here as
           its byte and consumes both, so the one dispatch below serves the
           two, and neither can drift from the other. A C2 at the end of a
           read waits with the rest of an incomplete character. */
        c1_width = 1;
        if (byte == 0xc2 && offset + 1 < length &&
            terminal_c1_known(data[offset + 1])) {
            byte = data[offset + 1];
            c1_width = 2;
            session->terminal_cluster_active = 0;
        }
        if (byte == 0x1b) {
            session->terminal_wrap_pending = 0;
            session->terminal_escape = 1;
            ++offset;
        } else if (byte == 0x9b) {
            session->terminal_wrap_pending = 0;
            session->terminal_escape = 2;
            session->terminal_csi_length = 0;
            offset += c1_width;
        } else if (byte == 0x9d || byte == 0x90 || byte == 0x98 ||
                   byte == 0x9e || byte == 0x9f) {
            session->terminal_wrap_pending = 0;
            session->terminal_escape = 3;
            terminal_string_reset(session);
            session->terminal_string_type = byte == 0x9d ? ']' :
                byte == 0x90 ? 'P' : byte == 0x98 ? 'X' :
                byte == 0x9e ? '^' : '_';
            offset += c1_width;
        } else if (byte == '\r') {
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
            /* CR returns to the left margin when the cursor is inside the
               margins, and to column zero when it is outside -- which is
               what a VT does, and is column zero for every client that has
               not asked for DECLRMM (issue #3). */
            surface->cursor_x = surface_cursor_within_margins(surface) ?
                surface_line_start(surface) : 0;
            session->terminal_wrap_pending = 0;
            ++offset;
        } else if (byte == '\n' || byte == '\v' || byte == '\f') {
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
            if (session->terminal_newline_mode)
                surface->cursor_x = surface_cursor_within_margins(surface) ?
                    surface_line_start(surface) : 0;
            terminal_index(session, surface);
            session->terminal_wrap_pending = 0;
            ++offset;
        } else if (byte == '\b') {
            if (session->terminal_wrap_pending)
                session->terminal_wrap_pending = 0;
            else if (surface->cursor_x > surface_line_start(surface))
                --surface->cursor_x;
            else if (!surface->lrmm_enabled && surface->cursor_x > 0)
                --surface->cursor_x;
            mark_cursor_damage(surface, surface->cursor_x, surface->cursor_y);
            ++offset;
        } else if (byte == '\t') {
            int next = terminal_next_tab(surface, surface->cursor_x);
            /* A tab stops at the right margin rather than stepping past it. */
            if (next > surface_line_end(surface))
                next = surface_line_end(surface);
            surface->cursor_x = next;
            session->terminal_wrap_pending = 0;
            ++offset;
        } else if (byte == 0x0e) {
            session->terminal_charset_gl = 1;
            ++offset;
        } else if (byte == 0x0f) {
            session->terminal_charset_gl = 0;
            ++offset;
        } else if (byte == 0x84) {
            /* C1 IND: index without carriage return. */
            terminal_index(session, surface);
            session->terminal_wrap_pending = 0;
            offset += c1_width;
        } else if (byte == 0x85) {
            /* C1 NEL: next line, equivalent to CR followed by IND. */
            mark_cursor_damage(surface, surface->cursor_x,
                               surface->cursor_y);
            surface->cursor_x = 0;
            terminal_index(session, surface);
            session->terminal_wrap_pending = 0;
            offset += c1_width;
        } else if (byte == 0x88) {
            /* C1 HTS: set a tab stop at the current column. */
            if (surface->cursor_x >= 0 &&
                surface->cursor_x < surface->width)
                surface->tab_stops[surface->cursor_x] = 1;
            session->terminal_wrap_pending = 0;
            offset += c1_width;
        } else if (byte == 0x8d) {
            /* C1 RI: reverse index within the active scroll region. */
            terminal_reverse_index(session, surface);
            session->terminal_wrap_pending = 0;
            offset += c1_width;
        } else if (byte == 0x8e || byte == 0x8f) {
            /* C1 SS2, SS3. */
            session->terminal_charset_single_shift = byte == 0x8e ? 2 : 3;
            offset += c1_width;
        } else if (byte == 0x9c) {
            /* C1 ST with no string open: read and dropped. */
            offset += c1_width;
        } else if (byte >= 0x20) {
            size_t consumed;
            uint32_t codepoint;
            int set = session->terminal_charset_single_shift ?
                session->terminal_charset_single_shift :
                session->terminal_charset_gl;
            session->terminal_charset_single_shift = 0;
            if (session->terminal_charset_dec[set & 3] && byte < 0x80) {
                consumed = 1;
                codepoint = terminal_dec_special(byte);
            } else if (!utf8_decode(data + offset, length - offset,
                                   &consumed, &codepoint)) {
                if (utf8_prefix_is_incomplete(data + offset,
                                              length - offset)) {
                    size_t pending = length - offset;
                    if (pending > sizeof(session->terminal_utf8_pending))
                        pending = sizeof(session->terminal_utf8_pending);
                    memcpy(session->terminal_utf8_pending, data + offset,
                           pending);
                    session->terminal_utf8_pending_length = (int)pending;
                    break;
                }
                consumed = 1;
                /* Malformed UTF-8 remains terminal data.  Preserve one
                   replacement cell per invalid leading byte so the
                   canonical surface matches Hibr/xterm/VTE instead of
                   inventing an ASCII question mark. */
                codepoint = 0xfffdU;
            } else if (terminal_extend_emoji(session, surface, codepoint)) {
                offset += consumed;
                continue;
            } else if (unicode_cell_width(codepoint) == 0) {
                terminal_add_combining(session, surface, codepoint);
                offset += consumed;
                continue;
            }
            terminal_put_codepoint(session, surface, codepoint,
                                   unicode_cell_width(codepoint));
            offset += consumed;
        } else {
            ++offset;
        }
    }
    /* Consumed bytes are not necessarily visible changes. Hidden cursor
       motion, SGR/mouse modes, protocol queries and partial string/UTF-8
       payloads must not advance the painted surface revision. The actual
       cell, visible-cursor and completed graphics paths mark damage. */
    return surface->damage_valid;
}

static int terminal_consume_output(BlitRuntime *runtime, BlitSession *session,
                                   BlitSurface *surface,
                                   const unsigned char *data, size_t length)
{
    int changed = 0;
    /* The read side accepts 64 KiB, while UTF-8 prefix joining has a small
       bounded scratch buffer. Feed every byte through the same state machine
       in fitting slices: neither PTY read boundaries nor a pending scalar may
       discard the rest of a desktop flush. No allocation or recursion is
       needed, and CSI/string/UTF-8 state remains on the canonical session. */
    while (length > 0) {
        size_t count = length < BLIT_TERMINAL_PARSE_CHUNK_BYTES ? length :
            BLIT_TERMINAL_PARSE_CHUNK_BYTES;
        changed |= terminal_consume_chunk(runtime, session, surface, data,
                                          count);
        data += count;
        length -= count;
    }
    return changed;
}

#endif
