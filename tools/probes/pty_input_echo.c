/* PTY input sink for the deterministic Blit keyboard/mouse gate. */
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <fcntl.h>
#include <sys/select.h>
#include <unistd.h>

#include "../../src/blit_graphics.h"

int main(int argc, char **argv)
{
    struct termios saved;
    struct termios raw;
    unsigned char byte;
    int mouse = 0;
    int focus = 0;
    int wide = 0;
    int kitty = 0;
    int kitty_limits = 0;
    int kitty_query = 0;
    int sixel = 0;
    int stack = 0;
    int soak = 0;
    int argument;
    for (argument = 1; argument < argc; ++argument) {
        if (strcmp(argv[argument], "--mouse") == 0) mouse = 1;
        if (strcmp(argv[argument], "--focus") == 0) focus = 1;
        if (strcmp(argv[argument], "--wide") == 0) wide = 1;
        if (strcmp(argv[argument], "--kitty") == 0) kitty = 1;
        if (strcmp(argv[argument], "--kitty-limits") == 0) kitty_limits = 1;
        if (strcmp(argv[argument], "--kitty-query") == 0) kitty_query = 1;
        if (strcmp(argv[argument], "--sixel") == 0) sixel = 1;
        if (strcmp(argv[argument], "--stack") == 0) stack = 1;
        if (strcmp(argv[argument], "--soak") == 0) soak = 1;
    }
    if (tcgetattr(STDIN_FILENO, &saved) == 0) {
        raw = saved;
        cfmakeraw(&raw);
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    /* Any-event reporting plus SGR encoding makes pointer bytes unambiguous. */
    /* Exercise the legacy VT application-keypad selector as well as the
       modern private mouse modes. */
    fputs("\033=", stdout);
    if (mouse)
        fputs("\033[?1003h\033[?1006h", stdout);
    if (focus)
        fputs("\033[?1004h", stdout);
    if (kitty) {
        fputs("\033_Ga=t,f=24,s=1,v=1,i=7,m=1;/w\033\\"
              "\033_Ga=t,i=7,m=0;AA\033\\", stdout);
        if (stack)
            fputs("\033_Ga=t,f=24,s=1,v=1,i=8;AP8A\033\\"
                  "\033_Ga=p,i=7,z=1;\033\\"
                  "\033_Ga=p,i=8,z=2;\033\\"
                  "\033_Ga=t,f=24,s=2,v=1,i=9;/wAAAP8A\033\\"
                  "\033_Ga=p,i=9,x=-1,y=32,z=3;\033\\", stdout);
    }
    if (kitty_limits) {
        /* One incomplete upload more than the store holds evicts exactly
           one, and an upload a pixel wider than the bound is rejected before
           it takes a slot. Both bounds are the server's own: sized for the
           old 8-image, 512-wide store, nothing was evicted and the
           "oversized" upload took a slot, refused only for its short
           payload. */
        int image_id;
        for (image_id = 1; image_id <= BLIT_GRAPHICS_MAX_IMAGES + 1; ++image_id)
            printf("\033_Ga=t,f=24,s=1,v=1,i=%d,m=1;/w\033\\", image_id);
        printf("\033_Ga=t,f=24,s=%d,v=1,i=%d;AAAA\033\\",
               BLIT_GRAPHICS_MAX_WIDTH + 1, BLIT_GRAPHICS_MAX_IMAGES + 2);
    }
    if (kitty_query)
        fputs("\033_Ga=q,i=31,f=24,s=1,v=1;/wAA\033\\", stdout);
    if (sixel)
        fputs("\033Pq#1;2;100;0;0~#2;2;0;100;0~\033\\", stdout);
    fputs("READY", stdout);
    if (wide)
        /* U+4E2D, two cells wide (Unifont); U+2500 is one cell. */
        fputs("\344\270\255", stdout);
    fputs("\r\n", stdout);
    if (kitty && !stack)
        /* The picture on the row below READY, one cell 4 pixels into it,
           the cursor left where it is (C=1): ppm-assert --kitty looks for
           its red at (4,20) under the fixture's 8x16 Terminus, clear of
           READY's glyphs and of the pane's first pixel. Placed without c
           and r it would be its own size, one pixel. */
        /* DECTCEM off first: the cursor waits in that cell, over it. */
        fputs("\033[?25l\033_Ga=p,i=7,X=4,Y=4,c=1,r=1,C=1;\033\\", stdout);
    fflush(stdout);
    if (kitty_query) {
        unsigned char response[256];
        int response_length = 0;
        while (read(STDIN_FILENO, &byte, 1) == 1) {
            if (response_length + 1 < (int)sizeof(response))
                response[response_length++] = byte;
            response[response_length] = '\0';
            if (strstr((const char *)response, ";OK\033\\") != NULL) {
                fputs("\033]0;KITTY_QUERY_RESPONSE_PASS\007", stdout);
                fflush(stdout);
                return 0;
            }
        }
        return 1;
    }
    if (soak) {
        int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
        int tick;
        if (flags >= 0)
            fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
        for (tick = 0; tick < 600; ++tick) {
            fd_set readable;
            struct timeval timeout;
            unsigned char input[64];
            ssize_t received;

            FD_ZERO(&readable);
            FD_SET(STDIN_FILENO, &readable);
            timeout.tv_sec = 0;
            timeout.tv_usec = 0;
            if (select(STDIN_FILENO + 1, &readable, NULL, NULL,
                       &timeout) > 0) {
                received = read(STDIN_FILENO, input, sizeof(input));
                if (received > 0) {
                    ssize_t offset;
                    for (offset = 0; offset < received; ++offset)
                        printf("BYTE %02X\\r\\n", (unsigned int)input[offset]);
                }
            }
            printf("SOAK %04d UTF8-€-界\\r\\n", tick);
            fflush(stdout);
            usleep(16000);
        }
        if (flags >= 0)
            fcntl(STDIN_FILENO, F_SETFL, flags);
        return 0;
    }
    while (read(STDIN_FILENO, &byte, 1) == 1) {
        printf("BYTE %02X\r\n", (unsigned int)byte);
        fflush(stdout);
    }
    if (tcgetattr(STDIN_FILENO, &saved) == 0)
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    return 0;
}
