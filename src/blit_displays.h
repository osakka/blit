#ifndef BLIT_DISPLAYS_H
#define BLIT_DISPLAYS_H

/* Displays as the API reports them: power, brightness, modes, topology.
   Part of blit_server.c (ADR 0248). */

static int display_index_by_id(const BlitRuntime *runtime, const char *id)
{
    int i;

    for (i = 0; i < runtime->display_count; ++i) {
        char candidate[128];
        snprintf(candidate, sizeof(candidate), "display-%llu",
                 runtime->displays[i].id);
        if (strcmp(candidate, id) == 0)
            return i;
    }
    return -1;
}

/* One display in the ADR 0064 envelope.
 *
 * A mode changes the render output size and therefore every surface on the
 * display, and a Hibr desktop's cells come from its owner (ADR 0063). Since
 * 0.3.125 a mode is written through `configuration.mode`, tried and kept
 * (ADR 0236, Gitea #60): the display, its panes and their sessions are
 * resized as a replug at that mode would resize them. */
/* ---- issue #69: what this backend and this hardware actually permit ----
 *
 * ADR 0064 left a display's `configuration` empty on purpose: a mode change
 * resizes every surface, and a Hibr desktop's cells come from its owner. The
 * mode came with ADR 0236 (0.3.125). The settings that resize nothing divide
 * by who is allowed to perform them:
 *
 *   rotation    a render transform. Native KMS composes straight into the
 *               connector's framebuffer and has none, so it is refused
 *               (ADR 0184 removed the SDL path that had one).
 *   power       the connector's DPMS, which needs DRM master. Measured on the
 *               live host: /sys/class/drm/card0-DP-1/dpms is mode 444 and a
 *               root write returns EACCES, so sysfs is not an avenue; Blit
 *               holds the master fd itself. 0.1.456 reads it; `capabilities`
 *               does not claim `power` until something can set it.
 *   brightness  a backlight, which this host does not have:
 *               /sys/class/backlight exists and is empty. The capability is
 *               therefore absent here, and that is the answer rather than a
 *               gap -- but the code path is real, and BLIT_BACKLIGHT_ROOT
 *               lets a gate fabricate one.
 */

#define BLIT_BACKLIGHT_ROOT_DEFAULT "/sys/class/backlight"

static const char *backlight_root(void)
{
    const char *root = getenv("BLIT_BACKLIGHT_ROOT");
    return root != NULL && root[0] != '\0' ? root : BLIT_BACKLIGHT_ROOT_DEFAULT;
}

static int read_sysfs_long(const char *path, long *value)
{
    char text[64];
    ssize_t got;
    int fd = open(path, O_RDONLY);

    if (fd < 0)
        return -1;
    got = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (got <= 0)
        return -1;
    text[got] = '\0';
    *value = strtol(text, NULL, 10);
    return 0;
}

/* The attribution rule, and the whole of it: a backlight belongs to a display
   only when the host has exactly one of each.

   There is no link from a backlight device to a connector in sysfs. Guessing -- "the first backlight
   goes to the first display" -- would put a laptop panel's brightness on an
   external monitor, and a brightness control that dims the wrong screen is
   worse than one that is absent. So the ambiguous case reports nothing, and
   `docs/api.md` says which case the host is in. */
static void discover_backlights(BlitRuntime *runtime)
{
    const char *root = backlight_root();
    DIR *directory;
    struct dirent *entry;
    char found[64];
    int count = 0;
    int i;

    for (i = 0; i < runtime->display_count; ++i) {
        runtime->displays[i].backlight[0] = '\0';
        runtime->displays[i].backlight_max = 0;
    }
    found[0] = '\0';
    directory = opendir(root);
    if (directory == NULL)
        return;
    while ((entry = readdir(directory)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        ++count;
        if (count == 1)
            snprintf(found, sizeof(found), "%s", entry->d_name);
    }
    closedir(directory);
    if (count != 1 || runtime->display_count != 1)
        return;
    {
        char path[512];
        long maximum = 0;
        snprintf(path, sizeof(path), "%s/%s/max_brightness", root, found);
        if (read_sysfs_long(path, &maximum) < 0 || maximum <= 0)
            return;
        snprintf(runtime->displays[0].backlight,
                 sizeof(runtime->displays[0].backlight), "%s", found);
        runtime->displays[0].backlight_max = (int)maximum;
    }
}

/* `actual_brightness` is what the panel is doing, `brightness` is what was
   last requested; a driver that ramps reports them differently, so a read
   prefers the first and a write goes to the second. The percentage conversion
   is blit_audio_control.h's, deliberately: it is one rounding rule that stage
   4's gate already pins in both directions, and restating it here would be a
   fourth chance to get it wrong. */
static int display_brightness_percent(const BlitDisplay *display)
{
    char path[512];
    long raw = 0;

    if (display->backlight[0] == '\0' || display->backlight_max <= 0)
        return -1;
    snprintf(path, sizeof(path), "%s/%s/actual_brightness", backlight_root(),
             display->backlight);
    if (read_sysfs_long(path, &raw) < 0) {
        snprintf(path, sizeof(path), "%s/%s/brightness", backlight_root(),
                 display->backlight);
        if (read_sysfs_long(path, &raw) < 0)
            return -1;
    }
    return blit_audio_percent_for_raw((int)raw, 0, display->backlight_max);
}

static int display_write_brightness(const BlitDisplay *display, int percent)
{
    char path[512];
    char text[32];
    int raw;
    int length;
    ssize_t written;
    int fd;

    if (display->backlight[0] == '\0' || display->backlight_max <= 0)
        return -1;
    raw = blit_audio_raw_for_percent(percent, 0, display->backlight_max);
    snprintf(path, sizeof(path), "%s/%s/brightness", backlight_root(),
             display->backlight);
    fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    length = snprintf(text, sizeof(text), "%d\n", raw);
    written = write(fd, text, (size_t)length);
    close(fd);
    return written == (ssize_t)length ? 0 : -1;
}

/* The DRM fd Blit opened for native KMS. Nothing here ever reads from it:
   the flip events on it belong to the compositor. */
static int display_drm_fd(BlitRuntime *runtime)
{
    return runtime->kms != NULL ? blit_kms_fd(runtime->kms) : -1;
}

static int connector_dpms_value(int fd, const drmModeConnector *connector)
{
    int index;

    for (index = 0; index < connector->count_props; ++index) {
        drmModePropertyRes *property = drmModeGetProperty(fd,
            connector->props[index]);
        int value = -1;

        if (property == NULL)
            continue;
        if (strcmp(property->name, "DPMS") == 0)
            value = (int)connector->prop_values[index];
        drmModeFreeProperty(property);
        if (value >= 0)
            return value;
    }
    return -1;
}

/* Match each display to its connector, and read that connector's power state.

   The match is by connector id, not by index, because index order is the
   bug: the kernel enumerates every connector, and this host has eight with
   one connected -- so display 0 is connector 0 only by luck. Native KMS
   names a display after its connector id, so it matches on the id it
   already holds. */
static void refresh_display_power(BlitRuntime *runtime)
{
    int fd;
    drmModeRes *resources;
    int i;

    if (runtime->display_power_checked_us != 0 &&
        monotonic_us() - runtime->display_power_checked_us < 1000000)
        return;
    runtime->display_power_checked_us = monotonic_us();
    for (i = 0; i < runtime->display_count; ++i)
        runtime->displays[i].power_state = -1;
    fd = display_drm_fd(runtime);
    if (fd < 0)
        return;
    resources = drmModeGetResources(fd);
    if (resources == NULL)
        return;
    for (i = 0; i < resources->count_connectors; ++i) {
        drmModeConnector *connector = drmModeGetConnector(fd,
            resources->connectors[i]);
        const char *type;
        char name[64];
        int display_index;

        if (connector == NULL)
            continue;
        type = drmModeGetConnectorTypeName(connector->connector_type);
        snprintf(name, sizeof(name), "%s-%u", type != NULL ? type : "Unknown",
                 connector->connector_type_id);
        for (display_index = 0; display_index < runtime->display_count;
             ++display_index) {
            BlitDisplay *display = &runtime->displays[display_index];
            int matched =
                display->id == (unsigned long long)connector->connector_id;

            if (!matched)
                continue;
            snprintf(display->connector, sizeof(display->connector), "%s",
                     name);
            display->power_state = connector_dpms_value(fd, connector);
            break;
        }
        drmModeFreeConnector(connector);
    }
    drmModeFreeResources(resources);
}

static const char *display_power_name(int state)
{
    switch (state) {
    case DRM_MODE_DPMS_ON: return "on";
    case DRM_MODE_DPMS_STANDBY: return "standby";
    case DRM_MODE_DPMS_SUSPEND: return "suspend";
    case DRM_MODE_DPMS_OFF: return "off";
    default: return NULL;
    }
}

static size_t display_item_json(const BlitRuntime *runtime, int index,
                                char *body, size_t capacity)
{
    const BlitDisplay *display = &runtime->displays[index];
    char escaped_name[256];
    size_t used = 0;
    int complete = 1;
    int active_mode = display->active_mode;
    int mode_index;

    json_escape(display->name, escaped_name, sizeof(escaped_name));
    if (active_mode < 0 || active_mode >= display->mode_count)
        active_mode = 0;
    complete &= json_appendf(body, capacity, &used,
        "{\"id\":\"display-%llu\",\"class\":\"display\",\"name\":\"%s\","
        "\"bounds\":{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d},"
        "\"modes\":[", display->id, escaped_name, display->bounds.x,
        display->bounds.y, display->bounds.w, display->bounds.h);
    for (mode_index = 0; mode_index < display->mode_count; ++mode_index) {
        const BlitKmsMode *mode = &display->modes[mode_index];
        complete &= json_appendf(body, capacity, &used,
            "%s{\"width\":%d,\"height\":%d,\"refresh_hz\":%.3f}",
            mode_index == 0 ? "" : ",", mode->width, mode->height,
            mode->refresh_hz);
    }
    complete &= json_appendf(body, capacity, &used, "],\"active_mode\":");
    if (display->mode_count > 0) {
        const BlitKmsMode *mode = &display->modes[active_mode];
        complete &= json_appendf(body, capacity, &used,
            "{\"width\":%d,\"height\":%d,\"refresh_hz\":%.3f}", mode->width,
            mode->height, mode->refresh_hz);
    } else {
        complete &= json_appendf(body, capacity, &used, "null");
    }
    /* Issue #69. `capabilities` is derived from the backend and the hardware,
       never a literal: a `configuration` property that accepts a value and
       does nothing is worse than its absence, which is the reasoning ADR 0064
       used for the empty object this replaces.

       `rotation` is absent: the native KMS compositor has no transform and
       says so by omission. `brightness` is present only where a backlight was
       attributed. `zoom` is present on every KMS display (ADR 0204). `power`
       is readable here but is not a capability: nothing can set it yet (#69
       continues). */
    complete &= json_appendf(body, capacity, &used,
        ",\"presentation_state\":\"%s\",\"capabilities\":[\"mode-report\"",
        display_presentation_state(runtime, index));
    if (display->backlight[0] != '\0')
        complete &= json_appendf(body, capacity, &used, ",\"brightness\"");
    if (runtime->kms != NULL)
        complete &= json_appendf(body, capacity, &used, ",\"zoom\"");
    /* Gitea #60: `mode` -- configuration.mode is writable -- where the
       display has a KMS connector to set it on. */
    if (runtime->kms != NULL && display->connector[0] != '\0')
        complete &= json_appendf(body, capacity, &used, ",\"mode\"");
    complete &= json_appendf(body, capacity, &used,
        "],\"state\":{\"present\":true,\"presentation_state\":\"%s\","
        "\"physical\":{\"width\":%d,\"height\":%d}",
        display_presentation_state(runtime, index), display->physical_width,
        display->physical_height);
    if (display_power_name(display->power_state) != NULL)
        complete &= json_appendf(body, capacity, &used, ",\"power\":\"%s\"",
                                 display_power_name(display->power_state));
    if (display->connector[0] != '\0') {
        char escaped_connector[128];
        json_escape(display->connector, escaped_connector,
                    sizeof(escaped_connector));
        complete &= json_appendf(body, capacity, &used,
                                 ",\"connector\":\"%s\"",
                                 escaped_connector);
    }
    if (display->backlight[0] != '\0') {
        char escaped_backlight[128];
        json_escape(display->backlight, escaped_backlight,
                    sizeof(escaped_backlight));
        complete &= json_appendf(body, capacity, &used,
                                 ",\"backlight\":\"%s\"",
                                 escaped_backlight);
    }
    complete &= json_appendf(body, capacity, &used, "},\"configuration\":{");
    {
        int listed = 0;
        if (display->backlight[0] != '\0') {
            int percent = display_brightness_percent(display);
            if (percent >= 0) {
                complete &= json_appendf(body, capacity, &used,
                                         "\"brightness_percent\":%d", percent);
                listed = 1;
            }
        }
        if (runtime->kms != NULL) {
            complete &= json_appendf(body, capacity, &used, "%s\"zoom\":%d",
                                     listed ? "," : "",
                                     display->zoom > 100 ? display->zoom : 100);
            /* Gitea #60: the mode chosen, and one on trial with what is left. */
            complete &= json_appendf(body, capacity, &used, ",\"mode\":\"%s\"",
                                     display->mode_trial ? display->mode_trial_value :
                                     display->mode_kept[0] ? display->mode_kept : "auto");
            if (display->mode_trial) {
                unsigned long long now = monotonic_us();
                complete &= json_appendf(body, capacity, &used,
                                         ",\"mode_trial\":{\"revert_to\":\"%s\",\"revert_in_ms\":%llu}",
                                         display->mode_previous,
                                         display->mode_trial_until_us > now ?
                                         (display->mode_trial_until_us - now) / 1000ULL : 0ULL);
            }
        }
    }
    complete &= json_appendf(body, capacity, &used,
                             "},\"revision\":%llu}",
                             runtime->displays_revision);
    return complete ? used : capacity;
}

static void displays_json(const BlitRuntime *runtime, char *body,
                          size_t capacity)
{
    size_t used = 0;
    int count = 0;
    int dropped = 0;
    int i;

    used += (size_t)snprintf(body + used, capacity - used,
                             "{\"revision\":%llu,\"displays\":[",
                             runtime->displays_revision);
    for (i = 0; i < runtime->display_count; ++i) {
        char item[8192];
        size_t length = display_item_json(runtime, i, item, sizeof(item));

        if (length >= sizeof(item) ||
            used + length + (size_t)(count > 0 ? 1 : 0) + 40 >= capacity) {
            ++dropped;
            continue;
        }
        if (count > 0)
            body[used++] = ',';
        memcpy(body + used, item, length);
        used += length;
        ++count;
    }
    snprintf(body + used, capacity - used, "],\"count\":%d,\"dropped\":%d}",
             count, dropped);
}

static void topology_json(const BlitRuntime *runtime, char *body, size_t capacity)
{
    size_t used = 0;
    int i;

    {
        char revision_prefix[256];
        snprintf(revision_prefix, sizeof(revision_prefix),
                             "{\"id\":\"topology-0\",\"revision\":%llu,"
                 "\"layout\":{\"columns\":%d,\"rows\":%d},"
                 "\"outputs\":[", runtime->topology_revision,
                 runtime->pane_columns, runtime->pane_rows);
        snprintf(body, capacity, "%s", revision_prefix);
        used = strlen(body);
    }
    for (i = 0; i < runtime->display_count && used < capacity; ++i) {
        BlitCellGeometry geometry;
        int pane_columns, pane_rows;
        display_layout_resolve(runtime, runtime->settings_document,
                               &runtime->displays[i], &pane_columns, &pane_rows);
        runtime_display_cell_geometry(runtime, &runtime->displays[i],
                                      &geometry);
        used += (size_t)snprintf(
            body + used, capacity - used,
            "%s{\"display_id\":\"display-%llu\",\"bounds\":{"
            "\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d},"
            "\"scale\":1,\"layout\":{\"columns\":%d,\"rows\":%d},\"cell_grid\":{"
            "\"columns\":%d,\"rows\":%d,\"cell_width\":%d,"
            "\"cell_height\":%d,\"pixel_width\":%d,"
            "\"pixel_height\":%d,\"origin_x\":%d,\"origin_y\":%d,"
            "\"remainder_x\":%d,\"remainder_y\":%d}}",
            i == 0 ? "" : ",", runtime->displays[i].id,
            runtime->displays[i].bounds.x, runtime->displays[i].bounds.y,
            runtime->displays[i].bounds.w, runtime->displays[i].bounds.h,
            pane_columns, pane_rows, geometry.columns, geometry.rows,
            geometry.cell_width, geometry.cell_height, geometry.pixel_width,
            geometry.pixel_height, geometry.origin_x, geometry.origin_y,
            geometry.remainder_x, geometry.remainder_y);
    }
    used += (size_t)snprintf(body + used, capacity - used, "],\"panes\":[");
    for (i = 0; i < runtime->pane_count && used < capacity; ++i) {
        const BlitPane *pane = &runtime->panes[i];
        const char *surface_id = pane_surface_id(runtime, pane);
        used += (size_t)snprintf(
            body + used, capacity - used,
            "%s{\"id\":\"%s\",\"display_id\":\"%s\","
            "\"bounds\":{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d},"
            "\"pixel_region\":{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d},"
            "\"cell_grid\":{\"columns\":%d,\"rows\":%d,"
            "\"cell_width\":%d,\"cell_height\":%d,"
            "\"pixel_width\":%d,\"pixel_height\":%d,"
            "\"origin_x\":%d,\"origin_y\":%d,"
            "\"remainder_x\":%d,\"remainder_y\":%d},"
            "\"surface_id\":%s%s%s}",
            i == 0 ? "" : ",", pane->id, pane->display_id, pane->x,
            pane->y, pane->width, pane->height,
            pane->pixel_region_x, pane->pixel_region_y,
            pane->pixel_region_width, pane->pixel_region_height,
            pane->width, pane->height,
            runtime_terminal_cell_width(runtime),
            runtime_terminal_cell_height(runtime),
            pane->pixel_grid_width, pane->pixel_grid_height,
            pane->pixel_grid_origin_x, pane->pixel_grid_origin_y,
            pane->pixel_grid_remainder_x, pane->pixel_grid_remainder_y,
            surface_id != NULL ? "\"" : "null",
            surface_id != NULL ? surface_id : "",
            surface_id != NULL ? "\"" : "");
    }
    snprintf(body + used, capacity - used, "]}");
}

static const char *display_health_name(const BlitDisplay *display)
{
    return display->connector[0] ? display->connector : display->name;
}

/* After the displays are read: those not seen before are kept for
   GET /v1/health, by connector, at the size they came with. */
static void displays_note_seen(BlitRuntime *runtime)
{
    int i, k, limit = (int)(sizeof(runtime->displays_seen) / sizeof(runtime->displays_seen[0]));
    for (i = 0; i < runtime->display_count; ++i) {
        const BlitDisplay *display = &runtime->displays[i];
        for (k = 0; k < runtime->displays_seen_count; ++k)
            if (strcmp(runtime->displays_seen[k].name, display_health_name(display)) == 0) break;
        if (k < runtime->displays_seen_count || k == limit) continue;
        snprintf(runtime->displays_seen[k].name, sizeof(runtime->displays_seen[k].name), "%s",
                 display_health_name(display));
        runtime->displays_seen[k].width = display->physical_width;
        runtime->displays_seen[k].height = display->physical_height;
        ++runtime->displays_seen_count;
    }
}

#endif
