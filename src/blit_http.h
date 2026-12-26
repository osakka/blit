#ifndef BLIT_HTTP_H
#define BLIT_HTTP_H

/* HTTP connections: accepted, admitted, read, closed.
   Part of blit_server.c (ADR 0248). */

static void glyph_import_detach(int index);

static void remove_http_client(BlitRuntime *runtime, int index)
{
    if (index < 0 || index >= BLIT_MAX_HTTP_CLIENTS ||
        !runtime->http_clients[index].used)
        return;
    if (runtime->http_clients[index].update_fd >= 0) {
        close(runtime->http_clients[index].update_fd);
        update_unlink_staged(&runtime->http_clients[index]);
    }
    if (runtime->http_clients[index].glyph_active) {
        /* ADR 0245: an upload that did not finish leaves nothing behind. */
        if (runtime->http_clients[index].glyph_fd >= 0)
            close(runtime->http_clients[index].glyph_fd);
        glyph_remove_tree(runtime->http_clients[index].glyph_directory, 0);
        blit_glyph_store.importing = 0;
    }
    /* Gitea #216: a client that goes while its import runs leaves the
       import to finish; its answer goes nowhere. */
    if (runtime->http_clients[index].glyph_waiting) glyph_import_detach(index);
    free(runtime->http_clients[index].response_body);
    close(runtime->http_clients[index].fd);
    memset(&runtime->http_clients[index], 0,
           sizeof(runtime->http_clients[index]));
}

/* Gitea #217: a request refused from its headers (a 401 before its body,
   an upload refused before a byte is staged) has been answered, but its
   client may still be sending the body. Closed now, the unread bytes make
   the kernel answer with a reset, and a client still reading gets that
   instead of the answer. So the write side is shut, the slot kept, and
   what still arrives read and dropped until the client closes, 1 MiB has
   been dropped, or 2 s have passed; then the slot goes as usual. */
#define BLIT_HTTP_LINGER_BYTES (1u << 20)
#define BLIT_HTTP_LINGER_US 2000000ULL

static void linger_http_client(BlitRuntime *runtime, int index)
{
    BlitHttpClient *client;
    if (index < 0 || index >= BLIT_MAX_HTTP_CLIENTS || !runtime->http_clients[index].used)
        return;
    client = &runtime->http_clients[index];
    if (client->response_body != NULL || client->glyph_waiting) {
        /* An answer still being written, or one still to come: as before. */
        remove_http_client(runtime, index);
        return;
    }
    if (client->update_fd >= 0) {
        close(client->update_fd);
        client->update_fd = -1;
        update_unlink_staged(client);
    }
    if (client->glyph_active) {
        if (client->glyph_fd >= 0) close(client->glyph_fd);
        client->glyph_fd = -1;
        glyph_remove_tree(client->glyph_directory, 0);
        client->glyph_directory[0] = '\0';
        client->glyph_active = 0;
        blit_glyph_store.importing = 0;
    }
    shutdown(client->fd, SHUT_WR);
    client->lingering = 1;
    client->linger_until_us = monotonic_us() + BLIT_HTTP_LINGER_US;
    client->linger_dropped = 0;
    client->length = 0;
}

/* A lingering client's bytes read and dropped; the slot freed at its end. */
static void service_http_linger(BlitRuntime *runtime, int index)
{
    BlitHttpClient *client = &runtime->http_clients[index];
    unsigned char sink[16384];
    for (;;) {
        ssize_t got = recv(client->fd, sink, sizeof(sink), MSG_DONTWAIT);
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        if (got <= 0 || (client->linger_dropped += (size_t)got) >= BLIT_HTTP_LINGER_BYTES) {
            remove_http_client(runtime, index);
            return;
        }
    }
}

static int add_http_client(BlitRuntime *runtime, int fd, uint32_t peer)
{
    int i;
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        if (!runtime->http_clients[i].used) {
            memset(&runtime->http_clients[i], 0,
                   sizeof(runtime->http_clients[i]));
            runtime->http_clients[i].used = 1;
            runtime->http_clients[i].fd = fd;
            runtime->http_clients[i].update_fd = -1;
            runtime->http_clients[i].accepted_us = monotonic_us();
            runtime->http_clients[i].peer = peer;
            return i;
        }
    }
    return -1;
}

static void service_http_client(BlitRuntime *runtime, int index);

/* SR-17: a connection whose header block has not arrived, or has not been
   authorized. Nothing of it is being served: no upload, install, parked
   settings write or screenshot, and no answer queued. */
static int http_client_pending(const BlitHttpClient *client)
{
    return client->used && !client->admitted && client->update_fd < 0 &&
        !client->glyph_active && !client->glyph_waiting &&
        !client->update_installing && client->response_body == NULL &&
        client->settings_wait == 0 && client->screenshot_output_index == 0;
}

/* The oldest pending connection of the peer holding the most pending
   connections, so that a peer that floods gives up its own; -1 when there
   is none. */
static int http_pending_victim(const BlitRuntime *runtime)
{
    int i, j, victim = -1, victim_count = 0;
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        const BlitHttpClient *client = &runtime->http_clients[i];
        int count = 0;
        if (!http_client_pending(client))
            continue;
        for (j = 0; j < BLIT_MAX_HTTP_CLIENTS; ++j)
            if (http_client_pending(&runtime->http_clients[j]) &&
                runtime->http_clients[j].peer == client->peer)
                ++count;
        if (victim < 0 || count > victim_count ||
            (count == victim_count &&
             client->accepted_us < runtime->http_clients[victim].accepted_us)) {
            victim = i;
            victim_count = count;
        }
    }
    return victim;
}

/* Room for a new connection (SR-17), made only when every slot is in use:
   the oldest pending connection of the busiest peer gives up its slot. It
   is read once first, so one whose request has already arrived is served,
   not dropped; one still pending is answered 503 http_capacity and closed.
   Nothing is closed while a slot is free, so a burst of local clients that
   have connected and not yet written loses nothing. */
static void http_make_room(BlitRuntime *runtime)
{
    int attempts;
    for (attempts = 0; attempts < BLIT_MAX_HTTP_CLIENTS; ++attempts) {
        int i, victim;
        for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i)
            if (!runtime->http_clients[i].used)
                return;
        victim = http_pending_victim(runtime);
        if (victim < 0)
            return;
        service_http_client(runtime, victim);
        if (http_client_pending(&runtime->http_clients[victim])) {
            send_problem_unauthenticated(runtime->http_clients[victim].fd, 503,
                                         "Service Unavailable", "http_capacity",
                                         "The HTTP connection limit has been reached.");
            remove_http_client(runtime, victim);
        }
    }
}

/* Admit a bounded burst and give new clients one nonblocking request slice.
   Incomplete requests retain their ordinary readiness-loop ownership. */
static int accept_http_clients(BlitRuntime *runtime, int server_fd)
{
    int attempt;
    for (attempt = 0; attempt < BLIT_HTTP_ACCEPT_BUDGET; ++attempt) {
        struct sockaddr_in peer_address;
        socklen_t peer_length = sizeof(peer_address);
        int fd = accept(server_fd, (struct sockaddr *)&peer_address,
                        &peer_length);
        uint32_t peer;
        int index;
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 1;
            perror("accept");
            return 0;
        }
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
            close(fd);
            continue;
        }
        peer = peer_address.sin_family == AF_INET ?
            peer_address.sin_addr.s_addr : 0;
        http_make_room(runtime);
        index = add_http_client(runtime, fd, peer);
        if (index < 0) {
            /* Every slot is serving a request. */
            send_problem_unauthenticated(fd, 503, "Service Unavailable",
                                         "http_capacity",
                                         "The HTTP connection limit has been reached.");
            close(fd);
        } else {
            /* New descriptors were not in this turn's select snapshot.
               Try one nonblocking slice before another present can wait. */
            service_http_client(runtime, index);
        }
    }
    return 1;
}

/* Return 1 when a complete HTTP request is buffered, 0 when more bytes are
   needed, and -1 when the declared body cannot fit in the bounded request. */
static int http_request_complete(const BlitHttpClient *client,
                                 size_t *required)
{
    const char *headers_end;
    size_t header_length;
    size_t content_length = 0;

    headers_end = strstr(client->request, "\r\n\r\n");
    if (headers_end == NULL)
        return 0;
    header_length = (size_t)(headers_end - client->request) + 4;
    if (request_content_length(client->request, &content_length) < 0 ||
        content_length > sizeof(client->request) - header_length)
        return -1;
    *required = header_length + content_length;
    return client->length >= *required ? 1 : 0;
}

/* The API's bearer token, when the server has one: the scheme's name is
   case-insensitive (RFC 9110), the token compared in constant time
   (security review SR-11). */
static int bearer_token_is(const char *request, const char *token)
{
    char authorization[320];
    return token[0] != '\0' &&
        request_header(request, "Authorization:", authorization,
                       sizeof(authorization)) &&
        strncasecmp(authorization, "Bearer ", 7) == 0 &&
        blit_token_equal(authorization + 7, token);
}

/* The full key: the one check the API and the update route share. */
static int bearer_token_valid(const BlitRuntime *runtime, const char *request)
{
    return bearer_token_is(request, runtime->auth_token);
}

/* The update route takes the update token and, when the server has an API
   token, that bearer token as well (security review SR-2): the update token
   alone, sent in clear, is not enough to replace Blit. */
static int update_authorized(const BlitRuntime *runtime, const char *request)
{
    char token[256];
    return runtime->update_token[0] != '\0' &&
        request_header(request, "X-Blit-Update-Token:", token, sizeof(token)) &&
        blit_token_equal(token, runtime->update_token) &&
        (runtime->auth_token[0] == '\0' || bearer_token_valid(runtime, request));
}

#endif
