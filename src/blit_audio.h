#ifndef BLIT_AUDIO_H
#define BLIT_AUDIO_H

/* Sound cards and devices: the scan, the controls, the inventory.
   Part of blit_server.c (ADR 0248). */

/* Where ALSA's procfs and device nodes live. Overridable for the same reason
   as BLIT_INPUT_ROOT: this build container has neither, so without an
   override the audio inventory cannot be gated at all. */
static const char *asound_root(void)
{
    const char *root = getenv("BLIT_ASOUND_ROOT");

    return (root != NULL && root[0] != '\0') ? root : "/proc/asound";
}

static const char *snd_root(void)
{
    const char *root = getenv("BLIT_SND_ROOT");

    return (root != NULL && root[0] != '\0') ? root : "/dev/snd";
}

/* ADR 0067 stage 4 / issue #68. A card's mixer.
 *
 * `configuration.default` was the entire writable surface of an audio device,
 * so a control panel could not set a volume -- the first thing anyone reaches
 * for. The reason it could not is that Blit had never opened an ALSA *control*
 * device, only the PCM nodes' presence.
 *
 * The mixer belongs to the **card**, and ADR 0064's audio id is per PCM
 * because that is what an application opens. The live host has twelve PCMs on
 * six cards, four of them HDMI outputs on one card -- so a mixer held on the
 * PCM would be four copies of one thing, a write through one would leave the
 * other three stale, and every item would carry the whole element list. It is
 * its own resource instead, and the PCM item points at it and says which
 * other PCMs share it.
 *
 * Spoken with raw SNDRV_CTL_IOCTL_* on /dev/snd/controlC<N>, the same way
 * this codebase already speaks to evdev and DRM. Blit does not link libasound
 * and does not play audio; owning the mixer is still its job, because it is
 * the privileged process on an API-only machine and Hibr cannot reach
 * /dev/snd/controlC* without it.
 */

static int audio_control_open(int card, int writable)
{
    char path[256];

    snprintf(path, sizeof(path), "%s/controlC%d", snd_root(), card);
    return open(path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
}

static const char *audio_control_type_name(int type)
{
    switch (type) {
    case SNDRV_CTL_ELEM_TYPE_BOOLEAN: return "boolean";
    case SNDRV_CTL_ELEM_TYPE_INTEGER: return "integer";
    case SNDRV_CTL_ELEM_TYPE_ENUMERATED: return "enumerated";
    case SNDRV_CTL_ELEM_TYPE_BYTES: return "bytes";
    case SNDRV_CTL_ELEM_TYPE_IEC958: return "iec958";
    case SNDRV_CTL_ELEM_TYPE_INTEGER64: return "integer64";
    default: return "unknown";
    }
}

/* A fabricated control node is a regular file and serves no ioctl, so a gate
   could not reach any of this. The sidecar stands in for the card, in the
   same shape and for the same reason as an input device's `.identity`:

       <node>.elements:
           [Master Playback Volume]
           type=integer
           channels=2
           min=0
           max=87
           value=64,64

   Read only when BLIT_SND_ROOT is set, so it cannot exist in a deployment. */
static int audio_card_read_sidecar(BlitAudioCard *card)
{
    char path[256];
    char line[320];
    FILE *file;
    BlitAudioControl *element = NULL;

    if (getenv("BLIT_SND_ROOT") == NULL)
        return 0;
    snprintf(path, sizeof(path), "%s/controlC%d.elements", snd_root(),
             card->card);
    file = fopen(path, "r");
    if (file == NULL)
        return 0;
    card->listed = 0;
    card->control_count = 0;
    while (fgets(line, (int)sizeof(line), file) != NULL) {
        size_t length = strlen(line);
        char *value;
        while (length > 0 && (line[length - 1] == '\n' ||
                              line[length - 1] == '\r'))
            line[--length] = '\0';
        if (line[0] == '[') {
            char *close = strchr(line, ']');
            if (close == NULL || card->listed >= BLIT_MAX_AUDIO_CONTROLS)
                continue;
            *close = '\0';
            element = &card->controls[card->listed++];
            memset(element, 0, sizeof(*element));
            snprintf(element->name, sizeof(element->name), "%s", line + 1);
            element->numid = (unsigned)card->listed;
            element->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
            element->channels = 1;
            element->writable = 1;
            ++card->control_count;
            continue;
        }
        value = strchr(line, '=');
        if (value == NULL || element == NULL)
            continue;
        *value++ = '\0';
        if (strcmp(line, "type") == 0)
            element->type = strcmp(value, "boolean") == 0 ?
                SNDRV_CTL_ELEM_TYPE_BOOLEAN :
                strcmp(value, "enumerated") == 0 ?
                SNDRV_CTL_ELEM_TYPE_ENUMERATED :
                SNDRV_CTL_ELEM_TYPE_INTEGER;
        else if (strcmp(line, "channels") == 0)
            element->channels = atoi(value);
        else if (strcmp(line, "min") == 0)
            element->minimum = atoi(value);
        else if (strcmp(line, "max") == 0)
            element->maximum = atoi(value);
        else if (strcmp(line, "step") == 0)
            element->step = atoi(value);
        else if (strcmp(line, "writable") == 0)
            element->writable = atoi(value) != 0;
        else if (strcmp(line, "value") == 0) {
            char *cursor = value;
            element->value_count = 0;
            while (*cursor != '\0' &&
                   element->value_count < BLIT_MAX_AUDIO_CHANNELS) {
                element->values[element->value_count++] =
                    (int)strtol(cursor, &cursor, 10);
                if (*cursor == ',') ++cursor;
                else break;
            }
        }
    }
    fclose(file);
    if (element != NULL && element->type == SNDRV_CTL_ELEM_TYPE_BOOLEAN)
        element->maximum = element->maximum > 0 ? element->maximum : 1;
    return 1;
}

/* What the card has, read fresh. The element list is bounded: an HDA codec
   routinely reports a hundred elements, and a controller is told how many
   there are and whether it got them all rather than being handed a silently
   truncated list. */
static void audio_card_refresh(BlitAudioCard *card)
{
    static struct snd_ctl_elem_id identifiers[BLIT_MAX_AUDIO_CONTROLS];
    static struct snd_ctl_elem_info element_info;
    static struct snd_ctl_elem_value element_value;
    struct snd_ctl_elem_list list;
    int fd;
    unsigned int i;

    card->control_accessible = 0;
    if (audio_card_read_sidecar(card)) {
        card->control_accessible = 1;
        return;
    }
    card->listed = 0;
    card->control_count = 0;
    card->controls_truncated = 0;
    fd = audio_control_open(card->card, 0);
    if (fd < 0)
        return;
    memset(&list, 0, sizeof(list));
    memset(identifiers, 0, sizeof(identifiers));
    list.space = BLIT_MAX_AUDIO_CONTROLS;
    list.pids = identifiers;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
        close(fd);
        return;
    }
    card->control_accessible = 1;
    card->control_count = (int)list.count;
    card->controls_truncated = list.count > list.used;
    for (i = 0; i < list.used && card->listed < BLIT_MAX_AUDIO_CONTROLS; ++i) {
        BlitAudioControl *element = &card->controls[card->listed];
        int channel;
        memset(element, 0, sizeof(*element));
        memset(&element_info, 0, sizeof(element_info));
        element_info.id = identifiers[i];
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &element_info) < 0)
            continue;
        snprintf(element->name, sizeof(element->name), "%s",
                 (const char *)identifiers[i].name);
        element->numid = identifiers[i].numid;
        element->index = (int)identifiers[i].index;
        element->type = (int)element_info.type;
        element->channels = (int)element_info.count;
        element->writable =
            (element_info.access & SNDRV_CTL_ELEM_ACCESS_WRITE) != 0;
        if (element->type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) {
            element->minimum = 0;
            element->maximum = 1;
        } else {
            element->minimum = (int)element_info.value.integer.min;
            element->maximum = (int)element_info.value.integer.max;
            element->step = (int)element_info.value.integer.step;
        }
        memset(&element_value, 0, sizeof(element_value));
        element_value.id = identifiers[i];
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &element_value) == 0) {
            int count = element->channels;
            if (count > BLIT_MAX_AUDIO_CHANNELS)
                count = BLIT_MAX_AUDIO_CHANNELS;
            for (channel = 0; channel < count; ++channel)
                element->values[channel] =
                    (int)element_value.value.integer.value[channel];
            element->value_count = count;
        }
        ++card->listed;
    }
    close(fd);
}

/* Write one element's every channel to the same value, then read back what
   the card made of it -- the same discipline as a keyboard's repeat rate
   (issue #66), and for the same reason: an ALSA range is whatever the
   hardware says and the value that took is not always the value asked for. */
static int audio_card_write_control(BlitAudioCard *card,
                                    BlitAudioControl *element, int raw)
{
    static struct snd_ctl_elem_value element_value;
    int fd;
    int channel;
    int count = element->channels > 0 ? element->channels : 1;

    if (count > BLIT_MAX_AUDIO_CHANNELS)
        count = BLIT_MAX_AUDIO_CHANNELS;
    if (getenv("BLIT_SND_ROOT") != NULL) {
        for (channel = 0; channel < count; ++channel)
            element->values[channel] = raw;
        element->value_count = count;
        return 1;
    }
    fd = audio_control_open(card->card, 1);
    if (fd < 0)
        return 0;
    memset(&element_value, 0, sizeof(element_value));
    element_value.id.numid = element->numid;
    for (channel = 0; channel < count; ++channel)
        element_value.value.integer.value[channel] = raw;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &element_value) < 0) {
        close(fd);
        return 0;
    }
    memset(&element_value, 0, sizeof(element_value));
    element_value.id.numid = element->numid;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &element_value) == 0) {
        for (channel = 0; channel < count; ++channel)
            element->values[channel] =
                (int)element_value.value.integer.value[channel];
        element->value_count = count;
    }
    close(fd);
    return 1;
}

static BlitAudioCard *find_audio_card(BlitRuntime *runtime, int number)
{
    int i;

    for (i = 0; i < BLIT_MAX_AUDIO_CARDS; ++i)
        if (runtime->audio_cards[i].used &&
            runtime->audio_cards[i].card == number)
            return &runtime->audio_cards[i];
    return NULL;
}

static BlitAudioCard *find_audio_card_id(BlitRuntime *runtime,
                                         const char *card_id)
{
    int i;

    for (i = 0; i < BLIT_MAX_AUDIO_CARDS; ++i)
        if (runtime->audio_cards[i].used &&
            strcmp(runtime->audio_cards[i].card_id, card_id) == 0)
            return &runtime->audio_cards[i];
    return NULL;
}

static BlitAudioCard *record_audio_card(BlitRuntime *runtime, int number,
                                        const char *card_id)
{
    BlitAudioCard *card = find_audio_card(runtime, number);
    int i;

    if (card == NULL) {
        for (i = 0; i < BLIT_MAX_AUDIO_CARDS; ++i)
            if (!runtime->audio_cards[i].used) {
                card = &runtime->audio_cards[i];
                break;
            }
        if (card == NULL)
            return NULL;
        memset(card, 0, sizeof(*card));
        card->used = 1;
        card->card = number;
        card->revision = 1;
    }
    snprintf(card->card_id, sizeof(card->card_id), "%s", card_id);
    card->seen = 1;
    card->present = 1;
    audio_card_refresh(card);
    return card;
}

/* The index of the element a plain `volume` or `mute` means on this card, or
   -1. The rule is in blit_audio_control.h and asserted there. */
static int audio_card_resolve(const BlitAudioCard *card, const char *kind)
{
    const char *names[BLIT_MAX_AUDIO_CONTROLS];
    int i;

    for (i = 0; i < card->listed; ++i)
        names[i] = card->controls[i].name;
    return blit_audio_resolve_playback(names, card->listed, kind);
}

static BlitAudioControl *audio_card_find_control(BlitAudioCard *card,
                                                 const char *name)
{
    int i;

    for (i = 0; i < card->listed; ++i)
        if (strcmp(card->controls[i].name, name) == 0)
            return &card->controls[i];
    return NULL;
}

/* Read the value of a `key: value` line from a procfs file. read_text_file
   reads only the first line, and every file here is a block of such lines. */
static int read_keyed_value(const char *path, const char *key, char *value,
                            size_t capacity)
{
    FILE *file;
    char line[256];
    size_t key_length = strlen(key);
    int found = 0;

    if (capacity == 0)
        return 0;
    value[0] = '\0';
    file = fopen(path, "r");
    if (file == NULL)
        return 0;
    while (fgets(line, (int)sizeof(line), file) != NULL) {
        char *cursor;
        size_t length;
        if (strncmp(line, key, key_length) != 0 || line[key_length] != ':')
            continue;
        cursor = line + key_length + 1;
        while (*cursor == ' ' || *cursor == '\t')
            ++cursor;
        length = strlen(cursor);
        while (length > 0 && (cursor[length - 1] == '\n' ||
                              cursor[length - 1] == '\r' ||
                              cursor[length - 1] == ' '))
            cursor[--length] = '\0';
        snprintf(value, capacity, "%s", cursor);
        found = value[0] != '\0';
        break;
    }
    fclose(file);
    return found;
}

/* Read a `key: value` line from inside a named section of a procfs file.
 *
 * cardN/stream0 describes a USB card as a sequence of "Playback:" and
 * "Capture:" blocks, each with its own Format, Channels and Rates. Taking the
 * first match in the file would report the playback format for a capture
 * device. A section ends at the next line that starts in column zero and ends
 * in a colon. */
static int read_section_value(const char *path, const char *section,
                              const char *key, char *value, size_t capacity)
{
    FILE *file;
    char line[256];
    size_t key_length = strlen(key);
    int inside = 0;
    int found = 0;

    if (capacity == 0)
        return 0;
    value[0] = '\0';
    file = fopen(path, "r");
    if (file == NULL)
        return 0;
    while (fgets(line, (int)sizeof(line), file) != NULL) {
        char *cursor = line;
        size_t indent = 0;
        while (*cursor == ' ' || *cursor == '\t') {
            ++cursor;
            ++indent;
        }
        if (indent == 0) {
            inside = strncmp(line, section, strlen(section)) == 0;
            continue;
        }
        if (!inside)
            continue;
        if (strncmp(cursor, key, key_length) != 0 || cursor[key_length] != ':')
            continue;
        cursor += key_length + 1;
        while (*cursor == ' ' || *cursor == '\t')
            ++cursor;
        {
            size_t length = strlen(cursor);
            while (length > 0 && (cursor[length - 1] == '\n' ||
                                  cursor[length - 1] == '\r' ||
                                  cursor[length - 1] == ' '))
                cursor[--length] = '\0';
            snprintf(value, capacity, "%s", cursor);
            found = value[0] != '\0';
        }
        break;
    }
    fclose(file);
    return found;
}

static BlitAudioDevice *find_audio_device_id(BlitRuntime *runtime,
                                             const char *id)
{
    int i;

    for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i)
        if (runtime->audio_devices[i].used &&
            strcmp(runtime->audio_devices[i].id, id) == 0)
            return &runtime->audio_devices[i];
    return NULL;
}

static BlitAudioDevice *find_audio_device_pcm(BlitRuntime *runtime, int card,
                                              int device, int playback)
{
    int i;

    for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i) {
        BlitAudioDevice *audio = &runtime->audio_devices[i];
        if (audio->used && audio->card == card && audio->device == device &&
            audio->playback == playback)
            return audio;
    }
    return NULL;
}

/* Record one PCM in one direction. The id is built from the card's own id
   string -- /proc/asound/cardN/id, which ALSA keeps stable across reboots --
   rather than from the card number, which is assignment order and moves when
   a USB card is plugged in earlier. */
static void record_audio_device(BlitRuntime *runtime, int card,
                                const char *card_id, int device, int playback,
                                int *discovered)
{
    char path[256];
    char info[256];
    char node[256];
    char value[64];
    BlitAudioDevice *audio;
    char slug[BLIT_INPUT_SLUG_CAPACITY];
    int i;

    /* The PCM device node is the authority on whether this device exists,
       because the device node directory is what the hotplug watch observes.
       Testing the procfs entry instead made presence and the watch disagree:
       a card can lose its control node -- which fires the watch -- while its
       /proc tree is still there for the moment the rescan runs, and nothing
       under /proc fires inotify, so the stale entry would never be retired by
       any later event. Measured on the live host, the nodes under /dev/snd
       are exactly the twelve PCMs /proc describes, so this loses nothing.
       F_OK rather than R_OK|W_OK: a device Blit cannot open is still a device
       the controller should see, and state.accessible says which it is. */
    snprintf(node, sizeof(node), "%s/pcmC%dD%d%c", snd_root(), card, device,
             playback ? 'p' : 'c');
    if (access(node, F_OK) != 0)
        return;
    snprintf(info, sizeof(info), "%s/card%d/pcm%d%c/info", asound_root(),
             card, device, playback ? 'p' : 'c');
    audio = find_audio_device_pcm(runtime, card, device, playback);
    if (audio == NULL) {
        for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i)
            if (!runtime->audio_devices[i].used) {
                audio = &runtime->audio_devices[i];
                break;
            }
        if (audio == NULL)
            return;
        memset(audio, 0, sizeof(*audio));
        audio->used = 1;
        audio->card = card;
        audio->device = device;
        audio->playback = playback;
        audio->revision = 1;
        snprintf(audio->card_id, sizeof(audio->card_id), "%s", card_id);
        if (blit_input_slug(card_id, slug, sizeof(slug)) == 0)
            snprintf(slug, sizeof(slug), "card%d", card);
        snprintf(audio->id, sizeof(audio->id), "audio-%s-pcm%d-%c", slug,
                 device, playback ? 'p' : 'c');
        if (discovered != NULL)
            *discovered = 1;
    }
    if (read_keyed_value(info, "name", value, sizeof(value)))
        snprintf(audio->name, sizeof(audio->name), "%s", value);
    if (read_keyed_value(info, "subname", value, sizeof(value)))
        snprintf(audio->subname, sizeof(audio->subname), "%s", value);
    /* Formats, channels and rates come from the card's stream description.
       HDA cards do not publish one -- they describe themselves through
       codec#N instead -- so these stay empty there rather than being
       asserted. The old inventory hardcoded s16le for everything. */
    snprintf(path, sizeof(path), "%s/card%d/stream0", asound_root(), card);
    if (read_section_value(path, playback ? "Playback" : "Capture", "Format",
                           value, sizeof(value)))
        snprintf(audio->format, sizeof(audio->format), "%s", value);
    if (read_section_value(path, playback ? "Playback" : "Capture",
                           "Channels", value, sizeof(value)))
        audio->channels = atoi(value);
    /* ALSA publishes a comma-separated list: the live host's QuadCast reports
       "8000, 11025, 16000, 22050, 32000, 44100, 48000". Taking atoi of the
       line said the device supported 8 kHz and nothing else, which is a claim
       about the hardware rather than a shortcut -- caught by reading the
       deployed inventory, not by the gate, whose fixture had one rate. A
       driver may also publish a range as "44100 - 48000"; the integers are
       still reported, with a flag so a client is not told a range is a
       list. */
    if (read_section_value(path, playback ? "Playback" : "Capture", "Rates",
                           value, sizeof(value))) {
        const char *cursor = value;
        audio->sample_rate_count = 0;
        audio->sample_rates_continuous = strchr(value, '-') != NULL;
        while (*cursor != '\0' &&
               audio->sample_rate_count < BLIT_MAX_SAMPLE_RATES) {
            while (*cursor != '\0' && (*cursor < '0' || *cursor > '9'))
                ++cursor;
            if (*cursor == '\0')
                break;
            audio->sample_rates[audio->sample_rate_count++] = atoi(cursor);
            while (*cursor >= '0' && *cursor <= '9')
                ++cursor;
        }
    }
    audio->accessible = access(node, R_OK | W_OK) == 0;
    audio->seen = 1;
    audio->present = 1;
}

static void scan_audio_devices(BlitRuntime *runtime, int announce)
{
    int card;
    int index;
    int discovered_any = 0;

    for (index = 0; index < BLIT_MAX_AUDIO_DEVICES; ++index)
        runtime->audio_devices[index].seen = 0;
    for (index = 0; index < BLIT_MAX_AUDIO_CARDS; ++index)
        runtime->audio_cards[index].seen = 0;
    for (card = 0; card < 32; ++card) {
        char control[256];
        char id_path[256];
        char card_id[64];
        int device;

        snprintf(control, sizeof(control), "%s/controlC%d", snd_root(), card);
        snprintf(id_path, sizeof(id_path), "%s/card%d/id", asound_root(),
                 card);
        /* A card with neither a control node nor a procfs entry has no PCM
           nodes either, so skipping it only saves the 32 access() calls its
           devices would cost. */
        if (access(control, F_OK) != 0 && access(id_path, R_OK) != 0)
            continue;
        snprintf(card_id, sizeof(card_id), "card%d", card);
        read_text_file(id_path, card_id, sizeof(card_id));
        /* The card's own mixer, refreshed with its PCMs (issue #68). */
        record_audio_card(runtime, card, card_id);
        for (device = 0; device < 16; ++device) {
            int discovered = 0;
            record_audio_device(runtime, card, card_id, device, 1,
                                &discovered);
            if (discovered) {
                discovered_any = 1;
                settings_apply_audio_device(runtime,
                    find_audio_device_pcm(runtime, card, device, 1));
                if (announce)
                    broadcast_audio_device_changed(runtime,
                        find_audio_device_pcm(runtime, card, device, 1),
                        "discovered");
            }
            discovered = 0;
            record_audio_device(runtime, card, card_id, device, 0,
                                &discovered);
            if (discovered) {
                discovered_any = 1;
                settings_apply_audio_device(runtime,
                    find_audio_device_pcm(runtime, card, device, 0));
                if (announce)
                    broadcast_audio_device_changed(runtime,
                        find_audio_device_pcm(runtime, card, device, 0),
                        "discovered");
            }
        }
    }
    for (index = 0; index < BLIT_MAX_AUDIO_DEVICES; ++index) {
        BlitAudioDevice *audio = &runtime->audio_devices[index];
        if (!audio->used || audio->seen)
            continue;
        /* A device chosen as the default keeps its entry while it is absent,
           for the same reason a configured input device does: the choice is
           saved against the id and should still be there when the card comes
           back. */
        if (audio->present) {
            audio->present = 0;
            ++audio->revision;
            ++runtime->audio_devices_revision;
            if (announce)
                broadcast_audio_device_changed(runtime, audio, "absent");
            discovered_any = 1;
        }
        if (audio->is_default)
            continue;
        if (announce)
            broadcast_audio_device_changed(runtime, audio, "removed");
        memset(audio, 0, sizeof(*audio));
        discovered_any = 1;
    }
    for (index = 0; index < BLIT_MAX_AUDIO_CARDS; ++index) {
        BlitAudioCard *card = &runtime->audio_cards[index];
        if (!card->used || card->seen)
            continue;
        /* A card that has gone keeps its entry while anything is configured
           on it, for the same reason a configured input device does. */
        if (card->present) {
            card->present = 0;
            card->control_accessible = 0;
            ++card->revision;
            ++runtime->audio_cards_revision;
        }
    }
    if (discovered_any)
        ++runtime->audio_devices_revision;
}

/* An ALSA card can appear and disappear while Blit runs -- two of the live
   host's six are USB. Without a watch the inventory would be whatever was
   plugged in at boot, and a device unplugged would report present forever.
   The watch is on the device-node root rather than procfs, because inotify
   does not report changes under /proc. */
static void open_snd_watch(BlitRuntime *runtime)
{
    int fd;

    if (runtime->snd_watch_fd >= 0)
        return;
    fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return;
    if (inotify_add_watch(fd, snd_root(),
                          IN_CREATE | IN_DELETE | IN_MOVED_TO |
                          IN_MOVED_FROM | IN_ATTRIB) < 0) {
        close(fd);
        return;
    }
    runtime->snd_watch_fd = fd;
}

static void service_snd_watch(BlitRuntime *runtime)
{
    char buffer[4096];
    ssize_t received;

    if (runtime->snd_watch_fd < 0)
        return;
    for (;;) {
        received = read(runtime->snd_watch_fd, buffer, sizeof(buffer));
        if (received > 0) {
            runtime->audio_rescan_requested = 1;
            continue;
        }
        if (received < 0 && (errno == EINTR || errno == EAGAIN ||
                             errno == EWOULDBLOCK))
            return;
        close(runtime->snd_watch_fd);
        runtime->snd_watch_fd = -1;
        return;
    }
}

static void reconnect_audio_devices(BlitRuntime *runtime)
{
    if (!runtime->audio_rescan_requested)
        return;
    runtime->audio_rescan_requested = 0;
    scan_audio_devices(runtime, 1);
}

static size_t audio_device_item_json(BlitRuntime *runtime,
                                     const BlitAudioDevice *audio, char *body,
                                     size_t capacity)
{
    int control_accessible = 0;
    char escaped_name[256];
    char escaped_subname[256];
    char escaped_card[128];
    size_t used = 0;
    int complete = 1;

    json_escape(audio->name[0] != '\0' ? audio->name : "ALSA PCM",
                escaped_name, sizeof(escaped_name));
    json_escape(audio->subname, escaped_subname, sizeof(escaped_subname));
    json_escape(audio->card_id, escaped_card, sizeof(escaped_card));
    complete &= json_appendf(body, capacity, &used,
        "{\"id\":\"%s\",\"class\":\"audio\",\"name\":\"%s\","
        "\"node\":\"%s/pcmC%dD%d%c\",\"direction\":\"%s\","
        "\"kinds\":[\"%s\"],\"formats\":[",
        audio->id, escaped_name, snd_root(), audio->card, audio->device,
        audio->playback ? 'p' : 'c',
        audio->playback ? "playback" : "capture",
        audio->playback ? "playback" : "capture");
    if (audio->format[0] != '\0')
        complete &= json_appendf(body, capacity, &used, "\"%s\"",
                                 audio->format);
    complete &= json_appendf(body, capacity, &used, "]");
    if (audio->channels > 0)
        complete &= json_appendf(body, capacity, &used, ",\"channels\":%d",
                                 audio->channels);
    if (audio->sample_rate_count > 0) {
        int rate_index;
        complete &= json_appendf(body, capacity, &used, ",\"sample_rates\":[");
        for (rate_index = 0; rate_index < audio->sample_rate_count;
             ++rate_index)
            complete &= json_appendf(body, capacity, &used, "%s%d",
                                     rate_index == 0 ? "" : ",",
                                     audio->sample_rates[rate_index]);
        complete &= json_appendf(body, capacity, &used,
                                 "],\"sample_rates_continuous\":%s",
                                 audio->sample_rates_continuous ? "true" :
                                 "false");
    }
    {
        const BlitAudioCard *card = find_audio_card(runtime, audio->card);
        control_accessible = card != NULL && card->control_accessible;
    }
    {
        const BlitAudioCard *card = find_audio_card(runtime, audio->card);
        control_accessible = card != NULL && card->control_accessible;
    }
    complete &= json_appendf(body, capacity, &used,
        ",\"identity\":{\"card\":%d,\"card_id\":\"%s\",\"device\":%d,"
        "\"subname\":\"%s\"},"
        "\"capabilities\":[\"pcm\"],"
        /* The mixer is the card's, not this PCM's, and the pointer says so
           rather than leaving a controller to infer it from card_id. ADR
           0064's id is per PCM because that is what an application opens, and
           four HDMI outputs on one card share one mixer (issue #68). */
        "\"card_controls\":\"/v1/audio/cards/%s\","
        /* Two separate facts: a deployment can have a readable PCM node and
           an unreadable control device -- /dev/snd/controlC* is root:audio
           and the PCM nodes are not -- so one boolean could not have carried
           both. */
        "\"state\":{\"present\":%s,\"accessible\":%s,"
        "\"control_accessible\":%s},"
        "\"configuration\":{\"default\":%s},\"revision\":%llu}",
        audio->card, escaped_card, audio->device, escaped_subname,
        escaped_card,
        audio->present ? "true" : "false",
        audio->accessible ? "true" : "false",
        control_accessible ? "true" : "false",
        audio->is_default ? "true" : "false", audio->revision);
    return complete ? used : capacity;
}

static void audio_devices_json(BlitRuntime *runtime, char *body,
                               size_t capacity)
{
    size_t used = 0;
    int count = 0;
    int dropped = 0;
    int i;

    used += (size_t)snprintf(body + used, capacity - used,
                             "{\"revision\":%llu,\"devices\":[",
                             runtime->audio_devices_revision);
    for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i) {
        const BlitAudioDevice *audio = &runtime->audio_devices[i];
        char item[2560];
        size_t length;

        if (!audio->used)
            continue;
        length = audio_device_item_json(runtime, audio, item,
                                        sizeof(item));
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

static const char *audio_device_rejected_property(const char *configuration)
{
    static const char *const writable[] = { "default" };

    return json_rejected_property(configuration, writable,
                                  sizeof(writable) / sizeof(writable[0]));
}

/* The PCM a newly launched session should use, as ALSA's own environment
   variables spell it. It reaches a child through execve and therefore only a
   child launched after the choice was made; it cannot reach a running one. */
static const BlitAudioDevice *default_audio_device(const BlitRuntime *runtime,
                                                   int playback)
{
    int i;

    for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i) {
        const BlitAudioDevice *audio = &runtime->audio_devices[i];
        if (audio->used && audio->is_default && audio->playback == playback)
            return audio;
    }
    return NULL;
}

#endif
