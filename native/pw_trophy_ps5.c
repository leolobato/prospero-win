/* SPDX-License-Identifier: LGPL-2.1-or-later */
#define _DEFAULT_SOURCE
#include "pw_trophy_ps5.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PW_TROPHY_PS5_HOST_TEST
extern int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                                    uint32_t flags, void *opt, int *res);
extern int sceKernelDlsym(int handle, const char *symbol, void **addrp);
#endif

#ifdef PW_NOTIFY_RELAY_ELF
__asm__(".section .rodata.pw_notify_relay_elf,\"a\",@progbits\n"
        ".balign 16\n"
        ".global pw_notify_relay_elf\npw_notify_relay_elf:\n"
        ".incbin \"" PW_NOTIFY_RELAY_ELF "\"\n"
        ".global pw_notify_relay_elf_end\npw_notify_relay_elf_end:\n"
        ".byte 0\n"
        ".previous\n");
extern const uint8_t pw_notify_relay_elf[];
extern const uint8_t pw_notify_relay_elf_end[];
#endif

enum {
    PW_TROPHY_QUEUE_MAX = 32,
    PW_TROPHY_DEFAULT_GAP_MS = 6500,
    PW_TROPHY_USER_SYSTEM = 0xFE,
    PW_TROPHY_RELAY_PORT = 9021,
    PW_TROPHY_CONNECT_MS = 500,
    PW_TROPHY_DONE_MS = 5000
};

typedef int (*SceNotificationSendFn)(int32_t user_id, bool logged, const char *payload);

static struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t worker;
    int initialized;
    int thread_started;
    int stopping;
    PwTrophyEvent queue[PW_TROPHY_QUEUE_MAX];
    unsigned head;
    unsigned count;
    uint64_t last_sent_ms;
    uint32_t seq;
    char title_id[16];
    char prefix[512];
    uint32_t gap_ms;
    void (*log)(const char *line);
    int (*fallback_notify)(const char *text);
#ifdef PW_TROPHY_PS5_HOST_TEST
    int (*direct_send)(int32_t user_id, int logged, const char *json);
    int (*relay_send)(const char *json, char *why, size_t why_size);
    PwTrophyFileSizeFn file_size;
    void *file_size_ctx;
#endif
} g_state = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .wake = PTHREAD_COND_INITIALIZER,
};

static void trophy_logf(const char *fmt, ...)
{
    char line[512];
    va_list args;

    if (!g_state.log) return;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    g_state.log(line);
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000l);
}

static uint64_t posix_file_size(const char *path, void *context)
{
    struct stat st;

    (void)context;
    if (!path || stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
        return 0;
    return (uint64_t)st.st_size;
}

#ifndef PW_TROPHY_PS5_HOST_TEST
static int load_system_module(const char *name)
{
    static const char *const dirs[] = {
        "/system/common/lib/",
        "/system/priv/lib/",
        "/system_ex/common_ex/lib/",
        "/system_ex/priv_ex/lib/",
    };

    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        char path[256];
        struct stat st;
        int res = 0;
        int handle;

        if (snprintf(path, sizeof(path), "%s%s", dirs[i], name) >= (int)sizeof(path))
            continue;
        if (stat(path, &st) != 0)
            continue;
        handle = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, &res);
        trophy_logf("trophy: load %s handle=%#x res=%d", path, (unsigned)handle, res);
        if (handle >= 0) return handle;
    }
    return -1;
}

static SceNotificationSendFn resolve_direct_sender(void)
{
    static int tried;
    static SceNotificationSendFn fn;

    if (!tried) {
        tried = 1;
        const int mod = load_system_module("libSceNotification.sprx");
        if (mod >= 0) {
            void *sym = NULL;
            const int rc = sceKernelDlsym(mod, "sceNotificationSend", &sym);
            trophy_logf("trophy: dlsym sceNotificationSend rc=%#x", (unsigned)rc);
            if (rc == 0 && sym) fn = (SceNotificationSendFn)sym;
        }
    }
    return fn;
}

#ifdef PW_NOTIFY_RELAY_ELF
static int send_via_elf_loader(const char *json, char *why, size_t why_size)
{
    static int offset_checked;
    static size_t marker_offset = (size_t)-1;
    const size_t elf_size = (size_t)(pw_notify_relay_elf_end - pw_notify_relay_elf);
    const size_t json_len = strlen(json);
    uint8_t *patched;
    int fd, flags, err = 0;
    struct sockaddr_in addr;
    struct pollfd p;
    socklen_t err_len = sizeof(err);
    uint64_t deadline;

    if (!offset_checked) {
        offset_checked = 1;
        marker_offset = pw_trophy_relay_find_marker(pw_notify_relay_elf, elf_size);
    }
    if (marker_offset == (size_t)-1) {
        snprintf(why, why_size, "relay marker missing");
        return 0;
    }
    if (json_len >= PW_TROPHY_RELAY_ROOM) {
        snprintf(why, why_size, "payload too large (%zu bytes)", json_len);
        return 0;
    }
    patched = (uint8_t *)malloc(elf_size);
    if (!patched) {
        snprintf(why, why_size, "out of memory");
        return 0;
    }
    if (!pw_trophy_relay_patch(pw_notify_relay_elf, elf_size, marker_offset,
                               json, json_len, patched, elf_size)) {
        free(patched);
        snprintf(why, why_size, "relay patch failed");
        return 0;
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(why, why_size, "socket errno=%d", errno);
        free(patched);
        return 0;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PW_TROPHY_RELAY_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        snprintf(why, why_size, "fcntl errno=%d", errno);
        close(fd);
        free(patched);
        return 0;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 && errno != EINPROGRESS) {
        snprintf(why, why_size, "connect errno=%d", errno);
        close(fd);
        free(patched);
        return 0;
    }
    p.fd = fd;
    p.events = POLLOUT;
    p.revents = 0;
    if (poll(&p, 1, PW_TROPHY_CONNECT_MS) != 1) {
        snprintf(why, why_size, "connect timeout");
        close(fd);
        free(patched);
        return 0;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) != 0 || err != 0) {
        snprintf(why, why_size, "connect so_error=%d", err);
        close(fd);
        free(patched);
        return 0;
    }
    (void)fcntl(fd, F_SETFL, flags);
#ifdef SO_NOSIGPIPE
    {
        int nosig = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
    }
#endif
    for (size_t sent = 0; sent < elf_size;) {
#ifdef MSG_NOSIGNAL
        const int send_flags = MSG_NOSIGNAL;
#else
        const int send_flags = 0;
#endif
        const ssize_t n = send(fd, patched + sent, elf_size - sent, send_flags);
        if (n <= 0) {
            snprintf(why, why_size, "send errno=%d", errno);
            close(fd);
            free(patched);
            return 0;
        }
        sent += (size_t)n;
    }
    free(patched);
    shutdown(fd, SHUT_WR);

    deadline = monotonic_ms() + PW_TROPHY_DONE_MS;
    for (;;) {
        const uint64_t now = monotonic_ms();
        const int left = now < deadline ? (int)(deadline - now) : 0;
        struct pollfd q = { fd, POLLIN, 0 };
        char drain[256];
        if (left <= 0 || poll(&q, 1, left) != 1) break;
        if (recv(fd, drain, sizeof(drain), 0) <= 0) break;
    }
    close(fd);
    return 1;
}
#endif
#endif

/* Pure UTC timestamp formatter (Howard Hinnant's civil_from_days): avoids
 * gmtime_r, which PS5's libSceLibcInternal does not export. */
static void format_utc_iso8601(int64_t sec, long nsec, char *out, size_t out_size)
{
    int64_t days = sec / 86400;
    int64_t rem = sec % 86400;
    if (rem < 0) { rem += 86400; days--; }
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);
    const unsigned hh = (unsigned)(rem / 3600);
    const unsigned mm = (unsigned)((rem % 3600) / 60);
    const unsigned ss = (unsigned)(rem % 60);
    const unsigned ms = nsec >= 0 ? (unsigned)(nsec / 1000000l) % 1000u : 0u;
    snprintf(out, out_size, "%04lld-%02u-%02uT%02u:%02u:%02u.%03uZ",
             (long long)y, m, d, hh, mm, ss, ms);
}

static void dispatch_one(const PwTrophyEvent *raw, uint32_t seq)
{
    PwTrophyEvent resolved = *raw;
    struct timespec ts;
    char created[48];
    char notif_id[24];
    char json[PW_TROPHY_JSON_MAX];
    char why[128] = { 0 };
    PwTrophyFileSizeFn fs_fn = posix_file_size;
    void *fs_ctx = NULL;
    size_t json_len;
    int sent = 0;

#ifdef PW_TROPHY_PS5_HOST_TEST
    if (g_state.file_size) {
        fs_fn = g_state.file_size;
        fs_ctx = g_state.file_size_ctx;
    }
#endif
    (void)pw_trophy_resolve_icon(raw->icon, g_state.prefix, g_state.title_id,
                                 fs_fn, fs_ctx, resolved.icon, sizeof(resolved.icon));

    clock_gettime(CLOCK_REALTIME, &ts);
    format_utc_iso8601((int64_t)ts.tv_sec, ts.tv_nsec, created, sizeof(created));
    snprintf(notif_id, sizeof(notif_id), "%u",
             (unsigned)(100000000u + ((unsigned)ts.tv_sec % 800000u) * 1000u + (seq % 1000u)));

    json_len = pw_trophy_json_build(&resolved, created, notif_id, json, sizeof(json));
    if (json_len > 0) {
#ifdef PW_TROPHY_PS5_HOST_TEST
        if (g_state.direct_send && g_state.direct_send(PW_TROPHY_USER_SYSTEM, 1, json) == 0) {
            sent = 1;
            trophy_logf("trophy: sent via direct kind=%s icon=%s",
                 resolved.kind == PW_TROPHY_KIND_PLATINUM ? "platinum" : "unlock",
                 resolved.icon[0] ? "yes" : "none");
        } else if (g_state.relay_send && g_state.relay_send(json, why, sizeof(why))) {
            sent = 1;
            trophy_logf("trophy: sent via relay kind=%s icon=%s",
                 resolved.kind == PW_TROPHY_KIND_PLATINUM ? "platinum" : "unlock",
                 resolved.icon[0] ? "yes" : "none");
        }
#else
        SceNotificationSendFn direct = resolve_direct_sender();
        if (direct) {
            const int rc = direct(PW_TROPHY_USER_SYSTEM, true, json);
            trophy_logf("trophy: direct rc=%#x kind=%s icon=%s bytes=%zu",
                 (unsigned)rc, resolved.kind == PW_TROPHY_KIND_PLATINUM ? "platinum" : "unlock",
                 resolved.icon[0] ? "yes" : "none", json_len);
            sent = (rc == 0);
        }
#ifdef PW_NOTIFY_RELAY_ELF
        if (!sent) {
            if (send_via_elf_loader(json, why, sizeof(why))) {
                sent = 1;
                trophy_logf("trophy: relay 127.0.0.1:9021 ok kind=%s icon=%s bytes=%zu",
                     resolved.kind == PW_TROPHY_KIND_PLATINUM ? "platinum" : "unlock",
                     resolved.icon[0] ? "yes" : "none", json_len);
            } else {
                trophy_logf("trophy: relay failed (%s)", why[0] ? why : "unknown");
            }
        }
#endif
#endif
    }

    if (!sent && g_state.fallback_notify) {
        char plain[PW_TROPHY_TITLE_MAX + PW_TROPHY_SUBTITLE_MAX + 32];
        if (resolved.subtitle[0])
            snprintf(plain, sizeof(plain), "%s: %s", resolved.title, resolved.subtitle);
        else
            snprintf(plain, sizeof(plain), "%s", resolved.title);
        (void)g_state.fallback_notify(plain);
        trophy_logf("trophy: fallback kernel toast sent");
    }
}

static void *worker_main(void *unused)
{
    (void)unused;
    for (;;) {
        PwTrophyEvent ev;
        uint32_t seq;
        uint64_t wait_until = 0;

        pthread_mutex_lock(&g_state.lock);
        while (g_state.count == 0 && !g_state.stopping)
            pthread_cond_wait(&g_state.wake, &g_state.lock);
        if (g_state.count == 0 && g_state.stopping) {
            pthread_mutex_unlock(&g_state.lock);
            break;
        }
        ev = g_state.queue[g_state.head];
        g_state.head = (g_state.head + 1u) % PW_TROPHY_QUEUE_MAX;
        g_state.count--;
        seq = g_state.seq++;
        if (g_state.last_sent_ms > 0 && g_state.gap_ms > 0)
            wait_until = g_state.last_sent_ms + g_state.gap_ms;
        pthread_mutex_unlock(&g_state.lock);

        if (wait_until > 0) {
            const uint64_t now = monotonic_ms();
            if (wait_until > now)
                usleep((useconds_t)((wait_until - now) * 1000u));
        }

        dispatch_one(&ev, seq);

        pthread_mutex_lock(&g_state.lock);
        g_state.last_sent_ms = monotonic_ms();
        pthread_mutex_unlock(&g_state.lock);
    }
    return NULL;
}

void pw_trophy_ps5_init(const PwTrophyPs5Config *config)
{
    pthread_mutex_lock(&g_state.lock);
    g_state.head = 0;
    g_state.count = 0;
    g_state.stopping = 0;
    g_state.last_sent_ms = 0;
    g_state.seq = 0;
    g_state.title_id[0] = '\0';
    g_state.prefix[0] = '\0';
    g_state.gap_ms = PW_TROPHY_DEFAULT_GAP_MS;
    g_state.log = NULL;
    g_state.fallback_notify = NULL;
#ifdef PW_TROPHY_PS5_HOST_TEST
    g_state.direct_send = NULL;
    g_state.relay_send = NULL;
    g_state.file_size = NULL;
    g_state.file_size_ctx = NULL;
#endif
    if (config) {
        if (config->title_id)
            snprintf(g_state.title_id, sizeof(g_state.title_id), "%s", config->title_id);
        if (config->prefix)
            snprintf(g_state.prefix, sizeof(g_state.prefix), "%s", config->prefix);
        if (config->gap_ms > 0)
            g_state.gap_ms = config->gap_ms;
        g_state.log = config->log;
        g_state.fallback_notify = config->fallback_notify;
#ifdef PW_TROPHY_PS5_HOST_TEST
        g_state.direct_send = config->direct_send;
        g_state.relay_send = config->relay_send;
        g_state.file_size = config->file_size;
        g_state.file_size_ctx = config->file_size_ctx;
#endif
    }
    g_state.initialized = 1;
    pthread_mutex_unlock(&g_state.lock);
}

int pw_trophy_ps5_post(const PwTrophyEvent *event)
{
    if (!event || !event->title[0]) return 0;

    pthread_mutex_lock(&g_state.lock);
    if (!g_state.initialized) {
        pthread_mutex_unlock(&g_state.lock);
        return 0;
    }
    if (!g_state.thread_started) {
        if (pthread_create(&g_state.worker, NULL, worker_main, NULL) != 0) {
            pthread_mutex_unlock(&g_state.lock);
            return 0;
        }
#ifndef PW_TROPHY_PS5_HOST_TEST
        pthread_detach(g_state.worker);
#endif
        g_state.thread_started = 1;
    }
    if (g_state.count >= PW_TROPHY_QUEUE_MAX) {
        pthread_mutex_unlock(&g_state.lock);
        return 0;
    }
    g_state.queue[(g_state.head + g_state.count) % PW_TROPHY_QUEUE_MAX] = *event;
    g_state.count++;
    pthread_cond_signal(&g_state.wake);
    pthread_mutex_unlock(&g_state.lock);
    return 1;
}

#ifdef PW_TROPHY_PS5_HOST_TEST
void pw_trophy_ps5_shutdown(void)
{
    int join = 0;

    pthread_mutex_lock(&g_state.lock);
    if (g_state.thread_started) {
        g_state.stopping = 1;
        pthread_cond_signal(&g_state.wake);
        join = 1;
    }
    pthread_mutex_unlock(&g_state.lock);
    if (join) pthread_join(g_state.worker, NULL);
    pthread_mutex_lock(&g_state.lock);
    g_state.thread_started = 0;
    g_state.stopping = 0;
    g_state.initialized = 0;
    pthread_mutex_unlock(&g_state.lock);
}
#endif
