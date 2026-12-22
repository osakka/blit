#ifndef BLIT_JSON_H
#define BLIT_JSON_H

/* Reading a request: its headers and body, and JSON members out of the body.
   Part of blit_server.c (ADR 0248). */

static const char *request_body(const char *request)
{
    const char *separator = strstr(request, "\r\n\r\n");
    return separator ? separator + 4 : "";
}

/* The value of the header `name` (given with its colon) on a line after
   `after` -- the start of the header block when NULL -- or NULL. Names are
   matched at the start of a line, only between the request line and the
   blank line that ends the header block, and without regard to case (RFC
   9110). It used to be strstr over the whole request: a body holding
   "Authorization: Bearer ..." was read as the header, a header sent in
   lower case was not found, and a proxy and Blit could disagree on where a
   request ends (security review SR-19). */
static const char *request_header_value(const char *request, const char *name,
                                        const char *after)
{
    const char *end = strstr(request, "\r\n\r\n");
    const char *line = strchr(after != NULL ? after : request, '\n');
    size_t name_length = strlen(name);

    if (end == NULL)
        end = request + strlen(request);
    while (line != NULL && ++line < end) {
        if (strncasecmp(line, name, name_length) == 0) {
            line += name_length;
            while (*line == ' ' || *line == '\t')
                ++line;
            return line;
        }
        line = strchr(line, '\n');
    }
    return NULL;
}

static int request_header(const char *request, const char *name,
                          char *value, size_t capacity)
{
    const char *cursor = request_header_value(request, name, NULL);
    size_t length = 0;

    if (cursor == NULL)
        return 0;
    while (cursor[length] != '\0' && cursor[length] != '\r' &&
           cursor[length] != '\n' && length + 1 < capacity)
        ++length;
    memcpy(value, cursor, length);
    value[length] = '\0';
    return length > 0;
}

/* The request's Content-Length into *length: 1 when it has one, 0 when it
   has none (*length 0), -1 when it is not a decimal number or is given twice
   with different values -- where a request ends is never a matter of which
   header a reader believes (security review SR-19). */
static int request_content_length(const char *request, size_t *length)
{
    const char *value = NULL;
    int seen = 0;

    *length = 0;
    while ((value = request_header_value(request, "Content-Length:", value)) != NULL) {
        size_t parsed = 0;
        const char *cursor = value;
        if (*cursor < '0' || *cursor > '9')
            return -1;
        while (*cursor >= '0' && *cursor <= '9') {
            if (parsed > (SIZE_MAX - 9U) / 10U)
                return -1;
            parsed = parsed * 10U + (size_t)(*cursor - '0');
            ++cursor;
        }
        while (*cursor == ' ' || *cursor == '\t')
            ++cursor;
        if (*cursor != '\r' && *cursor != '\n' && *cursor != '\0')
            return -1;
        if (seen && parsed != *length)
            return -1;
        *length = parsed;
        seen = 1;
    }
    return seen;
}

/* The member `key` of one JSON object, or NULL: the opening quote of its
   name. `json` is the object (its first non-blank character `{`), or a
   cursor inside one, past its `{`; the member is looked for at that
   object's own level, never in an object or array nested in it, and the
   look stops where that object ends. It used to match a quoted name
   followed by `:` at any depth, so `{"environment":{"user":"x"}}` set the
   run user and a request's field could be supplied from inside any other
   field (security review SR-20). A member of a nested object is read from
   that object: json_object_member gives it. Blit accepts only small
   bounded request objects, so this stays a key scanner rather than a
   second general JSON parser. */
static const char *json_key_cursor(const char *json, const char *key)
{
    const char *cursor = json;
    size_t key_length = strlen(key);
    int depth = 0, level;

    cursor = json_space(cursor);
    level = *cursor == '{' ? 1 : 0;
    while (*cursor != '\0') {
        const char *quoted;
        const char *character;
        size_t index = 0;
        int match = 1;

        if (*cursor == '{' || *cursor == '[') {
            ++depth;
            ++cursor;
            continue;
        }
        if (*cursor == '}' || *cursor == ']') {
            if (--depth < level)
                return NULL;
            ++cursor;
            continue;
        }
        if (*cursor != '"') {
            ++cursor;
            continue;
        }
        quoted = cursor++;
        character = cursor;
        while (*character != '\0' && *character != '"') {
            if (*character == '\\' && character[1] != '\0') {
                match = 0;
                character += 2;
                ++index;
                continue;
            }
            if (index >= key_length || *character != key[index])
                match = 0;
            ++index;
            ++character;
        }
        if (*character != '"')
            return NULL;
        if (match && index == key_length && depth == level) {
            const char *after = character + 1;
            after = json_space(after);
            if (*after == ':')
                return quoted;
        }
        cursor = character + 1;
    }
    return NULL;
}

/* The first character of KEY's value, NULL without one. json_key_cursor
   matched the quoted key and the colon after it. */
static const char *json_value_cursor(const char *json, const char *key)
{
    const char *cursor = json_key_cursor(json, key);
    if (cursor == NULL) return NULL;
    cursor = json_space(cursor + strlen(key) + 2);
    return json_space(cursor + 1);
}

static int json_hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int json_append_codepoint(char *value, size_t capacity, size_t *out,
                                 unsigned int codepoint)
{
    if (codepoint <= 0x7fU) {
        if (*out + 1 >= capacity) return 0;
        value[(*out)++] = (char)codepoint;
    } else if (codepoint <= 0x7ffU) {
        if (*out + 2 >= capacity) return 0;
        value[(*out)++] = (char)(0xc0U | (codepoint >> 6));
        value[(*out)++] = (char)(0x80U | (codepoint & 0x3fU));
    } else if (codepoint <= 0xffffU) {
        if (*out + 3 >= capacity) return 0;
        value[(*out)++] = (char)(0xe0U | (codepoint >> 12));
        value[(*out)++] = (char)(0x80U | ((codepoint >> 6) & 0x3fU));
        value[(*out)++] = (char)(0x80U | (codepoint & 0x3fU));
    } else if (codepoint <= 0x10ffffU) {
        if (*out + 4 >= capacity) return 0;
        value[(*out)++] = (char)(0xf0U | (codepoint >> 18));
        value[(*out)++] = (char)(0x80U | ((codepoint >> 12) & 0x3fU));
        value[(*out)++] = (char)(0x80U | ((codepoint >> 6) & 0x3fU));
        value[(*out)++] = (char)(0x80U | (codepoint & 0x3fU));
    } else {
        return 0;
    }
    return 1;
}

/* Decode one JSON string body into `value`, starting just after the opening
   quote, and return the cursor just past the closing quote. NULL means the
   string was not decodable: an unknown escape, a lone surrogate, an
   unescaped control character, or more bytes than `capacity` holds.

   One routine, because there were three. json_string decoded the whole escape
   set; json_string_array and the value side of json_string_object decoded
   \n, \r and \t and for anything else kept the escape's *letter* and dropped
   the backslash -- so a conforming client's \u001b arrived as the literal
   text `u001b`, and a session argument could not carry a control character
   at all. Two parsers for one wire format is the defect, not the particular
   escapes one of them was missing. */
static const char *json_unescape(const char *cursor, char *value,
                                 size_t capacity, size_t *length)
{
    size_t out = 0;

    if (cursor == NULL || value == NULL || capacity == 0)
        return NULL;
    while (*cursor != '\0' && *cursor != '"') {
        if (*cursor == '\\' && cursor[1] != '\0') {
            unsigned int codepoint;
            int high;
            int low;
            ++cursor;
            if (*cursor == 'n') {
                if (!json_append_codepoint(value, capacity, &out, '\n')) return NULL;
                ++cursor;
            } else if (*cursor == 'r') {
                if (!json_append_codepoint(value, capacity, &out, '\r')) return NULL;
                ++cursor;
            } else if (*cursor == 't') {
                if (!json_append_codepoint(value, capacity, &out, '\t')) return NULL;
                ++cursor;
            } else if (*cursor == 'b') {
                if (!json_append_codepoint(value, capacity, &out, '\b')) return NULL;
                ++cursor;
            } else if (*cursor == 'f') {
                if (!json_append_codepoint(value, capacity, &out, '\f')) return NULL;
                ++cursor;
            } else if (*cursor == '"' || *cursor == '\\' || *cursor == '/') {
                if (!json_append_codepoint(value, capacity, &out,
                                            (unsigned int)*cursor)) return NULL;
                ++cursor;
            } else if (*cursor == 'u') {
                high = json_hex_digit(cursor[1]);
                low = json_hex_digit(cursor[2]);
                if (high < 0 || low < 0 ||
                    json_hex_digit(cursor[3]) < 0 ||
                    json_hex_digit(cursor[4]) < 0)
                    return NULL;
                codepoint = ((unsigned int)high << 12) |
                    ((unsigned int)low << 8) |
                    ((unsigned int)json_hex_digit(cursor[3]) << 4) |
                    (unsigned int)json_hex_digit(cursor[4]);
                cursor += 5;
                if (codepoint >= 0xd800U && codepoint <= 0xdbffU) {
                    unsigned int trail;
                    if (cursor[0] != '\\' || cursor[1] != 'u') return NULL;
                    high = json_hex_digit(cursor[2]);
                    low = json_hex_digit(cursor[3]);
                    if (high < 0 || low < 0 ||
                        json_hex_digit(cursor[4]) < 0 ||
                        json_hex_digit(cursor[5]) < 0)
                        return NULL;
                    trail = ((unsigned int)high << 12) |
                        ((unsigned int)low << 8) |
                        ((unsigned int)json_hex_digit(cursor[4]) << 4) |
                        (unsigned int)json_hex_digit(cursor[5]);
                    if (trail < 0xdc00U || trail > 0xdfffU) return NULL;
                    codepoint = 0x10000U +
                        ((codepoint - 0xd800U) << 10) + trail - 0xdc00U;
                    cursor += 6;
                } else if (codepoint >= 0xdc00U && codepoint <= 0xdfffU) {
                    return NULL;
                }
                if (!json_append_codepoint(value, capacity, &out, codepoint)) return NULL;
            } else {
                return NULL;
            }
            continue;
        }
        if ((unsigned char)*cursor < 0x20U || out + 1 >= capacity)
            return NULL;
        value[out++] = *cursor++;
    }
    if (*cursor != '"')
        return NULL;
    value[out] = '\0';
    if (length != NULL)
        *length = out;
    return cursor + 1;
}

static int json_string(const char *json, const char *key, char *value,
                       size_t capacity)
{
    const char *cursor;
    size_t out = 0;

    cursor = json_value_cursor(json, key);
    if (cursor == NULL)
        return 0;
    if (*cursor != '"')
        return 0;
    if (json_unescape(cursor + 1, value, capacity, &out) == NULL)
        return 0;
    return out > 0;
}

static int json_int(const char *json, const char *key, int *value)
{
    const char *cursor;
    char *end;

    cursor = json_value_cursor(json, key);
    if (cursor == NULL)
        return 0;
    *value = (int)strtol(cursor, &end, 10);
    return end != cursor;
}

static int json_bool(const char *json, const char *key, int *value)
{
    const char *cursor;

    cursor = json_value_cursor(json, key);
    if (cursor == NULL)
        return 0;
    if (strncmp(cursor, "true", 4) == 0) {
        *value = 1;
        return 1;
    }
    if (strncmp(cursor, "false", 5) == 0) {
        *value = 0;
        return 1;
    }
    return 0;
}

static int json_object_slice(const char *cursor, char *out, size_t capacity);

/* The member `key` of `json` (at that object's own level, as
   json_key_cursor finds it) when its value is an object, copied whole into
   `out`: 1; 0 when there is no such member; -1 when its value is not an
   object or does not fit. How a field that belongs to a nested object is
   read (security review SR-20). */
static int json_object_member(const char *json, const char *key, char *out,
                              size_t capacity)
{
    const char *cursor = json_value_cursor(json, key);

    if (capacity > 0)
        out[0] = '\0';
    if (cursor == NULL)
        return 0;
    if (*cursor != '{')
        return -1;
    return json_object_slice(cursor, out, capacity) ? 1 : -1;
}

/* Parse the bounded topology placement array.  Placement is deliberately a
   small, closed object rather than a general JSON decoder: every member is
   required, coordinates are integers, and the caller validates completeness
   and display identity before mutating runtime state. */
static int json_output_placements(const char *json, char ids[][128],
                                  int *xs, int *ys, int limit)
{
    const char *cursor = json_key_cursor(json, "placements");
    int count = 0;

    if (cursor == NULL) return 0;
    cursor += strlen("\"placements\"");
    cursor = json_space(cursor);
    if (*cursor++ != ':') return -1;
    cursor = json_space(cursor);
    if (*cursor++ != '[') return -1;
    for (;;) {
        const char *object_start;
        const char *object_end;
        size_t object_length;
        char object[512];

        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
               *cursor == '\n' || *cursor == ',') ++cursor;
        if (*cursor == ']') return count;
        if (*cursor != '{' || count >= limit) return -1;
        object_start = cursor;
        object_end = strchr(object_start, '}');
        if (object_end == NULL) return -1;
        object_length = (size_t)(object_end - object_start + 1);
        if (object_length >= sizeof(object)) return -1;
        memcpy(object, object_start, object_length);
        object[object_length] = '\0';
        if (!json_string(object, "display_id", ids[count], 128) ||
            !json_int(object, "x", &xs[count]) ||
            !json_int(object, "y", &ys[count]))
            return -1;
        ++count;
        cursor = object_end + 1;
        cursor = json_space(cursor);
        if (*cursor != ',' && *cursor != ']') return -1;
    }
}

/* Parse a bounded JSON array of strings.  The API deliberately keeps process
   launch inputs small and explicit: this is not a general JSON implementation
   and must never allocate based on client-controlled counts. */
/* Session arguments and environment decode into one pool the caller sizes
   to the request: a decoded JSON string is never longer than its encoded
   form, so a pool of BLIT_REQUEST_SIZE holds every string a request can
   carry, however the client splits them. There is no per-string cap; the
   request size is the one bound. */
typedef struct {
    char *bytes;
    size_t capacity;
    size_t used;
} JsonStringPool;

static char *json_pool_decode(JsonStringPool *pool, const char **cursor)
{
    char *value;
    size_t length = 0;

    if (pool->used >= pool->capacity)
        return NULL;
    value = pool->bytes + pool->used;
    *cursor = json_unescape(*cursor, value, pool->capacity - pool->used,
                            &length);
    if (*cursor == NULL)
        return NULL;
    pool->used += length + 1;
    return value;
}

static int json_string_array(const char *json, const char *key,
                             JsonStringPool *pool, char **values, int limit)
{
    const char *cursor;
    int count = 0;

    cursor = json_value_cursor(json, key);
    if (cursor == NULL)
        return 0;
    if (*cursor++ != '[')
        return -1;
    for (;;) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
               *cursor == '\n' || *cursor == ',') ++cursor;
        if (*cursor == ']')
            return count;
        if (*cursor++ != '"' || count >= limit)
            return -1;
        values[count] = json_pool_decode(pool, &cursor);
        if (values[count] == NULL)
            return -1;
        ++count;
        cursor = json_space(cursor);
        if (*cursor != ',' && *cursor != ']')
            return -1;
    }
}

/* Parse the string-to-string environment object.  Values are applied over
   the inherited environment in the child, so PATH and the normal Hibr/Blit
   launch context remain available unless explicitly replaced. */
static int json_string_object(const char *json, const char *key,
                              JsonStringPool *pool, char **keys,
                              char **values, int limit)
{
    const char *cursor;
    int count = 0;

    cursor = json_value_cursor(json, key);
    if (cursor == NULL)
        return 0;
    if (*cursor++ != '{')
        return -1;
    for (;;) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
               *cursor == '\n' || *cursor == ',') ++cursor;
        if (*cursor == '}')
            return count;
        if (*cursor++ != '"' || count >= limit)
            return -1;
        keys[count] = json_pool_decode(pool, &cursor);
        if (keys[count] == NULL || keys[count][0] == '\0' ||
            strchr(keys[count], '=') != NULL)
            return -1;
        cursor = json_space(cursor);
        if (*cursor++ != ':')
            return -1;
        cursor = json_space(cursor);
        if (*cursor++ != '"')
            return -1;
        values[count] = json_pool_decode(pool, &cursor);
        if (values[count] == NULL)
            return -1;
        ++count;
        cursor = json_space(cursor);
        if (*cursor != ',' && *cursor != '}')
            return -1;
    }
}

static int parse_color(const char *text, uint32_t *color)
{
    unsigned int value;

    if (text[0] != '#' || strlen(text) != 7 ||
        sscanf(text + 1, "%06x", &value) != 1)
        return 0;
    *color = (uint32_t)value;
    return 1;
}

#endif
