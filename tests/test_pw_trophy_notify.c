/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "../src/pw_trophy_notify.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct FakeFile {
    const char *path;
    uint64_t size;
} FakeFile;

static uint64_t fake_size(const char *path, void *ctx)
{
    const FakeFile *files = (const FakeFile *)ctx;

    for (size_t i = 0; files[i].path; i++)
        if (strcmp(files[i].path, path) == 0) return files[i].size;
    return 0;
}

static void test_record_parse(void)
{
    PwTrophyEvent ev;

    assert(pw_trophy_record_parse(
        "unlock\tACH_WAKE_UP\tWake Up Call\tSurvive the manual override\tC:\\playden\\trophy-icons\\a.png\n",
        strlen("unlock\tACH_WAKE_UP\tWake Up Call\tSurvive the manual override\tC:\\playden\\trophy-icons\\a.png\n"),
        &ev));
    assert(ev.kind == PW_TROPHY_KIND_UNLOCK);
    assert(strcmp(ev.api_name, "ACH_WAKE_UP") == 0);
    assert(strcmp(ev.title, "Wake Up Call") == 0);
    assert(strcmp(ev.subtitle, "Survive the manual override") == 0);
    assert(strcmp(ev.icon, "C:\\playden\\trophy-icons\\a.png") == 0);

    assert(pw_trophy_record_parse("platinum\tACH_FINAL\tMaster\tAll trophies unlocked\r\n",
                                  strlen("platinum\tACH_FINAL\tMaster\tAll trophies unlocked\r\n"), &ev));
    assert(ev.kind == PW_TROPHY_KIND_PLATINUM);
    assert(strcmp(ev.api_name, "ACH_FINAL") == 0);
    assert(strcmp(ev.title, "Master") == 0);
    assert(strcmp(ev.subtitle, "All trophies unlocked") == 0);
    assert(ev.icon[0] == '\0');

    /* Path traversal in icon is stripped, api_name/title/subtitle still accepted. */
    assert(pw_trophy_record_parse("unlock\tACH_SAFE\tSafe\tDesc\tC:\\playden\\..\\..\\etc\\passwd\n",
                                  strlen("unlock\tACH_SAFE\tSafe\tDesc\tC:\\playden\\..\\..\\etc\\passwd\n"), &ev));
    assert(strcmp(ev.api_name, "ACH_SAFE") == 0 && strcmp(ev.title, "Safe") == 0 && ev.icon[0] == '\0');

    /* Invalid kinds, missing api_name, and empty titles are rejected. */
    assert(!pw_trophy_record_parse("", 0, &ev));
    assert(!pw_trophy_record_parse("info\tACH_1\tHello\n", 17, &ev));
    assert(!pw_trophy_record_parse("unlock\t   \tTitle\tDesc\n", 22, &ev));
    assert(!pw_trophy_record_parse("unlock\tACH_1\t   \tDesc\n", 22, &ev));
    assert(!pw_trophy_record_parse("unlock\tACH_1\n", 13, &ev));
    assert(!pw_trophy_record_parse("unlock", 6, &ev));
}

static void test_json_build(void)
{
    PwTrophyEvent ev;
    char json[PW_TROPHY_JSON_MAX];
    size_t n;

    memset(&ev, 0, sizeof(ev));
    ev.kind = PW_TROPHY_KIND_UNLOCK;
    snprintf(ev.title, sizeof(ev.title), "Quote \"A\" \\ B");
    snprintf(ev.subtitle, sizeof(ev.subtitle), "Line 1\nLine 2");
    snprintf(ev.icon, sizeof(ev.icon), "/user/data/playden/badge.png");

    n = pw_trophy_json_build(&ev, "2026-12-28T20:00:00.000Z", "100000001", json, sizeof(json));
    assert(n > 0 && n == strlen(json));
    assert(strstr(json, "\"viewTemplateType\":\"InteractiveToastTemplateB\"") != NULL);
    assert(strstr(json, "\"channelType\":\"Trophies\"") != NULL);
    assert(strstr(json, "\"soundEffect\":\"psfx_trophy_toast\"") != NULL);
    assert(strstr(json, "\"url\":\"/user/data/playden/badge.png\"") != NULL);
    assert(strstr(json, "\"message\":{\"body\":\"Quote \\\"A\\\" \\\\ B\"}") != NULL);
    assert(strstr(json, "\"subMessage\":{\"body\":\"Line 1\\nLine 2\"}") != NULL);
    assert(strstr(json, "\"createdDateTime\":\"2026-12-28T20:00:00.000Z\"") != NULL);
    assert(strstr(json, "\"localNotificationId\":\"100000001\"") != NULL);

    /* Platinum sound + omitted optional fields. */
    memset(&ev, 0, sizeof(ev));
    ev.kind = PW_TROPHY_KIND_PLATINUM;
    snprintf(ev.title, sizeof(ev.title), "Platinum!");
    n = pw_trophy_json_build(&ev, "2026-12-28T20:00:00.000Z", "100000002", json, sizeof(json));
    assert(n > 0);
    assert(strstr(json, "\"soundEffect\":\"psfx_platinum_trophy_toast\"") != NULL);
    assert(strstr(json, "\"icon\"") == NULL);
    assert(strstr(json, "\"subMessage\"") == NULL);

    /* Small buffer fails safely. */
    assert(pw_trophy_json_build(&ev, "2026-12-28T20:00:00.000Z", "100000002", json, 32) == 0);
}

static void test_resolve_icon(void)
{
    static const FakeFile files[] = {
        { "/data/playden/games/g1/prefix/drive_c/playden/trophy-icons/1234.png", 4096 },
        { "/user/data/playden/games/g1/prefix/drive_c/playden/trophy-icons/1234.png", 4096 },
        { "/user/app/PLAY00001/sce_sys/icon0.png", 8192 },
        { "/data/homebrew/PLAY00002/sce_sys/icon0.png", 8192 },
        { "/user/data/homebrew/PLAY00002/sce_sys/icon0.png", 8192 },
        { NULL, 0 }
    };
    char out[PW_TROPHY_ICON_MAX];

    /* Windows C:\ path inside bottle translates to /user/data/... for SceShellUI. */
    assert(pw_trophy_resolve_icon("C:\\playden\\trophy-icons\\1234.png",
                                  "/data/playden/games/g1/prefix", "PLAY00001",
                                  fake_size, (void *)files, out, sizeof(out)));
    assert(strcmp(out, "/user/data/playden/games/g1/prefix/drive_c/playden/trophy-icons/1234.png") == 0);

    /* HTTPS URL passes straight through. */
    assert(pw_trophy_resolve_icon("https://shared.fastly.steamstatic.com/community_assets/images/apps/620/a.jpg",
                                  "/data/playden/games/g1/prefix", "PLAY00001",
                                  fake_size, (void *)files, out, sizeof(out)));
    assert(strcmp(out, "https://shared.fastly.steamstatic.com/community_assets/images/apps/620/a.jpg") == 0);

    /* Missing badge falls back to game logo in /user/app/<title_id>/sce_sys/icon0.png. */
    assert(pw_trophy_resolve_icon("C:\\playden\\trophy-icons\\missing.png",
                                  "/data/playden/games/g1/prefix", "PLAY00001",
                                  fake_size, (void *)files, out, sizeof(out)));
    assert(strcmp(out, "/user/app/PLAY00001/sce_sys/icon0.png") == 0);

    /* Empty icon falls back to /user/data/homebrew/<title_id>/sce_sys/icon0.png when /user/app absent. */
    assert(pw_trophy_resolve_icon("", "/data/playden/games/g1/prefix", "PLAY00002",
                                  fake_size, (void *)files, out, sizeof(out)));
    assert(strcmp(out, "/user/data/homebrew/PLAY00002/sce_sys/icon0.png") == 0);

    /* Unknown title with no icon yields empty string. */
    assert(!pw_trophy_resolve_icon("", "/data/playden/games/g1/prefix", "PLAY99999",
                                   fake_size, (void *)files, out, sizeof(out)));
    assert(out[0] == '\0');
}

static void test_relay_patch(void)
{
    const size_t total = 256 + PW_TROPHY_RELAY_ROOM + 128;
    uint8_t *elf = (uint8_t *)calloc(1, total);
    uint8_t *patched = (uint8_t *)calloc(1, total);
    const char *json = "{\"rawData\":{}}";
    size_t off;

    assert(elf && patched);
    memset(elf, 0xAB, 256);
    memcpy(elf + 256, PW_TROPHY_RELAY_MARKER, strlen(PW_TROPHY_RELAY_MARKER));
    memset(elf + 256 + PW_TROPHY_RELAY_ROOM, 0xCD, 128);

    off = pw_trophy_relay_find_marker(elf, total);
    assert(off == 256);
    assert(pw_trophy_relay_patch(elf, total, off, json, strlen(json), patched, total));
    assert(memcmp(patched + off, json, strlen(json) + 1) == 0);
    assert(patched[0] == 0xAB && patched[total - 1] == 0xCD);

    /* Corrupted padding is not matched. */
    elf[256 + PW_TROPHY_RELAY_ROOM - 1] = 1;
    assert(pw_trophy_relay_find_marker(elf, total) == (size_t)-1);

    free(elf);
    free(patched);
}

int main(void)
{
    test_record_parse();
    test_json_build();
    test_resolve_icon();
    test_relay_patch();
    puts("test_pw_trophy_notify: ok");
    return 0;
}
