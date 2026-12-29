/* SPDX-License-Identifier: LGPL-2.1-or-later */
#define _DEFAULT_SOURCE
#include "../native/pw_gbe_achievements.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

static PwTrophyEvent g_events[8];
static size_t g_event_count;

static void on_unlock(const PwTrophyEvent *ev, void *ctx)
{
    (void)ctx;
    if (g_event_count < 8) g_events[g_event_count++] = *ev;
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(text, 1, strlen(text), f) == strlen(text));
    fclose(f);
}

static void mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

int main(void)
{
    char tmpl[] = "/tmp/pw-gbe-test-XXXXXX";
    char *root = mkdtemp(tmpl);
    char dir[512], save_path[512], meta_path[512];
    PwGbeAchievements watcher;

    assert(root != NULL);
    snprintf(dir, sizeof(dir), "%s/drive_c/Program Files (x86)/Steam/userdata/0/620", root);
    mkdir_p(dir);
    snprintf(dir, sizeof(dir), "%s/drive_c/playden", root);
    mkdir_p(dir);

    snprintf(save_path, sizeof(save_path),
             "%s/drive_c/Program Files (x86)/Steam/userdata/0/620/achievements.json", root);
    snprintf(meta_path, sizeof(meta_path), "%s/drive_c/playden/achievements-meta.tsv", root);

    /* Two achievements in the game's metadata schema (6-column format with hidden + rarity). */
    write_file(meta_path,
               "ACH_ONE\tWake Up Call\tSurvive the override\thttps://shared.fastly.steamstatic.com/community_assets/images/apps/620/1.jpg\t0\t62.5\n"
               "ACH_TWO\tYou Monster\tReunite with GLaDOS\thttps://shared.fastly.steamstatic.com/community_assets/images/apps/620/2.jpg\t1\t14.2\n");

    /* ACH_ONE is already earned before launch. */
    write_file(save_path,
               "{\n"
               "  \"ACH_ONE\": { \"earned\": true, \"earned_time\": 1700000000 },\n"
               "  \"ACH_TWO\": { \"earned\": false, \"earned_time\": 0 }\n"
               "}\n");

    pw_gbe_achievements_init(&watcher, root, 620);
    assert(watcher.active && watcher.meta_count == 2);

    /* First poll with unchanged file emits nothing (startup snapshot respected). */
    g_event_count = 0;
    pw_gbe_achievements_poll(&watcher, 1000, on_unlock, NULL);
    assert(g_event_count == 0);

    /* Now ACH_TWO unlocks (completing 2/2 -> Platinum!). */
    write_file(save_path,
               "{\n"
               "  \"ACH_ONE\": { \"earned\": true, \"earned_time\": 1700000000 },\n"
               "  \"ACH_TWO\": { \"earned\": true, \"earned_time\": 1700000123 }\n"
               "}\n");
    struct utimbuf ut = { 1700000200, 1700000200 };
    utime(save_path, &ut);

    /* Poll throttled before 2000 ms. */
    pw_gbe_achievements_poll(&watcher, 1500, on_unlock, NULL);
    assert(g_event_count == 0);

    /* Poll at 2000 ms emits ACH_TWO with api_name, real display name, desc, badge URL, and Platinum sound! */
    pw_gbe_achievements_poll(&watcher, 2000, on_unlock, NULL);
    assert(g_event_count == 1);
    assert(g_events[0].kind == PW_TROPHY_KIND_PLATINUM);
    assert(strcmp(g_events[0].api_name, "ACH_TWO") == 0);
    assert(strcmp(g_events[0].title, "You Monster") == 0);
    assert(strcmp(g_events[0].subtitle, "Reunite with GLaDOS") == 0);
    assert(strcmp(g_events[0].icon,
                  "https://shared.fastly.steamstatic.com/community_assets/images/apps/620/2.jpg") == 0);

    /* Polling again does not duplicate. */
    pw_gbe_achievements_poll(&watcher, 4000, on_unlock, NULL);
    assert(g_event_count == 1);

    /* Unknown achievement not in metadata still notifies with API name and empty icon (fallback to icon0.png). */
    write_file(save_path,
               "{\n"
               "  \"ACH_ONE\": { \"earned\": true },\n"
               "  \"ACH_TWO\": { \"earned\": true },\n"
               "  \"ACH_SECRET\": { \"earned\": 1 }\n"
               "}\n");
    ut.actime = ut.modtime = 1700000300;
    utime(save_path, &ut);
    pw_gbe_achievements_poll(&watcher, 5000, on_unlock, NULL);
    assert(g_event_count == 2);
    assert(strcmp(g_events[1].api_name, "ACH_SECRET") == 0);
    assert(strcmp(g_events[1].title, "ACH_SECRET") == 0);
    assert(strcmp(g_events[1].subtitle, "Achievement unlocked") == 0);
    assert(g_events[1].icon[0] == '\0');

    pw_gbe_achievements_close(&watcher);

    /* Fallback path uses the bottle's "prospero" Windows user (not "steamuser"). */
    char tmpl2[] = "/tmp/pw-gbe-prospero-XXXXXX";
    char *root2 = mkdtemp(tmpl2);
    assert(root2 != NULL);
    snprintf(dir, sizeof(dir), "%s/drive_c/users/prospero/AppData/Roaming/GSE Saves/777", root2);
    mkdir_p(dir);
    snprintf(save_path, sizeof(save_path),
             "%s/drive_c/users/prospero/AppData/Roaming/GSE Saves/777/achievements.json", root2);
    write_file(save_path, "{}\n");
    pw_gbe_achievements_init(&watcher, root2, 777);
    assert(watcher.active);
    write_file(save_path, "{ \"ACH_PROSPERO\": { \"earned\": true } }\n");
    ut.actime = ut.modtime = 1700000400;
    utime(save_path, &ut);
    g_event_count = 0;
    pw_gbe_achievements_poll(&watcher, 2000, on_unlock, NULL);
    assert(g_event_count == 1 && strcmp(g_events[0].api_name, "ACH_PROSPERO") == 0);
    pw_gbe_achievements_close(&watcher);

    puts("test_pw_gbe_achievements: ok");
    return 0;
}
