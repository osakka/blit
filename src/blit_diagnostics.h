#ifndef BLIT_DIAGNOSTICS_H
#define BLIT_DIAGNOSTICS_H

/* What the server says about itself: logs, traces, counters, the diagnostics
   documents; and the JSON writer they and every other document use.
   Part of blit_server.c (ADR 0248). */

static void json_escape(const char *input, char *output, size_t capacity)
{
    /* Bytes that are escaped (" and \\ ) or dropped (other controls); runs
       of anything else are copied whole. */
    static const char special[] =
        "\"\\\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f"
        "\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d\x1e\x1f";
    size_t in = 0;
    size_t out = 0;

    if (capacity == 0) return;
    while (input[in] != '\0' && out + 2 < capacity) {
        size_t plain = strcspn(input + in, special);
        unsigned char c;
        if (plain > 0) {
            if (plain > capacity - 2 - out) plain = capacity - 2 - out;
            memcpy(output + out, input + in, plain);
            out += plain;
            in += plain;
            continue;
        }
        c = (unsigned char)input[in++];
        if (c == '"' || c == '\\') {
            output[out++] = '\\';
            output[out++] = (char)c;
        } else if (c == '\n' && out + 2 < capacity) {
            output[out++] = '\\';
            output[out++] = 'n';
        }
    }
    output[out] = '\0';
}

static int json_appendf(char *body, size_t capacity, size_t *used,
                        const char *format, ...)
{
    int written;
    va_list arguments;

    if (*used >= capacity)
        return 0;
    va_start(arguments, format);
    written = vsnprintf(body + *used, capacity - *used, format, arguments);
    va_end(arguments);
    if (written < 0 || (size_t)written >= capacity - *used) {
        /* What did not fit is not left half written after the end. */
        body[*used] = '\0';
        return 0;
    }
    *used += (size_t)written;
    return 1;
}

static void diagnostic_log(BlitRuntime *runtime, const char *severity,
                           const char *code, const char *detail)
{
    char escaped[320];
    int slot;
    if (runtime == NULL) return;
    json_escape(detail != NULL ? detail : "", escaped, sizeof(escaped));
    slot = runtime->diagnostic_log_next;
    snprintf(runtime->diagnostic_logs[slot],
             sizeof(runtime->diagnostic_logs[slot]),
             "{\"sequence\":%llu,\"severity\":\"%s\","
             "\"code\":\"%s\",\"detail\":\"%s\"}",
             ++runtime->diagnostic_log_sequence,
             severity != NULL ? severity : "info",
             code != NULL ? code : "runtime",
             escaped);
    runtime->diagnostic_log_next =
        (runtime->diagnostic_log_next + 1) % BLIT_MAX_RUNTIME_LOGS;
    if (runtime->diagnostic_log_count < BLIT_MAX_RUNTIME_LOGS)
        ++runtime->diagnostic_log_count;
}

static void diagnostic_trace(BlitRuntime *runtime, const char *kind,
                             const char *detail)
{
    char escaped[512];
    char (*events)[768];
    int *event_count;
    int *event_next;
    int slot;

    if (runtime == NULL)
        return;
    json_escape(detail != NULL ? detail : "", escaped, sizeof(escaped));
    if (kind != NULL && strcmp(kind, "graphics_payload") == 0) {
        events = runtime->diagnostic_graphics_trace;
        event_count = &runtime->diagnostic_graphics_trace_count;
        event_next = &runtime->diagnostic_graphics_trace_next;
    } else if (kind != NULL && strcmp(kind, "surface_update") != 0) {
        events = runtime->diagnostic_critical_trace;
        event_count = &runtime->diagnostic_critical_trace_count;
        event_next = &runtime->diagnostic_critical_trace_next;
    } else {
        events = runtime->diagnostic_trace;
        event_count = &runtime->diagnostic_trace_count;
        event_next = &runtime->diagnostic_trace_next;
    }
    slot = *event_next;
    snprintf(events[slot], sizeof(events[slot]),
             "{\"sequence\":%llu,\"time_us\":%llu,\"kind\":\"%s\","
             "\"detail\":\"%s\"}",
             ++runtime->diagnostic_trace_sequence,
             (unsigned long long)monotonic_us(),
             kind != NULL ? kind : "runtime", escaped);
    *event_next = (*event_next + 1) % BLIT_MAX_TRACE_EVENTS;
    if (*event_count < BLIT_MAX_TRACE_EVENTS)
        ++*event_count;
}

static void diagnostic_trace_json(BlitRuntime *runtime, char *body,
                                  size_t capacity, const char *kind_filter,
                                  int limit)
{
    size_t used = 0;
    /* Which ring the filter is asking about. An absent filter still means the
       surface ring, as it always has. */
    int named = kind_filter != NULL && kind_filter[0] != '\0';
    int graphics = named && strcmp(kind_filter, "graphics_payload") == 0;
    int critical = named && !graphics &&
        strcmp(kind_filter, "surface_update") != 0;
    char (*events)[768] = graphics ? runtime->diagnostic_graphics_trace :
        critical ? runtime->diagnostic_critical_trace :
        runtime->diagnostic_trace;
    int count = graphics ? runtime->diagnostic_graphics_trace_count :
        critical ? runtime->diagnostic_critical_trace_count :
        runtime->diagnostic_trace_count;
    int next = graphics ? runtime->diagnostic_graphics_trace_next :
        critical ? runtime->diagnostic_critical_trace_next :
        runtime->diagnostic_trace_next;
    int index = (next - count +
                 BLIT_MAX_TRACE_EVENTS) % BLIT_MAX_TRACE_EVENTS;
    int first = 1;
    int matching = 0;
    int skip;

    if (limit < 1)
        limit = BLIT_DEFAULT_TRACE_LIMIT;
    if (limit > BLIT_MAX_TRACE_EVENTS)
        limit = BLIT_MAX_TRACE_EVENTS;
    {
        int scan_count = count;
        int scan_index = index;
        while (scan_count-- > 0) {
            if (kind_filter == NULL || kind_filter[0] == '\0' ||
                strstr(events[scan_index], kind_filter) != NULL)
                ++matching;
            scan_index = (scan_index + 1) % BLIT_MAX_TRACE_EVENTS;
        }
    }
    skip = matching > limit ? matching - limit : 0;

    json_appendf(body, capacity, &used,
                 "{\"revision\":%llu,\"events\":[",
                 runtime->diagnostic_trace_sequence);
    while (count-- > 0 && used + 4 < capacity) {
        int include = kind_filter == NULL || kind_filter[0] == '\0' ||
            strstr(events[index], kind_filter) != NULL;
        if (include) {
            if (skip > 0)
                --skip;
            else {
                json_appendf(body, capacity, &used, "%s%s",
                             first ? "" : ",", events[index]);
                first = 0;
            }
        }
        index = (index + 1) % BLIT_MAX_TRACE_EVENTS;
    }
    json_appendf(body, capacity, &used, "]}");
}

static unsigned long long diagnostic_missed_deadlines(
    const BlitRuntime *runtime)
{
    unsigned long long total = 0;
    int i;
    for (i = 0; i < runtime->output_count; ++i)
        total += runtime->render_missed_deadlines[i];
    return total;
}



static unsigned long long diagnostic_pixel_frames_pending(
    const BlitRuntime *runtime)
{
    unsigned long long total = 0;
    int i;
    for (i = 0; i < runtime->output_count; ++i)
        total += runtime->pixel_frames_pending[i];
    return total;
}





static unsigned long long diagnostic_stream_queue_bytes(
    const BlitRuntime *runtime)
{
    unsigned long long total = 0;
    int i;
    for (i = 0; i < BLIT_MAX_STREAMS; ++i)
        if (runtime->streams[i].used)
            total += runtime->streams[i].receive_length;
    return total;
}

static void record_input_dispatch(BlitRuntime *runtime, uint64_t started_us)
{
    double elapsed;
    uint64_t now;
    if (runtime == NULL)
        return;
    now = monotonic_us();
    elapsed = now >= started_us ? (double)(now - started_us) / 1000.0 : 0.0;
    ++runtime->diagnostic_input_events;
    runtime->last_input_us = now;
    runtime->diagnostic_last_input_dispatch_ms = elapsed;
    if (elapsed > runtime->diagnostic_max_input_dispatch_ms)
        runtime->diagnostic_max_input_dispatch_ms = elapsed;
}

static void record_surface_commit(BlitRuntime *runtime)
{
    uint64_t now;

    if (runtime == NULL)
        return;
    now = monotonic_us();
    if (runtime->diagnostic_last_surface_commit_us > 0 &&
        now >= runtime->diagnostic_last_surface_commit_us) {
        double gap = (double)(now -
            runtime->diagnostic_last_surface_commit_us) / 1000.0;
        runtime->diagnostic_last_surface_commit_gap_ms = gap;
        if (gap > runtime->diagnostic_max_surface_commit_gap_ms)
            runtime->diagnostic_max_surface_commit_gap_ms = gap;
    }
    runtime->diagnostic_last_surface_commit_us = now;
    if (runtime->diagnostic_surface_rate_started_us == 0)
        runtime->diagnostic_surface_rate_started_us = now;
    ++runtime->diagnostic_surface_rate_commits;
    if (now >= runtime->diagnostic_surface_rate_started_us &&
        now - runtime->diagnostic_surface_rate_started_us >= 500000ULL) {
        uint64_t elapsed = now - runtime->diagnostic_surface_rate_started_us;
        runtime->diagnostic_surface_commit_hz =
            (double)runtime->diagnostic_surface_rate_commits * 1000000.0 /
            (double)elapsed;
        runtime->diagnostic_surface_commit_window_ms = elapsed / 1000ULL;
        runtime->diagnostic_surface_rate_last_commits =
            runtime->diagnostic_surface_rate_commits;
        ++runtime->diagnostic_surface_commit_window_sequence;
        runtime->diagnostic_surface_rate_started_us = now;
        runtime->diagnostic_surface_rate_commits = 0;
    }
}

/* Read a known native owner only, with PID-reuse protection. CPU counters
   are cumulative milliseconds, not a misleading instantaneous percentage. */
static double diagnostic_owner_cpu_ms(pid_t pid, unsigned long long expected_start)
{
    char path[64], data[4096], *cursor, *save, *field;
    unsigned long long user = 0, system = 0, start = 0;
    int fd, number = 3;
    ssize_t length;
    long ticks = sysconf(_SC_CLK_TCK);
    if (pid <= 1 || !expected_start || ticks <= 0) return -1;
    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    length = read(fd, data, sizeof(data)-1); close(fd);
    if (length <= 0) return -1;
    data[length] = 0; cursor = strrchr(data, ')');
    if (cursor == NULL) return -1;
    for (field = strtok_r(cursor + 1, " ", &save); field;
         field = strtok_r(NULL, " ", &save), ++number) {
        if (number == 14) user = strtoull(field, NULL, 10);
        if (number == 15) system = strtoull(field, NULL, 10);
        if (number == 22) { start = strtoull(field, NULL, 10); break; }
    }
    return start == expected_start ? (double)(user + system) * 1000.0 / ticks : -1;
}

/* The signed-in desktop's CPU: the process Hibr names as its owner and
   every process under it, each with the children it has reaped, so the
   desktop proper (a child of the process the login started) and whatever it
   runs are counted. A child that exits unreaped by the tree drops out, so
   the sum can step down; callers diff two samples. The root's start time
   guards against a reused pid. It reads every process of the owner's, so
   a sum is kept for a second: a script polling the runtime diagnostics
   must not stall the loop it measures. */
static double diagnostic_tree_cpu_ms(pid_t root, unsigned long long expected_start,
                                     uid_t uid)
{
    enum { MAX = 4096 };
    static long pids[MAX], parents[MAX];
    static unsigned long long ticks_used[MAX];
    static int tree[MAX];
    static pid_t cached_root;
    static unsigned long long cached_start;
    static uint64_t cached_us;
    static double cached;
    uint64_t now = monotonic_us();
    long ticks = sysconf(_SC_CLK_TCK);
    char path[64];
    double total = 0;
    int count = 0, members = 0, i, k;
    DIR *proc;
    struct dirent *entry;

    if (root <= 1 || !expected_start || ticks <= 0 ||
        diagnostic_owner_cpu_ms(root, expected_start) < 0)
        return -1;
    if (cached_us != 0 && root == cached_root && expected_start == cached_start &&
        now - cached_us < 1000000ULL)
        return cached;
    proc = opendir("/proc");
    while (proc != NULL && count < MAX && (entry = readdir(proc)) != NULL) {
        char data[1024], *cursor, *save, *field, *end;
        unsigned long long used = 0;
        long pid = strtol(entry->d_name, &end, 10), ppid = 0;
        int fd, number = 3;
        ssize_t length;
        struct stat info;
        if (*end != 0 || pid <= 0) continue;
        snprintf(path, sizeof(path), "/proc/%ld", pid);
        if (stat(path, &info) != 0 || info.st_uid != uid) continue;
        snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        length = read(fd, data, sizeof(data) - 1);
        close(fd);
        if (length <= 0) continue;
        data[length] = 0;
        cursor = strrchr(data, ')');
        if (cursor == NULL) continue;
        for (field = strtok_r(cursor + 1, " ", &save); field;
             field = strtok_r(NULL, " ", &save), ++number) {
            if (number == 4) ppid = strtol(field, NULL, 10);
            if (number >= 14 && number <= 17) used += strtoull(field, NULL, 10);
            if (number == 17) break;
        }
        if (pid == (long)root) tree[members++] = count;
        pids[count] = pid;
        parents[count] = ppid;
        ticks_used[count] = used;
        ++count;
    }
    if (proc != NULL) closedir(proc);
    /* Outward from the root: each member's children join the list once. */
    for (k = 0; k < members; ++k) {
        total += (double)ticks_used[tree[k]] * 1000.0 / (double)ticks;
        for (i = 0; i < count; ++i)
            if (parents[i] == pids[tree[k]] && pids[i] != (long)root)
                tree[members++] = i;
    }
    cached_root = root;
    cached_start = expected_start;
    cached_us = now;
    cached = total;
    return total;
}

/* The logged-in owner's processes, busiest first by cumulative CPU, so a
   desktop that is slow because something upstream of Blit is saturating a
   core can be diagnosed through the API. Callers diff two samples. */
typedef struct {
    long pid, ppid, threads;
    double cpu_ms;
    unsigned long long rss_kib;
    char comm[64];
} DiagnosticProcess;

static int diagnostic_process_read(long pid, uid_t want_uid, DiagnosticProcess *out)
{
    char path[64], data[4096], *open_paren, *close_paren, *cursor, *save, *field;
    struct stat info;
    unsigned long long user = 0, system = 0, rss_pages = 0;
    long ticks = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
    int fd, number = 3;
    ssize_t length;
    snprintf(path, sizeof(path), "/proc/%ld", pid);
    if (stat(path, &info) != 0 || info.st_uid != want_uid) return 0;
    snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    length = read(fd, data, sizeof(data) - 1);
    close(fd);
    if (length <= 0 || ticks <= 0) return 0;
    data[length] = 0;
    open_paren = strchr(data, '(');
    close_paren = strrchr(data, ')');
    if (open_paren == NULL || close_paren == NULL || close_paren < open_paren) return 0;
    memset(out, 0, sizeof(*out));
    out->pid = pid;
    snprintf(out->comm, sizeof(out->comm), "%.*s",
             (int)(close_paren - open_paren - 1), open_paren + 1);
    for (field = strtok_r(close_paren + 1, " ", &save); field;
         field = strtok_r(NULL, " ", &save), ++number) {
        if (number == 4) out->ppid = strtol(field, NULL, 10);
        if (number == 14) user = strtoull(field, NULL, 10);
        if (number == 15) system = strtoull(field, NULL, 10);
        if (number == 20) out->threads = strtol(field, NULL, 10);
        if (number == 24) { rss_pages = strtoull(field, NULL, 10); break; }
    }
    out->cpu_ms = (double)(user + system) * 1000.0 / (double)ticks;
    out->rss_kib = rss_pages * (unsigned long long)(page > 0 ? page : 4096) / 1024ULL;
    return 1;
}

static void diagnostic_processes_json(const BlitRuntime *runtime, char *body,
                                      size_t capacity)
{
    enum { KEEP = 16 };
    DiagnosticProcess top[KEEP], candidate;
    int kept = 0, i, have_owner = 0;
    uid_t owner = 0;
    size_t used;
    DIR *proc;
    struct dirent *entry;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        const BlitSession *session = &runtime->sessions[i];
        if (session->used && session->login_manager &&
            session->login_identity_state == 2) {
            owner = session->login_identity_uid;
            have_owner = 1;
            break;
        }
    }
    if (!have_owner) owner = getuid();
    proc = opendir("/proc");
    while (proc != NULL && (entry = readdir(proc)) != NULL) {
        char *end;
        long pid = strtol(entry->d_name, &end, 10);
        int at;
        if (*end != 0 || pid <= 0) continue;
        if (!diagnostic_process_read(pid, owner, &candidate)) continue;
        if (kept < KEEP) at = kept++;
        else {
            at = 0;
            for (i = 1; i < KEEP; ++i) if (top[i].cpu_ms < top[at].cpu_ms) at = i;
            if (top[at].cpu_ms >= candidate.cpu_ms) continue;
        }
        top[at] = candidate;
    }
    if (proc != NULL) closedir(proc);
    for (i = 1; i < kept; ++i) {
        DiagnosticProcess moving = top[i];
        int j = i - 1;
        while (j >= 0 && top[j].cpu_ms < moving.cpu_ms) { top[j + 1] = top[j]; --j; }
        top[j + 1] = moving;
    }
    used = (size_t)snprintf(body, capacity,
        "{\"uid\":%lu,\"owner\":%s,\"blit_pid\":%ld,\"processes\":[",
        (unsigned long)owner, have_owner ? "true" : "false", (long)getpid());
    for (i = 0; i < kept && used < capacity; ++i) {
        char comm[160];
        json_escape(top[i].comm, comm, sizeof(comm));
        used += (size_t)snprintf(body + used, capacity - used,
            "%s{\"pid\":%ld,\"ppid\":%ld,\"comm\":\"%s\",\"cpu_ms\":%.0f,"
            "\"threads\":%ld,\"rss_kib\":%llu}",
            i ? "," : "", top[i].pid, top[i].ppid, comm, top[i].cpu_ms,
            top[i].threads, top[i].rss_kib);
    }
    if (used < capacity) snprintf(body + used, capacity - used, "]}");
}

/* ADR 0213: a compositor counter summed over the outputs -- picture bytes
   uploaded to GPU textures (0), or frames repainted whole (1). */
static unsigned long long graphics_output_total(const BlitRuntime *runtime, int which)
{
    unsigned long long total = 0;
    int output;

    for (output = 0; output < runtime->output_count; ++output) {
        int display_index = display_index_for_output(runtime, output);
        BlitKmsDisplayInfo info;
        if (display_index >= 0 &&
            blit_kms_display_info(runtime->kms, display_index, &info) == 0)
            total += which ? info.full_repaints : info.gles_image_upload_bytes;
    }
    return total;
}

/* GET /v1/diagnostics/graphics-ledger?since=<sequence>&limit=<n>: the
   ledger's entries after `since`, oldest first, at most `limit`. `next` is
   the cursor to ask with next time; `lost` counts entries the ring
   overwrote after `since`. */
static void graphics_ledger_json(const BlitRuntime *runtime, char *body,
                                 size_t capacity, unsigned long long since,
                                 int limit)
{
    unsigned long long oldest = graphics_ledger.sequence > BLIT_GRAPHICS_LEDGER_ENTRIES ?
        graphics_ledger.sequence - BLIT_GRAPHICS_LEDGER_ENTRIES + 1 : 1;
    unsigned long long first = since + 1 > oldest ? since + 1 : oldest;
    unsigned long long lost = first > since + 1 ? first - since - 1 : 0;
    unsigned long long sequence;
    unsigned long long next = since;
    size_t used = 0;
    int written = 0;
    int output;

    if (since > graphics_ledger.sequence)
        since = next = graphics_ledger.sequence;
    if (limit < 1 || limit > BLIT_GRAPHICS_LEDGER_ENTRIES)
        limit = BLIT_GRAPHICS_LEDGER_ENTRIES;
    used += (size_t)snprintf(body, capacity,
        "{\"capacity\":%d,\"sequence\":%llu,\"lost\":%llu,"
        "\"present_frames\":[", BLIT_GRAPHICS_LEDGER_ENTRIES,
        graphics_ledger.sequence, lost);
    for (output = 0; output < graphics_ledger.output_count; ++output)
        used += (size_t)snprintf(body + used, capacity - used,
            "%s{\"display_id\":\"display-%llu\",\"frames\":%llu}",
            output ? "," : "", graphics_ledger.display_ids[output],
            graphics_ledger.present_frames[output]);
    used += (size_t)snprintf(body + used, capacity - used, "],\"events\":[");
    for (sequence = first; sequence <= graphics_ledger.sequence && written < limit &&
         used + 640 < capacity; ++sequence, ++written) {
        const BlitGraphicsLedgerEntry *e = &graphics_ledger.entries[
            sequence % BLIT_GRAPHICS_LEDGER_ENTRIES];
        char reason[128];
        json_escape(e->reason, reason, sizeof(reason));
        used += (size_t)snprintf(body + used, capacity - used,
            "%s{\"sequence\":%llu,\"time_us\":%llu,\"kind\":\"%s\","
            "\"session\":\"%s%llu\",\"display_id\":\"display-%llu\","
            "\"frame\":%llu,\"image_id\":%u,\"placement_id\":%u,"
            "\"cells\":{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d},"
            "\"pixels\":{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d},"
            "\"bytes\":%llu,\"frames\":%d,\"reason\":\"%s\"}",
            written ? "," : "", e->sequence, e->time_us,
            graphics_ledger_kinds[e->kind], e->session ? "session-" : "",
            e->session,
            e->output >= 0 && e->output < graphics_ledger.output_count ?
                graphics_ledger.display_ids[e->output] : 0ULL,
            e->frame, e->image_id, e->placement_id, e->cell_x, e->cell_y,
            e->cell_width, e->cell_height, e->x, e->y, e->width, e->height,
            e->bytes, e->frames, reason);
        next = sequence;
    }
    snprintf(body + used, capacity - used, "],\"next\":%llu}", next);
    (void)runtime;
}

static void runtime_diagnostics_json(BlitRuntime *runtime, char *body,
                                     size_t capacity)
{
    /* /v1/diagnostics whole: an entry per output and the panels' lines,
       and the dmabuf frames' formats and counts per session (ADR 0223). */
    static char snapshot[BLIT_MAX_DISPLAYS * 5120 + 16384 + 1600 + BLIT_MAX_SESSIONS * 192];
    size_t used;
    int count;
    int first;
    int index;
    uint64_t now = monotonic_us();
    double frame_rate_hz = runtime->diagnostic_frame_rate_hz;
    double surface_commit_hz = runtime->diagnostic_surface_commit_hz;
    unsigned long long frame_rate_age_ms = 0;
    unsigned long long surface_commit_age_ms = 0;
    struct rusage process_usage;
    double process_cpu_ms = 0, desktop_cpu_ms = -1, system_load = 0;
    char desktop_cpu[64] = "null";
    char own[320] = "null";
    unsigned long long glyph_hits = 0, glyph_misses = 0;
    blit_raster_cache_counts(runtime->font.raster_state, &glyph_hits, &glyph_misses);
    memset(&process_usage, 0, sizeof(process_usage));
    if (!getrusage(RUSAGE_SELF, &process_usage))
        process_cpu_ms = (process_usage.ru_utime.tv_sec + process_usage.ru_stime.tv_sec) * 1000.0 +
            (process_usage.ru_utime.tv_usec + process_usage.ru_stime.tv_usec) / 1000.0;
    for (index = 0; index < BLIT_MAX_SESSIONS; ++index) {
        BlitSession *session = &runtime->sessions[index];
        if (session->used && session->login_manager && session->login_identity_state == 2) {
            desktop_cpu_ms = diagnostic_tree_cpu_ms(session->login_desktop_pid,
                                                    session->login_desktop_start_ticks,
                                                    session->login_identity_uid);
            break;
        }
    }
    if (own_time_known())
        snprintf(own, sizeof(own),
                 "{\"waited_ms\":%.3f,\"frame_rate_max_render_ms\":%.3f,"
                 "\"frame_rate_missed_deadlines\":%llu,\"missed_deadlines\":%llu,"
                 "\"loop_gap_window_max_ms\":%.3f,\"max_loop_gap_ms\":%.3f,"
                 "\"max_evdev_scan_ms\":%.3f,\"hud_mean_update_ms\":%.3f}",
                 (double)own_time_waited_us() / 1000.0, runtime->own.render_ms,
                 runtime->own.window_missed, runtime->own.missed, runtime->own.loop_ms,
                 runtime->own.max_loop_ms, runtime->own.max_evdev_scan_ms,
                 runtime->hud_updates != 0 ? runtime->own.hud_total_ms / (double)runtime->hud_updates : 0.0);
    if (desktop_cpu_ms >= 0) snprintf(desktop_cpu, sizeof(desktop_cpu), "%.3f", desktop_cpu_ms);
    getloadavg(&system_load, 1);

    if (runtime->diagnostic_frame_rate_last_us > 0 &&
        now >= runtime->diagnostic_frame_rate_last_us)
        frame_rate_age_ms = (now - runtime->diagnostic_frame_rate_last_us) /
            1000ULL;
    if (runtime->diagnostic_frame_rate_last_us == 0 ||
        frame_rate_age_ms > 2000ULL)
        frame_rate_hz = 0.0;
    if (runtime->diagnostic_last_surface_commit_us > 0 &&
        now >= runtime->diagnostic_last_surface_commit_us)
        surface_commit_age_ms = (now -
            runtime->diagnostic_last_surface_commit_us) / 1000ULL;
    if (runtime->diagnostic_last_surface_commit_us == 0 ||
        surface_commit_age_ms > 2000ULL)
        surface_commit_hz = 0.0;

    diagnostics_json(runtime, snapshot, sizeof(snapshot));
    used = (size_t)snprintf(body, capacity,
        "{\"snapshot\":%s,\"hibr_compatibility\":{"
        "\"pinned_version\":\"%s\",\"runtime_version\":\"%s\","
        "\"pinned_abi\":%d,\"runtime_abi\":%d,"
        "\"probe\":\"%s\",\"compatible\":%s},"
        "\"performance\":{\"process_cpu_ms\":%.3f,\"desktop_cpu_ms\":%s,\"system_load_1m\":%.3f,\"uptime_ms\":%llu,"
        "\"frames\":%llu,\"last_frame_gap_ms\":%.3f,"
        "\"max_frame_gap_ms\":%.3f,\"last_render_ms\":%.3f,"
        "\"max_render_ms\":%.3f,\"missed_deadlines\":%llu,"
        "\"own\":%s,"
        "\"last_inject_us\":%llu,\"frame_rate_max_render_ms\":%.3f,"
        "\"frame_rate_missed_deadlines\":%llu,"
        "\"frame_rate_window_sequence\":%llu,"
        "\"last_terminal_ms\":%.3f,\"max_terminal_ms\":%.3f,"
        "\"terminal_bytes\":%llu,\"frame_rate_hz\":%.3f,"
        "\"input_events\":%llu,\"pointer_position_changes\":%llu,"
        "\"last_input_dispatch_ms\":%.3f,"
        "\"max_input_dispatch_ms\":%.3f,"
        "\"evdev_mouse_events\":%llu,"
        "\"evdev_mouse_syncs\":%llu,"
        "\"evdev_mouse_motion_events\":%llu,"
        "\"evdev_mouse_wheel_events\":%llu,"
        "\"evdev_mouse_button_events\":%llu,"
        "\"evdev_mouse_button_repeats_ignored\":%llu,"
        "\"evdev_mouse_button_state_coalesced\":%llu,"
        "\"last_evdev_mouse_event_age_ms\":%llu,"
        "\"last_evdev_mouse_path\":\"%s\","
        "\"last_evdev_mouse_device_id\":\"%s\","
        "\"last_evdev_mouse_device_present\":%s,"
        "\"evdev_keyboard_events\":%llu,"
        "\"evdev_keyboard_key_presses\":%llu,"
        "\"evdev_keyboard_keys_delivered\":%llu,"
        "\"evdev_keyboard_keys_undelivered\":%llu,"
        "\"pointer_session_scans\":%llu,"
        "\"input_keys_dropped\":%llu,"
        "\"input_reports_dropped\":%llu,"
        "\"damage_frames\":%llu,\"damage_frames_spread\":%llu,"
        "\"damage_cells_covered\":%llu,\"damage_cells_changed\":%llu,"
        "\"pointer_lock_reports\":%llu,\"pointer_lock_releases\":%llu,"
        "\"pointer_lock_engages\":%llu,\"pointer_lock_released\":{\"program\":%llu,"
        "\"desktop_view\":%llu,\"focus\":%llu,\"stall\":%llu,\"reset\":%llu,"
        "\"exit\":%llu},"
        "\"evdev_service_budget_yields\":%llu,"
        "\"last_evdev_keyboard_event_age_ms\":%llu,"
        "\"last_evdev_keyboard_path\":\"%s\","
        "\"last_evdev_keyboard_device_id\":\"%s\","
        "\"last_evdev_keyboard_device_present\":%s,"
        "\"stream_queue_bytes\":%llu,\"stream_queue_peak_bytes\":%llu,"
        "\"stream_dropped_events\":%llu,"
        "\"stream_backpressure_disconnects\":%llu,"
        "\"graphics_payloads\":%llu,\"graphics_payloads_kitty\":%llu,"
        "\"graphics_payloads_sixel\":%llu,"
        "\"graphics_payloads_rejected\":%llu,"
        "\"graphics_placements\":%llu,\"graphics_deletes\":%llu,"
        "\"graphics_images_freed\":%llu,\"graphics_upload_bytes\":%llu,"
        "\"graphics_bytes_landed\":%llu,\"graphics_full_repaints\":%llu,"
        "\"graphics_blink_frames\":%llu,\"graphics_blink_events\":%llu,"
        "\"rectangle_copies\":%llu,\"rectangle_copy_cells\":%llu,"
        "\"graphics_barrier_holds\":%llu,\"graphics_barrier_timeouts\":%llu,"
        "\"graphics_synchronized_live_draws\":%llu,"
        "\"graphics_ledger_sequence\":%llu,"
        "\"pixel_frames_accepted\":%llu,\"pixel_frame_errors\":%llu,"
        "\"pixel_frames_pending\":%llu,"
        "\"glyph_cache_hits\":%llu,\"glyph_cache_misses\":%llu,"
        "\"frame_rate_frames\":%llu,\"frame_rate_window_ms\":%llu,"
        "\"frame_rate_age_ms\":%llu,\"loop_iterations\":%llu,"
        "\"terminal_reads\":%llu,\"surface_commits\":%llu,"
        "\"surface_commit_hz\":%.3f,"
        "\"surface_commit_frames\":%llu,"
        "\"surface_commit_window_ms\":%llu,"
        "\"surface_commit_window_sequence\":%llu,"
        "\"surface_commit_age_ms\":%llu,"
        "\"last_surface_commit_gap_ms\":%.3f,"
        "\"max_surface_commit_gap_ms\":%.3f,"
        "\"frame_commits\":%llu,\"present_calls\":%llu,"
        "\"last_loop_gap_ms\":%.3f,\"max_loop_gap_ms\":%.3f,"
        "\"loop_gap_window_ms\":%llu,"
        "\"loop_gap_window_sequence\":%llu,"
        "\"loop_gap_window_max_ms\":%.3f,"
        "\"last_kms_present_ms\":%.3f,\"max_kms_present_ms\":%.3f,"
        "\"last_select_ms\":%.3f,\"max_select_ms\":%.3f,"
        "\"last_evdev_scan_ms\":%.3f,\"max_evdev_scan_ms\":%.3f,"
        "\"evdev_open_requests\":%llu,"
        "\"evdev_open_requests_dropped\":%llu,"
        "\"evdev_open_queue_depth\":%d,"
        "\"evdev_opener_thread\":%s,"
        "\"evdev_scan_opens\":%llu},"
        "\"logs\":[",
        snapshot,
        BLIT_HIBR_VERSION,
        runtime->hibr_runtime_probe_ok ? runtime->hibr_runtime_version : "",
        BLIT_HIBR_ABI,
        runtime->hibr_runtime_probe_ok ? runtime->hibr_runtime_abi : 0,
        runtime->hibr_runtime_probe_ok ? "available" : "unavailable",
        runtime->hibr_runtime_probe_ok ?
            (runtime->hibr_runtime_abi == BLIT_HIBR_ABI ?
                "true" : "false") : "null",
        process_cpu_ms, desktop_cpu, system_load,
        runtime->started_us > 0 && now >= runtime->started_us ?
            (unsigned long long)((now - runtime->started_us) / 1000ULL) : 0,
        runtime->diagnostic_frames, runtime->diagnostic_last_frame_gap_ms,
        runtime->diagnostic_max_frame_gap_ms,
        runtime->diagnostic_last_render_ms,
        runtime->diagnostic_max_render_ms,
        diagnostic_missed_deadlines(runtime),
        own,
        (unsigned long long)runtime->diagnostic_last_inject_us,
        runtime->diagnostic_frame_rate_max_render_ms,
        runtime->diagnostic_frame_rate_missed_deadlines,
        runtime->diagnostic_frame_rate_window_sequence,
        runtime->diagnostic_last_terminal_ms,
        runtime->diagnostic_max_terminal_ms,
        runtime->diagnostic_terminal_bytes,
        frame_rate_hz,
        runtime->diagnostic_input_events,
        runtime->diagnostic_pointer_position_changes,
        runtime->diagnostic_last_input_dispatch_ms,
        runtime->diagnostic_max_input_dispatch_ms,
        runtime->diagnostic_evdev_mouse_events,
        runtime->diagnostic_evdev_mouse_syncs,
        runtime->diagnostic_evdev_mouse_motion_events,
        runtime->diagnostic_evdev_mouse_wheel_events,
        runtime->diagnostic_evdev_mouse_button_events,
        runtime->diagnostic_evdev_mouse_button_repeats_ignored,
        runtime->diagnostic_evdev_mouse_button_state_coalesced,
        runtime->diagnostic_last_evdev_mouse_event_us > 0 &&
                now >= runtime->diagnostic_last_evdev_mouse_event_us ?
            (unsigned long long)((now -
                runtime->diagnostic_last_evdev_mouse_event_us) / 1000ULL) : 0,
        runtime->diagnostic_last_evdev_mouse_path,
        runtime->diagnostic_last_evdev_mouse_device_id,
        runtime->diagnostic_last_evdev_mouse_device_present ? "true" : "false",
        runtime->diagnostic_evdev_keyboard_events,
        runtime->diagnostic_evdev_keyboard_key_presses,
        runtime->diagnostic_evdev_keyboard_keys_delivered,
        runtime->diagnostic_evdev_keyboard_keys_undelivered,
        runtime->diagnostic_pointer_session_scans,
        runtime->diagnostic_input_keys_dropped,
        runtime->diagnostic_input_reports_dropped,
        runtime->diagnostic_damage_frames,
        runtime->diagnostic_damage_frames_spread,
        runtime->diagnostic_damage_cells_covered,
        runtime->diagnostic_damage_cells_changed,
        runtime->diagnostic_pointer_lock_reports,
        runtime->diagnostic_pointer_lock_releases,
        runtime->diagnostic_pointer_lock_engages,
        runtime->diagnostic_pointer_lock_released_program,
        runtime->diagnostic_pointer_lock_released_desktop_view,
        runtime->diagnostic_pointer_lock_released_focus,
        runtime->diagnostic_pointer_lock_released_stall,
        runtime->diagnostic_pointer_lock_released_reset,
        runtime->diagnostic_pointer_lock_released_exit,
        runtime->diagnostic_evdev_service_budget_yields,
        runtime->diagnostic_last_evdev_keyboard_event_us > 0 &&
                now >= runtime->diagnostic_last_evdev_keyboard_event_us ?
            (unsigned long long)((now -
                runtime->diagnostic_last_evdev_keyboard_event_us) / 1000ULL) : 0ULL,
        runtime->diagnostic_last_evdev_keyboard_path,
        runtime->diagnostic_last_evdev_keyboard_device_id,
        runtime->diagnostic_last_evdev_keyboard_device_present ? "true" : "false",
        diagnostic_stream_queue_bytes(runtime),
        runtime->diagnostic_stream_queue_peak_bytes,
        runtime->diagnostic_stream_dropped_events,
        runtime->diagnostic_stream_backpressure_disconnects,
        runtime->graphics_payloads,
        runtime->graphics_payloads_kitty,
        runtime->graphics_payloads_sixel,
        runtime->graphics_payloads_rejected,
        graphics_ledger.placements, graphics_ledger.deletes,
        graphics_ledger.images_freed, graphics_output_total(runtime, 0),
        graphics_ledger.upload_bytes_landed, graphics_output_total(runtime, 1),
        graphics_ledger.blink_frames, graphics_ledger.blink_events,
        rectangle_copy_stats.copies, rectangle_copy_stats.cells,
        graphics_ledger.barrier_holds, graphics_ledger.barrier_timeouts,
        graphics_ledger.synchronized_live_draws, graphics_ledger.sequence,
        runtime->pixel_frames_accepted,
        runtime->pixel_frame_errors,
        diagnostic_pixel_frames_pending(runtime),
        glyph_hits, glyph_misses,
        runtime->diagnostic_frame_rate_last_frames,
        runtime->diagnostic_frame_rate_window_ms, frame_rate_age_ms,
        runtime->diagnostic_loop_iterations,
        runtime->diagnostic_terminal_reads,
        runtime->diagnostic_surface_commits,
        surface_commit_hz,
        runtime->diagnostic_surface_rate_last_commits,
        runtime->diagnostic_surface_commit_window_ms,
        runtime->diagnostic_surface_commit_window_sequence,
        surface_commit_age_ms,
        runtime->diagnostic_last_surface_commit_gap_ms,
        runtime->diagnostic_max_surface_commit_gap_ms,
        runtime->diagnostic_frame_commits,
        runtime->diagnostic_present_calls,
        runtime->diagnostic_last_loop_gap_ms,
        runtime->diagnostic_max_loop_gap_ms,
        runtime->diagnostic_loop_window_ms,
        runtime->diagnostic_loop_window_sequence,
        runtime->diagnostic_loop_window_max_gap_ms,
        runtime->diagnostic_last_kms_present_ms,
        runtime->diagnostic_max_kms_present_ms,
        runtime->diagnostic_last_select_ms,
        runtime->diagnostic_max_select_ms,
        runtime->diagnostic_last_evdev_scan_ms,
        runtime->diagnostic_max_evdev_scan_ms,
        runtime->diagnostic_open_requests,
        runtime->diagnostic_open_requests_dropped,
        runtime->opener_pending_count,
        runtime->opener_running ? "true" : "false",
        runtime->diagnostic_evdev_scan_opens);
    count = runtime->diagnostic_log_count;
    first = 1;
    index = (runtime->diagnostic_log_next - count + BLIT_MAX_RUNTIME_LOGS) %
        BLIT_MAX_RUNTIME_LOGS;
    while (count-- > 0 && used + 4 < capacity) {
        used += (size_t)snprintf(body + used, capacity - used, "%s%s",
                                 first ? "" : ",",
                                 runtime->diagnostic_logs[index]);
        first = 0;
        index = (index + 1) % BLIT_MAX_RUNTIME_LOGS;
    }
    snprintf(body + used, capacity - used, "]}");
}

static void server_json(const BlitRuntime *runtime, char *body, size_t capacity)
{
    char escaped_error[256];
    const char *backend = runtime->kms != NULL ? "drm-kms" : "unavailable";
    json_escape(runtime->presentation_error, escaped_error, sizeof(escaped_error));
    snprintf(body, capacity,
             "{\"id\":\"blit\",\"name\":\"blit\","
             "\"server_version\":\"%s\",\"api_version\":\"0.1\",\"revision\":1,"
             "\"capabilities\":[\"http-control\",\"websocket-stream\","
             "\"terminal-sessions\",\"topology\","
             "\"native-presentation\",\"graphics-inventory\","
             "\"audio-inventory\",\"audio-device-configuration\","
             "\"audio-card-mixers\","
             "\"display-devices\",\"input-devices\","
             "\"input-device-configuration\",\"input-routes\","
             "\"settings-persistence\","
             "\"login-manager\",\"network-terminal-input\",\"diagnostics\","
             "\"runtime-diagnostics\",\"observation-snapshot\","
             "\"lifecycle-control\","
             "\"effects\",\"overlays\",\"font-selection\","
             "\"sgr-framed\",\"sgr-framed-bar\",\"sgr-shadow\",\"sgr-icon-pen\"],\"display_count\":%d,"
             "\"display_backend\":{\"name\":\"%s\",\"ready\":%s,"
             "\"error\":\"%s\"},\"resources\":{"
             "\"graphics\":\"/v1/graphics\",\"displays\":\"/v1/displays\","
             "\"audio\":\"/v1/audio\","
             "\"audio_cards\":\"/v1/audio/cards\","
             "\"input_devices\":\"/v1/input/devices\","
             "\"input_keymap\":\"/v1/input/keymap\","
             "\"input_keyboards\":\"/v1/input/keyboards\","
             "\"input_routes\":\"/v1/input/routes\",\"topology\":\"/v1/topology\","
             "\"fonts\":\"/v1/fonts\",\"login\":\"/v1/login\","
             "\"auxiliary_displays\":\"/v1/auxiliary-displays\","
             "\"settings\":\"/v1/settings\","
             "\"diagnostics\":\"/v1/diagnostics\","
             "\"runtime_diagnostics\":\"/v1/diagnostics/runtime\","
             "\"observation\":\"/v1/diagnostics/observation\","
             "\"effects\":\"/v1/effects\","
             "\"overlays\":\"/v1/overlays\"},"
             /* ADR 0065: the posture the server actually came up with, so an
                operator and a control panel can read it rather than infer it
                from a startup line nobody sees. */
             "\"listener\":{\"bind\":\"%s\",\"port\":%d,"
             "\"authentication\":\"%s\","
             "\"command_allowlist\":%s}}",
             blit_version, runtime->display_count, backend,
             runtime->kms != NULL && runtime->display_count > 0 ?
                 "true" : "false", escaped_error,
             runtime->listener_bind, runtime->listener_port,
             runtime->auth_token[0] != '\0' ? "required" : "none",
             runtime->command_allowlist[0] != '\0' ? "true" : "false");
}

static void version_json(char *body, size_t capacity)
{
    snprintf(body, capacity,
             "{\"server_version\":\"%s\",\"api_version\":\"0.1\"}",
             blit_version);
}

static const char *display_presentation_state(const BlitRuntime *runtime,
                                              int display_index)
{
    BlitKmsDisplayInfo info;
    if (blit_kms_display_info(runtime->kms, display_index, &info) == 0) {
        if (info.presentation_state == BLIT_KMS_PRESENTATION_FAILED)
            return "failed";
        if (info.presentation_state == BLIT_KMS_PRESENTATION_RECOVERING)
            return "recovering";
    }
    return "presenting";
}

static int runtime_has_failed_display(const BlitRuntime *runtime)
{
    int i;
    for (i = 0; i < runtime->display_count; ++i)
        if (strcmp(display_presentation_state(runtime, i), "failed") == 0)
            return 1;
    return 0;
}

static void render_scheduler_json(const BlitRuntime *runtime, char *body,
                                  size_t capacity)
{
    size_t used = 0;
    int i;

    used += (size_t)snprintf(body + used, capacity - used, "[");
    for (i = 0; i < runtime->output_count && used < capacity; ++i) {
        int display_index = display_index_for_output(runtime, i);
        BlitKmsDisplayInfo kms_info;
        int have_kms_info = display_index >= 0 &&
            blit_kms_display_info(runtime->kms, display_index, &kms_info) == 0;
        used += (size_t)snprintf(
            body + used, capacity - used,
            "%s{\"display_id\":\"display-%llu\",\"refresh_hz\":%.3f,"
            "\"refresh_source\":\"%s\",\"effective_interval_ms\":%d,"
            "\"target_interval_us\":%llu,\"target_interval_ms\":%.3f,"
            "\"missed_deadlines\":%lu,\"last_present_ms\":%.3f,"
            "\"max_present_ms\":%.3f,\"present_calls\":%llu,"
            "\"kms_scanout\":{\"available\":%s,"
            "\"flip_completions\":%llu,\"vblank_sequence\":%u,"
            "\"last_vblank_timestamp_us\":%llu,"
            "\"vblank_span_count\":%llu,\"vblank_span_us\":%llu,"
            "\"observed_refresh_hz\":%.6f,"
            "\"pointer_change_requests\":%llu,"
            "\"pointer_frame_deferred\":%llu,"
            "\"pointer_frame_submissions\":%llu},"
            "\"kms_phases\":{\"draw_ms\":%.3f,\"copy_ms\":%.3f,"
            "\"submit_ms\":%.3f,\"drawn_cells\":%llu},"
            "\"render_width\":%d,\"render_height\":%d,"
            "\"viewport_width\":%d,\"viewport_height\":%d,"
            "\"scale_x\":%.3f,\"scale_y\":%.3f,",
            i == 0 ? "" : ",", runtime->outputs[i].display_id,
            output_refresh_hz(runtime, i),
            runtime->test_refresh_override ? "test-override" : "display-mode",
            output_render_period_ms(runtime, i),
            (unsigned long long)output_render_period_us(runtime, i),
            (double)output_render_period_us(runtime, i) / 1000.0,
            runtime->render_missed_deadlines[i],
            have_kms_info ? kms_info.last_present_ms :
                runtime->diagnostic_last_kms_present_ms,
            have_kms_info ? kms_info.max_present_ms :
                runtime->diagnostic_max_kms_present_ms,
            have_kms_info ? kms_info.present_calls : 0ULL,
            have_kms_info ? "true" : "false",
            have_kms_info ? kms_info.flip_completions : 0ULL,
            have_kms_info ? kms_info.vblank_sequence : 0U,
            have_kms_info ? kms_info.vblank_timestamp_us : 0ULL,
            have_kms_info ? kms_info.vblank_span_count : 0ULL,
            have_kms_info ? kms_info.vblank_span_us : 0ULL,
            have_kms_info ? kms_info.observed_refresh_hz : 0.0,
            have_kms_info ? kms_info.pointer_change_requests : 0ULL,
            have_kms_info ? kms_info.pointer_frame_deferred : 0ULL,
            have_kms_info ? kms_info.pointer_frame_submissions : 0ULL,
            have_kms_info ? kms_info.draw_ms : 0.0,
            have_kms_info ? kms_info.copy_ms : 0.0,
            have_kms_info ? kms_info.submit_ms : 0.0,
            have_kms_info ? kms_info.drawn_cells : 0ULL,
            /* ADR 0204: rendered at the mode, laid out at the logical size,
               the one enlarged to the other by the zoom. These were the
               rotation-era viewport, always the render size at scale 1. */
            runtime->displays[display_index].physical_width,
            runtime->displays[display_index].physical_height,
            runtime->displays[display_index].bounds.w,
            runtime->displays[display_index].bounds.h,
            (runtime->displays[display_index].zoom > 100 ?
                runtime->displays[display_index].zoom : 100) / 100.0,
            (runtime->displays[display_index].zoom > 100 ?
                runtime->displays[display_index].zoom : 100) / 100.0);
        /* ADR 0181: which compositor made this output's frames. */
        if (used < capacity) {
            char reason[384];
            char renderer[256];
            char phase_on_time[224], phase_late[224], recent[640];
            size_t on_used = 0, late_used = 0;
            int bucket;
            phase_on_time[0] = phase_late[0] = '\0';
            for (bucket = 0; bucket < BLIT_KMS_FLIP_PHASE_BUCKETS; ++bucket) {
                on_used += (size_t)snprintf(phase_on_time + on_used, sizeof(phase_on_time) - on_used,
                                            "%s%u", bucket ? "," : "",
                                            have_kms_info ? kms_info.flip_phase_on_time[bucket] : 0U);
                late_used += (size_t)snprintf(phase_late + late_used, sizeof(phase_late) - late_used,
                                              "%s%u", bucket ? "," : "",
                                              have_kms_info ? kms_info.flip_phase_late[bucket] : 0U);
            }
            recent_json(runtime, i, recent, sizeof(recent));
            json_escape(have_kms_info ? kms_info.compositor_reason : "", reason,
                        sizeof(reason));
            json_escape(have_kms_info ? kms_info.compositor_renderer : "", renderer,
                        sizeof(renderer));
            used += (size_t)snprintf(
                body + used, capacity - used,
                "\"compositor\":{\"active\":\"%s\",\"requested\":\"%s\","
                "\"reason\":\"%s\",\"renderer\":\"%s\",\"gles_frames\":%llu,"
                "\"gles_uploaded_rows\":%llu,\"gpu_composed_frames\":%llu,"
                "\"cpu_composed_frames\":%llu,\"cpu_reason\":\"%s\","
                "\"gpu_timed\":%s,\"gpu_last_ms\":%.3f,\"gpu_max_ms\":%.3f,"
                "\"gpu_total_us\":%llu,\"gpu_frames\":%llu,"
                "\"frame_quads\":%llu,\"frame_draw_calls\":%llu,"
                "\"upload_ms\":%.3f,\"image_partial_uploads\":%llu},"
                "\"effects\":{\"cpu_last_ms\":%.3f,\"cpu_max_ms\":%.3f,"
                "\"gpu_quads\":%llu,\"present_panes\":%llu,\"glow_rebuilds\":%llu,"
                "\"presentation_unavailable\":\"%s\",\"animation_hz\":%d,"
                "\"animation_frames\":%llu,\"animation_phase\":%.4f,"
                "\"burn_in_panes\":%llu,\"burn_in_faded\":%d},"
                "\"flip\":{\"last_ms\":%.3f,\"max_ms\":%.3f,"
                "\"total_us\":%llu,\"count\":%llu,"
                "\"timing\":\"%s\",\"lead_us\":%llu,"
                "\"on_time\":%llu,\"late\":%llu,\"slot_misses\":%llu,"
                "\"submit_phase_ms\":{\"on_time\":[%s],\"late\":[%s]}},"
                "\"hud_frames\":%llu,\"picture_frames\":%llu,\"pointer_frames\":%llu,"
                "\"text_frames\":%llu,"
                "\"recent\":%s}",
                have_kms_info ? kms_info.compositor : "unavailable",
                have_kms_info && kms_info.compositor_requested[0] ?
                    kms_info.compositor_requested : (have_kms_info ? "cpu" : "unavailable"),
                reason, renderer, have_kms_info ? kms_info.gles_frames : 0ULL,
                have_kms_info ? kms_info.gles_uploaded_rows : 0ULL,
                have_kms_info ? kms_info.gles_composed_frames : 0ULL,
                have_kms_info ? kms_info.gles_cpu_frames : 0ULL,
                have_kms_info ? kms_info.gles_cpu_reason : "",
                have_kms_info && kms_info.gpu_timed ? "true" : "false",
                have_kms_info ? kms_info.gpu_last_ms : 0.0,
                have_kms_info ? kms_info.gpu_max_ms : 0.0,
                have_kms_info ? kms_info.gpu_total_us : 0ULL,
                have_kms_info ? kms_info.gpu_frames : 0ULL,
                have_kms_info ? kms_info.gles_frame_quads : 0ULL,
                have_kms_info ? kms_info.gles_frame_draws : 0ULL,
                have_kms_info ? kms_info.gles_upload_ms : 0.0,
                have_kms_info ? kms_info.gles_image_partial_uploads : 0ULL,
                have_kms_info ? kms_info.effects_last_ms : 0.0,
                have_kms_info ? kms_info.effects_max_ms : 0.0,
                have_kms_info ? kms_info.effects_quads : 0ULL,
                have_kms_info ? kms_info.effects_present_quads : 0ULL,
                have_kms_info ? kms_info.effects_glow_rebuilds : 0ULL,
                have_kms_info ? kms_info.presentation_unavailable : "cpu compositor",
                output_animated(runtime, i) ? output_animation_hz(runtime, i, NULL) : 0,
                have_kms_info ? kms_info.effects_animation_frames : 0ULL,
                have_kms_info ? kms_info.effects_animation_phase : 0.0,
                have_kms_info ? kms_info.effects_burn_in_panes : 0ULL,
                have_kms_info ? kms_info.effects_burn_in_faded : 255,
                have_kms_info ? kms_info.last_flip_ms : 0.0,
                have_kms_info ? kms_info.max_flip_ms : 0.0,
                have_kms_info ? kms_info.flip_wait_total_us : 0ULL,
                have_kms_info ? kms_info.flip_waits : 0ULL,
                runtime->kms_frame_timing_immediate ? "immediate" : "late",
                (unsigned long long)(i < BLIT_MAX_DISPLAYS && !runtime->kms_frame_timing_immediate ?
                                     runtime->kms_lead_us[i] : 0),
                have_kms_info ? kms_info.flips_on_time : 0ULL,
                have_kms_info ? kms_info.flips_late : 0ULL,
                (unsigned long long)(i < BLIT_MAX_DISPLAYS ? runtime->kms_slot_misses[i] : 0),
                phase_on_time, phase_late,
                have_kms_info ? kms_info.hud_frames : 0ULL,
                have_kms_info ? kms_info.picture_frames : 0ULL,
                have_kms_info ? kms_info.pointer_frames : 0ULL,
                have_kms_info ? kms_info.text_frames : 0ULL, recent);
        }
    }
    if (used < capacity)
        snprintf(body + used, capacity - used, "]");
}

static void diagnostics_json(const BlitRuntime *runtime, char *body,
                             size_t capacity)
{
    uint64_t now = monotonic_us();
    char errors[192];
    char escaped_error[256];
    /* One entry per output, each about 1.5 KB with its compositor, effects
       and flip details: sized for every output Blit can have, so a third
       display never truncates the array mid-entry. */
    static char scheduler[BLIT_MAX_DISPLAYS * 3072 + 64];
    /* ADR 0203: a panel's lines with its place, per output. */
    static char hud[BLIT_MAX_DISPLAYS * 2048 + 512];
    char update[512];
    char hotplug[512];
    char hotplug_error[256];
    static char dmabuf[1600 + BLIT_MAX_SESSIONS * 192];
    BlitKmsHotplugInfo hotplug_info;
    const char *backend = runtime->kms != NULL ? "drm-kms" : "unavailable";
    int sessions = 0;
    int streams = 0;
    int routes = 0;
    int input_devices = 0;
    int surfaces = 0;
    int idle_outputs = 0;
    char warnings[224];
    const char *presentation_sync;
    int i;
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        if (runtime->sessions[i].used) ++sessions;
        if (runtime->surfaces[i] != NULL && runtime->surfaces[i]->used)
            ++surfaces;
    }
    for (i = 0; i < BLIT_MAX_STREAMS; ++i)
        if (runtime->streams[i].used) ++streams;
    for (i = 0; i < 16; ++i)
        if (runtime->input_routes[i].used) ++routes;
    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i)
        if (runtime->input_devices[i].used) ++input_devices;
    render_scheduler_json(runtime, scheduler, sizeof(scheduler));
    hud_json(runtime, hud, sizeof(hud));
    update_json(runtime, update, sizeof(update));
    blit_kms_hotplug_info(runtime->kms, &hotplug_info);
    json_escape(hotplug_info.error, hotplug_error, sizeof(hotplug_error));
    snprintf(hotplug, sizeof(hotplug),
        "{\"supported\":%s,\"observer\":\"%s\",\"inventory_revision\":%llu,"
        "\"scans\":%llu,\"last_scan_ms\":%.3f,\"error\":\"%s\"}",
        hotplug_info.observer ? "true" : "false",
        !hotplug_info.observer ? "unavailable" : hotplug_info.uevents ? "uevent+periodic" : "periodic",
        hotplug_info.inventory_revision, hotplug_info.scans, hotplug_info.last_scan_ms, hotplug_error);
    json_escape(runtime->presentation_error, escaped_error, sizeof(escaped_error));
    presentation_sync = runtime->kms_async_pageflip ?
        "drm-page-flip-async" : "drm-page-flip";
    /* An output with nothing on it (issue #55).
 *
 * A Blit restart leaves the host with no desktop: the session is gone and
 * nothing relaunches it, while health stayed green and said nothing. Blit
 * cannot know on its own whether a given output is *supposed* to be showing
 * something -- an idle development server is not broken -- so the count is
 * always reported as a warning, and becomes an error only for a deployment
 * that has said it expects a desktop. Monitoring a display server that
 * presents nothing is the whole point of the field. */
    {
        int output_index;
        for (output_index = 0; output_index < runtime->output_count;
             ++output_index) {
            int occupied = 0;
            int session_index;
            char display_id[128];
            snprintf(display_id, sizeof(display_id), "display-%llu",
                     runtime->outputs[output_index].display_id);
            for (session_index = 0; session_index < BLIT_MAX_SESSIONS;
                 ++session_index) {
                const BlitSession *session = &runtime->sessions[session_index];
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
                ++idle_outputs;
        }
    }

    /* A desktop that registered an owner and never painted is a fault a
       status check has to be able to see; "ready" describes the display
       backend and stays separate (issue #32). */
    /* The warning list, built rather than chosen, because more than one of
       these can hold at once -- and an unauthenticated network listener is
       exactly the kind of thing that must not be hidden by a display fault
       happening to be reported first. */
    {
        int first_warning = 1;
        size_t warning_used = 0;
        warnings[0] = '\0';
        warning_used += (size_t)snprintf(warnings + warning_used,
                                         sizeof(warnings) - warning_used, "[");
        if (runtime->unauthenticated_network) {
            warning_used += (size_t)snprintf(warnings + warning_used,
                sizeof(warnings) - warning_used,
                "\"unauthenticated_network_listener\"");
            first_warning = 0;
        }
        if (runtime_has_failed_display(runtime)) {
            warning_used += (size_t)snprintf(warnings + warning_used,
                sizeof(warnings) - warning_used,
                "%s\"display_presentation_failed\"", first_warning ? "" : ",");
            first_warning = 0;
        }
        /* Below what this machine has had, not merely at zero. The zero test
           is what let the live host report `warnings: []` on 2026-10-11 while
           a USB hub had taken the keyboard and the mouse: a microphone's
           remote-control interface was still open and still counted as one of
           each. `state.input_devices` carries the numbers so the warning can
           be acted on rather than just noticed. */
        if (runtime->evdev_keyboard_count < runtime->evdev_keyboard_peak ||
            runtime->evdev_mouse_count < runtime->evdev_mouse_peak ||
            runtime->evdev_gamepad_count < runtime->evdev_gamepad_peak ||
            runtime->evdev_keyboard_count == 0 ||
            runtime->evdev_mouse_count == 0) {
            warning_used += (size_t)snprintf(warnings + warning_used,
                sizeof(warnings) - warning_used,
                "%s\"input_device_missing\"", first_warning ? "" : ",");
            first_warning = 0;
        }
        if (idle_outputs > 0) {
            warning_used += (size_t)snprintf(warnings + warning_used,
                sizeof(warnings) - warning_used,
                "%s\"output_without_session\"", first_warning ? "" : ",");
            first_warning = 0;
        }
        /* ADR 0067. A settings document that could not be read never stops a
           boot -- it is renamed aside and the defaults apply -- so the only
           way anyone learns is here. A startup line nobody reads is not an
           answer to "why did my keyboard layout go". */
        if (runtime->settings_unreadable)
            warning_used += (size_t)snprintf(warnings + warning_used,
                sizeof(warnings) - warning_used,
                "%s\"settings_document_unreadable\"",
                first_warning ? "" : ",");
        snprintf(warnings + warning_used, sizeof(warnings) - warning_used, "]");
    }
    {
        int unpainted = 0;
        int index;
        for (index = 0; index < BLIT_MAX_SESSIONS; ++index)
            if (runtime->sessions[index].used &&
                !runtime->sessions[index].hibr_desktop_join &&
                runtime->sessions[index].hibr_unpainted_reported &&
                runtime->sessions[index].hibr_owner_writes == 0)
                unpainted = 1;
        /* An idle output is an error only when the deployment said it
           expects a desktop, and only after it has had time to start one. */
        int idle_fault = idle_outputs > 0 && runtime->expect_desktop &&
            runtime->outputs_idle_since_us != 0 &&
            now >= runtime->outputs_idle_since_us + BLIT_OUTPUT_IDLE_US;
        int first_error = 1;
        size_t error_used = 0;
        errors[0] = '\0';
        error_used += (size_t)snprintf(errors + error_used,
                                       sizeof(errors) - error_used, "[");
        if (runtime->presentation_error[0]) {
            error_used += (size_t)snprintf(errors + error_used,
                sizeof(errors) - error_used, "\"backend_error\"");
            first_error = 0;
        }
        if (unpainted) {
            error_used += (size_t)snprintf(errors + error_used,
                sizeof(errors) - error_used, "%s\"hibr_desktop_unpainted\"",
                first_error ? "" : ",");
            first_error = 0;
        }
        if (idle_fault)
            error_used += (size_t)snprintf(errors + error_used,
                sizeof(errors) - error_used, "%s\"output_without_session\"",
                first_error ? "" : ",");
        snprintf(errors + error_used, sizeof(errors) - error_used, "]");
    }
    /* ADR 0223: whether dmabuf frames are offered, what can be imported,
       and what became of those sent, in all and per session. */
    {
        int fences = 0, index, first = 1;
        const char *unavailable = "";
        const char *formats = blit_kms_dmabuf_formats(runtime->kms, &fences, &unavailable);
        size_t at = (size_t)snprintf(dmabuf, sizeof(dmabuf),
            "{\"advertised\":%s,\"unavailable\":\"%s\",\"fences\":%s,\"formats\":\"%s\","
            "\"accepted\":%llu,\"refused\":%llu,\"released\":%llu,\"fences_waited\":%llu,"
            "\"sessions\":[",
            formats != NULL ? "true" : "false", formats != NULL ? "" : unavailable,
            fences ? "true" : "false", formats != NULL ? formats : "",
            runtime->dmabuf_accepted, runtime->dmabuf_refused, runtime->dmabuf_released,
            blit_kms_dmabuf_fences_waited(runtime->kms));
        for (index = 0; index < BLIT_MAX_SESSIONS && at < sizeof(dmabuf); ++index) {
            const BlitSession *s = &runtime->sessions[index];
            if (!s->used || (s->dmabuf_accepted == 0 && s->dmabuf_released == 0 &&
                             s->dmabuf_refused_unavailable == 0 && s->dmabuf_refused_format == 0 &&
                             s->dmabuf_refused_import == 0 && s->dmabuf_refused_invalid == 0))
                continue;
            at += (size_t)snprintf(dmabuf + at, sizeof(dmabuf) - at,
                "%s{\"session_id\":\"%llu\",\"accepted\":%lu,\"released\":%lu,"
                "\"refused\":{\"unavailable\":%lu,\"format\":%lu,\"import\":%lu,\"invalid\":%lu}}",
                first ? "" : ",", s->id, s->dmabuf_accepted, s->dmabuf_released,
                s->dmabuf_refused_unavailable, s->dmabuf_refused_format,
                s->dmabuf_refused_import, s->dmabuf_refused_invalid);
            first = 0;
        }
        if (at < sizeof(dmabuf))
            snprintf(dmabuf + at, sizeof(dmabuf) - at, "]}");
    }
    snprintf(body, capacity,
             "{\"revision\":1,\"health\":{\"ready\":%s,"
             "\"backend\":\"%s\",\"error\":\"%s\"},"
             "\"resources\":{\"displays\":%d,\"outputs\":%d,"
             "\"sessions\":%d,\"surfaces\":%d,\"streams\":%d,"
             "\"input_routes\":%d,\"keyboards\":%d,\"keyboards_peak\":%d,"
             "\"pointers\":%d,\"pointers_peak\":%d,"
             "\"gamepads\":%d,\"gamepads_peak\":%d,"
             "\"input_devices\":%d},"
             "\"render\":{\"pending\":%s,\"interval_ms\":%d,"
             "\"effective_interval_ms\":%d,\"mode\":\"refresh-aware\","
             "\"outputs\":%s,"
             "\"font_scale\":%.4f,\"surface_inset_px\":%d,"
             "\"presentation_sync\":\"%s\","
             "\"hotplug\":%s,"
             "\"pointer\":{\"valid\":%s,\"x\":%.1f,\"y\":%.1f,"
             "\"output\":%d,\"previous_x\":%.1f,\"previous_y\":%.1f,"
             "\"previous_output\":%d,\"dirty\":%s}},"
             /* The enforced graphics bounds, published because a client
                has to size an image before it sends one and the only other
                way to learn the limit is to have an image refused. These are
                the same numbers XTSMGRAPHICS answers with; an advertised
                limit that disagrees with the enforced one is worse than no
                answer (issue #8). */
             "\"graphics\":{\"max_images\":%d,\"max_placements\":%d,"
             /* ADR 0226: memory is the limit; the counts are ceilings. */
             "\"budget\":{\"session_bytes\":%llu,\"server_bytes\":%llu,"
             "\"texture_bytes\":%llu},"
             "\"used\":{\"server_bytes\":%llu,\"texture_bytes\":%llu},"
             "\"max_width\":%d,"
             "\"max_height\":%d,\"max_bytes\":%lu,"
             "\"sixel_max_width\":%d,\"sixel_max_height\":%d,"
             "\"sixel_color_registers\":%d,"
             "\"frames\":{\"socket\":\"%s%s\",\"accepted\":%llu,\"refused\":%llu,"
             "\"last_error\":\"%s\",\"dmabuf\":%s}},"
             "\"hud\":%s,\"update\":%s,"
             "\"errors\":%s,\"warnings\":%s}",
             runtime->kms != NULL && runtime->display_count > 0 ?
                 "true" : "false", backend, escaped_error,
             runtime->display_count, runtime->output_count, sessions, surfaces,
             streams, routes, runtime->evdev_keyboard_count,
             runtime->evdev_keyboard_peak,
             runtime->evdev_mouse_count, runtime->evdev_mouse_peak,
             runtime->evdev_gamepad_count, runtime->evdev_gamepad_peak,
             input_devices,
             runtime->render_pending ? "true" : "false",
             runtime->render_interval_ms, runtime->render_effective_interval_ms,
             scheduler,
             font_scale_value(runtime),
             BLIT_SURFACE_INSET_PX,
             presentation_sync,
             hotplug,
             runtime->pointer_valid ? "true" : "false",
             runtime->pointer_x, runtime->pointer_y, runtime->pointer_output,
             runtime->previous_pointer_x, runtime->previous_pointer_y,
             runtime->previous_pointer_output,
             runtime->pointer_dirty ? "true" : "false",
             BLIT_GRAPHICS_MAX_IMAGES, BLIT_GRAPHICS_MAX_PLACEMENTS,
             graphics_session_limit(), graphics_server_limit(),
             graphics_texture_limit(), graphics_memory.budget.used,
             blit_kms_texture_bytes(runtime->kms),
             BLIT_GRAPHICS_MAX_WIDTH,
             BLIT_GRAPHICS_MAX_HEIGHT,
             (unsigned long)BLIT_GRAPHICS_MAX_BYTES,
             BLIT_SIXEL_MAX_WIDTH, BLIT_SIXEL_MAX_HEIGHT,
             BLIT_SIXEL_COLOR_REGISTERS,
             runtime->frame_fd >= 0 ? "@" : "", runtime->frame_fd >= 0 ? runtime->frame_name : "",
             runtime->frames_accepted, runtime->frames_refused,
             runtime->frames_last_error, dmabuf, hud, update,
             errors,
             warnings);
}

#endif
