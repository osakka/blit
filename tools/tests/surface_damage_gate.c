/* Exercise the actual terminal state's damage accumulators, not a copy. */
#define main blit_server_entry_for_damage_gate
/* Supply cached adapter metadata for completion/recovery classification.
   Rendering and event-service policy remain the actual production code. */
#define blit_kms_display_info fixture_kms_display_info
#include "../../src/blit_server.c"
#undef main
#undef blit_kms_display_info

static int fixture_kms_info_enabled;
static BlitKmsDisplayInfo fixture_kms_info;
int fixture_kms_display_info(const BlitKms *kms, int index, BlitKmsDisplayInfo *info)
{
    (void)kms;
    if (!fixture_kms_info_enabled || index != 0) return -1;
    *info = fixture_kms_info;
    return 0;
}

static int failures;
static BlitSurface subject;
static BlitSession owner;

static void subject_clear(void)
{
    surface_grid_release(&subject);
    memset(&subject, 0, sizeof(subject));
    surface_grid_init(&subject);
}

static void utf8_fragmentation_gate(void)
{
    static const size_t sizes[] = {1, 2, 3, 4, 127, 767, 768, 769, 4095, 65535};
    BlitSurface *expected = calloc(1, sizeof(*expected));
    BlitSession *session = calloc(1, sizeof(*session));
    unsigned char bytes[131072];
    size_t length = 0, i, j;
    int same;
    if (expected == NULL || session == NULL) exit(2);
    subject_clear();
    subject.width = 80; subject.height = 40; subject.scroll_bottom = 39;
    terminal_reset_tabs(&subject);
    session->terminal_autowrap = 1;
    for (i = 0; i < 1800; ++i) {
        length += snprintf((char *)bytes + length, sizeof(bytes) - length,
            "\033[%zu;%zuH\033[38;2;%zu;17;91;48;2;23;55;99m"
            "\xe2\x96\x80\xc3\xa9\xf0\x9f\x9a\x80" "e\xcc\x81",
            i % 38 + 1, i % 65 + 1, i % 256);
    }
    length += snprintf((char *)bytes + length, sizeof(bytes) - length,
                       "\033]2;fragmentation-complete\007\033[40;70HEND");
    if (length >= sizeof(bytes)) exit(2);
    /* One continuous input to the production parser is the reference. The
       entry point must agree for every tested fragmentation of those bytes. */
    terminal_consume_chunk(NULL, session, &subject, bytes, length);
    *expected = subject;
    memset(expected->rows, 0, sizeof(expected->rows));
    memset(expected->saved_rows, 0, sizeof(expected->saved_rows));
    surface_grid_init(expected);
    for (i = 0; i < 40; ++i)
        blit_row_copy(&expected->rows[i], 0, &subject.rows[i], 0, 80);
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        subject_clear();
        subject.width = 80; subject.height = 40; subject.scroll_bottom = 39;
        terminal_reset_tabs(&subject);
        memset(session, 0, sizeof(*session)); session->terminal_autowrap = 1;
        for (j = 0; j < length;) {
            size_t count = sizes[i] < length - j ? sizes[i] : length - j;
            terminal_consume_output(NULL, session, &subject, bytes + j, count);
            j += count;
        }
        for (j = 0, same = 1; same && j < 40 * 80; ++j) {
            const BlitRow *want = &expected->rows[j / 80], *got = &subject.rows[j / 80];
            unsigned marks = want->cells[j % 80].combining_count;
            same = memcmp(&want->cells[j % 80], &got->cells[j % 80], sizeof(BlitCell)) == 0 &&
                (marks == 0 || memcmp(blit_row_marks(want, j % 80), blit_row_marks(got, j % 80),
                                      marks * sizeof(uint32_t)) == 0);
        }
        if (!same ||
            expected->cursor_x != subject.cursor_x || expected->cursor_y != subject.cursor_y ||
            session->terminal_utf8_pending_length || session->terminal_escape ||
            strcmp(session->terminal_title, "fragmentation-complete")) {
            fprintf(stderr, "UTF8_FRAGMENT_FAIL chunk=%zu length=%zu pending=%d\n",
                    sizes[i], length, session->terminal_utf8_pending_length);
            ++failures;
        }
    }
    surface_grid_release(expected); free(expected); free(session);
}

static void utf8_large_pty_read_gate(void)
{
    BlitRuntime *runtime = calloc(1, sizeof(*runtime));
    BlitSession *session;
    unsigned char bytes[4096];
    const char tail[] = "\033[31;70HEND";
    int fds[2];
    if (runtime == NULL || pipe(fds) != 0) exit(2);
    subject_clear();
    subject.used = 1; subject.id = 1; subject.owner_session_id = 1;
    subject.width = 80; subject.height = 40; subject.scroll_bottom = 39;
    runtime->surfaces[0] = &subject;
    session = &runtime->sessions[0];
    session->used = 1; session->id = 1; session->pty_fd = fds[0];
    session->terminal_autowrap = 1;
    snprintf(session->state, sizeof(session->state), "running");
    if (write(fds[1], "\xe2", 1) != 1) exit(2);
    service_session_output(runtime, fds[0]);
    memset(bytes, 0, sizeof(bytes)); /* NUL is ignored, not a string terminator. */
    bytes[0] = 0x96; bytes[1] = 0x80; /* finish U+2580 upper half block */
    memcpy(bytes + sizeof(bytes) - sizeof(tail) + 1, tail, sizeof(tail) - 1);
    if (write(fds[1], bytes, sizeof(bytes)) != sizeof(bytes)) exit(2);
    service_session_output(runtime, fds[0]);
    if (subject.rows[0].cells[0].codepoint != 0x2580 ||
        subject.rows[30].cells[69].codepoint != 'E' ||
        subject.rows[30].cells[71].codepoint != 'D' ||
        session->terminal_utf8_pending_length != 0 ||
        runtime->diagnostic_terminal_bytes != sizeof(bytes) + 1) {
        fprintf(stderr, "UTF8_PTY_FAIL pending prefix caused large PTY read loss: "
                "first=%x tail=%x pending=%d bytes=%llu\n",
                subject.rows[0].cells[0].codepoint, subject.rows[30].cells[69].codepoint,
                session->terminal_utf8_pending_length,
                runtime->diagnostic_terminal_bytes);
        ++failures;
    }
    close(fds[0]); close(fds[1]); free(runtime);
}

/* A loopback client of `server` from 127.0.0.<host> (all of 127/8 is
   loopback on Linux), so the table can hold several peers. */
static int http_gate_client(const struct sockaddr_in *server, socklen_t length, int host)
{
    struct sockaddr_in local;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(0x7f000000U | (unsigned)host);
    if (fd < 0 || bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0 ||
        connect(fd, (const struct sockaddr *)server, length) < 0) exit(2);
    return fd;
}

/* What a client sees within wait_ms: 1 when the server has closed the
   connection, 0 while it is open; whatever was answered first is in
   `answer`. Seen from the client, so the same gate reads any server. */
static int http_gate_closed(int fd, int wait_ms, char *answer, size_t capacity)
{
    size_t got = 0;
    answer[0] = '\0';
    for (;;) {
        struct pollfd ready = {fd, POLLIN, 0};
        char spill[512];
        ssize_t received;
        if (poll(&ready, 1, wait_ms) <= 0) return 0;
        if (got + 1 < capacity)
            received = recv(fd, answer + got, capacity - 1 - got, MSG_DONTWAIT);
        else
            received = recv(fd, spill, sizeof(spill), MSG_DONTWAIT);
        if (received == 0) return 1;
        if (received < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            return 1;
        }
        if (got + 1 < capacity) { got += (size_t)received; answer[got] = '\0'; }
    }
}

static int http_gate_used(const BlitRuntime *runtime)
{
    int i, used = 0;
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i)
        if (runtime->http_clients[i].used) ++used;
    return used;
}

/* HTTP admission (security review SR-17), the client side of each rule:
   - a turn accepts at most BLIT_HTTP_ACCEPT_BUDGET and leaves the render
     deadline alone; the rest are taken on the next turns, none lost;
   - nothing is closed while a slot is free, however many pending
     connections one address holds (every local client is 127.0.0.1);
   - the table fills to BLIT_MAX_HTTP_CLIENTS across peers, each accepted
     descriptor close-on-exec and nonblocking;
   - a full table gives a newcomer the slot of the busiest peer's oldest
     pending connection, answered 503 http_capacity, and closes nothing else;
   - that victim is read once first, so a request it has already sent is
     served, not dropped;
   - only when every slot is serving a request is the newcomer refused 503
     http_capacity. */
static void http_accept_budget_gate(void)
{
    enum { FIRST_WAVE = BLIT_HTTP_ACCEPT_BUDGET + 3, LOCAL = 20, OTHER = 6, NEWCOMERS = 5 };
    static const char version_request[] =
        "GET /v1/version HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    static const char unfinished_request[] =
        "POST /v1/terminal-sessions HTTP/1.1\r\nHost: localhost\r\n"
        "Content-Type: application/json\r\nContent-Length: 64\r\n\r\n";
    BlitRuntime *runtime = calloc(1, sizeof(*runtime));
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    int listener, clients[BLIT_MAX_HTTP_CLIENTS], newcomers[NEWCOMERS + 1];
    int i, used, wrong;
    char answer[1024];
    if (!runtime) exit(2);
    listener = socket(AF_INET, SOCK_STREAM, 0);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener < 0 || fcntl(listener, F_SETFL, O_NONBLOCK) < 0 ||
        bind(listener, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(listener, BLIT_MAX_HTTP_CLIENTS) < 0 ||
        getsockname(listener, (struct sockaddr *)&address, &length) < 0) exit(2);
    runtime->render_pending = 1;
    runtime->render_next_us[0] = 12345;

    /* 1. One address connects BUDGET + 3 times and sends nothing yet. */
    for (i = 0; i < FIRST_WAVE; ++i)
        clients[i] = http_gate_client(&address, length, 1);
    if (!accept_http_clients(runtime, listener)) exit(2);
    used = http_gate_used(runtime);
    if (used != BLIT_HTTP_ACCEPT_BUDGET || !runtime->render_pending ||
        runtime->render_next_us[0] != 12345) {
        fprintf(stderr, "HTTP_ACCEPT_LIMIT_FAIL first_turn=%d budget=%d render_deadline=%llu\n",
            used, BLIT_HTTP_ACCEPT_BUDGET, (unsigned long long)runtime->render_next_us[0]);
        ++failures;
    }
    if (!accept_http_clients(runtime, listener) || !accept_http_clients(runtime, listener)) exit(2);
    used = http_gate_used(runtime);
    for (wrong = i = 0; i < FIRST_WAVE; ++i)
        if (http_gate_closed(clients[i], 0, answer, sizeof(answer))) ++wrong;
    if (used != FIRST_WAVE || wrong) {
        fprintf(stderr, "HTTP_ACCEPT_LIMIT_FAIL finite drain: %d of %d pending connections from one "
                "address kept, %d closed with free slots\n", used, FIRST_WAVE, wrong);
        ++failures;
    }

    /* 2. The table fills across three addresses: 127.0.0.1 the busiest. */
    for (i = FIRST_WAVE; i < LOCAL; ++i)
        clients[i] = http_gate_client(&address, length, 1);
    for (i = LOCAL; i < LOCAL + OTHER; ++i)
        clients[i] = http_gate_client(&address, length, 2);
    for (i = LOCAL + OTHER; i < BLIT_MAX_HTTP_CLIENTS; ++i)
        clients[i] = http_gate_client(&address, length, 3);
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS / BLIT_HTTP_ACCEPT_BUDGET + 1; ++i)
        if (!accept_http_clients(runtime, listener)) exit(2);
    for (used = i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i)
        if (runtime->http_clients[i].used) {
            int descriptor_flags = fcntl(runtime->http_clients[i].fd,F_GETFD);
            int status_flags = fcntl(runtime->http_clients[i].fd,F_GETFL);
            ++used;
            if (descriptor_flags < 0 || !(descriptor_flags & FD_CLOEXEC)) {
                fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL descriptor inheritance\n"); ++failures;
            }
            if (status_flags < 0 || !(status_flags & O_NONBLOCK)) {
                fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL accepted descriptor can block\n"); ++failures;
            }
        }
    for (wrong = i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i)
        if (http_gate_closed(clients[i], 0, answer, sizeof(answer))) ++wrong;
    if (used != BLIT_MAX_HTTP_CLIENTS || wrong) {
        fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL capacity=%d of %d, %d closed\n",
                used, BLIT_MAX_HTTP_CLIENTS, wrong);
        ++failures;
    }

    /* 3. A full table: newcomers from a fourth address each take the slot
       of 127.0.0.1's oldest pending connection, which is answered 503. */
    for (i = 0; i < NEWCOMERS; ++i)
        newcomers[i] = http_gate_client(&address, length, 9);
    if (!accept_http_clients(runtime, listener) || !accept_http_clients(runtime, listener)) exit(2);
    for (i = 0; i < NEWCOMERS; ++i)
        if (http_gate_closed(newcomers[i], 20, answer, sizeof(answer)) || answer[0]) {
            fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL overflow: newcomer %d refused for a pending "
                    "connection (%.12s)\n", i, answer);
            ++failures;
        }
    for (i = 0; i < NEWCOMERS; ++i)
        if (!http_gate_closed(clients[i], 200, answer, sizeof(answer)) ||
            strncmp(answer, "HTTP/1.1 503", 12) != 0 || !strstr(answer, "http_capacity")) {
            fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL overflow: the busiest peer's oldest pending "
                    "connection %d kept its slot or was not answered 503 http_capacity\n", i);
            ++failures;
        }
    for (wrong = 0, i = NEWCOMERS; i < BLIT_MAX_HTTP_CLIENTS; ++i)
        if (http_gate_closed(clients[i], 0, answer, sizeof(answer))) ++wrong;
    used = http_gate_used(runtime);
    if (wrong || used != BLIT_MAX_HTTP_CLIENTS || !runtime->render_pending ||
        runtime->render_next_us[0] != 12345) {
        fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL overflow: %d other connections closed, used=%d, "
                "render_deadline=%llu\n", wrong, used, (unsigned long long)runtime->render_next_us[0]);
        ++failures;
    }

    /* 4. The next victim has sent its whole request since its accept: it
       is read before it is given up, so it is served, and the newcomer
       still takes its slot. */
    if (send(clients[NEWCOMERS], version_request, sizeof(version_request) - 1, MSG_NOSIGNAL) !=
        (ssize_t)sizeof(version_request) - 1) exit(2);
    newcomers[NEWCOMERS] = http_gate_client(&address, length, 9);
    if (!accept_http_clients(runtime, listener)) exit(2);
    if (!http_gate_closed(clients[NEWCOMERS], 200, answer, sizeof(answer)) ||
        strncmp(answer, "HTTP/1.1 200", 12) != 0) {
        fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL read-once: a victim's request that had arrived "
                "was answered %.12s, not served\n", answer[0] ? answer : "nothing");
        ++failures;
    }
    if (http_gate_closed(newcomers[NEWCOMERS], 20, answer, sizeof(answer)) || answer[0] ||
        http_gate_closed(clients[NEWCOMERS + 1], 0, answer, sizeof(answer)) ||
        http_gate_used(runtime) != BLIT_MAX_HTTP_CLIENTS) {
        fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL read-once: the newcomer was refused or another "
                "connection was given up\n");
        ++failures;
    }
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) close(clients[i]);
    for (i = 0; i <= NEWCOMERS; ++i) close(newcomers[i]);
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) remove_http_client(runtime,i);

    /* 5. Every slot holds a request being read (its header block whole,
       its body to come): nothing is evictable, and the newcomer is refused
       503 http_capacity. */
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        clients[i] = http_gate_client(&address, length, 1 + i % 3);
        if (send(clients[i], unfinished_request, sizeof(unfinished_request) - 1, MSG_NOSIGNAL) !=
            (ssize_t)sizeof(unfinished_request) - 1) exit(2);
    }
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS / BLIT_HTTP_ACCEPT_BUDGET + 1; ++i)
        if (!accept_http_clients(runtime, listener)) exit(2);
    newcomers[0] = http_gate_client(&address, length, 9);
    if (!accept_http_clients(runtime, listener)) exit(2);
    if (!http_gate_closed(newcomers[0], 200, answer, sizeof(answer)) ||
        strncmp(answer, "HTTP/1.1 503", 12) != 0 || !strstr(answer, "http_capacity")) {
        fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL served table: the newcomer was answered %.12s, "
                "not 503 http_capacity\n", answer[0] ? answer : "nothing");
        ++failures;
    }
    for (wrong = i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i)
        if (http_gate_closed(clients[i], 0, answer, sizeof(answer))) ++wrong;
    if (wrong || http_gate_used(runtime) != BLIT_MAX_HTTP_CLIENTS) {
        fprintf(stderr,"HTTP_ACCEPT_LIMIT_FAIL served table: %d requests being read were given up\n",
                wrong);
        ++failures;
    }
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) close(clients[i]);
    close(newcomers[0]);
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) remove_http_client(runtime,i);

    {
        static const char request[] = "GET /v1/version HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        char response[256];
        struct timeval timeout = {0,100000};
        fd_set readable;
        int client = socket(AF_INET,SOCK_STREAM,0);
        int ready;
        if (client < 0 || connect(client,(struct sockaddr *)&address,length) < 0 ||
            send(client,request,sizeof(request)-1,MSG_NOSIGNAL) != sizeof(request)-1 ||
            !accept_http_clients(runtime,listener)) exit(2);
        FD_ZERO(&readable); FD_SET(client,&readable);
        ready = select(client+1,&readable,NULL,NULL,&timeout);
        if (ready <= 0 || recv(client,response,sizeof(response),MSG_DONTWAIT) < 12 ||
            strncmp(response,"HTTP/1.1 200",12) != 0) {
            fprintf(stderr,"HTTP_INITIAL_READ_FAIL ready request was admitted but not serviced in its bounded turn\n");
            ++failures;
        }
        close(client);
        for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) remove_http_client(runtime,i);
    }
    close(listener);
    free(runtime);
}

static void kms_idle_completion_gate(void)
{
    BlitRuntime *runtime = calloc(1, sizeof(*runtime));
    if (!runtime) exit(2);
    runtime->display_count = runtime->output_count = 1;
    runtime->outputs[0].display_id = runtime->displays[0].id = 93;
    runtime->displays[0].refresh_hz = 60.0;
    runtime->render_interval_ms = 1000;
    runtime->render_next_us[0] = 16000;
    fixture_kms_info_enabled = 1;
    memset(&fixture_kms_info, 0, sizeof(fixture_kms_info));
    fixture_kms_info.presentation_state = BLIT_KMS_PRESENTATION_PRESENTING;
    /* No DRM device is needed: inventory is unchanged, no retry is pending,
       and completion bookkeeping must not fabricate a visual mutation. */
    service_kms_presentation_change(runtime, 16667);
    if (runtime->render_pending)
        advance_render_schedule(runtime, 16667, due_output_mask(runtime, 16667));
    if (runtime->render_pending || runtime->render_next_us[0] != 16000) {
        fprintf(stderr, "KMS_IDLE_COMPLETION_FAIL pending=%d deadline=%llu expected=16000\n",
            runtime->render_pending, (unsigned long long)runtime->render_next_us[0]);
        ++failures;
    }
    runtime->render_pending = runtime->pointer_dirty = 1;
    runtime->pointer_dirty_outputs = 1;
    service_kms_presentation_change(runtime, 17000);
    if (!runtime->render_pending || !runtime->pointer_dirty || runtime->pointer_dirty_outputs != 1) {
        fprintf(stderr, "KMS_IDLE_COMPLETION_FAIL existing pointer work was lost\n");
        ++failures;
    }
    runtime->render_pending = runtime->pointer_dirty = 0;
    runtime->pointer_dirty_outputs = 0;
    fixture_kms_info.presentation_state = BLIT_KMS_PRESENTATION_RECOVERING;
    service_kms_presentation_change(runtime, 18000);
    if (!runtime->render_pending) {
        fprintf(stderr, "KMS_IDLE_COMPLETION_FAIL timeout recovery request was suppressed\n");
        ++failures;
    }
    fixture_kms_info_enabled = 0;
    free(runtime);
}

static void kms_retry_deadline_gate(void)
{
    BlitRuntime *runtime = calloc(1, sizeof(*runtime));
    if (runtime == NULL) exit(2);
    runtime->output_count = 2;
    runtime->kms_retry_outputs = 3;
    runtime->render_next_us[0] = 32000;
    runtime->render_next_us[1] = 64000;
    retry_ready_kms_outputs(runtime, 1, 17000);
    if (runtime->render_next_us[0] != 17000 ||
        runtime->render_next_us[1] != 64000 ||
        runtime->kms_retry_outputs != 2 || !runtime->render_pending) {
        fprintf(stderr, "KMS_RETRY_FAIL ready output not immediate or busy output rescheduled\n");
        ++failures;
    }
    retry_ready_kms_outputs(runtime, 1, 18000);
    if (runtime->render_next_us[0] != 17000 || runtime->kms_retry_outputs != 2) {
        fprintf(stderr, "KMS_RETRY_FAIL consumed retry was repeated\n");
        ++failures;
    }
    retry_ready_kms_outputs(runtime, 2, 19000);
    if (runtime->render_next_us[1] != 19000 || runtime->kms_retry_outputs != 0) {
        fprintf(stderr, "KMS_RETRY_FAIL second ready output not released\n");
        ++failures;
    }
    runtime->diagnostic_frame_rate_frames = 1;
    record_kms_frame_submission(runtime, 0, 0);
    if (runtime->diagnostic_frame_rate_frames != 0 || runtime->diagnostic_present_calls != 0) {
        fprintf(stderr, "KMS_RETRY_FAIL deferred attempt counted as presentation\n");
        ++failures;
    }
    runtime->diagnostic_frame_rate_frames = 1;
    record_kms_frame_submission(runtime, 3, 0);
    if (runtime->diagnostic_frame_rate_frames != 1 || runtime->diagnostic_present_calls != 2) {
        fprintf(stderr, "KMS_RETRY_FAIL actual output submissions not counted\n");
        ++failures;
    }
    /* ADR 0203: a present only for the performance panel is a present, not
       a frame; one with any other output is still a frame. */
    record_kms_frame_submission(runtime, 1, 1);
    if (runtime->diagnostic_frame_rate_frames != 0 || runtime->diagnostic_present_calls != 3) {
        fprintf(stderr, "KMS_RETRY_FAIL a panel-only present counted as a frame\n");
        ++failures;
    }
    runtime->diagnostic_frame_rate_frames = 1;
    record_kms_frame_submission(runtime, 3, 1);
    if (runtime->diagnostic_frame_rate_frames != 1 || runtime->diagnostic_present_calls != 5) {
        fprintf(stderr, "KMS_RETRY_FAIL a frame with a panel update was not counted\n");
        ++failures;
    }
    free(runtime);
}

static void expired_batch_deadline_gate(void)
{
    BlitRuntime *runtime = calloc(1, sizeof(*runtime));
    BlitSession *session;
    int fds[2];
    const char bytes[] = "\033[2JX";
    if (runtime == NULL || pipe(fds) != 0) exit(2);
    session = &runtime->sessions[0];
    session->used = 1; session->id = 1; session->pty_fd = fds[0];
    snprintf(session->state, sizeof(session->state), "running");
    subject.id = 1; subject.used = 1; subject.owner_session_id = 1;
    subject.cursor_x = 0; subject.cursor_y = 0;
    subject.scroll_top = 0; subject.scroll_bottom = subject.height - 1;
    runtime->surfaces[0] = &subject;
    /* A quiet window that has expired is eligible for presentation. A new
       PTY chunk arriving in that loop turn must not reopen the window. */
    runtime->terminal_frame_quiet_until_us = 1;
    if (write(fds[1], bytes, sizeof(bytes) - 1) != sizeof(bytes) - 1) exit(2);
    service_session_output(runtime, fds[0]);
    if (runtime->terminal_frame_quiet_until_us != 1) {
        fprintf(stderr, "TERMINAL_BATCH_FAIL expired_deadline=1 rearmed=%llu\n",
                (unsigned long long)runtime->terminal_frame_quiet_until_us);
        ++failures;
    }
    if (runtime->diagnostic_terminal_reads != 1 || subject.rows[0].cells[0].codepoint != 'X') {
        fprintf(stderr, "TERMINAL_BATCH_FAIL fixture did not parse its PTY chunk\n");
        ++failures;
    }
    runtime->render_pending = 1; runtime->output_count = 1;
    runtime->terminal_frame_quiet_until_us = 18000;
    runtime->render_next_us[0] = 9000;
    if (render_wait_ms(runtime, 10000) != 8) {
        fprintf(stderr, "TERMINAL_BATCH_FAIL active_quiet_window should wait 8ms, got=%d\n",
                render_wait_ms(runtime, 10000));
        ++failures;
    }
    runtime->pointer_dirty = 1;
    runtime->pointer_dirty_outputs = 1;
    if (render_wait_ms(runtime, 10000) != 0) {
        fprintf(stderr, "POINTER_FENCE_FAIL pointer deadline blocked by terminal batch\n");
        ++failures;
    }
    runtime->render_next_us[0] = 13000;
    if (render_wait_ms(runtime, 10000) != 3) {
        fprintf(stderr, "POINTER_FENCE_FAIL pointer did not retain output pacing\n");
        ++failures;
    }
    runtime->pointer_dirty = 0;
    runtime->pointer_dirty_outputs = 0;
    {
        BlitSurface *other = calloc(1, sizeof(*other));
        BlitSession *join = &runtime->sessions[1];
        if (other == NULL) exit(2);
        session->hibr_desktop_primary = 1;
        snprintf(session->hibr_desktop_session,
                 sizeof(session->hibr_desktop_session), "desktop");
        join->used = 1; join->id = 2; join->hibr_desktop_join = 1;
        snprintf(join->hibr_desktop_session,
                 sizeof(join->hibr_desktop_session), "desktop");
        other->id = 2; other->used = 1;
        runtime->surfaces[1] = other;
        runtime->hibr_frame_barrier_until_us[0] = 1;
        arm_hibr_frame_barrier(runtime, session, 10000);
        if (runtime->hibr_frame_barrier_until_us[0] != 1) {
            fprintf(stderr, "TERMINAL_BATCH_FAIL expired_join_barrier rearmed=%llu\n",
                    (unsigned long long)runtime->hibr_frame_barrier_until_us[0]);
            ++failures;
        }
        free(other);
    }
    close(fds[0]); close(fds[1]);
    free(runtime);
}

static void expect_bounds(const char *name, int x, int y, int w, int h)
{
    if (!subject.damage_valid || subject.damage_x != x ||
        subject.damage_y != y || subject.damage_width != w ||
        subject.damage_height != h) {
        fprintf(stderr, "SURFACE_DAMAGE_FAIL %s got=%d,%d,%dx%d want=%d,%d,%dx%d\n",
                name, subject.damage_x, subject.damage_y,
                subject.damage_width, subject.damage_height, x, y, w, h);
        ++failures;
    }
}

static void nonvisual_terminal_bytes_gate(void)
{
    const unsigned char controls[] = "\033[31m\033[?1002h\033[?1006h\033[12;19H\033]2;title-only\007";
    const unsigned char upload[] = "\033_Ga=T,f=24,s=1,v=1,i=123,m=1;AAAA";
    int i;
    subject_clear();memset(&owner,0,sizeof(owner));
    subject.width=80;subject.height=40;subject.scroll_bottom=39;
    subject.cursor_visible=0;
    if (terminal_consume_output(NULL,&owner,&subject,controls,sizeof(controls)-1) ||
        subject.damage_valid || subject.cursor_x!=18 || subject.cursor_y!=11 ||
        owner.terminal_mouse_mode!=1002 || strcmp(owner.terminal_title,"title-only")) {
        fprintf(stderr,"NONVISUAL_PTY_FAIL control-only bytes scheduled a visual revision\n");
        ++failures;
    }
    /* A fragmented APC upload is not an image until its final chunk. */
    if (terminal_consume_output(NULL,&owner,&subject,
        upload,sizeof(upload)-1) || subject.damage_valid) {
        fprintf(stderr,"NONVISUAL_PTY_FAIL incomplete image scheduled a repaint\n");++failures;
    }
    owner.terminal_escape=0; owner.terminal_string_length=0;
    if (!terminal_consume_output(NULL,&owner,&subject,(const unsigned char *)"X",1) ||
        !subject.damage_valid) { fprintf(stderr,"NONVISUAL_PTY_FAIL printable damage lost\n");++failures; }
    graphics_session_release(&owner);
}

static void stable_client_names_gate(void)
{
    BlitRuntime *r = calloc(1, sizeof(*r));
    char a[64], b[64], long_name[128];
    int i;
    if (!r) exit(2);
#define NAME_CHECK(test) do { if (!(test)) { fprintf(stderr,"CLIENT_NAME_FAIL line=%d\n",__LINE__); ++failures; } } while (0)
    NAME_CHECK(blit_client_name_make("DP-1", 2, a, sizeof(a)) && !strcmp(a,"blit-DP-1-p2"));
    NAME_CHECK(blit_client_name_make("card:DP.1", 64, a, sizeof(a)) && !strcmp(a,"blit-card:DP.1-p64"));
    memset(long_name, 'a', sizeof(long_name)-1); long_name[127]=0;
    NAME_CHECK(blit_client_name_make(long_name, 64, a, sizeof(a)) && strlen(a)<=63);
    long_name[126]='b';
    NAME_CHECK(blit_client_name_make(long_name, 64, b, sizeof(b)) && strcmp(a,b));
    NAME_CHECK(blit_client_name_make("Display # 1", 1, a, sizeof(a)));
    for(i=0;a[i];++i) NAME_CHECK(blit_client_name_char(a[i]));
    NAME_CHECK(!blit_client_name_make("",1,a,sizeof(a)));
    NAME_CHECK(!blit_client_name_make("DP-1",0,a,sizeof(a)));
    NAME_CHECK(!blit_client_name_make("DP-1",65,a,sizeof(a)));
    NAME_CHECK(!blit_client_name_make("DP-1",1,a,4) && !a[0]);
    r->display_count=1; r->displays[0].id=93;
    snprintf(r->displays[0].connector,sizeof(r->displays[0].connector),"DP-1");
    r->pane_count=2;
    for(i=0;i<2;++i) {
        r->panes[i].used=1;
        snprintf(r->panes[i].id,sizeof(r->panes[i].id),"arbitrary-%d",i);
        snprintf(r->panes[i].display_id,sizeof(r->panes[i].display_id),"display-93");
    }
    NAME_CHECK(native_client_name_for_target(r,"arbitrary-1",NULL,a,sizeof(a)) && !strcmp(a,"blit-DP-1-p2"));
    r->displays[0].id=127; r->started_us=123; r->next_session_id=999;
    for(i=0;i<2;++i) snprintf(r->panes[i].display_id,sizeof(r->panes[i].display_id),"display-127");
    NAME_CHECK(native_client_name_for_target(r,"arbitrary-1",NULL,b,sizeof(b)) && !strcmp(a,b));
    r->display_count=2; r->displays[1]=r->displays[0]; r->displays[1].id=200;
    NAME_CHECK(!native_client_name_for_target(r,"arbitrary-1",NULL,b,sizeof(b)));
    r->display_count=1; r->sessions[0].used=1;
    snprintf(r->sessions[0].login_client_name,sizeof(r->sessions[0].login_client_name),"%s",a);
    NAME_CHECK(!native_client_name_for_target(r,"arbitrary-1",NULL,b,sizeof(b)));
    r->sessions[0].child_exited=1;
    NAME_CHECK(native_client_name_for_target(r,"arbitrary-1",NULL,b,sizeof(b)) && !strcmp(a,b));
    NAME_CHECK(native_client_name_for_target(r,"arbitrary-0",NULL,b,sizeof(b)) && !strcmp(b,"blit-DP-1-p1"));
    free(r);
#undef NAME_CHECK
}

/* 0.3.15: an animation tick is put just after the vblank nearest its due
   time, so its frame has the whole refresh to compose in. */
static void check_vblank_alignment(void)
{
    const uint64_t period = 16667, vblank = 1000000;
    struct { uint64_t target, now, want; } cases[] = {
        {vblank + 2 * period + 3000, vblank, vblank + 2 * period + 500},   /* nearest, after */
        {vblank + 2 * period - 3000, vblank, vblank + 2 * period + 500},   /* nearest, before */
        {vblank + 9 * period + 8000, vblank, vblank + 9 * period + 500},   /* rounds down */
        {vblank + 9 * period + 9000, vblank, vblank + 10 * period + 500},  /* rounds up */
        {vblank - 3 * period, vblank + 100, vblank + 500},                 /* never before now */
        {vblank + 2 * period, vblank + 2 * period + 600, vblank + 3 * period + 500},
    };
    size_t i;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint64_t got = vblank_aligned_time(cases[i].target, cases[i].now, vblank, period);
        if (got != cases[i].want) {
            fprintf(stderr, "VBLANK_ALIGN_FAIL case=%zu target=%llu got=%llu want=%llu\n", i,
                    (unsigned long long)cases[i].target, (unsigned long long)got,
                    (unsigned long long)cases[i].want);
            ++failures;
        }
    }
    if (vblank_aligned_time(1234, 0, 0, period) != 1234) {
        fprintf(stderr, "VBLANK_ALIGN_FAIL unknown vblank must leave the time alone\n");
        ++failures;
    }
}

int main(void)
{
    check_vblank_alignment();
    BlitRectangle rectangle;
    int direction;
    subject_clear();
    subject.width = 80;
    subject.height = 40;
    for (direction = 0; direction < 2; ++direction) {
        int first = direction ? 2 : 60;
        int last = direction ? 60 : 2;
        subject.damage_valid = 0;
        mark_surface_damage(&subject, first, first / 2);
        mark_surface_damage(&subject, last, last / 2);
        expect_bounds("point union in both orders", 2, 1, 59, 30);
        subject.damage_valid = 0;
        mark_surface_damage_width(&subject, first, first / 2, 4);
        mark_surface_damage_width(&subject, last, last / 2, 4);
        expect_bounds("wide union in both orders", 2, 1, 62, 30);
        subject.damage_valid = 0;
        mark_surface_damage_rect(&subject, first, first / 2, 4, 3);
        mark_surface_damage_rect(&subject, last, last / 2, 4, 3);
        expect_bounds("rectangle union in both orders", 2, 1, 62, 32);
    }
    subject.damage_valid = 0;
    mark_surface_damage(&subject, 70, 35);
    rectangle.left = 2; rectangle.top = 1;
    rectangle.right = 5; rectangle.bottom = 3;
    terminal_damage_rectangle(&subject, &rectangle);
    expect_bounds("DEC rectangle preserves prior damage", 2, 1, 69, 35);
    subject.damage_valid = 0;
    mark_surface_damage(&subject, 70, 35);
    subject.scroll_top = 2; subject.scroll_bottom = 8;
    terminal_scroll_up(&owner, &subject);
    expect_bounds("scroll preserves outside damage", 0, 2, 80, 34);
    subject.damage_valid = 0;
    mark_surface_full_damage(&subject);
    mark_surface_damage(&subject, 70, 35);
    mark_surface_damage(&subject, 2, 1);
    expect_bounds("full damage never shrinks", 0, 0, 80, 40);
    expired_batch_deadline_gate();
    http_accept_budget_gate();
    kms_idle_completion_gate();
    kms_retry_deadline_gate();
    utf8_large_pty_read_gate();
    utf8_fragmentation_gate();
    nonvisual_terminal_bytes_gate();
    stable_client_names_gate();
    if (failures) return 1;
    puts("SURFACE_DAMAGE_PASS union=both-orders DEC=union scroll=union quiet=bounded join=bounded wait=nonspinning UTF8=large-PTY+10-fragmentations stable_client_names=verified");
    return 0;
}
