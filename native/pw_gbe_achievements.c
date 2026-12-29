/* SPDX-License-Identifier: LGPL-2.1-or-later */
#define _DEFAULT_SOURCE
#include "pw_gbe_achievements.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PW_GBE_MAX_FILE_BYTES = 512 * 1024 };

static uint64_t fnv1a_64(const char *s)
{
    uint64_t h = 14695981039346656037ULL;

    for (; s && *s; s++)
        h = (h ^ (uint8_t)*s) * 1099511628211ULL;
    return h;
}

static int seen_has(const PwGbeAchievements *w, uint64_t hash)
{
    for (size_t i = 0; i < w->seen_count; i++)
        if (w->seen[i] == hash) return 1;
    return 0;
}

static int seen_add(PwGbeAchievements *w, uint64_t hash)
{
    if (seen_has(w, hash)) return 0;
    if (w->seen_count >= PW_GBE_MAX_ENTRIES) return 1;
    if (w->seen_count == w->seen_cap) {
        size_t next = w->seen_cap ? w->seen_cap * 2 : 64;
        if (next > PW_GBE_MAX_ENTRIES) next = PW_GBE_MAX_ENTRIES;
        uint64_t *grown = (uint64_t *)realloc(w->seen, next * sizeof(uint64_t));
        if (!grown) return 1;
        w->seen = grown;
        w->seen_cap = next;
    }
    w->seen[w->seen_count++] = hash;
    return 1;
}

static char *read_file_bounded(const char *path, size_t *out_len)
{
    int fd;
    struct stat st;
    char *buf;
    size_t total = 0;

    if (out_len) *out_len = 0;
    if (!path || !path[0]) return NULL;
    fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return NULL;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > PW_GBE_MAX_FILE_BYTES) {
        close(fd);
        return NULL;
    }
    buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    while (total < (size_t)st.st_size) {
        const ssize_t n = read(fd, buf + total, (size_t)st.st_size - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    if (out_len) *out_len = total;
    return buf;
}

static void copy_clean(const char *src, size_t len, char *dst, size_t cap)
{
    size_t n = 0;

    if (!cap) return;
    for (size_t i = 0; i < len && src[i] && n + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20u || c == 0x7fu) c = ' ';
        dst[n++] = (char)c;
    }
    dst[n] = '\0';
}

/* Loads Playden's <prefix>/drive_c/playden/achievements-meta.tsv:
 *   <api_name>\t<display_name>\t<description>\t<icon_path_or_url>\n */
static void load_meta_tsv(PwGbeAchievements *w)
{
    size_t len = 0;
    char *data = read_file_bounded(w->meta_path, &len);
    size_t cap = 0;
    const char *p, *end;

    if (!data) return;
    p = data;
    end = data + len;
    while (p < end && w->meta_count < PW_GBE_MAX_ENTRIES) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        const char *fields[4] = { NULL, NULL, NULL, NULL };
        size_t flens[4] = { 0, 0, 0, 0 };
        const char *cur = p;
        unsigned count = 0;

        while (line_end > p && line_end[-1] == '\r') line_end--;
        while (count < 4 && cur <= line_end) {
            const char *tab = (const char *)memchr(cur, '\t', (size_t)(line_end - cur));
            fields[count] = cur;
            flens[count] = tab ? (size_t)(tab - cur) : (size_t)(line_end - cur);
            count++;
            if (!tab) break;
            cur = tab + 1;
        }
        if (count >= 2 && flens[0] > 0 && fields[0][0] != '#') {
            if (w->meta_count == cap) {
                size_t next = cap ? cap * 2 : 64;
                if (next > PW_GBE_MAX_ENTRIES) next = PW_GBE_MAX_ENTRIES;
                PwGbeMetaEntry *grown = (PwGbeMetaEntry *)realloc(w->meta, next * sizeof(*grown));
                if (!grown) break;
                w->meta = grown;
                cap = next;
            }
            PwGbeMetaEntry *e = &w->meta[w->meta_count];
            memset(e, 0, sizeof(*e));
            copy_clean(fields[0], flens[0], e->api_name, sizeof(e->api_name));
            e->name_hash = fnv1a_64(e->api_name);
            copy_clean(fields[1], flens[1], e->title, sizeof(e->title));
            if (count >= 3) copy_clean(fields[2], flens[2], e->subtitle, sizeof(e->subtitle));
            if (count >= 4) copy_clean(fields[3], flens[3], e->icon, sizeof(e->icon));
            if (e->api_name[0]) w->meta_count++;
        }
        p = nl ? nl + 1 : end;
    }
    free(data);
}

/* ---- Minimal strict JSON scanner for gbe_fork's achievements.json ---- */

typedef struct JsonCursor {
    const char *p;
    const char *end;
} JsonCursor;

static void skip_ws(JsonCursor *c)
{
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n'))
        c->p++;
}

static int parse_json_string(JsonCursor *c, char *out, size_t cap)
{
    size_t n = 0;

    skip_ws(c);
    if (c->p >= c->end || *c->p != '"') return 0;
    c->p++;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && cap) out[n] = '\0';
            return 1;
        }
        if (ch == '\\') {
            if (c->p >= c->end) return 0;
            ch = *c->p++;
            switch (ch) {
                case '"': case '\\': case '/': break;
                case 'n': ch = '\n'; break;
                case 'r': ch = '\r'; break;
                case 't': ch = '\t'; break;
                case 'u':
                    if ((size_t)(c->end - c->p) < 4) return 0;
                    c->p += 4;
                    ch = '?';
                    break;
                default: break;
            }
        }
        if (out && cap && n + 1 < cap) out[n++] = ch;
    }
    return 0;
}

static void skip_json_value(JsonCursor *c, int depth);

static void skip_json_container(JsonCursor *c, char open_ch, char close_ch, int depth)
{
    if (depth > 16) {
        c->p = c->end;
        return;
    }
    c->p++;
    for (;;) {
        skip_ws(c);
        if (c->p >= c->end) return;
        if (*c->p == close_ch) {
            c->p++;
            return;
        }
        if (open_ch == '{') {
            if (!parse_json_string(c, NULL, 0)) {
                c->p = c->end;
                return;
            }
            skip_ws(c);
            if (c->p >= c->end || *c->p != ':') {
                c->p = c->end;
                return;
            }
            c->p++;
        }
        skip_json_value(c, depth + 1);
        skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        if (c->p < c->end && *c->p == close_ch) {
            c->p++;
            return;
        }
        c->p = c->end;
        return;
    }
}

static void skip_json_value(JsonCursor *c, int depth)
{
    skip_ws(c);
    if (c->p >= c->end) return;
    if (*c->p == '"') {
        (void)parse_json_string(c, NULL, 0);
    } else if (*c->p == '{') {
        skip_json_container(c, '{', '}', depth);
    } else if (*c->p == '[') {
        skip_json_container(c, '[', ']', depth);
    } else {
        while (c->p < c->end && *c->p != ',' && *c->p != '}' && *c->p != ']' &&
               *c->p != ' ' && *c->p != '\t' && *c->p != '\r' && *c->p != '\n')
            c->p++;
    }
}

/* Parses an achievement entry object `{ "earned": true, ... }`, setting
 * *earned_out = 1 when "earned" is true or 1. */
static int parse_entry_object(JsonCursor *c, int *earned_out)
{
    *earned_out = 0;
    skip_ws(c);
    if (c->p >= c->end || *c->p != '{') {
        skip_json_value(c, 0);
        return 1;
    }
    c->p++;
    for (;;) {
        char key[64];
        skip_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == '}') {
            c->p++;
            return 1;
        }
        if (!parse_json_string(c, key, sizeof(key))) return 0;
        skip_ws(c);
        if (c->p >= c->end || *c->p != ':') return 0;
        c->p++;
        skip_ws(c);
        if (strcmp(key, "earned") == 0) {
            if ((size_t)(c->end - c->p) >= 4 && memcmp(c->p, "true", 4) == 0) {
                *earned_out = 1;
                c->p += 4;
            } else if (c->p < c->end && *c->p == '1' &&
                       (c->p + 1 == c->end || c->p[1] == ',' || c->p[1] == '}' ||
                        c->p[1] == ' ' || c->p[1] == '\r' || c->p[1] == '\n')) {
                *earned_out = 1;
                c->p++;
            } else {
                skip_json_value(c, 1);
            }
        } else {
            skip_json_value(c, 1);
        }
        skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            return 1;
        }
        return 0;
    }
}

size_t pw_gbe_parse_earned_json(const char *json, size_t len,
                                void (*on_earned)(const char *api_name, void *ctx),
                                void *ctx)
{
    JsonCursor c = { json, json ? json + len : NULL };
    size_t earned_total = 0;

    if (!json || !len) return 0;
    /* Skip UTF-8 BOM if present. */
    if (len >= 3 && (unsigned char)json[0] == 0xef &&
        (unsigned char)json[1] == 0xbb && (unsigned char)json[2] == 0xbf)
        c.p += 3;
    skip_ws(&c);
    if (c.p >= c.end || *c.p != '{') return 0;
    c.p++;
    for (;;) {
        char api_name[129];
        int earned = 0;
        skip_ws(&c);
        if (c.p >= c.end) break;
        if (*c.p == '}') break;
        if (!parse_json_string(&c, api_name, sizeof(api_name))) break;
        skip_ws(&c);
        if (c.p >= c.end || *c.p != ':') break;
        c.p++;
        if (!parse_entry_object(&c, &earned)) break;
        if (earned && api_name[0]) {
            earned_total++;
            if (on_earned) on_earned(api_name, ctx);
        }
        skip_ws(&c);
        if (c.p < c.end && *c.p == ',') {
            c.p++;
            continue;
        }
        break;
    }
    return earned_total;
}

static const char *active_save_path(const PwGbeAchievements *w, struct stat *st_out)
{
    if (w->save_primary[0] && stat(w->save_primary, st_out) == 0 && S_ISREG(st_out->st_mode))
        return w->save_primary;
    if (w->save_fallback[0] && stat(w->save_fallback, st_out) == 0 && S_ISREG(st_out->st_mode))
        return w->save_fallback;
    return NULL;
}

static void record_initial(const char *api_name, void *ctx)
{
    PwGbeAchievements *w = (PwGbeAchievements *)ctx;

    (void)seen_add(w, fnv1a_64(api_name));
}

void pw_gbe_achievements_init(PwGbeAchievements *watcher, const char *prefix, uint32_t app_id)
{
    struct stat st;
    const char *path;

    if (!watcher) return;
    memset(watcher, 0, sizeof(*watcher));
    if (!prefix || !prefix[0] || !app_id) return;

    if (snprintf(watcher->save_primary, sizeof(watcher->save_primary),
                 "%s/drive_c/Program Files (x86)/Steam/userdata/0/%u/achievements.json",
                 prefix, app_id) >= (int)sizeof(watcher->save_primary))
        watcher->save_primary[0] = '\0';
    if (snprintf(watcher->save_fallback, sizeof(watcher->save_fallback),
                 "%s/drive_c/users/prospero/AppData/Roaming/GSE Saves/%u/achievements.json",
                 prefix, app_id) >= (int)sizeof(watcher->save_fallback))
        watcher->save_fallback[0] = '\0';
    if (snprintf(watcher->meta_path, sizeof(watcher->meta_path),
                 "%s/drive_c/playden/achievements-meta.tsv", prefix) >= (int)sizeof(watcher->meta_path))
        watcher->meta_path[0] = '\0';
    if (snprintf(watcher->icons_dir, sizeof(watcher->icons_dir),
                 "%s/drive_c/playden/trophy-icons", prefix) >= (int)sizeof(watcher->icons_dir))
        watcher->icons_dir[0] = '\0';

    watcher->active = 1;
    load_meta_tsv(watcher);

    /* Snapshot already-unlocked achievements so startup never replays old unlocks. */
    path = active_save_path(watcher, &st);
    if (path) {
        size_t len = 0;
        char *buf = read_file_bounded(path, &len);
        if (buf) {
            (void)pw_gbe_parse_earned_json(buf, len, record_initial, watcher);
            free(buf);
        }
        watcher->last_mtime = (int64_t)st.st_mtime;
        watcher->last_size = (uint64_t)st.st_size;
        watcher->has_stat = 1;
    }
}

void pw_gbe_achievements_close(PwGbeAchievements *watcher)
{
    if (!watcher) return;
    free(watcher->meta);
    free(watcher->seen);
    memset(watcher, 0, sizeof(*watcher));
}

typedef struct PollEmitCtx {
    PwGbeAchievements *watcher;
    PwGbeUnlockFn on_unlock;
    void *user_ctx;
    size_t earned_total;
    size_t newly_unlocked_count;
    char newly_unlocked[32][129];
} PollEmitCtx;

static void collect_new(const char *api_name, void *ctx)
{
    PollEmitCtx *p = (PollEmitCtx *)ctx;
    const uint64_t hash = fnv1a_64(api_name);

    if (!seen_add(p->watcher, hash)) return;
    if (p->newly_unlocked_count < 32) {
        snprintf(p->newly_unlocked[p->newly_unlocked_count],
                 sizeof(p->newly_unlocked[0]), "%s", api_name);
        p->newly_unlocked_count++;
    }
}

static const PwGbeMetaEntry *find_meta(const PwGbeAchievements *w, const char *api_name)
{
    const uint64_t hash = fnv1a_64(api_name);

    for (size_t i = 0; i < w->meta_count; i++) {
        if (w->meta[i].name_hash == hash && strcmp(w->meta[i].api_name, api_name) == 0)
            return &w->meta[i];
    }
    return NULL;
}

void pw_gbe_achievements_poll(PwGbeAchievements *watcher, uint64_t now_ms,
                              PwGbeUnlockFn on_unlock, void *context)
{
    struct stat st;
    const char *path;
    size_t len = 0;
    char *buf;
    PollEmitCtx emit;

    if (!watcher || !watcher->active || !on_unlock) return;
    if (now_ms < watcher->next_poll_ms) return;
    watcher->next_poll_ms = now_ms + PW_GBE_POLL_MS;

    path = active_save_path(watcher, &st);
    if (!path) return;
    if (watcher->has_stat && watcher->last_mtime == (int64_t)st.st_mtime &&
        watcher->last_size == (uint64_t)st.st_size)
        return;

    buf = read_file_bounded(path, &len);
    if (!buf) return;
    watcher->last_mtime = (int64_t)st.st_mtime;
    watcher->last_size = (uint64_t)st.st_size;
    watcher->has_stat = 1;

    memset(&emit, 0, sizeof(emit));
    emit.watcher = watcher;
    emit.on_unlock = on_unlock;
    emit.user_ctx = context;
    emit.earned_total = pw_gbe_parse_earned_json(buf, len, collect_new, &emit);
    free(buf);

    for (size_t i = 0; i < emit.newly_unlocked_count; i++) {
        const char *api_name = emit.newly_unlocked[i];
        const PwGbeMetaEntry *meta = find_meta(watcher, api_name);
        PwTrophyEvent ev;

        memset(&ev, 0, sizeof(ev));
        snprintf(ev.api_name, sizeof(ev.api_name), "%s", api_name);
        /* Play the platinum sound when the final achievement completes the set. */
        const int is_last_new = (i + 1 == emit.newly_unlocked_count);
        if (is_last_new && watcher->meta_count > 0 && emit.earned_total >= watcher->meta_count)
            ev.kind = PW_TROPHY_KIND_PLATINUM;
        else
            ev.kind = PW_TROPHY_KIND_UNLOCK;

        if (meta && meta->title[0]) {
            snprintf(ev.title, sizeof(ev.title), "%s", meta->title);
            snprintf(ev.subtitle, sizeof(ev.subtitle), "%s", meta->subtitle);
        } else {
            snprintf(ev.title, sizeof(ev.title), "%s", api_name);
            snprintf(ev.subtitle, sizeof(ev.subtitle), "Achievement unlocked");
        }

        /* Prefer a local cached PNG badge if present, else the metadata icon URL/path
         * (pw_trophy_ps5 will fall back to the game's icon0.png if absent/empty). */
        if (watcher->icons_dir[0]) {
            char local_icon[PW_TROPHY_ICON_MAX];
            struct stat ist;
            if (snprintf(local_icon, sizeof(local_icon), "%s/%016llx.png",
                         watcher->icons_dir, (unsigned long long)fnv1a_64(api_name)) < (int)sizeof(local_icon) &&
                stat(local_icon, &ist) == 0 && S_ISREG(ist.st_mode) && ist.st_size > 0) {
                snprintf(ev.icon, sizeof(ev.icon), "%s", local_icon);
            }
        }
        if (!ev.icon[0] && meta && meta->icon[0])
            snprintf(ev.icon, sizeof(ev.icon), "%s", meta->icon);

        on_unlock(&ev, context);
    }
}
