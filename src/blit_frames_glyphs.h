/* ADR 0245 phase 2c: glyph sets over the frame channel (version 6), and
   the system sources' rescan. Included into blit_server.c after
   blit_frames.h.

   A version 6 connection (ADR 0202's channel; the peer's uid checked at the
   hello and on every message) may send GLYPHS lines in version 5's grammar:

       GLYPHS sets <req> [after=<set id>] [limit=1-128]
       GLYPHS page <req> <set> [after=<name>] [limit=1-128]
       GLYPHS lookup <req> <set>/<name>
       GLYPHS import <req> <set>    five sealed memfds: glyphs.manifest,
                                    glyphs.sig, names, font, licence
       GLYPHS remove <req> <set>
       GLYPHS rescan <req>

   <req> is 1-10 digits of the client's, echoed. Each is answered once, in
   one message, `GLYPHS reply <req> <status> <length>\n` and <length> bytes:
   the same JSON as the HTTP route's (font_sets_answer, the import's and
   removal's answers, the same problems). sets, page and lookup answer at
   once, in the view of the connection's session (session_glyph_view); an
   import into the peer's own uid's scope, signed sets only, answers when
   its worker is done (Gitea #216), and a rescan when the last source is
   read; other lines and frames are served meanwhile. Unprompted, a version
   6 connection whose session's view an import, removal or rescan changed
   is sent `GLYPHS changed 0 <generation>`, the number `sets` carries. A
   reply that cannot be sent whole closes the connection: a client is never
   left waiting for an answer Blit dropped. */

#define BLIT_GLYPHS_REQ_MAX 10
/* An answer is one SOCK_SEQPACKET message: a page of 128 sets or names is
   well inside it. */
#define BLIT_GLYPHS_REPLY_MAX (192u << 10)
#define BLIT_GLYPHS_PAGE_MAX 128

static BlitFrameClient *frame_glyphs_client(BlitRuntime *runtime, unsigned long long serial)
{
    int i;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i)
        if (runtime->frame_clients[i].used && runtime->frame_clients[i].authenticated &&
            runtime->frame_clients[i].serial == serial)
            return &runtime->frame_clients[i];
    return NULL;
}

/* One answer, whole, or the connection closed. */
static void frame_glyphs_reply(BlitRuntime *runtime, BlitFrameClient *client, const char *req, int status,
                               const char *body)
{
    static char message[BLIT_GLYPHS_REPLY_MAX + 64];
    size_t length = strlen(body);
    int head, i;
    if (length > BLIT_GLYPHS_REPLY_MAX) {
        body = "{\"type\":\"about:blank\",\"title\":\"Payload Too Large\",\"status\":413,"
               "\"code\":\"glyph_reply_too_large\",\"detail\":\"The answer is larger than one message.\"}";
        status = 413;
        length = strlen(body);
    }
    head = snprintf(message, sizeof(message), "GLYPHS reply %s %d %lu\n", req, status, (unsigned long)length);
    memcpy(message + head, body, length);
    if (send(client->fd, message, (size_t)head + length, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)((size_t)head + length))
        return;
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i)
        if (&runtime->frame_clients[i] == client) {
            frame_client_close(runtime, i);
            return;
        }
}

static void frame_glyphs_reply_serial(BlitRuntime *runtime, unsigned long long serial, const char *req,
                                      int status, const char *body)
{
    BlitFrameClient *client = frame_glyphs_client(runtime, serial);
    if (client) frame_glyphs_reply(runtime, client, req, status, body);
}

static void frame_glyphs_problem(BlitRuntime *runtime, BlitFrameClient *client, const char *req, int status,
                                 const char *reason, const char *code, const char *detail)
{
    static char body[1024];
    GlyphAnswer a;
    a.fd = -1;
    a.body = body;
    a.capacity = sizeof(body);
    glyph_answer_problem(&a, status, reason, code, detail);
    frame_glyphs_reply(runtime, client, req, status, body);
}

/* GLYPHS changed: every version 6 connection whose session's view holds
   scope UID's sets (BLIT_GLYPH_SYSTEM_UID: every one). */
static void frame_glyphs_changed(BlitRuntime *runtime, long uid)
{
    char line[64];
    int i;
    snprintf(line, sizeof(line), "GLYPHS changed 0 %lu\n", blit_glyph_store.generation);
    for (i = 0; i < BLIT_FRAME_CLIENTS; ++i) {
        BlitFrameClient *client = &runtime->frame_clients[i];
        BlitSession *session;
        const BlitGlyphView *view;
        if (!client->used || !client->authenticated || client->version < 6) continue;
        session = find_session_id(runtime, client->session_id);
        if (!session) continue;
        view = session_glyph_view(session);
        if (uid >= 0 && (!view || view->uid != uid)) continue;
        frame_reply(client->fd, line);
    }
}

/* A word of a GLYPHS line: a set id, a name, set/name, or key=value of
   those and digits; nothing else gets as far as a lookup. */
static int frame_glyphs_word_ok(const char *word)
{
    if (!*word || strlen(word) > 200) return 0;
    for (; *word; ++word)
        if (!((*word >= 'a' && *word <= 'z') || (*word >= '0' && *word <= '9') ||
              *word == '-' || *word == '_' || *word == '/' || *word == '='))
            return 0;
    return 1;
}

/* GLYPHS sets: the view's sets by id, a page at a time, with the store's
   generation (what `changed` sends). */
static void frame_glyphs_sets(BlitRuntime *runtime, BlitFrameClient *client, const char *req,
                              const BlitGlyphView *view, char **args, int argc)
{
    static char body[BLIT_GLYPHS_REPLY_MAX];
    const BlitGlyphSet *list[BLIT_GLYPH_SET_COUNT + BLIT_GLYPH_SETS_MAX];
    const char *after = NULL;
    long limit = BLIT_GLYPHS_PAGE_MAX;
    size_t used = 0;
    int count = 0, s, i, listed = 0, more = 0, seen_after = 0, seen_limit = 0;
    for (i = 0; i < argc; ++i) {
        if (strncmp(args[i], "after=", 6) == 0 && !seen_after &&
            blit_glyph_set_id_valid(args[i] + 6, strlen(args[i] + 6))) {
            after = args[i] + 6;
            seen_after = 1;
        } else if (strncmp(args[i], "limit=", 6) == 0 && !seen_limit && args[i][6] != '0' &&
                   strlen(args[i] + 6) <= 3 && strspn(args[i] + 6, "0123456789") == strlen(args[i] + 6)) {
            limit = strtol(args[i] + 6, NULL, 10);
            seen_limit = 1;
            if (limit < 1 || limit > BLIT_GLYPHS_PAGE_MAX) break;
        } else {
            break;
        }
    }
    if (i < argc) {
        frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "malformed_query", GLYPH_MALFORMED_DETAIL);
        return;
    }
    for (s = 0; s < blit_glyph_sets.set_count && count < (int)(sizeof(list) / sizeof(list[0])); ++s)
        if (blit_glyph_set_in_view(view, &blit_glyph_sets.sets[s])) list[count++] = &blit_glyph_sets.sets[s];
    /* By id, bytewise: one set per id in a view. */
    for (s = 1; s < count; ++s) {
        const BlitGlyphSet *x = list[s];
        int k = s - 1;
        while (k >= 0 && strcmp(list[k]->id, x->id) > 0) { list[k + 1] = list[k]; --k; }
        list[k + 1] = x;
    }
    json_appendf(body, sizeof(body), &used, "{\"generation\":%lu,\"sets\":[", blit_glyph_store.generation);
    for (s = 0; s < count; ++s) {
        if (after && strcmp(list[s]->id, after) <= 0) continue;
        if (listed == limit) { more = 1; break; }
        if (listed) json_appendf(body, sizeof(body), &used, ",");
        glyph_set_json(list[s], body, sizeof(body), &used);
        ++listed;
    }
    json_appendf(body, sizeof(body), &used, "],\"more\":%s}", more ? "true" : "false");
    frame_glyphs_reply(runtime, client, req, 200, body);
}

/* page and lookup: the HTTP routes' own function, in the session's view. */
static void frame_glyphs_lookup(BlitRuntime *runtime, BlitFrameClient *client, const char *req,
                                const BlitGlyphView *view, const char *rest)
{
    static char body[BLIT_GLYPHS_REPLY_MAX];
    GlyphAnswer a;
    a.fd = -1;
    a.status = 0;
    a.content_type = NULL;
    a.body = body;
    a.capacity = sizeof(body);
    body[0] = '\0';
    font_sets_answer(runtime, view, 1, rest, &a);
    frame_glyphs_reply(runtime, client, req, a.status ? a.status : 500, body);
}

static int glyph_import_begin_frame(BlitRuntime *runtime, BlitFrameClient *client, const char *req,
                                    const char *id, int fds[BLIT_GLYPH_PART_COUNT]);
static int glyph_rescan_request(BlitRuntime *runtime, int http_index, unsigned long long frame_serial,
                                const char *req);

/* The frame import's parts: five descriptors, each a memfd sealed against
   shrinking, growing and writing, within its part's limit. Checked here,
   on the loop, by their seals and sizes alone; the worker reads them. */
static int frame_glyphs_parts_ok(BlitRuntime *runtime, BlitFrameClient *client, const char *req,
                                 int *fds, int fd_count, size_t lengths[BLIT_GLYPH_PART_COUNT])
{
    /* The order a frame import carries them. */
    static const int order[BLIT_GLYPH_PART_COUNT] = {
        BLIT_GLYPH_PART_MANIFEST, BLIT_GLYPH_PART_SIGNATURE, BLIT_GLYPH_PART_NAMES,
        BLIT_GLYPH_PART_FONT, BLIT_GLYPH_PART_LICENCE
    };
    int i;
    char detail[160];
    if (fd_count == 3) {
        /* No manifest, no signature: an own set, which is the
           administrator's alone (section 6). */
        frame_glyphs_problem(runtime, client, req, 403, "Forbidden", "glyph_scope",
                             "A session imports signed sets only; an own (unsigned) set is the administrator's, "
                             "over HTTP into the system scope.");
        return 0;
    }
    if (fd_count != BLIT_GLYPH_PART_COUNT) {
        frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "glyph_parts_invalid",
                             "An import carries five descriptors: glyphs.manifest, glyphs.sig, names, font, licence.");
        return 0;
    }
    for (i = 0; i < BLIT_GLYPH_PART_COUNT; ++i) {
        int part = order[i], seals = fcntl(fds[i], F_GET_SEALS);
        struct stat status;
        if (seals < 0 || (seals & (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE)) !=
                (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) ||
            fstat(fds[i], &status) != 0 || !S_ISREG(status.st_mode)) {
            snprintf(detail, sizeof(detail), "The %s part is not a memfd sealed against shrinking, growing and writing.",
                     blit_glyph_part_names[part]);
            frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "glyph_parts_invalid", detail);
            return 0;
        }
        if (status.st_size <= 0 || (size_t)status.st_size > blit_glyph_part_max[part]) {
            snprintf(detail, sizeof(detail), "The %s part is empty or over its limit.", blit_glyph_part_names[part]);
            frame_glyphs_problem(runtime, client, req, 413, "Payload Too Large", "glyph_too_large", detail);
            return 0;
        }
        lengths[part] = (size_t)status.st_size;
    }
    return 1;
}

/* One GLYPHS line (and its descriptors, which are this function's to close
   or hand on). */
static void frame_glyphs_request(BlitRuntime *runtime, BlitFrameClient *client, BlitSession *session,
                                 const unsigned char *message, ssize_t length, int *fds, int fd_count,
                                 int truncated)
{
    char line[512], *words[8], *cursor, *verb, *req;
    int count = 0, j, used_fds = 0;
    const BlitGlyphView *view = session_glyph_view(session);

    if (length <= 0 || (size_t)length >= sizeof(line) || truncated) {
        for (j = 0; j < fd_count; ++j) close(fds[j]);
        frame_reply(client->fd, "GLYPHS error 0 EINVAL\n");
        return;
    }
    memcpy(line, message, (size_t)length);
    line[length] = '\0';
    if (length > 0 && line[length - 1] == '\n') line[length - 1] = '\0';
    for (cursor = strtok(line, " "); cursor && count < 8; cursor = strtok(NULL, " ")) words[count++] = cursor;
    verb = count > 1 ? words[1] : "";
    req = count > 2 ? words[2] : "0";
    if (count < 3 || strlen(req) > BLIT_GLYPHS_REQ_MAX || strspn(req, "0123456789") != strlen(req) ||
        client->version < 6 || cursor != NULL) {
        char refusal[48];
        for (j = 0; j < fd_count; ++j) close(fds[j]);
        snprintf(refusal, sizeof(refusal), "GLYPHS error %s EINVAL\n",
                 count > 2 && strlen(req) <= BLIT_GLYPHS_REQ_MAX && strspn(req, "0123456789") == strlen(req) ? req : "0");
        frame_reply(client->fd, refusal);
        return;
    }
    for (j = 3; j < count; ++j)
        if (!frame_glyphs_word_ok(words[j])) break;
    if (j < count) {
        for (j = 0; j < fd_count; ++j) close(fds[j]);
        frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "malformed_query", GLYPH_MALFORMED_DETAIL);
        return;
    }
    if (strcmp(verb, "import") != 0 && fd_count) {
        for (j = 0; j < fd_count; ++j) close(fds[j]);
        frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "glyph_parts_invalid",
                             "Only an import carries descriptors.");
        return;
    }
    if (strcmp(verb, "sets") == 0) {
        frame_glyphs_sets(runtime, client, req, view, words + 3, count - 3);
    } else if (strcmp(verb, "page") == 0 && count >= 4 && count <= 6 && !strchr(words[3], '/') &&
               !strchr(words[3], '=')) {
        char rest[512];
        size_t used = (size_t)snprintf(rest, sizeof(rest), "/%s", words[3]);
        for (j = 4; j < count; ++j)
            used += (size_t)snprintf(rest + used, sizeof(rest) - used, "%c%s", j == 4 ? '?' : '&', words[j]);
        frame_glyphs_lookup(runtime, client, req, view, rest);
    } else if (strcmp(verb, "lookup") == 0 && count == 4 && strchr(words[3], '/') && !strchr(words[3], '=')) {
        char rest[256];
        snprintf(rest, sizeof(rest), "/%s", words[3]);
        frame_glyphs_lookup(runtime, client, req, view, rest);
    } else if (strcmp(verb, "import") == 0 && count == 4) {
        size_t lengths[BLIT_GLYPH_PART_COUNT];
        if (!blit_glyph_installed_id_valid(words[3], strlen(words[3])))
            frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "malformed_query", GLYPH_MALFORMED_DETAIL);
        else if (frame_glyphs_parts_ok(runtime, client, req, fds, fd_count, lengths)) {
            used_fds = glyph_import_begin_frame(runtime, client, req, words[3], fds);
            (void)lengths;
        }
    } else if (strcmp(verb, "remove") == 0 && count == 4) {
        BlitGlyphResult result;
        char scope[16], body[512];
        BlitGlyphInstalled *set;
        glyph_scope_name((long)client->uid, scope, sizeof(scope));
        memset(&result, 0, sizeof(result));
        if (!blit_glyph_installed_id_valid(words[3], strlen(words[3]))) {
            frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "malformed_query", GLYPH_MALFORMED_DETAIL);
        } else if ((set = blit_glyph_store_find(scope, words[3], strlen(words[3]))) != NULL &&
                   strcmp(set->via, "frame") != 0) {
            /* Section 5: a session removes only what a session imported. */
            frame_glyphs_problem(runtime, client, req, 403, "Forbidden", "glyph_scope",
                                 "That set was imported by the administrator; only the administrator removes it.");
        } else if (!blit_glyph_store_remove((long)client->uid, words[3], &result)) {
            static char problem[1024];
            GlyphAnswer a;
            a.fd = -1; a.body = problem; a.capacity = sizeof(problem);
            glyph_answer_problem(&a, result.status, glyph_result_reason(result.status), result.code, result.detail);
            frame_glyphs_reply(runtime, client, req, result.status, problem);
        } else {
            char detail[160];
            snprintf(detail, sizeof(detail), "%s removed from uid %lu's scope by its session",
                     words[3], (unsigned long)client->uid);
            diagnostic_log(runtime, "info", "glyph_set_removed", detail);
            glyph_sets_changed(runtime, (long)client->uid);
            snprintf(body, sizeof(body), "{\"set\":\"%s\",\"scope\":\"user\",\"uid\":%lu,\"removed\":true}",
                     words[3], (unsigned long)client->uid);
            frame_glyphs_reply(runtime, client, req, 200, body);
        }
    } else if (strcmp(verb, "rescan") == 0 && count == 3) {
        glyph_rescan_request(runtime, -1, client->serial, req);
    } else {
        frame_glyphs_problem(runtime, client, req, 400, "Bad Request", "malformed_query", GLYPH_MALFORMED_DETAIL);
    }
    if (!used_fds)
        for (j = 0; j < fd_count; ++j) close(fds[j]);
}

/* A session's import: the descriptors are the job's from here (the worker
   reads and closes them). Returns 1 when it took them. */
static int glyph_import_begin_frame(BlitRuntime *runtime, BlitFrameClient *client, const char *req,
                                    const char *id, int fds[BLIT_GLYPH_PART_COUNT])
{
    static const int order[BLIT_GLYPH_PART_COUNT] = {
        BLIT_GLYPH_PART_MANIFEST, BLIT_GLYPH_PART_SIGNATURE, BLIT_GLYPH_PART_NAMES,
        BLIT_GLYPH_PART_FONT, BLIT_GLYPH_PART_LICENCE
    };
    BlitGlyphUpload upload;
    int i;
    if (!blit_glyph_store.ready) {
        char detail[320];
        snprintf(detail, sizeof(detail), "The glyph store is not in use: %s", blit_glyph_store.reason);
        frame_glyphs_problem(runtime, client, req, 503, "Service Unavailable", "glyph_store_unavailable", detail);
        return 0;
    }
    if (blit_glyph_store.importing) {
        frame_glyphs_problem(runtime, client, req, 409, "Conflict", "glyph_import_active",
                             "Another glyph set is being imported, removed or rescanned.");
        return 0;
    }
    memset(&upload, 0, sizeof(upload));
    blit_glyph_import_begin(&glyph_import.job, (long)client->uid, id, "", &upload, runtime->glyph_user_quota);
    for (i = 0; i < BLIT_GLYPH_PART_COUNT; ++i) {
        struct stat status;
        int part = order[i];
        fstat(fds[i], &status);
        glyph_import.job.upload.present[part] = 1;
        glyph_import.job.upload.lengths[part] = (size_t)status.st_size;
        glyph_import.job.part_fds[part] = fds[i];
    }
    snprintf(glyph_import.job.via, sizeof(glyph_import.job.via), "frame");
    glyph_import.kind = GLYPH_REQUESTER_FRAME;
    glyph_import.frame_serial = client->serial;
    snprintf(glyph_import.frame_req, sizeof(glyph_import.frame_req), "%s", req);
    glyph_import_start(runtime);
    return 1;
}

/* ---- The system sources (section 5): glyph_system_dirs, rescanned. ----

   At start and on a rescan (GLYPHS rescan, POST /v1/fonts/glyphs/rescan),
   one at a time; requests during one fold into one more after it. Per
   source: the directory and every one above it must be root's (or the
   server's own user's) and writable by no one else, or it is skipped,
   named, and its sets kept. Per <name>/ in it: the set x-<name>, its
   directory the same; its parts glyphs.manifest, glyphs.sig, names, font,
   licence opened beside it with O_NOFOLLOW, regular files within their
   limits, signed only. A set whose manifest bytes are the stored one's is
   unchanged; a new or changed one is imported as system, via dir, its
   source recorded; a dir set of a source that was read whose directory is
   gone is uninstalled; an http set is never touched (a source with its id
   is skipped). Each set is imported, and committed on the loop, before the
   next is read. */

#define BLIT_GLYPH_RESCAN_WAITERS 8
#define BLIT_GLYPH_RESCAN_ITEMS (BLIT_GLYPH_SYSTEM_DIRS_MAX * BLIT_GLYPH_SETS_PER_SCOPE)

typedef struct {
    int http;                       /* an HTTP client's index, or -1 */
    unsigned long long serial;      /* else a frame connection's */
    char req[BLIT_GLYPHS_REQ_MAX + 1];
} GlyphRescanWaiter;

static struct {
    int active, pending;
    GlyphRescanWaiter waiting[BLIT_GLYPH_RESCAN_WAITERS], next[BLIT_GLYPH_RESCAN_WAITERS];
    int waiting_count, next_count;
    /* The run: what to import, one at a time, and what became of each. */
    struct { int source; char name[BLIT_GLYPH_SET_ID_MAX + 1]; } items[BLIT_GLYPH_RESCAN_ITEMS];
    int item_count, item;
    int source_read[BLIT_GLYPH_SYSTEM_DIRS_MAX];
    char seen[BLIT_GLYPH_RESCAN_ITEMS][BLIT_GLYPH_SET_ID_MAX + 1];
    int seen_source[BLIT_GLYPH_RESCAN_ITEMS];
    int seen_count;
    char *report;                   /* the answer's lists, built as it goes */
    size_t report_used, report_capacity;
    char imported[4096], unchanged[4096], removed[4096], refused[16384], skipped[8192], sources[4096];
    size_t imported_used, unchanged_used, removed_used, refused_used, skipped_used, sources_used;
} glyph_rescan;

#define RESCAN_LIST(list, ...) do { \
        size_t room_ = sizeof(glyph_rescan.list) - glyph_rescan.list##_used; \
        int wrote_ = snprintf(glyph_rescan.list + glyph_rescan.list##_used, room_, "%s", \
                              glyph_rescan.list##_used ? "," : ""); \
        if (wrote_ > 0 && (size_t)wrote_ < room_) glyph_rescan.list##_used += (size_t)wrote_; \
        room_ = sizeof(glyph_rescan.list) - glyph_rescan.list##_used; \
        wrote_ = snprintf(glyph_rescan.list + glyph_rescan.list##_used, room_, __VA_ARGS__); \
        if (wrote_ > 0 && (size_t)wrote_ < room_) glyph_rescan.list##_used += (size_t)wrote_; \
    } while (0)

static void glyph_rescan_skip_level(BlitRuntime *runtime, const char *path, const char *reason, const char *level)
{
    char escaped[600], escaped_reason[400], detail[700];
    json_escape(path, escaped, sizeof(escaped));
    json_escape(reason, escaped_reason, sizeof(escaped_reason));
    RESCAN_LIST(skipped, "{\"path\":\"%s\",\"reason\":\"%s\"}", escaped, escaped_reason);
    snprintf(detail, sizeof(detail), "glyph source %s skipped: %s", path, reason);
    diagnostic_log(runtime, level, "glyph_source_skipped", detail);
}

static void glyph_rescan_skip(BlitRuntime *runtime, const char *path, const char *reason)
{
    glyph_rescan_skip_level(runtime, path, reason, "warning");
}

/* Is the directory FD (PATH) one whose contents only root or the server
   can change? Its owner, its mode, not a link. */
static int glyph_rescan_private(int fd, char *why, size_t capacity)
{
    struct stat status;
    if (fstat(fd, &status) != 0 || !S_ISDIR(status.st_mode)) {
        snprintf(why, capacity, "not a directory");
        return 0;
    }
    if (status.st_uid != 0 && status.st_uid != geteuid()) {
        snprintf(why, capacity, "owned by uid %lu, not root or the server's", (unsigned long)status.st_uid);
        return 0;
    }
    if (status.st_mode & 022) {
        snprintf(why, capacity, "writable by its group or others (mode %03o)", (unsigned)(status.st_mode & 0777));
        return 0;
    }
    return 1;
}

static int glyph_rescan_seen(const char *id, int source)
{
    int i;
    for (i = 0; i < glyph_rescan.seen_count; ++i)
        if (glyph_rescan.seen_source[i] == source && strcmp(glyph_rescan.seen[i], id) == 0) return 1;
    return 0;
}

/* What the sources hold: each read source's sets listed, changed or new
   ones queued; the rest is the imports' (glyph_rescan_next). */
static void glyph_rescan_plan(BlitRuntime *runtime)
{
    int d;
    glyph_rescan.item_count = glyph_rescan.item = glyph_rescan.seen_count = 0;
    for (d = 0; d < runtime->glyph_system_dir_count; ++d) {
        const char *source = runtime->glyph_system_dirs[d];
        char why[256], escaped[600];
        int fd;
        DIR *listing;
        struct dirent *entry;
        glyph_rescan.source_read[d] = 0;
        json_escape(source, escaped, sizeof(escaped));
        if (access(source, F_OK) != 0 && errno == ENOENT) {
            /* Absent, as on any machine with no glyph sets placed yet:
               named all the same, not a warning. */
            RESCAN_LIST(sources, "{\"path\":\"%s\",\"read\":false}", escaped);
            glyph_rescan_skip_level(runtime, source, "absent", "info");
            continue;
        }
        if (!glyph_path_safe(source, 0, why, sizeof(why))) {
            RESCAN_LIST(sources, "{\"path\":\"%s\",\"read\":false}", escaped);
            glyph_rescan_skip(runtime, source, why);
            continue;
        }
        fd = open(source, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 || !glyph_rescan_private(fd, why, sizeof(why))) {
            if (fd < 0) snprintf(why, sizeof(why), "cannot be read: %s", strerror(errno));
            RESCAN_LIST(sources, "{\"path\":\"%s\",\"read\":false}", escaped);
            glyph_rescan_skip(runtime, source, why);
            if (fd >= 0) close(fd);
            continue;
        }
        listing = fdopendir(fd);
        if (!listing) {
            close(fd);
            RESCAN_LIST(sources, "{\"path\":\"%s\",\"read\":false}", escaped);
            glyph_rescan_skip(runtime, source, "cannot be listed");
            continue;
        }
        glyph_rescan.source_read[d] = 1;
        RESCAN_LIST(sources, "{\"path\":\"%s\",\"read\":true}", escaped);
        while ((entry = readdir(listing)) != NULL) {
            char id[BLIT_GLYPH_SET_ID_MAX + 1], path[PATH_MAX];
            const BlitGlyphInstalled *stored;
            unsigned char manifest[BLIT_GLYPH_MANIFEST_MAX + 1];
            char manifest_sha[65];
            ssize_t got;
            int set_fd, part_fd;
            if (entry->d_name[0] == '.') continue;
            glyph_path(path, sizeof(path), source, entry->d_name, NULL);
            if (strlen(entry->d_name) > BLIT_GLYPH_SET_ID_MAX - 2 ||
                !blit_glyph_manifest_name_valid(entry->d_name, strlen(entry->d_name))) {
                glyph_rescan_skip(runtime, path, "not a set's name");
                continue;
            }
            snprintf(id, sizeof(id), "x-%s", entry->d_name);
            set_fd = openat(dirfd(listing), entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (set_fd < 0 || !glyph_rescan_private(set_fd, why, sizeof(why))) {
                if (set_fd < 0) snprintf(why, sizeof(why), "not a directory, or a link");
                glyph_rescan_skip(runtime, path, why);
                if (set_fd >= 0) close(set_fd);
                continue;
            }
            if (glyph_rescan.seen_count < BLIT_GLYPH_RESCAN_ITEMS) {
                snprintf(glyph_rescan.seen[glyph_rescan.seen_count], sizeof(glyph_rescan.seen[0]), "%s", id);
                glyph_rescan.seen_source[glyph_rescan.seen_count++] = d;
            }
            stored = blit_glyph_store_find("system", id, strlen(id));
            if (stored && strcmp(stored->via, "dir") != 0) {
                close(set_fd);
                glyph_rescan_skip(runtime, path, strcmp(stored->via, "http") == 0 ?
                                  "the administrator imported a set of this id over HTTP" :
                                  "a set of this id was imported another way");
                continue;
            }
            if (stored && strcmp(stored->source, source) != 0) {
                close(set_fd);
                glyph_rescan_skip(runtime, path, "a set of this id came from another source");
                continue;
            }
            /* Unchanged: the manifest's bytes are the stored set's. */
            part_fd = openat(set_fd, "glyphs.manifest", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            got = part_fd >= 0 ? read(part_fd, manifest, sizeof(manifest)) : -1;
            if (part_fd >= 0) close(part_fd);
            close(set_fd);
            if (got > 0 && (size_t)got <= BLIT_GLYPH_MANIFEST_MAX && stored && stored->loaded) {
                blit_sha256_hex(manifest, (size_t)got, manifest_sha);
                if (strcmp(manifest_sha, stored->parts[BLIT_GLYPH_PART_MANIFEST]) == 0) {
                    RESCAN_LIST(unchanged, "\"%s\"", id);
                    continue;
                }
            }
            if (glyph_rescan.item_count < BLIT_GLYPH_RESCAN_ITEMS) {
                glyph_rescan.items[glyph_rescan.item_count].source = d;
                snprintf(glyph_rescan.items[glyph_rescan.item_count].name,
                         sizeof(glyph_rescan.items[0].name), "%s", entry->d_name);
                ++glyph_rescan.item_count;
            }
        }
        closedir(listing);
    }
}

/* One queued set's parts opened beside its source, and its import started;
   0 when it could not be (the reason is in the report). */
static int glyph_rescan_open(BlitRuntime *runtime, int item)
{
    static const char *const files[BLIT_GLYPH_PART_COUNT] = {
        "glyphs.manifest", "glyphs.sig", "names", "font", "licence"
    };
    const char *source = runtime->glyph_system_dirs[glyph_rescan.items[item].source];
    const char *name = glyph_rescan.items[item].name;
    char id[BLIT_GLYPH_SET_ID_MAX + 1], path[PATH_MAX], why[200];
    BlitGlyphUpload upload;
    int dir_fd, set_fd, fds[BLIT_GLYPH_PART_COUNT], p, ok = 1;
    snprintf(id, sizeof(id), "x-%s", name);
    glyph_path(path, sizeof(path), source, name, NULL);
    for (p = 0; p < BLIT_GLYPH_PART_COUNT; ++p) fds[p] = -1;
    dir_fd = open(source, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    set_fd = dir_fd >= 0 ? openat(dir_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    if (dir_fd >= 0) close(dir_fd);
    if (set_fd < 0 || !glyph_rescan_private(set_fd, why, sizeof(why))) {
        if (set_fd < 0) snprintf(why, sizeof(why), "gone, or a link");
        glyph_rescan_skip(runtime, path, why);
        if (set_fd >= 0) close(set_fd);
        return 0;
    }
    memset(&upload, 0, sizeof(upload));
    for (p = 0; p < BLIT_GLYPH_PART_COUNT && ok; ++p) {
        struct stat status;
        fds[p] = openat(set_fd, files[p], O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fds[p] < 0 || fstat(fds[p], &status) != 0 || !S_ISREG(status.st_mode) ||
            status.st_size <= 0 || (size_t)status.st_size > blit_glyph_part_max[p]) {
            snprintf(why, sizeof(why), "%s is missing, not a file, empty or over its limit", files[p]);
            ok = 0;
            break;
        }
        upload.present[p] = 1;
        upload.lengths[p] = (size_t)status.st_size;
    }
    close(set_fd);
    if (!ok) {
        for (p = 0; p < BLIT_GLYPH_PART_COUNT; ++p) if (fds[p] >= 0) close(fds[p]);
        glyph_rescan_skip(runtime, path, why);
        return 0;
    }
    blit_glyph_import_begin(&glyph_import.job, BLIT_GLYPH_SYSTEM_UID, id, "", &upload, runtime->glyph_user_quota);
    for (p = 0; p < BLIT_GLYPH_PART_COUNT; ++p) glyph_import.job.part_fds[p] = fds[p];
    snprintf(glyph_import.job.via, sizeof(glyph_import.job.via), "dir");
    snprintf(glyph_import.job.source, sizeof(glyph_import.job.source), "%s", source);
    glyph_import.kind = GLYPH_REQUESTER_RESCAN;
    glyph_import_start(runtime);
    return 1;
}

static void glyph_rescan_finish(BlitRuntime *runtime);

/* The next queued set, or the end of the run. */
static void glyph_rescan_next(BlitRuntime *runtime)
{
    while (glyph_rescan.item < glyph_rescan.item_count)
        if (glyph_rescan_open(runtime, glyph_rescan.item++)) return;
    glyph_rescan_finish(runtime);
}

/* An import of the run has committed (ok) or been refused. */
static void glyph_rescan_imported(BlitRuntime *runtime, int ok, const BlitGlyphImport *job)
{
    if (ok) RESCAN_LIST(imported, "\"%s\"", job->id);
    else {
        char escaped[600];
        json_escape(job->result.detail, escaped, sizeof(escaped));
        RESCAN_LIST(refused, "{\"set\":\"%s\",\"code\":\"%s\",\"detail\":\"%s\"}", job->id,
                    job->result.code ? job->result.code : "glyph_store_failed", escaped);
    }
    glyph_rescan_next(runtime);
}

static void glyph_rescan_start(BlitRuntime *runtime)
{
    glyph_rescan.active = 1;
    glyph_rescan.pending = 0;
    memcpy(glyph_rescan.waiting, glyph_rescan.next, sizeof(glyph_rescan.next));
    glyph_rescan.waiting_count = glyph_rescan.next_count;
    glyph_rescan.next_count = 0;
    glyph_rescan.imported_used = glyph_rescan.unchanged_used = glyph_rescan.removed_used = 0;
    glyph_rescan.refused_used = glyph_rescan.skipped_used = glyph_rescan.sources_used = 0;
    blit_glyph_store.importing = 1;
    glyph_rescan_plan(runtime);
    glyph_rescan_next(runtime);
}

/* The run is over: gone dir sets uninstalled, the answer to everyone who
   asked, and a run more if someone asked meanwhile. */
static void glyph_rescan_finish(BlitRuntime *runtime)
{
    static char body[65536];
    int s, i, changed = 0, d;
    /* A dir set of a source that was read, not seen there: uninstalled.
       One of a source not read (skipped, unreadable, taken out of the
       setting) stays until the administrator removes it. */
    for (s = blit_glyph_store.count - 1; s >= 0; --s) {
        const BlitGlyphInstalled *set = blit_glyph_store.sets[s];
        char id[BLIT_GLYPH_SET_ID_MAX + 1];
        BlitGlyphResult result;
        int source = -1;
        if (set->uid >= 0 || strcmp(set->via, "dir") != 0) continue;
        for (d = 0; d < runtime->glyph_system_dir_count; ++d)
            if (strcmp(runtime->glyph_system_dirs[d], set->source) == 0) source = d;
        if (source < 0 || !glyph_rescan.source_read[source] || glyph_rescan_seen(set->id, source)) continue;
        snprintf(id, sizeof(id), "%s", set->id);
        blit_glyph_store.importing = 0;
        if (blit_glyph_store_remove(BLIT_GLYPH_SYSTEM_UID, id, &result)) {
            RESCAN_LIST(removed, "\"%s\"", id);
            changed = 1;
        }
        blit_glyph_store.importing = 1;
    }
    blit_glyph_store.importing = 0;
    glyph_rescan.active = 0;
    if (changed) glyph_sets_changed(runtime, BLIT_GLYPH_SYSTEM_UID);
    snprintf(body, sizeof(body),
             "{\"generation\":%lu,\"sources\":[%.*s],\"imported\":[%.*s],\"unchanged\":[%.*s],"
             "\"removed\":[%.*s],\"refused\":[%.*s],\"skipped\":[%.*s]}",
             blit_glyph_store.generation,
             (int)glyph_rescan.sources_used, glyph_rescan.sources,
             (int)glyph_rescan.imported_used, glyph_rescan.imported,
             (int)glyph_rescan.unchanged_used, glyph_rescan.unchanged,
             (int)glyph_rescan.removed_used, glyph_rescan.removed,
             (int)glyph_rescan.refused_used, glyph_rescan.refused,
             (int)glyph_rescan.skipped_used, glyph_rescan.skipped);
    for (i = 0; i < glyph_rescan.waiting_count; ++i) {
        const GlyphRescanWaiter *w = &glyph_rescan.waiting[i];
        if (w->http >= 0) {
            BlitHttpClient *client = &runtime->http_clients[w->http];
            if (client->used && client->glyph_waiting) {
                send_http(client->fd, 200, "OK", "application/json", body);
                client->glyph_waiting = 0;
                remove_http_client(runtime, w->http);
            }
        } else {
            frame_glyphs_reply_serial(runtime, w->serial, w->req, 200, body);
        }
    }
    glyph_rescan.waiting_count = 0;
    if (glyph_rescan.pending && !glyph_import.running) glyph_rescan_start(runtime);
}

/* A rescan asked for (HTTP_INDEX >= 0: an HTTP client, which waits; else a
   frame connection, or nobody at start). Folded into the next run when one
   is under way; started now when the store is idle. 0 when refused (the
   refusal sent). */
static int glyph_rescan_request(BlitRuntime *runtime, int http_index, unsigned long long frame_serial,
                                const char *req)
{
    GlyphRescanWaiter waiter;
    if (!blit_glyph_store.ready) {
        static const char detail[] = "The glyph store is not in use.";
        if (http_index >= 0)
            send_problem(runtime->http_clients[http_index].fd, 503, "Service Unavailable",
                         "glyph_store_unavailable", detail);
        else if (req) {
            BlitFrameClient *client = frame_glyphs_client(runtime, frame_serial);
            if (client) frame_glyphs_problem(runtime, client, req, 503, "Service Unavailable",
                                             "glyph_store_unavailable", detail);
        }
        return 0;
    }
    waiter.http = http_index;
    waiter.serial = frame_serial;
    snprintf(waiter.req, sizeof(waiter.req), "%s", req ? req : "");
    if (http_index >= 0 || req) {
        if (glyph_rescan.next_count >= BLIT_GLYPH_RESCAN_WAITERS) {
            static const char detail[] = "Too many rescans are waiting already.";
            if (http_index >= 0)
                send_problem(runtime->http_clients[http_index].fd, 409, "Conflict", "glyph_import_active", detail);
            else {
                BlitFrameClient *client = frame_glyphs_client(runtime, frame_serial);
                if (client) frame_glyphs_problem(runtime, client, req, 409, "Conflict", "glyph_import_active", detail);
            }
            return 0;
        }
        glyph_rescan.next[glyph_rescan.next_count++] = waiter;
        if (http_index >= 0) runtime->http_clients[http_index].glyph_waiting = 1;
    }
    glyph_rescan.pending = 1;
    /* Idle: now. Otherwise when the run or the import under way ends. */
    if (!glyph_rescan.active && !glyph_import.running && !blit_glyph_store.importing)
        glyph_rescan_start(runtime);
    return 1;
}

/* An HTTP client that went away is no longer waited on. */
static void glyph_rescan_detach(int index)
{
    int i;
    for (i = 0; i < glyph_rescan.waiting_count; ++i)
        if (glyph_rescan.waiting[i].http == index) glyph_rescan.waiting[i].http = -2;
    for (i = 0; i < glyph_rescan.next_count; ++i)
        if (glyph_rescan.next[i].http == index) glyph_rescan.next[i].http = -2;
}

static int glyph_rescan_pending(void)
{
    return glyph_rescan.pending && !glyph_rescan.active;
}

static void glyph_rescan_begin_pending(BlitRuntime *runtime)
{
    if (glyph_rescan.pending && !glyph_rescan.active && !glyph_import.running) glyph_rescan_start(runtime);
}
