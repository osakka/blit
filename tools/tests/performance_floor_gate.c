/* Terminal throughput (#223): the server's own parser fed fixed workloads,
   timed in processor time. Prints one line per workload, `<name> <MB/s>`;
   tools/tests/performance_floor_gate.rb holds the floors. */
#define main blit_performance_server_entry
#include "../../src/blit_server.c"
#undef main
#include <time.h>

static double cpu_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

/* Best of three: a busy host only ever makes a run slower. */
static void measure(BlitRuntime *runtime, BlitSession *session, BlitSurface *surface,
                    const char *name, const char *unit)
{
    size_t unit_length = strlen(unit), length = 0, capacity = 1U << 18;
    unsigned char *data = (unsigned char *)malloc(capacity);
    double best = 0.0;
    int round;
    if (data == NULL) exit(2);
    while (length + unit_length < capacity) {
        memcpy(data + length, unit, unit_length);
        length += unit_length;
    }
    for (round = 0; round < 3; ++round) {
        double started = cpu_seconds(), elapsed;
        double bytes = 0.0;
        do {
            size_t offset;
            for (offset = 0; offset < length; offset += 16384U) {
                size_t part = length - offset < 16384U ? length - offset : 16384U;
                terminal_consume_output(runtime, session, surface, data + offset, part);
            }
            bytes += (double)length;
            elapsed = cpu_seconds() - started;
        } while (elapsed < 0.3);
        if (bytes / elapsed / 1e6 > best) best = bytes / elapsed / 1e6;
    }
    printf("%s %.2f\n", name, best);
    free(data);
}

int main(void)
{
    static const char line[] = "The quick brown fox jumps over the lazy dog 0123456789\r\n";
    BlitRuntime *runtime = (BlitRuntime *)calloc(1, sizeof(*runtime));
    BlitSession *session = (BlitSession *)calloc(1, sizeof(*session));
    BlitSurface *surface = (BlitSurface *)calloc(1, sizeof(*surface));
    char page[65 * sizeof(line) + 8];
    size_t length;
    int row;

    if (runtime == NULL || session == NULL || surface == NULL) return 2;
    surface_grid_init(surface);
    session->pty_fd = -1;
    session->terminal_autowrap = 1;
    surface->used = 1;
    surface->width = 232;
    surface->height = 65;
    surface->scroll_bottom = 64;
    surface->right_margin = 231;
    length = (size_t)sprintf(page, "\033[H");
    for (row = 0; row < 64; ++row)
        length += (size_t)sprintf(page + length, "%s", line);
    measure(runtime, session, surface, "page", page);
    measure(runtime, session, surface, "scroll", line);
    measure(runtime, session, surface, "sgr",
            "\033[H\033[38;2;10;200;30;48;2;1;2;3mword\033[0m \033[1;31mred\033[m");
    measure(runtime, session, surface, "utf8",
            "\033[H\xe2\x94\x80\xe2\x94\x82 caf\xc3\xa9 \xe6\xbc\xa2\xe5\xad\x97 \xe2\x96\x88");
    printf("surface_bytes %zu\n", sizeof(BlitSurface));
    return 0;
}
