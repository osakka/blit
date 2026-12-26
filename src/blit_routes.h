#ifndef BLIT_ROUTES_H
#define BLIT_ROUTES_H

/* The HTTP API's routes (#227): blit_routes[] is the one list of what this
   server answers, each path as openapi/blit-0.1.yaml writes it, and
   api_schema_gate holds the two lists equal. Part of blit_server.c. */

#define ROUTE_HANDLER(name) \
    static void name(int fd, BlitRuntime *runtime, BlitHttpClient *client, \
                     const char *request, const char *method, const char *path, \
                     const char *payload, char *body, size_t capacity)

ROUTE_HANDLER(route_auxiliary_get)
{
    auxiliary_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_auxiliary_apply)
{
    BlitAuxiliaryBinding bindings[16];
    char key[128], value[8192], document[BLIT_SETTINGS_CAPACITY];
    const char *cursor = payload;
    unsigned seen = 0;
    int count = 0, retry = 0, valid = 1;
    if (idempotency_replay(runtime, fd, request, method, path, payload)) return;
    if (!if_match_revision(fd, request, runtime->auxiliary_revision)) return;
    while (*cursor == ' ' || *cursor == '\n' || *cursor == '\t' || *cursor == '\r') ++cursor;
    if (*cursor != '{') valid = 0;
    else ++cursor;
    document[0] = '\0';
    while (valid) {
        const char *next;
        size_t length;
        while (*cursor == ' ' || *cursor == '\n' || *cursor == '\t' || *cursor == '\r') ++cursor;
        if (*cursor != '"' || (next = json_next_member(cursor, key, sizeof(key), value, sizeof(value))) == NULL) {
            valid = 0;
            break;
        }
        cursor = next;
        length = strlen(value);
        while (length && (value[length-1] == ' ' || value[length-1] == '\n' ||
               value[length-1] == '\t' || value[length-1] == '\r')) value[--length] = '\0';
        if (strcmp(key, "bindings") == 0 && !(seen & 1u)) {
            seen |= 1u;
            snprintf(document, sizeof(document), "{\"auxiliary_displays\":%s}", value);
        } else if (strcmp(key, "retry_stopped") == 0 && !(seen & 2u)) {
            seen |= 2u;
            if (strcmp(value, "true") == 0) retry = 1;
            else if (strcmp(value, "false") != 0) valid = 0;
        } else valid = 0;
        while (*cursor == ' ' || *cursor == '\n' || *cursor == '\t' || *cursor == '\r') ++cursor;
        if (*cursor == '}') {
            ++cursor;
            while (*cursor == ' ' || *cursor == '\n' || *cursor == '\t' || *cursor == '\r') ++cursor;
            if (*cursor) valid = 0;
            break;
        }
        if (*cursor != ',') { valid = 0; break; }
        ++cursor;
    }
    if (!valid || !(seen & 1u) || !settings_auxiliary_policy_parse(document, bindings, &count)) {
        send_problem(fd, 400, "Bad Request", "invalid_auxiliary_policy",
                     "Expected bindings (at most 16 unique output/pane_ordinal targets) and optional retry_stopped boolean.");
        return;
    }
    auxiliary_replace(runtime, bindings, count, 1, retry);
    auxiliary_json(runtime, body, capacity);
    send_http(fd, 202, "Accepted", "application/json", body);
    idempotency_store(runtime, request, method, path, payload, 202, "Accepted", "application/json", body);
}

ROUTE_HANDLER(route_shutdown_key)
{
    if (strcmp(method, "GET") == 0) {
        shutdown_key_json(runtime, body, capacity);
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
    {
        int enabled = runtime->shutdown_key_enabled;
        int code = runtime->shutdown_key_code;
        unsigned modifiers = 0;
        char list[256];
        const char *cursor = json_key_cursor(payload, "modifiers");
        int seen_modifiers = cursor != NULL;

        if (json_key_cursor(payload, "enabled") != NULL &&
            !json_bool(payload, "enabled", &enabled)) {
            send_problem(fd, 400, "Bad Request", "invalid_shutdown_key",
                         "enabled must be a JSON boolean.");
            return;
        }
        if (json_key_cursor(payload, "code") != NULL &&
            (!json_int(payload, "code", &code) || code < 1 || code > 767)) {
            send_problem(fd, 400, "Bad Request", "invalid_shutdown_key",
                         "code is the Linux evdev key code, 1 through 767.");
            return;
        }
        if (seen_modifiers) {
            const char *scan = cursor;
            while (*scan != '\0' && *scan != '[' && *scan != ',' &&
                   *scan != '}')
                ++scan;
            if (*scan != '[') {
                send_problem(fd, 400, "Bad Request", "invalid_shutdown_key",
                             "modifiers is an array of modifier names.");
                return;
            }
            (void)list;
            for (; *scan != '\0' && *scan != ']'; ++scan) {
                char name[24];
                size_t length = 0;
                if (*scan != '"')
                    continue;
                ++scan;
                while (*scan != '"' && *scan != '\0' &&
                       length + 1 < sizeof(name))
                    name[length++] = *scan++;
                name[length] = '\0';
                {
                    int role = input_modifier_role_from_name(name);
                    if (role != BLIT_MODIFIER_SHIFT &&
                        role != BLIT_MODIFIER_CTRL &&
                        role != BLIT_MODIFIER_ALT &&
                        role != BLIT_MODIFIER_ALTGR) {
                        char detail[200];
                        snprintf(detail, sizeof(detail),
                                 "\"%s\" is not a modifier this chord can "
                                 "match. Accepted: shift, control, alt, "
                                 "altgr. Meta is not tracked per keyboard, "
                                 "so a chord naming it could never fire.",
                                 name);
                        send_problem(fd, 400, "Bad Request",
                                     "invalid_shutdown_key", detail);
                        return;
                    }
                    modifiers |= 1u << role;
                }
                if (*scan == '\0')
                    break;
            }
        } else {
            modifiers = runtime->shutdown_key_modifiers;
        }
        runtime->shutdown_key_enabled = enabled ? 1 : 0;
        runtime->shutdown_key_code = code;
        runtime->shutdown_key_modifiers = modifiers;
        settings_mark_dirty(runtime);
        shutdown_key_json(runtime, body, capacity);
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
}

ROUTE_HANDLER(route_shutdown)
{
    blit_running = 0;
    send_http(fd, 202, "Accepted", "application/json",
              "{\"state\":\"stopping\",\"detail\":\""
              "shutdown accepted; cleanup is in progress\"}");
}

ROUTE_HANDLER(route_restart)
{
    blit_restart_requested = 1;
    blit_running = 0;
    send_http(fd, 202, "Accepted", "application/json",
              "{\"state\":\"restarting\",\"detail\":\""
              "restart accepted; cleanup is in progress\"}");
}

ROUTE_HANDLER(route_login)
{
    BlitSession *login_session = runtime->login_session_id != 0 ?
        find_session_id(runtime, runtime->login_session_id) : NULL;
    int result;

    if (strcmp(method, "GET") == 0) {
        login_manager_json(runtime, body, capacity);
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
    if (strcmp(method, "DELETE") == 0) {
        runtime->login_enabled = 0;
        runtime->login_restart_due_us = 0;
        runtime->login_start_reported = 0;
        if (login_session != NULL)
            destroy_session(runtime, login_session);
        send_http(fd, 204, "No Content", "application/json", "");
        return;
    }
    if (json_string(payload, "display_id", runtime->login_display_id,
                    sizeof(runtime->login_display_id)) &&
        !display_id_is_known(runtime, runtime->login_display_id)) {
        send_problem(fd, 404, "Not Found", "display_not_found",
                     "The requested login display does not exist.");
        return;
    }
    if (json_string(payload, "pane_id", runtime->login_pane_id,
                    sizeof(runtime->login_pane_id)) &&
        find_pane_id(runtime, runtime->login_pane_id) == NULL) {
        send_problem(fd, 404, "Not Found", "pane_not_found",
                     "The requested login pane does not exist.");
        return;
    }
    if (json_key_cursor(payload, "pane_id") != NULL)
        snprintf(runtime->login_preferred_pane_id,
                 sizeof(runtime->login_preferred_pane_id), "%s",
                 runtime->login_pane_id);
    if (geteuid() != 0) {
        send_problem(fd, 403, "Forbidden", "login_requires_root",
                     "The Hibr login manager must be supervised by the root Blit service.");
        return;
    }
    runtime->login_enabled = 1;
    runtime->login_restart_due_us = 0;
    runtime->login_start_reported = 0;
    if (login_session != NULL) {
        refresh_session_state(runtime, login_session);
        if (strcmp(login_session->state, "running") == 0) {
            /* BLIT_LOGIN_AUTOSTART may have created the manager on the
               default pane before an API client supplies its explicit
               target.  The resource target and the live session must be
               one state: relocate the existing manager before reporting
               success, otherwise its old pixels remain on screen. */
            if (runtime->login_pane_id[0] != '\0' &&
                strcmp(login_session->pane_id,
                       runtime->login_pane_id) != 0) {
                BlitPane *login_pane = find_pane_id(
                    runtime, runtime->login_pane_id);
                BlitSurface *login_surface = find_surface_id(
                    runtime, login_session->id);
                if (login_pane == NULL || login_surface == NULL ||
                    !resize_session_surface(login_session, login_surface,
                                            login_pane->width,
                                            login_pane->height)) {
                    send_problem(fd, 409, "Conflict",
                                 "login_pane_move_failed",
                                 "The running login manager could not be moved to the requested pane.");
                    return;
                }
                snprintf(login_session->pane_id,
                         sizeof(login_session->pane_id), "%s",
                         login_pane->id);
                snprintf(login_session->display_id,
                         sizeof(login_session->display_id), "%s",
                         login_pane->display_id);
                ++runtime->topology_revision;
                runtime->render_pending = 1;
            }
            login_manager_json(runtime, body, capacity);
            send_http(fd, 200, "OK", "application/json", body);
            return;
        }
        destroy_session(runtime, login_session);
    }
    result = create_login_session(runtime, &login_session);
    if (result == -1) {
        send_problem(fd, 403, "Forbidden", "login_requires_root",
                     "The Hibr login manager must be supervised by the root Blit service.");
        return;
    }
    if (result == -2) {
        send_problem(fd, 503, "Service Unavailable", "login_runtime_missing",
                     "The configured Hibr login executable or script is unavailable.");
        return;
    }
    if (result == -3) {
        send_problem(fd, 409, "Conflict", "login_display_unavailable",
                     "The login manager requires a discovered display or pane.");
        return;
    }
    if (result != 1) {
        send_problem(fd, 503, "Service Unavailable", "login_start_failed",
                     "The Hibr login manager PTY could not be created.");
        return;
    }
    login_manager_json(runtime, body, capacity);
    send_http(fd, 201, "Created", "application/json", body);
}

ROUTE_HANDLER(route_update_cancel)
{
    cancel_update_upload(runtime, fd, request);
}

ROUTE_HANDLER(route_update_reset)
{
    reset_update_state(runtime, fd, request);
}

ROUTE_HANDLER(route_arabizi_convert)
{
    arabizi_convert_response(fd, payload, body, capacity);
}

ROUTE_HANDLER(route_glyphs_rescan)
{
    /* ADR 0245 phase 2c: the system sources read again; answered when
       the run that includes this request is over. */
    if (strcmp(method, "POST") != 0)
        send_problem(fd, 405, "Method Not Allowed", "method_not_allowed",
                     "This gateway route does not support the requested method.");
    else
        glyph_rescan_request(runtime, (int)(client - runtime->http_clients), 0, NULL);
}

ROUTE_HANDLER(route_glyphs)
{
    fonts_glyphs_response(runtime, fd, method, path + 16, body, capacity);
}

ROUTE_HANDLER(route_fonts_put)
{
    char font_id[128];
    char font_path[256];
    int requested_scale_tenths;
    int requested_size_px;
    int sizing_result;
    int requested_hinting;
    int has_hinting = json_key_cursor(payload, "hinting") != NULL;
    int has_scale = json_key_cursor(payload, "scale") != NULL;
    int has_pixels = json_key_cursor(payload, "size_px") != NULL;
    int has_font_id = json_string(payload, "font_id", font_id,
                                  sizeof(font_id));
    if (!has_scale && !has_pixels && !has_font_id && !has_hinting) {
        send_problem(fd, 400, "Bad Request", "font_configuration_empty",
                     "font_id, scale, size_px or hinting is required.");
        return;
    }
    requested_scale_tenths = runtime->font_scale_tenths;
    requested_size_px = runtime->font_size_px;
    sizing_result = font_sizing_parse(payload, &requested_scale_tenths,
                                       &requested_size_px);
    if (sizing_result < 0) {
        send_problem(fd, 400, "Bad Request",
                     sizing_result == -1 ? "invalid_font_scale" :
                     sizing_result == -2 ? "invalid_font_size" : "ambiguous_font_size",
                     "Use scale (1.0..3.0 in 0.1 steps) or size_px (8..64 integer), not both or duplicate size controls.");
        return;
    }
    requested_hinting = runtime->font_hinting;
    if (font_hinting_parse(payload, &requested_hinting) < 0) {
        send_problem(fd, 400, "Bad Request", "invalid_font_hinting",
                     "hinting must be one of full, light or none.");
        return;
    }
    if (has_font_id) {
        if (!font_path_for_id(font_id, font_path, sizeof(font_path))) {
            send_problem(fd, 404, "Not Found", "invalid_font_profile",
                         "font_id is not a known Blit font profile.");
            return;
        }
        if (access(font_path, R_OK) != 0) {
            send_problem(fd, 404, "Not Found", "font_not_found",
                         "The selected font profile is not installed.");
            return;
        }
    } else {
        snprintf(font_path, sizeof(font_path), "%s", runtime->font.path);
    }
    if (!apply_font_configuration(runtime, font_path,
                                  requested_scale_tenths, requested_size_px,
                                  requested_hinting)) {
        send_problem(fd, 422, "Unprocessable Entity", "font_apply_failed",
                     "The font could not be loaded or applied to all sessions.");
        return;
    }
    runtime->font_configured = 1;
    settings_mark_dirty(runtime);
    fonts_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_screenshot)
{
    int output_index = screenshot_output_index(runtime, path);
    int cached = screenshot_cached_request(path);
    if (output_index < 0) {
        send_problem(fd, 404, "Not Found", "display_not_found",
                     "The requested display does not exist or has no renderer.");
        return;
    }
    client->screenshot_output_index = output_index + 1;
    runtime->screenshot_requested_mask |= 1U << output_index;
    /* Inspecting a display must not change it. Forcing a rebuild for the
       non-cached form made the capture show a frame the request itself
       caused -- and, worse, showed a surface holding a DEC 2026 batch the
       contents it was deliberately withholding. Both forms now answer
       from the next presented frame; `cached=1` is accepted and has no
       remaining effect. */
    (void)cached;
    runtime->render_next_us[output_index] = 0;
    runtime->render_pending = 1;
}

ROUTE_HANDLER(route_stream)
{
    char accept[64];
    char response[256];
    const char *since_value = strstr(path, "since=");
    if (!websocket_accept(request, accept, sizeof(accept))) {
        send_http(fd, 400, "Bad Request", "application/problem+json",
                  "{\"type\":\"about:blank\",\"title\":\"Bad Request\","
                  "\"status\":400,\"code\":\"websocket_key_missing\","
                  "\"detail\":\"Sec-WebSocket-Key is required.\"}");
        return;
    }
    if (!add_stream(runtime, fd)) {
        send_problem(fd, 503, "Service Unavailable", "stream_capacity",
                     "The stream connection limit has been reached.");
        return;
    }
    snprintf(response, sizeof(response),
             "HTTP/1.1 101 Switching Protocols\r\n"
             "Upgrade: websocket\r\nConnection: Upgrade\r\n"
             "X-Blit-Version: %s\r\n"
             "Sec-WebSocket-Accept: %s\r\n\r\n", blit_version, accept);
    send_all(fd, response, strlen(response));
    send_websocket_text(fd,
        "{\"type\":\"diagnostic\",\"severity\":\"info\","
        "\"code\":\"stream_connected\",\"detail\":\"blit stream ready\"}");
    if (since_value != NULL)
        replay_stream(runtime, fd, strtoull(since_value + 6, NULL, 10));
}

ROUTE_HANDLER(route_sessions_get)
{
    /* Session discovery is an inventory read, not a bounded probe over
       guessed numeric ids.  Diagnostic clients need the same live
       session set that topology and runtime diagnostics use, especially
       when the login manager has retired and recreated a PTY. */
    terminal_sessions_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_sessions_post)
{
    BlitSession *session;
    int create_result;
    char requested_command[256];
    char requested_display_id[128];
    char requested_pane_id[128];
    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;
    if (!json_string(payload, "command", requested_command,
                     sizeof(requested_command))) {
        send_problem(fd, 400, "Bad Request", "invalid_command",
                     "The command must be a non-empty executable path.");
        return;
    }
    if (!command_allowed(runtime, requested_command)) {
        send_problem(fd, 403, "Forbidden", "command_not_allowed",
                     "The requested executable is not in BLIT_COMMAND_ALLOWLIST.");
        return;
    }
    if (json_string(payload, "display_id", requested_display_id,
                    sizeof(requested_display_id)) &&
        !display_id_is_known(runtime, requested_display_id)) {
        send_problem(fd, 404, "Not Found", "display_not_found",
                     "The requested display does not exist.");
        return;
    }
    if (json_string(payload, "pane_id", requested_pane_id,
                    sizeof(requested_pane_id)) &&
        find_pane_id(runtime, requested_pane_id) == NULL) {
        send_problem(fd, 404, "Not Found", "pane_not_found",
                     "The requested Blit pane does not exist.");
        return;
    }
    create_result = create_session(runtime, payload, &session, -1);
    if (create_result == -9) {
        /* Gitea #157: a session that has ended keeps its slot (its
           output stays readable) until it is deleted, so say how many
           of the full table have ended. */
        char detail[200];
        int ended = 0, k;
        for (k = 0; k < BLIT_MAX_SESSIONS; ++k)
            if (runtime->sessions[k].used && strcmp(runtime->sessions[k].state, "running") != 0)
                ++ended;
        snprintf(detail, sizeof(detail),
                 "All %d sessions are in use, %d of them ended; DELETE /v1/terminal-sessions/{id} "
                 "for an ended one to start another.", BLIT_MAX_SESSIONS, ended);
        send_problem(fd, 503, "Service Unavailable", "session_limit", detail);
        return;
    }
    if (create_result == -8) {
        send_problem(fd, 400, "Bad Request", "invalid_session_strings",
                     "arguments must be an array of at most 32 JSON strings and environment an object of at most 32 string values with non-empty names that contain no '='.");
        return;
    }
    if (create_result == -7) {
        send_problem(fd, 400, "Bad Request", "invalid_text_layout",
                     "text_layout must be scalar or emoji at the request root.");
        return;
    }
    if (create_result == -2) {
        send_problem(fd, 409, "Conflict", "hibr_desktop_exists",
                     "The named Hibr desktop already has a primary owner; use --resume or --join.");
        return;
    }
    if (create_result == -3) {
        send_problem(fd, 409, "Conflict", "hibr_desktop_owner_missing",
                     "A Hibr --join client requires an active primary desktop owner.");
        return;
    }
    if (create_result == -4) {
        send_problem(fd, 409, "Conflict", "hibr_desktop_identity_mismatch",
                     "A join must use the authenticated desktop's local user and group.");
        return;
    }
    if (create_result == -5) {
        send_problem(fd, 409, "Conflict", "hibr_join_pane_unavailable",
                     "A login-owned join requires an unoccupied logical pane.");
        return;
    }
    if (create_result < 0) {
        send_problem(fd, 400, "Bad Request", "invalid_hibr_desktop_arguments",
                     "The Hibr desktop session name or argument list is invalid.");
        return;
    }
    if (create_result == 0) {
        send_problem(fd, 400, "Bad Request", "session_create_failed",
                     "The command, surface dimensions, or PTY could not be created.");
        return;
    }
    session_json(runtime, session, body, capacity);
    send_http(fd, 201, "Created", "application/json", body);
    idempotency_store(runtime, request, method, path, payload, 201,
                      "Created", "application/json", body);
}

ROUTE_HANDLER(route_scrollback)
{
    BlitSurface *surface = find_scrollback_surface(runtime, path);
    int view;

    if (surface == NULL) {
        send_problem(fd, 404, "Not Found", "surface_not_found",
                     "The text surface does not exist.");
        return;
    }
    if (strcmp(method, "PATCH") == 0) {
        if (!json_int(payload, "view", &view) || view < 0 ||
            view > surface->scrollback_count) {
            send_problem(fd, 400, "Bad Request", "invalid_scrollback_view",
                         "view must be between zero and the retained line count.");
            return;
        }
        terminal_scrollback_show_offset(surface, view);
        ++surface->revision;
    }
    surface_scrollback_json(surface, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_surface_summary)
{
    BlitSurface *surface = find_surface_summary(runtime, path);
    if (surface == NULL) {
        send_problem(fd, 404, "Not Found", "surface_not_found",
                     "The text surface does not exist.");
        return;
    }
    surface_summary_json(surface,
        find_session_id(runtime, surface->owner_session_id),
        body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_surface_cells)
{
    BlitSurface *surface = find_surface(runtime, path);
    BlitSession *surface_session;
    int base_revision;
    char presentation[16] = "immediate";
    int presentation_deferred;
    int presentation_commit;
    char terminal_default_foreground[32];
    char terminal_default_background[32];
    int terminal_default_foreground_present;
    int terminal_default_background_present;
    int terminal_defaults_changed = 0;

    if (surface == NULL) {
        send_problem(fd, 404, "Not Found", "surface_not_found",
                     "The text surface does not exist.");
        return;
    }
    surface_session = find_session_id(runtime, surface->owner_session_id);
    if (strcmp(method, "GET") == 0) {
        size_t snapshot_capacity = (size_t)surface->width *
            (size_t)surface->height * 512U + 4096U;
        char *snapshot = (char *)malloc(snapshot_capacity);
        int snapshot_ok = snapshot != NULL &&
            surface_snapshot_json(surface,
                                  find_session_id(runtime,
                                                  surface->owner_session_id),
                                  snapshot, snapshot_capacity);
        if (!snapshot_ok) {
            free(snapshot);
            send_problem(fd, 413, "Payload Too Large",
                         "surface_snapshot_too_large",
                         "The surface snapshot exceeds the bounded API response size.");
            return;
        }
        send_http(fd, 200, "OK", "application/json", snapshot);
        free(snapshot);
        return;
    }
    if (find_session_id(runtime, surface->owner_session_id) != NULL &&
        find_session_id(runtime, surface->owner_session_id)->hibr_desktop_join) {
        send_problem(fd, 409, "Conflict", "hibr_join_surface_read_only",
                     "A Hibr joined surface is populated by its hold-client PTY; mutate the primary desktop instead.");
        return;
    }
    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;
    if (!json_int(payload, "base_revision", &base_revision) ||
        json_key_cursor(payload, "cells") == NULL) {
        send_problem(fd, 400, "Bad Request", "invalid_cell_update",
                     "A base revision and cells array are required.");
        return;
    }
    if (json_string(payload, "presentation", presentation,
                    sizeof(presentation)) &&
        strcmp(presentation, "immediate") != 0 &&
        strcmp(presentation, "defer") != 0 &&
        strcmp(presentation, "commit") != 0) {
        send_problem(fd, 400, "Bad Request", "invalid_presentation_mode",
                     "presentation must be immediate, defer, or commit.");
        return;
    }
    presentation_deferred = strcmp(presentation, "defer") == 0;
    presentation_commit = strcmp(presentation, "commit") == 0;
    if (presentation_commit && !surface->frame_open) {
        send_problem(fd, 409, "Conflict", "frame_not_open",
                     "A commit requires a preceding deferred cell update.");
        return;
    }
    if ((unsigned long long)base_revision != surface->revision) {
        send_revision_problem(fd, "revision_conflict",
                              "The surface revision does not match the requested update.",
                              surface->revision);
        return;
    }
    if (!terminal_defaults_from_update(
            payload, terminal_default_foreground,
            sizeof(terminal_default_foreground),
            &terminal_default_foreground_present,
            terminal_default_background,
            sizeof(terminal_default_background),
            &terminal_default_background_present)) {
        send_problem(fd, 400, "Bad Request", "invalid_terminal_defaults",
                     "Terminal default colours must be #rrggbb values.");
        return;
    }
    {
        const char *misplaced = NULL;
        int cell_update = apply_cell_update(surface, payload, &misplaced);
        if (cell_update == -2) {
            send_problem(fd, 400, "Bad Request", "invalid_text_layout",
                         "text_layout must be scalar or emoji at the update root.");
            return;
        }
        if (cell_update <= 0 &&
            !(cell_update == 0 &&
              (terminal_default_foreground_present ||
               terminal_default_background_present) &&
              strstr(payload, "\"cells\":[]") != NULL)) {
            if (misplaced != NULL) {
                char detail[256];
                snprintf(detail, sizeof(detail),
                         "A cell carries \"%s\" at its top level. A cell's "
                         "colours and attributes belong under \"style\"; "
                         "accepted here they would be silently ignored.",
                         misplaced);
                send_problem(fd, 400, "Bad Request",
                             "invalid_cell_property", detail);
                return;
            }
            send_problem(fd, 400, "Bad Request", "invalid_cell_update",
                         "The cells array contains no usable text updates.");
            return;
        }
    }
    if (surface_session != NULL) {
        surface_session->terminal_cluster_active = 0;
        if (terminal_default_foreground_present &&
            strcmp(surface_session->terminal_default_foreground,
                   terminal_default_foreground) != 0) {
            snprintf(surface_session->terminal_default_foreground,
                     sizeof(surface_session->terminal_default_foreground),
                     "%s", terminal_default_foreground);
            terminal_defaults_changed = 1;
        }
        if (terminal_default_background_present &&
            strcmp(surface_session->terminal_default_background,
                   terminal_default_background) != 0) {
            snprintf(surface_session->terminal_default_background,
                     sizeof(surface_session->terminal_default_background),
                     "%s", terminal_default_background);
            terminal_defaults_changed = 1;
        }
        if (terminal_defaults_changed)
            mark_surface_full_damage(surface);
    }
    ++surface->revision;
    {
        BlitSession *owner = find_session_id(runtime,
                                             surface->owner_session_id);
        if (owner != NULL)
            ++owner->hibr_owner_writes;
    }
    /* An open frame withholds the surface from the renderer, so anything
       that is not a deferred chunk has to close it.  "immediate" closing
       it matters: once a client coalesces its frames (ADR 0058) most
       frames fit in one request and are sent immediate, and a frame left
       open by an earlier failure would otherwise never be closed and the
       surface would stop presenting entirely. */
    if (presentation_deferred)
        surface->frame_open = 1;
    else
        surface->frame_open = 0;
    {
        char detail[192];
        BlitSession *surface_session = find_session_id(
            runtime, surface->owner_session_id);
        snprintf(detail, sizeof(detail),
                 "surface=surface-%llu revision=%llu transport=api-cells "
                 "surface_mode=%s presentation=%s frame_open=%d "
                 "terminal_defaults_changed=%d "
                 "damage=%d,%d,%dx%d valid=%d",
                 surface->id, surface->revision,
                 surface_session != NULL ?
                     surface_mode_name(surface_session->surface_mode) :
                     "unknown",
                 presentation, surface->frame_open,
                 terminal_defaults_changed,
                 surface->damage_x, surface->damage_y,
                 surface->damage_width, surface->damage_height,
                 surface->damage_valid);
        /* Deferred cell chunks are transport detail.  Keep the bounded
           trace focused on actual presentation boundaries so a busy
           external terminal cannot evict input and render evidence. */
        if (!presentation_deferred) {
            ++runtime->diagnostic_surface_commits;
            record_surface_commit(runtime);
            diagnostic_trace(runtime, "surface_update", detail);
        }
    }
    if (!presentation_deferred)
        runtime->render_pending = 1;
    mutation_receipt_json(surface, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
    idempotency_store(runtime, request, method, path, payload, 200,
                      "OK", "application/json", body);
    {
        char event[512];
        surface_delta_json(surface, event, sizeof(event));
        broadcast_stream(runtime, event, BLIT_STREAM_SURFACES);
    }
}

ROUTE_HANDLER(route_frames)
{
    int base_revision;
    int plan_status;
    unsigned long long conflict_revision = 0;
    BlitFramePlan plan;

    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;

    if (!json_int(payload, "base_revision", &base_revision)) {
        send_problem(fd, 400, "Bad Request", "invalid_frame_request",
                     "A base revision and existing surface ids are required.");
        return;
    }
    plan_status = build_frame_plan(runtime, payload,
                                   (unsigned long long)base_revision,
                                   &plan, &conflict_revision);
    if (plan_status < 0) {
        send_revision_problem(fd, "revision_conflict",
                              "A frame surface revision is stale.",
                              conflict_revision);
        return;
    }
    if (plan_status == 0) {
        send_problem(fd, 400, "Bad Request", "invalid_frame_request",
                     "A base revision and existing surface ids are required.");
        return;
    }
    if ((unsigned long long)base_revision == 0) {
        send_problem(fd, 409, "Conflict", "revision_conflict",
                     "The frame base revision must identify current surface state.");
        return;
    }
    ++runtime->frame_revision;
    ++runtime->next_frame_id;
    ++runtime->diagnostic_frame_commits;
    frame_receipt_json(runtime, body, capacity);
    render_outputs(runtime, &plan, all_output_mask(runtime), 0);
    send_http(fd, 202, "Accepted", "application/json", body);
    idempotency_store(runtime, request, method, path, payload, 202,
                      "Accepted", "application/json", body);
    {
        char event[256];
        snprintf(event, sizeof(event),
                 "{\"type\":\"frame\",\"frame\":%s}", body);
        broadcast_stream(runtime, event, BLIT_STREAM_FRAMES);
    }
}

ROUTE_HANDLER(route_session_capture)
{
    char session_path[128];
    size_t session_path_length = strlen(path) - 15;
    BlitSession *session;
    if (session_path_length >= sizeof(session_path)) {
        send_problem(fd, 404, "Not Found", "session_not_found", "The terminal session does not exist.");
        return;
    }
    memcpy(session_path, path, session_path_length);
    session_path[session_path_length] = '\0';
    session = find_session(runtime, session_path);
    if (session == NULL) {
        send_problem(fd, 404, "Not Found", "session_not_found", "The terminal session does not exist.");
        return;
    }
    if (strcmp(method, "POST") == 0) {
        int seconds = 30, max_bytes = 1024 * 1024;
        if (payload != NULL && payload[0] != '\0') {
            if (json_key_cursor(payload, "seconds") && !json_int(payload, "seconds", &seconds)) seconds = -1;
            if (json_key_cursor(payload, "max_bytes") && !json_int(payload, "max_bytes", &max_bytes)) max_bytes = -1;
        }
        if (seconds < 1 || seconds > 120 || max_bytes < 1 ||
            (unsigned)max_bytes > BLIT_CAPTURE_MAX_BYTES) {
            send_problem(fd, 400, "Bad Request", "invalid_output_capture",
                         "seconds is 1..120 and max_bytes 1..2097152.");
            return;
        }
        session_capture_free(session);
        session->capture = malloc((size_t)max_bytes);
        session->capture_index = calloc(BLIT_CAPTURE_MAX_READS, sizeof(*session->capture_index));
        if (session->capture == NULL || session->capture_index == NULL) {
            session_capture_free(session);
            send_problem(fd, 503, "Service Unavailable", "output_capture_unavailable",
                         "No memory for the capture.");
            return;
        }
        session->capture_capacity = (size_t)max_bytes;
        session->capture_started_us = monotonic_us();
        session->capture_until_us = session->capture_started_us + (uint64_t)seconds * 1000000ULL;
        snprintf(body, capacity,
                 "{\"state\":\"armed\",\"seconds\":%d,\"max_bytes\":%d}", seconds, max_bytes);
        send_http(fd, 202, "Accepted", "application/json", body);
        return;
    }
    if (strcmp(method, "DELETE") == 0) {
        session_capture_free(session);
        send_http(fd, 204, "No Content", "application/json", "");
        return;
    }
    if (strcmp(method, "GET") == 0) {
        size_t used = 0, need;
        char *reply;
        unsigned r;
        const char *state = session->capture == NULL ? "none" :
            (monotonic_us() <= session->capture_until_us ? "armed" : "complete");
        need = 256 + (size_t)session->capture_reads * 24 + session->capture_length * 4 / 3 + 8;
        reply = malloc(need);
        if (reply == NULL) {
            send_problem(fd, 503, "Service Unavailable", "output_capture_unavailable", "No memory.");
            return;
        }
        used = (size_t)snprintf(reply, need,
            "{\"state\":\"%s\",\"bytes\":%zu,\"truncated\":%s,\"reads\":[",
            state, session->capture_length, session->capture_truncated ? "true" : "false");
        for (r = 0; r < session->capture_reads; ++r)
            used += (size_t)snprintf(reply + used, need - used, "%s[%u,%u]", r ? "," : "",
                                     session->capture_index[r][0], session->capture_index[r][1]);
        used += (size_t)snprintf(reply + used, need - used, "],\"data_base64\":\"");
        if (session->capture_length > 0)
            base64_encode(session->capture, session->capture_length, reply + used, need - used);
        used += strlen(reply + used);
        snprintf(reply + used, need - used, "\"}");
        send_http(fd, 200, "OK", "application/json", reply);
        free(reply);
        return;
    }
    send_problem(fd, 405, "Method Not Allowed", "method_not_allowed",
                 "output-capture takes POST, GET and DELETE.");
}

ROUTE_HANDLER(route_session_hibr_owner)
{
    const char *suffix = path + strlen(path) - 11;
    char session_path[128];
    char owner_token[128];
    int owner_pid;
    size_t session_path_length = (size_t)(suffix - path);
    BlitSession *session;

    if (session_path_length == 0 || session_path_length >=
        sizeof(session_path) ||
        !json_int(payload, "pid", &owner_pid) || owner_pid <= 1 ||
        !json_string(payload, "token", owner_token,
                     sizeof(owner_token))) {
        send_problem(fd, 400, "Bad Request", "invalid_hibr_owner",
                     "pid and the Blit session token are required.");
        return;
    }
    memcpy(session_path, path, session_path_length);
    session_path[session_path_length] = '\0';
    session = find_session(runtime, session_path);
    if (session == NULL) {
        send_problem(fd, 404, "Not Found", "session_not_found",
                     "The terminal session does not exist.");
        return;
    }
    if (!blit_token_equal(owner_token, session->hibr_session_token) ||
        kill((pid_t)owner_pid, 0) < 0) {
        send_problem(fd, 403, "Forbidden", "hibr_owner_rejected",
                     "The owner PID is not live or the Blit session token is invalid.");
        return;
    }
    session->hibr_owner_pid = (pid_t)owner_pid;
    session->hibr_owner_registered = 1;
    if (session->hibr_owner_registered_us == 0)
        session->hibr_owner_registered_us = monotonic_us();
    session->attach_reassert_pending = 1;
    session->attach_reassert_attempts = 0;
    session->attach_reassert_hibr_matches = 0;
    session->attach_reassert_due_us = monotonic_us();
    session->attach_unsettled = 1;
    send_http(fd, 202, "Accepted", "application/json",
              "{\"state\":\"registered\",\"detail\":\""
              "Hibr owner registered for resize reassertion\"}");
}

ROUTE_HANDLER(route_session_input)
{
    const char *suffix = path + strlen(path) - 6;
    char session_path[128];
    char data[768];
    char mode[32] = "raw";
    const char *effective_mode;
    size_t requested;
    size_t written;
    size_t session_path_length = (size_t)(suffix - path);
    BlitSession *session;
    int result;

    if (session_path_length == 0 || session_path_length >=
        sizeof(session_path)) {
        send_problem(fd, 404, "Not Found", "session_not_found",
                     "The terminal session does not exist.");
        return;
    }
    memcpy(session_path, path, session_path_length);
    session_path[session_path_length] = '\0';
    session = find_session(runtime, session_path);
    if (session == NULL) {
        send_problem(fd, 404, "Not Found", "session_not_found",
                     "The terminal session does not exist.");
        return;
    }
    if (!json_string(payload, "data", data, sizeof(data))) {
        send_problem(fd, 400, "Bad Request", "invalid_terminal_input",
                     "data must be a non-empty UTF-8 string of at most 768 bytes.");
        return;
    }
    if (json_string(payload, "mode", mode, sizeof(mode)) == 0)
        snprintf(mode, sizeof(mode), "raw");
    if (strcmp(mode, "raw") != 0 && strcmp(mode, "paste") != 0) {
        send_problem(fd, 400, "Bad Request", "invalid_terminal_input_mode",
                     "mode must be raw or paste.");
        return;
    }
    refresh_session_state(runtime, session);
    terminal_scrollback_show_live(find_surface_id(runtime, session->id));
    result = write_terminal_input(session, data, mode, &requested,
                                  &written, &effective_mode);
    if (result != 0) {
        if (session->pty_fd < 0 || strcmp(session->state, "running") != 0) {
            send_problem(fd, 409, "Conflict", "session_not_running",
                         "Input requires a running terminal session.");
        } else {
            send_problem(fd, 503, "Service Unavailable",
                         "input_backpressure",
                         "The terminal PTY cannot accept the complete input request now.");
        }
        return;
    }
    snprintf(body, capacity,
             "{\"session_id\":\"session-%llu\","
             "\"bytes_requested\":%lu,\"bytes_written\":%lu,"
             "\"mode\":\"%s\"}", session->id,
             (unsigned long)requested, (unsigned long)written,
             effective_mode);
    send_http(fd, 202, "Accepted", "application/json", body);
}

ROUTE_HANDLER(route_session_graphics)
{
    const char *suffix = path + strlen(path) - 9;
    char session_path[128];
    size_t session_path_length = (size_t)(suffix - path);
    BlitSession *session;
    BlitSurface *surface;

    if (session_path_length == 0 || session_path_length >=
        sizeof(session_path)) {
        send_problem(fd, 404, "Not Found", "session_not_found",
                     "The terminal session does not exist.");
        return;
    }
    memcpy(session_path, path, session_path_length);
    session_path[session_path_length] = '\0';
    session = find_session(runtime, session_path);
    if (session == NULL) {
        send_problem(fd, 404, "Not Found", "session_not_found",
                     "The terminal session does not exist.");
        return;
    }
    surface = find_surface_id(runtime, session->id);
    if (surface == NULL) {
        send_problem(fd, 409, "Conflict", "surface_not_available",
                     "The terminal session has no graphics-capable surface.");
        return;
    }
    /* Explicit lifecycle recovery. Do not infer this from CSI clear:
       Kitty images intentionally persist until explicitly deleted.
       Counted and traced as the program's d=A would be; this line says
       the API asked. */
    {
        char detail[64];
        snprintf(detail, sizeof(detail), "session=session-%llu", session->id);
        diagnostic_trace(runtime, "graphics_reset", detail);
    }
    graphics_ledger_note(session, BLIT_LEDGER_RESET, 0, 0, NULL, 0, "api-reset");
    kitty_delete(session, surface, 'A', 0, 0, 0, 0, 0);
    /* Recovery frees at once, even from a synchronized update that never ends (ADR 0213). */
    graphics_release_retired(session, surface);
    ++session->revision;
    session_json(runtime, session, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_session)
{
    BlitSession *session = find_session(runtime, path);
    if (session == NULL) {
        send_problem(fd, 404, "Not Found", "session_not_found",
                     "The terminal session does not exist.");
        return;
    }
    if (strcmp(method, "DELETE") == 0) {
        destroy_session(runtime, session);
        send_http(fd, 204, "No Content", "application/json", "");
        return;
    }
    if (strcmp(method, "PATCH") == 0) {
        char display_id[128];
        char pane_id[128];
        BlitSurface *surface = find_surface_id(runtime, session->id);
        /* The request's own members; the geometry is its surface
           object's (security review SR-20). */
        char surface_object[512];
        int resize_requested = json_object_member(payload, "surface",
            surface_object, sizeof(surface_object)) != 0;
        int width = 0;
        int height = 0;
        int resized = 0;
        int focused = 0;
        int focused_requested = json_key_cursor(payload, "focused") != NULL;
        int route_requested = json_key_cursor(payload, "input_route") != NULL;
        char input_route_id[128];
        BlitInputRoute *input_route = NULL;
        if (idempotency_replay(runtime, fd, request, method, path, payload))
            return;
        if (!if_match_revision(fd, request, session->revision))
            return;
        if (json_key_cursor(payload, "text_layout")) {
            send_problem(fd, 400, "Bad Request", "immutable_text_layout",
                         "text_layout is fixed at terminal-session creation.");
            return;
        }
        int display_requested = json_string(payload, "display_id",
                                            display_id, sizeof(display_id));
        int pane_requested = json_string(payload, "pane_id", pane_id,
                                         sizeof(pane_id));
        BlitPane *pane = pane_requested ? find_pane_id(runtime, pane_id) : NULL;
        if ((route_requested &&
             !json_string(payload, "input_route", input_route_id,
                          sizeof(input_route_id))) ||
            (focused_requested && !json_bool(payload, "focused", &focused))) {
            send_problem(fd, 400, "Bad Request", "invalid_input_policy",
                         "input_route must name an existing route and focused must be a JSON boolean.");
            return;
        }
        if (route_requested) {
            input_route = find_input_route(runtime, input_route_id);
            if (input_route == NULL) {
                send_problem(fd, 404, "Not Found", "input_route_not_found",
                             "The requested input route does not exist.");
                return;
            }
        }
        if (pane_requested && pane == NULL) {
            send_problem(fd, 404, "Not Found", "pane_not_found",
                         "The requested Blit pane does not exist.");
            return;
        }
        if (pane_requested) {
            if (display_requested && strcmp(display_id, pane->display_id) != 0) {
                send_problem(fd, 409, "Conflict", "pane_display_conflict",
                             "The pane belongs to a different display.");
                return;
            }
            if (resize_requested &&
                (width != pane->width || height != pane->height)) {
                send_problem(fd, 400, "Bad Request", "pane_resize_conflict",
                             "A pane attachment determines surface dimensions.");
                return;
            }
            width = pane->width;
            height = pane->height;
            resize_requested = 1;
            display_requested = 1;
            snprintf(display_id, sizeof(display_id), "%s", pane->display_id);
        }
        if (resize_requested && !pane_requested &&
            (!json_int(surface_object, "width", &width) ||
             !json_int(surface_object, "height", &height))) {
            send_problem(fd, 400, "Bad Request", "invalid_surface_resize",
                         "A surface resize requires width and height.");
            return;
        }
        if (display_requested) {
            if (!display_id_is_known(runtime, display_id)) {
                send_problem(fd, 404, "Not Found", "display_not_found",
                             "The requested display does not exist.");
                return;
            }
        }
        if (resize_requested) {
            if (surface == NULL || !resize_session_surface(session, surface,
                                                             width, height)) {
                send_problem(fd, 400, "Bad Request", "invalid_surface_resize",
                             "The requested surface dimensions are not supported.");
                return;
            }
            resized = 1;
        }
        if (display_requested) {
            snprintf(session->display_id, sizeof(session->display_id),
                     "%s", display_id);
            {
                int output_index;
                for (output_index = 0;
                     output_index < runtime->output_count; ++output_index)
                     runtime->outputs[output_index].initialized = 0;
            }
        }
        if (pane_requested)
            snprintf(session->pane_id, sizeof(session->pane_id), "%s", pane_id);
        if (pane_requested)
            ++runtime->topology_revision;
        if (focused_requested) {
            focus_session(runtime, focused ? session : NULL);
        }
        if (route_requested) {
            snprintf(input_route->target_session_id,
                     sizeof(input_route->target_session_id),
                     "session-%llu", session->id);
            ++runtime->input_routes_revision;
        }
        if (resized) {
            int output_index;
            for (output_index = 0; output_index < runtime->output_count;
                 ++output_index)
                runtime->outputs[output_index].initialized = 0;
        }
        ++session->revision;
        if (resized) {
            char event[512];
            surface_delta_json(surface, event, sizeof(event));
            broadcast_stream(runtime, event, BLIT_STREAM_SURFACES);
        }
    }
    session_json(runtime, session, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
    if (strcmp(method, "PATCH") == 0)
        idempotency_store(runtime, request, method, path, payload, 200,
                          "OK", "application/json", body);
}

ROUTE_HANDLER(route_settings_change)
{
    /* ADR 0067. The document is a resource so that backing a machine's
       settings up, cloning them to another, or resetting them are API
       operations -- which is what keeps the file an implementation detail
       behind its `version` field rather than a contract. */
    /* A PUT in ignore mode would apply and not stick, which is worse
       than a refusal. A DELETE is the opposite: an operator who booted
       with BLIT_SETTINGS=ignore to get back in is exactly the person who
       needs to clear the document that locked them out, and making them
       reach for a shell to do it would leave the recovery half-finished.
       So the DELETE goes through and removes the document this boot is
       deliberately not reading. */
    if (!runtime->settings_enabled && strcmp(method, "PUT") == 0) {
        send_problem(fd, 409, "Conflict", "settings_not_persisted",
                     "The server was started with BLIT_SETTINGS=ignore, so a write would apply without being stored. Restart without it to configure, or DELETE to clear the stored document.");
        return;
    }
    if (!if_match_revision(fd, request, runtime->settings_revision))
        return;
    if (strcmp(method, "DELETE") == 0) {
        int display_index;
        for (display_index = 0; display_index < runtime->display_count; ++display_index) {
            int columns, rows;
            display_layout_resolve(runtime, runtime->settings_document,
                &runtime->displays[display_index], &columns, &rows);
            if ((columns != runtime->boot_pane_columns || rows != runtime->boot_pane_rows) &&
                runtime_has_attached_panes(runtime)) {
                send_problem(fd, 409, "Conflict", "topology_in_use",
                    "Detach occupied panes before resetting their display layouts.");
                return;
            }
        }
        if (runtime->pane_columns != runtime->boot_pane_columns ||
            runtime->pane_rows != runtime->boot_pane_rows) {
            if (runtime_has_attached_panes(runtime)) {
                send_problem(fd, 409, "Conflict", "topology_in_use",
                             "The settings reset cannot change the pane layout while a pane is attached.");
                return;
            }
        }
        if (runtime->settings_writer_running && client != NULL) {
            /* ADR 0189: the removal is the writer's; the live settings
               reset only once it is durable, in settings_complete_requests,
               so a failure still leaves them unchanged. */
            client->settings_wait = 2;
            client->settings_wait_generation = runtime->settings_generation;
            client->settings_old_columns = runtime->pane_columns;
            client->settings_old_rows = runtime->pane_rows;
            runtime->settings_remove_pending = 1;
            settings_service(runtime);
            return;
        }
        {
            int old_columns = runtime->pane_columns;
            int old_rows = runtime->pane_rows;
            if (!settings_reset(runtime, 1)) {
                send_problem(fd, 503, "Service Unavailable", "settings_write_failed",
                             "Settings reset could not be confirmed durable; live configuration unchanged. Inspect settings storage state.");
                return;
            }
            settings_apply_font(runtime);
            settings_apply_pane_layout(runtime, old_columns, old_rows);
            reset_render_schedule(runtime, monotonic_us());
        }
        settings_json(runtime, body, capacity);
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
    {
        const char *document_cursor = json_key_cursor(payload, "document");
        static char document[BLIT_SETTINGS_CAPACITY];
        char key[BLIT_INPUT_ID_CAPACITY];
        static char value[8192];
        const char *cursor;
        int applied = 0;
        int refused = 0;
        char refusal[320];
        int requested_columns = 0;
        int requested_rows = 0;
        int requested_layout = 0;
        int old_columns;
        int old_rows;
        BlitLoginPolicy login_policy;
        int layout_problem;
        BlitPointerConfig proposed_pointer;

        if (document_cursor == NULL ||
            !json_object_slice(document_cursor, document,
                               sizeof(document))) {
            send_problem(fd, 400, "Bad Request", "invalid_settings",
                         "A settings write carries the whole document under \"document\", as a JSON object.");
            return;
        }
        if (!pointer_config_parse(document,&proposed_pointer,NULL,NULL)) {
            send_problem(fd,400,"Bad Request","invalid_settings_pointer",
                         "Pointer shape, palette, size_px (24..64 integer), shadow, shake_to_find, shake_max_px (64..256), shake_sensitivity (1..10) and shake_shrink_ms (150..3000) must match the appearance schema.");
            return;
        }
        {
            const char *font_cursor = json_key_cursor(document, "font");
            char font_configuration[512];
            int proposed_scale = runtime->font_scale_tenths;
            int proposed_pixels = runtime->font_size_px;
            int proposed_hinting = 0;
            /* font.arabic, from a 0.3.129 or 0.3.130 document, is read
               past here as on load (ADR 0243). */
            if (font_cursor != NULL &&
                (!json_object_slice(font_cursor, font_configuration, sizeof(font_configuration)) ||
                 font_sizing_parse(font_configuration, &proposed_scale, &proposed_pixels) < 0 ||
                 font_hinting_parse(font_configuration, &proposed_hinting) < 0)) {
                send_problem(fd, 400, "Bad Request", "invalid_settings_font",
                             "Font sizing must select scale or integer size_px, never both, and hinting must be full, light or none.");
                return;
            }
        }
        if (!settings_server_backend_valid(document)) {
            send_problem(fd, 400, "Bad Request", "invalid_settings_server",
                         "server.display_backend must be kms, server.kms_compositor cpu or gles, server.kms_frame_timing late or immediate, server.effects_animation_hz auto or 10 through 240, server.glyph_user_quota 0 through 8192, server.glyph_system_dirs up to 8 absolute paths of a-z, A-Z, 0-9, '/', '.', '_' and '-' (no '..'), server.graphics_session_budget_mib, graphics_server_budget_mib and graphics_texture_budget_mib 1 through 65536, and server.restart_after_update at-login-screen or manual.");
            return;
        }
        if (!settings_server_layout(document, &requested_columns,
                                    &requested_rows, &requested_layout)) {
            send_problem(fd, 400, "Bad Request", "invalid_settings_server",
                         "server.pane_layout must be one of 1x1, 1x2, 2x1, or 2x2.");
            return;
        }
        layout_problem = display_layouts_preflight(runtime, document);
        if (layout_problem) {
            send_problem(fd, layout_problem, layout_problem == 409 ? "Conflict" : "Bad Request",
                layout_problem == 409 ? "topology_in_use" : "invalid_display_layouts",
                layout_problem == 409 ? "The proposed grid removes an occupied pane; detach it explicitly first." :
                "display_layouts requires unique output selectors and integer columns/rows from 1 through 8, at most 16 entries and 64 live panes, with a complete cell per partition.");
            return;
        }
        if (!settings_login_policy(runtime, document, &login_policy)) {
            send_problem(fd, 400, "Bad Request", "invalid_settings_login",
                         "login accepts enabled (boolean), preferred_pane_id (pane ID or null), and fallback (first_available or wait).");
            return;
        }
        if (!settings_auxiliary_policy_valid(document)) {
            send_problem(fd, 400, "Bad Request", "invalid_settings_auxiliary_displays",
                         "auxiliary_displays must contain at most 16 unique {output, pane_ordinal} bindings; output names use stable connector characters and pane_ordinal is 1 through 64.");
            return;
        }
        if (!settings_effects_valid(document)) {
            send_problem(fd, 400, "Bad Request", "invalid_settings_effects",
                         "effects maps an output name to pane ordinals (1 through 64), each to named effects with their one parameter: scanlines {intensity 0..100}, corners {radius_px 0..1024}.");
            return;
        }
        if (!settings_hud_valid(document)) {
            send_problem(fd, 400, "Bad Request", "invalid_settings_hud",
                         "hud accepts enabled (boolean), display_id (display-N or all), corner (top-left, top-right, bottom-left or bottom-right), hz (1 through 10) and sections (unique blit, hibr, graph).");
            return;
        }
        if (!requested_layout) {
            requested_columns = runtime->boot_pane_columns;
            requested_rows = runtime->boot_pane_rows;
        }
        old_columns = runtime->pane_columns;
        old_rows = runtime->pane_rows;
        if ((requested_columns != old_columns ||
             requested_rows != old_rows) &&
            json_key_cursor(document, "display_layouts") == NULL &&
            runtime_has_attached_panes(runtime)) {
            send_problem(fd, 409, "Conflict", "topology_in_use",
                         "The settings document cannot change the pane layout while a pane is attached.");
            return;
        }
        refusal[0] = '\0';
        /* Replace, not merge: reset to the defaults first, then apply
           every entry the document names. A merge could not express "this
           and nothing else", which is what restoring a backup means. */
        settings_reset(runtime, 0);
        snprintf(runtime->settings_document,
                 sizeof(runtime->settings_document), "%s", document);
        settings_apply_font(runtime);
        settings_apply_server(runtime);
        settings_apply_pointer(runtime);
        settings_apply_effects(runtime);
        settings_apply_hud(runtime);
        settings_apply_keyboards(runtime, 1);
        display_layouts_materialize(runtime, 0);
        settings_apply_pane_layout(runtime, old_columns, old_rows);
        reset_render_schedule(runtime, monotonic_us());
        if (runtime->kms_async_pageflip)
            setenv("BLIT_KMS_ASYNC_PAGEFLIP", "1", 1);
        else
            unsetenv("BLIT_KMS_ASYNC_PAGEFLIP");
        setenv("BLIT_KMS_COMPOSITOR",
               runtime->kms_compositor_gles ? "gles" : "cpu", 1);
        cursor = json_key_cursor(document, "input_devices");
        while (cursor != NULL && *cursor != '\0' && *cursor != '{')
            ++cursor;
        if (cursor != NULL && *cursor == '{') {
            ++cursor;
            while ((cursor = json_next_member(cursor, key, sizeof(key),
                                              value,
                                              sizeof(value))) != NULL) {
                BlitInputDevice *device = find_input_device_id(runtime,
                                                               key);
                BlitConfigProblem problem;
                if (value[0] != '{' || device == NULL)
                    continue;
                memset(&problem, 0, sizeof(problem));
                if (apply_input_device_configuration(runtime, device,
                                                     value, &problem))
                    ++applied;
                else {
                    ++refused;
                    if (refusal[0] == '\0')
                        snprintf(refusal, sizeof(refusal), "%s: %s", key,
                                 problem.detail);
                }
            }
        }
        cursor = json_key_cursor(document, "audio_devices");
        while (cursor != NULL && *cursor != '\0' && *cursor != '{')
            ++cursor;
        if (cursor != NULL && *cursor == '{') {
            ++cursor;
            while ((cursor = json_next_member(cursor, key, sizeof(key),
                                              value,
                                              sizeof(value))) != NULL) {
                BlitAudioDevice *audio = find_audio_device_id(runtime,
                                                               key);
                BlitConfigProblem problem;
                if (value[0] != '{' || audio == NULL)
                    continue;
                memset(&problem, 0, sizeof(problem));
                if (apply_audio_device_configuration(runtime, audio, value,
                                                     &problem))
                    ++applied;
                else {
                    ++refused;
                    if (refusal[0] == '\0')
                        snprintf(refusal, sizeof(refusal), "%s: %s", key,
                                 problem.detail);
                }
            }
        }
        settings_mark_dirty(runtime);
        if (runtime->settings_writer_running && client != NULL) {
            /* ADR 0189: answered when this change is durable, by
               settings_complete_requests; the loop keeps running. */
            client->settings_wait = 1;
            client->settings_wait_generation = runtime->settings_generation;
            client->settings_applied = applied;
            client->settings_refused = refused;
            snprintf(client->settings_refusal, sizeof(client->settings_refusal), "%s", refusal);
            settings_flush(runtime, 1);
            return;
        }
        settings_flush(runtime, 1);
        if (runtime->settings_dirty || runtime->settings_write_reported) {
            send_problem(fd, 503, "Service Unavailable", "settings_write_failed",
                         "Settings applied in memory but durable save could not be confirmed. Inspect GET /v1/settings before retrying.");
            return;
        }
        {
            size_t used;
            char escaped_refusal[640];
            settings_json(runtime, body, capacity);
            used = strlen(body);
            if (used > 0) body[--used] = '\0';
            json_escape(refusal, escaped_refusal, sizeof(escaped_refusal));
            json_appendf(body, capacity, &used,
                         ",\"applied\":%d,\"refused\":%d,\"refusal\":\"%s\"}",
                         applied, refused, escaped_refusal);
        }
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
}

ROUTE_HANDLER(route_topology_put)
{
    int columns;
    int rows;
    int requested_revision;
    /* The request's own members; columns and rows are its layout
       object's (security review SR-20). */
    int has_requested_revision = json_key_cursor(payload, "revision") != NULL;
    int placements_present = json_key_cursor(payload, "placements") != NULL;
    char layout_object[256];
    int placements_count = 0;
    char placement_ids[BLIT_MAX_DISPLAYS][128];
    int placement_x[BLIT_MAX_DISPLAYS];
    int placement_y[BLIT_MAX_DISPLAYS];
    int layout_changed;
    int i;

    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;
    if (has_requested_revision &&
        (!json_int(payload, "revision", &requested_revision) ||
         requested_revision < 0)) {
        send_problem(fd, 400, "Bad Request", "invalid_topology_revision",
                     "revision must be a non-negative integer.");
        return;
    }
    if (has_requested_revision &&
        (unsigned long long) requested_revision != runtime->topology_revision) {
        send_revision_problem(fd, "revision_conflict",
                              "The topology revision is no longer current.",
                              runtime->topology_revision);
        return;
    }
    if (!if_match_revision(fd, request, runtime->topology_revision))
        return;
    if (json_object_member(payload, "layout", layout_object,
                           sizeof(layout_object)) != 1 ||
        !json_int(layout_object, "columns", &columns) ||
        !json_int(layout_object, "rows", &rows) || columns < 1 || columns > 2 ||
        rows < 1 || rows > 2) {
        send_problem(fd, 400, "Bad Request", "invalid_topology_layout",
                     "The layout must specify columns and rows from one through two.");
        return;
    }
    if (placements_present) {
        placements_count = json_output_placements(
            payload, placement_ids, placement_x, placement_y,
            BLIT_MAX_DISPLAYS);
        if (placements_count < 0 || placements_count != runtime->display_count) {
            send_problem(fd, 400, "Bad Request", "invalid_topology_placements",
                         "placements must contain exactly one x/y entry for every display.");
            return;
        }
        for (i = 0; i < placements_count; ++i) {
            int display_index = display_index_for_id(runtime,
                                                     placement_ids[i]);
            int prior;
            if (display_index < 0) {
                send_problem(fd, 404, "Not Found", "display_not_found",
                             "A topology placement names an unknown display.");
                return;
            }
            for (prior = 0; prior < i; ++prior) {
                if (strcmp(placement_ids[prior], placement_ids[i]) == 0) {
                    send_problem(fd, 400, "Bad Request",
                                 "duplicate_topology_placement",
                                 "Each display may occur only once in placements.");
                    return;
                }
            }
        }
    }
    layout_changed = columns != runtime->pane_columns ||
        rows != runtime->pane_rows;
    for (i = 0; i < runtime->display_count; ++i) {
        int current_columns, current_rows;
        display_layout_resolve(runtime, runtime->settings_document,
            &runtime->displays[i], &current_columns, &current_rows);
        if (columns != current_columns || rows != current_rows) layout_changed = 1;
    }
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        if (layout_changed && runtime->sessions[i].used &&
            runtime->sessions[i].pane_id[0]) {
            send_problem(fd, 409, "Conflict", "topology_in_use",
                         "The topology cannot change while a pane is attached.");
            return;
        }
    }
    if (layout_changed && !display_layouts_bulk_fits(runtime)) {
        send_problem(fd, 400, "Bad Request", "display_layout_capacity_exceeded",
            "The bulk layout would exceed 16 saved output entries; explicitly remove unused offline entries first.");
        return;
    }
    runtime->pane_columns = columns;
    runtime->pane_rows = rows;
    /* Pane layout is topology, not a second settings resource. The
       topology API is the live owner; the settings document only keeps
       the selected layout across a restart. A boot-default layout is
       omitted so the environment remains the documented fallback. */
    runtime->pane_layout_configured =
        columns != runtime->boot_pane_columns ||
        rows != runtime->boot_pane_rows;
    if (layout_changed)
        display_layouts_materialize(runtime, 1);
    if (layout_changed)
        discover_panes(runtime);
    if (placements_present)
        apply_display_placements(runtime, placement_ids, placement_x,
                                 placement_y, placements_count);
    else if (layout_changed) {
        for (i = 0; i < runtime->output_count; ++i)
            runtime->outputs[i].initialized = 0;
        runtime->render_pending = 1;
    }
    ++runtime->topology_revision;
    settings_mark_dirty(runtime);
    settings_flush(runtime, 1);
    topology_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
    idempotency_store(runtime, request, method, path, payload, 200,
                      "OK", "application/json", body);
}

ROUTE_HANDLER(route_input_inject)
{
    uint64_t input_started_us = monotonic_us();
    char kind[64];
    runtime->diagnostic_last_inject_us = input_started_us;
    char inject_device_id[BLIT_INPUT_ID_CAPACITY];
    BlitInputDevice *inject_device = NULL;
    int x;
    int y;
    int button;
    int pressed;
    int delta;

    if (!json_string(payload, "kind", kind, sizeof(kind))) {
        send_problem(fd, 400, "Bad Request", "invalid_input_event",
                     "An input event kind is required.");
        return;
    }
    /* An optional device_id makes the injected event travel the path a
       real event from that device travels, including its configuration.
       Without it there is no way to exercise per-device configuration at
       all: a host with no physical input has nothing to turn the knob
       on, and the gate environment has no /dev/input. */
    if (json_key_cursor(payload, "device_id") != NULL) {
        if (!json_string(payload, "device_id", inject_device_id,
                         sizeof(inject_device_id))) {
            send_problem(fd, 400, "Bad Request", "invalid_input_event",
                         "device_id must be a string naming an input device.");
            return;
        }
        inject_device = find_input_device_id(runtime, inject_device_id);
        if (inject_device == NULL) {
            send_problem(fd, 404, "Not Found", "input_device_not_found",
                         "The named input device does not exist.");
            return;
        }
        if (!inject_device->enabled) {
            send_problem(fd, 409, "Conflict", "input_device_disabled",
                         "The named input device is disabled, so it delivers no input.");
            return;
        }
        /* Same discipline as a drain: the source is set for exactly the
           dispatch and cleared after it, so nothing downstream can see a
           device that is not the one delivering this event. */
        runtime->input_source = inject_device;
    }
    /* An injection may deliver only what the named device could have
       delivered, by the same rule the PATCH applies. Without this a
       pointer_relative through a keyboard was scaled by a sensitivity no
       one could set, and a key through a mouse was translated by a keymap
       no one could set either. */
    if (inject_device != NULL) {
        unsigned wanted = strcmp(kind, "key") == 0 ?
            BLIT_INPUT_KIND_KEYBOARD : BLIT_INPUT_KIND_POINTER;
        if (!input_device_supports(inject_device, wanted)) {
            send_problem(fd, 422, "Unprocessable Entity",
                         "device_kind_mismatch",
                         "The named device is not read as a source of this kind of event.");
            runtime->input_source = NULL;
            return;
        }
    }
    if (strcmp(kind, "pointer_motion") == 0) {
        if (!json_int(payload, "x", &x) || !json_int(payload, "y", &y)) {
            send_problem(fd, 400, "Bad Request", "invalid_input_event",
                         "Pointer motion requires integer x and y coordinates.");
            runtime->input_source = NULL;
            return;
        }
        runtime->evdev_mouse_x = (float)x;
        runtime->evdev_mouse_y = (float)y;
        update_pointer_position(runtime, "api-pointer");
    } else if (strcmp(kind, "pointer_button") == 0) {
        /* Either a logical button, which is what this always took, or an
           evdev `code`, which goes through the named device's button map
           the way a real press does (issue #67). The second form is what
           makes the map reachable at all: without it the map could only
           be set, never exercised, and a gate could assert the state and
           nothing about the behaviour. */
        int code = 0;
        if (json_int(payload, "code", &code)) {
            int target = input_device_button_target(inject_device,
                (unsigned short)code);
            if (code < 1 || code > KEY_MAX ||
                !json_bool(payload, "pressed", &pressed)) {
                send_problem(fd, 400, "Bad Request", "invalid_input_event",
                             "An evdev pointer button requires a code of 1..KEY_MAX and a pressed boolean.");
                runtime->input_source = NULL;
                return;
            }
            if (target == BLIT_POINTER_BUTTON_UNMAPPED) {
                send_problem(fd, 422, "Unprocessable Entity",
                             "device_property_not_applicable",
                             "That evdev code is not a button on this device: it is neither one of the three a pointer always has nor named in the device's buttons map.");
                runtime->input_source = NULL;
                return;
            }
            /* A code mapped to `none` is accepted and delivers nothing,
               which is what disabling a button means. */
            if (target != BLIT_POINTER_BUTTON_NONE)
                dispatch_pointer_button(runtime, target, pressed,
                                        "api-pointer");
        } else if (!json_int(payload, "button", &button) ||
            !json_bool(payload, "pressed", &pressed) ||
            !pointer_button_valid(button)) {
            send_problem(fd, 400, "Bad Request", "invalid_input_event",
                         "Pointer buttons require button 0..2 or 8..11 (X's further buttons), or an evdev code, and a pressed boolean.");
            runtime->input_source = NULL;
            return;
        } else {
            dispatch_pointer_button(runtime, button, pressed,
                                    "api-pointer");
        }
    } else if (strcmp(kind, "pointer_relative") == 0) {
        int dx = 0;
        int dy = 0;
        int sensitivity = inject_device != NULL ?
            inject_device->sensitivity_percent :
            BLIT_INPUT_SENSITIVITY_DEFAULT;
        int adaptive = inject_device != NULL &&
            inject_device->acceleration_adaptive;
        if ((json_key_cursor(payload, "dx") != NULL &&
             !json_int(payload, "dx", &dx)) ||
            (json_key_cursor(payload, "dy") != NULL &&
             !json_int(payload, "dy", &dy)) ||
            (dx == 0 && dy == 0)) {
            send_problem(fd, 400, "Bad Request", "invalid_input_event",
                         "Relative pointer motion requires a non-zero integer dx or dy.");
            runtime->input_source = NULL;
            return;
        }
        /* The same accumulation a REL_X/REL_Y pair takes, scaled by the
           same per-device sensitivity. */
        {
            float zoom_scale = pointer_zoom_scale(runtime);
            runtime->evdev_mouse_x += scale_pointer_delta(dx, sensitivity,
                                                          adaptive) * zoom_scale;
            runtime->evdev_mouse_y += scale_pointer_delta(dy, sensitivity,
                                                          adaptive) * zoom_scale;
        }
        runtime->pointer_lock_dx += dx;
        runtime->pointer_lock_dy += dy;
        /* Applied as absolute injection is, whether or not a physical
           mouse is attached: the evdev path's wait for a device would
           drop an injected motion on a machine with none. It is a
           hand's motion, as a REL pair is. */
        update_pointer_position_by(runtime, "api-pointer", 1);
    } else if (strcmp(kind, "pointer_wheel") == 0) {
        int direction;
        if (!json_int(payload, "delta", &delta) || delta == 0) {
            send_problem(fd, 400, "Bad Request", "invalid_input_event",
                         "Pointer wheel requires a non-zero integer delta.");
            runtime->input_source = NULL;
            return;
        }
        {
            int step = inject_device != NULL &&
                inject_device->scroll_step > 0 ?
                inject_device->scroll_step :
                BLIT_INPUT_SCROLL_STEP_DEFAULT;
            int emitted;
            direction = (inject_device != NULL &&
                         inject_device->natural_scroll) ? -delta : delta;
            if (frame_input_routes)
                frame_input_scroll(runtime, 0, direction > 0 ? 1 : -1);
            /* scroll_step is how many reports one notch produces, which
               is the difference between a usable and an unusable
               high-resolution wheel (issue #67). */
            for (emitted = 0; emitted < step; ++emitted) {
                broadcast_evdev_pointer(runtime, "pointer_wheel",
                                         direction > 0 ? 64 : 65, 1, delta,
                                         "api-pointer");
                send_mouse_report(runtime, runtime->pointer_x,
                                  runtime->pointer_y,
                                  direction > 0 ? 64 : 65, 0);
            }
        }
    } else if (strcmp(kind, "key") == 0) {
        int key_code;
        int key_value;
        struct input_event injected;
        if (!json_int(payload, "code", &key_code) ||
            !json_int(payload, "value", &key_value) ||
            key_code <= 0 || key_code > KEY_MAX ||
            key_value < 0 || key_value > 2) {
            send_problem(fd, 400, "Bad Request", "invalid_input_event",
                         "A key event requires an evdev code of 1..KEY_MAX and a value of 0 (release), 1 (press) or 2 (repeat).");
            runtime->input_source = NULL;
            return;
        }
        memset(&injected, 0, sizeof(injected));
        injected.type = EV_KEY;
        injected.code = (unsigned short)key_code;
        injected.value = key_value;
        dispatch_evdev_key_event(runtime, &injected, "api-keyboard");
    } else {
        send_problem(fd, 422, "Unprocessable Entity", "unsupported_input_event",
                     "Only pointer_motion, pointer_relative, pointer_button, pointer_wheel, and key are supported.");
        runtime->input_source = NULL;
        return;
    }
    record_input_dispatch(runtime, input_started_us);
    runtime->input_source = NULL;
    snprintf(body, capacity,
             "{\"accepted\":true,\"kind\":\"%s\"}", kind);
    send_http(fd, 202, "Accepted", "application/json", body);
}

ROUTE_HANDLER(route_display_patch)
{
    const char *display_id = path + strlen("/v1/displays/");
    int display_index = display_index_by_id(runtime, display_id);
    char display_configuration[512];
    const char *display_cursor = json_key_cursor(payload, "configuration");
    BlitConfigProblem display_problem;
    int old_zoom;
    BlitRect old_bounds;

    if (*display_id == '\0' || display_index < 0) {
        send_problem(fd, 404, "Not Found", "display_not_found",
                     "The requested display does not exist.");
        return;
    }
    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;
    if (!if_match_revision(fd, request, runtime->displays_revision))
        return;
    if (display_cursor == NULL ||
        !json_object_slice(display_cursor, display_configuration,
                           sizeof(display_configuration))) {
        send_problem(fd, 400, "Bad Request",
                     "invalid_display_configuration",
                     "A display update carries its writable properties under configuration, as a JSON object.");
        return;
    }
    old_zoom = runtime->displays[display_index].zoom;
    old_bounds = runtime->displays[display_index].bounds;
    if (!apply_display_configuration(runtime, display_index,
                                     display_configuration,
                                     &display_problem)) {
        send_problem(fd, display_problem.status, display_problem.title,
                     display_problem.code, display_problem.detail);
        return;
    }
    if (runtime->displays[display_index].zoom != old_zoom)
        display_zoom_relayout(runtime, display_index, &old_bounds);
    settings_mark_dirty(runtime);
    refresh_display_power(runtime);
    if (display_item_json(runtime, display_index, body, capacity) >=
        capacity) {
        send_problem(fd, 500, "Internal Server Error",
                     "display_unserialisable",
                     "The display item did not fit its response buffer.");
        return;
    }
    idempotency_store(runtime, request, method, path, payload, 200, "OK",
                      "application/json", body);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_audio_card_patch)
{
    const char *card_id = path + strlen("/v1/audio/cards/");
    BlitAudioCard *card = find_audio_card_id(runtime, card_id);
    char card_configuration[1024];
    const char *card_cursor = json_key_cursor(payload, "configuration");
    BlitConfigProblem card_problem;

    if (*card_id == '\0' || card == NULL) {
        send_problem(fd, 404, "Not Found", "audio_card_not_found",
                     "The requested audio card does not exist.");
        return;
    }
    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;
    if (!if_match_revision(fd, request, card->revision))
        return;
    if (card_cursor == NULL ||
        !json_object_slice(card_cursor, card_configuration,
                           sizeof(card_configuration))) {
        send_problem(fd, 400, "Bad Request", "invalid_device_configuration",
                     "A card update carries its writable properties under configuration, as a JSON object.");
        return;
    }
    if (!apply_audio_card_configuration(runtime, card, card_configuration,
                                        &card_problem)) {
        send_problem(fd, card_problem.status, card_problem.title,
                     card_problem.code, card_problem.detail);
        return;
    }
    audio_card_item_json(runtime, card, body, capacity);
    idempotency_store(runtime, request, method, path, payload, 200, "OK",
                      "application/json", body);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_audio_device_patch)
{
    const char *audio_id = path + strlen("/v1/audio/");
    BlitAudioDevice *audio = find_audio_device_id(runtime, audio_id);
    char configuration[512];
    const char *configuration_cursor = json_key_cursor(payload,
                                                       "configuration");
    BlitConfigProblem problem;
    int requested_revision = 0;
    int has_requested_revision = json_key_cursor(payload,
                                                 "revision") != NULL;

    if (*audio_id == '\0' || audio == NULL) {
        send_problem(fd, 404, "Not Found", "audio_device_not_found",
                     "The requested audio device does not exist.");
        return;
    }
    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;
    if (has_requested_revision &&
        (!json_int(payload, "revision", &requested_revision) ||
         requested_revision < 0)) {
        send_problem(fd, 400, "Bad Request", "invalid_device_revision",
                     "revision must be a non-negative integer.");
        return;
    }
    if (has_requested_revision &&
        (unsigned long long)requested_revision != audio->revision) {
        send_revision_problem(fd, "revision_conflict",
                              "The audio device revision is no longer current.",
                              audio->revision);
        return;
    }
    if (!if_match_revision(fd, request, audio->revision))
        return;
    if (configuration_cursor == NULL ||
        !json_object_slice(configuration_cursor, configuration,
                           sizeof(configuration))) {
        send_problem(fd, 400, "Bad Request", "invalid_device_configuration",
                     "A device update carries its writable properties under configuration, as a JSON object.");
        return;
    }
    if (!apply_audio_device_configuration(runtime, audio, configuration,
                                          &problem)) {
        send_problem(fd, problem.status, problem.title, problem.code,
                     problem.detail);
        return;
    }
    settings_mark_dirty(runtime);
    if (audio_device_item_json(runtime, audio, body, capacity) >=
        capacity) {
        send_problem(fd, 500, "Internal Server Error",
                     "audio_device_unserialisable",
                     "The audio device item did not fit its response buffer.");
        return;
    }
    idempotency_store(runtime, request, method, path, payload, 200, "OK",
                      "application/json", body);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_input_device_patch)
{
    /* ADR 0064 stage 2: configuration is written per device, and
       `configuration` is the only writable part of an item. The
       concurrency rule is the one the rest of Blit already uses -- an
       optional `revision` in the body plus If-Match -- so a controller
       needs one idiom, not two. */
    const char *device_id = path + strlen("/v1/input/devices/");
    BlitInputDevice *device = find_input_device_id(runtime, device_id);
    char configuration[1024];
    const char *configuration_cursor = json_key_cursor(payload,
                                                       "configuration");
    BlitConfigProblem problem;
    int requested_revision = 0;
    int has_requested_revision = json_key_cursor(payload,
                                                 "revision") != NULL;

    if (*device_id == '\0' || device == NULL) {
        send_problem(fd, 404, "Not Found", "input_device_not_found",
                     "The requested input device does not exist.");
        return;
    }
    if (idempotency_replay(runtime, fd, request, method, path, payload))
        return;
    if (has_requested_revision &&
        (!json_int(payload, "revision", &requested_revision) ||
         requested_revision < 0)) {
        send_problem(fd, 400, "Bad Request", "invalid_device_revision",
                     "revision must be a non-negative integer.");
        return;
    }
    if (has_requested_revision &&
        (unsigned long long)requested_revision != device->revision) {
        send_revision_problem(fd, "revision_conflict",
                              "The input device revision is no longer current.",
                              device->revision);
        return;
    }
    if (!if_match_revision(fd, request, device->revision))
        return;
    if (configuration_cursor == NULL ||
        !json_object_slice(configuration_cursor, configuration,
                           sizeof(configuration))) {
        send_problem(fd, 400, "Bad Request", "invalid_device_configuration",
                     "A device update carries its writable properties under configuration, as a JSON object.");
        return;
    }
    if (!apply_input_device_configuration(runtime, device, configuration,
                                          &problem)) {
        send_problem(fd, problem.status, problem.title, problem.code,
                     problem.detail);
        return;
    }
    settings_mark_dirty(runtime);
    if (input_device_item_json(runtime, device, body, capacity) >=
        capacity) {
        send_problem(fd, 500, "Internal Server Error",
                     "input_device_unserialisable",
                     "The input device item did not fit its response buffer.");
        return;
    }
    idempotency_store(runtime, request, method, path, payload, 200, "OK",
                      "application/json", body);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_input_routes_get)
{
    input_routes_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_input_route_delete)
{
    const char *route_id = path + strlen("/v1/input/routes/");
    BlitInputRoute *route = find_input_route(runtime, route_id);
    if (*route_id == '\0' || route == NULL) {
        send_problem(fd, 404, "Not Found", "input_route_not_found",
                     "The requested input route does not exist.");
        return;
    }
    memset(route, 0, sizeof(*route));
    ++runtime->input_routes_revision;
    send_http(fd, 204, "No Content", "", "");
}

ROUTE_HANDLER(route_input_route_put)
{
    const char *route_id = path + strlen("/v1/input/routes/");
    char device_id[128];
    char target_session_id[128];
    int enabled;
    BlitInputRoute *route = find_input_route(runtime, route_id);
    BlitSession *target_session;
    int i;

    if (*route_id == '\0' || strlen(route_id) >= sizeof(device_id) ||
        !json_string(payload, "device_id", device_id, sizeof(device_id)) ||
        !json_string(payload, "target_session_id", target_session_id,
                     sizeof(target_session_id)) ||
        !json_bool(payload, "enabled", &enabled) ||
        (strcmp(device_id, "evdev-keyboard") != 0 &&
         strcmp(device_id, "evdev-pointer") != 0 &&
         strcmp(device_id, "evdev-gamepad") != 0) ||
        strncmp(target_session_id, "session-", 8) != 0 ||
        find_session_id(runtime,
            strtoull(target_session_id + 8, NULL, 10)) == NULL) {
        send_problem(fd, 400, "Bad Request", "invalid_input_route",
                     "A route requires a supported evdev device, a live session target, and enabled boolean.");
        return;
    }
    target_session = find_session_id(runtime,
        strtoull(target_session_id + 8, NULL, 10));
    if (target_session == NULL) {
        send_problem(fd, 400, "Bad Request", "invalid_input_route",
                     "An input route target session does not exist.");
        return;
    }
    refresh_session_state(runtime, target_session);
    if (enabled && strcmp(target_session->state, "running") != 0) {
        send_problem(fd, 409, "Conflict", "input_route_target_stopped",
                     "An enabled input route requires a live target session.");
        return;
    }
    if (route == NULL) {
        for (i = 0; i < 16; ++i)
            if (!runtime->input_routes[i].used) {
                route = &runtime->input_routes[i];
                memset(route, 0, sizeof(*route));
                route->used = 1;
                snprintf(route->id, sizeof(route->id), "%s", route_id);
                break;
            }
    }
    if (route == NULL) {
        send_problem(fd, 503, "Service Unavailable", "input_route_capacity",
                     "The input-route capacity has been reached.");
        return;
    }
    if (enabled) {
        for (i = 0; i < 16; ++i)
            if (runtime->input_routes[i].used &&
                &runtime->input_routes[i] != route &&
                runtime->input_routes[i].enabled &&
                strcmp(runtime->input_routes[i].device_id, device_id) == 0)
                runtime->input_routes[i].enabled = 0;
    }
    snprintf(route->device_id, sizeof(route->device_id), "%s", device_id);
    snprintf(route->target_session_id, sizeof(route->target_session_id),
             "%s", target_session_id);
    route->enabled = enabled;
    ++runtime->input_routes_revision;
    input_routes_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_effects)
{
    /* ADR 0186: read-only. Effects are kept in document.effects and
       written with the rest of the settings, not through a second door. */
    if (strcmp(method, "GET") != 0) {
        send_problem(fd, 405, "Method Not Allowed", "effects_read_only",
                     "Pane effects are set in document.effects with PUT /v1/settings; /v1/effects reports what each pane draws.");
        return;
    }
    effect_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_overlays)
{
    if (strcmp(method, "GET") == 0) {
        overlays_json(runtime, body, capacity);
        send_http(fd, 200, "OK", "application/json", body);
        return;
    }
    {
        int x;
        int y;
        int width;
        int height;
        int opacity;
        uint32_t color;
        char display_id[128];
        int i;
        BlitOverlay *overlay = NULL;

        if (!json_string(payload, "display_id", display_id,
                         sizeof(display_id)) ||
            !display_id_is_known(runtime, display_id) ||
            !json_int(payload, "x", &x) || !json_int(payload, "y", &y) ||
            !json_int(payload, "width", &width) || width < 1 || width > 4096 ||
            !json_int(payload, "height", &height) || height < 1 || height > 4096 ||
            !json_string(payload, "color", body, capacity) ||
            !parse_color(body, &color) ||
            !json_int(payload, "opacity", &opacity) ||
            opacity < 0 || opacity > 100) {
            send_problem(fd, 400, "Bad Request", "invalid_overlay",
                         "display_id, x, y, positive width/height, #RRGGBB color, and opacity 0..100 are required.");
            return;
        }
        for (i = 0; i < BLIT_MAX_OVERLAYS; ++i)
            if (!runtime->overlays[i].used) {
                overlay = &runtime->overlays[i];
                break;
            }
        if (overlay == NULL) {
            send_problem(fd, 503, "Service Unavailable",
                         "overlay_capacity",
                         "The overlay capacity has been reached.");
            return;
        }
        memset(overlay, 0, sizeof(*overlay));
        overlay->used = 1;
        overlay->id = runtime->next_overlay_id++;
        overlay->revision = 1;
        snprintf(overlay->display_id, sizeof(overlay->display_id), "%s",
                 display_id);
        overlay->x = x;
        overlay->y = y;
        overlay->width = width;
        overlay->height = height;
        overlay->color = color;
        overlay->opacity = opacity;
        for (i = 0; i < runtime->output_count; ++i)
            runtime->outputs[i].initialized = 0;
        runtime->render_pending = 1;
        overlay_json(overlay, body, capacity);
        send_http(fd, 201, "Created", "application/json", body);
        return;
    }
}

ROUTE_HANDLER(route_overlay_delete)
{
    /* The id exactly as create and list return it. This read the
       leading digits of the path, so `overlay-3` matched nothing and a
       client had to strip the prefix itself. */
    const char *requested = path + strlen("/v1/overlays/");
    int i;
    for (i = 0; i < BLIT_MAX_OVERLAYS; ++i) {
        char overlay_id[32];
        if (!runtime->overlays[i].used)
            continue;
        snprintf(overlay_id, sizeof(overlay_id), "overlay-%llu",
                 runtime->overlays[i].id);
        if (strcmp(requested, overlay_id) == 0) {
            memset(&runtime->overlays[i], 0, sizeof(runtime->overlays[i]));
            for (i = 0; i < runtime->output_count; ++i)
                runtime->outputs[i].initialized = 0;
            runtime->render_pending = 1;
            send_http(fd, 204, "No Content", "application/json", "");
            return;
        }
    }
    send_problem(fd, 404, "Not Found", "overlay_not_found",
                 "The requested overlay does not exist.");
}

ROUTE_HANDLER(route_fonts_icons)
{
    font_icons_response(fd, request, body, capacity);
}

ROUTE_HANDLER(route_fonts_sets)
{
    font_sets_response(runtime, fd, path + 14, body, capacity);
}

ROUTE_HANDLER(route_graphics_ledger)
{
    const char *since_value = strstr(path, "since=");
    const char *limit_value = strstr(path, "limit=");
    unsigned long long since = 0;
    int ledger_limit = 0;
    if (since_value != NULL)
        since = strtoull(since_value + strlen("since="), NULL, 10);
    if (limit_value != NULL) {
        long parsed = strtol(limit_value + strlen("limit="), NULL, 10);
        if (parsed > 0 && parsed <= INT_MAX)
            ledger_limit = (int)parsed;
    }
    graphics_ledger_json(runtime, body, capacity, since, ledger_limit);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_trace)
{
    char kind[64];
    const char *kind_value = strstr(path, "kind=");
    const char *limit_value = strstr(path, "limit=");
    size_t kind_length = 0;
    int trace_limit = BLIT_DEFAULT_TRACE_LIMIT;
    kind[0] = '\0';
    if (kind_value != NULL) {
        kind_value += strlen("kind=");
        while (kind_value[kind_length] != '\0' &&
               kind_value[kind_length] != '&' &&
               kind_length + 1 < sizeof(kind))
            ++kind_length;
        memcpy(kind, kind_value, kind_length);
        kind[kind_length] = '\0';
    }
    if (limit_value != NULL) {
        char *end = NULL;
        long parsed;
        limit_value += strlen("limit=");
        parsed = strtol(limit_value, &end, 10);
        if (end != limit_value && parsed > 0 && parsed <= INT_MAX)
            trace_limit = (int)parsed;
    }
    diagnostic_trace_json(runtime, body, capacity, kind,
                          trace_limit);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_displays)
{
    refresh_display_power(runtime);
    displays_json(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_input_keymap)
{
    input_keymap_response(fd, runtime, request, path, body, capacity);
}

ROUTE_HANDLER(route_audio_card)
{
    const char *card_id = path + strlen("/v1/audio/cards/");
    BlitAudioCard *card = find_audio_card_id(runtime, card_id);
    if (*card_id == '\0' || card == NULL) {
        send_problem(fd, 404, "Not Found", "audio_card_not_found",
                     "The requested audio card does not exist.");
        return;
    }
    audio_card_item_json(runtime, card, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_audio_device)
{
    const char *audio_id = path + strlen("/v1/audio/");
    BlitAudioDevice *audio = find_audio_device_id(runtime, audio_id);
    if (*audio_id == '\0' || audio == NULL) {
        send_problem(fd, 404, "Not Found", "audio_device_not_found",
                     "The requested audio device does not exist.");
        return;
    }
    if (audio_device_item_json(runtime, audio, body, capacity) >=
        capacity) {
        send_problem(fd, 500, "Internal Server Error",
                     "audio_device_unserialisable",
                     "The audio device item did not fit its response buffer.");
        return;
    }
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_display)
{
    const char *display_id = path + strlen("/v1/displays/");
    int index = display_index_by_id(runtime, display_id);
    if (*display_id == '\0' || index < 0) {
        send_problem(fd, 404, "Not Found", "display_not_found",
                     "The requested display does not exist.");
        return;
    }
    refresh_display_power(runtime);
    if (display_item_json(runtime, index, body, capacity) >=
        capacity) {
        send_problem(fd, 500, "Internal Server Error",
                     "display_unserialisable",
                     "The display item did not fit its response buffer.");
        return;
    }
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_input_device)
{
    const char *device_id = path + strlen("/v1/input/devices/");
    BlitInputDevice *device = find_input_device_id(runtime, device_id);
    if (*device_id == '\0' || device == NULL) {
        send_problem(fd, 404, "Not Found", "input_device_not_found",
                     "The requested input device does not exist.");
        return;
    }
    if (input_device_item_json(runtime, device, body, capacity) >=
        capacity) {
        send_problem(fd, 500, "Internal Server Error",
                     "input_device_unserialisable",
                     "The input device item did not fit its response buffer.");
        return;
    }
    send_http(fd, 200, "OK", "application/json", body);
}

ROUTE_HANDLER(route_keyboards)
{
    keyboards_response(fd, runtime, method, path, payload, body, capacity);
}

static void route_version_json(BlitRuntime *runtime, char *body, size_t capacity)
{
    (void)runtime;
    version_json(body, capacity);
}

static void route_console_json(BlitRuntime *runtime, char *body, size_t capacity)
{
    (void)runtime;
    blit_vt_json(body, capacity);
}

static void route_graphics_json(BlitRuntime *runtime, char *body, size_t capacity)
{
    (void)runtime;
    graphics_json(body, capacity);
}

/* GET /v1/health: whether Blit runs, and whether a display has failed. Nothing
   here moves with a person at the machine: no counts of frames or events, no
   power, brightness or revision, which /v1/displays has, and a display that
   sleeps, is switched off or unplugged is still listed, without a fault. */
static void route_health_json(BlitRuntime *runtime, char *body, size_t capacity)
{
    size_t used = 0;
    int i, k, faults = runtime->presentation_error[0] != '\0';   /* it did not start */
    for (i = 0; i < runtime->display_count; ++i)
        faults += blit_kms_output_failed(runtime->kms, i);
    json_appendf(body, capacity, &used, "{\"status\":\"%s\",\"uptime_ms\":%llu,\"displays\":[",
                 faults ? "degraded" : "ok",
                 (unsigned long long)((monotonic_us() - runtime->started_us) / 1000ULL));
    for (i = 0; i < runtime->displays_seen_count; ++i) {
        char name[256];
        int fault = 0;
        for (k = 0; k < runtime->display_count; ++k)
            if (strcmp(display_health_name(&runtime->displays[k]), runtime->displays_seen[i].name) == 0)
                fault |= blit_kms_output_failed(runtime->kms, k);
        json_escape(runtime->displays_seen[i].name, name, sizeof(name));
        json_appendf(body, capacity, &used,
                     "%s{\"name\":\"%s\",\"width\":%d,\"height\":%d,\"fault\":%s}", i ? "," : "",
                     name, runtime->displays_seen[i].width, runtime->displays_seen[i].height,
                     fault ? "true" : "false");
    }
    json_appendf(body, capacity, &used, "]}");
}

/* A route is a handler, or for a GET that only reports state the function
   that writes the document. {name} stands for one segment of the path. The
   first row that matches answers. Two kinds of row are not routes but a
   handler's own refusals: "*" is any other method, and {...} whatever is
   left of the path. */
enum {
    ROUTE_QUERY = 1,    /* takes a query string; elsewhere '?' is no match */
    /* ADR 0249: the look-only key opens this route; it opens no other. Only a
       GET whose answer says nothing of what is on the screen, what is typed or
       when, or what runs. */
    ROUTE_LOOK = 2
};
typedef void (*BlitRouteHandler)(int fd, BlitRuntime *runtime, BlitHttpClient *client,
                                 const char *request, const char *method, const char *path,
                                 const char *payload, char *body, size_t capacity);
typedef void (*BlitRouteDocument)(BlitRuntime *runtime, char *body, size_t capacity);
typedef struct {
    const char *method, *path;
    int flags;
    BlitRouteHandler handler;
    BlitRouteDocument document;
} BlitRoute;

static const BlitRoute blit_routes[] = {
    /* Server */
    {"GET", "/v1/server", 0, NULL, (BlitRouteDocument)server_json},
    {"GET", "/v1/version", ROUTE_LOOK, NULL, route_version_json},
    {"GET", "/v1/health", ROUTE_LOOK, NULL, route_health_json},
    /* Control */
    {"POST", "/v1/control/restart", 0, route_restart, NULL},
    {"POST", "/v1/control/shutdown", 0, route_shutdown, NULL},
    {"GET", "/v1/control/shutdown-key", 0, route_shutdown_key, NULL},
    {"PUT", "/v1/control/shutdown-key", 0, route_shutdown_key, NULL},
    /* Read as it arrives, before a whole request is (service_http_client). */
    {"PUT", "/v1/control/update", 0, NULL, NULL},
    {"POST", "/v1/control/update/cancel", 0, route_update_cancel, NULL},
    {"POST", "/v1/control/update/reset", 0, route_update_reset, NULL},
    {"GET", "/v1/control/update/status", 0, NULL, (BlitRouteDocument)update_status_json},
    {"GET", "/v1/login", 0, route_login, NULL},
    {"POST", "/v1/login", 0, route_login, NULL},
    {"DELETE", "/v1/login", 0, route_login, NULL},
    /* Settings */
    {"GET", "/v1/settings", 0, NULL, settings_json},
    {"PUT", "/v1/settings", 0, route_settings_change, NULL},
    {"DELETE", "/v1/settings", 0, route_settings_change, NULL},
    /* Displays */
    {"GET", "/v1/auxiliary-displays", 0, route_auxiliary_get, NULL},
    {"POST", "/v1/auxiliary-displays/apply", 0, route_auxiliary_apply, NULL},
    {"GET", "/v1/displays", 0, route_displays, NULL},
    {"GET", "/v1/displays/{display_id}", 0, route_display, NULL},
    {"PATCH", "/v1/displays/{display_id}", 0, route_display_patch, NULL},
    {"GET", "/v1/effects", 0, route_effects, NULL},
    {"*", "/v1/effects", 0, route_effects, NULL},
    {"GET", "/v1/overlays", 0, route_overlays, NULL},
    {"POST", "/v1/overlays", 0, route_overlays, NULL},
    {"DELETE", "/v1/overlays/{overlay_id}", 0, route_overlay_delete, NULL},
    {"GET", "/v1/topology", 0, NULL, (BlitRouteDocument)topology_json},
    {"PUT", "/v1/topology", 0, route_topology_put, NULL},
    /* Fonts */
    {"GET", "/v1/fonts", 0, NULL, (BlitRouteDocument)fonts_json},
    {"PUT", "/v1/fonts", 0, route_fonts_put, NULL},
    {"GET", "/v1/fonts/glyphs", 0, route_glyphs, NULL},
    {"POST", "/v1/fonts/glyphs/rescan", 0, route_glyphs_rescan, NULL},
    /* The two PUTs are streamed to the store (glyph_upload_begin). */
    {"PUT", "/v1/fonts/glyphs/system/{set_id}", 0, route_glyphs, NULL},
    {"DELETE", "/v1/fonts/glyphs/system/{set_id}", 0, route_glyphs, NULL},
    {"GET", "/v1/fonts/glyphs/system/{set_id}/licence", 0, route_glyphs, NULL},
    {"PUT", "/v1/fonts/glyphs/users/{uid}/{set_id}", 0, route_glyphs, NULL},
    {"DELETE", "/v1/fonts/glyphs/users/{uid}/{set_id}", 0, route_glyphs, NULL},
    {"GET", "/v1/fonts/glyphs/users/{uid}/{set_id}/licence", 0, route_glyphs, NULL},
    {"GET", "/v1/fonts/icons", 0, route_fonts_icons, NULL},
    {"GET", "/v1/fonts/sets", ROUTE_QUERY, route_fonts_sets, NULL},
    {"GET", "/v1/fonts/sets/{set_id}", ROUTE_QUERY, route_fonts_sets, NULL},
    {"GET", "/v1/fonts/sets/{set_id}/{name}", ROUTE_QUERY, route_fonts_sets, NULL},
    /* Whatever else is under these two is malformed, in one fixed answer
       (ADR 0243, ADR 0245), not an unknown route. */
    {"GET", "/v1/fonts/sets/{...}", ROUTE_QUERY, route_fonts_sets, NULL},
    {"*", "/v1/fonts/glyphs/rescan", 0, route_glyphs_rescan, NULL},
    {"*", "/v1/fonts/glyphs/{...}", ROUTE_QUERY, route_glyphs, NULL},
    /* Audio */
    {"GET", "/v1/audio", 0, NULL, audio_devices_json},
    {"GET", "/v1/audio/cards", 0, NULL, audio_cards_json},
    {"GET", "/v1/audio/cards/{card_id}", 0, route_audio_card, NULL},
    {"PATCH", "/v1/audio/cards/{card_id}", 0, route_audio_card_patch, NULL},
    {"GET", "/v1/audio/{device_id}", 0, route_audio_device, NULL},
    {"PATCH", "/v1/audio/{device_id}", 0, route_audio_device_patch, NULL},
    /* Input */
    {"POST", "/v1/input/arabizi/convert", 0, route_arabizi_convert, NULL},
    /* The runtime's table, never a scan: 32 opens on the loop took 3.46 s
       (ADR 0064, issue #16). */
    {"GET", "/v1/input/devices", 0, NULL, (BlitRouteDocument)input_devices_json},
    {"GET", "/v1/input/devices/{device_id}", 0, route_input_device, NULL},
    {"PATCH", "/v1/input/devices/{device_id}", 0, route_input_device_patch, NULL},
    {"POST", "/v1/input/inject", 0, route_input_inject, NULL},
    {"GET", "/v1/input/keyboards", 0, route_keyboards, NULL},
    {"PUT", "/v1/input/keyboards", 0, route_keyboards, NULL},
    {"GET", "/v1/input/keyboards/available", ROUTE_QUERY, route_keyboards, NULL},
    {"GET", "/v1/input/keymap", ROUTE_QUERY, route_input_keymap, NULL},
    {"GET", "/v1/input/routes", 0, route_input_routes_get, NULL},
    {"PUT", "/v1/input/routes/{route_id}", 0, route_input_route_put, NULL},
    {"DELETE", "/v1/input/routes/{route_id}", 0, route_input_route_delete, NULL},
    /* Sessions */
    {"GET", "/v1/terminal-sessions", 0, route_sessions_get, NULL},
    {"POST", "/v1/terminal-sessions", 0, route_sessions_post, NULL},
    {"GET", "/v1/terminal-sessions/{session_id}", 0, route_session, NULL},
    {"PATCH", "/v1/terminal-sessions/{session_id}", 0, route_session, NULL},
    {"DELETE", "/v1/terminal-sessions/{session_id}", 0, route_session, NULL},
    {"DELETE", "/v1/terminal-sessions/{session_id}/graphics", 0, route_session_graphics, NULL},
    {"POST", "/v1/terminal-sessions/{session_id}/hibr-owner", 0, route_session_hibr_owner, NULL},
    {"POST", "/v1/terminal-sessions/{session_id}/input", 0, route_session_input, NULL},
    {"GET", "/v1/terminal-sessions/{session_id}/output-capture", 0, route_session_capture, NULL},
    {"POST", "/v1/terminal-sessions/{session_id}/output-capture", 0, route_session_capture, NULL},
    {"DELETE", "/v1/terminal-sessions/{session_id}/output-capture", 0, route_session_capture, NULL},
    {"*", "/v1/terminal-sessions/{session_id}/output-capture", 0, route_session_capture, NULL},
    /* Surfaces */
    {"POST", "/v1/frames", 0, route_frames, NULL},
    {"GET", "/v1/graphics", 0, NULL, route_graphics_json},
    {"GET", "/v1/surfaces/{surface_id}/cells", 0, route_surface_cells, NULL},
    {"PUT", "/v1/surfaces/{surface_id}/cells", 0, route_surface_cells, NULL},
    {"GET", "/v1/surfaces/{surface_id}/scrollback", 0, route_scrollback, NULL},
    {"PATCH", "/v1/surfaces/{surface_id}/scrollback", 0, route_scrollback, NULL},
    {"GET", "/v1/surfaces/{surface_id}/summary", 0, route_surface_summary, NULL},
    /* Stream */
    {"GET", "/v1/stream", ROUTE_QUERY, route_stream, NULL},
    /* Diagnostics */
    {"GET", "/v1/diagnostics", 0, NULL, (BlitRouteDocument)diagnostics_json},
    {"GET", "/v1/diagnostics/console", 0, NULL, route_console_json},
    {"GET", "/v1/diagnostics/graphics-ledger", ROUTE_QUERY, route_graphics_ledger, NULL},
    {"GET", "/v1/diagnostics/observation", 0, NULL, observation_json},
    {"GET", "/v1/diagnostics/processes", 0, NULL, (BlitRouteDocument)diagnostic_processes_json},
    {"GET", "/v1/diagnostics/runtime", 0, NULL, runtime_diagnostics_json},
    {"GET", "/v1/diagnostics/screenshots/{display_id}", ROUTE_QUERY, route_screenshot, NULL},
    {"GET", "/v1/diagnostics/trace", ROUTE_QUERY, route_trace, NULL},
};

static int route_matches(const BlitRoute *route, const char *path)
{
    const char *want = route->path;
    while (*want) {
        if (*want == '{') {
            const char *start = path;
            if (want[1] == '.') return 1;
            while (*path && *path != '/' && !(*path == '?' && (route->flags & ROUTE_QUERY))) ++path;
            if (path == start) return 0;
            want = strchr(want, '}') + 1;
        } else if (*want++ != *path++) {
            return 0;
        }
    }
    return *path == '\0' || (*path == '?' && (route->flags & ROUTE_QUERY));
}

/* At most BLIT_LOOK_LOG_LINES a second, the rest counted into the next one: a
   holder of the key cannot push Blit's other messages out of the journal. */
#define BLIT_LOOK_LOG_LINES 20
static void look_log(const char *from, const char *what, const char *how)
{
    static uint64_t second;
    static unsigned lines, hushed;
    uint64_t now = monotonic_us() / 1000000ULL;
    if (now != second) {
        second = now;
        lines = 0;
        if (hushed) fprintf(stderr, "blit: look-only key: %u more calls in the seconds before\n", hushed);
        hushed = 0;
    }
    if (++lines > BLIT_LOOK_LOG_LINES) ++hushed;
    else fprintf(stderr, "blit: look-only key from %s: %s %s\n", from, what, how);
}

/* ADR 0249: a request with the look-only key. It is answered from the routes
   marked ROUTE_LOOK and refused everywhere else, whatever is there; each is
   logged, which the full key's are not. The line names the route
   from the table, never the request's own text. */
static void look_request(int fd, BlitRuntime *runtime, BlitHttpClient *client,
                         const char *request, const char *method, const char *path,
                         char *body, size_t capacity)
{
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    char from[INET_ADDRSTRLEN] = "unknown";
    const BlitRoute *route;
    if (getpeername(fd, (struct sockaddr *)&peer, &length) == 0 && peer.sin_family == AF_INET)
        inet_ntop(AF_INET, &peer.sin_addr, from, sizeof(from));
    for (route = blit_routes; route < blit_routes + sizeof(blit_routes) / sizeof(blit_routes[0]); ++route)
        if (strcmp(route->method, method) == 0 && route_matches(route, path)) break;
    if (route == blit_routes + sizeof(blit_routes) / sizeof(blit_routes[0]))
        route = NULL;
    if (route == NULL || !(route->flags & ROUTE_LOOK) || strcmp(method, "GET") != 0) {
        look_log(from, route != NULL ? route->path : "a call that does not exist", "refused");
        send_problem(fd, 403, "Forbidden", "look_only_key",
                     "This key can only look: it opens the calls the API description marks x-look-only-key.");
        return;
    }
    look_log(from, route->path, "answered");
    if (route->handler != NULL) {
        route->handler(fd, runtime, client, request, method, path, "", body, capacity);
        return;
    }
    route->document(runtime, body, capacity);
    send_http(fd, 200, "OK", "application/json", body);
}

#endif
