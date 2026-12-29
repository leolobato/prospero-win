/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_TROPHY_PS5_H
#define PW_TROPHY_PS5_H
/*
 * Asynchronous PS5 official trophy toast dispatcher.
 *
 * Queues trophy events on a background worker thread (so the title's render
 * and pad loop never blocks), spaces rich toasts 6.5 s apart, resolves badge
 * icons with fallback to the game's icon0.png, and dispatches through:
 *   1. libSceNotification.sprx (sceNotificationSend) directly when allowed
 *   2. Embedded notify_relay.elf streamed to elfldr on 127.0.0.1:9021
 *   3. Fallback plain kernel notification callback if neither is available
 */
#include "../src/pw_trophy_notify.h"

#include <stdint.h>

typedef struct PwTrophyPs5Config {
    const char *title_id;
    const char *prefix;
    uint32_t gap_ms;    /* 0 -> default 6500 ms */
    void (*log)(const char *line);
    int (*fallback_notify)(const char *text);
#ifdef PW_TROPHY_PS5_HOST_TEST
    /* Test hooks replacing PS5 kernel / ELF-loader calls. */
    int (*direct_send)(int32_t user_id, int logged, const char *json);
    int (*relay_send)(const char *json, char *why, size_t why_size);
    PwTrophyFileSizeFn file_size;
    void *file_size_ctx;
#endif
} PwTrophyPs5Config;

void pw_trophy_ps5_init(const PwTrophyPs5Config *config);
/* Non-blocking enqueue. Returns 1 if queued, 0 if invalid or queue full. */
int pw_trophy_ps5_post(const PwTrophyEvent *event);
#ifdef PW_TROPHY_PS5_HOST_TEST
/* Drains queued events and stops the worker thread (for clean unit tests). */
void pw_trophy_ps5_shutdown(void);
#endif

#endif
