/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_trophy_notify.h"

#include <string.h>

typedef struct JsonWriter {
    char *out;
    size_t cap;
    size_t len;
    int overflow;
} JsonWriter;

static void jw_put_char(JsonWriter *w, char c)
{
    if (w->overflow) return;
    if (w->len + 1 >= w->cap) {
        w->overflow = 1;
        return;
    }
    w->out[w->len++] = c;
    w->out[w->len] = '\0';
}

static void jw_put_raw(JsonWriter *w, const char *s)
{
    while (*s && !w->overflow) jw_put_char(w, *s++);
}

static void jw_put_string(JsonWriter *w, const char *s)
{
    static const char hex[] = "0123456789abcdef";

    jw_put_char(w, '"');
    for (; s && *s && !w->overflow; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            jw_put_char(w, '\\');
            jw_put_char(w, (char)c);
        } else if (c == '\n') {
            jw_put_raw(w, "\\n");
        } else if (c == '\r') {
            jw_put_raw(w, "\\r");
        } else if (c == '\t') {
            jw_put_raw(w, "\\t");
        } else if (c < 0x20u) {
            jw_put_raw(w, "\\u00");
            jw_put_char(w, hex[(c >> 4) & 0xfu]);
            jw_put_char(w, hex[c & 0xfu]);
        } else {
            jw_put_char(w, (char)c);
        }
    }
    jw_put_char(w, '"');
}

/* Copies field bytes [start, end) sanitizing control chars to spaces and
 * trimming trailing UTF-8 continuation bytes if truncated. */
static int copy_field(const char *src, size_t len, char *dst, size_t cap)
{
    size_t n = 0;
    int visible = 0;

    if (!cap) return 0;
    for (size_t i = 0; i < len && src[i] && n + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20u || c == 0x7fu) c = ' ';
        if (c > ' ') visible = 1;
        dst[n++] = (char)c;
    }
    /* Never cut inside a multibyte UTF-8 sequence. */
    if (n > 0 && n == cap - 1 && len > n) {
        size_t start = n;
        while (start > 0 && ((unsigned char)dst[start - 1] & 0xc0u) == 0x80u) start--;
        if (start > 0 && (unsigned char)dst[start - 1] >= 0xc0u) {
            const unsigned char lead = (unsigned char)dst[start - 1];
            const size_t need = lead >= 0xf0u ? 4u : lead >= 0xe0u ? 3u : 2u;
            if (n - (start - 1) < need) n = start - 1;
        }
    }
    dst[n] = '\0';
    return visible;
}

static int has_dotdot_component(const char *path)
{
    const char *p = path;

    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/' && *p != '\\') p++;
        if ((size_t)(p - seg) == 2 && seg[0] == '.' && seg[1] == '.') return 1;
    }
    return 0;
}

int pw_trophy_record_parse(const char *line, size_t length, PwTrophyEvent *out)
{
    size_t end = length;
    const char *p, *lim;
    const char *fields[5] = { NULL, NULL, NULL, NULL, NULL };
    size_t flens[5] = { 0, 0, 0, 0, 0 };
    unsigned count = 0;

    if (!line || !out) return 0;
    memset(out, 0, sizeof(*out));
    while (end > 0 && (line[end - 1] == '\n' || line[end - 1] == '\r')) end--;
    if (!end) return 0;

    p = line;
    lim = line + end;
    while (count < 5) {
        const char *tab = memchr(p, '\t', (size_t)(lim - p));
        fields[count] = p;
        if (!tab || count == 4) {
            flens[count] = (size_t)(lim - p);
            count++;
            break;
        }
        flens[count] = (size_t)(tab - p);
        count++;
        p = tab + 1;
    }
    if (count < 3) return 0;

    if (flens[0] == 6 && memcmp(fields[0], "unlock", 6) == 0) {
        out->kind = PW_TROPHY_KIND_UNLOCK;
    } else if (flens[0] == 8 && memcmp(fields[0], "platinum", 8) == 0) {
        out->kind = PW_TROPHY_KIND_PLATINUM;
    } else {
        return 0;
    }

    if (!copy_field(fields[1], flens[1], out->api_name, sizeof(out->api_name)) ||
        !copy_field(fields[2], flens[2], out->title, sizeof(out->title))) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    if (count >= 4)
        (void)copy_field(fields[3], flens[3], out->subtitle, sizeof(out->subtitle));
    if (count >= 5) {
        if (copy_field(fields[4], flens[4], out->icon, sizeof(out->icon)) &&
            has_dotdot_component(out->icon)) {
            out->icon[0] = '\0';
        }
    }
    return 1;
}

size_t pw_trophy_json_build(const PwTrophyEvent *event, const char *created_utc,
                            const char *notification_id, char *out, size_t out_size)
{
    JsonWriter w;
    const char *sound;

    if (!event || !event->title[0] || !created_utc || !created_utc[0] ||
        !notification_id || !notification_id[0] || !out || out_size < 2)
        return 0;

    w.out = out;
    w.cap = out_size;
    w.len = 0;
    w.overflow = 0;
    out[0] = '\0';

    sound = event->kind == PW_TROPHY_KIND_PLATINUM ? PW_TROPHY_SOUND_PLATINUM : PW_TROPHY_SOUND_UNLOCK;

    jw_put_raw(&w, "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\",\"channelType\":");
    jw_put_string(&w, PW_TROPHY_CHANNEL);
    jw_put_raw(&w, ",\"useCaseId\":\"IDC\",\"soundEffect\":");
    jw_put_string(&w, sound);
    jw_put_raw(&w, ",\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,\"viewData\":{");
    if (event->icon[0]) {
        jw_put_raw(&w, "\"icon\":{\"type\":\"Url\",\"parameters\":{\"url\":");
        jw_put_string(&w, event->icon);
        jw_put_raw(&w, "}},");
    }
    jw_put_raw(&w, "\"message\":{\"body\":");
    jw_put_string(&w, event->title);
    jw_put_raw(&w, "}");
    if (event->subtitle[0]) {
        jw_put_raw(&w, ",\"subMessage\":{\"body\":");
        jw_put_string(&w, event->subtitle);
        jw_put_raw(&w, "}");
    }
    jw_put_raw(&w, "}},\"createdDateTime\":");
    jw_put_string(&w, created_utc);
    jw_put_raw(&w, ",\"localNotificationId\":");
    jw_put_string(&w, notification_id);
    jw_put_raw(&w, "}");

    if (w.overflow) {
        out[0] = '\0';
        return 0;
    }
    return w.len;
}

static int join2(char *out, size_t cap, const char *a, const char *b)
{
    const size_t al = strlen(a), bl = strlen(b);

    if (al + bl >= cap) return 0;
    memcpy(out, a, al);
    memcpy(out + al, b, bl + 1);
    return 1;
}

static int join3(char *out, size_t cap, const char *a, const char *b, const char *c)
{
    const size_t al = strlen(a), bl = strlen(b), cl = strlen(c);

    if (al + bl + cl >= cap) return 0;
    memcpy(out, a, al);
    memcpy(out + al, b, bl);
    memcpy(out + al + bl, c, cl + 1);
    return 1;
}

/* Prefer /user/data/... over /data/... when SceShellUI can see the same file
 * there (OnionHEN setups lack /data inside SceShellUI). */
static int try_local_path(const char *path, PwTrophyFileSizeFn file_size, void *context,
                          char *out, size_t out_size)
{
    uint64_t size;

    if (!path || !path[0] || !file_size || has_dotdot_component(path)) return 0;
    if (strncmp(path, "/data/", 6) == 0) {
        char user_path[PW_TROPHY_ICON_MAX];
        if (join2(user_path, sizeof(user_path), "/user", path)) {
            const uint64_t a = file_size(path, context);
            const uint64_t b = file_size(user_path, context);
            if (b > 0 && (a == 0 || a == b)) {
                if (strlen(user_path) < out_size) {
                    memcpy(out, user_path, strlen(user_path) + 1);
                    return 1;
                }
            }
            if (a > 0 && strlen(path) < out_size) {
                memcpy(out, path, strlen(path) + 1);
                return 1;
            }
        }
        return 0;
    }
    if (strncmp(path, "/user/", 6) == 0) {
        size = file_size(path, context);
        if (size > 0 && strlen(path) < out_size) {
            memcpy(out, path, strlen(path) + 1);
            return 1;
        }
    }
    return 0;
}

static int valid_title_id(const char *title_id)
{
    if (!title_id || strlen(title_id) != 9) return 0;
    for (unsigned i = 0; i < 9; i++) {
        if (i < 4 ? (title_id[i] < 'A' || title_id[i] > 'Z')
                  : (title_id[i] < '0' || title_id[i] > '9'))
            return 0;
    }
    return 1;
}

int pw_trophy_resolve_icon(const char *requested_icon, const char *prefix,
                           const char *title_id, PwTrophyFileSizeFn file_size,
                           void *context, char *out, size_t out_size)
{
    if (!out || !out_size) return 0;
    out[0] = '\0';

    if (requested_icon && requested_icon[0]) {
        if (strncmp(requested_icon, "https://", 8) == 0 && strlen(requested_icon) < out_size) {
            memcpy(out, requested_icon, strlen(requested_icon) + 1);
            return 1;
        }
        if (((requested_icon[0] == 'C' || requested_icon[0] == 'c') &&
             requested_icon[1] == ':' &&
             (requested_icon[2] == '\\' || requested_icon[2] == '/')) &&
            prefix && prefix[0] && !has_dotdot_component(requested_icon + 2)) {
            char unix_path[PW_TROPHY_ICON_MAX];
            size_t base_len = strlen(prefix);
            while (base_len > 1 && prefix[base_len - 1] == '/') base_len--;
            if (base_len + 8 + strlen(requested_icon + 2) < sizeof(unix_path)) {
                size_t used = 0;
                memcpy(unix_path, prefix, base_len);
                used += base_len;
                memcpy(unix_path + used, "/drive_c", 8);
                used += 8;
                for (const char *p = requested_icon + 2; *p; p++)
                    unix_path[used++] = *p == '\\' ? '/' : *p;
                unix_path[used] = '\0';
                if (try_local_path(unix_path, file_size, context, out, out_size)) return 1;
            }
        } else if ((requested_icon[0] == 'Z' || requested_icon[0] == 'z') &&
                   requested_icon[1] == ':' &&
                   (requested_icon[2] == '\\' || requested_icon[2] == '/') &&
                   !has_dotdot_component(requested_icon + 2)) {
            char unix_path[PW_TROPHY_ICON_MAX];
            if (strlen(requested_icon + 2) < sizeof(unix_path)) {
                size_t used = 0;
                for (const char *p = requested_icon + 2; *p; p++)
                    unix_path[used++] = *p == '\\' ? '/' : *p;
                unix_path[used] = '\0';
                if (try_local_path(unix_path, file_size, context, out, out_size)) return 1;
            }
        } else if (requested_icon[0] == '/') {
            if (try_local_path(requested_icon, file_size, context, out, out_size)) return 1;
        }
    }

    /* Fallback: the game's own icon0.png logo. */
    if (valid_title_id(title_id) && file_size) {
        char candidate[PW_TROPHY_ICON_MAX];
        if (join3(candidate, sizeof(candidate), "/user/app/", title_id, "/sce_sys/icon0.png") &&
            try_local_path(candidate, file_size, context, out, out_size))
            return 1;
        if (join3(candidate, sizeof(candidate), "/data/homebrew/", title_id, "/sce_sys/icon0.png") &&
            try_local_path(candidate, file_size, context, out, out_size))
            return 1;
    }

    out[0] = '\0';
    return 0;
}

size_t pw_trophy_relay_find_marker(const uint8_t *elf, size_t elf_size)
{
    const size_t mlen = sizeof(PW_TROPHY_RELAY_MARKER) - 1;

    if (!elf || elf_size < PW_TROPHY_RELAY_ROOM) return (size_t)-1;
    for (size_t i = 0; i + PW_TROPHY_RELAY_ROOM <= elf_size; i++) {
        if (memcmp(elf + i, PW_TROPHY_RELAY_MARKER, mlen) != 0) continue;
        size_t j = i + mlen;
        while (j < i + PW_TROPHY_RELAY_ROOM && elf[j] == 0) j++;
        if (j == i + PW_TROPHY_RELAY_ROOM) return i;
    }
    return (size_t)-1;
}

int pw_trophy_relay_patch(const uint8_t *elf, size_t elf_size, size_t marker_offset,
                          const char *json, size_t json_len, uint8_t *out_elf,
                          size_t out_elf_size)
{
    if (!elf || !json || !out_elf || out_elf_size < elf_size) return 0;
    if (marker_offset == (size_t)-1 || marker_offset + PW_TROPHY_RELAY_ROOM > elf_size) return 0;
    if (json_len == 0 || json_len >= PW_TROPHY_RELAY_ROOM) return 0;
    memcpy(out_elf, elf, elf_size);
    memcpy(out_elf + marker_offset, json, json_len);
    out_elf[marker_offset + json_len] = 0;
    return 1;
}
