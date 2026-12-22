/* Production scaler: clipping must bound work, not just final pixel stores,
   and every pixel is the one the plain formula gives (#234). */
#include "../../src/blit_kms.c"

static unsigned int next_random(unsigned int below)
{
    static unsigned long long state = 88172645463325252ULL;
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    return (unsigned int)(state >> 20) % below;
}

/* One picture by definition: source pixel floor(d * src / size), each
   channel (source * alpha + under * (255 - alpha)) / 255, rounded down. */
static void plain_graphic(uint32_t *pixels, int width, int height, const BlitGraphicsDraw *draw,
                          int x0, int y0, int x1, int y1)
{
    int x, y, shift;
    for (y = y0 < 0 ? 0 : y0; y < y1 && y < height; ++y)
        for (x = x0 < 0 ? 0 : x0; x < x1 && x < width; ++x) {
            const BlitGraphicsImage *image = draw->image;
            int dx = x - draw->x, dy = y - draw->y, bpp = image->format / 8;
            const unsigned char *source;
            unsigned int alpha;
            uint32_t under = pixels[y*width+x], result = 0;
            if (dx < 0 || dy < 0 || dx >= draw->width || dy >= draw->height) continue;
            source = image->pixels + ((draw->src_y + dy*draw->src_h/draw->height)*image->width +
                                      draw->src_x + dx*draw->src_w/draw->width)*bpp;
            alpha = bpp == 4 ? source[3] : 255;
            for (shift = 16; shift >= 0; shift -= 8)
                result |= ((source[(16-shift)/8]*alpha + ((under >> shift) & 255)*(255-alpha))/255) << shift;
            pixels[y*width+x] = result;
        }
}

static int same_as_plain(void)
{
    enum { WIDE = 211, HIGH = 133, DRAWS = 4000 };
    static uint32_t drawn[WIDE*HIGH], plain[WIDE*HIGH];
    static unsigned char source[64*64*4];
    KmsOutput output;
    BlitGraphicsImage image;
    BlitGraphicsDraw draw;
    int n, i;
    memset(&output, 0, sizeof(output)); memset(&image, 0, sizeof(image)); memset(&draw, 0, sizeof(draw));
    output.mode.hdisplay = WIDE; output.mode.vdisplay = HIGH;
    output.back.map = drawn; output.back.pitch = WIDE*4;
    image.pixels = source; draw.image = &image;
    for (n = 0; n < DRAWS; ++n) {
        int kind = next_random(5), alphas = next_random(4), flat = next_random(2), whole = next_random(3) == 0;
        int x0 = whole ? 0 : (int)next_random(WIDE)-10, y0 = whole ? 0 : (int)next_random(HIGH)-10;
        int x1 = whole ? WIDE : x0+(int)next_random(WIDE), y1 = whole ? HIGH : y0+(int)next_random(HIGH);
        uint32_t ground = next_random(0x1000000);
        image.width = 1+next_random(64); image.height = 1+next_random(64);
        image.format = next_random(4) ? 32 : 24;
        for (i = 0; i < image.width*image.height*4; ++i) source[i] = (unsigned char)next_random(256);
        /* Any alpha, one alpha, none or all, and all: the last may say so. */
        for (i = 3; image.format == 32 && alphas && i < image.width*image.height*4; i += 4)
            source[i] = alphas == 1 ? n : alphas == 2 ? 255*next_random(2) : 255;
        image.opaque = alphas == 3 && next_random(2);
        draw.src_x = next_random(image.width); draw.src_y = next_random(image.height);
        draw.src_w = 1+next_random(image.width-draw.src_x); draw.src_h = 1+next_random(image.height-draw.src_y);
        draw.width = kind == 0 ? draw.src_w : kind == 1 ? draw.src_w*(1+next_random(9)) : 1+next_random(300);
        draw.height = kind == 0 ? draw.src_h : kind == 1 ? draw.src_h*(1+next_random(9)) : 1+next_random(200);
        draw.x = (int)next_random(120)-60; draw.y = (int)next_random(100)-50;
        for (i = 0; i < WIDE*HIGH; ++i) drawn[i] = plain[i] = flat ? ground : next_random(0x1000000);
        draw_graphic(&output, &draw, 0, 0, x0, y0, x1, y1);
        plain_graphic(plain, WIDE, HIGH, &draw, x0, y0, x1, y1);
        for (i = 0; i < WIDE*HIGH; ++i)
            if (drawn[i] != plain[i]) {
                fprintf(stderr, "KMS_CLIP_PLAIN_FAIL draw=%d format=%d opaque=%d source=%dx%d size=%dx%d x=%d y=%d drawn=%06x plain=%06x\n",
                        n, image.format, image.opaque, draw.src_w, draw.src_h, draw.width, draw.height, i%WIDE, i/WIDE,
                        drawn[i], plain[i]);
                return 0;
            }
    }
    return 1;
}

int main(void)
{
    KmsOutput output;
    BlitGraphicsImage image;
    BlitGraphicsDraw draw;
    uint32_t *pixels, *reference;
    unsigned char source[97*53*4];
    long long started, full_us, clipped_us;
    int x, y, i, format;
    if (!same_as_plain()) return 1;
    memset(&output, 0, sizeof(output));
    memset(&image, 0, sizeof(image));
    memset(&draw, 0, sizeof(draw));
    pixels = malloc(1920*1080*4); reference = malloc(1920*1080*4);
    if (!pixels || !reference) return 2;
    for (i = 0; i < sizeof(source); ++i) source[i] = (unsigned char)(i*37+11);
    output.mode.hdisplay = 1920; output.mode.vdisplay = 1080;
    output.back.map = pixels; output.back.pitch = 1920*4;
    image.width = 97; image.height = 53; image.pixels = source;
    draw.image = &image; draw.src_x = 3; draw.src_y = 2;
    draw.src_w = 91; draw.src_h = 47; draw.width = 1919; draw.height = 1079;
    draw.x = -7; draw.y = -9;
    for (format = 24; format <= 32; format += 8) {
        image.format = format;
        for (i = 0; i < 1920*1080; ++i) pixels[i] = 0x123456;
        draw_graphic(&output, &draw, 0, 0, 0, 0, 1920, 1080);
        memcpy(reference, pixels, 1920*1080*4);
        for (i = 0; i < 1920*1080; ++i) pixels[i] = 0x123456;
        draw_graphic(&output, &draw, 0, 0, 103, 71, 127, 103);
        for (y = 0; y < 1080; ++y) for (x = 0; x < 1920; ++x)
            if (pixels[y*1920+x] != (x>=103 && x<127 && y>=71 && y<103 ? reference[y*1920+x] : 0x123456)) {
                fprintf(stderr, "KMS_CLIP_PIXEL_FAIL format=%d x=%d y=%d\n", format, x, y); return 1;
            }
    }
    image.format = 24;
    started = kms_now_us();
    for (i = 0; i < 20; ++i) draw_graphic(&output, &draw, 0, 0, 0, 0, 1920, 1080);
    full_us = kms_now_us()-started;
    started = kms_now_us();
    for (i = 0; i < 20; ++i) draw_graphic(&output, &draw, 0, 0, 103, 71, 127, 103);
    clipped_us = kms_now_us()-started;
    printf("KMS_CLIP_TIMING full_us=%lld clipped_us=%lld ratio=%.6f\n", full_us, clipped_us, (double)clipped_us/full_us);
    free(pixels); free(reference);
    if (full_us < 1 || clipped_us > full_us/10) {
        fprintf(stderr, "KMS_CLIP_WORK_FAIL small damage still scans the full destination image\n"); return 1;
    }
    puts("KMS_GRAPHICS_CLIP_PASS fractional_scale=exact rgb_rgba=exact negative_origin=exact outside_damage=unchanged work=bounded plain_formula=4000_draws_exact");
    return 0;
}
