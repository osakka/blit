/* A game, as X sees one (xwayland_gate's x_games_part): one window, driven by
   lines on standard input, saying what X tells it on standard output.
     hide | show            the cursor, through XFixes
     warp X Y               the pointer, as XWarpPointer does
     blank | arrow          the cursor its window has: an empty one, or an
                            arrow (how SDL hides and shows it)
     full | unfull          _NET_WM_STATE_FULLSCREEN, asked of the window manager
     state                  its WM_STATE and _NET_WM_STATE
     pid                    its process
   After each: where X has the pointer in its window. */
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static xcb_connection_t *conn;
static xcb_screen_t *screen;
static xcb_window_t window;

static xcb_atom_t atom(const char *name)
{
    xcb_intern_atom_reply_t *reply =
        xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t value = reply ? reply->atom : XCB_ATOM_NONE;
    free(reply);
    return value;
}

static void ask_fullscreen(int on)
{
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = window;
    ev.type = atom("_NET_WM_STATE");
    ev.data.data32[0] = on ? 1 : 0;   /* add, remove: never toggle */
    ev.data.data32[1] = atom("_NET_WM_STATE_FULLSCREEN");
    ev.data.data32[3] = 1;            /* from an application */
    xcb_send_event(conn, 0, screen->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&ev);
}

static void say_state(void)
{
    xcb_get_property_reply_t *reply =
        xcb_get_property_reply(conn, xcb_get_property(conn, 0, window, atom("WM_STATE"), XCB_ATOM_ANY, 0, 2), NULL);
    printf("GAME state %u", reply && xcb_get_property_value_length(reply) >= 4 ?
           *(const uint32_t *)xcb_get_property_value(reply) : 0u);
    free(reply);
    reply = xcb_get_property_reply(conn, xcb_get_property(conn, 0, window, atom("_NET_WM_STATE"), XCB_ATOM_ATOM, 0, 16),
                                   NULL);
    if (reply) {
        const xcb_atom_t *list = xcb_get_property_value(reply);
        int i, n = xcb_get_property_value_length(reply) / 4;
        for (i = 0; i < n; ++i) {
            xcb_get_atom_name_reply_t *name = xcb_get_atom_name_reply(conn, xcb_get_atom_name(conn, list[i]), NULL);
            if (name) printf(" %.*s", xcb_get_atom_name_name_length(name), xcb_get_atom_name_name(name));
            free(name);
        }
    }
    printf("\n");
    free(reply);
}

static void set_cursor(int shown)
{
    xcb_cursor_t cursor = xcb_generate_id(conn);
    uint32_t value = cursor;
    if (shown) {
        xcb_font_t font = xcb_generate_id(conn);
        xcb_open_font(conn, font, 6, "cursor");
        xcb_create_glyph_cursor(conn, cursor, font, font, 68, 69, 0, 0, 0, 65535, 65535, 65535);   /* left_ptr */
        xcb_close_font(conn, font);
    } else {
        xcb_pixmap_t empty = xcb_generate_id(conn);
        xcb_gcontext_t gc = xcb_generate_id(conn);
        xcb_rectangle_t all = { 0, 0, 1, 1 };
        uint32_t zero = 0;
        xcb_create_pixmap(conn, 1, empty, window, 1, 1);
        xcb_create_gc(conn, gc, empty, XCB_GC_FOREGROUND, &zero);
        xcb_poly_fill_rectangle(conn, empty, gc, 1, &all);
        xcb_create_cursor(conn, cursor, empty, empty, 0, 0, 0, 0, 0, 0, 0, 0);
        xcb_free_gc(conn, gc);
        xcb_free_pixmap(conn, empty);
    }
    xcb_change_window_attributes(conn, window, XCB_CW_CURSOR, &value);
    xcb_free_cursor(conn, cursor);
}

static void command(const char *line)
{
    xcb_query_pointer_reply_t *at;
    int x, y;
    if (sscanf(line, "warp %d %d", &x, &y) == 2)
        xcb_warp_pointer(conn, XCB_NONE, window, 0, 0, 0, 0, (int16_t)x, (int16_t)y);
    else if (strcmp(line, "hide") == 0) xcb_xfixes_hide_cursor(conn, window);
    else if (strcmp(line, "show") == 0) xcb_xfixes_show_cursor(conn, window);
    else if (strcmp(line, "blank") == 0) set_cursor(0);
    else if (strcmp(line, "arrow") == 0) set_cursor(1);
    else if (strcmp(line, "full") == 0) ask_fullscreen(1);
    else if (strcmp(line, "unfull") == 0) ask_fullscreen(0);
    else if (strcmp(line, "state") == 0) say_state();
    else if (strcmp(line, "pid") == 0) printf("GAME pid %d\n", (int)getpid());
    at = xcb_query_pointer_reply(conn, xcb_query_pointer(conn, window), NULL);
    printf("GAME did %s at %d,%d\n", line, at ? at->win_x : -1, at ? at->win_y : -1);
    free(at);
}

int main(void)
{
    static const char wm_class[] = "steam_app_1234\0steam_app_1234";
    uint32_t values[2];
    xcb_gcontext_t gc;
    struct pollfd fds[2];
    char buffer[4096];
    size_t held = 0;
    conn = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(conn)) return 1;
    screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
    window = xcb_generate_id(conn);
    values[0] = screen->black_pixel;
    values[1] = XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_EXPOSURE;
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 800, 600, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                      values);
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                        sizeof(wm_class), wm_class);
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 4, "game");
    free(xcb_xfixes_query_version_reply(conn, xcb_xfixes_query_version(conn, 5, 0), NULL));
    gc = xcb_generate_id(conn);
    values[0] = 0x884422;
    xcb_create_gc(conn, gc, window, XCB_GC_FOREGROUND, values);
    xcb_map_window(conn, window);
    xcb_flush(conn);
    setvbuf(stdout, NULL, _IOLBF, 0);
    fds[0].fd = STDIN_FILENO;
    fds[1].fd = xcb_get_file_descriptor(conn);
    fds[0].events = fds[1].events = POLLIN;
    for (;;) {
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(conn)) != NULL) {
            if ((ev->response_type & 0x7f) == XCB_EXPOSE) {
                xcb_rectangle_t all = {0, 0, 4000, 4000};
                xcb_poly_fill_rectangle(conn, window, gc, 1, &all);
            } else if ((ev->response_type & 0x7f) == XCB_MOTION_NOTIFY) {
                const xcb_motion_notify_event_t *m = (const xcb_motion_notify_event_t *)ev;
                printf("GAME motion %d,%d\n", m->event_x, m->event_y);
            }
            free(ev);
        }
        xcb_flush(conn);
        if (xcb_connection_has_error(conn)) return 0;
        poll(fds, 2, -1);
        if (fds[0].revents) {
            char *line, *end;
            ssize_t got = read(STDIN_FILENO, buffer + held, sizeof(buffer) - 1 - held);
            if (got <= 0) return 0;
            held += (size_t)got;
            buffer[held] = '\0';
            for (line = buffer; (end = strchr(line, '\n')) != NULL; line = end + 1) {
                *end = '\0';
                command(line);
            }
            held = strlen(line);
            memmove(buffer, line, held + 1);
        }
    }
}
