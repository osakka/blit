#ifndef BLIT_UPDATE_H
#define BLIT_UPDATE_H

/* Updates: the upload, the root helper, their state.
   Part of blit_server.c (ADR 0248). */

static int read_secret_file(const char *path, char *value, size_t capacity)
{
    int fd;
    ssize_t length;

    if (path == NULL || *path == '\0' || value == NULL || capacity < 2)
        return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    length = read(fd, value, capacity - 1);
    close(fd);
    if (length <= 0)
        return 0;
    value[length] = '\0';
    while (length > 0 &&
           (value[length - 1] == '\n' || value[length - 1] == '\r' ||
            value[length - 1] == ' ' || value[length - 1] == '\t'))
        value[--length] = '\0';
    return length > 0;
}

/* Runs argv (NULL-ended, looked up in PATH) and takes its standard output;
   its errors go to /dev/null. 0 unless it exits 0. */
static int run_capture_command(const char *const argv[], char *output,
                               size_t capacity)
{
    int pipe_fds[2];
    pid_t child;
    int status;
    ssize_t received;
    size_t used = 0;

    if (pipe(pipe_fds) < 0)
        return 0;
    child = fork();
    if (child < 0) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return 0;
    }
    if (child == 0) {
        int null_fd = open("/dev/null", O_WRONLY);
        dup2(pipe_fds[1], STDOUT_FILENO);
        if (null_fd >= 0) dup2(null_fd, STDERR_FILENO);
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        if (null_fd >= 0) close(null_fd);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(pipe_fds[1]);
    while (used + 1 < capacity) {
        received = read(pipe_fds[0], output + used, capacity - used - 1);
        if (received <= 0) break;
        used += (size_t)received;
    }
    close(pipe_fds[0]);
    output[used] = '\0';
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return 0;
    return 1;
}

static int probe_hibr_identity(const char *command, char *version,
                               size_t capacity, int *abi)
{
    char output[128];
    const char *start;
    const char *abi_start;
    size_t length = 0;
    int parsed_abi;

    if (command == NULL || command[0] == '\0' || version == NULL ||
        abi == NULL || capacity < 2 ||
        !run_capture_command((const char *const[]){command, "--version", NULL},
                             output, sizeof(output)))
        return 0;
    start = strstr(output, "hibr ");
    if (start == NULL)
        return 0;
    start += 5;
    while ((start[length] >= '0' && start[length] <= '9') ||
           start[length] == '.')
        ++length;
    if (length == 0 || length >= capacity)
        return 0;
    memcpy(version, start, length);
    version[length] = '\0';
    abi_start = strstr(start + length, " abi ");
    if (abi_start == NULL)
        return 0;
    parsed_abi = atoi(abi_start + 5);
    if (parsed_abi <= 0)
        return 0;
    *abi = parsed_abi;
    return 1;
}

static int update_package_valid(const char *path, const char *expected_sha,
                                char *detail, size_t detail_capacity)
{
    char digest[128];
    char package_name[128];
    char *space;

    if (!run_capture_command((const char *const[]){"sha256sum", path, NULL},
                             digest, sizeof(digest)) ||
        strncmp(digest, expected_sha, 64) != 0) {
        snprintf(detail, detail_capacity, "SHA-256 verification failed");
        return 0;
    }
    if (!run_capture_command((const char *const[]){"dpkg-deb", "--field", path,
                                                   "Package", NULL},
                             package_name, sizeof(package_name))) {
        snprintf(detail, detail_capacity, "not a readable Debian package");
        return 0;
    }
    /* dpkg-deb --field is selected by the environment wrapper below; retain
       an explicit package-name check in the update child before install. */
    space = strchr(package_name, '\n');
    if (space != NULL) *space = '\0';
    if (strcmp(package_name, "blit") != 0 &&
        strcmp(package_name, "blit-compositor") != 0) {
        snprintf(detail, detail_capacity,
                 "package is not blit or blit-compositor");
        return 0;
    }
    return 1;
}

/* SR-12: ask the helper and return at once; the main loop reads its
   answer (service_update_helper). The socket is nonblocking, and the one
   request line fits a fresh socket's buffer. */
static int start_update_helper(BlitRuntime *runtime, int index,
                               char *detail, size_t capacity)
{
    const BlitHttpClient *client = &runtime->http_clients[index];
    struct sockaddr_un address;
    char line[1024];
    int fd, part, length;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(detail, capacity, "cannot reach the root update helper");
        return 0;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    /* The helper's socket. Overridable only so a gate can stand a stub
       helper in front of it; the deployed path is the packaged one. */
    snprintf(address.sun_path, sizeof(address.sun_path), "%s",
             getenv("BLIT_UPDATE_SOCKET") != NULL ?
                 getenv("BLIT_UPDATE_SOCKET") : "/run/blit/update.sock");
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        close(fd);
        snprintf(detail, capacity, "root update helper is unavailable");
        return 0;
    }
    /* UPDATE <path> <sha256> [<path> <sha256>] [SIGNATURE <hex>]: the
       helper owns which of them it installs (ADR 0232), and whether the
       signature makes them a release (SR-2). At most 6 + 2 * (1 + 255 + 1
       + 64) + 11 + 128 + 1 bytes: it fits. */
    length = snprintf(line, sizeof(line), "UPDATE");
    for (part = 0; part < client->update_count; ++part)
        length += snprintf(line + length, sizeof(line) - (size_t)length,
                           " %s %s", client->update_paths[part],
                           client->update_sha256[part]);
    if (client->update_signature[0] != '\0')
        length += snprintf(line + length, sizeof(line) - (size_t)length,
                           " SIGNATURE %s", client->update_signature);
    length += snprintf(line + length, sizeof(line) - (size_t)length, "\n");
    if (send(fd, line, (size_t)length, MSG_NOSIGNAL) != length) {
        close(fd);
        snprintf(detail, capacity, "cannot send the request to the root update helper");
        return 0;
    }
    runtime->update_helper_fd = fd;
    runtime->update_helper_client = index;
    runtime->update_helper_deadline_us = monotonic_us() +
        BLIT_UPDATE_INSTALL_TIMEOUT_US;
    runtime->update_helper_answer_length = 0;
    runtime->update_helper_answer[0] = '\0';
    return 1;
}

/* Gitea #205: while the root update helper watches an upgrade, it leaves
   update-watch beside its socket, and a server that has started and
   listens tells it so (READY <version>), again every two seconds until the
   helper answers, for at most ten minutes. Without the marker nothing is
   sent: no helper is asked anything it is not waiting for. */
static void *update_ready_announcer(void *unused)
{
    const char *socket_path = getenv("BLIT_UPDATE_SOCKET") != NULL ?
        getenv("BLIT_UPDATE_SOCKET") : "/run/blit/update.sock";
    char line[96];
    int attempt, length;
    (void)unused;
    length = snprintf(line, sizeof(line), "READY %s\n", blit_version);
    for (attempt = 0; attempt < 300; ++attempt) {
        struct sockaddr_un address;
        struct timeval timeout = {3, 0};
        char answer[16];
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            memset(&address, 0, sizeof(address));
            address.sun_family = AF_UNIX;
            snprintf(address.sun_path, sizeof(address.sun_path), "%s", socket_path);
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0 &&
                send(fd, line, (size_t)length, MSG_NOSIGNAL) == length &&
                recv(fd, answer, sizeof(answer), 0) > 0) {
                close(fd);
                return NULL;
            }
            close(fd);
        }
        sleep(2);
    }
    fprintf(stderr, "blit: the update helper never answered READY\n");
    return NULL;
}

static void announce_update_ready(void)
{
    const char *socket_path = getenv("BLIT_UPDATE_SOCKET") != NULL ?
        getenv("BLIT_UPDATE_SOCKET") : "/run/blit/update.sock";
    char marker[sizeof(((struct sockaddr_un *)0)->sun_path) + 16];
    const char *slash = strrchr(socket_path, '/');
    pthread_t thread;
    pthread_attr_t attributes;
    if (slash == NULL) return;
    snprintf(marker, sizeof(marker), "%.*s/update-watch",
             (int)(slash - socket_path), socket_path);
    if (access(marker, F_OK) != 0) return;
    if (pthread_attr_init(&attributes) != 0) return;
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attributes, update_ready_announcer, NULL) != 0)
        fprintf(stderr, "blit: cannot tell the update helper this server is up\n");
    pthread_attr_destroy(&attributes);
}

static int update_install_running(const BlitRuntime *runtime)
{
    return runtime->update_helper_fd >= 0;
}

/* SR-21: the end of the helper's answer is dpkg's error; when it does not
   fit, it is the start that goes. */
static void update_failure_detail(BlitRuntime *runtime, const char *reason)
{
    static const char prefix[] = "privileged update failed: ";
    size_t room = sizeof(runtime->update_detail) - sizeof(prefix);
    size_t length = strlen(reason);
    if (length > room)
        snprintf(runtime->update_detail, sizeof(runtime->update_detail),
                 "%s...%s", prefix, reason + length - (room - 3));
    else
        snprintf(runtime->update_detail, sizeof(runtime->update_detail),
                 "%s%s", prefix, reason);
}

/* The helper answered (or will not): the waiting client is told, and on
   success the server leaves for systemd to start the new one. */
static void finish_update_install(BlitRuntime *runtime, int installed,
                                  const char *reason)
{
    int index = runtime->update_helper_client;
    BlitHttpClient *client = index >= 0 && index < BLIT_MAX_HTTP_CLIENTS &&
        runtime->http_clients[index].used &&
        runtime->http_clients[index].update_installing ?
        &runtime->http_clients[index] : NULL;
    if (runtime->update_helper_fd >= 0)
        close(runtime->update_helper_fd);
    runtime->update_helper_fd = -1;
    runtime->update_helper_client = -1;
    if (!installed) {
        snprintf(runtime->update_state, sizeof(runtime->update_state), "failed");
        update_failure_detail(runtime, reason);
        if (client != NULL) {
            update_unlink_staged(client);
            send_problem(client->fd, 500, "Internal Server Error",
                         "update_install_failed", runtime->update_detail);
            remove_http_client(runtime, index);
        }
        return;
    }
    snprintf(runtime->update_state, sizeof(runtime->update_state), "restarting");
    snprintf(runtime->update_detail, sizeof(runtime->update_detail),
             "package installed; restarting Blit");
    if (client != NULL) {
        send_http(client->fd, 202, "Accepted", "application/json",
                  "{\"state\":\"restarting\",\"detail\":\"package installed; restarting Blit\"}");
        remove_http_client(runtime, index);
    }
    /* Exit; do not exec. The helper has already asked systemd to restart the
       unit, which is the only path that can pick up a changed unit file --
       its own comment says so. Doing both raced, and the race cost the whole
       cgroup (issue #63). The exit is non-zero so Restart=on-failure remains
       a safety net if the helper dies before it reaches systemctl: the
       package must never be installed with the service down. */
    blit_update_exit_requested = 1;
    blit_running = 0;
}

/* The helper writes one line, OK or ERROR <reason>, and closes. */
static void service_update_helper(BlitRuntime *runtime)
{
    size_t room = sizeof(runtime->update_helper_answer) - 1 -
        runtime->update_helper_answer_length;
    ssize_t received;
    char *answer = runtime->update_helper_answer;
    size_t length;
    if (room == 0) {
        received = 0;
    } else {
        received = recv(runtime->update_helper_fd,
                        answer + runtime->update_helper_answer_length, room,
                        MSG_DONTWAIT);
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                             errno == EINTR))
            return;
    }
    if (received > 0) {
        runtime->update_helper_answer_length += (size_t)received;
        answer[runtime->update_helper_answer_length] = '\0';
        if (memchr(answer, '\n', runtime->update_helper_answer_length) == NULL &&
            runtime->update_helper_answer_length + 1 <
                sizeof(runtime->update_helper_answer))
            return;
    }
    length = runtime->update_helper_answer_length;
    answer[length] = '\0';
    while (length > 0 && (answer[length - 1] == '\n' ||
                          answer[length - 1] == '\r' ||
                          answer[length - 1] == ' '))
        answer[--length] = '\0';
    if (strncmp(answer, "OK", 2) == 0) {
        finish_update_install(runtime, 1, "");
        return;
    }
    finish_update_install(runtime, 0, length > 0 ? answer :
                          "the root update helper closed without answering");
}

static void update_status_json(const BlitRuntime *runtime, char *body,
                               size_t capacity)
{
    int i;
    int active = 0;
    size_t received = 0;
    size_t expected = 0;
    char escaped_detail[sizeof(runtime->update_detail) * 2];

    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        const BlitHttpClient *client = &runtime->http_clients[i];
        if (!client->used || client->update_fd < 0)
            continue;
        active = 1;
        received += client->update_received;
        expected += client->update_expected;
    }
    json_escape(runtime->update_detail, escaped_detail, sizeof(escaped_detail));
    snprintf(body, capacity,
             "{\"state\":\"%s\",\"detail\":\"%s\","
             "\"upload\":{\"active\":%s,\"received_bytes\":%lu,"
             "\"expected_bytes\":%lu}}",
             runtime->update_state[0] != '\0' ? runtime->update_state :
             "disabled", escaped_detail, active ? "true" : "false",
             (unsigned long)received, (unsigned long)expected);
}

static void cancel_update_upload(BlitRuntime *runtime, int fd,
                                 const char *request)
{
    int i;
    int cancelled = 0;

    if (!update_authorized(runtime, request)) {
        send_problem(fd, 403, "Forbidden", "update_disabled",
                     "A valid update token, and the API bearer token when the server has one, is required.");
        return;
    }
    if (update_install_running(runtime)) {
        send_problem(fd, 409, "Conflict", "update_installing",
                     "The packages are being installed; an install cannot be cancelled.");
        return;
    }
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        if (runtime->http_clients[i].used &&
            runtime->http_clients[i].update_fd >= 0) {
            remove_http_client(runtime, i);
            ++cancelled;
        }
    }
    if (!cancelled) {
        send_problem(fd, 409, "Conflict", "update_not_active",
                     "There is no package upload in progress.");
        return;
    }
    snprintf(runtime->update_state, sizeof(runtime->update_state),
             "cancelled");
    snprintf(runtime->update_detail, sizeof(runtime->update_detail),
             "package upload cancelled");
    send_http(fd, 202, "Accepted", "application/json",
              "{\"state\":\"cancelled\",\"detail\":\""
              "package upload cancelled\"}");
}

static void reset_update_state(BlitRuntime *runtime, int fd,
                               const char *request)
{
    int i;

    if (!update_authorized(runtime, request)) {
        send_problem(fd, 403, "Forbidden", "update_disabled",
                     "A valid update token, and the API bearer token when the server has one, is required.");
        return;
    }
    if (update_install_running(runtime)) {
        send_problem(fd, 409, "Conflict", "update_installing",
                     "The packages are being installed.");
        return;
    }
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        if (runtime->http_clients[i].used &&
            runtime->http_clients[i].update_fd >= 0) {
            send_problem(fd, 409, "Conflict", "update_active",
                         "An update upload is still in progress.");
            return;
        }
    }
    snprintf(runtime->update_state, sizeof(runtime->update_state), "ready");
    snprintf(runtime->update_detail, sizeof(runtime->update_detail),
             "update state reset");
    send_http(fd, 202, "Accepted", "application/json",
              "{\"state\":\"ready\",\"detail\":\""
              "update state reset\"}");
}

static void update_unlink_staged(BlitHttpClient *client)
{
    int part;
    for (part = 0; part < BLIT_UPDATE_MAX_PACKAGES; ++part)
        if (client->update_paths[part][0] != '\0') {
            unlink(client->update_paths[part]);
            client->update_paths[part][0] = '\0';
        }
}

/* X-Blit-Packages: <length>:<sha256> [<length>:<sha256>], in body order
   (ADR 0232). The lengths must sum to Content-Length. */
static int update_packages_parse(BlitHttpClient *client, const char *value,
                                 size_t content_length)
{
    const char *cursor = value;
    size_t total = 0;
    client->update_count = 0;
    while (*cursor != '\0') {
        char *end;
        unsigned long long length;
        int i;
        while (*cursor == ' ') ++cursor;
        if (*cursor == '\0') break;
        if (client->update_count == BLIT_UPDATE_MAX_PACKAGES ||
            *cursor < '0' || *cursor > '9')
            return 0;
        length = strtoull(cursor, &end, 10);
        /* Each at most the whole body, so the sum cannot wrap. */
        if (length == 0 || length > content_length || *end != ':') return 0;
        cursor = end + 1;
        for (i = 0; i < 64; ++i)
            if (!((cursor[i] >= '0' && cursor[i] <= '9') ||
                  (cursor[i] >= 'a' && cursor[i] <= 'f')))
                return 0;
        if (cursor[64] != '\0' && cursor[64] != ' ') return 0;
        client->update_lengths[client->update_count] = (size_t)length;
        memcpy(client->update_sha256[client->update_count], cursor, 64);
        client->update_sha256[client->update_count][64] = '\0';
        client->update_count++;
        total += (size_t)length;
        cursor += 64;
    }
    return client->update_count > 0 && total == content_length;
}

/* The update helper is a separate systemd service. PrivateTmp gives each
   service a different /tmp, so an upload staged there cannot be seen by
   the root helper. Use the package-owned shared directory by default;
   tests may explicitly select a private staging dir. */
static const char *update_directory(void)
{
    const char *directory = getenv("BLIT_UPDATE_DIRECTORY");
    return directory != NULL && directory[0] != '\0' ? directory :
        "/var/lib/blit/updates";
}

/* Open the staged file of the current part. update_fd stays open from the
   first byte to the last: it is what marks the upload active. */
static int update_open_part(BlitHttpClient *client)
{
    char *path = client->update_paths[client->update_part];
    snprintf(path, sizeof(client->update_paths[0]), "%s/blit-update-XXXXXX",
             update_directory());
    /* SR-10: close-on-exec, so no session started during an upload
       inherits a writable descriptor to the package. */
    client->update_fd = mkostemp(path, O_CLOEXEC);
    if (client->update_fd < 0) {
        path[0] = '\0';
        return 0;
    }
    client->update_part_received = 0;
    return 1;
}

/* Stage the body's bytes, each part in its own file. */
static int update_stage_bytes(BlitHttpClient *client, const unsigned char *data,
                              size_t length)
{
    while (length > 0) {
        size_t room = client->update_lengths[client->update_part] -
            client->update_part_received;
        size_t chunk = length < room ? length : room;
        if (write(client->update_fd, data, chunk) != (ssize_t)chunk)
            return 0;
        data += chunk;
        length -= chunk;
        client->update_part_received += chunk;
        client->update_received += chunk;
        if (client->update_part_received ==
                client->update_lengths[client->update_part] &&
            client->update_part + 1 < client->update_count) {
            int previous = client->update_fd;
            client->update_part++;
            if (!update_open_part(client)) {
                client->update_fd = previous;   /* closed by the caller's removal */
                return 0;
            }
            close(previous);
        }
    }
    return 1;
}

static void finish_update_upload(BlitRuntime *runtime, BlitHttpClient *client)
{
    char output[1024];
    int part;
    close(client->update_fd);
    client->update_fd = -1;
    for (part = 0; part < client->update_count; ++part) {
        if (update_package_valid(client->update_paths[part],
                                 client->update_sha256[part],
                                 runtime->update_detail,
                                 sizeof(runtime->update_detail)))
            continue;
        snprintf(runtime->update_state, sizeof(runtime->update_state),
                 "failed");
        update_unlink_staged(client);
        send_problem(client->fd, 422, "Unprocessable Entity", "update_invalid",
                     runtime->update_detail);
        return;
    }
    /* SR-12: the install runs while the display and the API keep going;
       the answer comes back through the main loop. */
    if (!start_update_helper(runtime, (int)(client - runtime->http_clients),
                             output, sizeof(output))) {
        snprintf(runtime->update_state, sizeof(runtime->update_state), "failed");
        update_failure_detail(runtime, output);
        update_unlink_staged(client);
        send_problem(client->fd, 500, "Internal Server Error", "update_install_failed",
                     runtime->update_detail);
        return;
    }
    client->update_installing = 1;
    snprintf(runtime->update_state, sizeof(runtime->update_state), "installing");
    snprintf(runtime->update_detail, sizeof(runtime->update_detail),
             "the root update helper is installing the packages");
}

static void service_update_upload(BlitRuntime *runtime, BlitHttpClient *client)
{
    unsigned char chunk[8192];
    ssize_t received;
    size_t remaining = client->update_expected - client->update_received;
    if (remaining > sizeof(chunk)) remaining = sizeof(chunk);
    /* The HTTP client is selected as readable, but a partial packet can be
       consumed by the previous read before the next scheduler turn.  Never
       let a large package upload block the single gateway/render loop while
       waiting for the next packet. */
    received = recv(client->fd, chunk, remaining, MSG_DONTWAIT);
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                         errno == EINTR))
        return;
    if (received <= 0) {
        snprintf(runtime->update_state, sizeof(runtime->update_state), "failed");
        snprintf(runtime->update_detail, sizeof(runtime->update_detail),
                 "update upload interrupted");
        remove_http_client(runtime, (int)(client - runtime->http_clients));
        return;
    }
    if (!update_stage_bytes(client, chunk, (size_t)received)) {
        snprintf(runtime->update_state, sizeof(runtime->update_state), "failed");
        snprintf(runtime->update_detail, sizeof(runtime->update_detail),
                 "staged package write failed");
        remove_http_client(runtime, (int)(client - runtime->http_clients));
        return;
    }
    client->update_last_progress_us = monotonic_us();
    if (client->update_received == client->update_expected)
        finish_update_upload(runtime, client);
}

#endif
