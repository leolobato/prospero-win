/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Notification relay payload: posts one rich PS5 toast through
 * libSceNotification.sprx from a system process started by elfldr on
 * 127.0.0.1:9021.
 *
 * Homebrew titles on newer PS5 firmwares (11.40+) are refused when loading
 * libSceNotification.sprx directly (0x80020063). A payload started by the
 * ELF loader runs in a system process where the library loads cleanly.
 * The title embeds this ELF, overwrites g_payload starting at its marker
 * with the NUL-terminated JSON toast, and streams it to 127.0.0.1:9021.
 */
#include <stdbool.h>
#include <unistd.h>

int sceNotificationSend(int userId, bool isLogged, const char *payload);

/* Initialized so the whole array lives in .data inside the ELF image and can
 * be located by marker + trailing zero padding. volatile prevents the compiler
 * from assuming the bytes still hold the marker at runtime. */
__attribute__((used)) volatile char g_payload[16384] = "PW-NOTIFY-RELAY-JSON-V1";

int main(void)
{
    if (g_payload[0] != '{')
        return 1;
    /* 0xFE = SCE_NOTIFICATION_LOCAL_USER_ID_SYSTEM; isLogged must be true or
     * SceShellUI silently drops the toast. */
    const int rc = sceNotificationSend(0xFE, true, (const char *)g_payload);
    /* libSceNotification dispatches asynchronously on an internal thread;
     * returning immediately unloads the PRX under that thread (SIGSEGV). Wait
     * for dispatch to complete, then terminate with _exit(). */
    sleep(3);
    _exit(rc == 0 ? 0 : 2);
}
