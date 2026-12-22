#ifndef BLIT_FONT_API_H
#define BLIT_FONT_API_H

/* Fonts and glyph sets as the API serves and changes them.
   Part of blit_server.c (ADR 0248). */

static const char *const font_hinting_names[] = {"full", "light", "none"};

/* ADR 0243: every face Blit ships, from the registry's generated table, not
   from the disk: the faces this build draws with, whatever the root holds. */
typedef struct {
    const char *id, *role, *draw, *file, *family;
    int number, selectable;   /* Gitea #212: FNT binds a face by its number */
} FontRegistryFace;

#define FONT_REGISTRY_FACE(id, role, draw, file, family, number, selectable) \
    {id, role, draw, file, family, number, selectable},
static const FontRegistryFace font_registry[] = { BLIT_FONT_REGISTRY(FONT_REGISTRY_FACE) };
#undef FONT_REGISTRY_FACE

/* Gitea #212: may a cell select the registry face numbered NUMBER? */
static int font_registry_selectable(int number)
{
    size_t i;
    for (i = 0; i < sizeof(font_registry) / sizeof(font_registry[0]); ++i)
        if (font_registry[i].number == number) return font_registry[i].selectable;
    return 0;
}

/* The selectable faces as XTGETTCAP's Fnts says them: "<number>:<id>,...",
   by number. */
static void font_registry_selectable_list(char *out, size_t capacity)
{
    size_t i, used = 0;
    int number;
    out[0] = '\0';
    for (number = 1; number < 128; ++number)
        for (i = 0; i < sizeof(font_registry) / sizeof(font_registry[0]); ++i)
            if (font_registry[i].number == number && font_registry[i].selectable)
                used += (size_t)snprintf(out + used, used < capacity ? capacity - used : 0, "%s%d:%s",
                                         used ? "," : "", number, font_registry[i].id);
}

static void font_registry_json(char *body, size_t capacity, size_t *used)
{
    size_t i;
    for (i = 0; i < sizeof(font_registry) / sizeof(font_registry[0]); ++i) {
        const FontRegistryFace *face = &font_registry[i];
        char family[160] = "null";
        if (face->family) snprintf(family, sizeof(family), "\"%s\"", face->family);
        json_appendf(body, capacity, used,
            "%s{\"id\":\"%s\",\"role\":\"%s\",\"draw\":\"%s\",\"file\":\"%s\",\"family\":%s,"
            "\"number\":%d,\"selectable\":%s}",
            i ? "," : "", face->id, face->role, face->draw, face->file, family, face->number,
            face->selectable ? "true" : "false");
    }
}

/* ADR 0243 step 3: a served glyph set as GET /v1/fonts and GET
   /v1/fonts/sets report it. count is the names it lists: not deprecated,
   not retired (glyph sets section 7.4); aliases are listed. */
/* ADR 0245 section 8: an installed set's install object, as /v1/fonts,
   /v1/fonts/sets and /v1/fonts/glyphs report it. */
static void glyph_install_json(const BlitGlyphInstalled *set, char *body, size_t capacity, size_t *used)
{
    json_appendf(body, capacity, used, "{\"scope\":\"%s\",", set->uid < 0 ? "system" : "user");
    if (set->uid >= 0) json_appendf(body, capacity, used, "\"uid\":%ld,", set->uid);
    /* glyph_system_dir_valid's characters: written as it is. */
    if (set->source[0]) json_appendf(body, capacity, used, "\"source\":\"%s\",", set->source);
    json_appendf(body, capacity, used,
        "\"origin\":\"%s\",\"via\":\"%s\",\"verified\":%s,\"state\":\"%s\"",
        set->signed_set ? "catalogue" : "own", set->via, set->verified ? "true" : "false",
        set->loaded ? "loaded" : "refused");
    if (!set->loaded) {
        char escaped[512];
        json_escape(set->reason, escaped, sizeof(escaped));
        json_appendf(body, capacity, used, ",\"reason\":\"%s\"}", escaped);
        return;
    }
    json_appendf(body, capacity, used, ",\"release\":\"%s\",\"licence\":", set->names.release);
    if (set->names.licence[0]) json_appendf(body, capacity, used, "\"%s\"", set->names.licence);
    else json_appendf(body, capacity, used, "null");
    json_appendf(body, capacity, used, ",\"glyphs\":%lu,\"bytes\":%lu}",
                 (unsigned long)set->names.glyphs, (unsigned long)set->bytes);
}

static void glyph_set_json(const BlitGlyphSet *set, char *body, size_t capacity, size_t *used)
{
    const char *face = set->faces;
    json_appendf(body, capacity, used,
        "{\"id\":\"%s\",\"owner\":\"%s\",\"scope\":\"%s\",\"version\":\"%s\",\"count\":%lu,\"faces\":[",
        set->id, set->owner, set->scope, blit_glyph_set_version(set), (unsigned long)set->listed);
    while (face && *face) {
        const char *comma = strchr(face, ',');
        int n = comma ? (int)(comma - face) : (int)strlen(face);
        json_appendf(body, capacity, used, "%s\"%.*s\"", face == set->faces ? "" : ",", n, face);
        face = comma ? comma + 1 : NULL;
    }
    json_appendf(body, capacity, used, "],\"source\":\"%s\"", set->installed >= 0 ? "installed" : "shipped");
    if (set->installed >= 0 && set->installed < blit_glyph_store.count) {
        json_appendf(body, capacity, used, ",\"install\":");
        glyph_install_json(blit_glyph_store.sets[set->installed], body, capacity, used);
    }
    json_appendf(body, capacity, used, "}");
}

/* The sets VIEW sees (NULL: the system view): a uid's own, and those of
   every view it does not shadow (ADR 0245 section 1). */
static void glyph_sets_json(const BlitGlyphView *view, char *body, size_t capacity, size_t *used)
{
    int s, first = 1;
    for (s = 0; s < blit_glyph_sets.set_count; ++s) {
        if (!blit_glyph_set_in_view(view, &blit_glyph_sets.sets[s])) continue;
        if (!first) json_appendf(body, capacity, used, ",");
        glyph_set_json(&blit_glyph_sets.sets[s], body, capacity, used);
        first = 0;
    }
}

/* One name's record: its codepoint(s) in lowercase hex, and what the set
   says of it (alias_of, deprecated and replaced_by, tile). A listing entry
   is the same without the set's own fields. */
static void glyph_name_json(const BlitGlyphName *name, char *body, size_t capacity, size_t *used)
{
    unsigned i;
    json_appendf(body, capacity, used, "\"name\":\"%s\"", blit_glyph_name_text(name));
    if (!(name->flags & BLIT_GLYPH_FLAG_RETIRED)) {
        /* One codepoint, or (an emoji's) the whole sequence, in order. */
        unsigned count, k;
        const uint32_t *scalars = glyph_name_scalars(&blit_glyph_sets, name, &count);
        json_appendf(body, capacity, used, ",\"codepoints\":[");
        for (k = 0; k < count; ++k)
            json_appendf(body, capacity, used, "%s\"%lx\"", k ? "," : "", (unsigned long)scalars[k]);
        json_appendf(body, capacity, used, "]");
    }
    if (name->alias >= 0)
        json_appendf(body, capacity, used, ",\"alias_of\":\"%s\"",
                     blit_glyph_name_text(&blit_glyph_sets.names[name->alias]));
    if (name->flags & BLIT_GLYPH_FLAG_DEPRECATED)
        json_appendf(body, capacity, used, ",\"deprecated\":true");
    if (name->flags & BLIT_GLYPH_FLAG_RETIRED)
        json_appendf(body, capacity, used, ",\"retired\":true");
    if (name->by_count) {
        json_appendf(body, capacity, used, ",\"replaced_by\":[");
        for (i = 0; i < name->by_count; ++i)
            json_appendf(body, capacity, used, "%s\"%s\"", i ? "," : "",
                         blit_glyph_sets.pool + blit_glyph_sets.by[name->by + i]);
        json_appendf(body, capacity, used, "]");
    }
    if (name->tile[2])
        json_appendf(body, capacity, used,
                     ",\"tile\":{\"column\":%u,\"row\":%u,\"columns\":%u,\"rows\":%u}",
                     name->tile[0], name->tile[1], name->tile[2], name->tile[3]);
}

/* Nothing of the request is echoed: a value that did not parse is never
   written back (glyph sets section 8). One fixed text. */
#define GLYPH_MALFORMED_DETAIL \
        "A set id is 1-32 octets of a-z, 0-9 and single hyphens, starting with a letter; " \
        "a name is 1-96 octets of a-z, 0-9, hyphen and underscore, starting with a letter or " \
        "a digit. A listing takes after (a name) and limit (1-128), each at most once; " \
        "a lookup takes no query."

static void glyph_query_malformed(int fd)
{
    send_problem(fd, 400, "Bad Request", "malformed_query", GLYPH_MALFORMED_DETAIL);
}

/* GET /v1/fonts/sets[/{set}[/{name}]]: rest is the path after /v1/fonts/sets.
   Every id and name is held to the address grammar before it is looked up;
   a lookup is a binary search in the table read at start. Each form takes
   session=<id> (ADR 0245 section 8): the answer is that session's view of
   the installed sets; without it, the system view. */
/* Where a glyph-set answer goes (ADR 0245): an HTTP client's fd (fd >= 0,
   sent at once), or kept -- status, content type and the body in body --
   for the frame channel's GLYPHS reply, so the two give the same answer
   from the same function. */
typedef struct {
    int fd;
    int status;
    const char *content_type;
    char *body;
    size_t capacity;
} GlyphAnswer;

static void glyph_answer_send(GlyphAnswer *a, int status, const char *reason, const char *content_type)
{
    a->status = status;
    a->content_type = content_type;
    if (a->fd >= 0) send_http(a->fd, status, reason, content_type, a->body);
}

static void glyph_answer_problem(GlyphAnswer *a, int status, const char *reason, const char *code,
                                 const char *detail)
{
    char escaped[768];
    json_escape(detail != NULL ? detail : "", escaped, sizeof(escaped));
    snprintf(a->body, a->capacity,
             "{\"type\":\"about:blank\",\"title\":\"%s\",\"status\":%d,\"code\":\"%s\",\"detail\":\"%s\"}",
             reason, status, code, escaped);
    glyph_answer_send(a, status, reason, "application/problem+json");
}

static void glyph_answer_malformed(GlyphAnswer *a)
{
    glyph_answer_problem(a, 400, "Bad Request", "malformed_query", GLYPH_MALFORMED_DETAIL);
}

static void font_sets_answer(BlitRuntime *runtime, const BlitGlyphView *fixed_view, int view_fixed,
                             const char *rest, GlyphAnswer *a)
{
    char *body = a->body;
    size_t capacity = a->capacity;
    const char *id = rest + 1, *end, *question = strchr(rest, '?');
    const BlitGlyphSet *set;
    const BlitGlyphView *view = NULL;
    size_t used = 0, n, path_length = question ? (size_t)(question - rest) : strlen(rest);
    int page_query = 0;

    if (view_fixed) view = fixed_view;

    if (question) {
        /* session= is any form's; the rest (after, limit) a page's, read
           below. Each at most once; nothing empty. */
        const char *q = question + 1;
        int seen_session = 0;
        if (*q == '\0') {
            glyph_answer_malformed(a);
            return;
        }
        while (*q) {
            const char *amp = strchr(q, '&');
            size_t length = amp ? (size_t)(amp - q) : strlen(q);
            if (length > 8 && length <= 28 && strncmp(q, "session=", 8) == 0 && !seen_session &&
                !view_fixed) {
                BlitSession *session;
                if (strspn(q + 8, "0123456789") < length - 8 || q[8] == '0') {
                    glyph_answer_malformed(a);
                    return;
                }
                session = find_session_id(runtime, strtoull(q + 8, NULL, 10));
                if (session == NULL) {
                    glyph_answer_problem(a, 404, "Not Found", "session_not_found", "The terminal session does not exist.");
                    return;
                }
                view = session_glyph_view(session);
                seen_session = 1;
            } else {
                page_query = 1;
            }
            q = amp ? amp + 1 : q + length;
            if (amp && *q == '\0') {
                glyph_answer_malformed(a);
                return;
            }
        }
    }
    if (path_length == 0) {
        if (page_query) {
            glyph_answer_malformed(a);
            return;
        }
        json_appendf(body, capacity, &used, "{\"sets\":[");
        glyph_sets_json(view, body, capacity, &used);
        json_appendf(body, capacity, &used, "]}");
        glyph_answer_send(a, 200, "OK", "application/json");
        return;
    }
    if (*rest != '/') {
        glyph_answer_malformed(a);
        return;
    }
    end = id + strcspn(id, "/?");
    n = (size_t)(end - id);
    if (!blit_glyph_set_id_valid(id, n)) {
        glyph_answer_malformed(a);
        return;
    }
    if ((set = blit_glyph_set_find_view(view, id, n)) == NULL) {
        char detail[160], scope[16];
        if (view) glyph_scope_name(view->uid, scope, sizeof(scope));
        if ((view && blit_glyph_store_uninstalled(scope, id, n)) ||
            blit_glyph_store_uninstalled("system", id, n)) {
            /* ADR 0245 section 9: installed here once, and removed; its
               names answer the same. */
            snprintf(detail, sizeof(detail),
                     "The glyph set %.*s was uninstalled; its codepoints are kept for it if it returns.", (int)n, id);
            glyph_answer_problem(a, 410, "Gone", "uninstalled", detail);
            return;
        }
        snprintf(detail, sizeof(detail), "This terminal serves no glyph set %.*s.", (int)n, id);
        glyph_answer_problem(a, 404, "Not Found", "unknown_set", detail);
        return;
    }
    if (*end == '/') {
        const char *name = end + 1;
        const BlitGlyphName *record;
        size_t length = (size_t)(rest + path_length - name);
        if (page_query || !blit_glyph_name_valid(name, length)) {
            glyph_answer_malformed(a);
            return;
        }
        if ((record = blit_glyph_name_find(set, name, length)) == NULL) {
            char detail[192];
            snprintf(detail, sizeof(detail), "The glyph set %s has no name %.*s, and never had.", set->id,
                     (int)length, name);
            glyph_answer_problem(a, 404, "Not Found", "unknown_name", detail);
            return;
        }
        if (record->flags & BLIT_GLYPH_FLAG_RETIRED) {
            /* Retired: no longer resolves, never reused (section 6). A
               problem with the record's members as its extensions. */
            json_appendf(body, capacity, &used,
                "{\"type\":\"about:blank\",\"title\":\"Gone\",\"status\":410,\"code\":\"retired\","
                "\"detail\":\"%s/%s was retired: it no longer resolves and is never reused.\","
                "\"set\":\"%s\",\"version\":\"%s\",",
                set->id, blit_glyph_name_text(record), set->id, blit_glyph_set_version(set));
            glyph_name_json(record, body, capacity, &used);
            json_appendf(body, capacity, &used, "}");
            glyph_answer_send(a, 410, "Gone", "application/problem+json");
            return;
        }
        json_appendf(body, capacity, &used, "{\"set\":\"%s\",\"scope\":\"%s\",\"version\":\"%s\",",
                     set->id, set->scope, blit_glyph_set_version(set));
        glyph_name_json(record, body, capacity, &used);
        json_appendf(body, capacity, &used, "}");
        glyph_answer_send(a, 200, "OK", "application/json");
        return;
    }
    {
        /* The listing: a page of at most 128 listed names, bytewise, after
           `after` whether or not it is still in the set (section 7.4). */
        const char *query = *end == '?' ? end + 1 : NULL, *after = "";
        size_t after_length = 0, index, k;
        long limit = BLIT_GLYPH_PAGE_MAX;
        int seen_after = 0, seen_limit = 0, listed = 0, first = 1;
        while (query && *query) {
            const char *amp = strchr(query, '&');
            size_t length = amp ? (size_t)(amp - query) : strlen(query);
            if (length > 8 && strncmp(query, "session=", 8) == 0 && !view_fixed) {
                /* Read above. */
            } else if (length > 6 && strncmp(query, "after=", 6) == 0 && !seen_after &&
                blit_glyph_name_valid(query + 6, length - 6)) {
                seen_after = 1;
                after = query + 6;
                after_length = length - 6;
            } else if (length > 6 && length <= 9 && strncmp(query, "limit=", 6) == 0 && !seen_limit &&
                       strspn(query + 6, "0123456789") >= length - 6 && query[6] != '0') {
                seen_limit = 1;
                limit = strtol(query + 6, NULL, 10);
                if (limit < 1 || limit > BLIT_GLYPH_PAGE_MAX) {
                    glyph_answer_malformed(a);
                    return;
                }
            } else {
                glyph_answer_malformed(a);
                return;
            }
            query = amp ? amp + 1 : NULL;
            if (amp && *query == '\0') {
                glyph_answer_malformed(a);
                return;
            }
        }
        json_appendf(body, capacity, &used, "{\"set\":");
        glyph_set_json(set, body, capacity, &used);
        json_appendf(body, capacity, &used, ",\"ranges\":[");
        for (k = 0; k < set->range_count; ++k)
            json_appendf(body, capacity, &used, "%s{\"first\":\"%lx\",\"last\":\"%lx\"}", k ? "," : "",
                         (unsigned long)blit_glyph_sets.ranges[2 * (set->range_first + k)],
                         (unsigned long)blit_glyph_sets.ranges[2 * (set->range_first + k) + 1]);
        json_appendf(body, capacity, &used, "],\"names\":[");
        for (index = blit_glyph_name_after(set, after, after_length); index < set->end; ++index) {
            const BlitGlyphName *record = &blit_glyph_sets.names[index];
            if (record->flags & (BLIT_GLYPH_FLAG_DEPRECATED | BLIT_GLYPH_FLAG_RETIRED)) continue;
            if (listed == limit) break;
            json_appendf(body, capacity, &used, "%s{", first ? "" : ",");
            glyph_name_json(record, body, capacity, &used);
            json_appendf(body, capacity, &used, "}");
            first = 0;
            ++listed;
        }
        /* more: a listed name follows the last one on this page. */
        for (; index < set->end; ++index)
            if (!(blit_glyph_sets.names[index].flags & (BLIT_GLYPH_FLAG_DEPRECATED | BLIT_GLYPH_FLAG_RETIRED)))
                break;
        json_appendf(body, capacity, &used, "],\"more\":%s}", index < set->end ? "true" : "false");
        glyph_answer_send(a, 200, "OK", "application/json");
    }
}

static void font_sets_response(BlitRuntime *runtime, int fd, const char *rest, char *body, size_t capacity)
{
    GlyphAnswer a;
    a.fd = fd;
    a.status = 0;
    a.content_type = NULL;
    a.body = body;
    a.capacity = capacity;
    font_sets_answer(runtime, NULL, 0, rest, &a);
}

static void glyph_sets_changed(BlitRuntime *runtime, long uid);
static void glyph_send_result(int fd, const BlitGlyphResult *r);
static int glyph_rescan_request(BlitRuntime *runtime, int http_index, unsigned long long frame_serial,
                                const char *req);

/* The scope a path after /v1/fonts/glyphs names -- /system/ or
   /users/{uid}/ -- as a uid (BLIT_GLYPH_SYSTEM_UID for system), and where
   the set id starts; 0 when it names neither. */
static int glyph_scope_path(const char *rest, long *uid, const char **id)
{
    if (strncmp(rest, "/system/", 8) == 0) {
        *uid = BLIT_GLYPH_SYSTEM_UID;
        *id = rest + 8;
        return 1;
    }
    if (strncmp(rest, "/users/", 7) == 0) {
        const char *number = rest + 7, *slash = strchr(number, '/');
        if (!slash || !blit_glyph_uid_parse(number, (size_t)(slash - number), uid)) return 0;
        *id = slash + 1;
        return 1;
    }
    return 0;
}

/* ADR 0245: GET /v1/fonts/glyphs -- the store, the ledger's use, the
   limits, every installed set in every scope (loaded or refused) and the
   import counters; GET /v1/fonts/glyphs/{scope}/{set}/licence -- a set's
   licence text; DELETE /v1/fonts/glyphs/{scope}/{set} -- uninstall; the
   scope system or users/{uid}. REST is the path after /v1/fonts/glyphs. */
static void fonts_glyphs_response(BlitRuntime *runtime, int fd, const char *method, const char *rest,
                                  char *body, size_t capacity)
{
    const BlitGlyphStore *st = &blit_glyph_store;
    const char *id_start;
    long uid;
    size_t used = 0;
    int s;
    if (*rest == '\0' && strcmp(method, "GET") == 0) {
        char escaped[PATH_MAX + 64];
        json_escape(st->root, escaped, sizeof(escaped));
        json_appendf(body, capacity, &used, "{\"store\":{\"path\":\"%s\",\"ready\":%s,\"reason\":",
                     escaped, st->ready ? "true" : "false");
        if (st->ready) json_appendf(body, capacity, &used, "null");
        else {
            json_escape(st->reason, escaped, sizeof(escaped));
            json_appendf(body, capacity, &used, "\"%s\"", escaped);
        }
        json_appendf(body, capacity, &used,
            "},\"ledger\":{\"first\":\"%x\",\"last\":\"%x\",\"size\":%u,\"allocated\":%lu,\"free\":%lu,"
            "\"system\":{\"allocated\":%lu,\"quota\":%u},"
            "\"users\":{\"allocated\":%lu,\"share\":%u,\"quota\":%lu}},"
            "\"limits\":{\"sets_per_scope\":%d,\"sets\":%d,\"glyphs_per_set\":%d,\"names_per_set\":%d,"
            "\"font_bytes\":%lu,\"face_glyphs\":%d,\"names_bytes\":%lu,\"licence_bytes\":%lu,"
            "\"manifest_bytes\":%d,\"signature_bytes\":%d,\"system_bytes\":%llu,\"user_bytes\":%llu,"
            "\"user_allocations\":%u,\"ledger\":%u},\"sets\":[",
            BLIT_GLYPH_LEDGER_FIRST, BLIT_GLYPH_LEDGER_LAST, BLIT_GLYPH_LEDGER_SIZE,
            (unsigned long)st->ledger.allocated, (unsigned long)(BLIT_GLYPH_LEDGER_SIZE - st->ledger.allocated),
            (unsigned long)st->ledger.system_allocated, BLIT_GLYPH_SYSTEM_QUOTA,
            (unsigned long)st->ledger.users_allocated, BLIT_GLYPH_USERS_SHARE,
            (unsigned long)runtime->glyph_user_quota,
            BLIT_GLYPH_SETS_PER_SCOPE, BLIT_GLYPH_SETS_MAX, BLIT_GLYPH_SET_GLYPHS_MAX, BLIT_GLYPH_SET_NAMES_MAX,
            (unsigned long)blit_glyph_part_max[BLIT_GLYPH_PART_FONT], BLIT_GLYPH_FACE_GLYPHS_MAX,
            (unsigned long)blit_glyph_part_max[BLIT_GLYPH_PART_NAMES],
            (unsigned long)blit_glyph_part_max[BLIT_GLYPH_PART_LICENCE], BLIT_GLYPH_MANIFEST_MAX,
            BLIT_GLYPH_SIGNATURE_BYTES, BLIT_GLYPH_SYSTEM_BYTES_MAX, BLIT_GLYPH_USER_BYTES_MAX, BLIT_GLYPH_USER_QUOTA,
            BLIT_GLYPH_LEDGER_SIZE);
        for (s = 0; s < st->count; ++s) {
            const BlitGlyphInstalled *set = st->sets[s];
            json_appendf(body, capacity, &used, "%s{\"id\":\"%s\",\"version\":", s ? "," : "", set->id);
            if (set->loaded) json_appendf(body, capacity, &used, "\"%s\"", set->version);
            else json_appendf(body, capacity, &used, "null");
            json_appendf(body, capacity, &used, ",\"installed\":%lld,\"install\":", set->installed);
            glyph_install_json(set, body, capacity, &used);
            json_appendf(body, capacity, &used, "}");
        }
        json_appendf(body, capacity, &used,
            "],\"counters\":{\"names_parsed\":%llu,\"fonts_opened\":%llu,\"imports\":%llu,\"refusals\":%llu,"
            "\"removals\":%llu,\"last_import_us\":%ld}}",
            st->names_parsed, st->fonts_opened, st->imports, st->refusals, st->removals, st->last_import_us);
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
    if (strncmp(rest, "/users/", 7) == 0 && !glyph_scope_path(rest, &uid, &id_start)) {
        glyph_query_malformed(fd);
        return;
    }
    if (glyph_scope_path(rest, &uid, &id_start)) {
        const char *id = id_start, *slash = strchr(id, '/');
        size_t n = slash ? (size_t)(slash - id) : strlen(id);
        char scope[16], scope_text[40];
        BlitGlyphResult result;
        glyph_scope_name(uid, scope, sizeof(scope));
        if (uid < 0) snprintf(scope_text, sizeof(scope_text), "the system scope");
        else snprintf(scope_text, sizeof(scope_text), "uid %ld's scope", uid);
        if (!blit_glyph_installed_id_valid(id, n) || (slash && strcmp(slash, "/licence") != 0)) {
            glyph_query_malformed(fd);
            return;
        }
        if (!slash && strcmp(method, "DELETE") == 0) {
            char name[BLIT_GLYPH_SET_ID_MAX + 1];
            memcpy(name, id, n);
            name[n] = '\0';
            if (!blit_glyph_store_remove(uid, name, &result)) {
                glyph_send_result(fd, &result);
                return;
            }
            {
                char detail[160];
                snprintf(detail, sizeof(detail), "%s removed from %s", name, scope_text);
                diagnostic_log(runtime, "info", "glyph_set_removed", detail);
            }
            glyph_sets_changed(runtime, uid);
            if (uid < 0)
                snprintf(body, capacity, "{\"set\":\"%s\",\"scope\":\"system\",\"removed\":true}", name);
            else
                snprintf(body, capacity, "{\"set\":\"%s\",\"scope\":\"user\",\"uid\":%ld,\"removed\":true}",
                         name, uid);
            send_http(fd, 200, "OK", "application/json", body);
            return;
        }
        if (slash && strcmp(method, "GET") == 0) {
            const BlitGlyphInstalled *set = blit_glyph_store_find(scope, id, n);
            char path[PATH_MAX], directory[PATH_MAX];
            unsigned char *text;
            size_t length = 0;
            int missing;
            if (!set) {
                char detail[96];
                snprintf(detail, sizeof(detail), "That set is not installed in %s.", scope_text);
                send_problem(fd, 404, "Not Found", "glyph_set_not_installed", detail);
                return;
            }
            glyph_scope_directory(st->root, uid, directory, sizeof(directory));
            snprintf(path, sizeof(path), "%s/%s/licence", directory, set->id);
            text = glyph_read_part(path, blit_glyph_part_max[BLIT_GLYPH_PART_LICENCE], &length, &missing);
            if (!text || length + 1 > capacity) {
                free(text);
                send_problem(fd, 404, "Not Found", "glyph_licence_missing", "The set's licence cannot be read.");
                return;
            }
            memcpy(body, text, length);
            body[length] = '\0';
            free(text);
            if (memchr(body, '\0', length)) {
                send_problem(fd, 422, "Unprocessable Entity", "glyph_licence_binary", "The licence is not text.");
                return;
            }
            send_http(fd, 200, "OK", "text/plain; charset=utf-8", body);
            return;
        }
    }
    send_problem(fd, 405, "Method Not Allowed", "method_not_allowed",
                 "This gateway route does not support the requested method.");
}

static void fonts_json(const BlitRuntime *runtime, char *body, size_t capacity)
{
    char escaped_path[512];
    char arabic_json[2700] = "null";
    char master_json[64] = "null", master_fit_json[16] = "null";
    const char *active_id;
    const BlitFontGrid *master;
    size_t used = 0;
    int i, crisp = 0;
    int first = 1;

    active_id = blit_font_profile_for_path(runtime->font.path);
    /* ADR 0227: the master a font of masters is drawn with at this size. */
    if ((master = blit_raster_master(runtime->font.raster_state, &crisp)) != NULL) {
        snprintf(master_json, sizeof(master_json), "\"%dx%d\"", master->width, master->height);
        snprintf(master_fit_json, sizeof(master_fit_json), "\"%s\"", crisp ? "crisp" : "scaled");
    }
    /* ADR 0241, 0243: the one Arabic face, for every text font, pixel
       fonts included; null when it is not attached (a boot without the
       file), when Arabic is drawn cell by cell from the glyph stack. */
    if (blit_raster_arabic_words_path(runtime->font.raster_state)) {
        const BlitRaster *raster = runtime->font.raster_state;
        char path[2048], family[512];
        json_escape(blit_raster_arabic_words_path(raster), path, sizeof(path));
        json_escape(blit_raster_arabic_words_family(raster), family, sizeof(family));
        snprintf(arabic_json, sizeof(arabic_json),
                 "{\"family\":\"%s\",\"path\":\"%s\",\"shaping\":\"words\"}", family, path);
    }
    json_escape(runtime->font.path, escaped_path, sizeof(escaped_path));
    used += (size_t)snprintf(body + used, capacity - used,
        "{\"revision\":1,\"active\":{\"id\":\"%s\",\"path\":\"%s\","
        "\"scale\":%.4f,\"size_px\":%d,\"sizing\":\"%s\",\"hinting\":\"%s\","
        "\"arabic\":%s,\"cell_pixels\":{\"width\":%d,\"height\":%d},"
        /* The loaded font's own identity.  Without it nothing can tell that a
           run picked up a different artifact under the same name, which is
           exactly how a stale 540-glyph copy in the build tree rendered
           characters as '?' while the released package drew them. */
        "\"glyphs\":%lu,\"mappings\":%lu,"
        "\"rasterization\":\"%s\",\"colour_glyphs\":%s,"
        "\"master\":%s,\"master_fit\":%s,"
        "\"raster_cache\":{\"bytes\":%lu,\"renders\":%lu}},"
        "\"profiles\":[",
        active_id, escaped_path, font_scale_value(runtime),
        runtime_terminal_cell_height(runtime),
        runtime->font_size_px > 0 ? "pixels" : "scale",
        font_hinting_names[runtime->font_hinting],
        arabic_json,
        runtime_terminal_cell_width(runtime),
        runtime_terminal_cell_height(runtime),
        (unsigned long)runtime->font.glyph_count,
        (unsigned long)runtime->font.unicode_count,
        blit_font_is_outline(runtime->font.path) ? "native-antialiased" : "bitmap-nearest",
        runtime->font.raster_get ? "true" : "false",
        master_json, master_fit_json,
        (unsigned long)blit_raster_cached_bytes(runtime->font.raster_state),
        blit_raster_render_count(runtime->font.raster_state));
    /* ADR 0195: the list is what the font directories hold right now. */
    blit_font_discover();
    for (i = 0; i < blit_font_profile_count() && used + 128 < capacity; ++i) {
        const char *id = blit_font_profile_id(i);
        const char *path = blit_font_profile_path(i);
        char profile_path[1024], title[256];
        char masters_json[160] = "";
        BlitFontMaster masters[BLIT_FONT_MAX_MASTERS];
        int master_count, m;
        size_t masters_used;
        json_escape(blit_font_profile_title(i), title, sizeof(title));
        json_escape(path, profile_path, sizeof(profile_path));
        /* ADR 0227: a font of masters lists their design cells. */
        master_count = blit_font_masters(path, masters, BLIT_FONT_MAX_MASTERS);
        for (m = 0, masters_used = 0; m < master_count; ++m)
            masters_used += (size_t)snprintf(masters_json + masters_used,
                sizeof(masters_json) - masters_used, "%s\"%dx%d\"%s",
                m ? "," : ",\"masters\":[", masters[m].grid.width, masters[m].grid.height,
                m + 1 == master_count ? "]" : "");
        used += (size_t)snprintf(body + used, capacity - used,
            "%s{\"id\":\"%s\",\"title\":\"%s\",\"path\":\"%s\",\"source\":\"%s\","
            "\"available\":%s,\"rasterization\":\"%s\"%s}",
            first ? "" : ",", id, title, profile_path,
            blit_font_profile_local(i) ? "local" : "shipped",
            blit_font_profile_available(i) ? "true" : "false",
            blit_font_is_outline(path) ? "native-antialiased" : "bitmap-nearest",
            masters_json);
        first = 0;
    }
    used += (size_t)snprintf(body + used, capacity - used, "],\"rejected\":[");
    for (i = 0, first = 1; i < blit_font_rejected_count() && used + 128 < capacity; ++i) {
        const char *reason = "";
        char escaped_reject[1024], escaped_reason[256];
        json_escape(blit_font_rejected(i, &reason), escaped_reject, sizeof(escaped_reject));
        json_escape(reason, escaped_reason, sizeof(escaped_reason));
        used += (size_t)snprintf(body + used, capacity - used,
            "%s{\"path\":\"%s\",\"reason\":\"%s\"}", first ? "" : ",",
            escaped_reject, escaped_reason);
        first = 0;
    }
    json_appendf(body, capacity, &used, "],\"registry\":[");
    font_registry_json(body, capacity, &used);
    json_appendf(body, capacity, &used, "],\"sets\":[");
    glyph_sets_json(NULL, body, capacity, &used);
    json_appendf(body, capacity, &used, "]}");
}

/* One packaged catalogue is used by the generator and discovery API; do not
   duplicate private-use mappings in the server or Control Panel. */
static int font_icons_json(char *body, size_t capacity)
{
    char path[1024];
    FILE *file;
    /* Bounded, not tight: the catalogue grows with each icon family (the
       file icons took it past 16 KiB, then past 60). */
    size_t length, limit = capacity < 262144 ? capacity : 262144;
    int too_long, failed;
    if (limit < 2 || snprintf(path, sizeof(path), "%s", blit_font_root_file(BLIT_FONT_ICON_CATALOGUE))
        >= (int)sizeof(path)) return 0;
    file = fopen(path, "rb");
    if (!file) return 0;
    length = fread(body, 1, limit - 1, file);
    too_long = fgetc(file) != EOF;
    failed = ferror(file);
    fclose(file);
    if (!length || too_long || failed) return 0;
    body[length] = '\0';
    return 1;
}

#include "blit_icon_codepoints.h"

/* ADR 0212: the catalogue as served. Its revision is the SHA-256 of the file
   as packaged -- the hash fonts.source.json pins -- put first in the body as
   "revision" and sent as the ETag, so a client holding a long connection can
   tell the catalogue changed, and a conditional request (If-None-Match) is
   answered 304. no-cache, not no-store: it may be kept, and must be asked
   about. ADR 0243: while the old icon range still draws, "deprecated_range"
   follows it: that range, and where it moved (each glyph at old + 0x1000);
   the file itself, which Hibr reads, keeps its shape. */
static void font_icons_response(int fd, const char *request, char *body, size_t capacity)
{
    static const char key[] = "\"revision\":\"";
    char revision[65], etag[96], extra[128], match[512], deprecated[96] = "";
    size_t length, add, more;
    char *brace;
#ifdef BLIT_ICON_OLD_FIRST
    snprintf(deprecated, sizeof(deprecated),
             "\"deprecated_range\":{\"from\":\"%X\",\"to\":\"%X\",\"moved_to\":\"%X\"},",
             BLIT_ICON_OLD_FIRST, BLIT_ICON_OLD_LAST, BLIT_ICON_FIRST);
#endif
    more = strlen(deprecated);
    add = sizeof(key) - 1 + 64 + 2 + more;
    if (capacity < add + 2 || !font_icons_json(body, capacity - add - 1) ||
        (brace = strchr(body, '{')) == NULL) {
        send_problem(fd, 503, "Service Unavailable", "font_icon_catalogue_unavailable",
            "The packaged font icon catalogue is missing, unreadable or exceeds its size limit.");
        return;
    }
    length = strlen(body);
    blit_sha256_hex(body, length, revision);
    snprintf(etag, sizeof(etag), "\"%s\"", revision);
    snprintf(extra, sizeof(extra), "ETag: %s\r\n", etag);
    if (request_header(request, "If-None-Match:", match, sizeof(match)) &&
        (strcmp(match, "*") == 0 || strstr(match, revision) != NULL)) {
        send_http_with(fd, 304, "Not Modified", "application/json", "no-cache", extra, "");
        return;
    }
    memmove(brace + 1 + add, brace + 1, length - (size_t)(brace + 1 - body) + 1);
    memcpy(brace + 1, key, sizeof(key) - 1);
    memcpy(brace + 1 + sizeof(key) - 1, revision, 64);
    memcpy(brace + 1 + sizeof(key) - 1 + 64, "\",", 2);
    memcpy(brace + 1 + sizeof(key) - 1 + 64 + 2, deprecated, more);
    send_http_with(fd, 200, "OK", "application/json", "no-cache", extra, body);
}

static int font_path_for_id(const char *id, char *path, size_t capacity)
{
    int i;

    if (id == NULL || id[0] == '\0')
        return 0;
    blit_font_discover();
    for (i = 0; i < blit_font_profile_count(); ++i) {
        if (strcmp(id, blit_font_profile_id(i)) == 0) {
            snprintf(path, capacity, "%s", blit_font_profile_path(i));
            return 1;
        }
    }
    return 0;
}

/* The same size-policy parser serves live requests and stored settings.
   -1: legacy scale, -2: pixel size, -3: duplicate/competing size controls. */
static int font_sizing_parse(const char *configuration, int *scale, int *pixels)
{
    const char *cursor = configuration;
    char key[128], value[512];
    unsigned seen = 0;
    int parsed_scale = *scale, parsed_pixels = *pixels;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                       sizeof(value))) != NULL) {
        if (strcmp(key, "scale") == 0) {
            if (seen & 1u) return -3;
            seen |= 1u;
            parsed_scale = parse_font_scale_text(value);
            if (!parsed_scale) return -1;
        } else if (strcmp(key, "size_px") == 0) {
            char *end;
            double number;
            if (seen & 2u) return -3;
            seen |= 2u;
            number = strtod(value, &end);
            end = (char *)json_space(end);
            if (end == value || *end || !(number >= BLIT_FONT_SIZE_MIN_PX &&
                number <= BLIT_FONT_SIZE_MAX_PX) || number != (int)number)
                return -2;
            parsed_pixels = (int)number;
        }
    }
    if (seen == 3u) return -3;
    if (seen == 1u) { *scale = parsed_scale; *pixels = 0; }
    if (seen == 2u) { *scale = 0; *pixels = parsed_pixels; }
    return 1;
}

/* One parser for the font settings that are a word from a short list, serving
   live requests and stored settings alike. An absent key leaves *choice
   alone; -4 is a value that is not one of the words (ADR 0218). */
static int font_word_parse(const char *configuration, const char *key,
                           const char *const *words, unsigned count, int *choice)
{
    char value[64];
    unsigned i;
    if (json_key_cursor(configuration, key) == NULL) return 1;
    if (!json_string(configuration, key, value, sizeof(value))) return -4;
    for (i = 0; i < count; ++i)
        if (strcmp(value, words[i]) == 0) { *choice = (int)i; return 1; }
    return -4;
}

static int font_hinting_parse(const char *configuration, int *hinting)
{
    return font_word_parse(configuration, "hinting", font_hinting_names,
                           sizeof(font_hinting_names) / sizeof(font_hinting_names[0]), hinting);
}

/* words_required: a word face that cannot be attached fails the change
   (it is never lost by one); otherwise Arabic is drawn cell by cell from
   the glyph stack until a later change attaches it. */
static int prepare_font_raster(BlitFont *font, const char *path,
                                int scale, int pixels, int hinting, int words_required,
                                BlitRaster **result)
{
    char colour[1024];

    /* ADR 0195: the emoji faces and the glyph stack are the root's. A pixel
       font (ADR 0199) has no outline: it keeps its own glyphs and borrows
       the stack for those it lacks. */
    snprintf(colour, sizeof(colour), "%s", blit_font_root_file(BLIT_FACE_COLOUR));
    *result = blit_font_is_outline(path) ?
        blit_raster_open(font, path, colour,
                         font_cell_dimension(font, 1, scale, pixels),
                         font_cell_dimension(font, 0, scale, pixels)) :
        blit_raster_open_pixel(font, colour,
                               font_cell_dimension(font, 1, scale, pixels),
                               font_cell_dimension(font, 0, scale, pixels));
    /* Without the stack a pixel font still draws everything it has, as it
       always did; only an outline font cannot draw at all. */
    if (!*result) return !blit_font_is_outline(path);
    if (*result && !blit_raster_set_hinting(*result, (BlitRasterHinting)hinting)) {
        blit_raster_close(*result);
        *result = NULL;
        return 0;
    }
    /* ADR 0241, 0243: Arabic is shaped as words in the one Arabic face,
       for pixel fonts too; a run it refuses is drawn cell by cell from the
       glyph stack. */
    if (!blit_raster_set_arabic_words(*result, blit_font_arabic_words_path())) {
        if (words_required) {
            blit_raster_close(*result);
            *result = NULL;
            return 0;
        }
        fprintf(stderr, "blit: Arabic word face %s could not be attached; "
                "Arabic is drawn cell by cell from the glyph stack\n",
                blit_font_arabic_words_path());
    }
    return 1;
}

static int apply_font_configuration(BlitRuntime *runtime, const char *path,
                                    int scale_tenths, int size_px, int hinting)
{
    BlitFont candidate;
    BlitRaster *raster = NULL;
    int i;

    if (runtime == NULL || path == NULL || path[0] == '\0' ||
        (size_px == 0 ? (scale_tenths < BLIT_FONT_SCALE_MIN_TENTHS ||
                        scale_tenths > BLIT_FONT_SCALE_MAX_TENTHS) :
         (size_px < BLIT_FONT_SIZE_MIN_PX || size_px > BLIT_FONT_SIZE_MAX_PX ||
          scale_tenths != 0)))
        return 0;
    memset(&candidate, 0, sizeof(candidate));
    if (strcmp(path, runtime->font.path) != 0 &&
        blit_font_load_path(&candidate, path) != 0) {
        blit_font_free(&candidate);
        return 0;
    }
    /* Do not install -- or keep -- a font that makes a configured partition
       smaller than one complete cell. Checked first, for an unchanged font
       too, before anything is rasterised or replaced. */
    for (i = 0; i < runtime->display_count; ++i) {
        int columns, rows;
        const BlitFont *font = candidate.data != NULL ? &candidate : &runtime->font;
        int cell_width = font_cell_dimension(font, 1, scale_tenths, size_px);
        int cell_height = font_cell_dimension(font, 0, scale_tenths, size_px);
        display_layout_resolve(runtime, runtime->settings_document,
                               &runtime->displays[i], &columns, &rows);
        if (runtime->displays[i].bounds.w / columns < cell_width ||
            runtime->displays[i].bounds.h / rows < cell_height) {
            blit_font_free(&candidate);
            return 0;
        }
    }
    /* Already the active font: nothing to rasterise, reflow or redraw. */
    if (candidate.data == NULL && runtime->font.data != NULL &&
        scale_tenths == runtime->font_scale_tenths && size_px == runtime->font_size_px &&
        hinting == runtime->font_hinting)
        return 1;
    /* A change keeps the Arabic face the running raster has (ADR 0243). */
    if (!prepare_font_raster(candidate.data ? &candidate : &runtime->font,
                             path, scale_tenths, size_px, hinting,
                             blit_raster_arabic_words_path(runtime->font.raster_state) != NULL,
                             &raster)) {
        blit_font_free(&candidate); return 0;
    }
    if (candidate.data != NULL) {
        blit_font_free(&runtime->font);
        runtime->font = candidate;
    }
    blit_raster_attach(&runtime->font, raster);
    runtime->font_scale_tenths = scale_tenths;
    runtime->font_size_px = size_px;
    runtime->font_hinting = hinting;
    discover_panes(runtime);
    /* A font change alters every cell's physical rectangle. Rebuilding the
       atlas and reflowing surfaces is not enough: the next presentation must
       be scheduled even when the document was otherwise idle. */
    runtime->render_pending = 1;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        BlitSurface *surface;
        BlitPane *pane;
        int width;
        int height;
        int old_cell_width;
        int old_cell_height;
        int old_width;
        int old_height;
        if (!session->used)
            continue;
        old_cell_width = session->terminal_cell_width;
        old_cell_height = session->terminal_cell_height;
        session->terminal_cell_width = runtime_terminal_cell_width(runtime);
        session->terminal_cell_height = runtime_terminal_cell_height(runtime);
        pane = find_pane_id(runtime, session->pane_id);
        surface = find_surface_id(runtime, session->id);
        if (pane != NULL) {
            width = pane->width;
            height = pane->height;
        } else if (session->hibr_process || session->display_id[0] != '\0') {
            int display_index = session->display_id[0] != '\0' ?
                display_index_for_id(runtime, session->display_id) : 0;
            if (display_index < 0 || display_index >= runtime->display_count)
                return 0;
            width = runtime->displays[display_index].bounds.w /
                runtime_terminal_cell_width(runtime);
            height = runtime->displays[display_index].bounds.h /
                runtime_terminal_cell_height(runtime);
            if (width < 1) width = 1;
            if (height < 1) height = 1;
            if (width > BLIT_MAX_CELL_COLS) width = BLIT_MAX_CELL_COLS;
            if (height > BLIT_MAX_CELL_ROWS) height = BLIT_MAX_CELL_ROWS;
        } else if (surface != NULL) {
            width = surface->width;
            height = surface->height;
        } else {
            continue;
        }
        if (surface == NULL)
            return 0;
        old_width = surface->width;
        old_height = surface->height;
        if (!resize_session_surface(session, surface, width, height))
            return 0;
        arm_layout_reassert(session, old_width != width ||
                            old_height != height ||
                            old_cell_width != session->terminal_cell_width ||
                            old_cell_height != session->terminal_cell_height);
        ++session->revision;
    }
    ++runtime->topology_revision;
    runtime->render_pending = 1;
    return 1;
}

#endif
