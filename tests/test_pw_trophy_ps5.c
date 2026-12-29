/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "../native/pw_trophy_ps5.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int g_direct_rc;
static int g_relay_ok;
static int g_direct_calls;
static int g_relay_calls;
static int g_fallback_calls;
static char g_last_json[PW_TROPHY_JSON_MAX];
static char g_last_fallback[1024];

static int fake_direct(int32_t user, int logged, const char *json)
{
    assert(user == 0xFE && logged == 1);
    g_direct_calls++;
    snprintf(g_last_json, sizeof(g_last_json), "%s", json);
    return g_direct_rc;
}

static int fake_relay(const char *json, char *why, size_t why_size)
{
    g_relay_calls++;
    snprintf(g_last_json, sizeof(g_last_json), "%s", json);
    if (!g_relay_ok) {
        snprintf(why, why_size, "ECONNREFUSED");
        return 0;
    }
    return 1;
}

static int fake_fallback(const char *text)
{
    g_fallback_calls++;
    snprintf(g_last_fallback, sizeof(g_last_fallback), "%s", text);
    return 0;
}

static uint64_t fake_fs(const char *path, void *ctx)
{
    (void)ctx;
    if (strcmp(path, "/user/app/PLAY00001/sce_sys/icon0.png") == 0) return 4096;
    return 0;
}

static void reset(void)
{
    g_direct_calls = g_relay_calls = g_fallback_calls = 0;
    g_last_json[0] = g_last_fallback[0] = '\0';
}

int main(void)
{
    PwTrophyEvent ev;

    /* 1. Direct send succeeds -> relay and fallback are not called; icon falls back to icon0.png. */
    reset();
    g_direct_rc = 0;
    g_relay_ok = 1;
    PwTrophyPs5Config cfg = {
        .title_id = "PLAY00001",
        .prefix = "/data/playden/games/g1/prefix",
        .gap_ms = 1,
        .fallback_notify = fake_fallback,
        .direct_send = fake_direct,
        .relay_send = fake_relay,
        .file_size = fake_fs,
    };
    pw_trophy_ps5_init(&cfg);
    memset(&ev, 0, sizeof(ev));
    ev.kind = PW_TROPHY_KIND_UNLOCK;
    snprintf(ev.title, sizeof(ev.title), "First Blood");
    snprintf(ev.subtitle, sizeof(ev.subtitle), "Win your first match");
    assert(pw_trophy_ps5_post(&ev));
    pw_trophy_ps5_shutdown();
    assert(g_direct_calls == 1 && g_relay_calls == 0 && g_fallback_calls == 0);
    assert(strstr(g_last_json, "\"channelType\":\"Trophies\"") != NULL);
    assert(strstr(g_last_json, "/user/app/PLAY00001/sce_sys/icon0.png") != NULL);

    /* 2. Direct send unavailable (FW 11.40+ 0x80020063) -> falls back to 127.0.0.1:9021 relay. */
    reset();
    g_direct_rc = -1;
    g_relay_ok = 1;
    pw_trophy_ps5_init(&cfg);
    ev.kind = PW_TROPHY_KIND_PLATINUM;
    assert(pw_trophy_ps5_post(&ev));
    pw_trophy_ps5_shutdown();
    assert(g_direct_calls == 1 && g_relay_calls == 1 && g_fallback_calls == 0);
    assert(strstr(g_last_json, "psfx_platinum_trophy_toast") != NULL);

    /* 3. Both direct and relay fail -> falls back to plain kernel notification. */
    reset();
    g_direct_rc = -1;
    g_relay_ok = 0;
    pw_trophy_ps5_init(&cfg);
    assert(pw_trophy_ps5_post(&ev));
    pw_trophy_ps5_shutdown();
    assert(g_direct_calls == 1 && g_relay_calls == 1 && g_fallback_calls == 1);
    assert(strcmp(g_last_fallback, "First Blood: Win your first match") == 0);

    puts("test_pw_trophy_ps5: ok");
    return 0;
}
