/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_GBE_ACHIEVEMENTS_H
#define PW_GBE_ACHIEVEMENTS_H
/*
 * Offline Steam achievement watcher for gbe_fork (Goldberg Steam Emulator).
 *
 * Watches the game bottle's achievements.json file written by gbe_fork
 * (<prefix>/drive_c/Program Files (x86)/Steam/userdata/0/<app_id>/achievements.json,
 * or GSE Saves fallback) and resolves display names, descriptions and badge
 * icons from <prefix>/drive_c/playden/achievements-meta.tsv written by Playden.
 *
 * Achievements already earned when the game starts are snapshotted and never
 * re-notified; new unlocks invoke the callback with a PwTrophyEvent.
 */
#include "../src/pw_trophy_notify.h"

#include <stddef.h>
#include <stdint.h>

enum {
    PW_GBE_POLL_MS = 1000,
    PW_GBE_MAX_ENTRIES = 2048
};

typedef struct PwGbeMetaEntry {
    uint64_t name_hash;
    char api_name[129];
    char title[PW_TROPHY_TITLE_MAX];
    char subtitle[PW_TROPHY_SUBTITLE_MAX];
    char icon[PW_TROPHY_ICON_MAX];
} PwGbeMetaEntry;

typedef struct PwGbeAchievements {
    char save_primary[512];
    char save_fallback[512];
    char meta_path[512];
    char icons_dir[512];
    PwGbeMetaEntry *meta;
    size_t meta_count;
    uint64_t *seen;
    size_t seen_count;
    size_t seen_cap;
    int64_t last_mtime;
    uint64_t last_size;
    int has_stat;
    uint64_t next_poll_ms;
    int active;
} PwGbeAchievements;

typedef void (*PwGbeUnlockFn)(const PwTrophyEvent *event, void *context);

/* Initializes the watcher for a Steam game running without the online helper,
 * loading achievements-meta.tsv (if present) and snapshotting any achievements
 * already earned before the game starts. */
void pw_gbe_achievements_init(PwGbeAchievements *watcher, const char *prefix, uint32_t app_id);

/* Releases heap memory held by the watcher. */
void pw_gbe_achievements_close(PwGbeAchievements *watcher);

/* Polls achievements.json at most once per PW_GBE_POLL_MS. Emits one
 * PwTrophyEvent per newly unlocked achievement via on_unlock. */
void pw_gbe_achievements_poll(PwGbeAchievements *watcher, uint64_t now_ms,
                              PwGbeUnlockFn on_unlock, void *context);

/* Parses gbe_fork's achievements.json buffer and reports each earned entry's
 * API name to callback(api_name, ctx). Returns total earned count. */
size_t pw_gbe_parse_earned_json(const char *json, size_t len,
                                void (*on_earned)(const char *api_name, void *ctx),
                                void *ctx);

#endif
