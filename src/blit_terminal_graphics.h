#ifndef BLIT_TERMINAL_GRAPHICS_H
#define BLIT_TERMINAL_GRAPHICS_H

/* Pictures in the terminal: the Kitty protocol and Sixel.
   Part of blit_server.c (ADR 0248). */

/* ADR 0226: the picture's pixels charged as they stand -- the allocation
   when it has one -- to its session's budget, which becomes its budget. */
static void graphics_image_charge(BlitSession *session, BlitGraphicsImage *image)
{
    if (session->graphics_budget.server == NULL)
        session->graphics_budget.server = &graphics_memory.budget;
    if (image->budget == NULL)
        image->budget = &session->graphics_budget;
    blit_graphics_account(image->budget, &image->charged,
                          image->pixels != NULL ? image->capacity : 0);
}

/* Everything a picture holds freed and credited -- its GPU texture, its
   dmabufs, its pixels, its placements -- and the record left free for reuse. */
static void graphics_image_release(BlitGraphicsImage *image)
{
    if (image == NULL) return;
    if (graphics_memory.kms != NULL)
        blit_kms_graphics_forget(graphics_memory.kms, image);
    frame_dmabuf_free(image);
    free(image->pixels);
    image->pixels = NULL;
    blit_graphics_account(image->budget, &image->charged, 0);
    blit_graphics_account(image->budget, &image->texture_charged, 0);
    free(image->placements);
    memset(image, 0, sizeof(*image));
}

/* ADR 0226: a free picture record of the session, marked used, charged to
   the session and stamped as just shown; the table grows (doubling) when no
   record is free. NULL at BLIT_GRAPHICS_MAX_IMAGES or when memory runs out. */
static BlitGraphicsImage *graphics_image_new(BlitSession *session)
{
    BlitGraphicsImage *image = NULL;
    int index;
    for (index = 0; index < session->graphics_count && image == NULL; ++index)
        if (!session->graphics[index]->used)
            image = session->graphics[index];
    if (image == NULL) {
        if (session->graphics_count >= BLIT_GRAPHICS_MAX_IMAGES)
            return NULL;
        if (session->graphics_count == session->graphics_table) {
            int table = session->graphics_table > 0 ? session->graphics_table * 2 : 8;
            BlitGraphicsImage **grown = (BlitGraphicsImage **)realloc(
                session->graphics, (size_t)table * sizeof(*grown));
            if (grown == NULL) return NULL;
            session->graphics = grown;
            session->graphics_table = table;
        }
        image = (BlitGraphicsImage *)calloc(1, sizeof(*image));
        if (image == NULL) return NULL;
        session->graphics[session->graphics_count++] = image;
    }
    memset(image, 0, sizeof(*image));
    image->used = 1;
    image->shown_at = ++graphics_memory.clock;
    graphics_image_charge(session, image);
    return image;
}

/* The session's pictures released and their table freed (it ends). */
static void graphics_session_release(BlitSession *session)
{
    int index;
    for (index = 0; index < session->graphics_count; ++index) {
        graphics_image_release(session->graphics[index]);
        free(session->graphics[index]);
    }
    free(session->graphics);
    session->graphics = NULL;
    session->graphics_count = session->graphics_table = 0;
}

static void graphics_reject(BlitSession *session, const char *reason)
{
    ++session->graphics_rejected;
    snprintf(session->graphics_last_error,
             sizeof(session->graphics_last_error), "%s", reason);
}

static void kitty_reply(BlitSession *session, int image_id, int quiet,
                        const char *message)
{
    char reply[160];
    int is_ok = strcmp(message, "OK") == 0;

    if (image_id <= 0 || quiet == 2 || (quiet == 1 && is_ok))
        return;
    if (getenv("BLIT_KITTY_TRACE") != NULL)
        fprintf(stderr, "blit: Kitty reply image=%d quiet=%d message=%s\n",
                image_id, quiet, message);
    snprintf(reply, sizeof(reply), "\033_Gi=%d;%s\033\\", image_id, message);
    terminal_write_reply(session, reply);
}

static void kitty_fail(BlitSession *session, int image_id, int quiet,
                       const char *reason, const char *error)
{
    graphics_reject(session, reason);
    kitty_reply(session, image_id, quiet, error);
}

static int kitty_cells_to_pixels(const BlitSession *session, int cells,
                                 int fallback)
{
    long long pixels;
    int cell_width = session->terminal_cell_width > 0 ?
        session->terminal_cell_width : 8;
    if (cells <= 0)
        return fallback;
    pixels = (long long)cells * cell_width;
    if (pixels > INT_MAX)
        return -1;
    return (int)pixels;
}

static int kitty_rows_to_pixels(const BlitSession *session, int rows,
                                int fallback)
{
    long long pixels;
    int cell_height = session->terminal_cell_height > 0 ?
        session->terminal_cell_height : 16;
    if (rows <= 0)
        return fallback;
    pixels = (long long)rows * cell_height;
    if (pixels > INT_MAX)
        return -1;
    return (int)pixels;
}

static BlitGraphicsImage *graphics_image_find(BlitSession *session,
                                              unsigned int id)
{
    int index;
    for (index = 0; index < session->graphics_count; ++index)
        if (session->graphics[index]->used && !session->graphics[index]->retired &&
            session->graphics[index]->id == id)
            return session->graphics[index];
    return NULL;
}

static int kitty_parameter(const char *header, char key, char *value,
                           size_t capacity)
{
    const char *cursor = header;
    while (*cursor != '\0') {
        const char *end = strchr(cursor, ',');
        size_t length = end != NULL ? (size_t)(end - cursor) : strlen(cursor);
        if (length >= 3 && cursor[0] == key && cursor[1] == '=') {
            size_t copy = length - 2;
            if (copy >= capacity) return 0;
            memcpy(value, cursor + 2, copy);
            value[copy] = '\0';
            return 1;
        }
        if (end == NULL) break;
        cursor = end + 1;
    }
    return 0;
}

static int kitty_parameter_int(const char *header, char key, int fallback,
                               int *value)
{
    char text[32];
    char *end;
    long parsed;
    if (!kitty_parameter(header, key, text, sizeof(text))) {
        *value = fallback;
        return 1;
    }
    parsed = strtol(text, &end, 10);
    if (*text == '\0' || *end != '\0' || parsed < -2147483647L ||
        parsed > 2147483647L)
        return 0;
    *value = (int)parsed;
    return 1;
}

/* PNG decoding for the Kitty graphics protocol's f=100 format (ADR 0056).
   Only the DEFLATE step is delegated, to zlib; chunk walking, unfiltering
   and colour conversion stay here because they are bounded and simple.

   The accepted subset is 8-bit, non-interlaced, in the five colour types a
   terminal client realistically sends. Everything decodes to RGBA so the
   renderer sees one representation. Anything else is refused rather than
   approximated, because a wrong guess about sample layout produces a
   plausible-looking wrong image. */

static unsigned int png_be32(const unsigned char *p)
{
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}

static int png_paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

/* Reverse the per-scanline filters in place over `raw`, which holds
   `height` rows of one filter byte followed by `stride` sample bytes. */
static int png_unfilter(unsigned char *raw, int height, size_t stride,
                        int bytes_per_pixel)
{
    int row;
    size_t i;
    unsigned char *previous = NULL;
    for (row = 0; row < height; ++row) {
        unsigned char *line = raw + (size_t)row * (stride + 1);
        int filter = line[0];
        unsigned char *data = line + 1;
        for (i = 0; i < stride; ++i) {
            int a = i >= (size_t)bytes_per_pixel ?
                data[i - (size_t)bytes_per_pixel] : 0;
            int b = previous != NULL ? previous[i] : 0;
            int c = (previous != NULL && i >= (size_t)bytes_per_pixel) ?
                previous[i - (size_t)bytes_per_pixel] : 0;
            switch (filter) {
            case 0: break;
            case 1: data[i] = (unsigned char)(data[i] + a); break;
            case 2: data[i] = (unsigned char)(data[i] + b); break;
            case 3: data[i] = (unsigned char)(data[i] + ((a + b) >> 1)); break;
            case 4: data[i] = (unsigned char)(data[i] + png_paeth(a, b, c)); break;
            default: return 0;
            }
        }
        previous = data;
    }
    return 1;
}

/* Decode `length` bytes of PNG into a freshly allocated RGBA buffer.
   Returns 1 on success and fills the out parameters; the caller owns
   *pixels_out. Returns 0 and allocates nothing on any malformed, oversized
   or unsupported input: every refusal leaves through `refused`, which frees
   what was gathered. A refusal of IHDR, PLTE or tRNS after an IDAT used to
   return there and keep the compressed data -- up to 8 MB a picture, outside
   the picture budget, as often as a program sent one (security review
   SR-18). */
static int png_decode(const unsigned char *data, size_t length,
                      unsigned char **pixels_out, int *width_out,
                      int *height_out)
{
    static const unsigned char signature[8] =
        { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    size_t offset = 8;
    int width = 0, height = 0, depth = 0, colour = 0, interlace = 0;
    int channels, bytes_per_pixel, have_header = 0;
    size_t stride, raw_size, compressed_used = 0;
    unsigned char *compressed = NULL;
    unsigned char *raw = NULL;
    unsigned char *rgba = NULL;
    unsigned char palette[256 * 3];
    unsigned char palette_alpha[256];
    int palette_entries = 0;
    int row, column;
    uLongf inflated;

    if (length < 8 || memcmp(data, signature, 8) != 0)
        return 0;
    memset(palette_alpha, 0xff, sizeof(palette_alpha));

    while (offset + 8 <= length) {
        unsigned int chunk_length = png_be32(data + offset);
        const unsigned char *type = data + offset + 4;
        const unsigned char *body = data + offset + 8;
        if (chunk_length > length || offset + 12 + chunk_length > length)
            break;
        if (memcmp(type, "IHDR", 4) == 0 && chunk_length >= 13) {
            width = (int)png_be32(body);
            height = (int)png_be32(body + 4);
            depth = body[8];
            colour = body[9];
            interlace = body[12];
            have_header = 1;
            if (width < 1 || width > BLIT_GRAPHICS_MAX_WIDTH ||
                height < 1 || height > BLIT_GRAPHICS_MAX_HEIGHT ||
                depth != 8 || interlace != 0)
                goto refused;
            if (colour != 0 && colour != 2 && colour != 3 &&
                colour != 4 && colour != 6)
                goto refused;
        } else if (memcmp(type, "PLTE", 4) == 0) {
            if (chunk_length > sizeof(palette)) goto refused;
            memcpy(palette, body, chunk_length);
            palette_entries = (int)(chunk_length / 3);
        } else if (memcmp(type, "tRNS", 4) == 0 && colour == 3) {
            if (chunk_length > sizeof(palette_alpha)) goto refused;
            memcpy(palette_alpha, body, chunk_length);
        } else if (memcmp(type, "IDAT", 4) == 0) {
            unsigned char *grown;
            if (!have_header) goto refused;
            if (compressed_used + chunk_length > BLIT_GRAPHICS_MAX_BYTES)
                goto refused;
            grown = (unsigned char *)realloc(compressed,
                                             compressed_used + chunk_length);
            if (grown == NULL) goto refused;
            compressed = grown;
            memcpy(compressed + compressed_used, body, chunk_length);
            compressed_used += chunk_length;
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        offset += 12 + chunk_length;
    }
    if (!have_header || compressed == NULL || compressed_used == 0)
        goto refused;
    channels = colour == 0 ? 1 : colour == 2 ? 3 : colour == 3 ? 1 :
               colour == 4 ? 2 : 4;
    if (colour == 3 && palette_entries < 1) goto refused;
    bytes_per_pixel = channels;
    stride = (size_t)width * (size_t)channels;
    raw_size = ((size_t)height) * (stride + 1);
    /* The inflated size is fixed by IHDR, so a decompression bomb cannot
       make this allocation grow: zlib is told the exact budget and fails
       if the stream does not match it. */
    if (raw_size > BLIT_GRAPHICS_MAX_BYTES) goto refused;
    raw = (unsigned char *)malloc(raw_size);
    if (raw == NULL) goto refused;
    inflated = (uLongf)raw_size;
    if (uncompress(raw, &inflated, compressed, (uLong)compressed_used) != Z_OK ||
        (size_t)inflated != raw_size)
        goto refused;
    free(compressed);
    compressed = NULL;
    if (!png_unfilter(raw, height, stride, bytes_per_pixel))
        goto refused;
    rgba = (unsigned char *)malloc((size_t)width * (size_t)height * 4U);
    if (rgba == NULL) goto refused;
    for (row = 0; row < height; ++row) {
        const unsigned char *line = raw + (size_t)row * (stride + 1) + 1;
        unsigned char *out = rgba + (size_t)row * (size_t)width * 4U;
        for (column = 0; column < width; ++column) {
            const unsigned char *sample = line + (size_t)column * (size_t)channels;
            unsigned char *pixel = out + (size_t)column * 4U;
            switch (colour) {
            case 0:
                pixel[0] = pixel[1] = pixel[2] = sample[0];
                pixel[3] = 0xff;
                break;
            case 2:
                pixel[0] = sample[0]; pixel[1] = sample[1];
                pixel[2] = sample[2]; pixel[3] = 0xff;
                break;
            case 3: {
                int index = sample[0];
                if (index >= palette_entries) goto refused;
                pixel[0] = palette[index * 3];
                pixel[1] = palette[index * 3 + 1];
                pixel[2] = palette[index * 3 + 2];
                pixel[3] = palette_alpha[index];
                break;
            }
            case 4:
                pixel[0] = pixel[1] = pixel[2] = sample[0];
                pixel[3] = sample[1];
                break;
            default:
                pixel[0] = sample[0]; pixel[1] = sample[1];
                pixel[2] = sample[2]; pixel[3] = sample[3];
                break;
            }
        }
    }
    free(raw);
    *pixels_out = rgba;
    *width_out = width;
    *height_out = height;
    return 1;

refused:
    free(compressed);
    free(raw);
    free(rgba);
    return 0;
}

static int kitty_base64_value(unsigned char byte)
{
    if (byte >= 'A' && byte <= 'Z') return byte - 'A';
    if (byte >= 'a' && byte <= 'z') return byte - 'a' + 26;
    if (byte >= '0' && byte <= '9') return byte - '0' + 52;
    if (byte == '+') return 62;
    if (byte == '/') return 63;
    return -1;
}

/* Base64 digit values; -2 is '=', -3 is whitespace that is skipped, -1 is
   anything else. Built once. */
static signed char kitty_base64_table[256];
static int kitty_base64_table_ready;

static void kitty_base64_table_build(void)
{
    int i;
    for (i = 0; i < 256; ++i)
        kitty_base64_table[i] = (signed char)kitty_base64_value((unsigned char)i);
    kitty_base64_table['='] = -2;
    kitty_base64_table['\n'] = kitty_base64_table['\r'] = -3;
    kitty_base64_table[' '] = kitty_base64_table['\t'] = -3;
    kitty_base64_table_ready = 1;
}

static int kitty_decode_chunk(BlitGraphicsImage *image, const char *payload)
{
    const signed char *table = kitty_base64_table;
    const unsigned char *in = (const unsigned char *)payload;
    unsigned char quartet[4];
    int quartet_length = image->base64_tail_length;
    size_t offset = 0;
    size_t payload_length = strlen(payload);
    if (!kitty_base64_table_ready) kitty_base64_table_build();
    if (quartet_length > 0)
        memcpy(quartet, image->base64_tail, (size_t)quartet_length);
    while (offset < payload_length) {
        unsigned char byte;
        /* Whole quartets of plain digits, the common case, decode
           directly; anything else goes through the general path below. */
        if (quartet_length == 0) {
            unsigned char *out = image->pixels + image->bytes;
            size_t room = image->capacity - image->bytes;
            size_t done = 0;
            while (offset + 4 <= payload_length && done + 3 <= room) {
                int a = table[in[offset]], b = table[in[offset + 1]];
                int c = table[in[offset + 2]], d = table[in[offset + 3]];
                if ((a | b | c | d) < 0) break;
                out[done] = (unsigned char)((a << 2) | (b >> 4));
                out[done + 1] = (unsigned char)((b << 4) | (c >> 2));
                out[done + 2] = (unsigned char)((c << 6) | d);
                done += 3;
                offset += 4;
            }
            image->bytes += done;
            if (offset >= payload_length) break;
        }
        byte = in[offset++];
        if (table[byte] >= 0 || table[byte] == -2) {
            quartet[quartet_length++] = byte;
            if (quartet_length == 4) {
                int a = table[quartet[0]], b = table[quartet[1]];
                int c = table[quartet[2]], d = table[quartet[3]];
                if (a < 0 || b < 0 || (c < 0 && quartet[2] != '=') ||
                    (d < 0 && quartet[3] != '=')) return 0;
                if (image->bytes + 1 > image->capacity) return 0;
                image->pixels[image->bytes++] = (unsigned char)((a << 2) | (b >> 4));
                if (quartet[2] != '=') {
                    if (image->bytes + 1 > image->capacity) return 0;
                    image->pixels[image->bytes++] = (unsigned char)((b << 4) | (c >> 2));
                }
                if (quartet[3] != '=') {
                    if (image->bytes + 1 > image->capacity) return 0;
                    image->pixels[image->bytes++] = (unsigned char)((c << 6) | d);
                }
                quartet_length = 0;
            }
        } else if (table[byte] != -3) {
            return 0;
        }
    }
    if (quartet_length > 0) {
        memcpy(image->base64_tail, quartet, (size_t)quartet_length);
        image->base64_tail_length = quartet_length;
    } else {
        image->base64_tail_length = 0;
    }
    return 1;
}

/* Placement ids and the Kitty delete targets. ADR 0060. */
typedef struct {
    unsigned int id;
    int x;
    int y;
    int width;
    int height;
    int z;
    int src_x;
    int src_y;
    int src_w;
    int src_h;
    int scroll_anchored;
} KittyPlacement;

static int kitty_placement_get(const BlitGraphicsImage *image,
                               unsigned int id, BlitGraphicsPlacement *out)
{
    int slot;
    if (id == 0) {
        if (!image->visible) return 0;
        memset(out, 0, sizeof(*out));
        out->used = 1;
        out->x = image->x;
        out->y = image->y;
        out->width = image->placement_width;
        out->height = image->placement_height;
        out->z = image->z;
        out->src_x = image->src_x;
        out->src_y = image->src_y;
        out->src_w = image->src_w;
        out->src_h = image->src_h;
        return 1;
    }
    for (slot = 0; slot < image->placement_capacity; ++slot)
        if (image->placements[slot].used && image->placements[slot].id == id) {
            *out = image->placements[slot];
            return 1;
        }
    return 0;
}

static int kitty_placements_in_bounds(const BlitGraphicsImage *image);

/* ADR 0200: write a decoded patch into an image's pixels at (x, y). Kitty
   samples are straight RGB or RGBA; a patch pixel with alpha blends over what
   is there unless the edit asked to overwrite (X=1). The patch must lie
   inside the image. */
static int kitty_frame_edit(BlitGraphicsImage *target, const BlitGraphicsImage *patch,
                            int x, int y, int blend)
{
    int to = target->format == 24 ? 3 : 4, from = patch->format == 24 ? 3 : 4;
    int row, column;

    if (x < 0 || y < 0 || patch->width > target->width - x ||
        patch->height > target->height - y)
        return 0;
    for (row = 0; row < patch->height; ++row) {
        const unsigned char *in = patch->pixels + (size_t)row * patch->width * from;
        unsigned char *out = target->pixels +
            ((size_t)(y + row) * target->width + x) * to;
        for (column = 0; column < patch->width; ++column, in += from, out += to) {
            int alpha = from == 4 ? in[3] : 255, channel;
            if (!blend || alpha == 255) {
                for (channel = 0; channel < 3; ++channel) out[channel] = in[channel];
                if (to == 4) out[3] = (unsigned char)alpha;
                continue;
            }
            for (channel = 0; channel < 3; ++channel)
                out[channel] = (unsigned char)((in[channel] * alpha +
                    out[channel] * (255 - alpha) + 127) / 255);
            if (to == 4)
                out[3] = (unsigned char)(alpha + (out[3] * (255 - alpha) + 127) / 255);
        }
    }
    return 1;
}

/* ADR 0200: land a complete staged upload in the image it was for, a
   replacement taking its pixels whole and an edit writing its rectangle,
   then free the stage. 0 when it could not land, the image untouched. */
static int kitty_stage_land(BlitSession *session, int image_id, int quiet)
{
    BlitGraphicsImage *stage = &session->terminal_kitty_stage;
    BlitGraphicsImage *target = graphics_image_find(session, (unsigned int)image_id);

    if (target == NULL || !target->complete) {
        graphics_image_release(stage);
        graphics_reject(session, "frame-target-gone");
        kitty_reply(session, image_id, quiet, "ENOENT");
        return 0;
    }
    if (session->terminal_kitty_stage_mode == 1) {
        BlitGraphicsImage before = *target;
        target->pixels = stage->pixels;
        target->width = stage->width;
        target->height = stage->height;
        target->format = stage->format;
        target->bytes = stage->bytes;
        target->capacity = stage->capacity;
        stage->pixels = before.pixels;  /* freed with the stage below */
        stage->capacity = before.capacity;
        graphics_image_charge(session, target);
        graphics_image_charge(session, stage);
        if (!kitty_placements_in_bounds(target)) {
            /* A smaller replacement must not leave a placement cropping
               outside it: keep the old pixels instead. */
            stage->pixels = target->pixels;
            stage->capacity = target->capacity;
            target->pixels = before.pixels;
            target->width = before.width;
            target->height = before.height;
            target->format = before.format;
            target->bytes = before.bytes;
            target->capacity = before.capacity;
            graphics_image_charge(session, target);
            graphics_image_charge(session, stage);
            graphics_image_release(stage);
            graphics_reject(session, "placement-bounds");
            kitty_reply(session, image_id, quiet, "EINVAL");
            return 0;
        }
    } else if (!kitty_frame_edit(target, stage, session->terminal_kitty_stage_x,
                                 session->terminal_kitty_stage_y,
                                 session->terminal_kitty_stage_blend)) {
        graphics_image_release(stage);
        graphics_reject(session, "frame-bounds");
        kitty_reply(session, image_id, quiet, "EINVAL");
        return 0;
    }
    {
        unsigned long long from = target->generation;
        target->generation = next_graphics_generation();
        /* An edit is remembered so a renderer can refresh just it; any other
           change forgets the history and forces a whole refresh. */
        if (session->terminal_kitty_stage_mode == 2) {
            BlitGraphicsEdit edit;
            edit.from = from;
            edit.to = target->generation;
            edit.x = session->terminal_kitty_stage_x;
            edit.y = session->terminal_kitty_stage_y;
            edit.width = stage->width;
            edit.height = stage->height;
            if (target->edit_count == BLIT_GRAPHICS_EDIT_HISTORY) {
                memmove(target->edits, target->edits + 1,
                        sizeof(target->edits[0]) * (BLIT_GRAPHICS_EDIT_HISTORY - 1));
                --target->edit_count;
            }
            target->edits[target->edit_count++] = edit;
        } else {
            target->edit_count = 0;
        }
    }
    graphics_image_release(stage);
    ++target->revision;
    return 1;
}

static void kitty_placement_remove(BlitGraphicsImage *image, unsigned int id)
{
    int slot;
    if (id == 0) {
        image->visible = 0;
        return;
    }
    for (slot = 0; slot < image->placement_capacity; ++slot)
        if (image->placements[slot].used && image->placements[slot].id == id)
            memset(&image->placements[slot], 0,
                   sizeof(image->placements[slot]));
}

/* ADR 0226: how many placements the session's pictures have together. */
static int graphics_placements_in_use(const BlitSession *session)
{
    int index, count = 0;
    for (index = 0; index < session->graphics_count; ++index)
        if (session->graphics[index]->used)
            count += blit_graphics_placement_count(session->graphics[index]);
    return count;
}

/* Displaying an (image, placement) pair again replaces it. Placement id 0
   is the image's single default placement, which moves rather than
   multiplying. Returns 0 when a new placement would pass the session's
   ceiling (ADR 0226), or memory for it runs out. */
static int kitty_place(BlitSession *session, BlitGraphicsImage *image,
                       const KittyPlacement *request)
{
    BlitGraphicsPlacement existing;
    int slot;
    int free_slot = -1;
    if (!(request->id == 0 ? image->visible :
          kitty_placement_get(image, request->id, &existing)) &&
        graphics_placements_in_use(session) >= BLIT_GRAPHICS_MAX_PLACEMENTS) {
        ++session->graphics_refused_ceiling;
        return 0;
    }
    if (request->id == 0) {
        image->visible = 1;
        image->x = request->x;
        image->y = request->y;
        image->placement_width = request->width;
        image->placement_height = request->height;
        image->z = request->z;
        image->src_x = request->src_x;
        image->src_y = request->src_y;
        image->src_w = request->src_w;
        image->src_h = request->src_h;
        image->scroll_anchored = request->scroll_anchored;
        ++image->revision;
        return 1;
    }
    for (slot = 0; slot < image->placement_capacity; ++slot) {
        if (image->placements[slot].used &&
            image->placements[slot].id == request->id) {
            free_slot = slot;
            break;
        }
        if (!image->placements[slot].used && free_slot < 0) free_slot = slot;
    }
    if (free_slot < 0) {
        BlitGraphicsPlacement *grown = blit_graphics_placement_slot(image);
        if (grown == NULL) return 0;
        free_slot = (int)(grown - image->placements);
    }
    image->placements[free_slot].used = 1;
    image->placements[free_slot].id = request->id;
    image->placements[free_slot].x = request->x;
    image->placements[free_slot].y = request->y;
    image->placements[free_slot].width = request->width;
    image->placements[free_slot].height = request->height;
    image->placements[free_slot].z = request->z;
    image->placements[free_slot].src_x = request->src_x;
    image->placements[free_slot].src_y = request->src_y;
    image->placements[free_slot].src_w = request->src_w;
    image->placements[free_slot].src_h = request->src_h;
    image->placements[free_slot].scroll_anchored = request->scroll_anchored;
    ++image->revision;
    return 1;
}

/* The source rectangle must start inside the image. Width and height are
   clamped by the renderer, as the protocol allows. Returns 0 for a
   placement that could never show a pixel. A PNG's size is unknown until it
   is decoded, so an unknown size passes here and is checked again then. */
static int kitty_placements_in_bounds(const BlitGraphicsImage *image)
{
    int slot;
    if (image->width < 1 || image->height < 1) return 1;
    if (image->visible && (image->src_x >= image->width ||
                           image->src_y >= image->height))
        return 0;
    for (slot = 0; slot < image->placement_capacity; ++slot)
        if (image->placements[slot].used &&
            (image->placements[slot].src_x >= image->width ||
             image->placements[slot].src_y >= image->height))
            return 0;
    return 1;
}

static int kitty_floor_div(int value, int divisor)
{
    int quotient = value / divisor;
    if (value % divisor != 0 && value < 0) --quotient;
    return quotient;
}

/* The protocol moves the cursor right by the placement's columns and down by
   its rows unless C=1 asked it not to. Past the screen the position is
   undefined by the protocol; this clamps to the last cell instead of
   scrolling, because an image does not scroll with the text. */
static void kitty_advance_cursor(const BlitSession *session,
                                 BlitSurface *surface,
                                 const BlitGraphicsImage *image,
                                 unsigned int placement_id)
{
    BlitGraphicsPlacement placed;
    BlitGraphicsDraw draw;
    int cw = session->terminal_cell_width > 0 ? session->terminal_cell_width : 8;
    int ch = session->terminal_cell_height > 0 ? session->terminal_cell_height : 16;
    int columns;
    int rows;
    if (!kitty_placement_get(image, placement_id, &placed) ||
        !blit_graphics_draw_resolve(image, placed.x, placed.y, placed.width,
                                    placed.height, placed.z, placed.src_x,
                                    placed.src_y, placed.src_w, placed.src_h,
                                    &draw))
        return;
    columns = (placed.x % cw + draw.width + cw - 1) / cw;
    rows = (placed.y % ch + draw.height + ch - 1) / ch;
    surface->cursor_x += columns;
    if (surface->cursor_x > surface->width - 1)
        surface->cursor_x = surface->width - 1;
    surface->cursor_y += rows;
    if (surface->cursor_y > surface->height - 1)
        surface->cursor_y = surface->height - 1;
}

static int kitty_image_has_placement(const BlitGraphicsImage *image)
{
    int slot;
    if (image->visible) return 1;
    for (slot = 0; slot < image->placement_capacity; ++slot)
        if (image->placements[slot].used) return 1;
    return 0;
}

/* The d= letters counted, lowercase then its capital. One array, not a
   macro'd literal: an index is taken as a difference of pointers into it. */
static const char kitty_delete_kinds[] = "aAiIzZcCpPqQxXyY";

static void graphics_trace_note(BlitSession *session, const char *kind,
                                const char *detail)
{
    if (session->graphics_trace_pending_count >=
        (int)(sizeof(session->graphics_trace_pending) /
              sizeof(session->graphics_trace_pending[0]))) {
        ++session->graphics_trace_dropped;
        return;
    }
    snprintf(session->graphics_trace_pending[session->graphics_trace_pending_count++],
             sizeof(session->graphics_trace_pending[0]), "%s %s", kind, detail);
}

/* An image freed, with why, then released. */
static void graphics_image_free(BlitSession *session, BlitGraphicsImage *image,
                                const char *reason)
{
    if (image->used) {
        char detail[96];
        ++graphics_ledger.images_freed;
        graphics_ledger_note(session, BLIT_LEDGER_FREE, image->id, 0, NULL,
                             (unsigned long long)image->bytes, reason);
        snprintf(detail, sizeof(detail), "session=session-%llu i=%u protocol=%s complete=%d reason=%s",
                 session->id, image->id, image->protocol, image->complete, reason);
        graphics_trace_note(session, "image_freed", detail);
    }
    graphics_image_release(image);
}

static int frame_input_holds(const BlitSession *session, unsigned int image_id);
static void frame_input_keymap_changed(BlitRuntime *runtime);
static void frame_input_busy_changed(BlitRuntime *runtime);
static int frame_input_kept(const BlitSession *session, unsigned short code, unsigned mods);
static unsigned frame_pointer_keep_mods(const BlitRuntime *runtime);
static uint32_t frame_input_button_code(int button);

/* ADR 0226: whether a picture counts as shown, and so is never freed for
   room: placed and not deleted, or with a placement held for its next
   frame (ADR 0202's `a=p` that arrived first: it is about to appear), or
   holding an input route (ADR 0225: freeing it would end the route). */
static int graphics_shown(const BlitSession *session, const BlitGraphicsImage *image)
{
    int k;
    if (kitty_image_has_placement(image)) return 1;
    for (k = 0; k < BLIT_FRAME_PENDING; ++k)
        if (session->frame_pending[k].used && session->frame_pending[k].image_id == image->id)
            return 1;
    return frame_input_holds(session, image->id);
}

/* ADR 0226: the picture to free for room -- complete, shown nowhere, least
   recently shown -- in `session`, or in any session when it is NULL (`owner`
   says whose). Nothing on screen, still arriving or held by a synchronized
   update is ever chosen, nor `keep`. `freeable` adds up what all such
   pictures are charged. */
static BlitGraphicsImage *graphics_least_shown(BlitSession *session,
                                               const BlitGraphicsImage *keep,
                                               BlitSession **owner,
                                               unsigned long long *freeable)
{
    BlitGraphicsImage *least = NULL;
    int s, index;
    if (freeable != NULL) *freeable = 0;
    for (s = 0; s < (session != NULL ? 1 : graphics_memory.session_count); ++s) {
        BlitSession *in = session != NULL ? session : &graphics_memory.sessions[s];
        if (session == NULL && !in->used) continue;
        for (index = 0; index < in->graphics_count; ++index) {
            BlitGraphicsImage *image = in->graphics[index];
            if (!image->used || !image->complete || image->retired || image == keep ||
                graphics_shown(in, image))
                continue;
            if (freeable != NULL)
                *freeable += (unsigned long long)image->charged + image->texture_charged;
            if (least == NULL || image->shown_at < least->shown_at) {
                least = image;
                if (owner != NULL) *owner = in;
            }
        }
    }
    return least;
}

/* A record for a new picture when the session is at its ceiling: the
   unshown picture least recently shown is freed. NULL when every picture is
   on screen, still arriving or held. */
static BlitGraphicsImage *graphics_reclaim_unshown(BlitSession *session)
{
    BlitGraphicsImage *least = graphics_least_shown(session, NULL, NULL, NULL);
    if (least == NULL) return NULL;
    graphics_image_free(session, least, "evicted-unshown");
    ++session->graphics_evicted;
    ++session->graphics_freed_unshown;
    return graphics_image_new(session);
}

/* ADR 0226: room for `bytes` more picture memory in the session. Over its
   budget, the session's unshown pictures are freed least recently shown
   first; over the server's, those of every session. Nothing is freed when
   freeing all that could be would still not make room; the picture is
   refused instead, and so it is when only pictures on screen are left.
   1 when there is room. */
static int graphics_make_room(BlitSession *session, size_t bytes,
                              const BlitGraphicsImage *keep)
{
    unsigned long long limit = graphics_session_limit(), freeable;
    BlitSession *owner = session;
    BlitGraphicsImage *least;

    if (session->graphics_budget.server == NULL)
        session->graphics_budget.server = &graphics_memory.budget;
    while (session->graphics_budget.used + bytes > limit) {
        least = graphics_least_shown(session, keep, NULL, &freeable);
        if (least == NULL || session->graphics_budget.used - freeable + bytes > limit) {
            ++session->graphics_refused_budget;
            return 0;
        }
        graphics_image_free(session, least, "evicted-budget");
        ++session->graphics_evicted;
        ++session->graphics_freed_budget;
    }
    limit = graphics_server_limit();
    while (graphics_memory.budget.used + bytes > limit) {
        least = graphics_least_shown(graphics_memory.sessions != NULL ? NULL : session,
                                     keep, &owner, &freeable);
        if (least == NULL || graphics_memory.budget.used - freeable + bytes > limit) {
            ++session->graphics_refused_budget;
            return 0;
        }
        graphics_image_free(owner, least, "evicted-budget");
        ++owner->graphics_evicted;
        ++owner->graphics_freed_budget;
    }
    return 1;
}

/* ADR 0226: the shown pictures of a session whose frame was just drawn are
   stamped, one stamp a frame. */
static void graphics_stamp_shown(BlitSession *session)
{
    unsigned long long stamp = ++graphics_memory.clock;
    int index;
    for (index = 0; index < session->graphics_count; ++index) {
        BlitGraphicsImage *image = session->graphics[index];
        if (image->used && image->complete && kitty_image_has_placement(image))
            image->shown_at = stamp;
    }
}

/* a=d. Lowercase targets remove placements and keep the image's data;
   uppercase also frees the data of any image left with no placement. Only
   the all and by-id targets reach sixel and API images, as the old
   delete-everything did; position targets are Kitty placements only. */
static int kitty_delete(BlitSession *session, BlitSurface *surface,
                        char target, unsigned int image_id,
                        unsigned int placement_id, int x, int y, int z)
{
    int cw = session->terminal_cell_width > 0 ? session->terminal_cell_width : 8;
    int ch = session->terminal_cell_height > 0 ? session->terminal_cell_height : 16;
    int free_data = target >= 'A' && target <= 'Z';
    char kind = (char)(free_data ? target - 'A' + 'a' : target);
    int index;
    int slot;
    int by_position = kind == 'c' || kind == 'p' || kind == 'q' ||
        kind == 'x' || kind == 'y';
    int freed = 0;
    unsigned long long ledger_before = graphics_ledger.sequence;
    char detail[112];
    char reason[16];
    if (!(kind == 'a' || kind == 'i' || kind == 'z' || by_position))
        return 0;
    /* Each image freed is traced by id; the line after says the delete. */
    snprintf(reason, sizeof(reason), "delete-d=%c", target);
    ++session->kitty_deletes[strchr(kitty_delete_kinds, target) - kitty_delete_kinds];
    ++graphics_ledger.deletes;
    for (index = 0; index < session->graphics_count; ++index) {
        BlitGraphicsImage *image = session->graphics[index];
        BlitGraphicsImage before;
        BlitGraphicsPlacement *held = NULL;
        int removed = 0;
        int hold;
        if (!image->used || image->retired) continue;
        /* ADR 0213: a picture the program deletes inside a synchronized
           update is still the frame being held. */
        hold = free_data && session->terminal_synchronized && image->complete &&
            kitty_image_has_placement(image);
        if (by_position && strcmp(image->protocol, "kitty") != 0) continue;
        if (kind == 'i' && image->id != image_id) continue;
        if (hold) {
            before = *image;
            /* The numbered placements are a table of their own (ADR 0226),
               so the held frame keeps a copy of it too. */
            if (image->placement_capacity > 0) {
                held = (BlitGraphicsPlacement *)malloc(
                    (size_t)image->placement_capacity * sizeof(*held));
                if (held == NULL) hold = 0;
                else memcpy(held, image->placements,
                            (size_t)image->placement_capacity * sizeof(*held));
            }
        }
        for (slot = -1; slot < image->placement_capacity; ++slot) {
            unsigned int id = slot < 0 ? 0U : image->placements[slot].id;
            BlitGraphicsPlacement placed;
            BlitGraphicsDraw draw;
            int match = 0;
            if (slot >= 0 && !image->placements[slot].used) continue;
            if (!kitty_placement_get(image, id, &placed)) continue;
            switch (kind) {
            case 'a':
                match = 1;
                break;
            case 'i':
                match = placement_id == 0 || id == placement_id;
                break;
            case 'z':
                match = placed.z == z;
                break;
            default:
                if (image->complete &&
                    blit_graphics_draw_resolve(image, placed.x, placed.y,
                        placed.width, placed.height, placed.z, placed.src_x,
                        placed.src_y, placed.src_w, placed.src_h, &draw)) {
                    int first_column = kitty_floor_div(draw.x, cw);
                    int last_column = kitty_floor_div(draw.x + draw.width - 1, cw);
                    int first_row = kitty_floor_div(draw.y, ch);
                    int last_row = kitty_floor_div(draw.y + draw.height - 1, ch);
                    int column = kind == 'c' ? surface->cursor_x : x - 1;
                    int row = kind == 'c' ? surface->cursor_y : y - 1;
                    int in_column = column >= first_column && column <= last_column;
                    int in_row = row >= first_row && row <= last_row;
                    if (kind == 'x') match = in_column;
                    else if (kind == 'y') match = in_row;
                    else match = in_column && in_row;
                    if (kind == 'q' && placed.z != z) match = 0;
                }
                break;
            }
            if (match) {
                int resolved = blit_graphics_draw_resolve(image,
                    placed.x, placed.y, placed.width, placed.height, placed.z,
                    placed.src_x, placed.src_y, placed.src_w, placed.src_h, &draw);
                if (image->complete && resolved)
                    mark_graphics_damage(surface, draw.x, draw.y,
                        draw.width, draw.height, cw, ch);
                graphics_ledger_note(session, BLIT_LEDGER_DELETE, image->id, id,
                                     resolved ? &draw : NULL, 0, reason);
                kitty_placement_remove(image, id);
                ++removed;
            }
        }
        if (hold && (removed > 0 || kind == 'a') &&
            !kitty_image_has_placement(image)) {
            *image = before;
            if (held != NULL)
                memcpy(image->placements, held,
                       (size_t)image->placement_capacity * sizeof(*held));
            free(held);
            image->retired = 1;
            snprintf(image->retired_reason, sizeof(image->retired_reason), "%s", reason);
            ++freed;
            continue;
        }
        free(held);
        if (free_data && (removed > 0 || kind == 'a') &&
            !kitty_image_has_placement(image)) {
            frame_note_deleted(session, image);
            graphics_image_free(session, image, reason);
            ++freed;
        }
    }
    /* A delete that matched nothing is still a delete. */
    if (graphics_ledger.sequence == ledger_before)
        graphics_ledger_note(session, BLIT_LEDGER_DELETE, image_id,
                             placement_id, NULL, 0, reason);
    session->kitty_delete_freed += (unsigned long)freed;
    snprintf(detail, sizeof(detail), "session=session-%llu d=%c i=%u freed=%d",
             session->id, target, image_id, freed);
    graphics_trace_note(session, "kitty_delete", detail);
    if (!surface->damage_valid) mark_surface_damage(surface, 0, 0);
    return 1;
}

/* ADR 0213: the synchronized update is over. What the program deleted inside
   it, and the frame kept showing, goes now, and the cells it covered are
   drawn again. */
static void graphics_release_retired(BlitSession *session, BlitSurface *surface)
{
    int cw = session->terminal_cell_width > 0 ? session->terminal_cell_width : 8;
    int ch = session->terminal_cell_height > 0 ? session->terminal_cell_height : 16;
    int index;
    int slot;

    for (index = 0; index < session->graphics_count; ++index) {
        BlitGraphicsImage *image = session->graphics[index];
        char reason[24];
        if (!image->used || !image->retired) continue;
        for (slot = -1; slot < image->placement_capacity; ++slot) {
            unsigned int id = slot < 0 ? 0U : image->placements[slot].id;
            BlitGraphicsPlacement placed;
            BlitGraphicsDraw draw;
            if (slot >= 0 && !image->placements[slot].used) continue;
            if (kitty_placement_get(image, id, &placed) &&
                blit_graphics_draw_resolve(image, placed.x, placed.y, placed.width,
                    placed.height, placed.z, placed.src_x, placed.src_y,
                    placed.src_w, placed.src_h, &draw))
                mark_graphics_damage(surface, draw.x, draw.y, draw.width,
                                     draw.height, cw, ch);
        }
        snprintf(reason, sizeof(reason), "%.15s,held", image->retired_reason);
        frame_note_deleted(session, image);
        graphics_image_free(session, image, reason);
    }
    if (!surface->damage_valid) mark_surface_damage(surface, 0, 0);
}

/* Mode 2026 on or off. Off lets go of what the update was holding. */
static void terminal_set_synchronized(BlitSession *session, BlitSurface *surface,
                                      int on)
{
    int was = session->terminal_synchronized;

    session->terminal_synchronized = on;
    if (was && !on)
        graphics_release_retired(session, surface);
}

static void terminal_apply_kitty(BlitSession *session, BlitSurface *surface)
{
    char *payload = session->terminal_string;
    char *separator;
    char action[8];
    char compression[8];
    int compressed = 0;
    int x;
    int y;
    int image_id = 0;
    int format = 0;
    int width = 0;
    int height = 0;
    int more = 0;
    int cell_width = session->terminal_cell_width > 0 ?
        session->terminal_cell_width : 8;
    int cell_height = session->terminal_cell_height > 0 ?
        session->terminal_cell_height : 16;
    int src_x = 0;
    int src_y = 0;
    int src_w = 0;
    int src_h = 0;
    int offset_x = 0;
    int offset_y = 0;
    int placement_id = 0;
    int keep_cursor = 0;
    int placement_columns = 0;
    int placement_rows = 0;
    /* Gitea #159, from 0.3.127: W= and T=, a Blit extension -- the
       placement's width and height in pixels, instead of c and r (a picture
       drawn at an exact size: a program's scaled subsurface). Letters the
       Kitty protocol does not define; it has H and V for relative
       placements. */
    int placement_px_width = 0;
    int placement_px_height = 0;
    int placement_width = 0;
    int placement_height = 0;
    int z = 0;
    int quiet = 0;
    int display_on_complete = 0;
    int has_action;
    char delete_target[8];
    KittyPlacement placement;
    BlitGraphicsImage *image;
    BlitGraphicsImage *shown = NULL;  /* the image a staged upload lands in */
    int stage = 0;
    int index;

    payload[session->terminal_string_length] = '\0';
    if (payload[0] == 'G') ++payload;
    separator = strchr(payload, ';');
    if (separator == NULL) {
        char no_payload_action[8];
        /* Actions that carry no data may end after the header, as kitty
           allows: a delete (Hibr's canonical ESC_Ga=d,d=I,q=2,i=<id>ESC\\),
           a placement and a query. A transmission still needs its payload
           delimiter, so a malformed upload is rejected. This is checked
           before mutating the terminator. */
        if (!kitty_parameter(payload, 'a', no_payload_action,
                             sizeof(no_payload_action)) ||
            (strcmp(no_payload_action, "d") != 0 &&
             strcmp(no_payload_action, "p") != 0 &&
             strcmp(no_payload_action, "q") != 0)) {
            kitty_parameter_int(payload, 'i', 0, &image_id);
            kitty_parameter_int(payload, 'q', 0, &quiet);
            kitty_fail(session, image_id, quiet, "missing-payload", "EINVAL");
            return;
        }
        /* No data: the header and an empty data section, both terminated,
           so separator + 1 reads as "" like an empty payload after ';'. */
        separator = payload + strlen(payload);
        separator[1] = '\0';
    }
    *separator = '\0';
    has_action = kitty_parameter(payload, 'a', action, sizeof(action));
    if (!has_action) action[0] = '\0';
    /* x and y are the source rectangle's origin (ADR 0060). They used to be
       read as a destination pixel offset, which is not what the protocol
       says; the destination is the cursor cell plus X and Y. */
    if (!kitty_parameter_int(payload, 'i', 0, &image_id) || image_id < 0 ||
        !kitty_parameter_int(payload, 'm', 0, &more) ||
        !kitty_parameter_int(payload, 'x', 0, &src_x) ||
        !kitty_parameter_int(payload, 'y', 0, &src_y) ||
        !kitty_parameter_int(payload, 'w', 0, &src_w) ||
        !kitty_parameter_int(payload, 'h', 0, &src_h) ||
        !kitty_parameter_int(payload, 'X', 0, &offset_x) ||
        !kitty_parameter_int(payload, 'Y', 0, &offset_y) ||
        !kitty_parameter_int(payload, 'p', 0, &placement_id) ||
        !kitty_parameter_int(payload, 'C', 0, &keep_cursor) ||
        !kitty_parameter_int(payload, 'c', 0, &placement_columns) ||
        !kitty_parameter_int(payload, 'r', 0, &placement_rows) ||
        !kitty_parameter_int(payload, 'W', 0, &placement_px_width) ||
        !kitty_parameter_int(payload, 'T', 0, &placement_px_height) ||
        !kitty_parameter_int(payload, 'z', 0, &z) ||
        !kitty_parameter_int(payload, 'q', 0, &quiet) || quiet < 0 || quiet > 2 ||
        placement_id < 0 || keep_cursor < 0 || keep_cursor > 1) {
        if (quiet < 0 || quiet > 2) quiet = 0;
        kitty_fail(session, image_id, quiet, "invalid-parameters", "EINVAL");
        return;
    }
    if (strcmp(action, "d") != 0 &&
        (src_x < 0 || src_y < 0 || src_w < 0 || src_h < 0 ||
         offset_x < 0 || offset_y < 0 ||
         offset_x >= cell_width || offset_y >= cell_height)) {
        kitty_fail(session, image_id, quiet, "placement-bounds", "EINVAL");
        return;
    }
    /* Hibr's first chunk carries i=<id>; q=2 continuation chunks omit i by
       design. The omission means "continue the current transmission", not
       image zero. Resolve it after parsing the optional parameters, because
       kitty_parameter_int() writes its fallback into image_id. */
    if (action[0] == '\0' && image_id == 0 &&
        session->terminal_kitty_upload_active)
        image_id = (int)session->terminal_kitty_upload_id;
    /* Keys the protocol defines that this does not implement are refused,
       not skipped: skipping one answers OK and draws the wrong pixels. */
    {
        char value[32];
        static const char unsupported[] = "IPQHVSO";
        const char *key;
        int refused = 0;
        for (key = unsupported; *key != '\0'; ++key)
            if (kitty_parameter(payload, *key, value, sizeof(value)))
                refused = 1;
        if (kitty_parameter(payload, 't', value, sizeof(value)) &&
            strcmp(value, "d") != 0)
            refused = 1;
        if (kitty_parameter(payload, 'U', value, sizeof(value)) &&
            strcmp(value, "0") != 0)
            refused = 1;
        if (refused) {
            kitty_fail(session, image_id, quiet, "unsupported-key", "EINVAL");
            return;
        }
    }
    x = surface->cursor_x * cell_width + offset_x;
    y = surface->cursor_y * cell_height + offset_y;
    placement_width = kitty_cells_to_pixels(session, placement_columns, 0);
    placement_height = kitty_rows_to_pixels(session, placement_rows, 0);
    /* W and T go together, each 1-16384, and never with c or r. */
    if (placement_px_width || placement_px_height) {
        if (placement_px_width < 1 || placement_px_width > 16384 || placement_px_height < 1 ||
            placement_px_height > 16384 || placement_columns || placement_rows) {
            kitty_fail(session, image_id, quiet, "placement-bounds", "EINVAL");
            return;
        }
        placement_width = placement_px_width;
        placement_height = placement_px_height;
    }
    if (placement_width < 0 || placement_height < 0) {
        kitty_fail(session, image_id, quiet, "placement-bounds", "EINVAL");
        return;
    }
    memset(&placement, 0, sizeof(placement));
    placement.id = (unsigned int)placement_id;
    placement.x = x;
    placement.y = y;
    placement.width = placement_width;
    placement.height = placement_height;
    placement.z = z;
    placement.src_x = src_x;
    placement.src_y = src_y;
    placement.src_w = src_w;
    placement.src_h = src_h;
    placement.scroll_anchored = 1;
    /* o is the transmission's compression. The protocol defines exactly one
       value, so anything else is refused rather than quietly treated as raw
       bytes -- treating it as raw is what made an o=z transmission fail the
       pixel-size check instead of saying why. ADR 0056. */
    if (kitty_parameter(payload, 'o', compression, sizeof(compression))) {
        if (strcmp(compression, "z") != 0) {
            kitty_fail(session, image_id, quiet, "unsupported-compression", "EINVAL");
            return;
        }
        compressed = 1;
    }
    /* ADR 0200. a=f edits a frame of an image already shown. Only the root
       frame, r=1, is supported: Blit has no animation, and a new frame
       (no r) or another frame would be pixels nothing ever draws. x and y
       place the rectangle in the frame, s and v are its size, and X is the
       composition: 0 blends by alpha, 1 overwrites. */
    if (strcmp(action, "f") == 0) {
        BlitGraphicsImage *target = graphics_image_find(session, (unsigned int)image_id);
        if (placement_rows != 1 || placement_columns != 0 || offset_x > 1 ||
            target == NULL || !target->complete ||
            strcmp(target->protocol, "kitty") != 0) {
            kitty_fail(session, image_id, quiet, "unsupported-frame", "EINVAL");
            return;
        }
        graphics_image_release(&session->terminal_kitty_stage);
        session->terminal_kitty_stage_mode = 2;
        session->terminal_kitty_stage_x = src_x;
        session->terminal_kitty_stage_y = src_y;
        session->terminal_kitty_stage_blend = offset_x == 0;
        stage = 1;
        snprintf(action, sizeof(action), "t");
    } else if ((strcmp(action, "t") == 0 || strcmp(action, "T") == 0) && image_id != 0) {
        BlitGraphicsImage *target = graphics_image_find(session, (unsigned int)image_id);
        /* The same id again replaces what that image shows, as in kitty;
           it used to be refused, and the refusal dropped the image. */
        if (target != NULL && target->complete && strcmp(target->protocol, "kitty") == 0) {
            graphics_image_release(&session->terminal_kitty_stage);
            session->terminal_kitty_stage_mode = 1;
            stage = 1;
        }
    }
    /* Hibr emits the protocol's canonical a=T form.  The following chunks
       deliberately omit a and carry only q=2, so an absent action means a
       continuation of the already allocated image. */
    if (strcmp(action, "T") == 0) {
        display_on_complete = 1;
        snprintf(action, sizeof(action), "t");
    }
    if (action[0] != '\0' && more) {
        /* Subsequent chunks carry no image id. */
        session->terminal_kitty_upload_id = (unsigned int)image_id;
        session->terminal_kitty_upload_active = 1;
    }
    if (action[0] != '\0')
        session->terminal_kitty_upload_quiet = quiet;
    else if (quiet < session->terminal_kitty_upload_quiet)
        quiet = session->terminal_kitty_upload_quiet;
    if (strcmp(action, "d") == 0) {
        /* The target defaults to a, every visible placement. x and y here
           are cell coordinates counted from 1, like cursor positions. */
        char target = 'a';
        if (kitty_parameter(payload, 'd', delete_target, sizeof(delete_target))) {
            if (strlen(delete_target) != 1) {
                kitty_fail(session, image_id, quiet, "unsupported-delete-target", "EINVAL");
                return;
            }
            target = delete_target[0];
        }
        if (!kitty_delete(session, surface, target, (unsigned int)image_id,
                          (unsigned int)placement_id, src_x, src_y, z)) {
            kitty_fail(session, image_id, quiet, "unsupported-delete-target", "EINVAL");
        }
        return;
    }
    if (strcmp(action, "q") == 0) {
        BlitGraphicsImage query;
        char response[64];
        memset(&query, 0, sizeof(query));
        if (image_id == 0 || !kitty_parameter_int(payload, 'f', 0, &format) ||
            !kitty_parameter_int(payload, 's', 0, &width) ||
            !kitty_parameter_int(payload, 'v', 0, &height) ||
            (format == 100 ? separator[1] != '\0' ||
                width < 0 || width > BLIT_GRAPHICS_MAX_WIDTH ||
                height < 0 || height > BLIT_GRAPHICS_MAX_HEIGHT :
             (format != 24 && format != 32) || width < 1 ||
             width > BLIT_GRAPHICS_MAX_WIDTH || height < 1 ||
             height > BLIT_GRAPHICS_MAX_HEIGHT)) {
            kitty_fail(session, image_id, quiet, "query-bounds", "EINVAL");
            return;
        }
        /* Kitty's capability probe is query-only: the `a=q` form carries the
           dimensions and format in the header, then an empty data section.
           It is not a one-pixel upload. Hibr uses precisely this form before
           sending a wallpaper; treating the empty section as malformed makes
           a well-behaved producer stop before it ever transmits the image. If
           a query does carry data, retain the strict size/decode validation so
           malformed probes are still rejected. */
        if (separator[1] != '\0') {
            query.capacity = (size_t)width * (size_t)height *
                (format == 24 ? 3U : 4U);
            query.pixels = (unsigned char *)malloc(query.capacity);
            /* Scratch for the probe's data, charged while it lives. */
            graphics_image_charge(session, &query);
            if (query.pixels == NULL ||
                !kitty_decode_chunk(&query, separator + 1) ||
                query.base64_tail_length != 0 || query.bytes != query.capacity) {
                graphics_image_release(&query);
                kitty_fail(session, image_id, quiet, "query-data", "EINVAL");
                return;
            }
        }
        graphics_image_release(&query);
        snprintf(response, sizeof(response), "OK");
        kitty_reply(session, image_id, quiet, response);
        return;
    }
    if (strcmp(action, "p") == 0) {
        BlitGraphicsPlacement previous, current;
        BlitGraphicsDraw old_draw, new_draw;
        int old_valid = 0, new_valid = 0;
        image = graphics_image_find(session, (unsigned int)image_id);
        /* ADR 0202: the PTY and the frame socket are two inputs, so an a=p
           can be read before its image's first frame. While the session
           has a frame connection, an a=p that keeps the cursor and names
           no image yet is held for two seconds and placed when the frame
           lands. Everything else is Kitty's rule. */
        if (image == NULL && keep_cursor && session->frame_connections > 0) {
            BlitPendingPlacement *slot = NULL;
            int k;
            for (k = 0; k < BLIT_FRAME_PENDING; ++k) {
                BlitPendingPlacement *p = &session->frame_pending[k];
                if (p->used && p->image_id == (unsigned int)image_id && p->id == placement.id) {
                    slot = p;
                    break;
                }
                if (!p->used && slot == NULL) slot = p;
            }
            if (slot == NULL) {
                kitty_fail(session, image_id, quiet, "placement-pending-full", "ENOSPC");
                return;
            }
            slot->used = 1;
            slot->image_id = (unsigned int)image_id;
            slot->id = placement.id;
            slot->x = placement.x; slot->y = placement.y;
            slot->width = placement.width; slot->height = placement.height;
            slot->z = placement.z;
            slot->src_x = placement.src_x; slot->src_y = placement.src_y;
            slot->src_w = placement.src_w; slot->src_h = placement.src_h;
            slot->scroll_anchored = placement.scroll_anchored;
            slot->quiet = quiet;
            slot->deadline_us = monotonic_us() + BLIT_FRAME_PENDING_US;
            return;
        }
        if (image == NULL || !image->complete) {
            kitty_fail(session, image_id, quiet, "placement-incomplete", "ENOENT");
            return;
        }
        if (src_x >= image->width || src_y >= image->height) {
            kitty_fail(session, image_id, quiet, "placement-bounds", "EINVAL");
            return;
        }
        if (kitty_placement_get(image, placement.id, &previous))
            old_valid = blit_graphics_draw_resolve(image, previous.x, previous.y,
                previous.width, previous.height, previous.z, previous.src_x,
                previous.src_y, previous.src_w, previous.src_h, &old_draw);
        if (!kitty_place(session, image, &placement)) {
            kitty_fail(session, image_id, quiet, "placement-store-full", "ENOSPC");
            return;
        }
        if (!keep_cursor)
            kitty_advance_cursor(session, surface, image, placement.id);
        if (kitty_placement_get(image, placement.id, &current))
            new_valid = blit_graphics_draw_resolve(image, current.x, current.y,
                current.width, current.height, current.z, current.src_x,
                current.src_y, current.src_w, current.src_h, &new_draw);
        ++graphics_ledger.placements;
        graphics_ledger_note(session, BLIT_LEDGER_PLACE, image->id, placement.id,
                             new_valid ? &new_draw : NULL, 0, "a=p");
        if (old_valid) mark_graphics_damage(surface, old_draw.x, old_draw.y,
            old_draw.width, old_draw.height, cell_width, cell_height);
        if (new_valid) mark_graphics_damage(surface, new_draw.x, new_draw.y,
            new_draw.width, new_draw.height, cell_width, cell_height);
        if (!surface->damage_valid) mark_surface_damage(surface, 0, 0);
        kitty_reply(session, image_id, quiet, "OK");
        return;
    }
    if ((action[0] != '\0' && strcmp(action, "t") != 0) ||
        (action[0] == '\0' && image_id == 0) || more < 0 || more > 1) {
        kitty_fail(session, image_id, quiet, "unsupported-action", "EINVAL");
        return;
    }
    if (session->terminal_kitty_stage.used &&
        session->terminal_kitty_stage.id == (unsigned int)image_id &&
        !session->terminal_kitty_stage.complete && action[0] == '\0')
        stage = 1;
    shown = graphics_image_find(session, (unsigned int)image_id);
    /* ADR 0202: a descriptor image's pixels only arrive on the frame
       socket; the PTY may place and delete it, nothing more. */
    if (shown != NULL && shown->descriptor) {
        kitty_fail(session, image_id, quiet, "descriptor-image", "EINVAL");
        return;
    }
    image = stage ? (session->terminal_kitty_stage.used ? &session->terminal_kitty_stage : NULL) : shown;
    if (action[0] == '\0' && (image == NULL || image->complete)) {
        graphics_reject(session, "continuation-incomplete");
        return;
    }
    if (stage && action[0] != '\0' && format == 0 &&
        session->terminal_kitty_stage_mode == 2)
        format = 32;  /* a=f's default, as kitty's */
    if (action[0] != '\0' &&
        (!kitty_parameter_int(payload, 'f', 0, &format) ||
         !kitty_parameter_int(payload, 's', 0, &width) ||
         !kitty_parameter_int(payload, 'v', 0, &height))) {
        kitty_fail(session, image_id, quiet, "invalid-dimensions", "EINVAL");
        return;
    }
    if (image != NULL && strcmp(image->protocol, "kitty") != 0) {
        kitty_fail(session, image_id, quiet, "image-protocol-mismatch", "EINVAL");
        return;
    }
    if (image != NULL) {
        if (format == 0) format = image->format;
        if (width == 0) width = image->width;
        if (height == 0) height = image->height;
        /* A continuation chunk carries only m and q, so the transmission's
           compression is whatever the first chunk declared. */
        if (action[0] == '\0') compressed = image->compressed;
    }
    /* f=100 is PNG. It is the protocol's only self-describing format, so
       s and v are optional and the real dimensions are not known until the
       final chunk has arrived and been decoded. ADR 0056. */
    if (format == 100) {
        if (width != 0 || height != 0) {
            if (width < 1 || width > BLIT_GRAPHICS_MAX_WIDTH ||
                height < 1 || height > BLIT_GRAPHICS_MAX_HEIGHT) {
                kitty_fail(session, image_id, quiet, "image-bounds", "EINVAL");
                return;
            }
        }
    } else if ((format != 24 && format != 32) || width < 1 ||
        width > BLIT_GRAPHICS_MAX_WIDTH || height < 1 ||
        height > BLIT_GRAPHICS_MAX_HEIGHT) {
        kitty_fail(session, image_id, quiet, "image-bounds", "EINVAL");
        return;
    }
    if (image == NULL) {
        /* A staged upload has its own slot and takes none of the store's. */
        size_t needed = format == 100 || compressed ?
            (size_t)BLIT_GRAPHICS_MAX_ENCODED_BYTES :
            (size_t)width * (size_t)height * (format == 24 ? 3U : 4U);
        if (needed > BLIT_GRAPHICS_MAX_BYTES) {
            kitty_fail(session, image_id, quiet, "image-bounds", "EFBIG");
            return;
        }
        /* ADR 0226: memory is the limit. Over a budget, pictures nothing
           shows are freed least recently shown first; with only pictures
           on screen left, the new one is refused. */
        if (!graphics_make_room(session, needed, shown)) {
            kitty_fail(session, image_id, quiet, "image-budget", "ENOSPC");
            return;
        }
        if (stage) {
            image = &session->terminal_kitty_stage;
            memset(image, 0, sizeof(*image));
            image->used = 1;
            graphics_image_charge(session, image);
        }
        if (image == NULL)
            image = graphics_image_new(session);
        /* At the ceiling (ADR 0226) the store gives up what a synchronized
           update was holding before it gives up anything else: the held
           frame is not worth refusing a picture for. */
        for (index = 0; image == NULL && index < session->graphics_count; ++index)
            if (session->graphics[index]->used && session->graphics[index]->retired) {
                graphics_image_free(session, session->graphics[index],
                                    "evicted-retired");
                image = graphics_image_new(session);
            }
        if (image == NULL) {
            for (index = 0; index < session->graphics_count; ++index)
                if (session->graphics[index]->used &&
                    !session->graphics[index]->complete) {
                    graphics_image_free(session, session->graphics[index],
                                        "evicted-incomplete");
                    ++session->graphics_evicted;
                    ++session->graphics_freed_unshown;
                    image = graphics_image_new(session);
                    break;
                }
        }
        /* d=a keeps the data of images it unplaced, as the protocol says,
           so a full store may be full of images nothing shows. */
        if (image == NULL)
            image = graphics_reclaim_unshown(session);
        if (image == NULL) {
            ++session->graphics_refused_ceiling;
            kitty_fail(session, image_id, quiet, "image-store-full", "ENOSPC");
            return;
        }
        image->id = (unsigned int)image_id;
        snprintf(image->protocol, sizeof(image->protocol), "kitty");
        image->width = width;
        image->height = height;
        image->format = format;
        /* Kitty RGBA images may contain transparency; only API pixel frames
           prove opacity incrementally before using the packed KMS path. */
        image->opaque = 0;
        image->encoded = format == 100;
        image->compressed = compressed;
        /* A staged payload -- a PNG container, a zlib stream, or a deflated
           PNG which is both -- has no known length until it has been parsed,
           so it accumulates against the staging bound instead of the pixel
           size. */
        image->capacity = needed;
        image->pixels = (unsigned char *)malloc(image->capacity);
        if (image->pixels == NULL) {
            graphics_image_free(session, image, "transmit-failed");
            kitty_fail(session, image_id, quiet, "allocation-failed", "ENOMEM");
            return;
        }
        graphics_image_charge(session, image);
        image->revision = 1;
        image->generation = next_graphics_generation();
    }
    if (action[0] != '\0')
        graphics_ledger_note(session, BLIT_LEDGER_TRANSMIT, (unsigned int)image_id,
                             0, NULL, 0, stage ? "begin,replace" : "begin");
    if (display_on_complete) {
        /* Preserve a=T's display intent while later q=2 chunks arrive.  The
           renderer still waits for complete, so this cannot expose partial
           image data. */
        if (image->width > 0 && image->height > 0 &&
            (src_x >= image->width || src_y >= image->height)) {
            graphics_image_free(session, image, "transmit-failed");
            kitty_fail(session, image_id, quiet, "placement-bounds", "EINVAL");
            return;
        }
        /* A staged replacement is placed on the image it replaces, which
           keeps showing its old pixels until the new ones are complete. */
        if (!kitty_place(session, stage ? shown : image, &placement)) {
            graphics_image_free(session, image, "transmit-failed");
            kitty_fail(session, image_id, quiet, "placement-store-full", "ENOSPC");
            return;
        }
        (stage ? shown : image)->advance = keep_cursor ? 0 : placement_id + 1;
        {
            BlitGraphicsDraw placed_draw;
            const BlitGraphicsImage *placed_image = stage ? shown : image;
            int resolved = blit_graphics_draw_resolve(placed_image, x, y,
                placement_width, placement_height, z, src_x, src_y, src_w,
                src_h, &placed_draw);
            ++graphics_ledger.placements;
            graphics_ledger_note(session, BLIT_LEDGER_PLACE, placed_image->id,
                                 placement.id, resolved ? &placed_draw : NULL, 0,
                                 stage ? "a=T,replace" : "a=T");
        }
    }
    if (image->width != width || image->height != height || image->format != format ||
        !kitty_decode_chunk(image, separator + 1)) {
        graphics_image_free(session, image, "transmit-failed");
        kitty_fail(session, image_id, quiet, "invalid-data", "EINVAL");
        return;
    }
    if (!more) {
        if (image->base64_tail_length != 0 ||
            (!image->encoded && !image->compressed &&
             image->bytes != image->capacity)) {
            graphics_image_free(session, image, "transmit-failed");
            kitty_fail(session, image_id, quiet, "incomplete-data", "EINVAL");
            return;
        }
        /* Inflate before anything reads the payload as content. For f=24/32
           the inflated length is fixed by s and v, so it is both the bound
           and an assertion: a stream that inflates to a different size is a
           reject, not a resize. For f=100 the length is unknown until the
           PNG is parsed, so the staging bound applies and png_decode checks
           the result. ADR 0056. */
        if (image->compressed) {
            size_t expected = image->encoded ?
                (size_t)BLIT_GRAPHICS_MAX_ENCODED_BYTES :
                (size_t)image->width * (size_t)image->height *
                    (image->format == 24 ? 3U : 4U);
            unsigned char *inflated;
            uLongf produced = (uLongf)expected;
            if (!graphics_make_room(session, expected, image)) {
                graphics_image_free(session, image, "transmit-failed");
                kitty_fail(session, image_id, quiet, "image-budget", "ENOSPC");
                return;
            }
            inflated = (unsigned char *)malloc(expected > 0 ? expected : 1U);
            if (inflated == NULL) {
                graphics_image_free(session, image, "transmit-failed");
                kitty_fail(session, image_id, quiet, "allocation-failed", "ENOMEM");
                return;
            }
            if (uncompress(inflated, &produced, image->pixels,
                           (uLong)image->bytes) != Z_OK ||
                (!image->encoded && (size_t)produced != expected)) {
                free(inflated);
                graphics_image_free(session, image, "transmit-failed");
                kitty_fail(session, image_id, quiet, "invalid-compressed-data", "EINVAL");
                return;
            }
            free(image->pixels);
            image->pixels = inflated;
            image->bytes = (size_t)produced;
            image->capacity = expected;
            image->compressed = 0;
            graphics_image_charge(session, image);
        }
        if (image->encoded) {
            /* The container is complete; replace it with decoded samples.
               Dimensions and format now come from the image itself, which
               is the whole point of a self-describing format. */
            unsigned char *decoded = NULL;
            int decoded_width = 0;
            int decoded_height = 0;
            if (!png_decode(image->pixels, image->bytes, &decoded,
                            &decoded_width, &decoded_height)) {
                graphics_image_free(session, image, "transmit-failed");
                kitty_fail(session, image_id, quiet, "invalid-png", "EINVAL");
                return;
            }
            free(image->pixels);
            image->pixels = decoded;
            image->width = decoded_width;
            image->height = decoded_height;
            image->format = 32;
            image->bytes = image->capacity =
                (size_t)decoded_width * (size_t)decoded_height * 4U;
            image->encoded = 0;
            graphics_image_charge(session, image);
            /* Its size is known only now; the container it replaced is
               gone, so a picture over the budget is refused here. */
            if (!graphics_make_room(session, 0, image)) {
                graphics_image_free(session, image, "transmit-failed");
                kitty_fail(session, image_id, quiet, "image-budget", "ENOSPC");
                return;
            }
        }
        /* A PNG's size is only known now, so a source rectangle that starts
           outside it could not be refused when the placement was made. */
        if (!kitty_placements_in_bounds(image)) {
            graphics_image_free(session, image, "transmit-failed");
            kitty_fail(session, image_id, quiet, "placement-bounds", "EINVAL");
            return;
        }
        image->complete = 1;
        image->generation = next_graphics_generation();
        graphics_ledger.upload_bytes_landed += (unsigned long long)image->bytes;
        graphics_ledger_note(session, BLIT_LEDGER_TRANSMIT, (unsigned int)image_id,
                             0, NULL, (unsigned long long)image->bytes,
                             stage ? (session->terminal_kitty_stage_mode == 2 ?
                                      "complete,edit" : "complete,replace") :
                                     "complete");
        if (session->terminal_kitty_upload_active &&
            session->terminal_kitty_upload_id == image->id)
            session->terminal_kitty_upload_active = 0;
        /* ADR 0200: a staged upload lands now, all at once. An edit damages
           only the cells its rectangle lands on. */
        if (image == &session->terminal_kitty_stage) {
            int edit = session->terminal_kitty_stage_mode == 2;
            int ex = session->terminal_kitty_stage_x, ey = session->terminal_kitty_stage_y;
            int ew = image->width, eh = image->height;
            if (!kitty_stage_land(session, image_id, quiet))
                return;
            image = graphics_image_find(session, (unsigned int)image_id);
            if (edit && image->advance == 0) {
                mark_graphics_rect_damage(surface, image, ex, ey, ew, eh,
                                          cell_width, cell_height);
                kitty_reply(session, image_id, quiet, "OK");
                return;
            }
        }
        if (image->advance > 0) {
            kitty_advance_cursor(session, surface, image,
                                 (unsigned int)(image->advance - 1));
            image->advance = 0;
        }
        mark_graphics_image_damage(surface, image, cell_width, cell_height);
        /* Kitty answers a completed transmission (a=t, a=T, a=f) with OK
           unless q= quiets it (ADR 0200); a producer probing for a=f keys
           on this. */
        kitty_reply(session, image_id, quiet, "OK");
    }
}

static int sixel_number(const char **cursor, int fallback)
{
    char *end;
    long value;
    if (**cursor < '0' || **cursor > '9')
        return fallback;
    value = strtol(*cursor, &end, 10);
    if (value < 0 || value > 2147483647L)
        return -1;
    *cursor = end;
    return (int)value;
}

/* The decoder's canvas. One write site for a pixel, because the previous
   decoder inlined the same store twice -- once for a bare sixel byte and
   once for a `!` run -- and the off-by-one band check (`y + 5 >= 512`, which
   refused a band whose first bit alone was set) existed in only one of the
   two copies (issue #8).

   Rows are allocated as the stream reaches them. A full-height canvas is
   64 MiB, which is the graphics byte budget; an 80x40 picture touches 48
   rows of it. The stride is the full bound so that growing the canvas never
   has to re-lay-out what is already drawn. */
typedef struct {
    unsigned char *pixels;
    int rows;
    int maximum_x;
    int maximum_y;
    int exhausted;
    /* ADR 0226: the scratch is picture memory, charged to the session. */
    BlitGraphicsBudget *budget;
    size_t charged;
} BlitSixelCanvas;

#define BLIT_SIXEL_STRIDE ((size_t)BLIT_SIXEL_MAX_WIDTH * 4U)

static int sixel_canvas_reserve(BlitSixelCanvas *canvas, int rows)
{
    unsigned char *grown;
    int target = canvas->rows > 0 ? canvas->rows : 6;

    if (canvas->exhausted)
        return 0;
    if (rows <= canvas->rows)
        return 1;
    if (rows > BLIT_SIXEL_MAX_HEIGHT)
        return 0;
    while (target < rows)
        target *= 2;
    if (target > BLIT_SIXEL_MAX_HEIGHT)
        target = BLIT_SIXEL_MAX_HEIGHT;
    grown = (unsigned char *)realloc(canvas->pixels,
                                     (size_t)target * BLIT_SIXEL_STRIDE);
    if (grown == NULL) {
        canvas->exhausted = 1;
        return 0;
    }
    memset(grown + (size_t)canvas->rows * BLIT_SIXEL_STRIDE, 0,
           (size_t)(target - canvas->rows) * BLIT_SIXEL_STRIDE);
    canvas->pixels = grown;
    canvas->rows = target;
    blit_graphics_account(canvas->budget, &canvas->charged,
                          (size_t)target * BLIT_SIXEL_STRIDE);
    return 1;
}

static void sixel_canvas_free(BlitSixelCanvas *canvas)
{
    free(canvas->pixels);
    canvas->pixels = NULL;
    blit_graphics_account(canvas->budget, &canvas->charged, 0);
}

/* Clips. Sixel has no reliable end-of-image size declaration -- the `"`
   raster attributes are optional -- so a decoder that aborts on the first
   out-of-range pixel discards images it could have drawn. */
static void sixel_canvas_plot(BlitSixelCanvas *canvas, int x, int y,
                              uint32_t colour)
{
    size_t offset;

    if (x < 0 || y < 0 || x >= BLIT_SIXEL_MAX_WIDTH ||
        y >= BLIT_SIXEL_MAX_HEIGHT)
        return;
    if (!sixel_canvas_reserve(canvas, y + 1))
        return;
    offset = (size_t)y * BLIT_SIXEL_STRIDE + (size_t)x * 4U;
    canvas->pixels[offset] = (unsigned char)(colour >> 16);
    canvas->pixels[offset + 1U] = (unsigned char)(colour >> 8);
    canvas->pixels[offset + 2U] = (unsigned char)colour;
    canvas->pixels[offset + 3U] = 255;
    if (x + 1 > canvas->maximum_x) canvas->maximum_x = x + 1;
    if (y + 1 > canvas->maximum_y) canvas->maximum_y = y + 1;
}

static void terminal_sixel_reset_palette(BlitSession *session)
{
    session->terminal_sixel_palette_ready = 0;
}

static void terminal_sixel_prepare_palette(BlitSession *session)
{
    int i;

    if (session->terminal_sixel_palette_ready)
        return;
    for (i = 0; i < BLIT_SIXEL_COLOR_REGISTERS; ++i)
        session->terminal_sixel_palette[i] = terminal_sixel_default_colour(i);
    session->terminal_sixel_palette_ready = 1;
}

/* `body` points at the first sixel data byte, after the introducer's
   P1;P2;P3 parameters and its final 'q'. The caller owns that parsing
   because the parameters belong to the DCS introducer rather than to the
   sixel data stream; `background_select` is that introducer's P2. */
static void terminal_apply_sixel(BlitSession *session, BlitSurface *surface,
                                 const char *body, int background_select)
{
    BlitSixelCanvas canvas;
    uint32_t *palette;
    const char *cursor = body;
    int current_color = 0;
    int x = 0;
    int y = 0;
    int raster_width = 0;
    int raster_height = 0;
    int cell_width = session->terminal_cell_width > 0 ?
        session->terminal_cell_width : 8;
    int cell_height = session->terminal_cell_height > 0 ?
        session->terminal_cell_height : 16;
    int width;
    int height;
    int start_x = surface->cursor_x;
    int start_y = surface->cursor_y;
    int origin_column;
    int origin_row;
    int scrolled = 0;
    int source_x = 0;
    int source_y = 0;
    int i;
    BlitGraphicsImage *image = NULL;
    int image_id = 1;

    memset(&canvas, 0, sizeof(canvas));
    if (session->graphics_budget.server == NULL)
        session->graphics_budget.server = &graphics_memory.budget;
    canvas.budget = &session->graphics_budget;
    if (!sixel_canvas_reserve(&canvas, 6)) {
        graphics_reject(session, "sixel-allocation-failed");
        return;
    }
    terminal_sixel_prepare_palette(session);
    palette = session->terminal_sixel_palette;
    while (*cursor != '\0') {
        unsigned char command = (unsigned char)*cursor++;
        if (command == '"') {
            int aspect_y = sixel_number(&cursor, 1);
            int aspect_x;
            int declared_width;
            int declared_height;
            if (*cursor == ';') ++cursor;
            aspect_x = sixel_number(&cursor, 1);
            if (*cursor == ';') ++cursor;
            declared_width = sixel_number(&cursor, 0);
            if (*cursor == ';') ++cursor;
            declared_height = sixel_number(&cursor, 0);
            (void)aspect_y;
            (void)aspect_x;
            /* Clamped, not rejected: a declaration larger than the bound
               describes an image Blit will draw the visible part of. */
            if (declared_width < 0) declared_width = 0;
            if (declared_height < 0) declared_height = 0;
            if (declared_width > BLIT_SIXEL_MAX_WIDTH)
                declared_width = BLIT_SIXEL_MAX_WIDTH;
            if (declared_height > BLIT_SIXEL_MAX_HEIGHT)
                declared_height = BLIT_SIXEL_MAX_HEIGHT;
            raster_width = declared_width;
            raster_height = declared_height;
        } else if (command == '#') {
            int colour = sixel_number(&cursor, -1);
            if (colour < 0 || colour >= BLIT_SIXEL_COLOR_REGISTERS) {
                sixel_canvas_free(&canvas);
                graphics_reject(session, "sixel-colour");
                return;
            }
            current_color = colour;
            if (*cursor == ';') {
                int mode;
                int first;
                int second;
                int third;
                ++cursor;
                mode = sixel_number(&cursor, -1);
                if (*cursor == ';') ++cursor;
                first = sixel_number(&cursor, -1);
                if (*cursor == ';') ++cursor;
                second = sixel_number(&cursor, -1);
                if (*cursor == ';') ++cursor;
                third = sixel_number(&cursor, -1);
                if (mode < 0 || first < 0 || second < 0 || third < 0) {
                    sixel_canvas_free(&canvas);
                    graphics_reject(session, "sixel-colour");
                    return;
                }
                /* Components clamp rather than discarding the image, and an
                   introducer naming a colour space Blit does not model
                   leaves the register as it was: the picture stays visible,
                   which beats every alternative (issue #9). */
                if (mode == 1) {
                    palette[current_color] =
                        terminal_sixel_hls_to_rgb(first, second, third);
                } else if (mode == 2) {
                    if (first > 100) first = 100;
                    if (second > 100) second = 100;
                    if (third > 100) third = 100;
                    palette[current_color] =
                        ((uint32_t)(first * 255 / 100) << 16) |
                        ((uint32_t)(second * 255 / 100) << 8) |
                        (uint32_t)(third * 255 / 100);
                }
            }
        } else if (command == '!') {
            int repeat = sixel_number(&cursor, -1);
            unsigned char sixel;
            int bit;
            /* Only an unparseable run is refused: no digits, or a byte that
               is not sixel data. `!0~` repeats nothing and is legal. */
            if (repeat < 0 || *cursor < '?' || *cursor > '~') {
                sixel_canvas_free(&canvas);
                graphics_reject(session, "sixel-repeat");
                return;
            }
            sixel = (unsigned char)*cursor++ - 63U;
            /* A run wider than the bound is saturated rather than refused.
               `!1920~` is the most natural thing an encoder emits for a flat
               region, and every write past the bound clips anyway, so
               saturating x is behaviourally identical and finite. */
            if (repeat > BLIT_SIXEL_MAX_WIDTH)
                repeat = BLIT_SIXEL_MAX_WIDTH;
            for (i = 0; i < repeat; ++i) {
                for (bit = 0; bit < 6; ++bit)
                    if (sixel & (1U << bit))
                        sixel_canvas_plot(&canvas, x, y + bit,
                                          palette[current_color]);
                ++x;
                if (x > BLIT_SIXEL_MAX_WIDTH)
                    x = BLIT_SIXEL_MAX_WIDTH;
            }
        } else if (command == '$') {
            x = 0;
        } else if (command == '-') {
            x = 0;
            if (y < BLIT_SIXEL_MAX_HEIGHT)
                y += 6;
        } else if (command >= '?' && command <= '~') {
            unsigned char sixel = command - 63U;
            int bit;
            for (bit = 0; bit < 6; ++bit)
                if (sixel & (1U << bit))
                    sixel_canvas_plot(&canvas, x, y + bit,
                                      palette[current_color]);
            ++x;
            if (x > BLIT_SIXEL_MAX_WIDTH)
                x = BLIT_SIXEL_MAX_WIDTH;
        }
    }
    width = canvas.maximum_x;
    height = canvas.maximum_y;
    if (raster_width > 0 && width > raster_width)
        width = raster_width;
    if (raster_height > 0 && height > raster_height)
        height = raster_height;
    if (width < 1 || height < 1) {
        sixel_canvas_free(&canvas);
        graphics_reject(session, canvas.exhausted ?
                        "sixel-allocation-failed" : "sixel-empty");
        return;
    }
    if (raster_width > width) width = raster_width;
    if (raster_height > height) height = raster_height;
    if (!sixel_canvas_reserve(&canvas, height)) {
        sixel_canvas_free(&canvas);
        graphics_reject(session, "sixel-allocation-failed");
        return;
    }
    /* P2 background select. 1 leaves an unset pixel transparent; 0 and 2
       both paint it with the current background colour, and 0 is what a
       bare `DCS q` means -- so the common introducer asks for an opaque
       image, which the always-transparent calloc could never produce
       (issue #11). */
    if (background_select != 1) {
        uint32_t background = session->terminal_background_set ?
            session->terminal_background : session_default_background(session);
        int row;
        for (row = 0; row < height; ++row) {
            unsigned char *line = canvas.pixels + (size_t)row *
                BLIT_SIXEL_STRIDE;
            int column;
            for (column = 0; column < width; ++column)
                if (line[(size_t)column * 4U + 3U] == 0) {
                    line[(size_t)column * 4U] =
                        (unsigned char)(background >> 16);
                    line[(size_t)column * 4U + 1U] =
                        (unsigned char)(background >> 8);
                    line[(size_t)column * 4U + 2U] =
                        (unsigned char)background;
                    line[(size_t)column * 4U + 3U] = 255;
                }
        }
    }
    /* ADR 0226: the picture's room within the budgets, then its record. */
    if (!graphics_make_room(session, (size_t)width * (size_t)height * 4U, NULL)) {
        sixel_canvas_free(&canvas);
        graphics_reject(session, "image-budget");
        return;
    }
    image = graphics_image_new(session);
    if (image == NULL)
        image = graphics_reclaim_unshown(session);
    if (image == NULL) {
        sixel_canvas_free(&canvas);
        ++session->graphics_refused_ceiling;
        graphics_reject(session, "image-store-full");
        return;
    }
    while (graphics_image_find(session, (unsigned int)image_id) != NULL) {
        ++image_id;
        if (image_id <= 0) image_id = 1;
    }
    /* Placement and the cursor contract. Before issue #11 the decoder put
       the image at the cursor's pixel offset and returned without touching
       the cursor, so text printed afterwards was written over the image and
       a script emitting several images stacked them all at one origin. */
    if (session->terminal_sixel_display_mode) {
        /* DECSDM set: the image is homed and the cursor is left alone. */
        origin_column = 0;
        origin_row = 0;
    } else {
        int rows = (height + cell_height - 1) / cell_height;
        int advances = session->terminal_sixel_cursor_right ? rows - 1 : rows;
        origin_column = start_x;
        for (i = 0; i < advances; ++i) {
            int before = surface->cursor_y;
            terminal_index(session, surface);
            if (surface->cursor_y == before)
                ++scrolled;
        }
        if (session->terminal_sixel_cursor_right) {
            surface->cursor_x = start_x + (width + cell_width - 1) /
                cell_width;
            if (surface->cursor_x > surface->width - 1)
                surface->cursor_x = surface->width - 1;
        } else {
            surface->cursor_x = surface->lrmm_enabled ?
                surface->left_margin : 0;
        }
        session->terminal_wrap_pending = 0;
        origin_row = start_y - scrolled;
    }
    /* What is left after the screen's edges have taken their share. The
       source rectangle carries the crop so the visible part is drawn at its
       true size rather than squeezed into the remaining space. */
    if (origin_row < 0) {
        source_y = -origin_row * cell_height;
        if (source_y >= height) source_y = height - 1;
        origin_row = 0;
    }
    if (origin_column < 0) {
        source_x = -origin_column * cell_width;
        if (source_x >= width) source_x = width - 1;
        origin_column = 0;
    }
    {
        int pixel_x = origin_column * cell_width;
        int pixel_y = origin_row * cell_height;
        int visible_width = width - source_x;
        int visible_height = height - source_y;
        int screen_width = surface->width * cell_width;
        int screen_height = surface->height * cell_height;
        if (pixel_x + visible_width > screen_width)
            visible_width = screen_width - pixel_x;
        if (pixel_y + visible_height > screen_height)
            visible_height = screen_height - pixel_y;
        if (visible_width < 1) visible_width = 1;
        if (visible_height < 1) visible_height = 1;
        image->pixels = (unsigned char *)malloc((size_t)width *
                                                (size_t)height * 4U);
        if (image->pixels == NULL) {
            sixel_canvas_free(&canvas);
            graphics_image_release(image);
            graphics_reject(session, "sixel-allocation-failed");
            return;
        }
        image->complete = 1;
        image->id = (unsigned int)image_id;
        snprintf(image->protocol, sizeof(image->protocol), "sixel");
        image->width = width;
        image->height = height;
        image->format = 32;
        image->opaque = background_select != 1;
        image->bytes = image->capacity = (size_t)width * (size_t)height * 4U;
        graphics_image_charge(session, image);
        for (i = 0; i < height; ++i)
            memcpy(image->pixels + (size_t)i * (size_t)width * 4U,
                   canvas.pixels + (size_t)i * BLIT_SIXEL_STRIDE,
                   (size_t)width * 4U);
        image->visible = 1;
        image->x = pixel_x;
        image->y = pixel_y;
        image->src_x = source_x;
        image->src_y = source_y;
        image->src_w = visible_width;
        image->src_h = visible_height;
        image->scroll_anchored = 1;
        image->placement_width = visible_width;
        image->placement_height = visible_height;
        image->revision = 1;
        image->generation = next_graphics_generation();
    }
    sixel_canvas_free(&canvas);
    mark_graphics_image_damage(surface, image, cell_width, cell_height);
}

/* XTGETTCAP: DCS + q <hex-name> [; <hex-name>...] ST (issue #4).
 *
 * Every request used to be answered with the failure status and the names
 * echoed back, so TN, colors, RGB and everything else reported *unsupported*
 * where Blit plainly supports the capability. Blit advertises
 * TERM=xterm-kitty, and a client that trusts that string then asks here to
 * confirm truecolor before enabling it -- a blanket failure pushes a
 * well-behaved client onto its most conservative path, which is a silent
 * downgrade of exactly the fidelity the string promised.
 *
 * Answered are the capabilities whose value Blit genuinely owns and which do
 * not depend on a mode that can change between the question and the answer.
 * The arrow keys are deliberately not here: kcuu1 is ESC O A in application
 * cursor mode and ESC [ A outside it, so any single value would be wrong half
 * the time, and a wrong answer is worse than the honest refusal.
 *
 * One DCS per requested name, which is what xterm and kitty both do, so a
 * mixed request is answered rather than failing whole. A boolean capability
 * that holds answers with its name and no value. */
static int terminal_hex_value(char digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

static int terminal_hex_decode(const char *hex, size_t length, char *out,
                               size_t capacity)
{
    size_t index;
    size_t used = 0;

    if ((length % 2) != 0)
        return 0;
    for (index = 0; index + 1 < length + 1 && index < length; index += 2) {
        int high = terminal_hex_value(hex[index]);
        int low = terminal_hex_value(hex[index + 1]);
        if (high < 0 || low < 0 || used + 1 >= capacity)
            return 0;
        out[used++] = (char)((high << 4) | low);
    }
    out[used] = '\0';
    return 1;
}

static void terminal_hex_encode(const char *text, char *out, size_t capacity)
{
    static const char digits[] = "0123456789ABCDEF";
    size_t used = 0;
    size_t index;

    for (index = 0; text[index] != '\0' && used + 2 < capacity; ++index) {
        out[used++] = digits[(unsigned char)text[index] >> 4];
        out[used++] = digits[(unsigned char)text[index] & 0xf];
    }
    out[used] = '\0';
}

/* The value of one capability, or NULL when Blit does not own it. `boolean`
   is set for a capability that is reported by its presence alone. */
static const char *terminal_termcap_value(const BlitSession *session,
                                          const BlitSurface *surface,
                                          const char *name, char *storage,
                                          size_t capacity, int *boolean)
{
    *boolean = 0;
    if (strcmp(name, "TN") == 0 || strcmp(name, "name") == 0)
        return "xterm-kitty";
    if (strcmp(name, "Co") == 0 || strcmp(name, "colors") == 0) {
        /* The terminfo entry for the TERM Blit advertises says 256. Truecolor
           is signalled by RGB and Tc, which is how a client is supposed to
           learn it; claiming 16777216 here would disagree with the entry the
           client already loaded. */
        snprintf(storage, capacity, "256");
        return storage;
    }
    if (strcmp(name, "RGB") == 0) {
        snprintf(storage, capacity, "8/8/8");
        return storage;
    }
    if (strcmp(name, "Fnt") == 0) {
        /* Gitea #212: FNT binds a slot to a face and SGR 11-19 select it. */
        *boolean = 1;
        return storage;
    }
    if (strcmp(name, "Fnts") == 0) {
        /* The faces FNT may bind: "<number>:<id>,...". */
        font_registry_selectable_list(storage, capacity);
        return storage;
    }
    if (strcmp(name, "cols") == 0) {
        snprintf(storage, capacity, "%d", surface->width);
        return storage;
    }
    if (strcmp(name, "lines") == 0) {
        snprintf(storage, capacity, "%d", surface->height);
        return storage;
    }
    if (strcmp(name, "Tc") == 0) {
        /* Truecolor. Blit stores a 24-bit value per cell and the SGR parser
           takes 38;2 and 48;2, so this is the capability as tmux defines it. */
        *boolean = 1;
        return storage;
    }
    if (strcmp(name, "bce") == 0) {
        /* Back-colour erase: terminal_erase_cell applies the pen background
           to the cell it clears. Reported because the code does it, and
           asserted by a conformance vector rather than taken on trust. */
        *boolean = 1;
        return storage;
    }
    if (strcmp(name, "sgr-framed") == 0 ||
        strcmp(name, "sgr-framed-bar") == 0 ||
        strcmp(name, "sgr-shadow") == 0 ||
        strcmp(name, "sgr-icon-pen") == 0) {
        /* Blit's own SGR extensions, under the names GET /v1/server lists in
           `capabilities`, so a client that holds the terminal and not the HTTP
           API can ask the terminal itself (hibr#476). Booleans: present or
           refused, never a version. */
        *boolean = 1;
        return storage;
    }
    (void)session;
    return NULL;
}

static void terminal_report_termcap(BlitSession *session,
                                    const BlitSurface *surface,
                                    const char *request)
{
    const char *cursor = request;

    while (*cursor != '\0') {
        const char *separator = strchr(cursor, ';');
        size_t length = separator != NULL ? (size_t)(separator - cursor) :
            strlen(cursor);
        char name[64];
        /* Fnts, the selectable faces (Gitea #212), is the longest value. */
        char value[600];
        char encoded_name[160];
        char encoded_value[1210];
        char reply[1400];
        const char *resolved;
        int boolean = 0;

        if (length == 0 || !terminal_hex_decode(cursor, length, name,
                                                sizeof(name))) {
            /* A name that is not hex is refused with nothing echoed: the
               reply goes to the program's input, so echoing the request
               verbatim typed whatever it held -- a line feed and a command
               from a file being shown -- into the shell (security review
               SR-4). */
            snprintf(reply, sizeof(reply), "\033P0+r\033\\");
            terminal_write_reply(session, reply);
        } else {
            resolved = terminal_termcap_value(session, surface, name, value,
                                              sizeof(value), &boolean);
            terminal_hex_encode(name, encoded_name, sizeof(encoded_name));
            if (resolved == NULL) {
                snprintf(reply, sizeof(reply), "\033P0+r%s\033\\",
                         encoded_name);
            } else if (boolean) {
                snprintf(reply, sizeof(reply), "\033P1+r%s\033\\",
                         encoded_name);
            } else {
                terminal_hex_encode(resolved, encoded_value,
                                    sizeof(encoded_value));
                snprintf(reply, sizeof(reply), "\033P1+r%s=%s\033\\",
                         encoded_name, encoded_value);
            }
            terminal_write_reply(session, reply);
        }
        if (separator == NULL)
            break;
        cursor = separator + 1;
    }
}

/* How many of this session's image slots are in use. The decode outcome is
   read as a delta across it, because a graphics sequence can also replace or
   delete an image rather than add one. */
static int session_graphics_in_use(const BlitSession *session)
{
    int count = 0;
    int i;

    for (i = 0; i < session->graphics_count; ++i)
        if (session->graphics[i]->used)
            ++count;
    return count;
}

/* One trace entry per graphics payload that reaches the parser, carrying what
   arrived and what became of it.

   Issue #19 is the reason this exists: the live desktop presents no bitmap at
   all, and from outside Blit "the producer never sent an image" and "Blit
   decoded it and threw it away" are the same observation -- zero images, no
   errors, a healthy session. The entry is written after the decode so it can
   say which of the two happened, and `kind` is a graphics kind rather than
   `surface_update`, so a busy external terminal cannot evict it; the counters
   on the runtime survive even that. */
static void trace_graphics_payload(BlitRuntime *runtime, BlitSession *session,
                                   const char *protocol, const char *header,
                                   int bytes, int images_before,
                                   unsigned long rejected_before)
{
    char detail[512];
    int images_after = session_graphics_in_use(session);
    unsigned long rejected = session->graphics_rejected - rejected_before;

    ++runtime->graphics_payloads;
    if (strcmp(protocol, "kitty") == 0) {
        ++runtime->graphics_payloads_kitty;
        ++session->graphics_kitty;
    } else {
        ++runtime->graphics_payloads_sixel;
        ++session->graphics_sixel;
    }
    if (rejected > 0)
        ++runtime->graphics_payloads_rejected;
    snprintf(detail, sizeof(detail),
             "protocol=%s session=session-%llu bytes=%d header=%s "
             "images=%d->%d rejected=%lu reason=%s",
             protocol, session->id, bytes, header, images_before,
             images_after, rejected,
             rejected > 0 && session->graphics_last_error[0] != '\0' ?
                 session->graphics_last_error : "-");
    diagnostic_trace(runtime, "graphics_payload", detail);
}

/* The leading control bytes of a payload, for the trace. Taken before the
   decoder runs because terminal_apply_kitty writes into the buffer it
   parses. */
static void graphics_payload_header(const char *payload, char *out,
                                    size_t capacity)
{
    size_t length = 0;

    while (payload[length] != '\0' && payload[length] != ';' &&
           length + 1 < capacity && length < 48)
        ++length;
    memcpy(out, payload, length);
    out[length] = '\0';
}

#endif
