#define _GNU_SOURCE 1
#include <linux/input.h>
#include <dirent.h>
#include "blit_kms.h"
#include "blit_own_time.h"       /* ADR 0250: time without waiting for a processor */
#include "blit_pointer_shake.h"
#include "blit_pointer_busy.h"     /* ADR 0235: the busy pointer's settings */   /* ADR 0234: shake to find the pointer */
#include "blit_vt.h"
#include "blit_font.h"
#include "blit_font_registry.h"
#include "blit_raster.h"
#include "blit_graphics.h"
#include "blit_crash.h"
#include "blit_graphics_scene.h"
#include "blit_input_pointer.h"
#include "blit_unicode_width.h"
#include "blit_emoji_sequences.h"
#include "blit_input_identity.h"
#include "blit_touchpad.h"
#include "blit_audio_control.h"
#include "blit_cell_geometry.h"
#include "blit_sha256.h"
#include "blit_glyph_sets.h"     /* ADR 0243 step 3: glyph sets by set and name */
#include "blit_glyph_store.h"    /* ADR 0245: installed glyph sets, the ledger */
#include "blit_damage.h"
#include "blit_ink.h"
#include "blit_token.h"

#include <arpa/inet.h>
#include <sys/mman.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <grp.h>
#include <pwd.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
/* After sys/ioctl.h, which defines the _IOWR the ALSA control ioctls are
   built from. A kernel UAPI header, not libasound: issue #68 speaks to the
   control device the same way this codebase already speaks to evdev and DRM,
   with no new dependency. */
#include <sound/asound.h>
#include <sys/inotify.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <sys/random.h>
#include <stddef.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <pty.h>
/* ADR 0056: DEFLATE for PNG (f=100) and Kitty o=z payloads. */
#include <xf86drmMode.h>
#include <zlib.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>

extern char **environ;

#ifndef BLIT_HIBR_VERSION
#define BLIT_HIBR_VERSION "unknown"
#endif
#ifndef BLIT_HIBR_ABI
#define BLIT_HIBR_ABI 0
#endif

#include "blit_state.h"

static unsigned long long blit_graphics_generation;

static unsigned long long next_graphics_generation(void)
{
    ++blit_graphics_generation;
    if (blit_graphics_generation == 0)
        ++blit_graphics_generation;
    return blit_graphics_generation;
}

/* A scale is public API state in tenths, not a binary floating-point value.
   Physical cell dimensions still have to be whole pixels, so every consumer
   uses this one nearest-pixel rule. */
static int scale_dimension(int base, int scale_tenths)
{
    if (base < 1)
        base = 1;
    if (scale_tenths < BLIT_FONT_SCALE_MIN_TENTHS)
        scale_tenths = BLIT_FONT_SCALE_MIN_TENTHS;
    return (base * scale_tenths + 5) / 10;
}

static double font_scale_value(const BlitRuntime *runtime)
{
    if (runtime->font_size_px > 0)
        return (double)runtime->font_size_px / blit_font_height(&runtime->font);
    return (double)runtime->font_scale_tenths / 10.0;
}

static int font_cell_dimension(const BlitFont *font, int horizontal,
                               int scale_tenths, int size_px)
{
    int height = blit_font_height(font);
    int value = horizontal ? blit_font_width(font) : height;
    if (size_px > 0) {
        int resolved = (value * size_px + height / 2) / height;
        return resolved > 0 ? resolved : 1;
    }
    return scale_dimension(value, scale_tenths);
}

/* Past JSON's white space. */
static const char *json_space(const char *cursor)
{
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') ++cursor;
    return cursor;
}

static int parse_font_scale_text(const char *text)
{
    char *end;
    double value;
    double scaled;
    int tenths;

    if (text == NULL || text[0] == '\0')
        return 0;
    value = strtod(text, &end);
    if (end == text || !(value >= 1.0 && value <= 3.0))
        return 0;
    end = (char *)json_space(end);
    if (*end != '\0')
        return 0;
    scaled = value * 10.0;
    tenths = (int)(scaled + 0.5);
    if (tenths < BLIT_FONT_SCALE_MIN_TENTHS ||
        tenths > BLIT_FONT_SCALE_MAX_TENTHS ||
        scaled < (double)tenths - 0.000001 ||
        scaled > (double)tenths + 0.000001)
        return 0;
    return tenths;
}

static int runtime_terminal_cell_width(const BlitRuntime *runtime)
{
    return font_cell_dimension(&runtime->font, 1, runtime->font_scale_tenths,
                               runtime->font_size_px);
}

static int runtime_terminal_cell_height(const BlitRuntime *runtime)
{
    return font_cell_dimension(&runtime->font, 0, runtime->font_scale_tenths,
                               runtime->font_size_px);
}

/* ADR 0076. Quantize a display once, then reuse the result everywhere a
 * terminal grid meets pixels. In particular, pane origins and hit testing
 * must include the same centred remainder as the renderer. */
static void runtime_display_cell_geometry(const BlitRuntime *runtime,
                                          const BlitDisplay *display,
                                          BlitCellGeometry *geometry)
{
    blit_cell_geometry_compute(
        display->bounds.w, display->bounds.h,
        runtime_terminal_cell_width(runtime),
        runtime_terminal_cell_height(runtime), geometry);
}

static void input_device_apply_repeat(BlitRuntime *runtime,
                                      BlitInputDevice *device);
static void evdev_refresh_modifiers(BlitInputDevice *device);
/* blit_keyboard_xkb.h (ADR 0231). */
static void input_device_xkb_rebuild(BlitInputDevice *device);
static void input_device_xkb_locks(BlitInputDevice *device, int caps, int num);
static void input_device_xkb_serialize(BlitInputDevice *device, unsigned int out[4]);

/* ADR 0067. Declared here because a device acquires its stored settings in
   the scan that discovers it, which is well above the settings module. */
static void settings_apply_input_device(BlitRuntime *runtime,
                                        BlitInputDevice *device);
static void settings_apply_audio_device(BlitRuntime *runtime,
                                        BlitAudioDevice *audio);
static void settings_mark_dirty(BlitRuntime *runtime);
/* The keyboards in the settings document (ADR 0231 step 2). */
static void settings_apply_keyboards(BlitRuntime *runtime, int news);
static void frame_keyboards_changed(BlitRuntime *runtime);
static size_t keyboards_settings_json(char *out, size_t capacity);

static int display_index_for_output(const BlitRuntime *runtime,
                                    int output_index);
static int output_index_for_display_index(const BlitRuntime *runtime,
                                          int display_index);

static volatile sig_atomic_t blit_running = 1;
static volatile sig_atomic_t blit_restart_requested = 0;
/* An update install is restarted by the privileged helper's `systemctl
   restart`, not by this process. Re-exec'ing here raced that restart: systemd
   sends its one SIGTERM to the main pid, the process execs instead of
   exiting, and the unit waits out TimeoutStopSec and then SIGKILLs the whole
   cgroup -- taking an attached Hibr desktop with it, 90 seconds after the
   deployment reported success (issue #63). */
static volatile sig_atomic_t blit_update_exit_requested = 0;
#ifndef BLIT_BUILD_VERSION
#define BLIT_BUILD_VERSION "development"
#endif
static char blit_version[64] = BLIT_BUILD_VERSION;

static void render_outputs(BlitRuntime *runtime, const BlitFramePlan *plan,
                           uint32_t output_mask, int hold_scene);
/* ADR 0203: the performance panel (blit_hud.h) and its frame-socket half. */
static int settings_hud_valid(const char *document);
static void settings_apply_hud(BlitRuntime *runtime);
static size_t hud_settings_json(const BlitRuntime *runtime, char *out, size_t capacity);
static void hud_json(const BlitRuntime *runtime, char *body, size_t capacity);
static void hud_tick(BlitRuntime *runtime, uint64_t now);
static void hud_reconcile(BlitRuntime *runtime);
static void recent_note_present(BlitRuntime *runtime, int output,
                                const BlitKmsDisplayInfo *info);
static void recent_tick(BlitRuntime *runtime, uint64_t now);
static void recent_json(const BlitRuntime *runtime, int output, char *out, size_t capacity);
static void frame_hud_notify(BlitRuntime *runtime);
static void frame_display_rate_notify(BlitRuntime *runtime);
/* ADR 0228: physical input to blit-compositor's input sockets (blit_frames_input.h). */
static int frame_input_routes;
static void frame_input_key(BlitRuntime *runtime, BlitInputDevice *keyboard,
                            unsigned short physical, unsigned int code, int pressed);
static void frame_input_button(BlitRuntime *runtime, int button, int pressed);
static void frame_input_scroll(BlitRuntime *runtime, int horizontal, int direction);
static void frame_input_pointer(BlitRuntime *runtime);
static void frame_input_relative(BlitRuntime *runtime, int dx, int dy);
static int frame_input_confined(BlitRuntime *runtime, BlitRect *box);
static void frame_input_reconcile(BlitRuntime *runtime);
static size_t frame_input_json(BlitRuntime *runtime, const BlitSession *session,
                               char *out, size_t capacity);
/* ADR 0205: restart after an update, at a safe moment. */
static void update_json(const BlitRuntime *runtime, char *out, size_t capacity);
static const char *pane_surface_id(const BlitRuntime *runtime,
                                   const BlitPane *pane);
static void discover_panes(BlitRuntime *runtime);
static void display_layout_resolve(const BlitRuntime *runtime, const char *document,
                                   const BlitDisplay *display, int *columns, int *rows);
static BlitPane *find_pane_id(BlitRuntime *runtime, const char *pane_id);

/* Authentication and native association are separate gates. Reuse this
   exact predicate for launch eligibility and API role projection. */
static int native_login_ready(const BlitSession *session, uint64_t now)
{
    return session != NULL && session->used && !session->child_exited &&
        session->login_manager && session->login_identity_state == 2 &&
        strcmp(session->login_identity_kind, "desktop") == 0 &&
        session->login_desktop_state == 1 &&
        session->login_desktop_observed_us <= now &&
        now - session->login_desktop_observed_us <= BLIT_NATIVE_OBSERVATION_TTL_US;
}

static BlitSession *hibr_desktop_owner(BlitRuntime *runtime,
                                       const char *session_name);

static int display_index_for_id(const BlitRuntime *runtime, const char *id);
static void focus_session(BlitRuntime *runtime, BlitSession *target);
static void disable_input_routes_for_target(BlitRuntime *runtime,
                                            const char *target_id);
static uint64_t monotonic_us(void);
static void diagnostic_trace(BlitRuntime *runtime, const char *kind,
                             const char *detail);
static void diagnostic_log(BlitRuntime *runtime, const char *level,
                            const char *code, const char *detail);
static void diagnostics_json(const BlitRuntime *runtime, char *body,
                             size_t capacity);
static void terminal_sessions_json(BlitRuntime *runtime, char *body,
                                   size_t capacity);
static void observation_json(BlitRuntime *runtime, char *body,
                             size_t capacity);
static void remove_http_client(BlitRuntime *runtime, int index);
static void update_unlink_staged(BlitHttpClient *client);
static void terminal_clear_cell(BlitSurface *surface, int x, int y);
static void terminal_clear_wide_overlap(BlitSurface *surface, int x, int y);
static void mark_surface_full_damage(BlitSurface *surface);
static void terminal_clear_active_screen(BlitSurface *surface);
static BlitSurface *find_surface_id(BlitRuntime *runtime,
                                    unsigned long long surface_id);
static BlitSession *find_session_id(BlitRuntime *runtime,
                                    unsigned long long session_id);
static const BlitGlyphView *session_glyph_view(BlitSession *session);
static int font_registry_selectable(int number);
static void font_registry_selectable_list(char *out, size_t capacity);
static void destroy_session(BlitRuntime *runtime, BlitSession *session);
static int output_animated(const BlitRuntime *runtime, int output_index);
static int output_animation_hz(const BlitRuntime *runtime, int output_index,
                               uint64_t *period_us);
static void cancel_auxiliary_worker(BlitRuntime *runtime);
static uint32_t hibr_frame_barrier_held(const BlitRuntime *runtime,
                                        uint64_t now);
static void arm_hibr_frame_barrier(BlitRuntime *runtime,
                                   const BlitSession *session,
                                   uint64_t now);
static BlitSession *hibr_render_source(BlitRuntime *runtime,
                                       BlitSession *session);
static BlitGraphicsImage *graphics_image_find(BlitSession *session,
                                              unsigned int id);
static void graphics_image_release(BlitGraphicsImage *image);
static void graphics_image_free(BlitSession *session, BlitGraphicsImage *image,
                                const char *reason);
static void frame_note_deleted(BlitSession *session, const BlitGraphicsImage *image);
static void frame_dmabuf_free(BlitGraphicsImage *image);
static void frame_dmabuf_drop_all(BlitRuntime *runtime);
static void frame_dmabuf_presented(BlitRuntime *runtime);
static int surface_targets_output(BlitRuntime *runtime,
                                  BlitSurface *surface, int output_index);
static void pixel_frame_reset(BlitRuntime *runtime, BlitStream *stream,
                              int release_image);
static void update_status_json(const BlitRuntime *runtime, char *body,
                               size_t capacity);
static int resize_session_surface(BlitSession *session, BlitSurface *surface,
                                  int width, int height);
static int bearer_token_valid(const BlitRuntime *runtime, const char *request);
static int bearer_token_is(const char *request, const char *token);
static int update_authorized(const BlitRuntime *runtime, const char *request);
static void cancel_update_upload(BlitRuntime *runtime, int fd,
                                 const char *request);
static void reset_update_state(BlitRuntime *runtime, int fd,
                               const char *request);
static int terminate_session_process(pid_t process_id);
static void remove_session_streams(BlitRuntime *runtime,
                                   const char *session_id);
static void send_mouse_report(BlitRuntime *runtime,
                              float pixel_x, float pixel_y, int button,
                              int release);
static void update_evdev_pointer(BlitRuntime *runtime);
static const char *json_rejected_property(const char *object,
                                          const char *const *writable,
                                          size_t writable_count);
static void broadcast_input_device_changed(BlitRuntime *runtime,
                                           const BlitInputDevice *device,
                                           const char *change);
static void retire_absent_input_devices(BlitRuntime *runtime, int announce);
static void broadcast_audio_device_changed(BlitRuntime *runtime,
                                           const BlitAudioDevice *audio,
                                           const char *change);
static void update_pointer_position(BlitRuntime *runtime,
                                    const char *device_id);
static void update_pointer_position_by(BlitRuntime *runtime, const char *device_id,
                                       int by_hand);
static void broadcast_evdev_pointer(BlitRuntime *runtime, const char *kind,
                                    int button, int pressed, int delta,
                                    const char *device_id);
static int run_capture_command(const char *const argv[], char *output,
                               size_t capacity);
static int session_surface_is_owner_authored(const BlitSession *session);
static int send_evdev_key(BlitRuntime *runtime, unsigned short code, int value);
static void evdev_sync_modifiers(BlitRuntime *runtime);
static void dispatch_evdev_key_event(BlitRuntime *runtime,
                                     const struct input_event *event,
                                     const char *device_id);
static void dispatch_pointer_button(BlitRuntime *runtime, int button,
                                    int pressed, const char *device_id);
static void dispatch_pointer_button_raw(BlitRuntime *runtime, int button,
                                        int pressed, const char *device_id);
static void dispatch_pointer_button_from_device(BlitRuntime *runtime,
                                                BlitInputDevice *device,
                                                int button, int pressed,
                                                const char *device_id);
static void flush_middle_button_pending(BlitRuntime *runtime,
                                        BlitInputDevice *device);
static void service_middle_button_deadlines(BlitRuntime *runtime,
                                            uint64_t now);
static int middle_button_wait_ms(const BlitRuntime *runtime, uint64_t now);
static size_t shutdown_key_json(const BlitRuntime *runtime, char *body,
                                size_t capacity);

static void effect_json(BlitRuntime *runtime, char *body, size_t capacity);

static void overlay_json(const BlitOverlay *overlay, char *body,
                         size_t capacity)
{
    snprintf(body, capacity,
             "{\"id\":\"overlay-%llu\",\"revision\":%llu,"
             "\"display_id\":\"%s\",\"bounds\":{\"x\":%d,"
             "\"y\":%d,\"width\":%d,\"height\":%d},"
             "\"color\":\"#%06x\",\"opacity\":%d}",
             overlay->id, overlay->revision, overlay->display_id,
             overlay->x, overlay->y, overlay->width, overlay->height,
             (unsigned int)(overlay->color & 0xffffffU), overlay->opacity);
}

static void overlays_json(const BlitRuntime *runtime, char *body,
                          size_t capacity)
{
    size_t used = 0;
    int i;

    used += (size_t)snprintf(body + used, capacity - used,
                             "{\"revision\":1,\"backend\":\"%s\","
                             "\"overlays\":[",
                             runtime->kms != NULL ? "drm-kms" : "unavailable");
    for (i = 0; i < BLIT_MAX_OVERLAYS; ++i) {
        char item[768];
        if (!runtime->overlays[i].used) continue;
        overlay_json(&runtime->overlays[i], item, sizeof(item));
        used += (size_t)snprintf(body + used, capacity - used, "%s%s",
                                 used > 0 && body[used - 1] != '[' ? "," : "",
                                 item);
    }
    snprintf(body + used, capacity - used, "]}");
}

static int refresh_period_ms(double refresh_hz)
{
    int period;

    if (refresh_hz < 1.0)
        refresh_hz = 60.0;
    /* Floor the period so rounding can never turn a requested refresh into
       an intentionally slower scheduler.  The physical output still limits
       visible presentation to its selected mode and vblank. */
    period = (int)(1000.0 / refresh_hz);
    if (period < 1)
        period = 1;
    return period;
}

/* Issue #69. The one place a display's rectangle is written: the mode the
   connector drives, at its place in the arrangement. Native KMS has no
   rotation (ADR 0184), so the logical rectangle is the mode, divided by
   the display's zoom when it has one (ADR 0204). */
static void set_display_geometry(BlitDisplay *display, int x, int y,
                                 int width, int height)
{
    int zoom = display->zoom > 100 ? display->zoom : 100;
    display->physical_width = width;
    display->physical_height = height;
    display->bounds.x = x;
    display->bounds.y = y;
    display->bounds.w = width * 100 / zoom;
    display->bounds.h = height * 100 / zoom;
}

static int display_index_for_output(const BlitRuntime *runtime,
                                    int output_index)
{
    int i;
    if (output_index < 0 || output_index >= runtime->output_count)
        return -1;
    for (i = 0; i < runtime->display_count; ++i)
        if (runtime->displays[i].id == runtime->outputs[output_index].display_id)
            return i;
    return output_index < runtime->display_count ? output_index : -1;
}

static int output_index_for_display_index(const BlitRuntime *runtime,
                                          int display_index)
{
    int output_index;

    if (display_index < 0 || display_index >= runtime->display_count)
        return -1;
    for (output_index = 0; output_index < runtime->output_count;
         ++output_index)
        if (runtime->outputs[output_index].display_id ==
            runtime->displays[display_index].id)
            return output_index;
    return -1;
}

#include "blit_schedule.h"

/* The loop's one wake-up (ADR 0247): a byte in a pipe select() reads. A
   signal handler or a worker thread that finished something calls loop_wake;
   the loop then finds what it was by looking, as every pass does. A full pipe
   means a wake is already on its way. */
static int loop_wake_pipe[2] = {-1, -1};

static int loop_wake_open(void)
{
    return pipe2(loop_wake_pipe, O_CLOEXEC | O_NONBLOCK) == 0;
}

static void loop_wake(void)
{
    int saved = errno;
    ssize_t written = write(loop_wake_pipe[1], "", 1);
    (void)written;
    errno = saved;
}

static void loop_wake_drain(void)
{
    char drained[64];
    while (read(loop_wake_pipe[0], drained, sizeof(drained)) > 0) {}
}

static void stop_server(int signal_number)
{
    (void)signal_number;
    blit_running = 0;
    loop_wake();
}

static void child_ended(int signal_number)
{
    (void)signal_number;
    loop_wake();
}

static int restart_server_process(const BlitRuntime *runtime)
{
    char port_text[16];
    char executable[PATH_MAX];
    ssize_t length;

    if (runtime == NULL)
        return -1;
    snprintf(port_text, sizeof(port_text), "%d", runtime->listen_port);
    /* The API restart contract applies equally to a package binary and to a
       TCC-built fixture. Re-exec the exact running image first; otherwise a
       development binary silently attempts to jump into a possibly absent
       or unrelated installed release. */
    length = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (length > 0 && length < (ssize_t)sizeof(executable)) {
        executable[length] = '\0';
        /* Replaced on disk (an update, ADR 0205): the same path now holds
           the new binary, which is the one to run. */
        if (length > 10 && strcmp(executable + length - 10, " (deleted)") == 0)
            executable[length - 10] = '\0';
        execl(executable, "blit-server", port_text, (char *)NULL);
    }
    /* Package updates normally reach this path only if procfs is unavailable.
       Keep the stable package location as the explicit deployment fallback. */
    execl("/usr/lib/blit/bin/blit-server", "blit-server",
          port_text, (char *)NULL);
    return -1;
}

static int send_all(int fd, const void *data, size_t length)
{
    const char *bytes = (const char *)data;
    size_t sent = 0;

    while (sent < length) {
        ssize_t result = send(fd, bytes + sent, length - sent,
                             MSG_DONTWAIT | MSG_NOSIGNAL);

        if (result < 0 && (errno == EINTR || errno == EAGAIN ||
                           errno == EWOULDBLOCK)) {
            if (errno == EINTR)
                continue;
            /* A slow receiver must not hold the single gateway loop.  The
               caller treats this as a failed connection and removes the
               stream or closes the HTTP response socket. */
            return 0;
        }
        if (result <= 0)
            return 0;
        sent += (size_t)result;
    }
    return 1;
}

static int send_bytes_blocking(int fd, const void *data, size_t length)
{
    int flags = fcntl(fd, F_GETFL, 0);
    const unsigned char *bytes = (const unsigned char *)data;
    size_t sent = 0;

    if (flags >= 0)
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    while (sent < length) {
        ssize_t result = send(fd, bytes + sent, length - sent,
                              MSG_NOSIGNAL);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0) {
            if (flags >= 0)
                fcntl(fd, F_SETFL, flags);
            return 0;
        }
        sent += (size_t)result;
    }
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags);
    return 1;
}

/* Security review SR-23: set while an answer is sent before its request
   was authorized (send_problem_unauthenticated), which then does not say
   which Blit answered. */
static int http_withhold_version;

/* A response with its own Cache-Control and extra header lines (each ending
   in CRLF, or none): the catalogue's ETag (ADR 0212). */
static void send_http_with(int fd, int status, const char *reason,
                           const char *content_type, const char *cache_control,
                           const char *extra_headers, const char *body)
{
    char header[768];
    char version_line[96];
    size_t body_length = strlen(body);
    int header_length;

    version_line[0] = '\0';
    if (!http_withhold_version)
        snprintf(version_line, sizeof(version_line),
                 "X-Blit-Version: %s\r\n", blit_version);
    header_length = snprintf(
        header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "%s"
        "Content-Length: %lu\r\n"
        "Connection: close\r\n"
        "%s"
        "Cache-Control: %s\r\n\r\n",
        status, reason, content_type, version_line,
        (unsigned long)body_length, extra_headers, cache_control);

    if (header_length > 0 && (size_t)header_length < sizeof(header)) {
        /* Finite HTTP responses can be much larger than the socket send
           buffer (a full Hibr cell snapshot is several megabytes).  The
           gateway socket is nonblocking for request multiplexing, so the
           ordinary send_all path may stop at EAGAIN and leave a truncated
           Content-Length response.  Complete the bounded response before
           closing the connection, as the screenshot path already does. */
        send_bytes_blocking(fd, header, (size_t)header_length);
        send_bytes_blocking(fd, body, body_length);
    }
}

static void send_http(int fd, int status, const char *reason,
                      const char *content_type, const char *body)
{
    send_http_with(fd, status, reason, content_type, "no-store", "", body);
}

static int queue_http_bytes_extra(BlitHttpClient *client, int status,
                                  const char *reason,
                                  const char *content_type,
                                  const char *extra_headers,
                                  unsigned char *body, size_t length)
{
    int header_length;

    if (client == NULL || body == NULL || length == 0)
        return 0;
    if (client->response_body != NULL)
        return 0;
    header_length = snprintf(
        client->response_header, sizeof(client->response_header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "X-Blit-Version: %s\r\n"
        "%s"
        "Content-Length: %lu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n\r\n",
        status, reason, content_type, blit_version,
        extra_headers != NULL ? extra_headers : "", (unsigned long)length);
    if (header_length <= 0 ||
        (size_t)header_length >= sizeof(client->response_header))
        return 0;
    client->response_header_length = (size_t)header_length;
    client->response_header_offset = 0;
    client->response_body = body;
    client->response_body_length = length;
    client->response_body_offset = 0;
    return 1;
}

/* ADR-pending (#29): a framebuffer capture is only evidence about the
   renderer if the state it corresponds to can be named. Sample every live
   surface's revision at the instant the pixels are read, so a client can
   discard a comparison whose state moved underneath it instead of
   reporting the skew as a rendering defect. */
static void capture_identity_headers(const BlitRuntime *runtime,
                                     char *out, size_t capacity)
{
    size_t used = 0;
    int i;
    int first = 1;
    if (out == NULL || capacity == 0) return;
    out[0] = '\0';
    used += (size_t)snprintf(out + used, capacity - used,
                             "X-Blit-Capture-Frame: %llu\r\n"
                             "X-Blit-Capture-Revisions: ",
                             runtime->diagnostic_frames);
    for (i = 0; i < BLIT_MAX_SESSIONS && used + 64 < capacity; ++i) {
        const BlitSurface *surface = runtime->surfaces[i];
        if (surface == NULL || !surface->used) continue;
        /* The presented revision, not the current one: for a surface whose
           frame is being held these differ, and reporting the current
           revision would name a state these pixels do not show. */
        used += (size_t)snprintf(out + used, capacity - used,
                                 "%ssurface-%llu=%llu", first ? "" : ",",
                                 surface->id, surface->presented_revision);
        first = 0;
    }
    snprintf(out + used, capacity - used, "\r\n");
}

static void remove_http_client(BlitRuntime *runtime, int index);

static int service_http_response(BlitRuntime *runtime, int index)
{
    BlitHttpClient *client;
    ssize_t sent;

    if (runtime == NULL || index < 0 || index >= BLIT_MAX_HTTP_CLIENTS ||
        !runtime->http_clients[index].used)
        return 0;
    client = &runtime->http_clients[index];
    while (client->response_header_offset < client->response_header_length) {
        sent = send(client->fd,
                    client->response_header + client->response_header_offset,
                    client->response_header_length -
                        client->response_header_offset,
                    MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0 && (errno == EINTR))
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 1;
        if (sent <= 0) {
            remove_http_client(runtime, index);
            return 0;
        }
        client->response_header_offset += (size_t)sent;
    }
    while (client->response_body_offset < client->response_body_length) {
        sent = send(client->fd,
                    client->response_body + client->response_body_offset,
                    client->response_body_length - client->response_body_offset,
                    MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0 && (errno == EINTR))
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 1;
        if (sent <= 0) {
            remove_http_client(runtime, index);
            return 0;
        }
        client->response_body_offset += (size_t)sent;
    }
    remove_http_client(runtime, index);
    return 0;
}

static void send_problem(int fd, int status, const char *reason,
                         const char *code, const char *detail);

static int screenshot_output_index(const BlitRuntime *runtime,
                                   const char *path)
{
    const char *prefix = "/v1/diagnostics/screenshots/";
    const char *requested;
    unsigned long long id;
    int i;

    if (strncmp(path, prefix, strlen(prefix)) != 0)
        return -1;
    requested = path + strlen(prefix);
    if (*requested == '\0' || strchr(requested, '/') != NULL)
        return -1;
    id = strtoull(strncmp(requested, "display-", 8) == 0 ?
                  requested + 8 : requested, NULL, 10);
    for (i = 0; i < runtime->output_count; ++i)
        if (runtime->outputs[i].display_id == id)
            return i;
    return -1;
}

static int screenshot_cached_request(const char *path)
{
    return path != NULL && strstr(path, "?cached=1") != NULL;
}

static int send_kms_screenshot(BlitHttpClient *client, BlitRuntime *runtime,
                               int output_index)
{
    unsigned char *bytes = NULL;
    size_t length = 0;
    char capture_headers[1024];
    size_t used;
    int result;
    /* Answer from a frame the panel is showing: the front buffer is
       submitted before its flip completes, so wait for the completion (or
       the flip timeout). */
    if (!blit_kms_front_presented(runtime->kms, output_index)) return 0;
    result = blit_kms_screenshot(runtime->kms, output_index, &bytes, &length);
    capture_identity_headers(runtime, capture_headers,
                             sizeof(capture_headers));
    used = strlen(capture_headers);
    snprintf(capture_headers + used, sizeof(capture_headers) - used,
             "X-Blit-Capture-Presented: true\r\n");
    if (result == 0) return 0;
    if (result < 0) {
        send_problem(client->fd, 503, "Service Unavailable", "screenshot_failed",
                     "The KMS framebuffer could not be encoded.");
        return -1;
    }
    if (!queue_http_bytes_extra(client, 200, "OK", "image/bmp",
                                capture_headers, bytes, length)) {
        free(bytes);
        send_problem(client->fd, 503, "Service Unavailable", "screenshot_failed",
                     "The framebuffer response could not be queued.");
        return -1;
    }
    return 1;
}

/* Answer the captures whose frame is on the panel. `submitted_only`: only
   those whose frame has been submitted -- checked before composing, so a
   flip that just completed is answered before the next frame is put in
   flight (with frames slower than their period, an animated output always
   had a flip pending by the check after composing). */
static void serve_screenshots(BlitRuntime *runtime, int submitted_only)
{
    int i;
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        BlitHttpClient *client = &runtime->http_clients[i];
        int screenshot_index;
        int screenshot_result;
        if (!client->used || client->screenshot_output_index <= 0)
            continue;
        screenshot_index = client->screenshot_output_index - 1;
        if (screenshot_index < 0 || screenshot_index >= runtime->output_count)
            continue;
        if (submitted_only &&
            (runtime->screenshot_requested_mask & (1U << screenshot_index)))
            continue;
        screenshot_result = send_kms_screenshot(client, runtime,
                                                screenshot_index);
        if (screenshot_result == 0)
            continue;
        if (screenshot_result < 0) {
            remove_http_client(runtime, i);
            continue;
        }
        runtime->screenshot_requested_mask &= ~(1U << screenshot_index);
        client->screenshot_output_index = 0;
    }
}

#include "blit_diagnostics.h"

#include "blit_displays.h"

static int read_text_file(const char *path, char *value, size_t capacity)
{
    FILE *file;
    size_t length;

    if (capacity == 0)
        return 0;
    file = fopen(path, "r");
    if (file == NULL)
        return 0;
    if (fgets(value, (int)capacity, file) == NULL) {
        fclose(file);
        value[0] = '\0';
        return 0;
    }
    fclose(file);
    length = strlen(value);
    while (length > 0 &&
           (value[length - 1] == '\n' || value[length - 1] == '\r'))
        value[--length] = '\0';
    return length > 0;
}

static int input_bit(const unsigned long *bits, int code)
{
    return (bits[code / (int)(sizeof(unsigned long) * 8)] &
            (1UL << (code % (int)(sizeof(unsigned long) * 8)))) != 0;
}

static void graphics_json(char *body, size_t capacity)
{
    size_t used = 0;
    int card;
    int found = 0;

    used += (size_t)snprintf(body + used, capacity - used,
                             "{\"revision\":1,\"graphics_cards\":[");
    for (card = 0; card < 32 && used < capacity; ++card) {
        char path[64];
        char sysfs_path[128];
        char vendor[64] = "unknown";
        char device[64] = "unknown";
        char driver[128] = "unknown";
        char driver_link[256];
        char render_node[64] = "";
        ssize_t driver_length;
        int render_available = 0;
        int length;

        snprintf(path, sizeof(path), "/dev/dri/card%d", card);
        if (access(path, R_OK | W_OK) != 0)
            continue;
        snprintf(sysfs_path, sizeof(sysfs_path),
                 "/sys/class/drm/card%d/device/vendor", card);
        read_text_file(sysfs_path, vendor, sizeof(vendor));
        snprintf(sysfs_path, sizeof(sysfs_path),
                 "/sys/class/drm/card%d/device/device", card);
        read_text_file(sysfs_path, device, sizeof(device));
        snprintf(sysfs_path, sizeof(sysfs_path),
                 "/sys/class/drm/card%d/device/driver", card);
        driver_length = readlink(sysfs_path, driver_link,
                                 sizeof(driver_link) - 1);
        if (driver_length > 0) {
            const char *last_slash;
            driver_link[driver_length] = '\0';
            last_slash = strrchr(driver_link, '/');
            snprintf(driver, sizeof(driver), "%s",
                     last_slash != NULL ? last_slash + 1 : driver_link);
        }
        {
            int render_index;
            for (render_index = 128; render_index < 160; ++render_index) {
                snprintf(render_node, sizeof(render_node),
                         "/dev/dri/renderD%d", render_index);
                if (access(render_node, R_OK | W_OK) == 0) {
                    render_available = 1;
                    break;
                }
            }
            if (!render_available)
                render_node[0] = '\0';
        }
        length = snprintf(body + used, capacity - used,
                          "%s{\"id\":\"card-%d\","
                          "\"vendor\":\"%s\","
                          "\"device\":\"%s\","
                          "\"render_apis\":[\"drm\",\"kms\"],"
                          "\"formats\":[\"xrgb8888\",\"argb8888\"],"
                          "\"capabilities\":{\"driver\":\"%s\","
                          "\"device_node\":\"%s\","
                          "\"page_flipping\":true,"
                          "\"direct_scanout\":true,"
                          "\"hardware_acceleration\":%s%s%s%s}}",
                          found ? "," : "", card, vendor, device, driver,
                          path, render_available ? "true" : "false",
                          render_available ? ",\"render_node\":\"" : "",
                          render_available ? render_node : "",
                          render_available ? "\"" : "");
        if (length < 0 || (size_t)length >= capacity - used)
            break;
        used += (size_t)length;
        found = 1;
    }
    snprintf(body + used, capacity - used, "]}");
}

#include "blit_audio.h"

#include "blit_input_devices.h"

#include "blit_json.h"

#include "blit_surface.h"

#include "blit_terminal_screen.h"

#include "blit_terminal_graphics.h"

#include "blit_terminal_parser.h"

static void frame_receipt_json(BlitRuntime *runtime, char *body,
                               size_t capacity)
{
    snprintf(body, capacity,
             "{\"frame_id\":\"frame-%llu\",\"revision\":%llu,"
             "\"state\":\"accepted\"}", runtime->next_frame_id - 1,
             runtime->frame_revision);
}

/* ADR 0245 section 1: a session's view of the installed glyph sets, by
   the same rule as whose frames it takes (ADR 0202, frame_peer_allowed):
   a login session's is the signed-in user's, and before anyone signs in
   the system view (NULL: the login screen sees no user's sets); any other
   session's is the account it runs as. Asked each time, so a sign-in or
   sign-out changes it with no step of its own. */
static const BlitGlyphView *session_glyph_view(BlitSession *session)
{
    if (session->login_manager) {
        if (session->login_identity_state != 2) return NULL;
        session->glyph_view.uid = (long)session->login_identity_uid;
        return &session->glyph_view;
    }
    session->glyph_view.uid = (long)session->frame_uid;
    return &session->glyph_view;
}

#include "blit_sessions.h"

#include "blit_font_api.h"

#include "blit_stream.h"

#include "blit_device_settings.h"

#include "blit_settings.h"


/* /v1/input/keyboards (ADR 0231 step 2), defined with the keyboards. */
static void keyboards_response(int fd, BlitRuntime *runtime, const char *method, const char *path,
                               const char *payload, char *body, size_t capacity);
/* POST /v1/input/arabizi/convert (ADR 0233), defined with the keyboards. */
static void arabizi_convert_response(int fd, const char *payload, char *body, size_t capacity);
/* GET /v1/input/keymap, defined after Blit's key tables. */
static void input_keymap_response(int fd, BlitRuntime *runtime, const char *request,
                                  const char *path, char *body, size_t capacity);

/* Does `host` (a Host value, or an origin's host and port) name this
   machine's loopback -- 127.0.0.1, localhost or [::1] -- and, when `port` is
   not negative, that port? The port may be left out only when it is 80. */
static int http_loopback_authority(const char *host, size_t length, int port)
{
    static const char *const names[] = {"127.0.0.1", "localhost", "[::1]"};
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        size_t name_length = strlen(names[i]);
        char digits[16];
        if (length < name_length || strncasecmp(host, names[i], name_length) != 0)
            continue;
        if (length == name_length)
            return port < 0 || port == 80;
        if (host[name_length] != ':')
            continue;
        if (port < 0)
            return 1;
        snprintf(digits, sizeof(digits), "%d", port);
        return length - name_length - 1 == strlen(digits) &&
            memcmp(host + name_length + 1, digits, strlen(digits)) == 0;
    }
    return 0;
}

/* With no token, the listener is loopback only (SR-9), and a web page in a
   browser on the same machine could still reach the session API, which runs
   commands: a cross-origin POST in text/plain needs no preflight, a
   WebSocket none at all, and a page whose own name resolves to 127.0.0.1
   (DNS rebinding) is not cross-origin in the browser's eyes (security review
   SR-22). Blit serves no pages, so the only origin it calls its own is its
   listener's: http://127.0.0.1:PORT, http://localhost:PORT or
   http://[::1]:PORT. Without a token a request is refused when
     - it carries an Origin other than those: 403 cross_origin;
     - the listener is loopback and its Host names anything else -- the port
       aside: 403 host_not_loopback;
     - it has a body that is not Content-Type: application/json: 415
       unsupported_media_type (a form or a text/plain body is how a page
       writes to a server without asking first).
   A program that is not a browser sends no Origin, and every Blit client
   already sends its JSON as application/json. With a token none of this is
   needed: a page cannot send the bearer token. */
static int http_tokenless_request_allowed(int fd, const BlitRuntime *runtime,
                                          const char *request)
{
    const char *value;
    size_t length;
    size_t body_length = 0;

    value = request_header_value(request, "Origin:", NULL);
    if (value != NULL) {
        length = strcspn(value, "\r\n");
        while (length > 0 && (value[length - 1] == ' ' || value[length - 1] == '\t'))
            --length;
        if (length < 7 || strncasecmp(value, "http://", 7) != 0 ||
            !http_loopback_authority(value + 7, length - 7, runtime->listener_port)) {
            send_problem(fd, 403, "Forbidden", "cross_origin",
                         "With no token, Blit answers no request from a web page: the Origin is not this server's.");
            return 0;
        }
    }
    value = request_header_value(request, "Host:", NULL);
    if (value != NULL && !runtime->unauthenticated_network) {
        length = strcspn(value, "\r\n");
        while (length > 0 && (value[length - 1] == ' ' || value[length - 1] == '\t'))
            --length;
        if (!http_loopback_authority(value, length, -1)) {
            send_problem(fd, 403, "Forbidden", "host_not_loopback",
                         "With no token, Blit listens on loopback and answers only a Host that names it.");
            return 0;
        }
    }
    if (request_content_length(request, &body_length) > 0 && body_length > 0) {
        value = request_header_value(request, "Content-Type:", NULL);
        length = value != NULL ? strlen("application/json") : 0;
        if (value == NULL || strncasecmp(value, "application/json", length) != 0 ||
            (value[length] != '\0' && value[length] != ';' && value[length] != ' ' &&
             value[length] != '\t' && value[length] != '\r' && value[length] != '\n')) {
            send_problem(fd, 415, "Unsupported Media Type", "unsupported_media_type",
                         "With no token, a request body must be sent as Content-Type: application/json.");
            return 0;
        }
    }
    return 1;
}

#include "blit_routes.h"

static void handle_request(int fd, BlitRuntime *runtime,
                           BlitHttpClient *client, const char *request)
{
    char method[16];
    char path[256];
    static char body[4194304];
    const char *payload = request_body(request);
    const BlitRoute *route;

    if (sscanf(request, "%15s %255s", method, path) != 2) {
        send_problem_unauthenticated(fd, 400, "Bad Request", "malformed_request",
                                     "The request line is invalid.");
        return;
    }
    if (runtime->auth_token[0] != '\0') {
        char authorization[320];
        if (!request_header(request, "Authorization:", authorization,
                            sizeof(authorization))) {
            send_problem_unauthenticated(fd, 401, "Unauthorized",
                                         "authentication_required",
                                         "A bearer token is required.");
            return;
        }
        if (!bearer_token_valid(runtime, request)) {
            if (bearer_token_is(request, runtime->look_token)) {
                look_request(fd, runtime, client, request, method, path, body, sizeof(body));
                return;
            }
            send_problem_unauthenticated(fd, 401, "Unauthorized",
                                         "authentication_failed",
                                         "The bearer token is not valid.");
            return;
        }
    } else if (!http_tokenless_request_allowed(fd, runtime, request)) {
        return;
    }
    for (route = blit_routes; route < blit_routes + sizeof(blit_routes) / sizeof(blit_routes[0]); ++route) {
        if ((strcmp(route->method, method) != 0 && strcmp(route->method, "*") != 0) ||
            !route_matches(route, path))
            continue;
        if (route->handler != NULL) {
            route->handler(fd, runtime, client, request, method, path, payload, body, sizeof(body));
            return;
        }
        if (route->document != NULL) {
            route->document(runtime, body, sizeof(body));
            send_http(fd, 200, "OK", "application/json", body);
            return;
        }
        break;
    }
    if (strcmp(method, "GET") != 0)
        send_problem(fd, 405, "Method Not Allowed", "method_not_allowed",
                     "This gateway route does not support the requested method.");
    else
        send_problem(fd, 404, "Not Found", "route_not_found",
                     "The requested blit route does not exist.");
}

static void discover_displays(BlitRuntime *runtime)
{
    char error[256];
    struct stat drm_node;
    const char *drm_path = getenv("BLIT_DRM_DEVICE");
    int i;

    if (!backend_environment_valid()) {
        const char *detail = "BLIT_DISPLAY_BACKEND accepts only kms (ADR 0184). Saved API settings override startup defaults.";
        fprintf(stderr, "blit: %s\n", detail);
        diagnostic_log(runtime, runtime->display_backend_configured ? "warning" : "error",
                       "invalid_environment_backend", detail);
        if (!presentation_configuration_valid(runtime)) {
            snprintf(runtime->presentation_error, sizeof(runtime->presentation_error),
                     "Invalid BLIT_DISPLAY_BACKEND; use kms, or save it through /v1/settings and restart.");
            return;
        }
    }
    error[0] = '\0';
    if (runtime->display_guard_skip) {
        /* Gitea #162: the last start hung here; the API comes up alone. */
        snprintf(runtime->presentation_error, sizeof(runtime->presentation_error),
                 "displays not started: the previous start hung while %s and was ended by the console "
                 "watchdog; the API runs without displays. Restart Blit to try the displays again.",
                 strcmp(runtime->display_guard_phase, "outputs") == 0 ? "setting up the outputs"
                                                                       : "opening the display device");
        diagnostic_log(runtime, "error", "display_start_guard", runtime->presentation_error);
        fprintf(stderr, "blit: %s\n", runtime->presentation_error);
        return;
    }
    /* Before either device-I/O thread exists. A missing DRM device still
       takes the normal degraded/API-only startup path without touching
       a console. A real native presentation must have a recoverable VT. */
    if (stat(drm_path ? drm_path : "/dev/dri/card0", &drm_node) == 0 &&
        S_ISCHR(drm_node.st_mode) && !blit_vt_owned()) {
        if (blit_vt_open(error, sizeof(error)) < 0) {
            snprintf(runtime->presentation_error, sizeof(runtime->presentation_error), "%s", error);
            diagnostic_log(runtime, "error", "console_ownership_failed", error);
            return;
        }
        atexit(blit_vt_close);
    }
    runtime->kms = blit_kms_new(&runtime->font, &runtime->wide_font);
    blit_kms_set_phase_hook(runtime->kms, display_guard_hook, runtime);
    display_wish_stored_modes(runtime);
    pointer_art_present(runtime);
    if (runtime->kms == NULL || blit_kms_open(runtime->kms, error,
                                               sizeof(error)) < 0) {
        /* No KMS is no presentation: Blit serves its API with no outputs
           and says why in /v1/diagnostics. */
        if (runtime->kms != NULL) {
            blit_kms_close(runtime->kms);
            runtime->kms = NULL;
        }
        blit_vt_close();
        snprintf(runtime->presentation_error, sizeof(runtime->presentation_error),
                 "direct KMS: %s", error[0] ? error : "initialization failed");
        fprintf(stderr, "blit: %s\n", runtime->presentation_error);
        return;
    }
    runtime->display_count = blit_kms_display_count(runtime->kms);
    /* ADR 0226: a freed picture's texture goes with it. */
    graphics_memory.kms = runtime->kms;
    blit_kms_set_texture_budget(runtime->kms, graphics_texture_limit());
    if (runtime->display_count > BLIT_MAX_DISPLAYS)
        runtime->display_count = BLIT_MAX_DISPLAYS;
    for (i = 0; i < runtime->display_count; ++i) {
        BlitKmsDisplayInfo info;
        if (blit_kms_display_info(runtime->kms, i, &info) < 0)
            continue;
        runtime->displays[i].id = info.id;
        snprintf(runtime->displays[i].connector, sizeof(runtime->displays[i].connector), "%s", info.connector);
        snprintf(runtime->displays[i].name,
                 sizeof(runtime->displays[i].name), "%s", info.name);
        set_display_geometry(&runtime->displays[i], info.x, info.y,
                             info.width, info.height);
        runtime->displays[i].refresh_hz = info.refresh_hz;
        runtime->displays[i].mode_count = info.mode_count;
        runtime->displays[i].active_mode = info.active_mode;
        memcpy(runtime->displays[i].modes, info.modes,
               sizeof(runtime->displays[i].modes));
    }
    displays_note_seen(runtime);
    runtime->presentation_error[0] = '\0';
}

static void discover_panes(BlitRuntime *runtime)
{
    int columns = runtime->pane_columns;
    int rows = runtime->pane_rows;
    int display_index;

    if (columns < 1 || columns > 2 || rows < 1 || rows > 2) {
        columns = 1;
        rows = 1;
    }
    runtime->pane_columns = columns;
    runtime->pane_rows = rows;
    runtime->pane_count = 0;
    for (display_index = 0; display_index < runtime->display_count;
         ++display_index) {
        BlitDisplay *display = &runtime->displays[display_index];
        int cell_width = runtime_terminal_cell_width(runtime);
        int cell_height = runtime_terminal_cell_height(runtime);
        int row;
        int column;

        display_layout_resolve(runtime, runtime->settings_document, display, &columns, &rows);
        if (runtime->pane_count + columns * rows > BLIT_MAX_PANES ||
            display->bounds.w / columns < cell_width || display->bounds.h / rows < cell_height) {
            diagnostic_log(runtime, "error", "display_layout_capacity_exceeded", display_selector(display));
            continue;
        }

        for (row = 0; row < rows; ++row) {
            for (column = 0; column < columns; ++column) {
                BlitPane *pane;
                BlitCellGeometry pane_geometry;
                BlitCellGeometry prior_geometry;
                int region_x;
                int region_y;
                int region_width;
                int region_height;
                int pane_x = 0;
                int pane_y = 0;
                int prior;
                if (runtime->pane_count >= BLIT_MAX_PANES)
                    return;
                /* Partition physical pixels first, then quantize each
                   physical region independently. For a 2160px display
                   split into two 1080px panels at 48px cells this produces
                   22+22 rows, each centred inside its own panel; a terminal
                   row can never straddle the physical hinge. */
                blit_cell_geometry_partition_compute(
                    display->bounds.w, display->bounds.h,
                    cell_width, cell_height, columns, rows,
                    column, row, &region_x, &region_y,
                    &region_width, &region_height, &pane_geometry);
                for (prior = 0; prior < column; ++prior) {
                    blit_cell_geometry_partition_compute(
                        display->bounds.w, display->bounds.h,
                        cell_width, cell_height, columns, rows,
                        prior, row, NULL, NULL, NULL, NULL,
                        &prior_geometry);
                    pane_x += prior_geometry.columns;
                }
                for (prior = 0; prior < row; ++prior) {
                    blit_cell_geometry_partition_compute(
                        display->bounds.w, display->bounds.h,
                        cell_width, cell_height, columns, rows,
                        column, prior, NULL, NULL, NULL, NULL,
                        &prior_geometry);
                    pane_y += prior_geometry.rows;
                }
                pane = &runtime->panes[runtime->pane_count++];
                memset(pane, 0, sizeof(*pane));
                pane->used = 1;
                snprintf(pane->display_id, sizeof(pane->display_id),
                         "display-%llu", display->id);
                snprintf(pane->id, sizeof(pane->id), "pane-display-%llu-%d",
                         display->id, row * columns + column + 1);
                pane->x = pane_x;
                pane->y = pane_y;
                pane->width = pane_geometry.columns;
                pane->height = pane_geometry.rows;
                if (pane->width < 1) pane->width = 1;
                if (pane->height < 1) pane->height = 1;
                if (pane->width > BLIT_MAX_CELL_COLS)
                    pane->width = BLIT_MAX_CELL_COLS;
                if (pane->height > BLIT_MAX_CELL_ROWS)
                    pane->height = BLIT_MAX_CELL_ROWS;
                pane->pixel_region_x = region_x;
                pane->pixel_region_y = region_y;
                pane->pixel_region_width = region_width;
                pane->pixel_region_height = region_height;
                pane->pixel_grid_origin_x = region_x + pane_geometry.origin_x;
                pane->pixel_grid_origin_y = region_y + pane_geometry.origin_y;
                pane->pixel_grid_width = pane_geometry.pixel_width;
                pane->pixel_grid_height = pane_geometry.pixel_height;
                pane->pixel_grid_remainder_x = pane_geometry.remainder_x;
                pane->pixel_grid_remainder_y = pane_geometry.remainder_y;
            }
        }
    }
}

static void initialize_outputs(BlitRuntime *runtime)
{
    int i;

    runtime->output_count = runtime->display_count;
    for (i = 0; i < runtime->output_count; ++i)
        runtime->outputs[i].display_id = runtime->displays[i].id;
}

static void destroy_outputs(BlitRuntime *runtime)
{
    /* ADR 0223: dmabuf textures live in the GLES context closed here. */
    frame_dmabuf_drop_all(runtime);
    if (runtime->kms != NULL)
        blit_kms_close(runtime->kms);
    runtime->kms = NULL;
    graphics_memory.kms = NULL;
    runtime->output_count = 0;
}

/* Consume the backend's authoritative connected inventory. Existing PTYs
   keep their pane IDs while absent; hotplug is not primary migration. */
static void reconcile_kms_topology(BlitRuntime *runtime)
{
    BlitDisplay previous[BLIT_MAX_DISPLAYS];
    int count, old_count = runtime->display_count, i, j;
    unsigned long long revision = blit_kms_inventory_revision(runtime->kms);
    unsigned long long pending[BLIT_MAX_DISPLAYS];
    unsigned long missed[BLIT_MAX_DISPLAYS];
    if (revision == runtime->kms_inventory_revision) return;
    /* Gitea #60: a display that leaves with a mode on trial takes the trial
       with it, so its connector's wish goes back: a replug -- what is done
       at a black screen -- comes back at the mode it had before. */
    for (i = 0; i < old_count; ++i) {
        int still = 0, w, h;
        double hz;
        BlitKmsDisplayInfo now;
        if (!runtime->displays[i].mode_trial) continue;
        for (j = 0; j < blit_kms_display_count(runtime->kms); ++j)
            if (blit_kms_display_info(runtime->kms, j, &now) == 0 && now.id == runtime->displays[i].id)
                still = 1;
        if (still) continue;
        display_mode_parse(runtime->displays[i].mode_previous, &w, &h, &hz);
        blit_kms_wish_mode(runtime->kms, runtime->displays[i].connector, w, h, hz);
        runtime->displays[i].mode_trial = 0;
        diagnostic_log(runtime, "warning", "display_mode_reverted", "the display left during its trial");
    }
    memcpy(previous, runtime->displays, sizeof(previous));
    memcpy(pending, runtime->pixel_frames_pending, sizeof(pending));
    memcpy(missed, runtime->render_missed_deadlines, sizeof(missed));
    count = blit_kms_display_count(runtime->kms);
    memset(runtime->displays, 0, sizeof(runtime->displays));
    memset(runtime->outputs, 0, sizeof(runtime->outputs));
    memset(runtime->pixel_frames_pending, 0, sizeof(runtime->pixel_frames_pending));
    memset(runtime->render_missed_deadlines, 0, sizeof(runtime->render_missed_deadlines));
    runtime->display_count = runtime->output_count = count;
    for (i = 0; i < count; ++i) {
        BlitKmsDisplayInfo info;
        int prior = -1;
        blit_kms_display_info(runtime->kms, i, &info);
        for (j = 0; j < old_count; ++j) if (previous[j].id == info.id) prior = j;
        if (prior >= 0) {
            runtime->displays[i] = previous[prior];
            runtime->pixel_frames_pending[i] = pending[prior];
            runtime->render_missed_deadlines[i] = missed[prior];
        }
        runtime->displays[i].id = info.id;
        snprintf(runtime->displays[i].name, sizeof(runtime->displays[i].name), "%s", info.name);
        snprintf(runtime->displays[i].connector, sizeof(runtime->displays[i].connector), "%s", info.connector);
        set_display_geometry(&runtime->displays[i], prior >= 0 ? previous[prior].bounds.x : info.x,
            prior >= 0 ? previous[prior].bounds.y : info.y, info.width, info.height);
        /* ADR 0204: a display kept across the scan keeps its zoom, whatever
           the compositor's output for it was made again with. */
        blit_kms_set_zoom(runtime->kms, i, runtime->displays[i].zoom);
        runtime->displays[i].refresh_hz = info.refresh_hz;
        runtime->displays[i].mode_count = info.mode_count;
        runtime->displays[i].active_mode = info.active_mode;
        memcpy(runtime->displays[i].modes, info.modes, sizeof(info.modes));
        runtime->outputs[i].display_id = info.id;
        if (prior < 0) {
            char configuration[128]; BlitConfigProblem problem;
            if (settings_display_member(runtime, &runtime->displays[i], configuration, sizeof(configuration))) {
                memset(&problem, 0, sizeof(problem));
                display_configuration_stored = 1;
                apply_display_configuration(runtime, i, configuration, &problem);
                display_configuration_stored = 0;
            }
        }
        blit_kms_set_display_position(runtime->kms, i, runtime->displays[i].bounds.x, runtime->displays[i].bounds.y);
    }
    displays_note_seen(runtime);
    discover_panes(runtime);
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        BlitPane *pane;
        BlitSurface *surface;
        if (!session->used) continue;
        pane = find_pane_id(runtime, session->pane_id);
        surface = find_surface_id(runtime, session->id);
        if (pane != NULL && surface != NULL &&
            (surface->width != pane->width || surface->height != pane->height))
            if (!resize_session_surface(session, surface, pane->width, pane->height))
                diagnostic_log(runtime, "error", "hotplug_surface_resize_failed", session->pane_id);
    }
    runtime->kms_inventory_revision = revision;
    ++runtime->displays_revision;
    ++runtime->topology_revision;
    runtime->display_power_checked_us = 0;
    memset(runtime->render_next_us, 0, sizeof(runtime->render_next_us));
    memset(runtime->kms_vblank_traced, 0, sizeof(runtime->kms_vblank_traced));
    runtime->kms_retry_outputs = 0;
    runtime->pointer_output = output_index_for_display_index(runtime,
        display_index_at(runtime, runtime->pointer_x, runtime->pointer_y));
    if (count && runtime->pointer_output < 0) {
        runtime->pointer_x = runtime->displays[0].bounds.x;
        runtime->pointer_y = runtime->displays[0].bounds.y;
        runtime->pointer_output = 0;
    }
    runtime->pointer_valid = count > 0;
    runtime->pointer_dirty_outputs = all_output_mask(runtime);
    runtime->pointer_dirty = runtime->pointer_dirty_outputs != 0;
    runtime->render_pending = 1;
    runtime->login_restart_due_us = 0;
    diagnostic_log(runtime, "info", "kms_topology_changed", "connected output inventory reconciled without restarting sessions");
}

static void service_kms_presentation_change(BlitRuntime *runtime, uint64_t now)
{
    int i;
    reconcile_kms_topology(runtime);
    trace_kms_vblank(runtime);
    /* Completion alone is not a visual mutation. Topology reconciliation
       and ready retries mark their own work; retain any existing request
       without spending an idle output's next deadline on a no-op. */
    for (i = 0; i < runtime->output_count; ++i) {
        BlitKmsDisplayInfo info;
        if (blit_kms_display_info(runtime->kms, i, &info) == 0 &&
            info.presentation_state == BLIT_KMS_PRESENTATION_RECOVERING)
            runtime->render_pending = 1;
    }
    retry_ready_kms_outputs(runtime,
        blit_kms_ready_output_mask(runtime->kms), now);
}

#include "blit_evdev.h"

#include "blit_render.h"

#include "blit_pointer_input.h"

#include "blit_keyboard_input.h"

#include "blit_http.h"

#include "blit_update.h"

#include "blit_glyph_import.h"

static void service_http_client(BlitRuntime *runtime, int index)
{
    BlitHttpClient *client = &runtime->http_clients[index];
    const char *headers_end;
    ssize_t received;
    size_t required = 0;
    int complete;

    if (!client->used)
        return;
    if (client->lingering) {
        service_http_linger(runtime, index);
        return;
    }
    if (client->response_body != NULL)
        return;
    if (client->update_fd >= 0) {
        service_update_upload(runtime, client);
        return;
    }
    if (client->glyph_waiting) return;
    if (client->glyph_active) {
        service_glyph_upload(runtime, index);
        return;
    }
    if (client->length + 1 >= sizeof(client->request)) {
        remove_http_client(runtime, index);
        return;
    }
    received = recv(client->fd, client->request + client->length,
                    sizeof(client->request) - client->length - 1, 0);
    if (received == 0) {
        remove_http_client(runtime, index);
        return;
    }
    if (received < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        remove_http_client(runtime, index);
        return;
    }
    client->length += (size_t)received;
    client->request[client->length] = '\0';
    headers_end = strstr(client->request, "\r\n\r\n");
    /* Blit reads a body by Content-Length only. A chunked body would be
       taken for an empty one and the chunks for the next request; a proxy
       that reads them as chunks ends the request somewhere else (security
       review SR-19). Refused before anything reads the body. */
    if (headers_end != NULL &&
        request_header_value(client->request, "Transfer-Encoding:", NULL) != NULL) {
        send_problem_unauthenticated(client->fd, 501, "Not Implemented",
                     "transfer_encoding_unsupported",
                     "Transfer-Encoding is not supported; send the body with Content-Length.");
        remove_http_client(runtime, index);
        return;
    }
    if (headers_end != NULL &&
        strncmp(client->request, "PUT /v1/control/update ", 23) == 0) {
        size_t header_length = (size_t)(headers_end - client->request) + 4;
        size_t content_length = 0;
        size_t early = client->length > header_length ?
            client->length - header_length : 0;
        char packages[200];
        char signature[160];
        if (runtime->update_token[0] == '\0' ||
            !update_authorized(runtime, client->request)) {
            send_problem_unauthenticated(client->fd, 403, "Forbidden", "update_disabled",
                         "A valid update token, and the API bearer token when the server has one, is required.");
            remove_http_client(runtime, index);
            return;
        }
        client->admitted = 1;
        if (update_install_running(runtime)) {
            send_problem(client->fd, 409, "Conflict", "update_installing",
                         "An update is being installed.");
            remove_http_client(runtime, index);
            return;
        }
        if (request_content_length(client->request, &content_length) < 0)
            content_length = 0;
        if (content_length == 0 || content_length > 64U * 1024U * 1024U ||
            !request_header(client->request, "X-Blit-Packages:", packages,
                            sizeof(packages)) ||
            strlen(packages) + 1 >= sizeof(packages) ||
            !update_packages_parse(client, packages, content_length) ||
            early > content_length) {
            send_problem(client->fd, 413, "Payload Too Large", "update_invalid",
                         "A bounded body and X-Blit-Packages (<length>:<sha256> per package, summing to Content-Length) are required.");
            remove_http_client(runtime, index);
            return;
        }
        /* SR-2: the release signature is the helper's to verify; here it
           is only taken whole, as exactly what the helper's line can
           carry, or refused before any byte is staged. */
        client->update_signature[0] = '\0';
        if (request_header(client->request, "X-Blit-Signature:", signature,
                           sizeof(signature))) {
            size_t i, length = strlen(signature);
            for (i = 0; i < length; ++i)
                if (!((signature[i] >= '0' && signature[i] <= '9') ||
                      (signature[i] >= 'a' && signature[i] <= 'f')))
                    break;
            if (length != 128 || i != length) {
                send_problem(client->fd, 400, "Bad Request", "update_invalid",
                             "X-Blit-Signature is the release's signature: 128 lowercase hex digits.");
                remove_http_client(runtime, index);
                return;
            }
            memcpy(client->update_signature, signature, 129);
        }
        /* Large curl/http clients may wait for this before sending the
           remainder of the package body. */
        send_all(client->fd, "HTTP/1.1 100 Continue\r\n\r\n",
                 strlen("HTTP/1.1 100 Continue\r\n\r\n"));
        client->update_part = 0;
        client->update_received = 0;
        if (!update_open_part(client)) {
            send_problem(client->fd, 500, "Internal Server Error", "update_stage_failed",
                         "The update package could not be staged.");
            remove_http_client(runtime, index);
            return;
        }
        client->update_expected = content_length;
        client->update_last_progress_us = monotonic_us();
        snprintf(runtime->update_state, sizeof(runtime->update_state), "receiving");
        snprintf(runtime->update_detail, sizeof(runtime->update_detail),
                 "receiving Debian packages");
        if (early > 0 &&
            !update_stage_bytes(client,
                                (const unsigned char *)client->request + header_length,
                                early)) {
            remove_http_client(runtime, index);
            return;
        }
        if (client->update_received == client->update_expected)
            finish_update_upload(runtime, client);
        return;
    }
    /* SR-17: a request is authorized as soon as its header block is whole,
       so one without the token is answered (401) then, and never holds a
       slot while it sends, or does not send, its body. */
    if (headers_end != NULL && !client->admitted) {
        if (runtime->auth_token[0] != '\0' &&
            !bearer_token_valid(runtime, client->request)) {
            handle_request(client->fd, runtime, client, client->request);
            linger_http_client(runtime, index);
            return;
        }
        client->admitted = 1;
    }
    /* ADR 0245: a glyph set's body is streamed into the store's staging,
       not read into the request buffer. */
    if (headers_end != NULL && strncmp(client->request, "PUT /v1/fonts/glyphs/", 21) == 0) {
        glyph_upload_begin(runtime, index, headers_end);
        return;
    }
    complete = http_request_complete(client, &required);
    if (complete < 0 || (complete == 0 &&
                         client->length + 1 >= sizeof(client->request))) {
        remove_http_client(runtime, index);
        return;
    }
    if (complete == 0 || client->length < required)
        return;
    handle_request(client->fd, runtime, client, client->request);
    /* A glyph rescan with nothing to import answers (and removes) a client
       within its own request. */
    if (!client->used)
        return;
    if (client->screenshot_output_index > 0 || client->settings_wait != 0 || client->glyph_waiting) {
        client->length = 0;
        client->request[0] = '\0';
        client->accepted_us = monotonic_us();
        return;
    }
    if (stream_contains(runtime, client->fd)) {
        memset(client, 0, sizeof(*client));
        return;
    }
    remove_http_client(runtime, index);
}

#include "blit_hud.h"
#include "blit_update_restart.h"
#include "blit_frames.h"
#include "blit_frames_glyphs.h"

/* ADR 0094: the running Hibr's identity, probed at start and again whenever
   the program on disk changes -- an apt upgrade of Hibr while Blit runs, so
   hibr_compatibility never reports the Hibr that was replaced. The file is
   only stat'ed every BLIT_UPDATE_CHECK_US; the probe runs on a change. */
static void hibr_identity_refresh(BlitRuntime *runtime, uint64_t now)
{
    char path[PATH_MAX];
    struct stat st;
    const char *command = runtime->login_command;
    int found = 0;

    if (runtime->hibr_checked_us != 0 && now - runtime->hibr_checked_us < BLIT_UPDATE_CHECK_US)
        return;
    runtime->hibr_checked_us = now;
    if (strchr(command, '/') != NULL) {
        snprintf(path, sizeof(path), "%s", command);
        found = stat(path, &st) == 0;
    } else {
        const char *dirs = getenv("PATH");
        const char *p = dirs != NULL ? dirs : "/usr/local/bin:/usr/bin:/bin";
        while (!found && *p) {
            size_t length = strcspn(p, ":");
            snprintf(path, sizeof(path), "%.*s/%s", (int)length, p, command);
            found = length > 0 && stat(path, &st) == 0 && S_ISREG(st.st_mode);
            p += length + (p[length] == ':');
        }
    }
    if (!found) memset(&st, 0, sizeof(st));
    if (runtime->hibr_exe_known &&
        st.st_dev == runtime->hibr_exe_dev && st.st_ino == runtime->hibr_exe_ino &&
        st.st_mtim.tv_sec == runtime->hibr_exe_mtime.tv_sec &&
        st.st_mtim.tv_nsec == runtime->hibr_exe_mtime.tv_nsec)
        return;
    runtime->hibr_exe_known = 1;
    runtime->hibr_exe_dev = st.st_dev;
    runtime->hibr_exe_ino = st.st_ino;
    runtime->hibr_exe_mtime = st.st_mtim;
    runtime->hibr_runtime_probe_ok = probe_hibr_identity(
        command, runtime->hibr_runtime_version,
        sizeof(runtime->hibr_runtime_version), &runtime->hibr_runtime_abi);
    if (!runtime->hibr_runtime_probe_ok)
        diagnostic_log(runtime, "warning", "hibr_version_unavailable",
                       "configured Hibr command did not report a version");
    else if (runtime->hibr_runtime_abi != BLIT_HIBR_ABI)
        diagnostic_log(runtime, "error", "hibr_abi_mismatch",
                       "running Hibr module ABI differs from the packaged adapter ABI");
    else if (strcmp(BLIT_HIBR_VERSION, runtime->hibr_runtime_version) != 0)
        diagnostic_log(runtime, "info", "hibr_version_drift",
                       "running Hibr release differs while the documented module ABI matches");
    else
        diagnostic_log(runtime, "info", "hibr_version_matches",
                       "running Hibr matches the packaged release and module ABI");
}

int main(int argc, char **argv)
{
    int port = 8080;
    int server_fd;
    const char *bind_address = getenv("BLIT_BIND_ADDRESS");
    int bind_requested;
    struct sockaddr_in address;
    static BlitRuntime runtime;

    /* A crash's backtrace to standard error, as tcc's -bt runtime gave
       before the system linker (src/blit_crash.h). */
    blit_crash_install();
    if (argc > 1 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        printf("blit %s\n", BLIT_BUILD_VERSION);
        return 0;
    }
    if (argc > 1 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        printf("Usage: blit [port]\n"
               "       blit --version | --help\n"
               "\n"
               "The Blit display server: drives the monitors through Linux DRM/KMS and\n"
               "serves terminal sessions, pictures and its HTTP/WebSocket API on port\n"
               "(default 8080). Normally run by systemd as blit.service.\n"
               "\n"
               "Startup settings come from the environment (/etc/blit/blit.env under\n"
               "systemd); everything else is saved through the API.\n"
               "\n"
               "  -V, --version  print the version and exit\n"
               "  -h, --help     print this help and exit\n"
               "\n"
               "See blit(8) and blit.env(5).\n");
        return 0;
    }
    if (argc > 1)
        port = atoi(argv[1]);
    if (port < 1 || port > 65535) {
        fprintf(stderr, "usage: %s [port]\n       %s --version | --help\n", argv[0], argv[0]);
        return 2;
    }
    /* ADR 0195: the font list reads outline fonts through the native raster. */
    blit_font_set_outline_inspector(blit_raster_inspect_outline);
    /* Was a bind address asked for, or is this the default? The distinction
       decides what happens when there is no token: an operator who said
       nothing gets a safe listener, and one who explicitly asked for a
       network listener with no authentication is stopped rather than
       silently obeyed. */
    bind_requested = bind_address != NULL && bind_address[0] != '\0';
    if (!bind_requested)
        bind_address = "0.0.0.0";
    memset(&runtime, 0, sizeof(runtime));
    /* ADR 0234: a pointer at rest, shake to find on by default until the
       settings say otherwise. */
    blit_shake_init(&runtime.shake);
    runtime.shake_config = blit_shake_default();
    /* ADR 0235: the busy pointer, not shown, a turn a second. */
    runtime.pointer_spin_phase = -1;
    runtime.busy_spin_ms = 1000;
    runtime.busy_config = blit_busy_default();
    runtime.busy_revision = 1;
    runtime.frame_fd = -1;
    runtime.login_observer_fd = -1;
    runtime.evdev_watch_fd = -1;
    runtime.snd_watch_fd = -1;
    runtime.started_us = monotonic_us();
    diagnostic_log(&runtime, "info", "server_start", "Blit gateway starting");
    update_init(&runtime);
    blit_font_load(&runtime.font);
    blit_font_load_wide(&runtime.wide_font);
    /* ADR 0243 step 3: every glyph set's names, read once into one table.
       A source that cannot be read is not served; the server starts. */
    {
        char detail[320];
        int s, served = 0;
        blit_glyph_sets_load();
        for (s = 0; s < blit_glyph_sets.set_count; ++s) served += blit_glyph_sets.sets[s].loaded;
        for (s = 0; s < BLIT_GLYPH_SOURCE_COUNT; ++s)
            if (!blit_glyph_sets.sources[s].loaded) {
                snprintf(detail, sizeof(detail), "glyph set source %s is not served: %s",
                         blit_glyph_sets.sources[s].key, blit_glyph_sets.sources[s].error);
                diagnostic_log(&runtime, "warning", "glyph_sets_unavailable", detail);
            }
        snprintf(detail, sizeof(detail), "%lu names in %d of %d sets, %lu bytes, read in %ld us",
                 (unsigned long)blit_glyph_sets.count, served, BLIT_GLYPH_SET_COUNT,
                 (unsigned long)blit_glyph_sets.bytes, blit_glyph_sets.load_us);
        diagnostic_log(&runtime, "info", "glyph_sets_loaded", detail);
        /* ADR 0245: the installed sets, each verified again (a removed key
           revokes what it signed); a store that is absent or fails its
           checks is not used, and the shipped sets are served all the same. */
        blit_raster_set_installed_lookup(blit_glyph_store_lookup);
        blit_font_set_installed_visible(blit_glyph_store_visible);
        if (blit_glyph_store_open()) {
            int refused = 0;
            for (s = 0; s < blit_glyph_store.count; ++s) {
                const BlitGlyphInstalled *set = blit_glyph_store.sets[s];
                if (set->loaded) continue;
                ++refused;
                snprintf(detail, sizeof(detail), "installed glyph set %s is refused: %s", set->id, set->reason);
                diagnostic_log(&runtime, "warning", "glyph_set_refused", detail);
            }
            snprintf(detail, sizeof(detail), "glyph store %s: %d installed sets, %d refused, %lu of %u codepoints allocated",
                     blit_glyph_store.root, blit_glyph_store.count, refused,
                     (unsigned long)blit_glyph_store.ledger.allocated, BLIT_GLYPH_LEDGER_SIZE);
            diagnostic_log(&runtime, "info", "glyph_store_loaded", detail);
        } else {
            snprintf(detail, sizeof(detail), "glyph store not in use: %s", blit_glyph_store.reason);
            diagnostic_log(&runtime, "info", "glyph_store_unavailable", detail);
        }
    }
    runtime.font_scale_tenths = BLIT_FONT_SCALE_MIN_TENTHS;
    /* With no keyboard to ask, assume every keypad types digits, which is
       what it did before NumLock was honoured at all. EVIOCGLED corrects a
       real keyboard from its own LED as soon as one is opened, and a device
       discovered later inherits this default until it does. */
    default_keyboard_state.used = 1;
    default_keyboard_state.enabled = 1;
    default_keyboard_state.num_lock = 1;
    runtime.render_interval_ms = 16;
    {
        const char *font_scale = getenv("BLIT_FONT_SCALE");
        const char *render_interval = getenv("BLIT_RENDER_INTERVAL_MS");
        const char *async_pageflip = getenv("BLIT_KMS_ASYNC_PAGEFLIP");
        if (font_scale != NULL) {
            int parsed_scale = parse_font_scale_text(font_scale);
            if (parsed_scale > 0)
                runtime.font_scale_tenths = parsed_scale;
        }
        if (render_interval != NULL)
            runtime.render_interval_ms = atoi(render_interval);
        runtime.kms_async_pageflip = async_pageflip != NULL;
        if (runtime.render_interval_ms < 1 || runtime.render_interval_ms > 100)
            runtime.render_interval_ms = 16;
    }
    runtime.boot_render_interval_ms = runtime.render_interval_ms;
    runtime.boot_kms_async_pageflip = runtime.kms_async_pageflip;
    /* The GPU by default; the CPU when asked for. A GPU that cannot start
       still falls back to the CPU, with the reason (ADR 0181). */
    runtime.boot_kms_compositor_gles = getenv("BLIT_KMS_COMPOSITOR") == NULL ||
        strcmp(getenv("BLIT_KMS_COMPOSITOR"), "cpu") != 0;
    if (getenv("BLIT_KMS_COMPOSITOR") != NULL &&
        strcmp(getenv("BLIT_KMS_COMPOSITOR"), "cpu") != 0 &&
        strcmp(getenv("BLIT_KMS_COMPOSITOR"), "gles") != 0)
        fprintf(stderr, "blit: BLIT_KMS_COMPOSITOR=%s is neither gles nor cpu; using the GPU\n",
                getenv("BLIT_KMS_COMPOSITOR"));
    runtime.kms_compositor_gles = runtime.boot_kms_compositor_gles;
    /* Immediate by default: on the host the owner found it smoother, and a
       loop stall through a late slot costs a frame that immediate does not
       lose. Late compose is opt-in (ADR 0183). */
    runtime.boot_kms_frame_timing_immediate = getenv("BLIT_KMS_FRAME_TIMING") == NULL ||
        strcmp(getenv("BLIT_KMS_FRAME_TIMING"), "late") != 0;
    runtime.kms_frame_timing_immediate = runtime.boot_kms_frame_timing_immediate;
    runtime.effects_animation_hz = 0;
    runtime.glyph_user_quota = BLIT_GLYPH_USER_QUOTA;
    glyph_system_dirs_default(&runtime);
    /* ADR 0226: the server budget frees across these sessions. */
    graphics_memory.sessions = runtime.sessions;
    graphics_memory.session_count = BLIT_MAX_SESSIONS;
    graphics_memory.frame_clients = runtime.frame_clients;
    graphics_memory.frame_client_count =
        (int)(sizeof(runtime.frame_clients) / sizeof(runtime.frame_clients[0]));
    runtime.boot_pane_columns = 1;
    runtime.boot_pane_rows = 1;
    {
        const char *layout = getenv("BLIT_PANE_LAYOUT");
        int columns = 0;
        int rows = 0;
        if (layout != NULL && sscanf(layout, "%dx%d", &columns, &rows) == 2 &&
            columns >= 1 && columns <= 2 && rows >= 1 && rows <= 2) {
            runtime.boot_pane_columns = columns;
            runtime.boot_pane_rows = rows;
            runtime.pane_columns = columns;
            runtime.pane_rows = rows;
        }
    }
    runtime.boot_expect_desktop = getenv("BLIT_EXPECT_DESKTOP") != NULL &&
        getenv("BLIT_EXPECT_DESKTOP")[0] == '1';
    snprintf(runtime.boot_font_path, sizeof(runtime.boot_font_path), "%s",
             runtime.font.path);
    runtime.boot_font_scale_tenths = runtime.font_scale_tenths;
    {
        BlitRaster *raster;
        /* ADR 0243: a fonts root without the Arabic face still starts;
           Arabic is then drawn cell by cell from the glyph stack and
           active.arabic is null until a font change can attach it. */
        if (!prepare_font_raster(&runtime.font, runtime.font.path,
                                 runtime.font_scale_tenths, 0, 0, 0, &raster)) {
            fprintf(stderr, "blit: requested native font could not be initialized\n");
            blit_font_free(&runtime.font); blit_font_free(&runtime.wide_font);
            return 1;
        }
        blit_raster_attach(&runtime.font, raster);
    }
    {
        int input_index;
        for (input_index = 0; input_index < BLIT_MAX_INPUT_DEVICES;
             ++input_index) {
            runtime.evdev_mouse_fds[input_index] = -1;
            runtime.evdev_keyboard_fds[input_index] = -1;
            runtime.evdev_gamepad_fds[input_index] = -1;
        }
    }
    runtime.next_session_id = 1;
    runtime.listen_port = port;
    /* ADR 0202. Before any session starts, so every child is told. */
    frame_listen(&runtime, port);
    runtime.next_frame_id = 1;
    runtime.next_event_sequence = 1;
    runtime.topology_revision = 1;
    runtime.input_routes_revision = 1;
    runtime.input_devices_revision = 1;
    runtime.keymap_revision = 1;
    /* ADR 0231: the keyboard is the system's xkb `us` until a list says
       otherwise; without the xkb data no key types anything, so say so. */
    {
        char problem[256];
        if (!blit_keyboards_default(problem, sizeof(problem))) {
            fprintf(stderr, "blit: keyboard: %s; keys will type nothing\n", problem);
            diagnostic_log(&runtime, "error", "keyboard_keymap_failed", problem);
        }
    }
    runtime.audio_devices_revision = 1;
    runtime.displays_revision = 1;
    runtime.next_overlay_id = 1;
    runtime.effects_revision = 1;
    {
        const char *auth_token = getenv("BLIT_AUTH_TOKEN");
        if (auth_token != NULL)
            snprintf(runtime.auth_token, sizeof(runtime.auth_token), "%s",
                     auth_token);
        {
            const char *update_token = getenv("BLIT_UPDATE_TOKEN");
            if (update_token != NULL)
                snprintf(runtime.update_token, sizeof(runtime.update_token), "%s",
                         update_token);
            if (runtime.update_token[0] == '\0') {
                const char *update_token_file = getenv("BLIT_UPDATE_TOKEN_FILE");
                read_secret_file(update_token_file, runtime.update_token,
                                 sizeof(runtime.update_token));
            }
        }
        /* ADR 0249. A look-only key that could be more, or guessed, is none:
           Blit starts without it and says so, since the display must come up. */
        {
            const char *look_token = getenv("BLIT_LOOK_TOKEN");
            const char *why = NULL;
            if (look_token != NULL && look_token[0] != '\0') {
                if (runtime.auth_token[0] == '\0') why = "there is no BLIT_AUTH_TOKEN";
                else if (strlen(look_token) < 32) why = "it is shorter than 32 characters";
                else if (strlen(look_token) >= sizeof(runtime.look_token)) why = "it is too long";
                else if (blit_token_equal(look_token, runtime.auth_token) ||
                         blit_token_equal(look_token, runtime.update_token)) why = "it is another key too";
                if (why == NULL)
                    snprintf(runtime.look_token, sizeof(runtime.look_token), "%s", look_token);
                fprintf(stderr, "blit: look-only key %s%s\n", why == NULL ? "on" : "off: ",
                        why == NULL ? "" : why);
            }
        }
    }
    runtime.update_helper_fd = -1;
    runtime.update_helper_client = -1;
    snprintf(runtime.update_state, sizeof(runtime.update_state),
             runtime.update_token[0] != '\0' ? "ready" : "disabled");
    snprintf(runtime.update_detail, sizeof(runtime.update_detail),
             runtime.update_token[0] != '\0' ?
             "update API enabled" : "BLIT_UPDATE_TOKEN is not configured");
    /* ADR 0065. POST /v1/terminal-sessions execve's a client-supplied command
       by design, and the service may run privileged, so an unauthenticated
       network listener is remote code execution as whomever Blit runs as.
       This used to warn and carry on.
     *
     * Now: no token and no requested address means loopback, which is safe by
     * default and still a working server for development. No token and an
       explicitly requested network address is refused, because that
       combination cannot be an accident worth obeying -- with an escape hatch
       for a fixture that genuinely has no network, which has to be asked for
       by name. */
    if (strcmp(bind_address, "127.0.0.1") != 0 &&
        strcmp(bind_address, "::1") != 0 && runtime.auth_token[0] == '\0') {
        const char *allow = getenv("BLIT_ALLOW_UNAUTHENTICATED_NETWORK");
        if (!bind_requested) {
            bind_address = "127.0.0.1";
            fprintf(stderr,
                    "blit: no BLIT_AUTH_TOKEN; binding 127.0.0.1 instead of "
                    "0.0.0.0. Set a token to listen on the network.\n");
        } else if (allow != NULL && allow[0] == '1') {
            runtime.unauthenticated_network = 1;
            fprintf(stderr,
                    "blit: warning: BLIT_ALLOW_UNAUTHENTICATED_NETWORK=1 and "
                    "no BLIT_AUTH_TOKEN; %s:%d accepts unauthenticated "
                    "requests, and the session API runs commands\n",
                    bind_address, port);
        } else {
            fprintf(stderr,
                    "blit: refusing to listen on %s with no BLIT_AUTH_TOKEN. "
                    "The session API executes client-supplied commands, so an "
                    "unauthenticated network listener is remote code "
                    "execution. Set BLIT_AUTH_TOKEN, or bind 127.0.0.1, or "
                    "set BLIT_ALLOW_UNAUTHENTICATED_NETWORK=1 to override.\n",
                    bind_address);
            return 3;
        }
    }
    {
        /* A deployment that exists to show a desktop says so, and then an
           output with nothing on it is an error a monitor can act on rather
           than a warning it has to interpret. Off by default: an idle server
           is not a broken one, and every gate in this repository runs one. */
        runtime.expect_desktop = runtime.boot_expect_desktop;
    }
    {
        const char *login_autostart = getenv("BLIT_LOGIN_AUTOSTART");
        const char *login_command = getenv("BLIT_LOGIN_COMMAND");
        const char *login_script = getenv("BLIT_LOGIN_SCRIPT");
        const char *login_session_command =
            getenv("BLIT_LOGIN_SESSION_COMMAND");
        runtime.login_enabled = login_autostart != NULL &&
            login_autostart[0] == '1';
        runtime.boot_login_enabled = runtime.login_enabled;
        snprintf(runtime.login_command, sizeof(runtime.login_command), "%s",
                 login_command != NULL && login_command[0] != '\0' ?
                     login_command : BLIT_DEFAULT_LOGIN_COMMAND);
        snprintf(runtime.login_script, sizeof(runtime.login_script), "%s",
                 login_script != NULL ? login_script :
                     BLIT_DEFAULT_LOGIN_SCRIPT);
        snprintf(runtime.login_session_command,
                 sizeof(runtime.login_session_command), "%s",
                 login_session_command != NULL && login_session_command[0] != '\0' ?
                     login_session_command : BLIT_DEFAULT_LOGIN_SESSION_COMMAND);
        {
            const char *login_display = getenv("BLIT_LOGIN_DISPLAY_ID");
            const char *login_pane = getenv("BLIT_LOGIN_PANE_ID");
            if (login_display != NULL)
                snprintf(runtime.login_display_id,
                         sizeof(runtime.login_display_id), "%s", login_display);
            if (login_pane != NULL) {
                snprintf(runtime.login_pane_id,
                         sizeof(runtime.login_pane_id), "%s", login_pane);
                snprintf(runtime.boot_login_pane_id,
                         sizeof(runtime.boot_login_pane_id), "%s", login_pane);
                snprintf(runtime.login_preferred_pane_id,
                         sizeof(runtime.login_preferred_pane_id), "%s", login_pane);
            }
        }
    }
    hibr_identity_refresh(&runtime, monotonic_us());
    /* ADR 0067. The settings document, read before the first scan so that a
       device found at boot acquires its stored configuration in the same place
       a device hotplugged an hour later does.
     *
     * BLIT_SETTINGS=ignore is the recovery path that does not need the API: a
     * stored setting can be valid and still lock the machine out --
     * enabled:false on the only keyboard -- and an API-only deployment has
     * nothing else to reach for. It starts from the defaults and leaves the
     * document alone, because an operator recovering a machine should not also
     * lose what was in it. BLIT_SETTINGS_PATH exists so a gate can point the
     * document somewhere writable; the deployed path is the packaged one. */
    {
        const char *mode = getenv("BLIT_SETTINGS");
        const char *path = getenv("BLIT_SETTINGS_PATH");
        snprintf(runtime.settings_path, sizeof(runtime.settings_path), "%s",
                 path != NULL && path[0] != '\0' ? path :
                     "/var/lib/blit/settings.json");
        runtime.settings_enabled = !(mode != NULL &&
                                     strcmp(mode, "ignore") == 0);
        /* Ctrl+Alt+Backspace, the chord X11 used for the same job. Enabled
           by default: a server whose screen or input has gone wrong is
           exactly when an operator needs it, and that is not the moment to
           discover it was off.

           Set *before* the document is read, not after. Assigning a default
           after applying stored settings silently overwrites what was stored
           -- the same ordering mistake stage 1 made with input devices, and
           it is just as invisible: everything works until the first
           restart. */
        runtime.shutdown_key_enabled = 1;
        runtime.shutdown_key_code = KEY_BACKSPACE;
        runtime.shutdown_key_modifiers = (1u << BLIT_MODIFIER_CTRL) |
            (1u << BLIT_MODIFIER_ALT);
        settings_load(&runtime);
        if (!settings_auxiliary_policy_valid(runtime.settings_document))
            diagnostic_log(&runtime, "warning",
                           "invalid_settings_auxiliary_displays",
                           "Stored auxiliary display bindings are invalid; they remain dormant until corrected through the settings API.");
        settings_apply_font(&runtime);
        settings_apply_server(&runtime);
        settings_apply_pointer(&runtime);
        settings_apply_effects(&runtime);
        settings_apply_hud(&runtime);
        settings_apply_login_at_boot(&runtime);
        settings_apply_keyboards(&runtime, 0);
        if (runtime.kms_async_pageflip)
            setenv("BLIT_KMS_ASYNC_PAGEFLIP", "1", 1);
        else
            unsetenv("BLIT_KMS_ASYNC_PAGEFLIP");
        setenv("BLIT_KMS_COMPOSITOR", runtime.kms_compositor_gles ? "gles" : "cpu", 1);
        gles_guard_start(&runtime);
        if (!runtime.settings_enabled)
            fprintf(stderr, "blit: BLIT_SETTINGS=ignore; starting from the "
                            "defaults and leaving %s alone\n",
                    runtime.settings_path);
    }
    snprintf(runtime.listener_bind, sizeof(runtime.listener_bind), "%s",
             bind_address);
    runtime.listener_port = port;
    {
        const char *command_allowlist = getenv("BLIT_COMMAND_ALLOWLIST");
        if (command_allowlist != NULL)
            snprintf(runtime.command_allowlist,
                     sizeof(runtime.command_allowlist), "%s",
                     command_allowlist);
    }
    if (!loop_wake_open()) {
        fprintf(stderr, "blit: cannot open the loop's wake-up pipe: %s\n", strerror(errno));
        return 1;
    }
    signal(SIGINT, stop_server);
    signal(SIGTERM, stop_server);
    signal(SIGPIPE, SIG_IGN);
    {
        struct sigaction ended;
        memset(&ended, 0, sizeof(ended));
        ended.sa_handler = child_ended;
        ended.sa_flags = SA_RESTART | SA_NOCLDSTOP;
        sigemptyset(&ended.sa_mask);
        sigaction(SIGCHLD, &ended, NULL);
    }
    blit_vt_set_wake(loop_wake);
    display_guard_start(&runtime);
    discover_displays(&runtime);
    display_layouts_materialize(&runtime, 0);
    apply_test_refresh_override(&runtime);
    if (getenv("BLIT_TEST_MODE") != NULL && strcmp(getenv("BLIT_TEST_MODE"), "1") == 0 &&
        getenv("BLIT_TEST_VT_SIGNALS") != NULL &&
        strcmp(getenv("BLIT_TEST_VT_SIGNALS"), "1") == 0)
        blit_vt_test_signals();
    /* Issue #69. After enumeration, because the attribution rule counts
       displays, and before the stored document is applied, because a stored
       brightness is refused on a display that has no backlight. */
    discover_backlights(&runtime);
    runtime.kms_inventory_revision = blit_kms_inventory_revision(runtime.kms);
    if (runtime.kms != NULL) {
        display_guard_set(&runtime, "outputs");
        /* Tests only: an output setup that hangs (Gitea #162). */
        if (getenv("BLIT_TEST_OUTPUTS_HANG_MS") != NULL && getenv("BLIT_TEST_MODE") != NULL &&
            strcmp(getenv("BLIT_TEST_MODE"), "1") == 0)
            usleep((useconds_t)atoi(getenv("BLIT_TEST_OUTPUTS_HANG_MS")) * 1000U);
        initialize_outputs(&runtime);
    }
    /* Issue #69. After the outputs exist, because a rotation drops the
       output's cached scene texture, and before the first frame, because that
       texture is sized from the display's logical rectangle. The document was
       read earlier -- it has to be, since a stored input setting is applied as
       a device enters the table and the boot scan is below -- so displays are
       the one stored section whose subjects do not exist yet when it loads.
       Stage 1 made this same mistake in the other direction. */
    settings_apply_displays(&runtime);
    discover_panes(&runtime);
    {
        BlitAuxiliaryBinding bindings[16];
        int count = 0;
        runtime.auxiliary_revision = 1;
        runtime.auxiliary_operation = 1;
        runtime.auxiliary_worker_binding = -1;
        if (settings_auxiliary_policy_parse(runtime.settings_document, bindings, &count)) {
            memcpy(runtime.auxiliary_bindings, bindings, (size_t)count * sizeof(*bindings));
            runtime.auxiliary_count = count;
        }
    }
    {
        /* One scan for all three kinds, the same one a hotplug runs.  Boot
           used to call three separate per-kind scans, each opening all 32
           paths; issue #16 is that cost landing on the event loop. */
        const char *mouse_device = getenv("BLIT_EVDEV_MOUSE");
        int input_index;
        if (mouse_device != NULL && mouse_device[0] != '\0')
            evdev_register_path(&runtime, mouse_device, 0);
        start_evdev_opener(&runtime);
        start_settings_writer(&runtime);
        scan_evdev_devices(&runtime, 0);
        scan_audio_devices(&runtime, 0);
        open_snd_watch(&runtime);
        if (runtime.evdev_mouse_count > 0)
            for (input_index = 0; input_index < runtime.evdev_mouse_count;
                 ++input_index)
                fprintf(stderr, "blit: evdev mouse[%d]=%s fd=%d\n",
                        input_index, runtime.evdev_mouse_paths[input_index],
                        runtime.evdev_mouse_fds[input_index]);
        else
            fprintf(stderr, "blit: no usable evdev mouse found\n");
        if (runtime.evdev_keyboard_count > 0)
            for (input_index = 0; input_index < runtime.evdev_keyboard_count;
                 ++input_index)
                fprintf(stderr, "blit: evdev keyboard[%d]=%s fd=%d\n",
                        input_index, runtime.evdev_keyboard_paths[input_index],
                        runtime.evdev_keyboard_fds[input_index]);
        else
            fprintf(stderr, "blit: no usable evdev keyboard found\n");
        if (runtime.evdev_gamepad_count > 0)
            for (input_index = 0; input_index < runtime.evdev_gamepad_count;
                 ++input_index)
                fprintf(stderr, "blit: evdev gamepad[%d]=%s fd=%d\n",
                        input_index, runtime.evdev_gamepad_paths[input_index],
                        runtime.evdev_gamepad_fds[input_index]);
        else
            fprintf(stderr, "blit: no usable evdev gamepad found\n");
        fprintf(stderr, "blit: evdev scan opened %llu paths\n",
                runtime.diagnostic_evdev_scan_opens);
    }
    open_evdev_watch(&runtime);
    runtime.evdev_rescan_requested = 0;
    reset_render_schedule(&runtime, monotonic_us());
    if (runtime.output_count > 0) {
        runtime.pointer_valid = 1;
        runtime.pointer_output = 0;
        runtime.pointer_x = runtime.displays[0].bounds.x +
            (runtime.displays[0].bounds.w > 0 ?
             runtime.displays[0].bounds.w / 2.0f : 0.0f);
        runtime.pointer_y = runtime.displays[0].bounds.y +
            (runtime.displays[0].bounds.h > 0 ?
             runtime.displays[0].bounds.h / 2.0f : 0.0f);
        runtime.pointer_dirty_outputs = runtime.pointer_output >= 0 &&
            runtime.pointer_output < 32 ?
                1U << runtime.pointer_output : 0;
        runtime.pointer_dirty = runtime.pointer_dirty_outputs != 0;
        runtime.render_pending = 1;
    }

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }
    fcntl(server_fd, F_SETFD, FD_CLOEXEC);
    if (fcntl(server_fd, F_SETFL, O_NONBLOCK) < 0) {
        perror("nonblocking listener");
        close(server_fd);
        return 1;
    }
    {
        int reuse = 1;
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    }
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    if (inet_pton(AF_INET, bind_address, &address.sin_addr) != 1) {
        fprintf(stderr, "invalid BLIT_BIND_ADDRESS: %s\n", bind_address);
        close(server_fd);
        return 2;
    }
    address.sin_port = htons((unsigned short)port);
    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(server_fd, 16) < 0) {
        perror("bind/listen");
        close(server_fd);
        return 1;
    }
    printf("blit gateway listening on %s TCP port %d (%d display(s))\n",
           bind_address, port, runtime.display_count);
    fflush(stdout);
    announce_update_ready();
    runtime.console_input_since_us = monotonic_us();

    /* ADR 0245 phase 2c: the system sources, read once the settings are
       in, on the worker like any import (nobody waits for this one). */
    glyph_rescan_request(&runtime, -1, 0, NULL);
    while (blit_running) {
        /* ADR 0245 phase 2c: a rescan asked for while the store was held
           starts once it is free, however it came free (an import's
           answer, or an upload cut short or timed out). */
        if (!blit_glyph_store.importing) glyph_rescan_begin_pending(&runtime);
        int max_fd = server_fd;
        int ready;
        int mouse_ready = 0;
        int keyboard_ready = 0;
        int gamepad_ready = 0;
        int kms_ready = 0;
        int kms_fd = blit_kms_fd(runtime.kms);
        int i;
        fd_set readable;
        fd_set writable;
        struct timeval timeout;
        int wait_ms;
        uint64_t now;
        uint32_t output_mask;
        int pending_before_events;
        uint64_t select_started_us;
        uint64_t loop_started_us;

        service_native_console(&runtime);
        if (!blit_running) break;

        ++runtime.diagnostic_loop_iterations;
        loop_started_us = monotonic_us();
        if (runtime.diagnostic_loop_window_started_us == 0)
            runtime.diagnostic_loop_window_started_us = loop_started_us;
        if (runtime.diagnostic_last_loop_us != 0) {
            /* Time the loop was busy, not asleep in select(): how long a key
               could have waited. */
            double gap = (double)(loop_started_us -
                                  runtime.diagnostic_last_loop_us) / 1000.0 -
                runtime.diagnostic_last_select_ms;
            if (gap < 0.0) gap = 0.0;
            runtime.diagnostic_last_loop_gap_ms = gap;
            if (gap > runtime.diagnostic_max_loop_gap_ms)
                runtime.diagnostic_max_loop_gap_ms = gap;
            if (gap > runtime.diagnostic_loop_window_current_max_gap_ms)
                runtime.diagnostic_loop_window_current_max_gap_ms = gap;
            {
                /* The waiting that is in the gap: not that in select(),
                   whose time the gap has left out already. */
                double own = gap - ((double)(own_time_waited_us() - runtime.own.loop) -
                                    (double)(runtime.own.select_to - runtime.own.select_from)) / 1000.0;
                if (own > gap) own = gap;
                if (own < 0.0) own = 0.0;
                if (own > runtime.own.max_loop_ms) runtime.own.max_loop_ms = own;
                if (own > runtime.own.window_loop_ms) runtime.own.window_loop_ms = own;
            }
        }
        runtime.diagnostic_last_loop_us = loop_started_us;
        runtime.own.loop = own_time_waited_us();
        if (loop_started_us >= runtime.diagnostic_loop_window_started_us &&
            loop_started_us - runtime.diagnostic_loop_window_started_us >=
                500000ULL) {
            runtime.diagnostic_loop_window_ms =
                (loop_started_us - runtime.diagnostic_loop_window_started_us) /
                1000ULL;
            ++runtime.diagnostic_loop_window_sequence;
            runtime.diagnostic_loop_window_max_gap_ms =
                runtime.diagnostic_loop_window_current_max_gap_ms;
            runtime.diagnostic_loop_window_current_max_gap_ms = 0.0;
            runtime.own.loop_ms = runtime.own.window_loop_ms;
            runtime.own.window_loop_ms = 0.0;
            runtime.diagnostic_loop_window_started_us = loop_started_us;
        }

        reconnect_audio_devices(&runtime);
        {
            uint64_t evdev_scan_waited = own_time_waited_us();
            uint64_t evdev_scan_us = monotonic_us();
            double own;
            reconnect_evdev_devices(&runtime);
            evdev_scan_us = monotonic_us() - evdev_scan_us;
            runtime.diagnostic_last_evdev_scan_ms = (double)evdev_scan_us / 1000.0;
            own = (double)own_time_us(evdev_scan_us, evdev_scan_waited, own_time_waited_us()) / 1000.0;
            if (own > runtime.own.max_evdev_scan_ms) runtime.own.max_evdev_scan_ms = own;
            if (runtime.diagnostic_last_evdev_scan_ms >
                runtime.diagnostic_max_evdev_scan_ms)
                runtime.diagnostic_max_evdev_scan_ms =
                    runtime.diagnostic_last_evdev_scan_ms;
        }
        for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
            refresh_session_state(&runtime, &runtime.sessions[i]);
        service_login_manager(&runtime, monotonic_us());
        service_login_desktop(&runtime, monotonic_us());
        service_native_join_lifetimes(&runtime, monotonic_us());
        service_auxiliary_displays(&runtime, monotonic_us());

        service_pointer_lock(&runtime);
        service_graphics_trace(&runtime);
        if (mouse_motion_wait_ms(&runtime, monotonic_us()) == 0)
            flush_mouse_motion(&runtime);
        pending_before_events = runtime.render_pending;
        now = monotonic_us();
        for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
            BlitHttpClient *client = &runtime.http_clients[i];
            if (!client->used)
                continue;
            if (client->update_installing) {
                if (now > runtime.update_helper_deadline_us)
                    finish_update_install(&runtime, 0,
                        "the root update helper did not answer within 900 s; "
                        "dpkg may still be running (see GET /v1/control/update/status)");
                continue;
            }
            /* Gitea #216: its import runs on the worker; it answers. */
            if (client->glyph_waiting) continue;
            if (client->glyph_active) {
                /* ADR 0245: an upload that stops is dropped, with its
                   staging directory. */
                if (now > client->glyph_last_progress_us &&
                    now - client->glyph_last_progress_us > BLIT_UPDATE_IDLE_TIMEOUT_US)
                    remove_http_client(&runtime, i);
                continue;
            }
            if (client->update_fd >= 0) {
                if (now > client->update_last_progress_us &&
                    now - client->update_last_progress_us >
                        BLIT_UPDATE_IDLE_TIMEOUT_US) {
                    snprintf(runtime.update_state,
                             sizeof(runtime.update_state), "failed");
                    snprintf(runtime.update_detail,
                             sizeof(runtime.update_detail),
                             "update upload idle timeout");
                    remove_http_client(&runtime, i);
                }
                continue;
            }
            /* ADR 0189: a request waiting for a durable save waits longer
               than an idle client, then is told it could not be confirmed. */
            if (client->settings_wait != 0) {
                if (now > client->accepted_us &&
                    now - client->accepted_us > 30000000ULL) {
                    send_problem(client->fd, 503, "Service Unavailable", "settings_write_failed",
                                 "The durable save was not confirmed within 30 s; it may still complete. Inspect GET /v1/settings storage state.");
                    client->settings_wait = 0;
                    remove_http_client(&runtime, i);
                }
                continue;
            }
            /* Gitea #217: a lingering client's time is its own. */
            if (client->lingering) {
                if (now > client->linger_until_us) remove_http_client(&runtime, i);
                continue;
            }
            /* SR-17: a header block has BLIT_HTTP_HEADER_DEADLINE_US to
               arrive; a request being read, 5 s. */
            if (now > client->accepted_us &&
                now - client->accepted_us >
                    (client->admitted ? 5000000ULL : BLIT_HTTP_HEADER_DEADLINE_US))
                remove_http_client(&runtime, i);
        }
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        FD_SET(server_fd, &readable);
        frame_select(&runtime, &readable, &max_fd);
        for (i = 0; i < runtime.evdev_mouse_count; ++i) {
            int input_fd = runtime.evdev_mouse_fds[i];
            if (input_fd < 0) continue;
            FD_SET(input_fd, &readable);
            if (input_fd > max_fd) max_fd = input_fd;
        }
        for (i = 0; i < runtime.evdev_keyboard_count; ++i) {
            int input_fd = runtime.evdev_keyboard_fds[i];
            if (input_fd < 0) continue;
            FD_SET(input_fd, &readable);
            if (input_fd > max_fd) max_fd = input_fd;
        }
        for (i = 0; i < runtime.evdev_gamepad_count; ++i) {
            int input_fd = runtime.evdev_gamepad_fds[i];
            if (input_fd < 0) continue;
            FD_SET(input_fd, &readable);
            if (input_fd > max_fd) max_fd = input_fd;
        }
        if (runtime.evdev_watch_fd >= 0) {
            FD_SET(runtime.evdev_watch_fd, &readable);
            if (runtime.evdev_watch_fd > max_fd)
                max_fd = runtime.evdev_watch_fd;
        }
        if (runtime.snd_watch_fd >= 0) {
            FD_SET(runtime.snd_watch_fd, &readable);
            if (runtime.snd_watch_fd > max_fd)
                max_fd = runtime.snd_watch_fd;
        }
        FD_SET(loop_wake_pipe[0], &readable);
        if (loop_wake_pipe[0] > max_fd) max_fd = loop_wake_pipe[0];
        for (i = 0; i < BLIT_MAX_STREAMS; ++i) {
            if (runtime.streams[i].used) {
                FD_SET(runtime.streams[i].fd, &readable);
                if (runtime.streams[i].fd > max_fd)
                    max_fd = runtime.streams[i].fd;
            }
        }
        if (runtime.update_helper_fd >= 0) {
            FD_SET(runtime.update_helper_fd, &readable);
            if (runtime.update_helper_fd > max_fd)
                max_fd = runtime.update_helper_fd;
        }
        for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
            /* A client waiting for its install or its glyph import is not
               read: its request is done, and its answer comes from the
               helper or the import's worker. */
            if (runtime.http_clients[i].used &&
                !runtime.http_clients[i].update_installing &&
                !runtime.http_clients[i].glyph_waiting) {
                FD_SET(runtime.http_clients[i].fd, &readable);
                if (runtime.http_clients[i].response_body != NULL)
                    FD_SET(runtime.http_clients[i].fd, &writable);
                if (runtime.http_clients[i].fd > max_fd)
                    max_fd = runtime.http_clients[i].fd;
            }
        }
        for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
            if (runtime.sessions[i].used && runtime.sessions[i].login_identity_fd >= 0) {
                FD_SET(runtime.sessions[i].login_identity_fd, &readable);
                if (runtime.sessions[i].login_identity_fd > max_fd)
                    max_fd = runtime.sessions[i].login_identity_fd;
            }
            if (runtime.sessions[i].used && runtime.sessions[i].pty_fd >= 0) {
                FD_SET(runtime.sessions[i].pty_fd, &readable);
                if (runtime.sessions[i].pty_fd > max_fd)
                    max_fd = runtime.sessions[i].pty_fd;
            }
        }
        if (runtime.login_observer_fd >= 0) {
            FD_SET(runtime.login_observer_fd, &readable);
            if (runtime.login_observer_fd > max_fd) max_fd = runtime.login_observer_fd;
        }
        if (kms_fd >= 0) {
            FD_SET(kms_fd, &readable);
            if (kms_fd > max_fd) max_fd = kms_fd;
        }
        now = monotonic_us();
        service_attach_reasserts(&runtime, now);
        service_unpainted_desktops(&runtime, now);
        /* When an output stopped having a session on it, so the health
           document can distinguish "nothing yet" from "nothing for a while".
           Counted here rather than in the diagnostics builder, because a
           document is read on request and this is a clock. */
        {
            int output_index;
            int idle = 0;
            for (output_index = 0; output_index < runtime.output_count;
                 ++output_index) {
                int occupied = 0;
                int session_index;
                char display_id[128];
                snprintf(display_id, sizeof(display_id), "display-%llu",
                         runtime.outputs[output_index].display_id);
                for (session_index = 0; session_index < BLIT_MAX_SESSIONS;
                     ++session_index) {
                    BlitSession *session = &runtime.sessions[session_index];
                    if (!session->used)
                        continue;
                    if (session->display_id[0] == '\0' ?
                            output_index == 0 :
                            strcmp(session->display_id, display_id) == 0) {
                        occupied = 1;
                        break;
                    }
                }
                if (!occupied)
                    idle = 1;
            }
            if (!idle)
                runtime.outputs_idle_since_us = 0;
            else if (runtime.outputs_idle_since_us == 0)
                runtime.outputs_idle_since_us = now;
        }
        service_middle_button_deadlines(&runtime, now);
        wait_ms = blit_vt_active() ? render_wait_ms(&runtime, now) : BLIT_IDLE_WAIT_MS;
        {
            int observer_wait = login_observer_wait_ms(&runtime, now);
            if (observer_wait >= 0 && observer_wait < wait_ms)
                wait_ms = observer_wait;
        }
        {
            int middle_wait = middle_button_wait_ms(&runtime, now);
            if (middle_wait >= 0 && middle_wait < wait_ms)
                wait_ms = middle_wait;
        }
        /* A held motion report is a deadline like the ones below: on a
           pointer that has stopped, nothing else would wake the loop to send
           where it stopped. */
        {
            int motion_wait = mouse_motion_wait_ms(&runtime, now);
            if (motion_wait >= 0 && motion_wait < wait_ms)
                wait_ms = motion_wait;
        }
        for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
            BlitSession *session = &runtime.sessions[i];
            if (session->used && session->native_retire_due_us != 0 && wait_ms > 10)
                wait_ms = 10;
            if (session->used && session->attach_reassert_pending &&
                session->attach_reassert_due_us > now) {
                uint64_t remaining_us = session->attach_reassert_due_us - now;
                int reassert_wait_ms = (int)((remaining_us + 999ULL) / 1000ULL);
                if (reassert_wait_ms < wait_ms)
                    wait_ms = reassert_wait_ms;
            }
        }
        /* A settings write that is still coalescing is a deadline, the same
           shape as the attach reassert above, and it has to clamp the wait
           for the same reason: the loop is otherwise entirely event-driven,
           so on a quiet server nothing would wake it and an accepted write
           would sit in memory indefinitely. Found by a gate that configured a
           device, stopped talking to the server, and waited for the document
           to appear (ADR 0067). */
        if (runtime.settings_dirty) {
            uint64_t elapsed_us = now - runtime.settings_dirty_us;
            int flush_wait_ms = elapsed_us >= (uint64_t)BLIT_SETTINGS_FLUSH_US ?
                0 : (int)((BLIT_SETTINGS_FLUSH_US - elapsed_us + 999ULL) /
                          1000ULL);
            if (flush_wait_ms < wait_ms)
                wait_ms = flush_wait_ms;
        }
        /* The resettle look after a device-node burst is a deadline of the
           same shape, and needs the same clamp for the same reason: the one
           thing that must still happen after the last inotify event is the
           scan that retires whatever the burst's own scan caught half-removed
           (issue #72 follow-on). A hotplug is exactly when the loop has no
           other reason to wake. */
        {
            /* A held tap is let go at its deadline (ADR 0193). */
            int touchpad_wait_ms = touchpad_deadline_wait_ms(&runtime, now);
            if (touchpad_wait_ms >= 0 && touchpad_wait_ms < wait_ms)
                wait_ms = touchpad_wait_ms;
        }
        if (runtime.evdev_resettle_us != 0) {
            int resettle_wait_ms = now >= runtime.evdev_resettle_us ? 0 :
                (int)((runtime.evdev_resettle_us - now + 999ULL) / 1000ULL);
            if (resettle_wait_ms < wait_ms)
                wait_ms = resettle_wait_ms;
        }
        /* A bounded stream service turn may leave complete WebSocket
           messages in Blit's user-space receive buffer after the kernel socket
           itself becomes readable=false. Do not sleep for the idle timeout or
           wait for a new kernel edge in that state; service the buffered work
           on the next loop after presentation. */
        for (i = 0; i < BLIT_MAX_STREAMS; ++i)
            if (runtime.streams[i].used && runtime.streams[i].receive_length > 0) {
                wait_ms = 0;
                break;
            }
        timeout.tv_sec = wait_ms / 1000;
        timeout.tv_usec = (wait_ms % 1000) * 1000;
        runtime.own.select_from = own_time_waited_us();
        select_started_us = monotonic_us();
        blit_vt_phase("select: waiting for events");
        ready = select(max_fd + 1, &readable, &writable, NULL, &timeout);
        runtime.diagnostic_last_select_ms =
            (double)(monotonic_us() - select_started_us) / 1000.0;
        runtime.own.select_to = own_time_waited_us();
        if (runtime.diagnostic_last_select_ms >
            runtime.diagnostic_max_select_ms)
            runtime.diagnostic_max_select_ms =
                runtime.diagnostic_last_select_ms;
        blit_vt_phase("loop: after select");
        loop_wake_drain();
        service_native_console(&runtime);
        if (!blit_running) break;
        service_touchpad_deadlines(&runtime, monotonic_us());
        service_middle_button_deadlines(&runtime, monotonic_us());
        if (kms_fd >= 0 && ready > 0 && FD_ISSET(kms_fd, &readable))
            kms_ready = 1;
        if (runtime.kms != NULL) {
            int serviced;
            blit_vt_phase("kms: flip events and presentation");
            serviced = blit_kms_service(runtime.kms, kms_ready);
            if (serviced < 0)
                fprintf(stderr, "blit: KMS event service failed\n");
            else if (serviced > 0) {
                service_kms_presentation_change(&runtime, monotonic_us());
            }
        }
        if (runtime.evdev_watch_fd >= 0 && ready > 0 &&
            FD_ISSET(runtime.evdev_watch_fd, &readable))
            service_evdev_watch(&runtime);
        if (runtime.snd_watch_fd >= 0 && ready > 0 &&
            FD_ISSET(runtime.snd_watch_fd, &readable))
            service_snd_watch(&runtime);
        /* Unconditional, not gated on the pipe being readable: a result can
           land between the drain and the select, and the queue is cheap to
           check. The pipe is what stops select() sleeping through one. */
        service_evdev_opener(&runtime, 1);
        blit_vt_phase("settings: flush");
        settings_flush(&runtime, 0);
        blit_vt_phase("input, sessions and API");
        if (ready > 0 && FD_ISSET(server_fd, &readable)) {
            if (!accept_http_clients(&runtime, server_fd))
                break;
        }
        if (ready > 0)
            frame_service(&runtime, &readable);
        frame_expire_hellos(&runtime, monotonic_us());
        frame_expire_placements(&runtime, monotonic_us());
        frame_dmabuf_reconcile(&runtime);
        frame_input_reconcile(&runtime);
        if (ready > 0) {
            for (i = 0; i < runtime.evdev_mouse_count; ++i)
                if (runtime.evdev_mouse_fds[i] >= 0 &&
                    FD_ISSET(runtime.evdev_mouse_fds[i], &readable))
                    mouse_ready = 1;
            for (i = 0; i < runtime.evdev_keyboard_count; ++i)
                if (runtime.evdev_keyboard_fds[i] >= 0 &&
                    FD_ISSET(runtime.evdev_keyboard_fds[i], &readable))
                    keyboard_ready = 1;
            for (i = 0; i < runtime.evdev_gamepad_count; ++i)
                if (runtime.evdev_gamepad_fds[i] >= 0 &&
                    FD_ISSET(runtime.evdev_gamepad_fds[i], &readable))
                    gamepad_ready = 1;
            if (keyboard_ready)
                service_evdev_keyboard(&runtime);
            if (mouse_ready)
                service_evdev_mouse(&runtime);
            if (gamepad_ready)
                service_evdev_gamepad(&runtime);
            for (i = 0; i < BLIT_MAX_STREAMS; ++i) {
                if (runtime.streams[i].used &&
                    FD_ISSET(runtime.streams[i].fd, &readable)) {
                    service_stream(&runtime, runtime.streams[i].fd);
                }
            }
            for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
                if (runtime.sessions[i].used && runtime.sessions[i].login_identity_fd >= 0 &&
                    FD_ISSET(runtime.sessions[i].login_identity_fd, &readable))
                    service_login_identity(&runtime.sessions[i]);
                if (runtime.sessions[i].used && runtime.sessions[i].pty_fd >= 0 &&
                    FD_ISSET(runtime.sessions[i].pty_fd, &readable))
                    service_session_output(&runtime, runtime.sessions[i].pty_fd);
            }
            if (runtime.update_helper_fd >= 0 &&
                FD_ISSET(runtime.update_helper_fd, &readable))
                service_update_helper(&runtime);
            for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
                if (runtime.http_clients[i].used &&
                    !runtime.http_clients[i].update_installing &&
                    !runtime.http_clients[i].glyph_waiting &&
                    FD_ISSET(runtime.http_clients[i].fd, &readable))
                    service_http_client(&runtime, i);
            }
            for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
                if (runtime.http_clients[i].used &&
                    runtime.http_clients[i].response_body != NULL &&
                    FD_ISSET(runtime.http_clients[i].fd, &writable))
                    service_http_response(&runtime, i);
            }
        }
        /* Outside the ready-only block: the wake of a worker that ends just as
           select() times out is drained above, and nothing says it again. The
           import's client then waited until something else happened. */
        service_glyph_import(&runtime);
        /* User-space stream data remains actionable even when select() timed
           out because the kernel socket was already drained. Service it
           outside the ready-only block so bounded stream batches cannot spin
           without making progress. */
        for (i = 0; i < BLIT_MAX_STREAMS; ++i)
            if (runtime.streams[i].used && runtime.streams[i].receive_length > 0)
                service_stream(&runtime, runtime.streams[i].fd);
        serve_screenshots(&runtime, 1);
        now = monotonic_us();
        /* Rephase only after a genuinely idle interval.  Resetting the phase
           for every new event made a moving Hibr window present at producer
           cadence (often several hundred Hz) instead of coalescing updates to
           each output's refresh deadline. */
        if (!pending_before_events && runtime.render_pending)
            rephase_idle_render_schedule(&runtime, now);
        service_hibr_frame_barriers(&runtime, now);
        update_pointer_shape(&runtime);
        gles_guard_check(&runtime);
        display_guard_check(&runtime);
        display_mode_trial_check(&runtime);
        {
            /* A quiet window holds every output; a barrier, its own. */
            uint32_t held = now < runtime.terminal_frame_quiet_until_us ?
                all_output_mask(&runtime) : hibr_frame_barrier_held(&runtime, now);
            kms_check_slots(&runtime, now, held);
            effects_animation_tick(&runtime, now);
            pointer_shake_tick(&runtime, now);
            pointer_spin_tick(&runtime, now);
            recent_tick(&runtime, now);
            update_tick(&runtime, now);
            hibr_identity_refresh(&runtime, now);
            hud_reconcile(&runtime);
            frame_display_rate_notify(&runtime);
            hud_tick(&runtime, now);
            if (blit_vt_active() && runtime.render_pending &&
                (output_mask = due_output_mask(&runtime, now)) != 0) {
                /* A held output may present only the pointer, over its
                   held scene. (Animation ticks never fire inside a hold.) */
                output_mask &= ~held | runtime.pointer_dirty_outputs;
            } else {
                output_mask = 0;
            }
            if (output_mask != 0) {
                uint32_t scene = output_mask & ~held;
                blit_vt_phase("render: compose and present outputs");
                blit_kms_request_animation(runtime.kms, runtime.animation_due & output_mask);
                runtime.animation_due &= ~output_mask;
                if (scene != 0)
                    render_current_surfaces(&runtime, scene, 0);
                if (output_mask & held)
                    render_current_surfaces(&runtime, output_mask & held, 1);
                for (i = 0; i < runtime.output_count && i < BLIT_MAX_DISPLAYS; ++i) {
                    int display_index = display_index_for_output(&runtime, i);
                    BlitKmsDisplayInfo kms_info;
                    if (!(output_mask & (1U << i)) || display_index < 0 ||
                        blit_kms_display_info(runtime.kms, display_index, &kms_info) != 0)
                        continue;
                    /* Only a real present counts: an unchanged output is
                       not presented, and must not hold the clock back. */
                    if (kms_info.present_calls != runtime.output_present_calls[i]) {
                        runtime.output_present_calls[i] = kms_info.present_calls;
                        runtime.output_presented_us[i] = now;
                        recent_note_present(&runtime, i, &kms_info);
                    }
                }
                blit_vt_phase("loop: after render");
                if (now >= runtime.terminal_frame_quiet_until_us)
                    runtime.terminal_frame_quiet_until_us = 0;
                advance_render_schedule(&runtime, now, output_mask);
                expire_pixel_frame_pending(&runtime, monotonic_us());
                runtime.render_pending = render_work_remains(&runtime);
                runtime.render_last_us = now;
            }
        }
        serve_screenshots(&runtime, 0);
    }
    close(server_fd);
    if (runtime.evdev_watch_fd >= 0)
        close(runtime.evdev_watch_fd);
    if (runtime.snd_watch_fd >= 0)
        close(runtime.snd_watch_fd);
    if (runtime.opener_running) {
        pthread_mutex_lock(&runtime.opener_lock);
        runtime.opener_running = 0;
        pthread_cond_signal(&runtime.opener_wake);
        pthread_mutex_unlock(&runtime.opener_lock);
        pthread_join(runtime.opener_thread, NULL);
    }
    stop_sessions(&runtime);
    {
        int input_index;
        for (input_index = 0; input_index < runtime.evdev_mouse_count;
             ++input_index)
            if (runtime.evdev_mouse_fds[input_index] >= 0)
                close(runtime.evdev_mouse_fds[input_index]);
        for (input_index = 0; input_index < runtime.evdev_keyboard_count;
             ++input_index)
            if (runtime.evdev_keyboard_fds[input_index] >= 0)
                close(runtime.evdev_keyboard_fds[input_index]);
        for (input_index = 0; input_index < runtime.evdev_gamepad_count;
             ++input_index)
            if (runtime.evdev_gamepad_fds[input_index] >= 0)
                close(runtime.evdev_gamepad_fds[input_index]);
    }
    /* The settings flush, forced. This is one place rather than three because
       issue #63 made the exit paths converge: the API restart's exec, the
       update install's exit and SIGTERM all return through here. A write
       accepted inside the coalescing window must still reach the disk, and a
       restart is exactly when it would not. */
    glyph_import_wait();
    settings_flush_final(&runtime);
    destroy_outputs(&runtime);
    /* The start guard is for a crash. A start stopped in order before its
       hold was over -- an update, a restart, a stop -- tore its outputs down
       and is no evidence against GLES: it must not cost the next start the
       GPU. */
    if (runtime.gles_guard_active) unlink(runtime.gles_guard_path);
    /* The same for the display start's marker (Gitea #162): a stop in order
       is not a start that hung. */
    if (runtime.display_guard_active) unlink(runtime.display_guard_path);
    /* ADR 0167: the sessions' empty log directories, on every orderly exit
       (a stop, a restart, an update). */
    {
        int k;
        for (k = 0; k < BLIT_MAX_SESSIONS; ++k)
            if (runtime.sessions[k].used && runtime.sessions[k].hibr_log_dir[0] != '\0')
                rmdir(runtime.sessions[k].hibr_log_dir);
    }
    blit_font_free(&runtime.font);
    blit_font_free(&runtime.hud_font);
    {
        int panel;
        for (panel = 0; panel < BLIT_MAX_DISPLAYS; ++panel)
            free(runtime.hud_panels[panel].rgba);
    }
    blit_vt_close();
    if (blit_restart_requested) {
        restart_server_process(&runtime);
        fprintf(stderr, "blit: restart failed: %s\n", strerror(errno));
        return 1;
    }
    if (blit_update_exit_requested) {
        fprintf(stderr, "blit: package installed; exiting for the unit "
                        "restart\n");
        return 1;
    }
    return 0;
}
