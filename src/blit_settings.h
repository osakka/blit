#ifndef BLIT_SETTINGS_H
#define BLIT_SETTINGS_H

/* The settings document: read, merged, applied, written; effects and animation.
   Part of blit_server.c (ADR 0248). */

/* ADR 0067. Blit's own settings, written through the API.
 *
 * Until this, a device's configuration lived only in memory: ADR 0064 said so
 * deliberately and deferred the decision. Issue #63 then measured what a
 * release costs -- the unit stops and starts -- so every pointer speed,
 * keyboard layout and default audio device was lost on every update, and the
 * stated recovery ("a controller re-applies what it wants") assumed a control
 * panel that is running, authenticated, and there before anybody touches the
 * machine. At boot none of that holds.
 *
 * The document is keyed by the stable id ADR 0064 derives from what a device
 * reports about itself, and a stored configuration is replayed through
 * `apply_input_device_configuration` -- the same code a PATCH goes through --
 * so a restored setting cannot be validated differently from a live one.
 */

/* The slice of `document` stored for `id` under `section`, or NULL. */
static int settings_member(const char *document, const char *section,
                           const char *id, char *out, size_t capacity)
{
    const char *cursor = json_key_cursor(document, section);
    char key[BLIT_INPUT_ID_CAPACITY];

    if (cursor == NULL)
        return 0;
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor != '{')
        return 0;
    ++cursor;
    while ((cursor = json_next_member(cursor, key, sizeof(key), out,
                                      capacity)) != NULL)
        if (strcmp(key, id) == 0)
            return out[0] == '{';
    return 0;
}

/* A device's configuration as the document stores it, which is exactly the
   object a PATCH would carry -- that equality is what lets the loader replay
   it rather than reimplement it. Only what differs from the default is
   written, so a device nobody has configured contributes nothing and the
   document stays readable.

   A route is deliberately absent: it names a session-N target, and a session
   id does not survive a restart any more than an input-node id does (ADR
   0067). Restoring one would point a device at a session that is gone, or at
   a different session that happened to be given the same number. */
static size_t settings_input_configuration(const BlitInputDevice *device,
                                           char *out, size_t capacity)
{
    size_t used = 0;
    int first = 1;

    out[0] = '\0';
    json_appendf(out, capacity, &used, "{");
    if (!device->enabled) {
        json_appendf(out, capacity, &used, "\"enabled\":false");
        first = 0;
    }
    if (device->sensitivity_percent != BLIT_INPUT_SENSITIVITY_DEFAULT) {
        json_appendf(out, capacity, &used, "%s\"sensitivity_percent\":%d",
                     first ? "" : ",", device->sensitivity_percent);
        first = 0;
    }
    if (device->natural_scroll) {
        json_appendf(out, capacity, &used, "%s\"natural_scroll\":true",
                     first ? "" : ",");
        first = 0;
    }
    if (device->button_count > 0) {
        int i;
        json_appendf(out, capacity, &used, "%s\"buttons\":{",
                     first ? "" : ",");
        first = 0;
        for (i = 0; i < device->button_count; ++i)
            json_appendf(out, capacity, &used, "%s\"%u\":\"%s\"",
                         i == 0 ? "" : ",",
                         (unsigned)device->button_codes[i],
                         input_pointer_button_name(
                             (int)device->button_targets[i]));
        json_appendf(out, capacity, &used, "}");
    }
    if (device->scroll_step > BLIT_INPUT_SCROLL_STEP_DEFAULT) {
        json_appendf(out, capacity, &used, "%s\"scroll_step\":%d",
                     first ? "" : ",", device->scroll_step);
        first = 0;
    }
    if (device->tap_to_click) {
        json_appendf(out, capacity, &used, "%s\"tap_to_click\":true",
                     first ? "" : ",");
        first = 0;
    }
    if (device->tap_drag_off) {
        json_appendf(out, capacity, &used, "%s\"tap_and_drag\":false",
                     first ? "" : ",");
        first = 0;
    }
    if (device->dwt_off) {
        json_appendf(out, capacity, &used, "%s\"disable_while_typing\":false",
                     first ? "" : ",");
        first = 0;
    }
    if (device->acceleration_adaptive) {
        json_appendf(out, capacity, &used,
                     "%s\"acceleration\":{\"profile\":\"adaptive\"}",
                     first ? "" : ",");
        first = 0;
    }
    if (device->middle_button_emulation_enabled ||
        device->middle_button_window_ms != BLIT_MIDDLE_BUTTON_WINDOW_DEFAULT) {
        json_appendf(out, capacity, &used,
                     "%s\"middle_button_emulation\":{\"enabled\":%s,"
                     "\"window_ms\":%d}", first ? "" : ",",
                     device->middle_button_emulation_enabled ? "true" :
                         "false",
                     device->middle_button_window_ms);
        first = 0;
    }
    if (device->deadzone_percent > 0) {
        json_appendf(out, capacity, &used, "%s\"deadzone_percent\":%d",
                     first ? "" : ",", device->deadzone_percent);
        first = 0;
    }
    if (device->invert_axis_count > 0) {
        int i;
        json_appendf(out, capacity, &used, "%s\"invert_axes\":[",
                     first ? "" : ",");
        first = 0;
        for (i = 0; i < device->invert_axis_count; ++i)
            json_appendf(out, capacity, &used, "%s%u", i == 0 ? "" : ",",
                         (unsigned)device->invert_axes[i]);
        json_appendf(out, capacity, &used, "]");
    }
    if (device->repeat_configured) {
        json_appendf(out, capacity, &used,
                     "%s\"repeat_delay_ms\":%d,\"repeat_rate_hz\":%d",
                     first ? "" : ",", device->repeat_delay_ms,
                     input_repeat_rate_for_period(device->repeat_period_ms));
        first = 0;
    }
    if (device->caps_lock_boot >= 0) {
        json_appendf(out, capacity, &used, "%s\"caps_lock_boot\":%s",
                     first ? "" : ",",
                     device->caps_lock_boot ? "true" : "false");
        first = 0;
    }
    if (device->num_lock_boot >= 0) {
        json_appendf(out, capacity, &used, "%s\"num_lock_boot\":%s",
                     first ? "" : ",",
                     device->num_lock_boot ? "true" : "false");
        first = 0;
    }
    if (device->modifier_count > 0) {
        int i;
        json_appendf(out, capacity, &used, "%s\"modifiers\":{",
                     first ? "" : ",");
        first = 0;
        for (i = 0; i < device->modifier_count; ++i)
            json_appendf(out, capacity, &used, "%s\"%u\":\"%s\"",
                         i == 0 ? "" : ",",
                         (unsigned)device->modifier_codes[i],
                         input_modifier_role_name(
                             (int)device->modifier_roles[i]));
        json_appendf(out, capacity, &used, "}");
    }
    json_appendf(out, capacity, &used, "}");
    return first ? 0 : used;
}

static size_t settings_audio_configuration(const BlitAudioDevice *audio,
                                           char *out, size_t capacity)
{
    size_t used = 0;

    out[0] = '\0';
    if (!audio->is_default)
        return 0;
    json_appendf(out, capacity, &used, "{\"default\":true}");
    return used;
}

/* The members of `fresh`, then any member of `stored` that `fresh` does not
   name. Two things need this, and they are the same thing seen twice.

   A stored property that was refused -- a pointer property on a device the
   kernel now reports as a keyboard -- is not in the live configuration, so
   regenerating the document from the live state alone would delete it on the
   next save. ADR 0067 says it lies dormant and applies again when the device
   reads the way it did, and "dormant until something else is written" is not
   that.

   The same merge is what keeps a newer release's property alive when an older
   one writes the document: it does not recognise the key, so it would drop
   it, and a downgrade would quietly eat settings. */
static size_t settings_merge_object(const BlitInputDevice *device,
                                    const char *fresh, const char *stored,
                                    char *out, size_t capacity)
{
    size_t used = 0;
    char key[64];
    static char value[8192];
    const char *cursor;
    int first = 1;

    out[0] = '\0';
    json_appendf(out, capacity, &used, "{");
    cursor = fresh != NULL ? fresh : "{}";
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor == '{') {
        ++cursor;
        while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                          sizeof(value))) != NULL) {
            json_appendf(out, capacity, &used, "%s\"%s\":%s",
                         first ? "" : ",", key, value);
            first = 0;
        }
    }
    if (stored == NULL || stored[0] == '\0') {
        json_appendf(out, capacity, &used, "}");
        return first ? 0 : used;
    }
    cursor = stored;
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor == '{') {
        char probe[72];
        ++cursor;
        while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                          sizeof(value))) != NULL) {
            snprintf(probe, sizeof(probe), "\"%s\"", key);
            if (fresh != NULL && strstr(fresh, probe) != NULL)
                continue;
            /* A property this live device owns and no longer serialises has
               returned to its default. Copying its old value back made a
               successful reset last only until restart (issue #75). Unknown
               properties and known-but-inapplicable properties still carry
               the downgrade/dormancy rule ADR 0067 requires. */
            if (input_device_property_applicability(device, key) == 1)
                continue;
            json_appendf(out, capacity, &used, "%s\"%s\":%s",
                         first ? "" : ",", key, value);
            first = 0;
        }
    }
    json_appendf(out, capacity, &used, "}");
    return first ? 0 : used;
}

/* Everything the document holds for a class that is not a device Blit can see
   right now, copied across from the document being replaced. An unplugged
   device keeps its settings, which is the whole point of an id derived from
   the device rather than from its node -- and a device that has not been
   attached at all since boot has to keep them too, or the first save after a
   restart would quietly delete every entry for hardware that happens to be
   unplugged today. */
/* Issue #69. A display's stored key is its connector name, the physical
   port (`DP-1`), and its `name` only where it has none (issue #103: native
   KMS names a display after its DRM object id, "KMS connector 93"). ADR
   0064's stability test is what is being applied here -- stage 1 refused
   to persist against `input-node-<n>` because the kernel reassigns node
   numbers, and `display-<n>` is the kernel's too, its connector's object id. */
static const char *display_settings_key(const BlitDisplay *display)
{
    return display->connector[0] != '\0' ? display->connector : display->name;
}

/* A live display answers to its connector key and to its name, the key
   documents before 0.3.27 used, so a save drops an entry under the old key:
   it was read as this display's, and is now written under the new one. */
static int find_display_name(const BlitRuntime *runtime, const char *name)
{
    int i;

    for (i = 0; i < runtime->display_count; ++i)
        if (strcmp(display_settings_key(&runtime->displays[i]), name) == 0 ||
            strcmp(runtime->displays[i].name, name) == 0)
            return i;
    return -1;
}

/* The stored entry for a display: under its connector key, else under the
   name it had before (read, and migrated on the next save). */
static int settings_display_member(const BlitRuntime *runtime,
                                   const BlitDisplay *display,
                                   char *configuration, size_t capacity)
{
    return settings_member(runtime->settings_document, "displays",
                           display_settings_key(display), configuration,
                           capacity) ||
        settings_member(runtime->settings_document, "displays",
                        display->name, configuration, capacity);
}

static void settings_copy_unseen(BlitRuntime *runtime, const char *section,
                                 int kind, char *out, size_t capacity,
                                 size_t *used, int *first)
{
    const char *cursor = json_key_cursor(runtime->settings_document, section);
    char key[BLIT_INPUT_ID_CAPACITY];
    char value[8192];

    if (cursor == NULL)
        return;
    while (*cursor != '\0' && *cursor != '{')
        ++cursor;
    if (*cursor != '{')
        return;
    ++cursor;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        if (value[0] != '{')
            continue;
        /* A stored entry whose subject is live has already been written from
           that subject, including the case where it is live and now carries
           nothing, which is how a setting gets cleared rather than
           accumulating. */
        if (kind == BLIT_SETTINGS_INPUT ?
                find_input_device_id(runtime, key) != NULL :
            kind == BLIT_SETTINGS_AUDIO ?
                find_audio_device_id(runtime, key) != NULL :
                find_display_name(runtime, key) >= 0)
            continue;
        json_appendf(out, capacity, used, "%s\"%s\":%s",
                     *first ? "" : ",", key, value);
        *first = 0;
    }
}

/* A glyph_system_dirs entry: an absolute path of at most 255 octets of
   a-z, A-Z, 0-9, '/', '.', '_' and '-', no "..", no empty component; so it
   is written into JSON and the log as it is. */
static int glyph_system_dir_valid(const char *path)
{
    size_t n = strlen(path), i;
    if (n < 2 || n > 255 || path[0] != '/' || strstr(path, "..") || strstr(path, "//")) return 0;
    for (i = 0; i < n; ++i)
        if (!((path[i] >= 'a' && path[i] <= 'z') || (path[i] >= 'A' && path[i] <= 'Z') ||
              (path[i] >= '0' && path[i] <= '9') || path[i] == '/' || path[i] == '.' ||
              path[i] == '_' || path[i] == '-'))
            return 0;
    return 1;
}

/* glyph_system_dirs when the document is silent: BLIT_GLYPH_SYSTEM_DIRS
   (for gates: colon-separated, empty for none), else the default. */
static void glyph_system_dirs_default(BlitRuntime *runtime)
{
    const char *env = getenv("BLIT_GLYPH_SYSTEM_DIRS");
    runtime->glyph_system_dir_count = 0;
    runtime->glyph_system_dirs_configured = 0;
    if (env == NULL) {
        snprintf(runtime->glyph_system_dirs[0], sizeof(runtime->glyph_system_dirs[0]), "%s",
                 BLIT_GLYPH_SYSTEM_DIRS_DEFAULT);
        runtime->glyph_system_dir_count = 1;
        return;
    }
    while (*env && runtime->glyph_system_dir_count < BLIT_GLYPH_SYSTEM_DIRS_MAX) {
        const char *colon = strchr(env, ':');
        size_t n = colon ? (size_t)(colon - env) : strlen(env);
        char path[256];
        if (n > 0 && n < sizeof(path)) {
            memcpy(path, env, n);
            path[n] = '\0';
            if (glyph_system_dir_valid(path))
                snprintf(runtime->glyph_system_dirs[runtime->glyph_system_dir_count++],
                         sizeof(runtime->glyph_system_dirs[0]), "%s", path);
        }
        env = colon ? colon + 1 : env + n;
    }
}

static void settings_copy_unseen_server(BlitRuntime *runtime, char *out,
                                        size_t capacity, size_t *used,
                                        int *first)
{
    static const char *const known[] = {
        "render_interval_ms", "pane_layout", "display_backend",
        "kms_async_pageflip", "expect_desktop", "shutdown_key", "kms_compositor",
        "kms_frame_timing", "effects_animation_hz", "restart_after_update",
        "graphics_session_budget_mib", "graphics_server_budget_mib",
        "graphics_texture_budget_mib", "glyph_user_quota", "glyph_system_dirs"
    };
    const char *cursor = json_key_cursor(runtime->settings_document, "server");
    char key[64];
    char value[2048];
    int i;

    if (cursor == NULL)
        return;
    while (*cursor != '\0' && *cursor != '{') ++cursor;
    if (*cursor != '{') return;
    ++cursor;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        for (i = 0; i < (int)(sizeof(known) / sizeof(known[0])); ++i)
            if (strcmp(key, known[i]) == 0)
                break;
        if (i == (int)(sizeof(known) / sizeof(known[0]))) {
            json_appendf(out, capacity, used, "%s\"%s\":%s",
                         *first ? "" : ",", key, value);
            *first = 0;
        }
    }
}

typedef struct {
    int present;
    int enabled;
    int fallback_wait;
    char pane_id[128];
} BlitLoginPolicy;

/* One reader for boot, replacement validation, serialization and reporting.
   Only direct members count: nested device enabled flags are not login policy. */
static int settings_login_policy(const BlitRuntime *runtime,
                                  const char *document, BlitLoginPolicy *policy)
{
    const char *cursor;
    char key[128];
    static char value[BLIT_SETTINGS_CAPACITY];
    char login[1024];
    unsigned seen = 0;

    memset(policy, 0, sizeof(*policy));
    policy->enabled = runtime->boot_login_enabled;
    snprintf(policy->pane_id, sizeof(policy->pane_id), "%s",
             runtime->boot_login_pane_id);
    if (document == NULL || document[0] == '\0')
        return 1;
    cursor = document;
    while (*cursor && *cursor != '{') ++cursor;
    if (*cursor++ != '{') return 0;
    login[0] = '\0';
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        if (strcmp(key, "login") != 0) continue;
        if (policy->present || value[0] != '{' || strlen(value) >= sizeof(login))
            return 0;
        policy->present = 1;
        snprintf(login, sizeof(login), "%s", value);
    }
    if (!policy->present) return 1;
    cursor = login + 1;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        unsigned bit;
        size_t value_length = strlen(value);
        while (value_length > 0 &&
               (value[value_length - 1] == ' ' || value[value_length - 1] == '\n' ||
                value[value_length - 1] == '\r' || value[value_length - 1] == '\t'))
            value[--value_length] = '\0';
        if (strcmp(key, "enabled") == 0) {
            bit = 1;
            if (strcmp(value, "true") == 0) policy->enabled = 1;
            else if (strcmp(value, "false") == 0) policy->enabled = 0;
            else return 0;
        } else if (strcmp(key, "preferred_pane_id") == 0) {
            size_t length = 0;
            const char *end;
            bit = 2;
            policy->pane_id[0] = '\0';
            if (strcmp(value, "null") != 0) {
                size_t i;
                if (value[0] != '"') return 0;
                end = json_unescape(value + 1, policy->pane_id,
                                     sizeof(policy->pane_id), &length);
                if (end == NULL || *end != '\0' || length == 0) return 0;
                for (i = 0; i < length; ++i) {
                    unsigned char c = policy->pane_id[i];
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                          c == '.' || c == ':')) return 0;
                }
            }
        } else if (strcmp(key, "fallback") == 0) {
            bit = 4;
            if (strcmp(value, "\"wait\"") == 0) policy->fallback_wait = 1;
            else if (strcmp(value, "\"first_available\"") == 0)
                policy->fallback_wait = 0;
            else return 0;
        } else return 0;
        if (seen & bit) return 0;
        seen |= bit;
    }
    return 1;
}

/* Saved auxiliary intent is deliberately declarative. The stable connector
   name and one-based pane ordinal survive enumeration changes; transient
   display/pane IDs and native placement are derived when the session starts.
   This validator does not enact intent or read/write another configuration. */
static int settings_auxiliary_policy_parse(const char *document,
                                           BlitAuxiliaryBinding *bindings,
                                           int *binding_count)
{
    char value[8192], array[8192], object[512], key[128], member[256];
    char outputs[16][64];
    int ordinals[16], count = 0, found = 0;
    int named_in_document;
    const char *cursor = document, *items, *end;
    if (binding_count != NULL) *binding_count = 0;
    if (document == NULL || document[0] == '\0') return 1;
    named_in_document = strstr(document, "\"auxiliary_displays\"") != NULL;
    while (*cursor && *cursor != '{') ++cursor;
    if (*cursor++ != '{') return 0;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        if (strcmp(key, "auxiliary_displays") != 0) continue;
        if (found++ || value[0] != '[' || strlen(value) >= sizeof(array))
            return 0;
        snprintf(array, sizeof(array), "%s", value);
    }
    if (!found) return !named_in_document;
    items = array + 1;
    while (*items == ' ' || *items == '\t' || *items == '\n' || *items == '\r') ++items;
    if (*items == ']') return items[1] == '\0';
    for (;;) {
        char output[64] = "";
        long ordinal = 0;
        unsigned seen = 0;
        size_t output_length = 0;
        int j;
        if (*items != '{' || count >= 16 ||
            !json_object_slice(items, object, sizeof(object))) return 0;
        end = items + strlen(object);
        cursor = object + 1;
        for (;;) {
            const char *next;
            while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r') ++cursor;
            if (*cursor != '"' || (next = json_next_member(cursor, key, sizeof(key), member,
                                                          sizeof(member))) == NULL) return 0;
            cursor = next;
            if (strcmp(key, "output") == 0) {
                const char *decoded;
                size_t i;
                if ((seen & 1u) || member[0] != '"') return 0;
                decoded = json_unescape(member + 1, output, sizeof(output),
                                        &output_length);
                if (decoded == NULL || *decoded != '\0' || output_length == 0 ||
                    output_length > 63) return 0;
                for (i = 0; i < output_length; ++i) {
                    unsigned char c = (unsigned char)output[i];
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                          c == '.' || c == ':')) return 0;
                }
                seen |= 1u;
            } else if (strcmp(key, "pane_ordinal") == 0) {
                char *number_end;
                size_t number_length;
                if (seen & 2u) return 0;
                number_length = strlen(member);
                while (number_length > 0 &&
                       (member[number_length - 1] == ' ' ||
                        member[number_length - 1] == '\t' ||
                        member[number_length - 1] == '\n' ||
                        member[number_length - 1] == '\r'))
                    member[--number_length] = '\0';
                errno = 0;
                if (member[0] < '0' || member[0] > '9') return 0;
                if (member[0] == '0' && member[1] != '\0') return 0;
                {
                    size_t k;
                    for (k = 0; k < number_length; ++k)
                        if (member[k] < '0' || member[k] > '9') return 0;
                }
                ordinal = strtol(member, &number_end, 10);
                if (errno || number_end == member || *number_end != '\0' ||
                    ordinal < 1 || ordinal > BLIT_MAX_PANES) return 0;
                seen |= 2u;
            } else return 0;
            while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r') ++cursor;
            if (*cursor == '}') break;
            if (*cursor++ != ',') return 0;
        }
        if (seen != 3u) return 0;
        for (j = 0; j < count; ++j)
            if (ordinals[j] == ordinal && strcmp(outputs[j], output) == 0)
                return 0;
        snprintf(outputs[count], sizeof(outputs[count]), "%s", output);
        ordinals[count] = (int)ordinal;
        if (bindings != NULL) {
            memset(&bindings[count], 0, sizeof(bindings[count]));
            snprintf(bindings[count].output, sizeof(bindings[count].output), "%s", output);
            bindings[count].pane_ordinal = (int)ordinal;
        }
        ++count;
        if (binding_count != NULL) *binding_count = count;
        items = end;
        while (*items == ' ' || *items == '\t' || *items == '\n' || *items == '\r') ++items;
        if (*items == ']') return items[1] == '\0';
        if (*items++ != ',') return 0;
        while (*items == ' ' || *items == '\t' || *items == '\n' || *items == '\r') ++items;
    }
}

static int settings_auxiliary_policy_valid(const char *document)
{
    return settings_auxiliary_policy_parse(document, NULL, NULL);
}

/* ADR 0186. document.effects names effects per pane, by output name and pane
   ordinal:  {"DP-1": {"1": {"corners": {"radius_px": 24},
                             "scanlines": {"intensity": 40}}}}
   Strict: an unknown output character, ordinal, effect or parameter, a
   repeated one, or a value out of range makes the section invalid. An absent
   section is no effects. Effect names and bounds come from blit_effects.h;
   a minimum is below 0 only for a control with a neutral middle (ADR 0207:
   brightness, contrast). */
static int effects_range(const char *text, int minimum, int maximum, int *out)
{
    char *end;
    long number;
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r') ++text;
    if ((*text < '0' || *text > '9') &&
        (minimum >= 0 || *text != '-' || text[1] < '0' || text[1] > '9')) return 0;
    number = strtol(text, &end, 10);
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') ++end;
    if (*end != '\0' || number < minimum || number > maximum) return 0;
    *out = (int)number;
    return 1;
}

static int effects_integer(const char *text, int maximum, int *out)
{
    return effects_range(text, 0, maximum, out);
}

/* A JSON boolean: 1 true, 0 false, -1 anything else. */
static int effects_boolean(const char *text)
{
    int value;
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r') ++text;
    if (strncmp(text, "true", 4) == 0) { value = 1; text += 4; }
    else if (strncmp(text, "false", 5) == 0) { value = 0; text += 5; }
    else return -1;
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r') ++text;
    return *text ? -1 : value;
}

/* document.effects: {"enabled": bool, "<output>": {"<ordinal>": {"enabled":
   bool, "<effect>": {"<param>": N}}}}. Both switches default to on; off
   keeps the values and draws nothing (`all_disabled`, entry.disabled). */
static int settings_effects_parse(const char *document, BlitPaneEffects *table,
                                  int *table_count, int *all_disabled)
{
    static char section[BLIT_SETTINGS_CAPACITY], panes[16384], effects[4096];
    char key[128], ordinal_key[16], name[64], member[512], parameter[64], number[64];
    const char *cursor = document, *outputs, *pane_cursor, *effect_cursor, *param_cursor;
    int count = 0, found = 0, master_seen = 0;
    if (table_count != NULL) *table_count = 0;
    if (all_disabled != NULL) *all_disabled = 0;
    if (document == NULL || document[0] == '\0') return 1;
    while (*cursor && *cursor != '{') ++cursor;
    if (*cursor++ != '{') return 0;
    while ((cursor = json_next_member(cursor, key, sizeof(key), section,
                                      sizeof(section))) != NULL) {
        if (strcmp(key, "effects") != 0) continue;
        if (found++ || section[0] != '{') return 0;
        break;
    }
    if (!found) return 1;
    outputs = section;
    while ((outputs = json_next_member(outputs, key, sizeof(key), panes,
                                       sizeof(panes))) != NULL) {
        size_t i, length = strlen(key);
        int j;
        if (strcmp(key, "enabled") == 0) {
            int on = effects_boolean(panes);
            if (on < 0 || master_seen++) return 0;
            if (all_disabled != NULL) *all_disabled = !on;
            continue;
        }
        if (length == 0 || length > 63 || panes[0] != '{') return 0;
        for (i = 0; i < length; ++i) {
            unsigned char c = (unsigned char)key[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                  c == '.' || c == ':')) return 0;
        }
        pane_cursor = panes;
        while ((pane_cursor = json_next_member(pane_cursor, ordinal_key,
                                               sizeof(ordinal_key), effects,
                                               sizeof(effects))) != NULL) {
            BlitPaneEffects entry;
            int ordinal;
            unsigned seen = 0;
            if (!effects_integer(ordinal_key, BLIT_MAX_PANES, &ordinal) ||
                ordinal < 1 || ordinal_key[0] == '0' || effects[0] != '{' ||
                count >= BLIT_MAX_PANES) return 0;
            for (j = 0; j < count; ++j)
                if (table[j].ordinal == ordinal &&
                    strcmp(table[j].output, key) == 0) return 0;
            memset(&entry, 0, sizeof(entry));
            snprintf(entry.output, sizeof(entry.output), "%s", key);
            entry.ordinal = ordinal;
            effect_cursor = effects;
            while ((effect_cursor = json_next_member(effect_cursor, name, sizeof(name),
                                                     member, sizeof(member))) != NULL) {
                int id, params = 0;
                if (strcmp(name, "enabled") == 0) {
                    int on = effects_boolean(member);
                    if (on < 0 || (seen & (1u << BLIT_EFFECT_COUNT))) return 0;
                    seen |= 1u << BLIT_EFFECT_COUNT;
                    entry.disabled = !on;
                    continue;
                }
                for (id = 0; id < BLIT_EFFECT_COUNT; ++id)
                    if (strcmp(name, blit_effect_specs[id].name) == 0) break;
                if (id == BLIT_EFFECT_COUNT || (seen & (1u << id)) || member[0] != '{')
                    return 0;
                seen |= 1u << id;
                param_cursor = member;
                while ((param_cursor = json_next_member(param_cursor, parameter,
                                                        sizeof(parameter), number,
                                                        sizeof(number))) != NULL) {
                    if (params++ || strcmp(parameter, blit_effect_specs[id].param) != 0 ||
                        !effects_range(number, blit_effect_specs[id].minimum,
                                       blit_effect_specs[id].maximum,
                                       &entry.set.value[id])) return 0;
                }
                if (params != 1) return 0;
            }
            table[count++] = entry;
        }
    }
    if (table_count != NULL) *table_count = count;
    return 1;
}

static int settings_effects_valid(const char *document)
{
    static BlitPaneEffects table[BLIT_MAX_PANES];
    int count, all_disabled;
    return settings_effects_parse(document, table, &count, &all_disabled);
}

/* Apply document.effects. A change repaints every output in full, since an
   effect covers pixels no cell damage names. */
static void settings_apply_effects(BlitRuntime *runtime)
{
    BlitPaneEffects table[BLIT_MAX_PANES];
    int count = 0, i, all_disabled = 0;
    memset(table, 0, sizeof(table));
    if (!settings_effects_parse(runtime->settings_document, table, &count, &all_disabled)) {
        diagnostic_log(runtime, "warning", "invalid_settings_effects",
                       "Stored pane effects are invalid; no effects are applied until they are corrected through the settings API.");
        count = 0;
        all_disabled = 0;
        memset(table, 0, sizeof(table));
    }
    if (count == runtime->pane_effect_count &&
        all_disabled == runtime->effects_disabled &&
        memcmp(table, runtime->pane_effects, sizeof(table)) == 0)
        return;
    memcpy(runtime->pane_effects, table, sizeof(table));
    runtime->pane_effect_count = count;
    runtime->effects_disabled = all_disabled;
    ++runtime->effects_revision;
    for (i = 0; i < runtime->output_count; ++i)
        runtime->outputs[i].initialized = 0;
    runtime->render_pending = 1;
}

/* The pane's output name and ordinal, as document.effects keys them. */
static int pane_effects_key(const BlitRuntime *runtime, const BlitPane *pane,
                            const char **output, int *ordinal)
{
    const char *dash = strrchr(pane->id, '-');
    unsigned long long display = 0;
    int i;
    if (dash == NULL || strncmp(pane->display_id, "display-", 8) != 0) return 0;
    display = strtoull(pane->display_id + 8, NULL, 10);
    *ordinal = atoi(dash + 1);
    for (i = 0; i < runtime->display_count; ++i)
        if (runtime->displays[i].id == display && runtime->displays[i].connector[0]) {
            *output = runtime->displays[i].connector;
            return *ordinal > 0;
        }
    return 0;
}

static BlitEffectSet pane_effect_set(const BlitRuntime *runtime, const BlitPane *pane)
{
    BlitEffectSet none;
    const char *output;
    int ordinal, i;
    memset(&none, 0, sizeof(none));
    if (pane == NULL || !pane_effects_key(runtime, pane, &output, &ordinal)) return none;
    /* Switched off, everywhere or for this pane: no effects at all, so the
       compositors take exactly the path of a pane that never had any. */
    if (runtime->effects_disabled) return none;
    for (i = 0; i < runtime->pane_effect_count; ++i)
        if (runtime->pane_effects[i].ordinal == ordinal &&
            strcmp(runtime->pane_effects[i].output, output) == 0)
            return runtime->pane_effects[i].disabled ? none : runtime->pane_effects[i].set;
    return none;
}

/* Whether a pane's own switch is on (its values may still be all zero). */
static int pane_effects_switched_on(const BlitRuntime *runtime, const BlitPane *pane)
{
    const char *output;
    int ordinal, i;
    if (pane == NULL || !pane_effects_key(runtime, pane, &output, &ordinal)) return 1;
    for (i = 0; i < runtime->pane_effect_count; ++i)
        if (runtime->pane_effects[i].ordinal == ordinal &&
            strcmp(runtime->pane_effects[i].output, output) == 0)
            return !runtime->pane_effects[i].disabled;
    return 1;
}

/* ADR 0187: why a pane's presentation effects are not drawn, or "" when
   they are -- only the GLES compositor with highp floats draws them. */
static const char *pane_presentation_unavailable(const BlitRuntime *runtime,
                                                 const BlitPane *pane)
{
    int index = display_index_for_id(runtime, pane->display_id);
    if (runtime->kms == NULL || index < 0) return "cpu compositor";
    return blit_kms_presentation_unavailable(runtime->kms, index);
}

/* ADR 0208: why a pane's burn-in is not drawn, or "" when it is. */
static const char *pane_burn_in_unavailable(const BlitRuntime *runtime,
                                            const BlitPane *pane)
{
    int index = display_index_for_id(runtime, pane->display_id);
    if (runtime->kms == NULL || index < 0) return "cpu compositor";
    return blit_kms_burn_in_unavailable(runtime->kms, index);
}

/* ADR 0188: whether an output's frame clock should run -- a pane of it has
   an animated effect it can draw, and the output is presenting: the display
   powered (DPMS on, or never read), its KMS output presenting, and Blit
   holding the VT. Anything else, and no tick, no frame, no cost.
   ADR 0208: burn-in is not animated, but while its last frame left light
   to fade, the output is, and only until that light is gone. */
static int output_animated(const BlitRuntime *runtime, int output_index)
{
    char display_id[64];
    int display_index, i;
    if (runtime->kms == NULL || !blit_vt_active()) return 0;
    display_index = display_index_for_output(runtime, output_index);
    if (display_index < 0 ||
        (runtime->displays[display_index].power_state != -1 &&
         runtime->displays[display_index].power_state != 0) ||
        !blit_kms_output_presenting(runtime->kms, display_index))
        return 0;
    if (blit_kms_burn_in_fading(runtime->kms, display_index)) return 1;
    snprintf(display_id, sizeof(display_id), "display-%llu",
             runtime->outputs[output_index].display_id);
    for (i = 0; i < runtime->pane_count; ++i) {
        const BlitPane *pane = &runtime->panes[i];
        BlitEffectSet set;
        if (strcmp(pane->display_id, display_id) != 0) continue;
        set = pane_effect_set(runtime, pane);
        if (blit_effect_set_animated(&set) &&
            pane_presentation_unavailable(runtime, pane)[0] == '\0')
            return 1;
    }
    return 0;
}

/* ADR 0188: the refresh an animated output shows, in Hz, or 0 when it is
   not known: the mode's (output_refresh_hz), refined by the measured one
   only when they agree, as kms_aligned_due reads it -- a source whose
   vblank numbers do not count vblanks measures its own present rate, and
   the frame clock would then chase its own ticks. With no mode, the
   measured one alone. */
static double output_shown_refresh_hz(const BlitRuntime *runtime, int output_index)
{
    BlitKmsDisplayInfo info;
    int display = display_index_for_output(runtime, output_index);
    double mode;

    if (runtime->kms == NULL || display < 0)
        return 0.0;
    mode = output_refresh_hz(runtime, output_index);
    if (blit_kms_display_info(runtime->kms, display, &info) != 0)
        return mode >= 1.0 ? mode : 0.0;
    if (mode < 1.0)
        return info.observed_refresh_hz >= 1.0 ? info.observed_refresh_hz : 0.0;
    if (info.observed_refresh_hz > mode * 0.98 && info.observed_refresh_hz < mode * 1.02)
        return info.observed_refresh_hz;
    return mode;
}

/* ADR 0188: the one place an output's animation rate is decided, and the
   period its ticks keep. A tick lands every Nth vblank, so the rate is the
   refresh divided by a whole N: "auto" (0, the default) is N = 1, the
   output's refresh; a number is a ceiling, met by the smallest N that does
   not exceed it, N = ceil(refresh / requested) -- 50 on 60 Hz is 30, 120 on
   144 Hz is 72 -- so the rate reported is the rate the display keeps. N is
   taken from the refresh in whole Hz, so a measured 60.02 Hz is not
   "faster than 60" and halved. A refresh not known reads as 60. The period
   (period_us, when asked) is N refreshes of the measured refresh. */
#define BLIT_ANIMATION_FALLBACK_HZ 60
static int output_animation_hz(const BlitRuntime *runtime, int output_index,
                               uint64_t *period_us)
{
    double refresh = output_shown_refresh_hz(runtime, output_index);
    int display_hz, vblanks = 1;

    if (refresh < 1.0)
        refresh = BLIT_ANIMATION_FALLBACK_HZ;
    display_hz = (int)(refresh + 0.5);
    if (runtime->effects_animation_hz > 0 && runtime->effects_animation_hz < display_hz)
        vblanks = (display_hz + runtime->effects_animation_hz - 1) /
                  runtime->effects_animation_hz;
    if (period_us != NULL)
        *period_us = (uint64_t)((double)vblanks * 1000000.0 / refresh);
    return (int)(refresh / vblanks + 0.5);
}

/* The frame clock: an animated output is made due every Nth vblank, at
   output_animation_hz.
   It owns its own cadence -- render_pending stays 0 between ticks, so the
   loop does not present every refresh -- and the present goes through the
   usual schedule, aligned to the vblank.

   A tick only fills a gap. Real frames (video, a window moving) carry the
   new phase themselves, since it is read from the clock each frame. Ticks
   at arbitrary moments added flips beside them: on the owner's machine,
   with video playing, 42 presents a second instead of 14 and late flips
   up from under one a second to four or five, delaying real frames and the
   pointer. So an output is ticked only when it has presented nothing for a
   whole period, and never inside a quiet window or a Hibr frame barrier,
   where real content is on its way. */

/* An animation frame is Blit's own to schedule, so it is put just after a
   vblank, with the whole refresh to compose in: ticking at whatever moment
   the period came round drifted through the last milliseconds before each
   vblank, too late for the flip to make it (0.3.14's submit_phase_ms: every
   late flip on the owner's machine was submitted in the last 3-4 ms). The
   nearest vblank to `target` keeps the configured rate. */
#define BLIT_ANIMATION_AFTER_VBLANK_US 500ULL
/* The point BLIT_ANIMATION_AFTER_VBLANK_US after the vblank nearest
   `target`, given one vblank time and the refresh period; never at or
   before `now`. */
static uint64_t vblank_aligned_time(uint64_t target, uint64_t now,
                                    uint64_t vblank_us, uint64_t period_us)
{
    long long period = (long long)period_us;
    long long vblank = (long long)vblank_us + (long long)BLIT_ANIMATION_AFTER_VBLANK_US;
    long long steps;
    uint64_t aligned;

    if (period <= 0 || vblank_us == 0)
        return target;
    if ((long long)target >= vblank)
        steps = ((long long)target - vblank + period / 2) / period;
    else
        steps = -((vblank - (long long)target + period / 2) / period);
    aligned = (uint64_t)(vblank + steps * period);
    while (aligned <= now)
        aligned += (uint64_t)period;
    return aligned;
}

static uint64_t animation_after_vblank(BlitRuntime *runtime, int output,
                                       uint64_t target, uint64_t now)
{
    BlitKmsDisplayInfo info;
    int display = display_index_for_output(runtime, output);
    double refresh = output_shown_refresh_hz(runtime, output);

    if (display < 0 || blit_kms_display_info(runtime->kms, display, &info) != 0)
        return target;
    if (refresh < 1.0)
        return target;
    return vblank_aligned_time(target, now, info.vblank_timestamp_us,
                               (uint64_t)(1000000.0 / refresh));
}

/* ADR 0234: the shake eased toward its target; the pointer redrawn when
   its size steps, as a pointer-only change. At rest, nothing but an idle
   check: the art at the largest size is built in a quiet moment (nothing
   to render for a second), so the first shake finds it ready. */
static void pointer_shake_tick(BlitRuntime *runtime, uint64_t now)
{
    int base = runtime->pointer_art.config.size;
    int before = blit_shake_size(&runtime->shake, base);
    int active = blit_shake_tick(&runtime->shake, now, &runtime->shake_config, base);
    if (blit_shake_size(&runtime->shake, base) != before) {
        ++runtime->diagnostic_pointer_shake_sizes;
        update_pointer_shape(runtime);
        mark_pointer_dirty_outputs(runtime, runtime->pointer_output, runtime->pointer_output);
        runtime->render_pending = 1;
    }
    runtime->shake_next_us = active ? now + 8000 : 0;
    if (runtime->render_pending || active) {
        runtime->shake_quiet_since_us = now;
    } else if (runtime->shake_config.enabled && now - runtime->shake_quiet_since_us > 1000000ULL &&
               runtime->pointer_art.revision) {
        BlitPointerConfig config = runtime->pointer_shown_art.revision ?
            runtime->pointer_shown_art.config : runtime->pointer_art.config;
        config.size = runtime->pointer_art.config.size;
        (void)pointer_shake_master(runtime, &config);
        runtime->shake_quiet_since_us = now;
    }
}

/* ADR 0235: the art the display draws -- the shown art, or for the busy
   pointer, the shown art with its spokes dimmed for the phase now. */
static int pointer_spinning(const BlitRuntime *runtime)
{
    return runtime->pointer_shown_art.revision && !runtime->pointer_hidden &&
        runtime->pointer_shown_art.config.shape == BLIT_POINTER_SHAPE_BUSY;
}

static int pointer_spin_phase_at(const BlitRuntime *runtime, uint64_t now)
{
    uint64_t step = (uint64_t)(runtime->busy_spin_ms > 0 ? runtime->busy_spin_ms : 1000) * 1000ULL /
        BLIT_POINTER_PHASES;
    return (int)((now / step) % BLIT_POINTER_PHASES);
}

static void pointer_art_present(BlitRuntime *runtime)
{
    const BlitPointerArt *art = &runtime->pointer_shown_art;
    if (pointer_spinning(runtime)) {
        int phase = runtime->pointer_spin_phase >= 0 ? runtime->pointer_spin_phase :
            pointer_spin_phase_at(runtime, monotonic_us());
        blit_pointer_spin(&runtime->pointer_spun_art, &runtime->pointer_shown_art, phase);
        runtime->pointer_spin_phase = phase;
        ++runtime->diagnostic_pointer_spin_frames;
        art = &runtime->pointer_spun_art;
    }
    if (runtime->kms)
        blit_kms_set_pointer_art(runtime->kms, art);
}

/* The busy pointer's step: the next phase drawn when it is due, and the
   loop woken for the one after, only while the busy pointer is shown. */
static void pointer_spin_tick(BlitRuntime *runtime, uint64_t now)
{
    uint64_t step;
    int phase;
    if (!pointer_spinning(runtime) || !runtime->pointer_valid) {
        runtime->spin_next_us = 0;
        if (runtime->pointer_spin_phase >= 0 && !pointer_spinning(runtime))
            runtime->pointer_spin_phase = -1;
        return;
    }
    step = (uint64_t)(runtime->busy_spin_ms > 0 ? runtime->busy_spin_ms : 1000) * 1000ULL /
        BLIT_POINTER_PHASES;
    phase = pointer_spin_phase_at(runtime, now);
    if (phase != runtime->pointer_spin_phase) {
        runtime->pointer_spin_phase = phase;
        pointer_art_present(runtime);
        mark_pointer_dirty_outputs(runtime, runtime->pointer_output, runtime->pointer_output);
        runtime->render_pending = 1;
    }
    runtime->spin_next_us = (now / step + 1) * step;
}

static void effects_animation_tick(BlitRuntime *runtime, uint64_t now)
{
    int i;
    for (i = 0; i < runtime->output_count && i < BLIT_MAX_DISPLAYS; ++i) {
        uint32_t bit = 1U << i;
        uint64_t period;
        if (!output_animated(runtime, i)) {
            runtime->animation_next_us[i] = 0;
            runtime->animation_due &= ~bit;
            continue;
        }
        if (runtime->animation_next_us[i] != 0 && now < runtime->animation_next_us[i])
            continue;
        output_animation_hz(runtime, i, &period);
        /* Three quarters of a period: a tick put on a vblank comes round a
           little under a period after the frame the last tick presented,
           and that frame is not a real one flowing. */
        if (now - runtime->output_presented_us[i] < period * 3 / 4 ||
            now < runtime->terminal_frame_quiet_until_us ||
            (hibr_frame_barrier_held(runtime, now) & bit)) {
            /* Real frames are flowing, or about to: look again a period
               after the last one. */
            runtime->animation_next_us[i] = runtime->output_presented_us[i] + period;
            if (runtime->animation_next_us[i] <= now) runtime->animation_next_us[i] = now + period / 4;
            continue;
        }
        runtime->animation_due |= bit;
        /* The animation frame is wanted now. With nothing else waiting, the
           output was idle until this moment, so a deadline left over from
           its last frame is not one this frame missed: a 30 Hz effect on a
           60 Hz monitor counted every frame as a missed deadline. */
        if (!runtime->render_pending || runtime->render_next_us[i] > now)
            runtime->render_next_us[i] = now;
        runtime->render_pending = 1;
        runtime->animation_next_us[i] = animation_after_vblank(runtime, i, now + period, now);
    }
}

/* GET /v1/effects: what each live pane draws now. They are set through
   document.effects (PUT /v1/settings), the one place they are kept. */
static void effect_json(BlitRuntime *runtime, char *body, size_t capacity)
{
    size_t used = 0;
    int i, id;
    json_appendf(body, capacity, &used, "{\"revision\":%llu,\"enabled\":%s,\"available\":[",
                 runtime->effects_revision, runtime->effects_disabled ? "false" : "true");
    for (id = 0; id < BLIT_EFFECT_COUNT; ++id)
        json_appendf(body, capacity, &used,
                     "%s{\"name\":\"%s\",\"title\":\"%s\",\"parameter\":\"%s\","
                     "\"minimum\":%d,\"maximum\":%d,\"class\":\"%s\",\"animated\":%s}",
                     id ? "," : "", blit_effect_specs[id].name, blit_effect_specs[id].title,
                     blit_effect_specs[id].param, blit_effect_specs[id].minimum,
                     blit_effect_specs[id].maximum,
                     blit_effect_specs[id].effect_class == BLIT_EFFECT_PRESENTATION ?
                     "presentation" : "local",
                     blit_effect_specs[id].animated ? "true" : "false");
    json_appendf(body, capacity, &used, "],\"panes\":[");
    for (i = 0; i < runtime->pane_count; ++i) {
        const BlitPane *pane = &runtime->panes[i];
        BlitEffectSet set = pane_effect_set(runtime, pane);
        const char *output = "";
        int ordinal = 0, first = 1;
        pane_effects_key(runtime, pane, &output, &ordinal);
        json_appendf(body, capacity, &used,
                     "%s{\"pane_id\":\"%s\",\"display_id\":\"%s\",\"output\":\"%s\","
                     "\"pane_ordinal\":%d,\"enabled\":%s,\"has_view\":%s,\"effects\":{",
                     i ? "," : "", pane->id, pane->display_id, output, ordinal,
                     pane_effects_switched_on(runtime, pane) ? "true" : "false",
                     /* No session draws here: its effects have nothing to
                        draw on, though they are kept for when one does. */
                     pane_surface_id(runtime, pane) != NULL ? "true" : "false");
        for (id = 0; id < BLIT_EFFECT_COUNT; ++id) {
            int value = set.value[id];
            if (value == 0) continue;
            if (id == BLIT_EFFECT_CORNERS)
                value = blit_effect_corner_radius(&set, pane->pixel_region_width,
                                                  pane->pixel_region_height);
            json_appendf(body, capacity, &used, "%s\"%s\":{\"%s\":%d}", first ? "" : ",",
                         blit_effect_specs[id].name, blit_effect_specs[id].param, value);
            first = 0;
        }
        json_appendf(body, capacity, &used, "}");
        /* Saved presentation effects this pane cannot draw: kept, and said. */
        {
            const char *presentation = pane_presentation_unavailable(runtime, pane);
            first = 1;
            json_appendf(body, capacity, &used, ",\"unavailable\":{");
            for (id = 0; id < BLIT_EFFECT_COUNT; ++id) {
                const char *reason = id == BLIT_EFFECT_BURN_IN ?
                    pane_burn_in_unavailable(runtime, pane) : presentation;
                if (!reason[0] || set.value[id] == 0 ||
                    blit_effect_specs[id].effect_class != BLIT_EFFECT_PRESENTATION)
                    continue;
                json_appendf(body, capacity, &used, "%s\"%s\":\"%s\"", first ? "" : ",",
                             blit_effect_specs[id].name, reason);
                first = 0;
            }
            json_appendf(body, capacity, &used, "}}");
        }
    }
    json_appendf(body, capacity, &used, "],\"configure\":\"PUT /v1/settings document.effects\"}");
}

#include "blit_display_layout.h"
#include "blit_client_name.h"
#include "blit_auxiliary_controller.h"

static void login_policy_json(const BlitLoginPolicy *policy, char *out,
                              size_t capacity)
{
    char pane[256];
    char pane_value[300];
    json_escape(policy->pane_id, pane, sizeof(pane));
    if (pane[0]) snprintf(pane_value, sizeof(pane_value), "\"%s\"", pane);
    else snprintf(pane_value, sizeof(pane_value), "null");
    snprintf(out, capacity,
             "{\"enabled\":%s,\"preferred_pane_id\":%s,\"fallback\":\"%s\"}",
             policy->enabled ? "true" : "false", pane_value,
             policy->fallback_wait ? "wait" : "first_available");
}

static void settings_apply_login_at_boot(BlitRuntime *runtime)
{
    BlitLoginPolicy policy;
    if (!settings_login_policy(runtime, runtime->settings_document, &policy)) {
        diagnostic_log(runtime, "warning", "invalid_settings_login",
                       "Stored login policy invalid; boot defaults retained.");
        return;
    }
    runtime->login_enabled = policy.enabled;
    runtime->login_fallback_wait = policy.fallback_wait;
    snprintf(runtime->login_preferred_pane_id,
             sizeof(runtime->login_preferred_pane_id), "%s", policy.pane_id);
    runtime->login_pane_id[0] = '\0';
}

/* Preserve unrecognized top-level extensions too, not just unknown device
   properties. They remain opaque; preserving a field does not implement it. */
static void settings_copy_extensions(BlitRuntime *runtime, char *out,
                                     size_t capacity, size_t *used)
{
    const char *cursor = runtime->settings_document;
    static const char *const owned[] = {"version", "revision", "input_devices",
        "audio_devices", "displays", "font", "server", "login", "keyboards"};
    static char value[BLIT_SETTINGS_CAPACITY];
    char key[128];
    int i;
    while (*cursor && *cursor != '{') ++cursor;
    if (*cursor != '{') return;
    ++cursor;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                      sizeof(value))) != NULL) {
        for (i = 0; i < (int)(sizeof(owned) / sizeof(owned[0])); ++i)
            if (strcmp(key, owned[i]) == 0) break;
        if (i == (int)(sizeof(owned) / sizeof(owned[0])))
            json_appendf(out, capacity, used, ",\"%s\":%s", key, value);
    }
}

/* The document as it should be on disk right now. */
static size_t settings_build(BlitRuntime *runtime, char *out, size_t capacity,
                             unsigned long long revision)
{
    size_t used = 0;
    int first;
    int i;

    out[0] = '\0';
    /* The revision is in the document, not only in memory. Every other
       revision in Blit is per-process and ADR 0064 made a restart observable
       through them deliberately -- but this one is the If-Match a controller
       writes the whole document against, and a counter that restarted at zero
       would make a stale write from before the restart match by accident. */
    json_appendf(out, capacity, &used,
                 "{\"version\":1,\"revision\":%llu,\"input_devices\":{",
                 revision);
    first = 1;
    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i) {
        BlitInputDevice *device = &runtime->input_devices[i];
        char live[8192];
        static char stored[8192];
        static char configuration[8192];
        if (!device->used)
            continue;
        /* An `input-node-<basename>` id says in itself that it is not stable
           (ADR 0064): it is what a device that reports no identity gets, and
           it is derived from a node number the kernel reassigns. Persisting
           against it would restore one device's settings onto whatever took
           its place, so it is not persisted at all -- and the item says so
           rather than leaving a controller to discover it. */
        if (strncmp(device->id, "input-node-", 11) == 0)
            continue;
        settings_input_configuration(device, live, sizeof(live));
        if (!settings_member(runtime->settings_document, "input_devices",
                             device->id, stored, sizeof(stored)))
            stored[0] = '\0';
        if (settings_merge_object(device,
                                  live[0] != '\0' ? live : NULL, stored,
                                  configuration,
                                  sizeof(configuration)) == 0)
            continue;
        json_appendf(out, capacity, &used, "%s\"%s\":%s",
                     first ? "" : ",", device->id, configuration);
        first = 0;
    }
    settings_copy_unseen(runtime, "input_devices", BLIT_SETTINGS_INPUT, out,
                         capacity, &used, &first);
    json_appendf(out, capacity, &used, "},\"audio_devices\":{");
    first = 1;
    for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i) {
        BlitAudioDevice *audio = &runtime->audio_devices[i];
        char configuration[128];
        if (!audio->used)
            continue;
        if (settings_audio_configuration(audio, configuration,
                                         sizeof(configuration)) == 0)
            continue;
        json_appendf(out, capacity, &used, "%s\"%s\":%s",
                     first ? "" : ",", audio->id, configuration);
        first = 0;
    }
    settings_copy_unseen(runtime, "audio_devices", BLIT_SETTINGS_AUDIO, out,
                         capacity, &used, &first);
    /* Of a live display only its zoom is persisted (ADR 0204), under its
       connector name (display_settings_key) and only when it is not 100: rotation went with SDL
       (ADR 0184); power is not, because startup's modeset turns the panel
       on and a stored `off` would be a dark boot; brightness is not,
       because systemd-backlight already restores it and two restorers
       fight. A live display's old entry is replaced by this one; one for a
       display not attached now is kept for when it returns. */
    json_appendf(out, capacity, &used, "},\"displays\":{");
    first = 1;
    for (i = 0; i < runtime->display_count; ++i) {
        char name[256];
        if (runtime->displays[i].zoom <= 100 && runtime->displays[i].mode_kept[0] == '\0')
            continue;
        json_escape(display_settings_key(&runtime->displays[i]), name,
                    sizeof(name));
        /* Gitea #60: a kept mode, never one on trial. */
        json_appendf(out, capacity, &used, "%s\"%s\":{", first ? "" : ",", name);
        if (runtime->displays[i].zoom > 100)
            json_appendf(out, capacity, &used, "\"zoom\":%d%s", runtime->displays[i].zoom,
                         runtime->displays[i].mode_kept[0] ? "," : "");
        if (runtime->displays[i].mode_kept[0])
            json_appendf(out, capacity, &used, "\"mode\":\"%s\"", runtime->displays[i].mode_kept);
        json_appendf(out, capacity, &used, "}");
        first = 0;
    }
    settings_copy_unseen(runtime, "displays", BLIT_SETTINGS_DISPLAY, out,
                         capacity, &used, &first);
    json_appendf(out, capacity, &used, "},\"font\":{");
    first = 1;
    if (runtime->font_configured) {
        const char *font_id = blit_font_profile_for_path(runtime->font.path);
        json_appendf(out, capacity, &used, "\"font_id\":\"%s\",",
                     font_id != NULL ? font_id : "");
        if (runtime->font_size_px > 0)
            json_appendf(out, capacity, &used, "\"size_px\":%d", runtime->font_size_px);
        else
            json_appendf(out, capacity, &used, "\"scale\":%.1f", font_scale_value(runtime));
        json_appendf(out, capacity, &used, ",\"hinting\":\"%s\"",
                     font_hinting_names[runtime->font_hinting]);
        first = 0;
    }
    json_appendf(out, capacity, &used, "},\"server\":{");
    first = 1;
    if (runtime->render_interval_configured) {
        json_appendf(out, capacity, &used,
                     "\"render_interval_ms\":%d",
                     runtime->render_interval_ms);
        first = 0;
    }
    if (runtime->pane_layout_configured) {
        json_appendf(out, capacity, &used, "%s\"pane_layout\":\"%dx%d\"",
                     first ? "" : ",", runtime->pane_columns,
                     runtime->pane_rows);
        first = 0;
    }
    if (runtime->display_backend_configured) {
        json_appendf(out, capacity, &used, "%s\"display_backend\":\"kms\"",
                     first ? "" : ",");
        first = 0;
    }
    if (runtime->kms_compositor_configured) {
        json_appendf(out, capacity, &used, "%s\"kms_compositor\":\"%s\"",
                     first ? "" : ",", runtime->kms_compositor_gles ? "gles" : "cpu");
        first = 0;
    }
    if (runtime->kms_frame_timing_configured) {
        json_appendf(out, capacity, &used, "%s\"kms_frame_timing\":\"%s\"",
                     first ? "" : ",", runtime->kms_frame_timing_immediate ? "immediate" : "late");
        first = 0;
    }
    if (runtime->effects_animation_hz_configured) {
        if (runtime->effects_animation_hz > 0)
            json_appendf(out, capacity, &used, "%s\"effects_animation_hz\":%d",
                         first ? "" : ",", runtime->effects_animation_hz);
        else
            json_appendf(out, capacity, &used, "%s\"effects_animation_hz\":\"auto\"",
                         first ? "" : ",");
        first = 0;
    }
    if (runtime->glyph_user_quota_configured) {
        json_appendf(out, capacity, &used, "%s\"glyph_user_quota\":%lu",
                     first ? "" : ",", runtime->glyph_user_quota);
        first = 0;
    }
    if (runtime->glyph_system_dirs_configured) {
        int d;
        json_appendf(out, capacity, &used, "%s\"glyph_system_dirs\":[", first ? "" : ",");
        for (d = 0; d < runtime->glyph_system_dir_count; ++d)
            json_appendf(out, capacity, &used, "%s\"%s\"", d ? "," : "", runtime->glyph_system_dirs[d]);
        json_appendf(out, capacity, &used, "]");
        first = 0;
    }
    /* ADR 0226: the picture budgets, in MiB, when the document sets them. */
    {
        static const char *const names[] = {
            "graphics_session_budget_mib", "graphics_server_budget_mib",
            "graphics_texture_budget_mib"
        };
        const unsigned long long limits[] = {
            graphics_memory.session_limit, graphics_memory.server_limit,
            graphics_memory.texture_limit
        };
        int i;
        for (i = 0; i < 3; ++i)
            if (limits[i] > 0) {
                json_appendf(out, capacity, &used, "%s\"%s\":%llu",
                             first ? "" : ",", names[i], limits[i] >> 20);
                first = 0;
            }
    }
    if (runtime->restart_after_update_configured) {
        json_appendf(out, capacity, &used, "%s\"restart_after_update\":\"%s\"",
                     first ? "" : ",", runtime->restart_after_update_manual ?
                         "manual" : "at-login-screen");
        first = 0;
    }
    if (runtime->kms_async_configured) {
        json_appendf(out, capacity, &used,
                     "%s\"kms_async_pageflip\":%s", first ? "" : ",",
                     runtime->kms_async_pageflip ? "true" : "false");
        first = 0;
    }
    if (runtime->expect_desktop_configured) {
        json_appendf(out, capacity, &used,
                     "%s\"expect_desktop\":%s", first ? "" : ",",
                     runtime->expect_desktop ? "true" : "false");
        first = 0;
    }
    /* The shutdown chord is also a server setting. Only values that differ
       from the boot default are written, keeping the document sparse. */
    if (!runtime->shutdown_key_enabled ||
        runtime->shutdown_key_code != KEY_BACKSPACE ||
        runtime->shutdown_key_modifiers != ((1u << BLIT_MODIFIER_CTRL) |
                                            (1u << BLIT_MODIFIER_ALT))) {
        char chord[256];
        shutdown_key_json(runtime, chord, sizeof(chord));
        json_appendf(out, capacity, &used, "%s\"shutdown_key\":%s",
                     first ? "" : ",", chord);
        first = 0;
    }
    settings_copy_unseen_server(runtime, out, capacity, &used, &first);
    json_appendf(out, capacity, &used, "}");
    {
        BlitLoginPolicy policy;
        char login[512];
        if (settings_login_policy(runtime, runtime->settings_document, &policy) &&
            policy.present) {
            login_policy_json(&policy, login, sizeof(login));
            json_appendf(out, capacity, &used, ",\"login\":%s", login);
        }
    }
    /* ADR 0231: the keyboards, when other than `us` alone. */
    {
        static char keyboards[4096];
        if (keyboards_settings_json(keyboards, sizeof(keyboards)) > 0)
            json_appendf(out, capacity, &used, ",\"keyboards\":%s", keyboards);
    }
    settings_copy_extensions(runtime, out, capacity, &used);
    json_appendf(out, capacity, &used, "}");
    return used;
}

/* Issue #150: the revision a client sees moves when the document's content
   does, here, and not when the writer later puts it on disk. Bumping it at
   the write meant a change made before a client's GET was saved a moment
   after it, the revision moved under the client with nothing new to see,
   and its If-Match failed with a 409 it could not explain. */
static void settings_mark_dirty(BlitRuntime *runtime)
{
    if (runtime == NULL || !runtime->settings_enabled)
        return;
    ++runtime->settings_generation;
    ++runtime->settings_revision;
    if (!runtime->settings_dirty)
        runtime->settings_dirty_us = monotonic_us();
    runtime->settings_dirty = 1;
}

static int settings_sync_parent(const char *path)
{
    char directory[256];
    char *slash;
    int fd;
    int result;
    snprintf(directory, sizeof(directory), "%s", path);
    slash = strrchr(directory, '/');
    if (slash == NULL) snprintf(directory, sizeof(directory), ".");
    else if (slash == directory) slash[1] = '\0';
    else *slash = '\0';
    fd = open(directory, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 0;
    result = fsync(fd) == 0;
    close(fd);
    return result;
}

/* Write all bytes, sync contents, rename atomically, then sync the directory.
   Do not confirm a durable save merely because the file contents were synced. */
static int settings_write(const char *path, const char *text, size_t length)
{
    char temporary[320];
    int fd;
    size_t total = 0;

    snprintf(temporary, sizeof(temporary), "%s.new", path);
    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0640);
    if (fd < 0)
        return 0;
    while (total < length) {
        ssize_t written = write(fd, text + total, length - total);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) break;
        total += (size_t)written;
    }
    if (total != length || fsync(fd) != 0) {
        close(fd);
        unlink(temporary);
        return 0;
    }
    close(fd);
    if (rename(temporary, path) != 0) {
        unlink(temporary);
        return 0;
    }
    return settings_sync_parent(path);
}

/* ADR 0189: the settings writer thread. It takes one job at a time from
   the mailbox -- a document to write durably, or the file to remove -- and
   posts the result; the main loop collects it (settings_service). Nothing
   here touches runtime state but the mailbox, under its lock. */
static void *settings_writer(void *argument)
{
    BlitRuntime *runtime = argument;
    for (;;) {
        int kind, ok, error;
        char *text;
        size_t length;
        pthread_mutex_lock(&runtime->settings_writer_lock);
        while (!runtime->settings_writer_stop && !runtime->settings_job_busy &&
               !runtime->gles_guard_clear && !runtime->display_guard_clear)
            pthread_cond_wait(&runtime->settings_writer_wake, &runtime->settings_writer_lock);
        if (runtime->display_guard_clear) {
            runtime->display_guard_clear = 0;
            pthread_mutex_unlock(&runtime->settings_writer_lock);
            unlink(runtime->display_guard_path);
            continue;
        }
        if (runtime->gles_guard_clear) {
            /* The GPU start proved healthy: its marker goes, off the loop, as
               every other write to the settings disk does (Gitea #158). */
            runtime->gles_guard_clear = 0;
            pthread_mutex_unlock(&runtime->settings_writer_lock);
            unlink(runtime->gles_guard_path);
            continue;
        }
        if (!runtime->settings_job_busy) {
            pthread_mutex_unlock(&runtime->settings_writer_lock);
            break;
        }
        kind = runtime->settings_job_kind;
        text = runtime->settings_job_text;
        length = runtime->settings_job_length;
        pthread_mutex_unlock(&runtime->settings_writer_lock);
        /* Gate fault injection: a slow disk, so a gate can show the main
           loop never waits on one. */
        if (runtime->settings_write_delay_ms > 0)
            usleep(runtime->settings_write_delay_ms * 1000U);
        errno = 0;
        if (kind == 2) {
            int removed = unlink(runtime->settings_path);
            ok = !((removed != 0 && errno != ENOENT) ||
                   (removed == 0 && !settings_sync_parent(runtime->settings_path)));
        } else {
            ok = settings_write(runtime->settings_path, text, length);
        }
        error = errno;
        pthread_mutex_lock(&runtime->settings_writer_lock);
        runtime->settings_result_ok = ok;
        runtime->settings_result_errno = error;
        runtime->settings_result_ready = 1;
        runtime->settings_job_busy = 0;
        pthread_mutex_unlock(&runtime->settings_writer_lock);
        loop_wake();
    }
    return NULL;
}

static void start_settings_writer(BlitRuntime *runtime)
{
    const char *delay = getenv("BLIT_SETTINGS_WRITE_DELAY_MS");
    if (runtime->settings_writer_running || !runtime->settings_enabled)
        return;
    runtime->settings_write_delay_ms = delay != NULL ? (unsigned)strtoul(delay, NULL, 10) : 0;
    if (runtime->settings_write_delay_ms > 10000) runtime->settings_write_delay_ms = 10000;
    pthread_mutex_init(&runtime->settings_writer_lock, NULL);
    pthread_cond_init(&runtime->settings_writer_wake, NULL);
    runtime->settings_writer_stop = 0;
    runtime->settings_writer_running = 1;
    if (pthread_create(&runtime->settings_writer_thread, NULL, settings_writer, runtime) != 0) {
        /* No thread means saves run on the event loop, as they did before:
           a slow disk then stalls it, but nothing is lost. */
        runtime->settings_writer_running = 0;
        fprintf(stderr, "blit: settings writer thread unavailable; saves run on the event loop\n");
    }
}

/* Hand the writer a job: the current document (a copy it owns) or a removal. */
static int settings_writer_hand(BlitRuntime *runtime, int kind)
{
    static char document[BLIT_SETTINGS_CAPACITY];
    size_t length = 0;
    char *text = NULL;
    if (kind == 1) {
        length = settings_build(runtime, document, sizeof(document),
                                runtime->settings_revision);
        if (length == 0 || length + 1 >= sizeof(document)) {
            runtime->settings_write_reported = 1;
            return 0;
        }
        text = malloc(length + 1);
        if (text == NULL) return 0;
        memcpy(text, document, length + 1);
    }
    pthread_mutex_lock(&runtime->settings_writer_lock);
    runtime->settings_job_kind = kind;
    runtime->settings_job_text = text;
    runtime->settings_job_length = length;
    runtime->settings_job_generation = runtime->settings_generation;
    runtime->settings_job_revision = runtime->settings_revision;
    runtime->settings_job_busy = 1;
    pthread_cond_signal(&runtime->settings_writer_wake);
    pthread_mutex_unlock(&runtime->settings_writer_lock);
    return 1;
}

static void settings_complete_requests(BlitRuntime *runtime, int kind, int ok,
                                       unsigned long long generation);

/* Once per loop turn: collect a finished job, answer the requests it
   satisfies, and hand over the next one -- at once when a request waits
   (settings_flush_now), else after the coalescing interval: a slider
   dragging sensitivity_percent must not be one fsync per pixel. A failed
   write retries at that interval, said once. Never waits on the disk. */
static void settings_service(BlitRuntime *runtime)
{
    int ready = 0, ok = 0, error = 0, kind = 0;
    unsigned long long generation = 0, revision = 0;
    char *text = NULL;
    if (runtime == NULL || !runtime->settings_writer_running) return;
    pthread_mutex_lock(&runtime->settings_writer_lock);
    if (runtime->settings_result_ready) {
        ready = 1;
        ok = runtime->settings_result_ok;
        error = runtime->settings_result_errno;
        kind = runtime->settings_job_kind;
        generation = runtime->settings_job_generation;
        revision = runtime->settings_job_revision;
        text = runtime->settings_job_text;
        runtime->settings_job_text = NULL;
        runtime->settings_job_kind = 0;
        runtime->settings_result_ready = 0;
    }
    pthread_mutex_unlock(&runtime->settings_writer_lock);
    if (ready && kind == 1) {
        if (ok) {
            runtime->settings_saved_revision = revision;
            runtime->settings_durable_generation = generation;
            runtime->settings_write_reported = 0;
            /* What is on disk is now the document, unless something changed
               since this one was built; then that newer state stays dirty. */
            if (generation == runtime->settings_generation) {
                snprintf(runtime->settings_document,
                         sizeof(runtime->settings_document), "%s", text);
                runtime->settings_dirty = 0;
            }
        } else {
            if (!runtime->settings_write_reported)
                fprintf(stderr, "blit: cannot write %s: %s\n",
                        runtime->settings_path, strerror(error));
            /* Said once, not on every retry. A settings write that fails in
               silence is the shape that cost an afternoon. */
            runtime->settings_write_reported = 1;
            runtime->settings_dirty_us = monotonic_us();
        }
    }
    free(text);
    if (ready)
        settings_complete_requests(runtime, kind, ok, generation);
    pthread_mutex_lock(&runtime->settings_writer_lock);
    if (runtime->settings_job_busy || runtime->settings_result_ready) {
        pthread_mutex_unlock(&runtime->settings_writer_lock);
        return;
    }
    pthread_mutex_unlock(&runtime->settings_writer_lock);
    if (runtime->settings_remove_pending) {
        runtime->settings_remove_pending = 0;
        settings_writer_hand(runtime, 2);
        return;
    }
    if (!runtime->settings_enabled || !runtime->settings_dirty) {
        runtime->settings_flush_now = 0;
        return;
    }
    if (!runtime->settings_flush_now &&
        monotonic_us() - runtime->settings_dirty_us < (uint64_t)BLIT_SETTINGS_FLUSH_US)
        return;
    runtime->settings_flush_now = 0;
    settings_writer_hand(runtime, 1);
}

/* A save, asked for. `force` hands it to the writer at its next turn rather
   than after the coalescing interval. Never waits on the disk. Without the
   writer thread it writes here, as Blit always did. */
static void settings_flush(BlitRuntime *runtime, int force)
{
    static char document[BLIT_SETTINGS_CAPACITY];
    size_t length;

    if (runtime != NULL && runtime->settings_writer_running) {
        if (force && runtime->settings_dirty) runtime->settings_flush_now = 1;
        settings_service(runtime);
        return;
    }
    if (runtime == NULL || !runtime->settings_enabled || !runtime->settings_dirty)
        return;
    if (!force &&
        monotonic_us() - runtime->settings_dirty_us <
            (uint64_t)BLIT_SETTINGS_FLUSH_US)
        return;
    length = settings_build(runtime, document, sizeof(document),
                            runtime->settings_revision);
    if (length == 0 || length + 1 >= sizeof(document)) {
        runtime->settings_write_reported = 1;
        return;
    }
    if (settings_write(runtime->settings_path, document, length)) {
        snprintf(runtime->settings_document,
                 sizeof(runtime->settings_document), "%s", document);
        runtime->settings_saved_revision = runtime->settings_revision;
        runtime->settings_durable_generation = runtime->settings_generation;
        runtime->settings_dirty = 0;
        runtime->settings_write_reported = 0;
    } else if (!runtime->settings_write_reported) {
        runtime->settings_write_reported = 1;
        fprintf(stderr, "blit: cannot write %s: %s\n",
                runtime->settings_path, strerror(errno));
    }
    if (runtime->settings_dirty)
        runtime->settings_dirty_us = monotonic_us();
}

/* At exit: let the writer finish what it holds, stop it, and write what is
   still dirty here. A write accepted inside the coalescing window must still
   reach the disk, and a restart is exactly when it would not. */
static void settings_flush_final(BlitRuntime *runtime)
{
    if (runtime->settings_writer_running) {
        int i, busy = 0;
        for (i = 0; i < 500; ++i) {
            pthread_mutex_lock(&runtime->settings_writer_lock);
            busy = runtime->settings_job_busy;
            pthread_mutex_unlock(&runtime->settings_writer_lock);
            if (!busy) break;
            usleep(10000);
        }
        if (busy) {
            /* Still writing after five seconds: leave it to finish as the
               process ends. Writing here too would race it on the same
               temporary file; its rename keeps the file whole either way. */
            fprintf(stderr, "blit: settings save still in progress at exit\n");
            return;
        }
        settings_service(runtime);
        pthread_mutex_lock(&runtime->settings_writer_lock);
        runtime->settings_writer_stop = 1;
        pthread_cond_signal(&runtime->settings_writer_wake);
        pthread_mutex_unlock(&runtime->settings_writer_lock);
        pthread_join(runtime->settings_writer_thread, NULL);
        runtime->settings_writer_running = 0;
    }
    settings_flush(runtime, 1);
}

/* Read the document, or decide it cannot be read. An unparseable document
   must never stop a boot: it is renamed aside, the defaults apply, and
   /v1/diagnostics carries settings_document_unreadable -- in the enumerated
   warnings, where issue #55 taught this host to look, rather than in a
   startup line nobody reads. */
/* A device property Blit no longer has, taken out of the stored document
   as it is read (ADR 0231: the per-device `keymap`, now the system's xkb
   keymap). Not kept as an unknown property: the document is what a
   controller reads back and saves, and a device entry carrying a property
   Blit refuses is refused whole, so it would come back refused on every
   save. Each removal is said on standard error with its device. */
static void settings_drop_removed_properties(BlitRuntime *runtime)
{
    static const char *const removed[] = { "keymap" };
    static char rebuilt[BLIT_SETTINGS_CAPACITY];
    static char devices[BLIT_SETTINGS_CAPACITY];
    static char entry[8192], member[8192];
    char id[BLIT_INPUT_ID_CAPACITY], key[64];
    const char *cursor, *start, *member_cursor;
    size_t used = 0, before, length;
    int dropped = 0, first_device = 1, complete = 1;

    cursor = json_key_cursor(runtime->settings_document, "input_devices");
    if (cursor == NULL)
        return;
    start = strchr(cursor, '{');
    if (start == NULL || !json_object_slice(start, devices, sizeof(devices)))
        return;
    before = (size_t)(start - runtime->settings_document);
    if (before + 1 >= sizeof(rebuilt))
        return;
    memcpy(rebuilt, runtime->settings_document, before);
    used = before;
    complete &= json_appendf(rebuilt, sizeof(rebuilt), &used, "{");
    cursor = devices;
    while ((cursor = json_next_member(cursor, id, sizeof(id), entry,
                                      sizeof(entry))) != NULL) {
        int first_member = 1;
        complete &= json_appendf(rebuilt, sizeof(rebuilt), &used, "%s\"%s\":",
                     first_device ? "" : ",", id);
        first_device = 0;
        if (entry[0] != '{') {
            complete &= json_appendf(rebuilt, sizeof(rebuilt), &used, "%s", entry);
            continue;
        }
        complete &= json_appendf(rebuilt, sizeof(rebuilt), &used, "{");
        member_cursor = entry;
        while ((member_cursor = json_next_member(member_cursor, key, sizeof(key),
                                                 member, sizeof(member))) != NULL) {
            size_t r;
            int drop = 0;
            for (r = 0; r < sizeof(removed) / sizeof(removed[0]); ++r)
                if (strcmp(key, removed[r]) == 0)
                    drop = 1;
            if (drop) {
                fprintf(stderr, "blit: settings: %s's \"%s\" removed; Blit no "
                        "longer has it (ADR 0231)\n", id, key);
                ++dropped;
                continue;
            }
            complete &= json_appendf(rebuilt, sizeof(rebuilt), &used, "%s\"%s\":%s",
                         first_member ? "" : ",", key, member);
            first_member = 0;
        }
        complete &= json_appendf(rebuilt, sizeof(rebuilt), &used, "}");
    }
    complete &= json_appendf(rebuilt, sizeof(rebuilt), &used, "}");
    length = strlen(devices);
    if (dropped == 0 || !complete ||
        !json_appendf(rebuilt, sizeof(rebuilt), &used, "%s",
                      runtime->settings_document + before + length))
        return;
    memcpy(runtime->settings_document, rebuilt, used + 1);
}

static void settings_load(BlitRuntime *runtime)
{
    char broken[320];
    int fd;
    ssize_t received;

    runtime->settings_document[0] = '\0';
    if (!runtime->settings_enabled)
        return;
    fd = open(runtime->settings_path, O_RDONLY);
    if (fd < 0)
        return;
    received = read(fd, runtime->settings_document,
                    sizeof(runtime->settings_document) - 1);
    close(fd);
    if (received < 0)
        received = 0;
    runtime->settings_document[received] = '\0';
    if (received == 0)
        return;
    {
        int stored_revision = 0;
        if (json_int(runtime->settings_document, "revision",
                     &stored_revision) && stored_revision > 0)
            runtime->settings_revision =
                (unsigned long long)stored_revision;
        runtime->settings_saved_revision = runtime->settings_revision;
    }
    if (json_key_cursor(runtime->settings_document, "version") == NULL ||
        json_key_cursor(runtime->settings_document, "input_devices") == NULL) {
        snprintf(broken, sizeof(broken), "%s.broken", runtime->settings_path);
        rename(runtime->settings_path, broken);
        runtime->settings_document[0] = '\0';
        runtime->settings_unreadable = 1;
        fprintf(stderr, "blit: settings document unreadable; kept as %s\n",
                broken);
        return;
    }
    settings_drop_removed_properties(runtime);
}

/* Applied when a device enters the table, which is the only place a device
   acquires its id -- so this runs for a device found by the boot scan and for
   one hotplugged an hour later, with no second code path.
 *
 * Device configuration is validated against a device that is present and a
 * refusal costs nothing, so for these the stored value simply wins. A setting
 * consumed while the server is coming up is the other category ADR 0067
 * names -- startup-applied, falling back to its environment default when
 * applying it fails -- and nothing here is in it yet. */
static void settings_apply_input_device(BlitRuntime *runtime,
                                        BlitInputDevice *device)
{
    char configuration[8192];
    BlitConfigProblem problem;

    if (!runtime->settings_enabled || runtime->settings_document[0] == '\0')
        return;
    if (strncmp(device->id, "input-node-", 11) == 0)
        return;
    if (!settings_member(runtime->settings_document, "input_devices",
                         device->id, configuration, sizeof(configuration)))
        return;
    memset(&problem, 0, sizeof(problem));
    if (!apply_input_device_configuration(runtime, device, configuration,
                                          &problem))
        /* Kept, not deleted. A stored property that contradicts the kinds the
           kernel reports today is far likelier to be a re-probe than a
           controller's mistake, so it lies dormant and applies again when the
           device reads the way it did (ADR 0067). */
        fprintf(stderr, "blit: stored configuration for %s not applied: %s\n",
                device->id, problem.detail);
}

/* Install the font the settings document selects, or the boot font when it
   selects none (or one that is unavailable or does not fit): one target,
   installed once, and not at all when it is already the active font. */
static void settings_apply_font(BlitRuntime *runtime)
{
    const char *cursor;
    char configuration[512];
    char font_id[128];
    char path[512];
    int scale_tenths;
    int size_px;
    int hinting;

    runtime->font_configured = 0;
    if (runtime->settings_enabled && runtime->settings_document[0] != '\0' &&
        (cursor = json_key_cursor(runtime->settings_document, "font")) != NULL &&
        json_object_slice(cursor, configuration, sizeof(configuration))) {
        if (!json_string(configuration, "font_id", font_id, sizeof(font_id)) ||
            !font_path_for_id(font_id, path, sizeof(path))) {
            fprintf(stderr, "blit: stored font selection is not available\n");
        } else {
            scale_tenths = runtime->font_scale_tenths;
            size_px = runtime->font_size_px;
            hinting = 0;
            /* A document saved by 0.3.129 or 0.3.130 holds font.arabic
               (naskh or modern), a setting that is gone (ADR 0243): it is
               old data, read past like any unknown key and not written
               back, and Arabic is shaped as words whatever it says. */
            if (font_sizing_parse(configuration, &scale_tenths, &size_px) < 0)
                fprintf(stderr, "blit: stored font size policy is invalid\n");
            else if (font_hinting_parse(configuration, &hinting) < 0)
                fprintf(stderr, "blit: stored font hinting is invalid\n");
            else if (!apply_font_configuration(runtime, path, scale_tenths, size_px,
                                               hinting))
                fprintf(stderr, "blit: stored font selection could not be applied\n");
            else {
                runtime->font_configured = 1;
                return;
            }
        }
    }
    apply_font_configuration(runtime, runtime->boot_font_path,
                             runtime->boot_font_scale_tenths, 0, 0);
}

static void settings_apply_audio_device(BlitRuntime *runtime,
                                        BlitAudioDevice *audio)
{
    char configuration[256];
    BlitConfigProblem problem;

    if (!runtime->settings_enabled || runtime->settings_document[0] == '\0')
        return;
    if (!settings_member(runtime->settings_document, "audio_devices",
                         audio->id, configuration, sizeof(configuration)))
        return;
    memset(&problem, 0, sizeof(problem));
    if (!apply_audio_device_configuration(runtime, audio, configuration,
                                          &problem))
        fprintf(stderr, "blit: stored configuration for %s not applied: %s\n",
                audio->id, problem.detail);
}

/* The server section, applied at boot. A chord that cannot be parsed leaves
   the default in place rather than leaving the machine with no way to stop
   the server from its own keyboard. */
static void settings_apply_server(BlitRuntime *runtime)
{
    const char *cursor;
    char server[2048];
    char chord[256];
    int enabled = 1;
    int code = 0;

    runtime->render_interval_configured = 0;
    runtime->pane_layout_configured = 0;
    runtime->display_backend_configured = 0;
    runtime->kms_async_configured = 0;
    runtime->expect_desktop_configured = 0;
    runtime->restart_after_update_manual = 0;
    runtime->restart_after_update_configured = 0;
    runtime->render_interval_ms = runtime->boot_render_interval_ms;
    runtime->pane_columns = runtime->boot_pane_columns;
    runtime->pane_rows = runtime->boot_pane_rows;
    runtime->kms_async_pageflip = runtime->boot_kms_async_pageflip;
    runtime->expect_desktop = runtime->boot_expect_desktop;
    if (!runtime->settings_enabled || runtime->settings_document[0] == '\0')
        return;
    cursor = json_key_cursor(runtime->settings_document, "server");
    if (cursor == NULL || !json_object_slice(cursor, server, sizeof(server)))
        return;
    {
        int value;
        if (json_int(server, "render_interval_ms", &value) &&
            value >= 1 && value <= 100) {
            runtime->render_interval_ms = value;
            runtime->render_interval_configured = 1;
        }
        if (json_string(server, "display_backend", chord, sizeof(chord)) &&
            strcmp(chord, "kms") == 0)
            runtime->display_backend_configured = 1;
        if (json_string(server, "kms_compositor", chord, sizeof(chord)) &&
            (strcmp(chord, "cpu") == 0 || strcmp(chord, "gles") == 0)) {
            runtime->kms_compositor_gles = strcmp(chord, "gles") == 0;
            runtime->kms_compositor_configured = 1;
        }
        if (json_string(server, "kms_frame_timing", chord, sizeof(chord)) &&
            (strcmp(chord, "late") == 0 || strcmp(chord, "immediate") == 0)) {
            runtime->kms_frame_timing_immediate = strcmp(chord, "immediate") == 0;
            runtime->kms_frame_timing_configured = 1;
        }
        {
            int hz;
            if (json_string(server, "effects_animation_hz", chord, sizeof(chord)) &&
                strcmp(chord, "auto") == 0) {
                runtime->effects_animation_hz = 0;
                runtime->effects_animation_hz_configured = 1;
            } else if (json_int(server, "effects_animation_hz", &hz) &&
                       hz >= BLIT_ANIMATION_MIN_HZ && hz <= BLIT_ANIMATION_MAX_HZ) {
                runtime->effects_animation_hz = hz;
                runtime->effects_animation_hz_configured = 1;
            }
        }
        {
            /* ADR 0245 phase 2c: read at the next rescan. */
            char pool_bytes[BLIT_GLYPH_SYSTEM_DIRS_MAX * 260];
            JsonStringPool pool = { pool_bytes, sizeof(pool_bytes), 0 };
            char *dirs[BLIT_GLYPH_SYSTEM_DIRS_MAX];
            int count = json_string_array(server, "glyph_system_dirs", &pool, dirs, BLIT_GLYPH_SYSTEM_DIRS_MAX), d;
            if (count >= 0 && json_key_cursor(server, "glyph_system_dirs") != NULL) {
                for (d = 0; d < count; ++d)
                    if (!glyph_system_dir_valid(dirs[d])) break;
                if (d == count) {
                    for (d = 0; d < count; ++d)
                        snprintf(runtime->glyph_system_dirs[d], sizeof(runtime->glyph_system_dirs[d]), "%s", dirs[d]);
                    runtime->glyph_system_dir_count = count;
                    runtime->glyph_system_dirs_configured = 1;
                }
            }
        }
        {
            /* ADR 0245: the next user-scope import is held to it. */
            int quota;
            if (json_int(server, "glyph_user_quota", &quota) && quota >= 0 &&
                quota <= (int)BLIT_GLYPH_USER_QUOTA) {
                runtime->glyph_user_quota = (unsigned long)quota;
                runtime->glyph_user_quota_configured = 1;
            }
        }
        /* ADR 0226: picture budgets in MiB; applied live -- the next
           picture over one frees or is refused, and the GPU's cache
           recycles down to its own as it draws. */
        {
            int mib;
            if (json_int(server, "graphics_session_budget_mib", &mib) &&
                mib >= 1 && mib <= BLIT_GRAPHICS_BUDGET_MAX_MIB)
                graphics_memory.session_limit = (unsigned long long)mib << 20;
            if (json_int(server, "graphics_server_budget_mib", &mib) &&
                mib >= 1 && mib <= BLIT_GRAPHICS_BUDGET_MAX_MIB)
                graphics_memory.server_limit = (unsigned long long)mib << 20;
            if (json_int(server, "graphics_texture_budget_mib", &mib) &&
                mib >= 1 && mib <= BLIT_GRAPHICS_BUDGET_MAX_MIB)
                graphics_memory.texture_limit = (unsigned long long)mib << 20;
            blit_kms_set_texture_budget(runtime->kms, graphics_texture_limit());
        }
        if (json_string(server, "restart_after_update", chord, sizeof(chord)) &&
            (strcmp(chord, "at-login-screen") == 0 || strcmp(chord, "manual") == 0)) {
            runtime->restart_after_update_manual = strcmp(chord, "manual") == 0;
            runtime->restart_after_update_configured = 1;
        }
        if (json_bool(server, "kms_async_pageflip", &value)) {
            runtime->kms_async_pageflip = value;
            runtime->kms_async_configured = 1;
        }
        if (json_bool(server, "expect_desktop", &value)) {
            runtime->expect_desktop = value;
            runtime->expect_desktop_configured = 1;
        }
        if (json_string(server, "pane_layout", chord, sizeof(chord))) {
            int columns = 0;
            int rows = 0;
            char trailing;
            if (sscanf(chord, "%dx%d%c", &columns, &rows, &trailing) == 2 &&
                columns >= 1 && columns <= 2 && rows >= 1 && rows <= 2) {
                runtime->pane_columns = columns;
                runtime->pane_rows = rows;
                runtime->pane_layout_configured = 1;
            }
        }
    }
    cursor = json_key_cursor(server, "shutdown_key");
    if (cursor == NULL || !json_object_slice(cursor, chord, sizeof(chord)))
        return;
    if (json_bool(chord, "enabled", &enabled))
        runtime->shutdown_key_enabled = enabled ? 1 : 0;
    if (json_int(chord, "code", &code) && code > 0 && code <= 767)
        runtime->shutdown_key_code = code;
    {
        const char *scan = json_key_cursor(chord, "modifiers");
        unsigned modifiers = 0;
        if (scan != NULL) {
            while (*scan != '\0' && *scan != '[' && *scan != ',' &&
                   *scan != '}')
                ++scan;
            if (*scan == '[') {
                for (; *scan != '\0' && *scan != ']'; ++scan) {
                    char name[24];
                    size_t length = 0;
                    int role;
                    if (*scan != '"')
                        continue;
                    ++scan;
                    while (*scan != '"' && *scan != '\0' &&
                           length + 1 < sizeof(name))
                        name[length++] = *scan++;
                    name[length] = '\0';
                    role = input_modifier_role_from_name(name);
                    if (role == BLIT_MODIFIER_SHIFT ||
                        role == BLIT_MODIFIER_CTRL ||
                        role == BLIT_MODIFIER_ALT ||
                        role == BLIT_MODIFIER_ALTGR)
                        modifiers |= 1u << role;
                    if (*scan == '\0')
                        break;
                }
                runtime->shutdown_key_modifiers = modifiers;
            }
        }
    }
}

static int settings_server_backend_valid(const char *document)
{
    const char *cursor = json_key_cursor(document, "server");
    char server[2048], backend[64];
    if (cursor == NULL) return 1;
    if (!json_object_slice(cursor, server, sizeof(server))) return 0;
    if (json_key_cursor(server, "kms_compositor") != NULL &&
        !(json_string(server, "kms_compositor", backend, sizeof(backend)) &&
          (strcmp(backend, "cpu") == 0 || strcmp(backend, "gles") == 0)))
        return 0;
    if (json_key_cursor(server, "kms_frame_timing") != NULL &&
        !(json_string(server, "kms_frame_timing", backend, sizeof(backend)) &&
          (strcmp(backend, "late") == 0 || strcmp(backend, "immediate") == 0)))
        return 0;
    if (json_key_cursor(server, "effects_animation_hz") != NULL) {
        int hz;
        if (!(json_string(server, "effects_animation_hz", backend, sizeof(backend)) &&
              strcmp(backend, "auto") == 0) &&
            (!json_int(server, "effects_animation_hz", &hz) ||
             hz < BLIT_ANIMATION_MIN_HZ || hz > BLIT_ANIMATION_MAX_HZ))
            return 0;
    }
    if (json_key_cursor(server, "glyph_system_dirs") != NULL) {
        char pool_bytes[BLIT_GLYPH_SYSTEM_DIRS_MAX * 260];
        JsonStringPool pool = { pool_bytes, sizeof(pool_bytes), 0 };
        char *dirs[BLIT_GLYPH_SYSTEM_DIRS_MAX];
        int count = json_string_array(server, "glyph_system_dirs", &pool, dirs, BLIT_GLYPH_SYSTEM_DIRS_MAX), d;
        if (count < 0) return 0;
        for (d = 0; d < count; ++d)
            if (!glyph_system_dir_valid(dirs[d])) return 0;
    }
    if (json_key_cursor(server, "glyph_user_quota") != NULL) {
        int quota;
        if (!json_int(server, "glyph_user_quota", &quota) || quota < 0 ||
            quota > (int)BLIT_GLYPH_USER_QUOTA)
            return 0;
    }
    {
        static const char *const budgets[] = {
            "graphics_session_budget_mib", "graphics_server_budget_mib",
            "graphics_texture_budget_mib"
        };
        int i, mib;
        for (i = 0; i < 3; ++i)
            if (json_key_cursor(server, budgets[i]) != NULL &&
                (!json_int(server, budgets[i], &mib) || mib < 1 ||
                 mib > BLIT_GRAPHICS_BUDGET_MAX_MIB))
                return 0;
    }
    if (json_key_cursor(server, "restart_after_update") != NULL &&
        !(json_string(server, "restart_after_update", backend, sizeof(backend)) &&
          (strcmp(backend, "at-login-screen") == 0 || strcmp(backend, "manual") == 0)))
        return 0;
    if (json_key_cursor(server, "display_backend") == NULL) return 1;
    return json_string(server, "display_backend", backend, sizeof(backend)) &&
        strcmp(backend, "kms") == 0;
}

static int settings_server_layout(const char *document, int *columns,
                                  int *rows, int *present)
{
    const char *cursor;
    char server[2048];
    char layout[32];
    char trailing;

    if (columns == NULL || rows == NULL || present == NULL)
        return 0;
    *columns = 0;
    *rows = 0;
    *present = 0;
    if (document == NULL)
        return 1;
    cursor = json_key_cursor(document, "server");
    if (cursor == NULL || !json_object_slice(cursor, server, sizeof(server)))
        return 1;
    cursor = json_key_cursor(server, "pane_layout");
    if (cursor == NULL)
        return 1;
    *present = 1;
    if (!json_string(server, "pane_layout", layout, sizeof(layout)) ||
        sscanf(layout, "%dx%d%c", columns, rows, &trailing) != 2 ||
        *columns < 1 || *columns > 2 || *rows < 1 || *rows > 2)
        return 0;
    return 1;
}

static int runtime_has_attached_panes(const BlitRuntime *runtime)
{
    int i;

    for (i = 0; i < BLIT_MAX_SESSIONS; ++i)
        if (runtime->sessions[i].used && runtime->sessions[i].pane_id[0])
            return 1;
    return 0;
}

static void settings_apply_pane_layout(BlitRuntime *runtime, int old_columns,
                                       int old_rows)
{
    int i;

    (void)old_columns;
    (void)old_rows;
    discover_panes(runtime);
    for (i = 0; i < BLIT_MAX_SESSIONS; ++i) {
        BlitSession *session = &runtime->sessions[i];
        BlitPane *pane;
        BlitSurface *surface;
        if (!session->used) continue;
        pane = find_pane_id(runtime, session->pane_id);
        surface = find_surface_id(runtime, session->id);
        if (pane == NULL || surface == NULL ||
            (surface->width == pane->width && surface->height == pane->height)) continue;
        if (!resize_session_surface(session, surface, pane->width, pane->height)) {
            diagnostic_log(runtime, "error", "layout_surface_resize_failed", session->pane_id);
            continue;
        }
        arm_layout_reassert(session, 1);
        ++session->revision;
    }
    for (i = 0; i < runtime->output_count; ++i)
        runtime->outputs[i].initialized = 0;
    runtime->render_pending = 1;
    ++runtime->topology_revision;
}

/* ADR 0204: after a live zoom change, that display's panes and their
   sessions take its logical size (the others' are as they were), and a
   pointer on it stays over the same physical spot. */
static void display_zoom_relayout(BlitRuntime *runtime, int display_index,
                                  const BlitRect *old_bounds)
{
    const BlitRect *bounds = &runtime->displays[display_index].bounds;
    settings_apply_pane_layout(runtime, runtime->pane_columns, runtime->pane_rows);
    if (runtime->pointer_valid && old_bounds->w > 0 && old_bounds->h > 0 &&
        runtime->pointer_x >= old_bounds->x && runtime->pointer_x < old_bounds->x + old_bounds->w &&
        runtime->pointer_y >= old_bounds->y && runtime->pointer_y < old_bounds->y + old_bounds->h) {
        runtime->evdev_mouse_x = bounds->x + (runtime->pointer_x - old_bounds->x) *
            (float)bounds->w / (float)old_bounds->w;
        runtime->evdev_mouse_y = bounds->y + (runtime->pointer_y - old_bounds->y) *
            (float)bounds->h / (float)old_bounds->h;
        update_pointer_position(runtime, "display-zoom");
    }
    runtime->pointer_dirty_outputs = all_output_mask(runtime);
    runtime->pointer_dirty = 1;
    ++runtime->displays_revision;
}

static void settings_apply_displays(BlitRuntime *runtime)
{
    int i;

    if (!runtime->settings_enabled || runtime->settings_document[0] == '\0')
        return;
    for (i = 0; i < runtime->display_count; ++i) {
        char configuration[128];
        BlitConfigProblem problem;

        if (!settings_display_member(runtime, &runtime->displays[i],
                                     configuration, sizeof(configuration)))
            continue;
        memset(&problem, 0, sizeof(problem));
        display_configuration_stored = 1;
        if (!apply_display_configuration(runtime, i, configuration, &problem))
            fprintf(stderr,
                    "blit: stored configuration for display %s not applied: "
                    "%s\n", runtime->displays[i].name, problem.detail);
        display_configuration_stored = 0;
    }
}

#include "blit_pointer_settings.h"

/* ADR 0184: native KMS is the only presentation backend, so `kms` is the
   only valid value; anything else is diagnosed like any invalid setting. */
static int backend_environment_valid(void)
{
    const char *value = getenv("BLIT_DISPLAY_BACKEND");
    return value == NULL || strcmp(value, "kms") == 0;
}

static int presentation_configuration_valid(const BlitRuntime *runtime)
{
    return runtime->display_backend_configured || backend_environment_valid();
}

static void settings_json(BlitRuntime *runtime, char *body, size_t capacity)
{
    static char document[BLIT_SETTINGS_CAPACITY];
    size_t used = 0;
    BlitLoginPolicy desired;
    BlitLoginPolicy effective;
    char login[512];
    char environment_value[512];
    char hud[256];
    char animation_hz[16];
    char glyph_dirs_json[BLIT_GLYPH_SYSTEM_DIRS_MAX * 260 + 4];
    const char *backend_env = getenv("BLIT_DISPLAY_BACKEND");
    int restart_required;

    {
        size_t dirs_used = 0;
        int d;
        dirs_used += (size_t)snprintf(glyph_dirs_json, sizeof(glyph_dirs_json), "[");
        for (d = 0; d < runtime->glyph_system_dir_count; ++d)
            dirs_used += (size_t)snprintf(glyph_dirs_json + dirs_used, sizeof(glyph_dirs_json) - dirs_used,
                                          "%s\"%s\"", d ? "," : "", runtime->glyph_system_dirs[d]);
        snprintf(glyph_dirs_json + dirs_used, sizeof(glyph_dirs_json) - dirs_used, "]");
    }
    /* ADR 0188: the setting; each output's rate is in its diagnostics. */
    if (runtime->effects_animation_hz > 0)
        snprintf(animation_hz, sizeof(animation_hz), "%d", runtime->effects_animation_hz);
    else
        snprintf(animation_hz, sizeof(animation_hz), "\"auto\"");
    if (backend_env) {
        char escaped[500];
        json_escape(backend_env, escaped, sizeof(escaped));
        snprintf(environment_value, sizeof(environment_value), "\"%s\"", escaped);
    } else snprintf(environment_value, sizeof(environment_value), "null");
    settings_login_policy(runtime, runtime->settings_document, &desired);
    memset(&effective, 0, sizeof(effective));
    effective.enabled = runtime->login_enabled;
    effective.fallback_wait = runtime->login_fallback_wait;
    snprintf(effective.pane_id, sizeof(effective.pane_id), "%s",
             runtime->login_preferred_pane_id);
    login_policy_json(&effective, login, sizeof(login));
    restart_required = desired.enabled != effective.enabled ||
        desired.fallback_wait != effective.fallback_wait ||
        strcmp(desired.pane_id, effective.pane_id) != 0;

    settings_build(runtime, document, sizeof(document),
                   runtime->settings_revision);
    hud_settings_json(runtime, hud, sizeof(hud));
    json_appendf(body, capacity, &used,
                 "{\"revision\":%llu,\"path\":\"%s\",\"persisted\":%s,"
                 "\"storage\":{\"state\":\"%s\",\"saved_revision\":%llu,"
                 "\"error\":\"%s\"},\"document\":%s,\"effective\":{"
                 "\"render_interval_ms\":%d,\"pane_layout\":\"%dx%d\","
                 "\"display_backend_requested\":\"kms\",\"display_backend_active\":\"%s\","
                 "\"presentation_configuration\":{\"backend_source\":\"%s\","
                 "\"backend_environment\":%s,\"backend_environment_valid\":%s,"
                 "\"configuration_valid\":%s},"
                 "\"kms_async_pageflip\":%s,\"kms_compositor\":\"%s\","
                 "\"kms_frame_timing\":\"%s\",\"effects_animation_hz\":%s,"
                 "\"glyph_user_quota\":%lu,\"glyph_system_dirs\":%s,"
                 "\"graphics_session_budget_mib\":%llu,"
                 "\"graphics_server_budget_mib\":%llu,"
                 "\"graphics_texture_budget_mib\":%llu,"
                 "\"restart_after_update\":\"%s\","
                 "\"expect_desktop\":%s,"
                 "\"login\":%s,\"login_restart_required\":%s,"
                 "\"pointer\":{\"shape\":\"%s\",\"palette\":\"%s\","
                 "\"size_px\":%d,\"shadow\":%s,\"shake_to_find\":%s,"
                 "\"shake_max_px\":%d,\"shake_sensitivity\":%d,\"shake_shrink_ms\":%d,"
                 "\"busy_pointer\":%s,\"busy_after_ms\":%d,\"busy_spin_ms\":%d,"
                 "\"busy_style\":\"%s\"},"
                 "\"pointer_shown\":{\"shape\":\"%s\",\"hidden\":%s,"
                 "\"size_px\":%d,\"shake_scale\":%.2f,\"shake_sizes\":%llu,"
                 "\"spin_phase\":%d,\"spin_frames\":%llu},"
                 "\"hud\":%s}}",
                 runtime->settings_revision, runtime->settings_path,
                 runtime->settings_enabled ? "true" : "false",
                 !runtime->settings_enabled ? "disabled" :
                    (runtime->settings_write_reported ? "error" :
                     (runtime->settings_dirty ? "pending" : "clean")),
                 runtime->settings_saved_revision,
                 runtime->settings_write_reported ? "settings_write_failed" : "",
                 document[0] != '\0' ? document : "{}",
                 runtime->render_interval_ms, runtime->pane_columns,
                 runtime->pane_rows,
                 runtime->kms != NULL ? "drm-kms" : "unavailable",
                 runtime->display_backend_configured ? "saved-settings" :
                     (backend_env ? "environment" : "default"),
                 environment_value, backend_environment_valid() ? "true" : "false",
                 presentation_configuration_valid(runtime) ? "true" : "false",
                 runtime->kms_async_pageflip ? "true" : "false",
                 runtime->kms_compositor_gles ? "gles" : "cpu",
                 runtime->kms_frame_timing_immediate ? "immediate" : "late",
                 animation_hz, runtime->glyph_user_quota, glyph_dirs_json,
                 graphics_session_limit() >> 20, graphics_server_limit() >> 20,
                 graphics_texture_limit() >> 20,
                 runtime->restart_after_update_manual ? "manual" : "at-login-screen",
                 runtime->expect_desktop ? "true" : "false", login,
                 restart_required ? "true" : "false",
                 blit_pointer_shapes[runtime->pointer_art.config.shape],
                 blit_pointer_palettes[runtime->pointer_art.config.palette],
                 runtime->pointer_art.config.size,
                 runtime->pointer_art.config.shadow ? "true" : "false",
                 runtime->shake_config.enabled ? "true" : "false",
                 runtime->shake_config.max_px, runtime->shake_config.sensitivity,
                 runtime->shake_config.shrink_ms,
                 runtime->busy_config.enabled ? "true" : "false", runtime->busy_config.after_ms,
                 runtime->busy_config.spin_ms,
                 blit_pointer_busy_styles[runtime->pointer_art.config.busy_style],
                 blit_pointer_shapes[runtime->pointer_shown_art.revision ?
                     runtime->pointer_shown_art.config.shape :
                     runtime->pointer_art.config.shape],
                 runtime->pointer_hidden ? "true" : "false",
                 runtime->pointer_shown_art.revision ? runtime->pointer_shown_art.config.size :
                     runtime->pointer_art.config.size,
                 (double)runtime->shake.scale, runtime->diagnostic_pointer_shake_sizes,
                 runtime->pointer_spin_phase, runtime->diagnostic_pointer_spin_frames, hud);
}

/* A read-only, point-in-event-loop-turn state dump for operators and
   automated incident capture. Each member is produced by the same serializer
   as its focused endpoint; this is an envelope, not a second state model.
   The response is deliberately bounded by the HTTP response buffer and the
   server's fixed resource capacities. Terminal cell contents remain on the
   surface snapshot endpoints so an observation cannot become an unbounded
   framebuffer export. */
static void observation_json(BlitRuntime *runtime, char *body,
                             size_t capacity)
{
    static char component[4194304];
    size_t used = 0;
    uint64_t captured = monotonic_us();

    refresh_display_power(runtime);
    json_appendf(body, capacity, &used,
                 "{\"observation_version\":1,"
                 "\"captured_monotonic_us\":%llu,"
                 "\"consistency\":\"single_event_loop_turn\","
                 "\"version\":{\"server_version\":\"%s\","
                 "\"api_version\":\"0.1\"},",
                 (unsigned long long)captured, blit_version);

    server_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"server\":%s,", component);
    diagnostics_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"diagnostics\":%s,", component);
    runtime_diagnostics_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"runtime\":%s,", component);
    graphics_json(component, sizeof(component));
    json_appendf(body, capacity, &used, "\"graphics\":%s,", component);
    displays_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"displays\":%s,", component);
    audio_devices_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"audio\":%s,", component);
    audio_cards_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"audio_cards\":%s,", component);
    input_devices_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"input_devices\":%s,", component);
    input_routes_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"input_routes\":%s,", component);
    topology_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"topology\":%s,", component);
    fonts_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"fonts\":%s,", component);
    settings_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"settings\":%s,", component);
    login_manager_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"login\":%s,", component);
    terminal_sessions_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"sessions\":%s,", component);
    effect_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"effects\":%s,", component);
    overlays_json(runtime, component, sizeof(component));
    json_appendf(body, capacity, &used, "\"overlays\":%s}", component);
}

/* Back to the defaults, in memory and on disk. This is the recoverable half
   of ADR 0067's first failure shape: a *valid* setting that locks the machine
   out -- enabled:false on the only keyboard -- has to be undoable, and
   undoable without knowing which setting did it. The other half is
   BLIT_SETTINGS=ignore, which an operator at the machine uses when the API is
   exactly what they have lost. */
static int settings_reset(BlitRuntime *runtime, int remove_file)
{
    int i;

    /* A PUT must not delete the last durable file before replacement. DELETE
       checks failure before changing live settings. */
    if (remove_file) {
        int removed = unlink(runtime->settings_path);
        if ((removed != 0 && errno != ENOENT) ||
            (removed == 0 && !settings_sync_parent(runtime->settings_path))) {
            runtime->settings_write_reported = 1;
            return 0;
        }
    }

    runtime->settings_document[0] = '\0';
    /* The font is not reset here: settings_apply_font installs the one the
       new document selects -- the boot font when it selects none -- in one
       step, and nothing when that is the font already active. Resetting it
       here first made every settings write two font changes, each one a
       reflow of every pane and a glyph atlas rebuild. */
    runtime->font_configured = 0;
    runtime->render_interval_ms = runtime->boot_render_interval_ms;
    runtime->pane_columns = runtime->boot_pane_columns;
    runtime->pane_rows = runtime->boot_pane_rows;
    runtime->render_interval_configured = 0;
    runtime->pane_layout_configured = 0;
    runtime->display_backend_configured = 0;
    runtime->kms_async_pageflip = runtime->boot_kms_async_pageflip;
    runtime->kms_async_configured = 0;
    runtime->kms_compositor_gles = runtime->boot_kms_compositor_gles;
    runtime->kms_compositor_configured = 0;
    runtime->kms_frame_timing_immediate = runtime->boot_kms_frame_timing_immediate;
    runtime->kms_frame_timing_configured = 0;
    runtime->effects_animation_hz = 0;
    runtime->effects_animation_hz_configured = 0;
    runtime->glyph_user_quota = BLIT_GLYPH_USER_QUOTA;
    runtime->glyph_user_quota_configured = 0;
    glyph_system_dirs_default(runtime);
    graphics_memory.session_limit = 0;
    graphics_memory.server_limit = 0;
    graphics_memory.texture_limit = 0;
    blit_kms_set_texture_budget(runtime->kms, graphics_texture_limit());
    runtime->restart_after_update_manual = 0;
    runtime->restart_after_update_configured = 0;
    runtime->expect_desktop = runtime->boot_expect_desktop;
    runtime->expect_desktop_configured = 0;
    if (runtime->kms_async_pageflip)
        setenv("BLIT_KMS_ASYNC_PAGEFLIP", "1", 1);
    else
        unsetenv("BLIT_KMS_ASYNC_PAGEFLIP");
    setenv("BLIT_KMS_COMPOSITOR", runtime->kms_compositor_gles ? "gles" : "cpu", 1);
    for (i = 0; i < BLIT_MAX_INPUT_DEVICES; ++i) {
        BlitInputDevice *device = &runtime->input_devices[i];
        if (!device->used)
            continue;
        if (!device->enabled) {
            device->enabled = 1;
            runtime->evdev_rescan_requested = 1;
        }
        device->sensitivity_percent = BLIT_INPUT_SENSITIVITY_DEFAULT;
        device->natural_scroll = 0;
        device->button_count = 0;
        memset(device->button_codes, 0, sizeof(device->button_codes));
        memset(device->button_targets, 0, sizeof(device->button_targets));
        device->scroll_step = BLIT_INPUT_SCROLL_STEP_DEFAULT;
        device->acceleration_adaptive = 0;
        device->tap_to_click = 0;
        device->tap_drag_off = 0;
        device->dwt_off = 0;
        flush_middle_button_pending(runtime, device);
        device->middle_button_emulation_enabled = 0;
        device->middle_button_window_ms = BLIT_MIDDLE_BUTTON_WINDOW_DEFAULT;
        device->middle_pending_button = -1;
        device->middle_pending_deadline_us = 0;
        device->middle_emulated_down = 0;
        device->middle_suppressed_buttons = 0;
        device->deadzone_percent = 0;
        device->invert_axis_count = 0;
        memset(device->invert_axes, 0, sizeof(device->invert_axes));
        device->repeat_configured = 0;
        device->caps_lock_boot = -1;
        device->num_lock_boot = -1;
        device->modifier_count = 0;
        memset(device->modifier_codes, 0, sizeof(device->modifier_codes));
        memset(device->modifier_roles, 0, sizeof(device->modifier_roles));
        input_device_xkb_rebuild(device);
        ++device->revision;
        broadcast_input_device_changed(runtime, device, "configured");
    }
    for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i) {
        BlitAudioDevice *audio = &runtime->audio_devices[i];
        if (!audio->used || !audio->is_default)
            continue;
        audio->is_default = 0;
        ++audio->revision;
    }
    ++runtime->input_devices_revision;
    ++runtime->audio_devices_revision;
    runtime->settings_dirty = 0;
    ++runtime->settings_revision;
    settings_apply_pointer(runtime);
    settings_apply_effects(runtime);
    settings_apply_hud(runtime);
    settings_apply_keyboards(runtime, 1);
    if (remove_file) {
        runtime->settings_saved_revision = runtime->settings_revision;
        runtime->settings_write_reported = 0;
    }
    return 1;
}

/* ADR 0189: answer the settings requests a finished job satisfies, with the
   same receipts they always had. A PUT waits for its own generation to be
   durable; a DELETE for its removal, and only then resets the live
   settings, so a failed removal still leaves them unchanged. */
static void settings_complete_requests(BlitRuntime *runtime, int kind, int ok,
                                       unsigned long long generation)
{
    static char body[BLIT_SETTINGS_CAPACITY + 8192];
    int i;
    for (i = 0; i < BLIT_MAX_HTTP_CLIENTS; ++i) {
        BlitHttpClient *client = &runtime->http_clients[i];
        if (!client->used || client->settings_wait == 0)
            continue;
        if (client->settings_wait == 1) {
            if (kind != 1 || client->settings_wait_generation > generation)
                continue;
            if (!ok) {
                send_problem(client->fd, 503, "Service Unavailable", "settings_write_failed",
                             "Settings applied in memory but durable save could not be confirmed. Inspect GET /v1/settings before retrying.");
            } else {
                size_t used;
                char escaped_refusal[1100];
                settings_json(runtime, body, sizeof(body));
                used = strlen(body);
                if (used > 0) body[--used] = '\0';
                json_escape(client->settings_refusal, escaped_refusal, sizeof(escaped_refusal));
                json_appendf(body, sizeof(body), &used,
                             ",\"applied\":%d,\"refused\":%d,\"refusal\":\"%s\"}",
                             client->settings_applied, client->settings_refused,
                             escaped_refusal);
                send_http(client->fd, 200, "OK", "application/json", body);
            }
        } else {
            if (kind != 2)
                continue;
            if (!ok) {
                send_problem(client->fd, 503, "Service Unavailable", "settings_write_failed",
                             "Settings reset could not be confirmed durable; live configuration unchanged. Inspect settings storage state.");
            } else {
                settings_reset(runtime, 0);
                runtime->settings_saved_revision = runtime->settings_revision;
                runtime->settings_write_reported = 0;
                settings_apply_font(runtime);
                settings_apply_pane_layout(runtime, client->settings_old_columns,
                                           client->settings_old_rows);
                reset_render_schedule(runtime, monotonic_us());
                settings_json(runtime, body, sizeof(body));
                send_http(client->fd, 200, "OK", "application/json", body);
            }
        }
        client->settings_wait = 0;
        remove_http_client(runtime, i);
    }
}

#endif
