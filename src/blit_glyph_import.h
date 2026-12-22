#ifndef BLIT_GLYPH_IMPORT_H
#define BLIT_GLYPH_IMPORT_H

/* Glyph set uploads and their import, off the loop.
   Part of blit_server.c (ADR 0248). */

/* ---- ADR 0245: glyph-set imports over HTTP (phase 2a: system scope). ---- */

/* After any change to what installed sets draw: every raster forgets that
   block, the GLES atlas empties, and every cell is drawn again. */
static void frame_glyphs_changed(BlitRuntime *runtime, long uid);

/* What installed sets draw changed (scope UID's: BLIT_GLYPH_SYSTEM_UID
   for the system's): the caches, every surface drawn again, and the
   version 6 connections whose view it touched told (GLYPHS changed). */
static void glyph_sets_changed(BlitRuntime *runtime, long uid)
{
    int i;
    blit_raster_installed_changed();
    frame_glyphs_changed(runtime, uid);
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSurface *surface;
        if (!runtime->sessions[i].used) continue;
        if ((surface = find_surface_id(runtime, runtime->sessions[i].id)) != NULL) {
            mark_surface_full_damage(surface);
            ++surface->revision;
        }
    }
    for (i = 0; i < runtime->output_count; ++i) runtime->outputs[i].initialized = 0;
    runtime->render_pending = 1;
}

static const char *glyph_result_reason(int status);

static void glyph_send_result(int fd, const BlitGlyphResult *r)
{
    send_problem(fd, r->status, glyph_result_reason(r->status), r->code, r->detail);
}

/* X-Blit-Glyph-Parts: <part>=<length>:<sha256> ..., the parts in the order
   manifest signature names font licence, each at most once, within its
   limit, summing to Content-Length. A signed set has all five; the
   administrator's own set names, font and licence alone. */
static int glyph_parts_parse(const char *value, size_t content_length, BlitGlyphUpload *upload,
                             BlitGlyphResult *r)
{
    const char *cursor = value;
    size_t total = 0;
    int last = -1, p, signed_set;
    memset(upload, 0, sizeof(*upload));
    while (*cursor) {
        size_t name_length;
        unsigned long long length;
        char *end;
        int part = -1, i;
        while (*cursor == ' ') ++cursor;
        if (!*cursor) break;
        name_length = strcspn(cursor, "=");
        for (p = 0; p < BLIT_GLYPH_PART_COUNT; ++p)
            if (strlen(blit_glyph_part_names[p]) == name_length &&
                memcmp(cursor, blit_glyph_part_names[p], name_length) == 0)
                part = p;
        if (part < 0 || part <= last || cursor[name_length] != '=')
            return glyph_fail(r, 400, "glyph_parts_invalid",
                              "X-Blit-Glyph-Parts names manifest, signature, names, font and licence, "
                              "in that order, each at most once, as <part>=<length>:<sha256>");
        cursor += name_length + 1;
        if (*cursor < '1' || *cursor > '9')
            return glyph_fail(r, 400, "glyph_parts_invalid", "a part's length is a positive whole number");
        length = strtoull(cursor, &end, 10);
        if (*end != ':')
            return glyph_fail(r, 400, "glyph_parts_invalid", "a part is <length>:<sha256>");
        if (length > blit_glyph_part_max[part])
            return glyph_fail(r, 413, "glyph_too_large", "the %s part is over its limit of %lu bytes",
                              blit_glyph_part_names[part], (unsigned long)blit_glyph_part_max[part]);
        if (length > content_length)
            return glyph_fail(r, 400, "glyph_parts_invalid", "a part's length is over Content-Length");
        cursor = end + 1;
        for (i = 0; i < 64; ++i)
            if (!((cursor[i] >= '0' && cursor[i] <= '9') || (cursor[i] >= 'a' && cursor[i] <= 'f')))
                return glyph_fail(r, 400, "glyph_parts_invalid", "a part's sha256 is 64 lowercase hex digits");
        if (cursor[64] != '\0' && cursor[64] != ' ')
            return glyph_fail(r, 400, "glyph_parts_invalid", "a part's sha256 is 64 lowercase hex digits");
        upload->present[part] = 1;
        upload->lengths[part] = (size_t)length;
        memcpy(upload->sha256[part], cursor, 64);
        upload->sha256[part][64] = '\0';
        total += (size_t)length;
        last = part;
        cursor += 64;
    }
    if (total != content_length || total == 0)
        return glyph_fail(r, 400, "glyph_parts_invalid", "the parts' lengths must sum to Content-Length");
    signed_set = upload->present[BLIT_GLYPH_PART_MANIFEST] || upload->present[BLIT_GLYPH_PART_SIGNATURE];
    if (signed_set && !(upload->present[BLIT_GLYPH_PART_MANIFEST] && upload->present[BLIT_GLYPH_PART_SIGNATURE]))
        return glyph_fail(r, 422, "glyph_part_missing", "a signed set carries both its manifest and its signature");
    for (p = BLIT_GLYPH_PART_NAMES; p < BLIT_GLYPH_PART_COUNT; ++p)
        if (!upload->present[p])
            return glyph_fail(r, 422, "glyph_part_missing", "the set lacks its %s part", blit_glyph_part_names[p]);
    return 1;
}

static int glyph_open_part(BlitHttpClient *client)
{
    char path[PATH_MAX];
    while (client->glyph_part < BLIT_GLYPH_PART_COUNT && !client->glyph_upload.present[client->glyph_part])
        ++client->glyph_part;
    if (client->glyph_part >= BLIT_GLYPH_PART_COUNT) return 0;
    snprintf(path, sizeof(path), "%s/%s", client->glyph_directory, blit_glyph_part_names[client->glyph_part]);
    client->glyph_fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    client->glyph_part_received = 0;
    return client->glyph_fd >= 0;
}

static int glyph_stage_bytes(BlitHttpClient *client, const unsigned char *data, size_t length)
{
    while (length > 0) {
        size_t room = client->glyph_upload.lengths[client->glyph_part] - client->glyph_part_received;
        size_t chunk = length < room ? length : room;
        if (write(client->glyph_fd, data, chunk) != (ssize_t)chunk) return 0;
        data += chunk;
        length -= chunk;
        client->glyph_part_received += chunk;
        client->glyph_received += chunk;
        if (client->glyph_part_received == client->glyph_upload.lengths[client->glyph_part] &&
            client->glyph_received < client->glyph_expected) {
            close(client->glyph_fd);
            client->glyph_fd = -1;
            ++client->glyph_part;
            if (!glyph_open_part(client)) return 0;
        }
    }
    return 1;
}

/* Gitea #216: the import under way, if any. Its expensive half
   (blit_glyph_import_prepare: reading the parts back, hashes, signature,
   names, FreeType's checks, the ledger, the set table and the remap, the
   files and their fsyncs) runs on a thread of its own, made per import;
   the loop keeps drawing and serving, and takes the result when the
   thread says it is done through NOTIFY (blit_glyph_import_commit: the
   swap and the answer). One import at a time (409 glyph_import_active),
   and no removal meanwhile, so nothing changes what the worker reads. */
/* Who waits for the import's answer: an HTTP client (CLIENT), a frame
   connection (2c: by its serial, since its slot may be reused, and the
   request number it gave), the rescan, or nobody once it went. */
enum { GLYPH_REQUESTER_NONE, GLYPH_REQUESTER_HTTP, GLYPH_REQUESTER_FRAME, GLYPH_REQUESTER_RESCAN };

static struct {
    int running;                /* the worker holds JOB */
    pthread_t thread;
    volatile int done;         /* the worker has finished with JOB */
    int kind;                   /* GLYPH_REQUESTER_* */
    int client;                 /* HTTP: the waiting client; -1 once it went */
    unsigned long long frame_serial;
    char frame_req[12];
    BlitGlyphImport job;
} glyph_import = {.client = -1};

static void glyph_rescan_detach(int index);

static void glyph_import_detach(int index)
{
    if (glyph_import.kind == GLYPH_REQUESTER_HTTP && glyph_import.client == index) glyph_import.client = -1;
    glyph_rescan_detach(index);
}

static const char *glyph_result_reason(int status)
{
    return status == 400 ? "Bad Request" : status == 403 ? "Forbidden" :
        status == 404 ? "Not Found" : status == 409 ? "Conflict" :
        status == 413 ? "Payload Too Large" : status == 422 ? "Unprocessable Entity" :
        status == 501 ? "Not Implemented" : status == 503 ? "Service Unavailable" :
        status == 507 ? "Insufficient Storage" : "Internal Server Error";
}

/* What an import was handed, once its worker has read it: the upload's
   staged copy (the set's files are written from memory), or its
   descriptors. */
static void glyph_import_release_parts(BlitGlyphImport *job)
{
    int p;
    if (job->upload_directory[0]) glyph_remove_tree(job->upload_directory, 0);
    job->upload_directory[0] = '\0';
    for (p = 0; p < BLIT_GLYPH_PART_COUNT; ++p)
        if (job->part_fds[p] >= 0) {
            close(job->part_fds[p]);
            job->part_fds[p] = -1;
        }
}

static void *glyph_import_worker(void *argument)
{
    BlitGlyphImport *job = argument;
    blit_glyph_import_prepare(job);
    glyph_import_release_parts(job);
    glyph_import.done = 1;
    loop_wake();
    return NULL;
}

/* The import's answer, once committed on the loop, and the connection
   closed. */
static void frame_glyphs_reply_serial(BlitRuntime *runtime, unsigned long long serial, const char *req,
                                      int status, const char *body);
static void glyph_rescan_imported(BlitRuntime *runtime, int ok, const BlitGlyphImport *job);
static int glyph_rescan_pending(void);
static void glyph_rescan_begin_pending(BlitRuntime *runtime);

static void glyph_import_finish(BlitRuntime *runtime)
{
    BlitGlyphImport *job = &glyph_import.job;
    int index = glyph_import.client, kind = glyph_import.kind, ok;
    char body[640];
    ok = blit_glyph_import_commit(job);
    glyph_import.client = -1;
    glyph_import.kind = GLYPH_REQUESTER_NONE;
    /* A rescan holds the store until its last set is in. */
    if (kind != GLYPH_REQUESTER_RESCAN) blit_glyph_store.importing = 0;
    if (ok) {
        char scope[16], scope_json[48], scope_text[40];
        const BlitGlyphInstalled *set;
        char detail[320];
        glyph_scope_name(job->uid, scope, sizeof(scope));
        set = blit_glyph_store_find(scope, job->id, strlen(job->id));
        if (job->uid < 0) {
            snprintf(scope_json, sizeof(scope_json), "\"scope\":\"system\"");
            snprintf(scope_text, sizeof(scope_text), "system");
        } else {
            snprintf(scope_json, sizeof(scope_json), "\"scope\":\"user\",\"uid\":%ld", job->uid);
            snprintf(scope_text, sizeof(scope_text), "uid %ld's scope", job->uid);
        }
        snprintf(body, sizeof(body),
                 "{\"set\":\"%s\",%s,\"origin\":\"%s\",\"verified\":%s,"
                 "\"allocated\":%lu,\"glyphs\":%lu,\"version\":\"%s\",\"import_us\":%ld,\"loop_us\":%ld}",
                 job->id, scope_json, set && set->signed_set ? "catalogue" : "own",
                 set && set->verified ? "true" : "false", (unsigned long)job->allocated,
                 set ? (unsigned long)set->names.glyphs : 0UL, set ? set->version : "",
                 job->import_us, job->loop_us);
        snprintf(detail, sizeof(detail),
                 "%s imported into %s (%s), %lu codepoints allocated, in %ld us (%ld us on the loop)",
                 job->id, scope_text, set && set->signed_set ? "signed" : "own, unverified",
                 (unsigned long)job->allocated, job->import_us, job->loop_us);
        diagnostic_log(runtime, "info", "glyph_set_imported", detail);
        glyph_sets_changed(runtime, job->uid);
    }
    if (kind == GLYPH_REQUESTER_RESCAN) {
        glyph_rescan_imported(runtime, ok, job);
        return;
    }
    if (kind == GLYPH_REQUESTER_FRAME) {
        if (!ok) {
            static char problem[1024];
            GlyphAnswer a;
            a.fd = -1; a.body = problem; a.capacity = sizeof(problem);
            glyph_answer_problem(&a, job->result.status, glyph_result_reason(job->result.status),
                                 job->result.code, job->result.detail);
            frame_glyphs_reply_serial(runtime, glyph_import.frame_serial, glyph_import.frame_req,
                                      job->result.status, problem);
        } else {
            frame_glyphs_reply_serial(runtime, glyph_import.frame_serial, glyph_import.frame_req, 201, body);
        }
    } else if (kind == GLYPH_REQUESTER_HTTP && index >= 0) {
        if (ok) send_http(runtime->http_clients[index].fd, 201, "Created", "application/json", body);
        else glyph_send_result(runtime->http_clients[index].fd, &job->result);
        remove_http_client(runtime, index);
    }
    /* A rescan asked for while this ran. */
    if (glyph_rescan_pending()) glyph_rescan_begin_pending(runtime);
}

/* The loop's side of the worker: its "done", then the thread joined (so
   everything it wrote is the loop's to read) and the import committed. */
static void service_glyph_import(BlitRuntime *runtime)
{
    if (!glyph_import.running || !glyph_import.done) return;
    pthread_join(glyph_import.thread, NULL);
    glyph_import.running = 0;
    glyph_import_finish(runtime);
}

/* At exit: an import under way is let finish its files (they are whole
   either way, in 2a's order, but a restart's exec would cut it off). */
static void glyph_import_wait(void)
{
    if (!glyph_import.running) return;
    pthread_join(glyph_import.thread, NULL);
    glyph_import.running = 0;
}

/* The whole body is staged: the import is handed to its worker, and the
   client waits for the answer. Without a thread it runs here, on the loop,
   as it did in 2a. */
static void glyph_import_start(BlitRuntime *runtime);

static void glyph_upload_finish(BlitRuntime *runtime, int index)
{
    BlitHttpClient *client = &runtime->http_clients[index];
    if (client->glyph_fd >= 0) close(client->glyph_fd);
    client->glyph_fd = -1;
    blit_glyph_import_begin(&glyph_import.job, client->glyph_uid, client->glyph_set, client->glyph_directory,
                            &client->glyph_upload, runtime->glyph_user_quota);
    /* The staged upload is the import's now, not the client's. */
    client->glyph_active = 0;
    client->glyph_directory[0] = '\0';
    client->glyph_waiting = 1;
    glyph_import.kind = GLYPH_REQUESTER_HTTP;
    glyph_import.client = index;
    glyph_import_start(runtime);
}

/* The job in glyph_import handed to its worker; without a thread it runs
   here, on the loop, as it did in 2a. The store is held from here to the
   answer (or, for a rescan, to its last set). */
static void glyph_import_start(BlitRuntime *runtime)
{
    blit_glyph_store.importing = 1;
    glyph_import.done = 0;
    {
        /* The worker takes no signal: the loop's are the loop's (as the
           compositor's log writer, src/blit_compositor.c). */
        sigset_t all, before;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &before);
        glyph_import.running =
            pthread_create(&glyph_import.thread, NULL, glyph_import_worker, &glyph_import.job) == 0;
        pthread_sigmask(SIG_SETMASK, &before, NULL);
        if (glyph_import.running) return;
    }
    fprintf(stderr, "blit: glyph import worker unavailable; this import runs on the event loop\n");
    blit_glyph_import_prepare(&glyph_import.job);
    glyph_import_release_parts(&glyph_import.job);
    glyph_import_finish(runtime);
}

static void service_glyph_upload(BlitRuntime *runtime, int index)
{
    BlitHttpClient *client = &runtime->http_clients[index];
    unsigned char chunk[16384];
    size_t remaining = client->glyph_expected - client->glyph_received;
    ssize_t received;
    if (remaining > sizeof(chunk)) remaining = sizeof(chunk);
    received = recv(client->fd, chunk, remaining, MSG_DONTWAIT);
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    if (received <= 0 || !glyph_stage_bytes(client, chunk, (size_t)received)) {
        remove_http_client(runtime, index);
        return;
    }
    client->glyph_last_progress_us = monotonic_us();
    if (client->glyph_received == client->glyph_expected) glyph_upload_finish(runtime, index);
}

/* PUT /v1/fonts/glyphs/system/{set} or /v1/fonts/glyphs/users/{uid}/{set}:
   the request is authorized (its header block passed the bearer token,
   which is root's and may act for any scope, SR-9); everything about the
   body is checked from the headers before a byte of it is staged. */
static void glyph_upload_begin(BlitRuntime *runtime, int index, const char *headers_end)
{
    BlitHttpClient *client = &runtime->http_clients[index];
    size_t header_length = (size_t)(headers_end - client->request) + 4, content_length = 0, early, id_length;
    char parts[768], target[160];
    const char *path = client->request + 4, *end = strchr(path, ' '), *id;
    const char *prefix = "/v1/fonts/glyphs";
    long uid = BLIT_GLYPH_SYSTEM_UID;
    BlitGlyphResult result;

    memset(&result, 0, sizeof(result));
    early = client->length > header_length ? client->length - header_length : 0;
    if (end == NULL || strncmp(path, prefix, strlen(prefix)) != 0 ||
        (size_t)(end - path) >= sizeof(target)) {
        send_problem(client->fd, 405, "Method Not Allowed", "method_not_allowed",
                     "This gateway route does not support the requested method.");
        linger_http_client(runtime, index);
        return;
    }
    memcpy(target, path + strlen(prefix), (size_t)(end - path) - strlen(prefix));
    target[(size_t)(end - path) - strlen(prefix)] = '\0';
    if (!glyph_scope_path(target, &uid, &id)) {
        if (strncmp(target, "/users/", 7) == 0) glyph_query_malformed(client->fd);
        else
            send_problem(client->fd, 405, "Method Not Allowed", "method_not_allowed",
                         "This gateway route does not support the requested method.");
        linger_http_client(runtime, index);
        return;
    }
    path = end - strlen(id);
    id_length = (size_t)(end - path);
    if (!blit_glyph_installed_id_valid(path, id_length)) {
        glyph_query_malformed(client->fd);
        linger_http_client(runtime, index);
        return;
    }
    if (request_content_length(client->request, &content_length) < 0 || content_length == 0 ||
        !request_header(client->request, "X-Blit-Glyph-Parts:", parts, sizeof(parts)) ||
        strlen(parts) + 1 >= sizeof(parts)) {
        send_problem(client->fd, 400, "Bad Request", "glyph_parts_invalid",
                     "A body with Content-Length and X-Blit-Glyph-Parts (<part>=<length>:<sha256> per part) is required.");
        linger_http_client(runtime, index);
        return;
    }
    if (!glyph_parts_parse(parts, content_length, &client->glyph_upload, &result)) {
        ++blit_glyph_store.refusals;
        glyph_send_result(client->fd, &result);
        linger_http_client(runtime, index);
        return;
    }
    /* ADR 0245 section 6: a user scope takes only what Blit's key signed;
       an own set (no manifest, no signature) is the administrator's, into
       system. Refused from the headers: nothing staged, nothing parsed. */
    if (uid >= 0 && !client->glyph_upload.present[BLIT_GLYPH_PART_MANIFEST] &&
        !client->glyph_upload.present[BLIT_GLYPH_PART_SIGNATURE]) {
        ++blit_glyph_store.refusals;
        send_problem(client->fd, 403, "Forbidden", "glyph_scope",
                     "An own (unsigned) set is the administrator's and installs into the system scope only; "
                     "a user scope takes signed sets.");
        linger_http_client(runtime, index);
        return;
    }
    if (early > content_length) {
        send_problem(client->fd, 400, "Bad Request", "glyph_parts_invalid", "More bytes than Content-Length.");
        linger_http_client(runtime, index);
        return;
    }
    if (!blit_glyph_store.ready) {
        char detail[320];
        snprintf(detail, sizeof(detail), "The glyph store is not in use: %s", blit_glyph_store.reason);
        send_problem(client->fd, 503, "Service Unavailable", "glyph_store_unavailable", detail);
        linger_http_client(runtime, index);
        return;
    }
    if (blit_glyph_store.importing) {
        send_problem(client->fd, 409, "Conflict", "glyph_import_active",
                     "Another glyph set is being imported.");
        linger_http_client(runtime, index);
        return;
    }
    memcpy(client->glyph_set, path, id_length);
    client->glyph_set[id_length] = '\0';
    client->glyph_uid = uid;
    client->glyph_fd = -1;
    if (!blit_glyph_store_stage(client->glyph_directory, sizeof(client->glyph_directory))) {
        send_problem(client->fd, 507, "Insufficient Storage", "glyph_store_full",
                     "The upload could not be staged in the glyph store.");
        linger_http_client(runtime, index);
        return;
    }
    client->glyph_active = 1;
    blit_glyph_store.importing = 1;
    client->glyph_part = 0;
    client->glyph_expected = content_length;
    client->glyph_received = 0;
    client->glyph_last_progress_us = monotonic_us();
    if (!glyph_open_part(client)) {
        send_problem(client->fd, 500, "Internal Server Error", "glyph_store_failed",
                     "The upload could not be staged in the glyph store.");
        linger_http_client(runtime, index);
        return;
    }
    send_all(client->fd, "HTTP/1.1 100 Continue\r\n\r\n", strlen("HTTP/1.1 100 Continue\r\n\r\n"));
    if (early > 0 &&
        !glyph_stage_bytes(client, (const unsigned char *)client->request + header_length, early)) {
        linger_http_client(runtime, index);
        return;
    }
    if (client->glyph_received == client->glyph_expected) glyph_upload_finish(runtime, index);
}

#endif
