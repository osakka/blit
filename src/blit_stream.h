#ifndef BLIT_STREAM_H
#define BLIT_STREAM_H

/* Ending sessions, a session's output, and the WebSocket event stream.
   Part of blit_server.c (ADR 0248). */

/* Stop a PTY process group without allowing a misbehaving child to wedge the
   gateway.  Hibr may keep descendants alive after SIGTERM, so a blocking
   waitpid here would make DELETE, SIGINT, and SIGTERM unable to return. */
static int terminate_session_process(pid_t process_id)
{
    int status;
    pid_t result;
    uint64_t deadline;

    if (process_id <= 0)
        return 1;
    if (kill(-process_id, SIGTERM) < 0)
        kill(process_id, SIGTERM);
    deadline = monotonic_us() + 100000;
    for (;;) {
        result = waitpid(process_id, &status, WNOHANG);
        if (result == process_id)
            return 1;
        if (result < 0 && (errno == ECHILD || errno == ESRCH))
            return 1;
        if (monotonic_us() >= deadline)
            break;
        usleep(10000);
    }

    if (kill(-process_id, SIGKILL) < 0)
        kill(process_id, SIGKILL);
    deadline = monotonic_us() + 500000;
    for (;;) {
        result = waitpid(process_id, &status, WNOHANG);
        if (result == process_id)
            return 1;
        if (result < 0 && (errno == ECHILD || errno == ESRCH))
            return 1;
        if (monotonic_us() >= deadline)
            break;
        usleep(10000);
    }
    fprintf(stderr, "blit: warning: process %ld did not reap after SIGKILL\n",
            (long)process_id);
    return 0;
}

static void stop_sessions(BlitRuntime *runtime)
{
    int i;
    cancel_login_observer(runtime);
    cancel_auxiliary_worker(runtime);

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        if (!session->used)
            continue;
        refresh_session_state(runtime, session);
        if (strcmp(session->state, "running") == 0) {
            terminate_session_process(session->process_id);
            snprintf(session->state, sizeof(session->state), "stopped");
        }
        if (session->pty_fd >= 0)
            close(session->pty_fd);
        session->pty_fd = -1;
        if (session->login_identity_fd >= 0)
            close(session->login_identity_fd);
        session->login_identity_fd = -1;
    }
}

#define BLIT_CAPTURE_MAX_BYTES (2U * 1024U * 1024U)
#define BLIT_CAPTURE_MAX_READS 8192U

static void session_capture_free(BlitSession *session)
{
    free(session->capture);
    free(session->capture_index);
    session->capture = NULL;
    session->capture_index = NULL;
    session->capture_length = session->capture_capacity = 0;
    session->capture_reads = 0;
    session->capture_started_us = session->capture_until_us = 0;
    session->capture_truncated = 0;
}

/* The bytes of one PTY read, appended while the capture is armed. */
static void session_capture_append(BlitSession *session, const unsigned char *bytes,
                                   size_t length)
{
    uint64_t now;
    size_t room;
    if (session->capture == NULL || length == 0) return;
    now = monotonic_us();
    if (now > session->capture_until_us) return;
    room = session->capture_capacity - session->capture_length;
    if (length > room || session->capture_reads >= BLIT_CAPTURE_MAX_READS) {
        session->capture_truncated = 1;
        if (session->capture_reads >= BLIT_CAPTURE_MAX_READS) return;
        length = room;
        if (length == 0) return;
    }
    session->capture_index[session->capture_reads][0] = (unsigned)session->capture_length;
    session->capture_index[session->capture_reads][1] =
        (unsigned)((now - session->capture_started_us) / 1000ULL);
    ++session->capture_reads;
    memcpy(session->capture + session->capture_length, bytes, length);
    session->capture_length += length;
}

static void destroy_session(BlitRuntime *runtime, BlitSession *session)
{
    BlitSurface *surface = find_surface_id(runtime, session->id);
    session_capture_free(session);
    terminal_string_reset(session);
    int had_pane = session->pane_id[0] != '\0';
    char target_id[128];
    int i;

    snprintf(target_id, sizeof(target_id), "session-%llu", session->id);

    if (session->login_manager && runtime->login_session_id == session->id) {
        cancel_login_observer(runtime);
        runtime->login_session_id = 0;
    }

    refresh_session_state(runtime, session);
    if (strcmp(session->state, "running") == 0) {
        terminate_session_process(session->process_id);
    }
    if (session->pty_fd >= 0)
        close(session->pty_fd);
    if (session->login_identity_fd >= 0)
        close(session->login_identity_fd);
    disable_input_routes_for_target(runtime, target_id);
    remove_session_streams(runtime, target_id);
    /* A replacement session must not present pixels from the stopped one
       (notably a stale wallpaper or Kitty image): every output redraws. */
    for (i = 0; i < runtime->output_count; ++i)
        runtime->outputs[i].initialized = 0;
    if (surface != NULL) {
        terminal_scrollback_release(surface);
        surface_grid_release(surface);
        blit_graphics_scene_free(&surface->graphics_presented);
        blit_graphics_scene_free(&surface->graphics_prepared);
        free(surface->blink_shown);
        memset(surface, 0, sizeof(*surface));
        for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
            if (runtime->surfaces[i] == surface) {
                free(surface);
                runtime->surfaces[i] = NULL;
                break;
            }
        }
    }
    for (i = 0; i < session->graphics_count; ++i) {
        if (session->graphics[i]->used) {
            ++graphics_ledger.images_freed;
            graphics_ledger_note(session, BLIT_LEDGER_RESET,
                                 session->graphics[i]->id, 0, NULL,
                                 (unsigned long long)session->graphics[i]->bytes,
                                 "session-ended");
        }
    }
    graphics_session_release(session);
    graphics_image_release(&session->terminal_kitty_stage);
    if (session->focused)
        session->focused = 0;
    /* ADR 0167: its log directory goes with it, unless a log was written. */
    if (session->hibr_log_dir[0] != '\0')
        rmdir(session->hibr_log_dir);
    memset(session, 0, sizeof(*session));
    if (runtime->session_count > 0)
        --runtime->session_count;
    if (had_pane)
        ++runtime->topology_revision;
    for (i = 0; i < runtime->output_count; ++i)
        runtime->outputs[i].initialized = 0;
    runtime->render_pending = 1;
}

/* Minimal SHA-1 implementation for the WebSocket opening handshake. */
typedef struct {
    uint32_t h[5];
    uint64_t length;
    unsigned char block[64];
    size_t used;
} Sha1;

static uint32_t left_rotate(uint32_t value, unsigned int bits)
{
    return (value << bits) | (value >> (32 - bits));
}

static void sha1_block(Sha1 *sha, const unsigned char *block)
{
    uint32_t w[80];
    uint32_t a, b, c, d, e, f, k, temp;
    int i;

    for (i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    }
    for (i = 16; i < 80; ++i)
        w[i] = left_rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    a = sha->h[0]; b = sha->h[1]; c = sha->h[2];
    d = sha->h[3]; e = sha->h[4];
    for (i = 0; i < 80; ++i) {
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5a827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        temp = left_rotate(a, 5) + f + e + k + w[i];
        e = d; d = c; c = left_rotate(b, 30); b = a; a = temp;
    }
    sha->h[0] += a; sha->h[1] += b; sha->h[2] += c;
    sha->h[3] += d; sha->h[4] += e;
}

static void sha1_init(Sha1 *sha)
{
    sha->h[0] = 0x67452301; sha->h[1] = 0xefcdab89;
    sha->h[2] = 0x98badcfe; sha->h[3] = 0x10325476;
    sha->h[4] = 0xc3d2e1f0; sha->length = 0; sha->used = 0;
}

static void sha1_update(Sha1 *sha, const unsigned char *data, size_t length)
{
    while (length > 0) {
        size_t copy = 64 - sha->used;
        if (copy > length) copy = length;
        memcpy(sha->block + sha->used, data, copy);
        sha->used += copy; data += copy; length -= copy;
        sha->length += (uint64_t)copy * 8;
        if (sha->used == 64) {
            sha1_block(sha, sha->block);
            sha->used = 0;
        }
    }
}

static void sha1_final(Sha1 *sha, unsigned char digest[20])
{
    uint64_t bit_length = sha->length;
    int i;
    unsigned char pad = 0x80;
    unsigned char zero = 0;

    sha1_update(sha, &pad, 1);
    while (sha->used != 56)
        sha1_update(sha, &zero, 1);
    for (i = 7; i >= 0; --i) {
        unsigned char byte = (unsigned char)(bit_length >> (i * 8));
        sha1_update(sha, &byte, 1);
    }
    for (i = 0; i < 5; ++i) {
        digest[i * 4] = (unsigned char)(sha->h[i] >> 24);
        digest[i * 4 + 1] = (unsigned char)(sha->h[i] >> 16);
        digest[i * 4 + 2] = (unsigned char)(sha->h[i] >> 8);
        digest[i * 4 + 3] = (unsigned char)sha->h[i];
    }
}

static void base64_encode(const unsigned char *input, size_t length,
                          char *output, size_t capacity)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, out = 0;

    /* Padding follows how many bytes the group really has: one gives two
       '=', two give one, three none. (It was computed from the index after
       reading, which put '=' in place of a full last group's final
       character; only the 20-byte WebSocket key, ending in two bytes, used
       it until the output capture.) */
    while (i < length && out + 4 < capacity) {
        size_t have = length - i >= 3 ? 3 : length - i;
        unsigned int a = input[i];
        unsigned int b = have > 1 ? input[i + 1] : 0;
        unsigned int c = have > 2 ? input[i + 2] : 0;
        i += have;
        output[out++] = alphabet[(a >> 2) & 63];
        output[out++] = alphabet[((a << 4) | (b >> 4)) & 63];
        output[out++] = have > 1 ? alphabet[((b << 2) | (c >> 6)) & 63] : '=';
        output[out++] = have > 2 ? alphabet[c & 63] : '=';
    }
    output[out] = '\0';
}

static int websocket_accept(const char *request, char *accept, size_t capacity)
{
    char combined[256];
    unsigned char digest[20];
    Sha1 sha;
    size_t length;

    if (!request_header(request, "Sec-WebSocket-Key:", combined, sizeof(combined)))
        return 0;
    length = strlen(combined);
    if (length + 37 >= sizeof(combined))
        return 0;
    memcpy(combined + length, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 36);
    length += 36;
    sha1_init(&sha);
    sha1_update(&sha, (const unsigned char *)combined, length);
    sha1_final(&sha, digest);
    base64_encode(digest, sizeof(digest), accept, capacity);
    return 1;
}

static int send_websocket_text(int fd, const char *text)
{
    unsigned char header[4];
    size_t length = strlen(text);

    if (length > 65535)
        return 0;
    header[0] = 0x81;
    if (length <= 125) {
        header[1] = (unsigned char)length;
        send_all(fd, header, 2);
    } else {
        header[1] = 126;
        header[2] = (unsigned char)(length >> 8);
        header[3] = (unsigned char)length;
        send_all(fd, header, 4);
    }
    return send_all(fd, text, length);
}

static int stream_contains(const BlitRuntime *runtime, int fd)
{
    int i;
    for (i = 0; i < BLIT_MAX_STREAMS; ++i)
        if (runtime->streams[i].used && runtime->streams[i].fd == fd)
            return 1;
    return 0;
}

static unsigned char *stream_receive_data(BlitStream *stream)
{
    return stream->large_receive_buffer != NULL ? stream->large_receive_buffer :
        stream->receive_buffer;
}

static size_t stream_receive_capacity(const BlitStream *stream)
{
    return stream->large_receive_buffer != NULL ? stream->large_receive_capacity :
        sizeof(stream->receive_buffer);
}

static int add_stream(BlitRuntime *runtime, int fd)
{
    int i;
    for (i = 0; i < BLIT_MAX_STREAMS; ++i) {
        if (!runtime->streams[i].used) {
            runtime->streams[i].used = 1;
            runtime->streams[i].fd = fd;
            runtime->streams[i].subscriptions = BLIT_STREAM_DIAGNOSTICS |
                BLIT_STREAM_SURFACES | BLIT_STREAM_FRAMES |
                BLIT_STREAM_INPUT | BLIT_STREAM_HARDWARE |
                BLIT_STREAM_TERMINALS;
            return 1;
        }
    }
    return 0;
}

static void remove_stream(BlitRuntime *runtime, int fd)
{
    int i;
    for (i = 0; i < BLIT_MAX_STREAMS; ++i) {
        if (runtime->streams[i].used && runtime->streams[i].fd == fd) {
            pixel_frame_reset(runtime, &runtime->streams[i], 1);
            free(runtime->streams[i].large_receive_buffer);
            runtime->streams[i].large_receive_buffer = NULL;
            runtime->streams[i].large_receive_capacity = 0;
            close(fd);
            runtime->streams[i].used = 0;
            return;
        }
    }
}

static void remove_session_streams(BlitRuntime *runtime,
                                   const char *session_id)
{
    int i;
    if (session_id == NULL || session_id[0] == '\0')
        return;
    for (i = 0; i < BLIT_MAX_STREAMS; ++i)
        if (runtime->streams[i].used &&
            strcmp(runtime->streams[i].owner_session_id, session_id) == 0)
            remove_stream(runtime, runtime->streams[i].fd);
}

static void broadcast_stream(BlitRuntime *runtime, const char *message,
                             unsigned int subscription)
{
    char sequenced[2304];
    size_t length = strlen(message);
    unsigned long long sequence = runtime->next_event_sequence++;
    int i;

    if (length < 2 || message[length - 1] != '}' ||
        length + 32 >= sizeof(sequenced))
        return;
    snprintf(sequenced, sizeof(sequenced), "%.*s,\"sequence\":%llu}",
             (int)(length - 1), message, sequence);
    {
        BlitEventRecord *record = &runtime->event_history[
            runtime->next_event_history % BLIT_MAX_EVENT_HISTORY];
        record->used = 1;
        record->sequence = sequence;
        record->subscription = subscription;
        snprintf(record->message, sizeof(record->message), "%s", sequenced);
        ++runtime->next_event_history;
    }
    for (i = 0; i < BLIT_MAX_STREAMS; ++i) {
        if (runtime->streams[i].used &&
            (runtime->streams[i].subscriptions & subscription) &&
            !send_websocket_text(runtime->streams[i].fd, sequenced)) {
            ++runtime->diagnostic_stream_dropped_events;
            ++runtime->diagnostic_stream_backpressure_disconnects;
            remove_stream(runtime, runtime->streams[i].fd);
        }
    }
}

static void broadcast_input_diagnostic(BlitRuntime *runtime,
                                       const char *severity,
                                       const char *code,
                                       const char *device_id,
                                       const char *path,
                                       int active_devices)
{
    char escaped_path[256];
    char event[768];

    json_escape(path, escaped_path, sizeof(escaped_path));
    snprintf(event, sizeof(event),
             "{\"type\":\"diagnostic\",\"severity\":\"%s\","
             "\"code\":\"%s\",\"detail\":\"evdev device state changed\","
             "\"resource_id\":\"%s\",\"path\":\"%s\","
             "\"active_devices\":%d}", severity, code, device_id,
             escaped_path, active_devices);
    broadcast_stream(runtime, event, BLIT_STREAM_DIAGNOSTICS);
}

/* ADR 0064: a controller needs to know that the device collection changed
   without polling it. The existing input_device_reconnected /
   input_device_lost diagnostics say a device of some kind appeared or went
   away; this names the device and carries the collection revision the
   controller should now re-read. */
static void broadcast_device_changed(BlitRuntime *runtime,
                                    const char *device_class,
                                    const char *change, const char *id,
                                    const char *name, const char *node,
                                    unsigned long long revision,
                                    unsigned long long collection_revision)
{
    char escaped_name[512];
    char event[1024];

    json_escape(name != NULL ? name : "", escaped_name, sizeof(escaped_name));
    snprintf(event, sizeof(event),
             "{\"type\":\"device_changed\",\"class\":\"%s\","
             "\"change\":\"%s\",\"id\":\"%s\",\"name\":\"%s\","
             "\"node\":\"%s\",\"revision\":%llu,"
             "\"collection_revision\":%llu}",
             device_class, change, id, escaped_name,
             node != NULL ? node : "", revision, collection_revision);
    /* Both masks: an input device is input, an audio or display device is
       not, and a controller subscribing to either sees the event. */
    broadcast_stream(runtime, event,
                     BLIT_STREAM_INPUT | BLIT_STREAM_HARDWARE);
}

static void broadcast_audio_device_changed(BlitRuntime *runtime,
                                           const BlitAudioDevice *audio,
                                           const char *change)
{
    char node[256];

    if (audio == NULL)
        return;
    snprintf(node, sizeof(node), "%s/pcmC%dD%d%c", snd_root(), audio->card,
             audio->device, audio->playback ? 'p' : 'c');
    broadcast_device_changed(runtime, "audio", change, audio->id, audio->name,
                             node, audio->revision,
                             runtime->audio_devices_revision);
}

static void broadcast_input_device_changed(BlitRuntime *runtime,
                                           const BlitInputDevice *device,
                                           const char *change)
{
    if (device == NULL)
        return;
    broadcast_device_changed(runtime, "input", change, device->id,
                             device->name, device->node, device->revision,
                             runtime->input_devices_revision);
    /* A keyboard's change (its keymap, modifiers or repeat configured, it
       enabled, disabled, plugged or gone) may change what GET
       /v1/input/keymap serves: blit-compositor is told on its routes, as
       the event stream is told here (ADR 0228). */
    if (input_device_supports(device, BLIT_INPUT_KIND_KEYBOARD))
        frame_input_keymap_changed(runtime);
}

static void replay_stream(BlitRuntime *runtime, int fd,
                          unsigned long long since)
{
    unsigned long long oldest = 0;
    unsigned long long sequence;
    int gap = 0;
    int i;

    for (i = 0; i < BLIT_MAX_EVENT_HISTORY; ++i) {
        if (runtime->event_history[i].used &&
            (oldest == 0 || runtime->event_history[i].sequence < oldest))
            oldest = runtime->event_history[i].sequence;
    }
    if (oldest != 0 && since + 1 < oldest)
        gap = 1;
    if (gap) {
        char diagnostic[256];
        snprintf(diagnostic, sizeof(diagnostic),
                 "{\"type\":\"diagnostic\",\"severity\":\"warning\","
                 "\"code\":\"replay_gap\",\"detail\":"
                 "\"requested sequence is no longer retained\","
                 "\"resource_id\":\"sequence-%llu\"}", oldest);
        send_websocket_text(fd, diagnostic);
    }
    for (sequence = since + 1; sequence < runtime->next_event_sequence;
         ++sequence) {
        for (i = 0; i < BLIT_MAX_EVENT_HISTORY; ++i) {
            BlitEventRecord *record = &runtime->event_history[i];
            if (record->used && record->sequence == sequence) {
                if (!send_websocket_text(fd, record->message)) {
                    remove_stream(runtime, fd);
                    return;
                }
                break;
            }
        }
    }
}

static void service_session_output(BlitRuntime *runtime, int fd)
{
    /* Hibr emits one logical desktop flush with one write, but a small read
       buffer would fragment that write into many renderable intermediate
       states. Keep the PTY stream canonical while retaining the bounded
       parser contract for ordinary output. */
    unsigned char output[65536];
    char escaped[1536];
    char event[1800];
    ssize_t received;
    int i;
    uint64_t service_started = monotonic_us();

    /* A PTY hands over at most one 4 KiB line-discipline buffer per read, so
       a single read made a pass of the loop per 4 KiB: a 6.4 MB video frame
       took about 1,560 passes, which held Hibr's video to about 8 frames a
       second on the owner's machine. Fill the buffer from what is already
       queued instead; the work per pass stays bounded by its size. */
    received = 0;
    while (received < (ssize_t)sizeof(output) - 1) {
        ssize_t got;
        if (received > 0) {
            /* Only what is already queued: never wait for more, whatever
               the descriptor's blocking mode. */
            struct pollfd more = { fd, POLLIN, 0 };
            if (poll(&more, 1, 0) != 1 || !(more.revents & POLLIN)) break;
        }
        got = read(fd, output + received,
                   sizeof(output) - 1 - (size_t)received);
        if (got > 0) {
            received += got;
            continue;
        }
        if (got < 0 && errno == EINTR) continue;
        /* Queue drained, end of file or an error: report it only when
           nothing was read, so the data in hand is consumed first and the
           next pass sees the same condition again. */
        if (received == 0) received = got;
        break;
    }
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return;
    if (received <= 0) {
        for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
            if (runtime->sessions[i].used && runtime->sessions[i].pty_fd == fd) {
                close(fd);
                runtime->sessions[i].pty_fd = -1;
                /* A stopped terminal keeps its final parsed frame available
                   for API snapshots and diagnostics.  The caller releases
                   that surface explicitly with DELETE; clearing it here
                   would race the final PTY read and turn a valid last frame
                   into a blank one. */
                return;
            }
        }
        return;
    }
    ++runtime->diagnostic_terminal_reads;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used && runtime->sessions[i].pty_fd == fd)
            session_capture_append(&runtime->sessions[i], output, (size_t)received);
    output[received] = '\0';
    json_escape((char *)output, escaped, sizeof(escaped));
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        if (runtime->sessions[i].used && runtime->sessions[i].pty_fd == fd) {
            BlitSurface *surface = find_surface_id(runtime,
                runtime->sessions[i].id);
            char surface_event[512];
            int terminal_changed = 0;

            if (!runtime->sessions[i].output_seen) {
                runtime->sessions[i].output_seen = 1;
                /* Hibr's held desktop starts with its own 24x80 defaults,
                   then loads the window-manager files before it observes the
                   client's real PTY geometry. Reassert the authoritative
                   pane size after startup for every terminal mode, not only
                   the external adapter path, so the desktop receives a
                   deterministic SIGWINCH after its layout is ready. */
                runtime->sessions[i].attach_reassert_pending = 1;
                runtime->sessions[i].attach_reassert_attempts = 0;
                runtime->sessions[i].attach_reassert_max_attempts = 32;
                runtime->sessions[i].attach_unsettled = 1;
                runtime->sessions[i].attach_reassert_hibr_matches = 0;
                runtime->sessions[i].attach_reassert_due_us =
                    monotonic_us() + 250000ULL;
            }
            /* ADR 0063: an owned surface's cells come from its owner. A
               desktop's PTY carries Hibr's own output -- and, after a
               restart, `hold attach`'s replay of the held session's terminal
               stream -- and rendering that into the surface is the same
               two-writer collision ADR 0057 closed for physical input,
               arriving from the output side. It is what filled a resumed
               desktop with 32,400 blank cells and made it look healthy. The
               bytes still reach the terminal_output stream below, so a client
               that wants them can have them. */
            if (runtime->sessions[i].surface_mode != BLIT_SURFACE_EXTERNAL &&
                surface != NULL &&
                !session_surface_is_owner_authored(&runtime->sessions[i]) &&
                terminal_consume_output(runtime, &runtime->sessions[i],
                                        surface, output,
                                        (size_t)received)) {
                terminal_changed = 1;
                ++surface->revision;
                surface_delta_json(surface, surface_event,
                                   sizeof(surface_event));
                broadcast_stream(runtime, surface_event, BLIT_STREAM_SURFACES);
                runtime->render_pending = 1;
                arm_hibr_frame_barrier(runtime, &runtime->sessions[i],
                                       monotonic_us());
                if (runtime->sessions[i].terminal_frame_batch) {
                    uint64_t now_us = monotonic_us();
                    /* Open the coalescing window once; never extend it. The
                       deadline used to be pushed to now+8ms on every batched
                       chunk, and the flag that causes the push is cleared only
                       by a frame -- so a few sessions clearing their screens
                       faster than the window is wide pushed it forward
                       forever and nothing was ever presented. Bounding it
                       keeps the clear and its redraw in one frame while
                       guaranteeing that frame happens. */
                    if (runtime->terminal_frame_quiet_until_us == 0)
                        runtime->terminal_frame_quiet_until_us = now_us +
                            BLIT_TERMINAL_FRAME_QUIET_US;
                }
            }
            runtime->diagnostic_terminal_bytes += (unsigned long long)received;
            runtime->diagnostic_last_terminal_ms =
                (double)(monotonic_us() - service_started) / 1000.0;
            if (runtime->diagnostic_last_terminal_ms >
                runtime->diagnostic_max_terminal_ms)
                runtime->diagnostic_max_terminal_ms =
                    runtime->diagnostic_last_terminal_ms;
            if (terminal_changed && surface != NULL) {
                char detail[640];
                snprintf(detail, sizeof(detail),
                         "session=%llu surface=surface-%llu bytes=%zd "
                         "revision=%llu state=%s owner_authored=%d "
                         "damage=%d,%d,%dx%d valid=%d cursor=%d,%d "
                         "cursor_visible=%d frame_batch=%d synchronized=%d",
                         runtime->sessions[i].id, surface->id, received,
                         surface->revision, runtime->sessions[i].state,
                         session_surface_is_owner_authored(&runtime->sessions[i]),
                         surface->damage_x, surface->damage_y,
                         surface->damage_width, surface->damage_height,
                         surface->damage_valid, surface->cursor_x,
                         surface->cursor_y, surface->cursor_visible,
                         runtime->sessions[i].terminal_frame_batch,
                         runtime->sessions[i].terminal_synchronized);
                diagnostic_trace(runtime, "surface_update", detail);
            }
            snprintf(event, sizeof(event),
                     "{\"type\":\"terminal_output\","
                     "\"session_id\":\"%llu\",\"data\":\"%s\"}",
                     runtime->sessions[i].id, escaped);
            broadcast_stream(runtime, event, BLIT_STREAM_TERMINALS);
            return;
        }
    }
}

static void send_websocket_control(int fd, unsigned char opcode,
                                   const unsigned char *payload, size_t length)
{
    unsigned char header[2];

    if (length > 125)
        return;
    header[0] = (unsigned char)(0x80 | opcode);
    header[1] = (unsigned char)length;
    send_all(fd, header, sizeof(header));
    send_all(fd, payload, length);
}

/* The streams a subscribe message names: the names in its own
   `subscriptions` list (the schema's) or `subscribe` list (Hibr's adapter
   sends `{"subscribe":["input"],...}`), never a word in another member
   (security review SR-20). A message with neither list is read whole, as
   it always was. */
static unsigned int subscription_mask(const char *message)
{
    unsigned int mask = 0;
    char list[1025];
    const char *payload = message;
    const char *member = json_value_cursor(message, "subscriptions");

    if (member == NULL)
        member = json_value_cursor(message, "subscribe");
    if (member != NULL) {
        const char *end;
        end = *member == '[' ? strchr(member, ']') : NULL;
        if (end != NULL && (size_t)(end - member) < sizeof(list)) {
            memcpy(list, member, (size_t)(end - member));
            list[end - member] = '\0';
            payload = list;
        }
    }
    if (strstr(payload, "diagnostics") != NULL) mask |= BLIT_STREAM_DIAGNOSTICS;
    if (strstr(payload, "surfaces") != NULL) mask |= BLIT_STREAM_SURFACES;
    if (strstr(payload, "frames") != NULL) mask |= BLIT_STREAM_FRAMES;
    if (strstr(payload, "input") != NULL) mask |= BLIT_STREAM_INPUT;
    if (strstr(payload, "hardware") != NULL) mask |= BLIT_STREAM_HARDWARE;
    if (strstr(payload, "terminals") != NULL) mask |= BLIT_STREAM_TERMINALS;
    return mask;
}

static void pixel_frame_reset(BlitRuntime *runtime, BlitStream *stream,
                              int release_image)
{
    BlitSession *session;
    BlitGraphicsImage *image;
    if (stream == NULL) return;
    if (release_image && stream->pixel_frame_active) {
        session = find_session_id(runtime, stream->pixel_frame_session_id);
        image = session != NULL ? graphics_image_find(
            session, stream->pixel_frame_image_id) : NULL;
        if (image != NULL && strcmp(image->protocol, "api") == 0 &&
            !image->complete)
            graphics_image_free(session, image, "frame-abandoned");
    }
    stream->pixel_frame_session_id = 0;
    stream->pixel_frame_image_id = 0;
    stream->pixel_frame_expected = 0;
    stream->pixel_frame_received = 0;
    stream->pixel_frame_active = 0;
    stream->pixel_frame_ack = 0;
    stream->pixel_frame_chunked = 0;
}

static int pixel_placement_dimension(const char *message, const char *key,
                                     int *value)
{
    const char *cursor = json_value_cursor(message, key);
    char *end;
    long parsed;
    if (cursor == NULL) return 0;
    if (*cursor < '0' || *cursor > '9') return 0;
    errno = 0;
    parsed = strtol(cursor, &end, 10);
    if (errno || parsed < 1 || parsed > 65535) return 0;
    while (isspace((unsigned char)*end)) ++end;
    if (*end != ',' && *end != '}') return 0;
    *value = (int)parsed;
    return 1;
}

static int pixel_frame_begin(BlitRuntime *runtime, BlitStream *stream,
                             const char *message)
{
    char session_id[64];
    unsigned long long session_number;
    int image_id;
    int width;
    int height;
    int placement_width;
    int placement_height;
    int format;
    int x = 0;
    int y = 0;
    int z = 0;
    int acknowledge = 0;
    int chunked = 0;
    size_t bytes;
    BlitSession *session;
    BlitSurface *surface;
    BlitGraphicsImage *image;
    int old_x = 0;
    int old_y = 0;
    int old_width = 0;
    int old_height = 0;
    int old_visible = 0;
    int fresh = 0;

    if (!json_string(message, "session_id", session_id, sizeof(session_id)) ||
        (sscanf(session_id, "session-%llu", &session_number) != 1 &&
         sscanf(session_id, "%llu", &session_number) != 1) ||
        !json_int(message, "image_id", &image_id) || image_id < 1 ||
        !json_int(message, "width", &width) ||
        !json_int(message, "height", &height) ||
        !json_int(message, "format", &format) ||
        (format != 24 && format != 32) || width < 1 ||
        width > BLIT_GRAPHICS_MAX_WIDTH || height < 1 ||
        height > BLIT_GRAPHICS_MAX_HEIGHT)
        return 0;
    placement_width = width;
    placement_height = height;
    if (json_key_cursor(message, "placement_width") != NULL ||
        json_key_cursor(message, "placement_height") != NULL) {
        if (!pixel_placement_dimension(message, "placement_width", &placement_width) ||
            !pixel_placement_dimension(message, "placement_height", &placement_height))
            return 0;
    }
    bytes = (size_t)width * (size_t)height * (size_t)(format == 24 ? 3 : 4);
    if (bytes > BLIT_GRAPHICS_MAX_BYTES)
        return 0;
    session = find_session_id(runtime, session_number);
    surface = session != NULL ? find_surface_id(runtime, session->id) : NULL;
    if (session == NULL || surface == NULL)
        return 0;
    if (json_int(message, "x", &x) == 0) x = 0;
    if (json_int(message, "y", &y) == 0) y = 0;
    if (json_int(message, "z", &z) == 0) z = 0;
    if (json_bool(message, "ack", &acknowledge) == 0)
        acknowledge = 0;
    if (json_bool(message, "chunked", &chunked) == 0)
        chunked = 0;
    /* A new begin record changes the stream's frame format.  Keep the old
       API image allocation available so same-sized frames can be reused. */
    pixel_frame_reset(runtime, stream, 0);
    image = graphics_image_find(session, (unsigned int)image_id);
    if (image != NULL && strcmp(image->protocol, "api") != 0)
        return 0;
    if (image != NULL) {
        old_x = image->x;
        old_y = image->y;
        old_width = image->placement_width;
        old_height = image->placement_height;
        old_visible = image->visible;
        if (old_visible)
            mark_graphics_damage(surface, old_x, old_y, old_width, old_height,
                                 session->terminal_cell_width > 0 ?
                                     session->terminal_cell_width : 8,
                                 session->terminal_cell_height > 0 ?
                                     session->terminal_cell_height : 16);
    }
    /* ADR 0226: room for the pixels within the budgets (what the picture
       holds now counts towards them), then its record; refused, the client
       is told 409. */
    if (!(image != NULL && image->pixels != NULL && image->width == width &&
          image->height == height && image->format == format &&
          image->capacity == bytes) &&
        !graphics_make_room(session, image != NULL && image->charged < bytes ?
                                bytes - image->charged : (image != NULL ? 0 : bytes),
                            image))
        return -2;
    if (image == NULL) {
        image = graphics_image_new(session);
        if (image == NULL)
            image = graphics_reclaim_unshown(session);
        if (image == NULL) {
            ++session->graphics_refused_ceiling;
            return -1;
        }
        fresh = 1;
    }
    if (!fresh && image->pixels != NULL &&
        image->width == width && image->height == height &&
        image->format == format && image->capacity == bytes) {
        image->bytes = 0;
        image->complete = 0;
        image->visible = 0;
    } else {
        if (!fresh) {
            graphics_image_free(session, image, "frame-resized");
            image->used = 1;
            image->shown_at = ++graphics_memory.clock;
        }
        image->id = (unsigned int)image_id;
        snprintf(image->protocol, sizeof(image->protocol), "api");
        image->width = width;
        image->height = height;
        image->format = format;
        image->capacity = bytes;
        image->pixels = (unsigned char *)malloc(bytes);
        if (image->pixels == NULL) {
            graphics_image_free(session, image, "frame-alloc-failed");
            return 0;
        }
        graphics_image_charge(session, image);
    }
    image->x = x;
    image->y = y;
    image->z = z;
    image->opaque = 1;
    image->placement_width = placement_width;
    image->placement_height = placement_height;
    image->revision = 1;
    image->generation = next_graphics_generation();
    stream->pixel_frame_session_id = session_number;
    stream->pixel_frame_image_id = (unsigned int)image_id;
    stream->pixel_frame_expected = bytes;
    stream->pixel_frame_received = 0;
    stream->pixel_frame_active = 1;
    stream->pixel_frame_ack = acknowledge;
    stream->pixel_frame_chunked = chunked;
    send_websocket_text(stream->fd,
        "{\"type\":\"pixel_frame_ready\",\"state\":\"ready\"}");
    return 1;
}

static int service_pixel_frame_binary(BlitRuntime *runtime,
                                      BlitStream *stream, int final,
                                      const unsigned char *payload,
                                      size_t length)
{
    BlitSession *session;
    BlitSurface *surface;
    BlitGraphicsImage *image;
    if (stream == NULL || !stream->pixel_frame_active)
        return 0;
    if (length > stream->pixel_frame_expected -
                 stream->pixel_frame_received) {
        ++runtime->pixel_frame_errors;
        pixel_frame_reset(runtime, stream, 1);
        send_websocket_text(stream->fd,
            "{\"type\":\"pixel_frame_error\",\"code\":\"frame_size\"}");
        return 0;
    }
    session = find_session_id(runtime, stream->pixel_frame_session_id);
    image = session != NULL ? graphics_image_find(
        session, stream->pixel_frame_image_id) : NULL;
    if (session == NULL || image == NULL ||
        strcmp(image->protocol, "api") != 0) {
        pixel_frame_reset(runtime, stream, 0);
        return 0;
    }
    if (stream->pixel_frame_received == 0) {
        image->complete = 0;
        image->visible = 0;
    }
    memcpy(image->pixels + stream->pixel_frame_received, payload, length);
    if (image->format == 32 && image->opaque) {
        size_t alpha_offset = stream->pixel_frame_received;
        size_t alpha_index;
        for (alpha_index = 0; alpha_index < length; ++alpha_index)
            if (((alpha_offset + alpha_index) & 3U) == 3U &&
                payload[alpha_index] != 255U) {
                image->opaque = 0;
                break;
            }
    }
    stream->pixel_frame_received += length;
    if (!final)
        return 1;
    if (stream->pixel_frame_received != stream->pixel_frame_expected) {
        ++runtime->pixel_frame_errors;
        pixel_frame_reset(runtime, stream, 1);
        send_websocket_text(stream->fd,
            "{\"type\":\"pixel_frame_error\",\"code\":\"frame_incomplete\"}");
        return 0;
    }
    image->bytes = stream->pixel_frame_received;
    image->complete = 1;
    image->visible = 1;
    ++image->revision;
    image->generation = next_graphics_generation();
    surface = find_surface_id(runtime, session->id);
    if (surface != NULL)
        mark_graphics_damage(surface, image->x, image->y,
                             image->placement_width, image->placement_height,
                             session->terminal_cell_width > 0 ?
                                 session->terminal_cell_width : 8,
                             session->terminal_cell_height > 0 ?
                                 session->terminal_cell_height : 16);
    if (surface != NULL)
        ++surface->revision;
    runtime->render_pending = 1;
    ++runtime->pixel_frames_accepted;
    runtime->pixel_frames_last_accepted_us = monotonic_us();
    if (stream->pixel_frame_ack)
        send_websocket_text(stream->fd,
            "{\"type\":\"pixel_frame_present\",\"state\":\"accepted\"}");
    /* Keep the stream armed for the next binary frame.  The begin record is
       the negotiated format; each final binary message is one frame. */
    stream->pixel_frame_received = 0;
    return 1;
}

/* One bounded PTY write boundary for WebSocket and HTTP input adapters. */
static int write_terminal_input(BlitSession *session, const char *data,
                                const char *mode, size_t *requested,
                                size_t *written, const char **effective_mode)
{
    char framed[1024];
    size_t data_length;
    size_t total;
    size_t offset = 0;
    ssize_t count;
    int bracketed;

    if (session == NULL || session->pty_fd < 0 || data == NULL ||
        mode == NULL || requested == NULL || written == NULL ||
        effective_mode == NULL)
        return -1;
    data_length = strlen(data);
    if (data_length == 0 || data_length > 768 ||
        (strcmp(mode, "raw") != 0 && strcmp(mode, "paste") != 0))
        return -1;
    bracketed = strcmp(mode, "paste") == 0 && session->terminal_bracketed_paste;
    if (bracketed) {
        memcpy(framed, "\033[200~", 6);
        memcpy(framed + 6, data, data_length);
        memcpy(framed + 6 + data_length, "\033[201~", 6);
        total = data_length + 12;
        *effective_mode = "paste";
    } else {
        memcpy(framed, data, data_length);
        total = data_length;
        *effective_mode = strcmp(mode, "paste") == 0 ?
            "paste-fallback" : "raw";
    }
    *requested = data_length;
    *written = 0;
    while (offset < total) {
        count = write(session->pty_fd, framed + offset, total - offset);
        if (count > 0) {
            offset += (size_t)count;
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        return -2;
    }
    *written = offset;
    return offset == total ? 0 : -2;
}

static void service_stream_text(BlitRuntime *runtime, int fd,
                                const unsigned char *payload, size_t length)
{
    char message[1025];
    if (length >= sizeof(message))
        return;
    char type[32];
    memcpy(message, payload, length);
    message[length] = '\0';
    /* What a message is, from its own members: `type`, or Hibr's adapter's
       `subscribe` list. The word anywhere in the message used to do
       (security review SR-20): an input message whose data said
       "subscribe" was taken for a subscription. */
    if (!json_string(message, "type", type, sizeof(type)))
        type[0] = '\0';
    if (strcmp(type, "subscribe") == 0 ||
        json_key_cursor(message, "subscribe") != NULL) {
        int i;
        for (i = 0; i < BLIT_MAX_STREAMS; ++i) {
            if (runtime->streams[i].used && runtime->streams[i].fd == fd) {
                runtime->streams[i].subscriptions = subscription_mask(message);
                json_string(message, "owner_session_id",
                            runtime->streams[i].owner_session_id,
                            sizeof(runtime->streams[i].owner_session_id));
                break;
            }
        }
        send_websocket_text(fd,
            "{\"type\":\"diagnostic\",\"severity\":\"info\","
            "\"code\":\"subscription_received\","
            "\"detail\":\"stream subscription accepted\"}");
    } else if (strcmp(type, "pixel_frame_begin") == 0) {
        int i;
        for (i = 0; i < BLIT_MAX_STREAMS; ++i)
            if (runtime->streams[i].used && runtime->streams[i].fd == fd) {
                int begun = pixel_frame_begin(runtime, &runtime->streams[i], message);
                if (begun <= 0) {
                    ++runtime->pixel_frame_errors;
                    /* ADR 0226: a picture past the session's ceiling or
                       its budget is a 409, as a lifecycle conflict is. */
                    send_websocket_text(fd, begun == -1 ?
                        "{\"type\":\"pixel_frame_error\",\"code\":\"image_store_full\",\"status\":409}" :
                        begun == -2 ?
                        "{\"type\":\"pixel_frame_error\",\"code\":\"image_budget\",\"status\":409}" :
                        "{\"type\":\"pixel_frame_error\",\"code\":\"invalid_begin\"}");
                }
                break;
            }
    } else if (strcmp(type, "pixel_frame_hide") == 0) {
        char session_id[64];
        int image_id;
        unsigned long long numeric_id;
        BlitSession *session;
        BlitGraphicsImage *image;
        if (json_string(message, "session_id", session_id, sizeof(session_id)) &&
            json_int(message, "image_id", &image_id) && image_id > 0 &&
            sscanf(session_id, "session-%llu", &numeric_id) == 1 &&
            (session = find_session_id(runtime, numeric_id)) != NULL &&
            (image = graphics_image_find(session, (unsigned int)image_id)) != NULL) {
            image->visible = 0;
            {
                BlitSurface *surface = find_surface_id(runtime, session->id);
                if (surface != NULL) mark_surface_full_damage(surface);
            }
        }
    } else if (strcmp(type, "pixel_frame_end") == 0) {
        int i;
        for (i = 0; i < BLIT_MAX_STREAMS; ++i) {
            if (runtime->streams[i].used && runtime->streams[i].fd == fd) {
                if (!runtime->streams[i].pixel_frame_active ||
                    !runtime->streams[i].pixel_frame_chunked ||
                    !service_pixel_frame_binary(runtime, &runtime->streams[i],
                                                1, NULL, 0)) {
                    ++runtime->pixel_frame_errors;
                    send_websocket_text(fd,
                        "{\"type\":\"pixel_frame_error\",\"code\":\"invalid_end\"}");
                }
                break;
            }
        }
    } else if ((strcmp(type, "input") == 0 ||
                json_key_cursor(message, "input") != NULL) &&
               json_key_cursor(message, "session_id") != NULL) {
        char session_id[64];
        char data[768];
        unsigned long long numeric_id;
        BlitSession *session;
        size_t requested;
        size_t written;
        const char *effective_mode;

        if (json_string(message, "session_id", session_id,
                        sizeof(session_id)) &&
            json_string(message, "data", data, sizeof(data)) &&
            sscanf(session_id, "%llu", &numeric_id) == 1) {
            session = find_session_id(runtime, numeric_id);
            if (session != NULL)
                terminal_scrollback_show_live(find_surface_id(runtime,
                                                               session->id));
            if (write_terminal_input(session, data, "raw", &requested,
                                     &written, &effective_mode) == 0) {
                send_websocket_text(fd,
                    "{\"type\":\"diagnostic\",\"severity\":\"info\","
                    "\"code\":\"input_forwarded\","
                    "\"detail\":\"input forwarded to terminal session\"}");
            }
        }
    }
}

static int service_stream_frame(BlitRuntime *runtime, BlitStream *stream,
                                unsigned char opcode, int final,
                                const unsigned char *payload, size_t length)
{
    if (opcode == 0x8) {
        send_websocket_control(stream->fd, 0x8, NULL, 0);
        return 0;
    }
    if (opcode == 0x9) {
        send_websocket_control(stream->fd, 0xA, payload, length);
        return 1;
    }
    if (opcode == 0xA)
        return 1;
    if ((opcode == 0x1 || opcode == 0x2) && !final) {
        if (length > sizeof(stream->fragment_buffer))
            return 1;
        memcpy(stream->fragment_buffer, payload, length);
        stream->fragment_length = length;
        stream->fragment_opcode = opcode;
        return 1;
    }
    if (opcode == 0x0) {
        if (stream->fragment_opcode == 0 ||
            length > sizeof(stream->fragment_buffer) - stream->fragment_length)
            return 1;
        memcpy(stream->fragment_buffer + stream->fragment_length,
               payload, length);
        stream->fragment_length += length;
        if (!final)
            return 1;
        opcode = stream->fragment_opcode;
        payload = stream->fragment_buffer;
        length = stream->fragment_length;
        stream->fragment_opcode = 0;
        stream->fragment_length = 0;
    }
    if (opcode == 0x1 && final)
        service_stream_text(runtime, stream->fd, payload, length);
    else if (opcode == 0x2)
        service_pixel_frame_binary(runtime, stream,
            stream->pixel_frame_chunked ? 0 : final, payload, length);
    return 1;
}

static void service_stream(BlitRuntime *runtime, int fd)
{
    BlitStream *stream = NULL;
    unsigned char incoming[1024];
    ssize_t received;
    size_t offset = 0;
    int i;
    int frames_processed = 0;

    for (i = 0; i < BLIT_MAX_STREAMS; ++i)
        if (runtime->streams[i].used && runtime->streams[i].fd == fd) {
            stream = &runtime->streams[i];
            break;
        }
    if (stream == NULL)
        return;
    for (;;) {
        /* Pixel frames are larger than the small receive scratch buffer.
           MSG_DONTWAIT lets this readiness turn drain all available chunks
           without changing the client's blocking semantics. */
        received = recv(fd, incoming, sizeof(incoming), MSG_DONTWAIT);
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* The previous bounded turn may have left a complete message in
               the user-space buffer after the kernel socket was drained. It
               must still reach the parser; only return when no buffered work
               remains. */
            if (stream->receive_length == 0)
                return;
            received = 0;
        }
        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0 && stream->receive_length == 0) {
            remove_stream(runtime, fd);
            return;
        }
        if (received > 0) {
            if ((size_t)received > stream_receive_capacity(stream) -
                stream->receive_length) {
                size_t required = stream->receive_length + (size_t)received;
                unsigned char *expanded;
                int had_large = stream->large_receive_buffer != NULL;
                if (required > (size_t)BLIT_GRAPHICS_MAX_BYTES * 2U + 256U) {
                    remove_stream(runtime, fd);
                    return;
                }
                expanded = (unsigned char *)realloc(
                    stream->large_receive_buffer, required);
                if (expanded == NULL) {
                    remove_stream(runtime, fd);
                    return;
                }
                if (!had_large)
                    memcpy(expanded, stream->receive_buffer,
                           stream->receive_length);
                stream->large_receive_buffer = expanded;
                stream->large_receive_capacity = required;
            }
            memcpy(stream_receive_data(stream) + stream->receive_length,
                   incoming, (size_t)received);
            stream->receive_length += (size_t)received;
            if (stream->receive_length >
                runtime->diagnostic_stream_queue_peak_bytes)
                runtime->diagnostic_stream_queue_peak_bytes =
                    stream->receive_length;
        }
    while (stream->receive_length - offset >= 2) {
        unsigned char *frame = stream_receive_data(stream) + offset;
        unsigned char flags = frame[0];
        unsigned char length_code = frame[1] & 0x7f;
        unsigned char mask[4];
        size_t header = 2;
        size_t length;
        size_t total;
        size_t j;
        int masked = (frame[1] & 0x80) != 0;

        if (length_code == 127) {
            remove_stream(runtime, fd);
            return;
        }
        if (length_code == 126) {
            header += 2;
            if (stream->receive_length - offset < header)
                break;
            length = ((size_t)frame[2] << 8) | frame[3];
        } else {
            length = length_code;
        }
        if (masked) header += 4;
        if (length > stream_receive_capacity(stream) - header) {
            size_t required = header + length;
            unsigned char *expanded;
            int had_large = stream->large_receive_buffer != NULL;
            if (required > BLIT_GRAPHICS_MAX_BYTES + 128U) {
                remove_stream(runtime, fd);
                return;
            }
            expanded = (unsigned char *)realloc(
                stream->large_receive_buffer, required);
            if (expanded == NULL) {
                remove_stream(runtime, fd);
                return;
            }
            if (!had_large)
                memcpy(expanded, stream->receive_buffer,
                       stream->receive_length);
            stream->large_receive_buffer = expanded;
            stream->large_receive_capacity = required;
            frame = stream_receive_data(stream) + offset;
        }
        total = header + length;
        if (stream->receive_length - offset < total)
            break;
        if (masked) {
            memcpy(mask, frame + header - 4, sizeof(mask));
            for (j = 0; j < length; ++j)
                frame[header + j] ^= mask[j % 4];
        }
        if (!service_stream_frame(runtime, stream, flags & 0x0f,
                                  (flags & 0x80) != 0,
                                  frame + header, length))
            return;
        offset += total;
        /* Do not let a continuously producing pixel client drain the entire
           socket before the main loop can present the newest complete image.
           A small bounded batch preserves input/PTY fairness and gives the
           refresh-aware renderer a chance to run. Fragmented messages are
           still retained in stream state and resume on the next turn. */
        ++frames_processed;
        if (frames_processed >= 1)
            break;
    }
    if (offset > 0) {
        memmove(stream_receive_data(stream), stream_receive_data(stream) + offset,
                stream->receive_length - offset);
        stream->receive_length -= offset;
        offset = 0;
    }
    if (frames_processed > 0)
        return;
    }
}

#endif
