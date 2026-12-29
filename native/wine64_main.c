/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Native entry for running Wine's own Unix side inside the title.
 *
 * The title runs one game per process (src/pw_wine_launch.h). Started with
 * no game it shows the launcher, without loading Wine; choosing a game
 * restarts the title with sceSystemServiceLoadExec and the game's
 * arguments. Holding Options+Create for 3 s in a game sends it Alt+F4. The
 * generic title restarts its launcher after Wine exits, or when the game does
 * not close in time; a descriptor-backed game title records the session and
 * returns to Home.
 *
 * The launcher and a game request the /data mount, where the library is.
 * A game then loads ntdll.prx, prepares Wine's
 * environment and enters __wine_main on a dedicated thread
 * (src/pw_wine_start.c). Wine's stderr reaches ps5log/1 through the sink
 * ntdll exports (Wine patch 0560), so its debug channels become telemetry;
 * the main thread shows the frames Wine's user driver presents (patch 0400)
 * on VideoOut, turns DualSense buttons into Wine key events, and reports
 * Wine's address-space counters until Wine exits the process or the run
 * deadline passes. Wine's audio driver plays its mix on the console's main
 * audio port through the title's audio sink.
 *
 * A single-program title (tools/build_native.sh, PW_FIXED_PROFILE) has no
 * launcher: started with no game it starts its one profile, and where the
 * title would go back to the launcher it closes, to the console's home.
 */
#include "ps5log/ps5log.h"
#include "pw_diagnostics.h"
#undef PS5LOG_LOG
#define PS5LOG_LOG(...) pw_diagnostics_log(__VA_ARGS__)
#ifndef PW_BUILD_ID
#define PW_BUILD_ID "unknown"
#endif
#include "../src/pw_wine_start.h"
#include "../src/pw_launcher_render.h"
#include "../src/pw_script_input.h"
#include "../src/pw_title_launch.h"
#include "../src/pw_title_id.h"
#include "../src/pw_title_runtime.h"
#include "../src/pw_title_sandbox.h"
#include "../src/pw_title_session.h"
#include "../src/pw_wine_launch.h"
#include "../src/pw_game_menu.h"
#include "../src/pw_input_switch.h"
#include "../src/pw_invite_prompt.h"
#include "../src/pw_steam_view.h"
#include "pw_data_mount.h"
#include "pw_file_limits.h"
#include "pw_helper_ps5.h"
#include "pw_trophy_ps5.h"
#include "pw_gbe_achievements.h"
#include "pw_audio_ps5.h"
#include "pw_audio_in_ps5.h"
#include "pw_audio_route.h"
#include "pw_audio_mix.h"
#include "pw_pad_ps5.h"
#include "pw_hid_ps5.h"
#include "pw_osk_ps5.h"
#include "pw_videoout_ps5.h"
#include "pw_wine_library.h"
#include "pw_rumble.h"
#include "pw_wine_prefix.h"
#include "pw_title_publication_native.h"
#include "pw_title_publication_ps5_lock.h"
#include "../src/pw_present.h"
#include "../src/pw_spinner.h"
#include "../src/pw_tsc_calibrate.h"
#include "pw_wine_display.h"
#include "../include/prospero_win.h"

#include <pthread.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef PW_TITLE_ID
#define PW_TITLE_ID "PPSA99995"
#endif
#define PW_APP_NAME "prospero-win-wine64"
#ifndef PW_FIXED_PROFILE
/* The id of the one profile a single-program title runs; "" for the launcher. */
#define PW_FIXED_PROFILE ""
#endif
static const char fixed_profile[] = PW_FIXED_PROFILE;
static int single_program(void) { return fixed_profile[0] != '\0'; }
#ifndef PW_TITLE_PROBE
#define PW_TITLE_PROBE 0
#endif
#ifndef PW_MANAGED_DESCRIPTOR_REQUIRED
#define PW_MANAGED_DESCRIPTOR_REQUIRED 0
#endif

/* The ID this process runs as, resolved at startup (src/pw_title_id.h):
 * one shell binary serves every title a launcher makes on the console, and
 * PW_TITLE_ID is only the fallback. */
static char title_id[PW_TITLE_ID_SIZE];

/* As PS5-Lapy-JB-Daemon's helper reads it; the kernel may write more. */
struct pw_app_info {
    uint32_t app_id;
    uint64_t unknown1;
    char title_id[14];
    char unknown2[0x3c + 0x400];
};
int sceKernelGetAppInfo(pid_t pid, struct pw_app_info *info);

static int kernel_title_id(char *title, size_t size)
{
    struct pw_app_info info;

    memset(&info, 0, sizeof(info));
    if (sceKernelGetAppInfo(getpid(), &info) != 0) return -1;
    info.title_id[sizeof(info.title_id) - 1] = '\0';
    snprintf(title, size, "%s", info.title_id);
    return 0;
}

/* Where the title's Wine runtime can be seen: /app0 inside the sandbox;
 * once /data is granted the process sees the real root, where /app0 does
 * not exist (measured), and the sandbox's view of app0 is used instead.
 * A title that names a shared runtime folder (pw_title_runtime.h) loads
 * every part from that folder alone: select_runtime_root. */
#define PW_WINE64_RUNTIME "/win/wine/lib/wine/x86_64-unix"
/* Its 64-bit PE modules, among them the WoW64 CPU backends. */
#define PW_WINE64_PE_RUNTIME "/win/wine/lib/wine/x86_64-windows"
static char sandbox_app0[PW_TITLE_SANDBOX_PATH_SIZE];
static const char *runtime_roots[2] = { "/app0", sandbox_app0 };
static size_t runtime_root_count = 2;
static char shared_runtime_root[PW_TITLE_RUNTIME_ROOT_MAX];
/* The title's data: profiles/, input/, prefix/ and prefixes/<name>. */
#ifndef PW_WINE64_ROOT_DATA
#define PW_WINE64_ROOT_DATA "/data/prospero-win"            /* when /data is granted */
#endif
#ifndef PW_WINE64_ROOT_SANDBOX
#define PW_WINE64_ROOT_SANDBOX "/download0/prospero-win"    /* sandbox fallback */
#endif
#ifndef PW_WINE64_DEBUG
/* No +seh: WoW64 callback returns unwind with 80000026 many times a second
 * and would flood the sink. */
#define PW_WINE64_DEBUG "err+all,+loaddll,+process"
#endif
#ifndef PW_WINE64_SECONDS
/* A game closes itself this long after it started; 0 lets it run until it
 * is closed. Pinball presents its first frame about 31 s in (run 13). */
#define PW_WINE64_SECONDS 0
#endif
#ifndef PW_WINE64_WAIT_WATCHDOG
/* 1 turns on Wine's wait watchdog (patch 0680): a snapshot of what every
 * thread waits on every two seconds, for stalls that logging hides. */
#define PW_WINE64_WAIT_WATCHDOG 0
#endif
#ifndef PW_WINE64_SCRIPT
/* 1 drives the launcher unattended for validation: it opens
 * PW_WINE64_SCRIPT_CYCLES games, one per cycle in the library's order
 * (starting again after the last), each closed by the deadline above. */
#define PW_WINE64_SCRIPT 0
#endif
#ifndef PW_WINE64_SCRIPT_CYCLES
#define PW_WINE64_SCRIPT_CYCLES 2
#endif

#if PW_WINE64_SCRIPT
/* Unattended runs may also press keys in the game, from <root>/pw_script_keys:
 * one "<milliseconds after the game starts> <virtual-key code>" per line, for
 * instance "45000 0x0d" for ENTER. Each is posted as a press and release. */
#define PW_WINE64_SCRIPT_KEYS_MAX 64
static struct { uint64_t at_ns; uint32_t vk; } script_keys[PW_WINE64_SCRIPT_KEYS_MAX];
static size_t script_key_count, script_key_next;

static void script_keys_load(const char *root)
{
    char path[512];
    FILE *file;
    unsigned long ms, vk;

    script_key_count = script_key_next = 0;
    snprintf(path, sizeof(path), "%s/pw_script_keys", root);
    if (!(file = fopen(path, "r"))) return;
    while (script_key_count < PW_WINE64_SCRIPT_KEYS_MAX && fscanf(file, "%lu %li", &ms, (long *)&vk) == 2) {
        script_keys[script_key_count].at_ns = (uint64_t)ms * 1000000u;
        script_keys[script_key_count].vk = (uint32_t)vk;
        script_key_count++;
    }
    fclose(file);
    PS5LOG_LOG("PW_WINE64 script keys=%u", (unsigned)script_key_count);
}

/* A recorded macro (src/pw_script_input.h) from <root>/pw_script_input,
 * replayed through the path a USB keyboard and mouse take. */
static PwScriptInput script_input;
static size_t script_input_next;
/* What its pad and stick events hold: the game's XInput controller 0 adds
 * it to the DualSense's state every frame (xinput mode only). */
static PwScriptPad script_pad;
static uint64_t script_input_start_ns; /* 0 until its sync text appeared */
static PwScriptInputSync script_input_sync;
static long script_input_sync_offset;
static char script_input_sync_file[768];

static void script_input_load(const char *root)
{
    char path[512];
    FILE *file;
    long length = -1;
    char *text = MAP_FAILED;
    size_t bad = 0, capacity = 0, text_bytes = 0, storage_bytes = 0;
    PwScriptInputEvent *storage = MAP_FAILED;
    int status = PW_ERR_TRUNCATED; /* read short */

    memset(&script_input, 0, sizeof(script_input));
    memset(&script_pad, 0, sizeof(script_pad));
    script_input_next = 0;
    script_input_start_ns = 0;
    snprintf(path, sizeof(path), "%s/pw_script_input", root);
    if (!(file = fopen(path, "rb"))) return;
    /* The title's heap is small: the text and the events get pages of their own. */
    if (!fseek(file, 0, SEEK_END) && (length = ftell(file)) > 0 && !fseek(file, 0, SEEK_SET)) {
        text_bytes = (size_t)length;
        text = mmap(NULL, text_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (text != MAP_FAILED && fread(text, 1, text_bytes, file) == text_bytes) {
            capacity = pw_script_input_lines(text, text_bytes);
            storage_bytes = capacity * sizeof(*storage);
            storage = mmap(NULL, storage_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            status = storage == MAP_FAILED ? PW_ERR_VM :
                     pw_script_input_parse(text, text_bytes, storage, capacity, &script_input, &bad);
        }
    }
    fclose(file);
    if (text != MAP_FAILED) munmap(text, text_bytes);
    if (status != PW_OK && storage != MAP_FAILED) {
        munmap(storage, storage_bytes);
        memset(&script_input, 0, sizeof(script_input));
    }
    if (script_input.sync_path[0]) {
        snprintf(script_input_sync_file, sizeof(script_input_sync_file), "%s/%s", root, script_input.sync_path);
        script_input_sync = (PwScriptInputSync){ script_input.sync_text, 0 };
        /* Only what the file gains from now on: a game's log may keep
         * earlier sessions (Source's -condebug appends). */
        script_input_sync_offset = 0;
        if ((file = fopen(script_input_sync_file, "rb"))) {
            if (!fseek(file, 0, SEEK_END)) script_input_sync_offset = ftell(file);
            if (script_input_sync_offset < 0) script_input_sync_offset = 0;
            fclose(file);
        }
    }
    PS5LOG_LOG("PW_WINE64 script input status=%s events=%u bad_line=%u sync=%s pad_events=%u",
               pw_result_name(status), (unsigned)script_input.count, (unsigned)bad,
               script_input.sync_path[0] ? script_input.sync_path : "-", (unsigned)script_input.pad_events);
}

/* With a sync line, reads what the file gained since the last look; the
 * replay's clock starts once the text appeared. */
static void script_input_poll_sync(uint64_t now)
{
    char chunk[4096];
    size_t got;
    FILE *file;

    if (script_input_start_ns || !script_input.count) return;
    if (!script_input.sync_path[0]) {
        script_input_start_ns = now;
        return;
    }
    if (!(file = fopen(script_input_sync_file, "rb"))) return;
    if (!fseek(file, script_input_sync_offset, SEEK_SET)) {
        while ((got = fread(chunk, 1, sizeof(chunk), file)) > 0) {
            script_input_sync_offset += (long)got;
            if (pw_script_input_sync_feed(&script_input_sync, chunk, got)) {
                script_input_start_ns = now;
                PS5LOG_LOG("PW_WINE64 script input synced at offset=%ld", script_input_sync_offset);
                break;
            }
        }
    }
    fclose(file);
}
#endif

/* The games, from <root>/profiles (native/pw_wine_library.h); nothing is
 * built in. catalog holds the valid ones for pw_wine_launch. */
static PwWineLibrary library;
static PwWineApp catalog[PW_WINE_LIBRARY_MAX];
static char catalog_detail[PW_WINE_LIBRARY_MAX][64];
static size_t catalog_count;
static const PwGameProfile *per_game_profile;
static const char *library_root = PW_WINE64_ROOT_SANDBOX;
static int diagnostics_opened;
static char per_game_library_root[sizeof(((PwTitleLaunch *)0)->data_root) + sizeof("/library")];
static PwTitleLaunch title_launch;
static PwTitlePublicationDescriptor title_descriptor;
static PwTitlePublicationLease title_publication = { .lock_fd = -1 };
static PwTitleSession title_session;
static const char *title_session_argument;
static int per_game_mode;
static volatile int per_game_running;

/* Exec chain (Wine patch 0994). A PS5 title is one process, so a program the
 * game starts (a launcher's Play) is written by Wine to <prefix>/.pw-exec-chain
 * instead; when the game ends, the title restarts itself with
 * sceSystemServiceLoadExec and "chain=N", as console games switch programs,
 * and runs that program in the same prefix with the game's settings. Each
 * start deletes a request it did not come from; PW_WINE64_CHAIN_MAX ends a
 * loop of programs starting each other. */
enum { PW_WINE64_CHAIN_MAX = PW_GAME_CHAIN_HOPS_MAX };
static char exec_chain_request[PW_WINE_LIBRARY_PATH + PW_APP_ID_CAPACITY + sizeof("/.pw-exec-chain")];
static int exec_chain_enabled;              /* this start hands Wine the chain: [launcher] */
static unsigned exec_chain_depth;           /* N of the chain=N this start came from, 0 for none */
static char exec_chain_arguments[PW_APP_ARGUMENTS_CAPACITY];
static char exec_chain_cwd[PW_APP_PATH_CAPACITY];

/* The largest desktop shown: Wine's PS5 driver defaults to 800x600
 * (WINE_PS5_DESKTOP overrides, 1920x1080 for Warcraft III); bigger frames
 * are counted and dropped. */
enum { PW_WINE64_MAX_FRAME = 1920 * 1200 * 4, PW_WINE64_TICK_US = 16000,
       /* How long the pads of users signed in at start get to report a first
        * sample before Wine starts. */
       PW_WINE64_PLAYERS_SETTLE_TRIES = 10, PW_WINE64_PLAYERS_SETTLE_US = 5000,
       PW_WINE64_TICKS_PER_S = 60, PW_WINE64_CLOSE_WAIT_S = 5, PW_WINE64_LEAVE_WAIT_S = 5,
       /* Options+Create are also Start+Select, which games use together:
        * closing takes a hold no game asks for. */
       PW_WINE64_CLOSE_HOLD_S = 3 };

/* The modes in which the DualSense is also the game's controller: an Xbox
 * one (xinput) or a DualShock 4 (playstation). */
static int is_pad_mode(PwGameInputMode mode)
{
    return mode == PW_GAME_INPUT_XINPUT || mode == PW_GAME_INPUT_PLAYSTATION;
}

enum { PAD_CREATE = 0x1u, PAD_OPTIONS = 0x8u, PAD_UP = 0x10u, PAD_RIGHT = 0x20u,
       PAD_DOWN = 0x40u, PAD_LEFT = 0x80u, PAD_L1 = 0x400u, PAD_R1 = 0x800u,
       PAD_CIRCLE = 0x2000u, PAD_CROSS = 0x4000u, PAD_SQUARE = 0x8000u,
       PAD_CLOSE = PAD_OPTIONS | PAD_CREATE };
/* The pad core needs a key map to open; the title reads raw edges and maps
 * them with the game's bindings (pw_game_profile). */
static const PwPadKeyMap pad_open_map[] = { { PAD_CROSS, 0x20, 0, 0, "cross" } };


int sceSystemServiceLoadExec(const char *path, char *const argv[]);
int sceKernelDlsym(int32_t handle, const char *symbol, void **address);
int sceSystemServiceGetAppIdOfRunningBigApp(void);
int sceSystemServiceKillApp(int app_id, int how, int reason, int core_dump);
int32_t sceKernelLoadStartModule(const char *path, size_t argc, const void *argv,
                                 uint32_t flags, const void *option, int *result);
int sceKernelGetModuleInfo(int32_t handle, void *info);
int sceKernelAvailableFlexibleMemorySize(size_t *bytes);

/* libkernel's description of one mapping of the title's own address space
 * (the layout every PS4 and PS5 SDK documents). */
typedef struct {
    uintptr_t start, end;
    int64_t offset;
    int32_t protection, memory_type;
    uint8_t flags;     /* bit 0 flexible, 1 direct, 2 stack, 3 pooled, 4 committed */
    char name[32];
} PwVirtualQueryInfo;
int sceKernelVirtualQuery(const void *address, int flags, void *info, size_t size);

/* Who holds the flexible memory: the title's mappings of it, summed by name
 * and protection, largest first. Logged once when less than 64 MiB is left
 * and once below 4 MiB, the levels at which a browser's views and then a
 * new thread's translator state were refused. */
static void log_flexible_holders(size_t available)
{
    enum { BUCKETS = 64, TOP = 16 };
    struct { char name[33]; int32_t protection; uint64_t bytes; uint32_t count; } bucket[BUCKETS];
    unsigned used = 0, other = 0;
    uint64_t total = 0, unnamed = 0;
    uintptr_t address = 0;
    PwVirtualQueryInfo info;

    memset(bucket, 0, sizeof(bucket));
    for (unsigned steps = 0; steps < 200000; steps++) {
        uint64_t bytes;
        unsigned i;

        memset(&info, 0, sizeof(info));
        if (sceKernelVirtualQuery((const void *)address, 1, &info, sizeof(info)) || info.end <= address) break;
        address = info.end;
        if (!(info.flags & 1)) continue;
        bytes = info.end - info.start;
        total += bytes;
        info.name[sizeof(info.name) - 1] = 0;
        if (!info.name[0]) unnamed += bytes;
        for (i = 0; i < used; i++)
            if (bucket[i].protection == info.protection && !strcmp(bucket[i].name, info.name)) break;
        if (i == used) {
            if (used == BUCKETS) { other++; continue; }
            used++;
            memcpy(bucket[i].name, info.name, sizeof(info.name));
            bucket[i].protection = info.protection;
        }
        bucket[i].bytes += bytes;
        bucket[i].count++;
    }
    PS5LOG_LOG("PW_WINE64 flexible_holders available=%zuK mapped=%lluK unnamed=%lluK buckets=%u overflow=%u",
               available >> 10, (unsigned long long)(total >> 10), (unsigned long long)(unnamed >> 10), used,
               other);
    for (unsigned rank = 0; rank < TOP && rank < used; rank++) {
        unsigned best = rank;
        for (unsigned i = rank + 1; i < used; i++)
            if (bucket[i].bytes > bucket[best].bytes) best = i;
        if (best != rank) {
            __typeof__(bucket[0]) swap = bucket[rank];
            bucket[rank] = bucket[best];
            bucket[best] = swap;
        }
        PS5LOG_LOG("PW_WINE64 flexible_holder rank=%u bytes=%lluK count=%u prot=%#x name=%s", rank + 1,
                   (unsigned long long)(bucket[rank].bytes >> 10), bucket[rank].count,
                   (unsigned)bucket[rank].protection, bucket[rank].name[0] ? bucket[rank].name : "-");
    }
}

static uint64_t now_ns(void)
{
    struct timespec value;

    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0u;
    return (uint64_t)value.tv_sec * 1000000000u + (uint64_t)value.tv_nsec;
}

/* One pad's rumble for this tick. */
static int rumble_drive(PwPadPs5 *pad, PwRumbleHold *hold, uint32_t percent, int changed, uint32_t left, uint32_t right,
                        uint32_t peak_left, uint32_t peak_right, int *sent)
{
    uint32_t out_left, out_right;

    *sent = pw_rumble_hold_step(hold, now_ns() / 1000000u, changed, left, right, peak_left, peak_right, &out_left, &out_right);
    if (!*sent) return PW_OK;
    return pw_pad_ps5_vibrate(pad, pw_rumble_motor(pw_wine_rumble_level(out_left, percent)),
                              pw_rumble_motor(pw_wine_rumble_level(out_right, percent)));
}

/* [runtime] fast_clock: the readers pw_tsc_measure takes. */
static uint64_t calibration_clock(void *context) { (void)context; return now_ns(); }
static uint64_t calibration_tsc(void *context) { (void)context; return __builtin_ia32_rdtsc(); }

/* Read the immutable per-game descriptor while this title's /app0 is still
 * visible. 0 means the generic title has no descriptor, 1 means per-game
 * mode, and -1 means a present descriptor was refused. */
static int load_title_descriptor(char *error, size_t error_size)
{
    static char bytes[PW_TITLE_LAUNCH_MAX_BYTES + 1];
    static const char path[] = "/app0/game-launch.json";
    size_t used = 0;
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        if (errno == ENOENT && !PW_MANAGED_DESCRIPTOR_REQUIRED) return 0;
        snprintf(error, error_size, "cannot open descriptor: %s", strerror(errno));
        return -1;
    }
    for (;;) {
        ssize_t got = read(fd, bytes + used, sizeof(bytes) - used);
        if (got < 0) {
            snprintf(error, error_size, "cannot read descriptor: %s", strerror(errno));
            close(fd);
            return -1;
        }
        if (!got) break;
        used += (size_t)got;
        if (used == sizeof(bytes)) {
            snprintf(error, error_size, "descriptor exceeds %u bytes",
                     (unsigned)PW_TITLE_LAUNCH_MAX_BYTES);
            close(fd);
            return -1;
        }
    }
    close(fd);
    if (pw_title_publication_descriptor_parse((const uint8_t *)bytes, used,
            title_id, &title_descriptor, error, error_size) != 0)
        return -1;
    title_launch = title_descriptor.launch;
    return 1;
}

/* Read /app0/runtime-root while /app0 is still visible. A missing file
 * leaves the title on its own win/; a refused one is logged and ignored. */
static void load_runtime_root(void)
{
    char bytes[PW_TITLE_RUNTIME_ROOT_MAX + 1];
    ssize_t got = -1;
    int fd = open(PW_TITLE_RUNTIME_ROOT_FILE, O_RDONLY);

    if (fd < 0) {
        if (errno != ENOENT) PS5LOG_LOG("PW_WINE64 runtime root unreadable errno=%d", errno);
        return;
    }
    /* To the end of the file, bounded: a short or interrupted read never
     * passes part of the path on. */
    got = 0;
    for (;;) {
        ssize_t n = read(fd, bytes + got, sizeof(bytes) - (size_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { got = -1; break; }
        if (n == 0) break;
        got += n;
        if ((size_t)got == sizeof(bytes)) break;  /* too long: the parser refuses it */
    }
    close(fd);
    if (got < 0 || pw_title_runtime_root_parse(bytes, (size_t)got, shared_runtime_root,
                                               sizeof(shared_runtime_root)) != 0)
        PS5LOG_LOG("PW_WINE64 runtime root refused bytes=%zd", got);
}

/* After the /data grant: a named folder that holds Wine becomes the only
 * runtime root, so no part comes from an older win/ the title may still
 * carry. Otherwise the title keeps its own win/. */
static void select_runtime_root(void)
{
    char path[PW_TITLE_RUNTIME_ROOT_MAX + sizeof(PW_WINE64_RUNTIME "/ntdll.prx")];
    struct stat st;

    if (!shared_runtime_root[0]) return;
    snprintf(path, sizeof(path), "%s" PW_WINE64_RUNTIME "/ntdll.prx", shared_runtime_root);
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        PS5LOG_LOG("PW_WINE64 runtime root=%s unusable errno=%d: using the title's own", shared_runtime_root,
                   errno);
        return;
    }
    runtime_roots[0] = shared_runtime_root;
    runtime_root_count = 1;
    PS5LOG_LOG("PW_WINE64 runtime root=%s", shared_runtime_root);
}

/* Registered before admission: every normal exit retains the reader lease
 * until session reporting has finished. Kernel process teardown closes it on
 * abnormal termination. Never release it on primary-program return. */
static void close_title_publication(void)
{
    pw_title_publication_close(&title_publication);
}

static int per_game_argument(int argc, char **argv, char *error, size_t error_size)
{
    const char *argument = NULL, *chain = NULL;

    for (int i = 0; i < argc; i++) {
        if (!argv || !argv[i] || !argv[i][0]) continue;
        if (!chain && !strncmp(argv[i], "chain=", 6)) {
            chain = argv[i];
            continue;
        }
        if (argument) {
            snprintf(error, error_size, "per-game launch accepts one session argument");
            return -1;
        }
        argument = argv[i];
    }
    if (chain) {
        char *end = NULL;
        unsigned long depth = strtoul(chain + 6, &end, 10);

        if (!end || *end || depth < 1 || depth > PW_WINE64_CHAIN_MAX) {
            snprintf(error, error_size, "per-game launch rejects argument %.32s", chain);
            return -1;
        }
        exec_chain_depth = (unsigned)depth;
    }
    if (argument && (strncmp(argument, "session=", 8) ||
                     !pw_title_session_id_valid(argument + 8))) {
        snprintf(error, error_size, "per-game launch rejects argument %.32s", argument);
        return -1;
    }
    title_session_argument = argument;
    return 0;
}

/* [steam]: the game's folder as Wine's Z: path and as the Steam library
 * shows it (src/pw_steam_view.h); both empty without [steam]. A program a
 * launcher queued in the Steam form maps back with them even when this start
 * could not link the folder; Wine gets the Steam form only when it could
 * (steam_view_ready). */
static char steam_z_root[PW_APP_PATH_CAPACITY], steam_view_root[PW_APP_PATH_CAPACITY];
static int steam_view_ready;

/* A folder of the steamapps path in the prefix, made if missing; 0 when it
 * is a real directory. */
static int steam_view_folder(const char *path)
{
    struct stat st;

    if (mkdir(path, 0777) != 0 && errno != EEXIST) return -1;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
}

/* Link steamapps\common\<install_dir> in the prefix to the game's folder on
 * the drive admission found, so Wine sees the game where Steam keeps it. Done
 * on every start: the drive's number can change. On any failure the game
 * keeps its Z: paths and still starts. */
static void steam_view_setup(const char *prefix, const PwGameProfile *game)
{
    static const char *const folders[] = { "drive_c/Program Files (x86)", "drive_c/Program Files (x86)/Steam",
                                           "drive_c/Program Files (x86)/Steam/steamapps", PW_STEAM_COMMON_PREFIX };
    char host_root[PW_TITLE_SESSION_PATH_SIZE], z_root[PW_APP_PATH_CAPACITY], view_root[PW_APP_PATH_CAPACITY];
    char path[PW_TITLE_SESSION_PATH_SIZE + 64], next[sizeof(path) + 8];
    char existing[PW_STEAM_TABLE_MAX], table[PW_STEAM_TABLE_MAX];
    const char *reason = NULL;
    ssize_t got = 0;
    long length;
    struct stat st;
    int fd, written;

    steam_z_root[0] = steam_view_root[0] = 0;
    steam_view_ready = 0;
    if (!game || !game->steam_install_dir[0]) return;
    if (pw_title_publication_game_path(title_launch.game_root, title_publication.game_mount, host_root,
                                       sizeof(host_root)) != 0 || host_root[0] != '/' ||
        (written = snprintf(z_root, sizeof(z_root), "Z:%s", host_root)) < 0 || (size_t)written >= sizeof(z_root)) {
        reason = "game root";
        goto refused;
    }
    for (char *c = z_root; *c; c++) if (*c == '/') *c = '\\';
    if (pw_steam_view_root(game->steam_install_dir, view_root, sizeof(view_root)) != 0) {
        reason = "install_dir too long";
        goto refused;
    }
    snprintf(steam_z_root, sizeof(steam_z_root), "%s", z_root);
    snprintf(steam_view_root, sizeof(steam_view_root), "%s", view_root);
    for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", prefix, folders[i]);
        if (steam_view_folder(path) != 0) {
            reason = "steamapps folder";
            goto refused;
        }
    }
    /* A real folder or file of that name would hide the link. */
    snprintf(path, sizeof(path), "%s/" PW_STEAM_COMMON_PREFIX "/%s", prefix, game->steam_install_dir);
    if (lstat(path, &st) == 0 || errno != ENOENT) {
        reason = "install_dir exists in the prefix";
        goto refused;
    }
    snprintf(path, sizeof(path), "%s/" PW_STEAM_COMMON_PREFIX "/.pw-symlinks", prefix);
    if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
        got = read(fd, existing, sizeof(existing));
        close(fd);
    } else if (errno != ENOENT) {
        got = -1;
    }
    if (got < 0 || (size_t)got >= sizeof(existing) ||
        (length = pw_steam_view_table(existing, (size_t)got, game->steam_install_dir, host_root, table,
                                      sizeof(table))) < 0) {
        reason = "link table";
        goto refused;
    }
    if (length != got || memcmp(existing, table, (size_t)length)) {
        snprintf(next, sizeof(next), "%s.new", path);
        fd = open(next, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
        written = fd < 0 ? -1 : (int)write(fd, table, (size_t)length);
        if (fd >= 0 && close(fd) != 0) written = -1;
        if (written != (int)length || rename(next, path) != 0) {
            if (fd >= 0) unlink(next);
            reason = "link table write";
            goto refused;
        }
    }
    steam_view_ready = 1;
    PS5LOG_LOG("PW_WINE64 steam view=%s target=%s", steam_view_root, host_root);
    return;
refused:
    PS5LOG_LOG("PW_WINE64 steam view refused reason=%s install_dir=%s errno=%d", reason, game->steam_install_dir,
               errno);
}

/* A Windows path between the Z: and the Steam form; 0 also when it is
 * outside the game's folder, -1 when the result does not fit. */
static int steam_view_map(const char *from_root, const char *to_root, char *path, size_t size)
{
    char mapped[PW_APP_PATH_CAPACITY];

    if (!steam_view_root[0] || !path[0]) return 0;
    if (pw_steam_view_map(from_root, to_root, path, mapped, sizeof(mapped) < size ? sizeof(mapped) : size) < 0)
        return -1;
    snprintf(path, size, "%s", mapped);
    return 0;
}

/* Read and delete the request this chained start came from: the Windows
 * program, its arguments and its working directory, or the program's own
 * folder when that one does not exist (a launcher may name a relative folder
 * that never existed, as Batman: Arkham City's does). 0 on success. */
static int exec_chain_take(const char *prefix, char *executable, size_t executable_size)
{
    char text[4096], *line, *save = NULL, host[PW_TITLE_SESSION_PATH_SIZE];
    int fd = open(exec_chain_request, O_RDONLY | O_CLOEXEC | O_NOFOLLOW), version = 0, image = 0;
    ssize_t used = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);

    if (fd >= 0) close(fd);
    unlink(exec_chain_request);
    if (used <= 0 || used >= (ssize_t)sizeof(text) - 1) return -1;
    text[used] = 0;
    exec_chain_arguments[0] = exec_chain_cwd[0] = 0;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!strcmp(line, "pw-exec-chain 1")) version = 1;
        else if (!strncmp(line, "image=", 6) && strlen(line + 6) < executable_size) {
            snprintf(executable, executable_size, "%s", line + 6);
            image = 1;
        } else if (!strncmp(line, "args=", 5) && strlen(line + 5) < sizeof(exec_chain_arguments))
            snprintf(exec_chain_arguments, sizeof(exec_chain_arguments), "%s", line + 5);
        else if (!strncmp(line, "cwd=", 4) && strlen(line + 4) < sizeof(exec_chain_cwd))
            snprintf(exec_chain_cwd, sizeof(exec_chain_cwd), "%s", line + 4);
    }
    if (!version || !image) return -1;
    /* The game sees itself in steamapps\common: back to the paths admission checked. */
    if (steam_view_map(steam_view_root, steam_z_root, executable, executable_size) != 0 ||
        steam_view_map(steam_view_root, steam_z_root, exec_chain_cwd, sizeof(exec_chain_cwd)) != 0) {
        PS5LOG_LOG("PW_WINE64 chain program path too long for its drive: %s", executable);
        return -1;
    }
    {
        char storage[PW_APP_ARGUMENTS_CAPACITY];
        const char *words[PW_WINE_LAUNCH_WORDS];

        if (pw_wine_launch_split_windows(exec_chain_arguments, storage, sizeof(storage), words,
                                         PW_WINE_LAUNCH_WORDS) < 0) {
            PS5LOG_LOG("PW_WINE64 chain arguments refused: %s", exec_chain_arguments);
            return -1;
        }
    }
    if (!exec_chain_cwd[0] || pw_wine_launch_host_dir(prefix, exec_chain_cwd, host, sizeof(host)) != 0 ||
        !pw_title_path_is_directory(host)) {
        char *slash;

        PS5LOG_LOG("PW_WINE64 chain cwd=%s missing, using the program's folder",
                   exec_chain_cwd[0] ? exec_chain_cwd : "-");
        snprintf(exec_chain_cwd, sizeof(exec_chain_cwd), "%s", executable);
        if ((slash = strrchr(exec_chain_cwd, '\\')) && slash - exec_chain_cwd >= 2) slash[slash - exec_chain_cwd == 2] = 0;
    }
    return 0;
}

/* The program the game asked for, if it left a request. */
static int exec_chain_pending(void)
{
    struct stat st;

    return exec_chain_request[0] && lstat(exec_chain_request, &st) == 0 && S_ISREG(st.st_mode);
}

/* ---- Wine stderr -> ps5log, one line per text line -------------------- */

static char sink_line[1024];
static size_t sink_used;
static pthread_mutex_t sink_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile unsigned long sink_calls;

static void wine_output_sink(const char *str, size_t len)
{
    sink_calls++;
    pthread_mutex_lock(&sink_lock);
    for (size_t i = 0; i < len; i++) {
        if (str[i] == '\n' || sink_used == sizeof(sink_line) - 1) {
            sink_line[sink_used] = 0;
            PS5LOG_LOG("WINE %s", sink_line);
            sink_used = 0;
            if (str[i] == '\n') continue;
        }
        sink_line[sink_used++] = str[i];
    }
    pthread_mutex_unlock(&sink_lock);
}

/* ---- frames and input -------------------------------------------------- */

/* Wine presents on its own threads: keep a copy for the main thread. The
 * two frame buffers are mapped, not static: the title image must stay clear
 * of the low range PE32 executables occupy, and libc's heap is too small. */
static PwWineFrameBox frames;
static uint8_t *frame_shown;

/* A created Wine thread is still bootstrap: a missing executable or DLL can
 * fail there. Only validated game presentation (a nonblank frame actually
 * shown, or sustained Vulkan presentation) advances the durable record. */
static void observe_game_start(void)
{
    int expected = 0;

    if (!per_game_mode || !__atomic_compare_exchange_n(&per_game_running, &expected, 1, 0,
                                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    int session_status = pw_title_session_running(&title_session);
    PS5LOG_LOG("PW_WINE64 session id=%s phase=running evidence=graphics status=%d",
               title_session.session_id, session_status);
}

static int wine_present(void *context, const void *bgra, uint32_t width, uint32_t height,
                        uint32_t stride)
{
    (void)context;
    return pw_wine_frame_box_put(&frames, bgra, width, height, stride);
}

/* A game presenting with Vulkan scans out through the GPU driver's own video
 * output (patch 0460), which the title must close first. The main thread
 * owns the title's, so the driver's request waits for it to be closed. */
static int display_request, display_closed;
enum { PW_WINE64_QUIESCE_MS = 500 };

/* Wine's dlsym, for the exports of the modules it loaded (libvulkan.prx). */
static void *(*wine_dlsym_fn)(void *, const char *);

/* [helper]: a second program beside the game, in a local process on this
 * title's Wine server (native/pw_helper_ps5.h). Wine's main thread runs
 * helper_start once it is connected to the server and before it loads the
 * game (Wine patch 1013), so the game finds its helper from the first
 * instruction. Nothing here stops the game: without a helper it starts alone. */
static struct {
    PwHelperConfig config;
    PwHelper helper;
    void *(*wine_dlopen)(const char *, int);
    char server_module[320], grant_helper[PW_TITLE_SANDBOX_PATH_SIZE + 16], log_path[320];
    char ready_path[PW_WINE_LIBRARY_PATH + PW_APP_ID_CAPACITY + PW_GAME_HELPER_PATH_CAPACITY + 16];
    int session;    /* pw_helper_start returned with the helper running: the loop may poll it (atomic) */
    int launcher;   /* [helper] identity = launcher: the game's storefront launcher */
    char launcher_image[64];  /* the launcher program's base name, for the game's launcher check */
} helper_state;

static void helper_log(const char *line)
{
    PS5LOG_LOG("PW_WINE64 %s", line);
}

/* One more client socket from the in-process server, which ntdll has started. */
static int helper_server_connect(void *context)
{
    void *module;
    int (*connect_server)(const char *);

    (void)context;
    if (!helper_state.wine_dlopen || !wine_dlsym_fn) return -1;
    if (!(module = helper_state.wine_dlopen(helper_state.server_module, 2 /* RTLD_NOW */))) return -1;
    connect_server = (int (*)(const char *))wine_dlsym_fn(module, "pw_wineserver_connect");
    return connect_server ? connect_server(NULL) : -1;
}

static void helper_start(void)
{
    const int status = pw_helper_start(&helper_state.config, &helper_state.helper);

    PS5LOG_LOG("PW_WINE64 helper status=%d pid=%d ready=%d program=%s", status, (int)helper_state.helper.pid,
               helper_state.helper.ready, helper_state.config.program);
    if (status == 0) __atomic_store_n(&helper_state.session, 1, __ATOMIC_RELEASE);
    /* The game's launcher check (storefront games) reads its parent process's module path. The launcher runs as this
     * helper, whose Wine pid it writes into the ready file ("ok pid=N"). Tell the game's ntdll/kernelbase (patches
     * 1022/1023) that pid and the launcher's image name, so the unpatched game finds a launcher as its parent. */
    if (status == 0 && helper_state.launcher && helper_state.helper.ready && helper_state.config.ready_path) {
        FILE *rf = fopen(helper_state.config.ready_path, "r");
        unsigned long launcher_pid = 0;
        if (rf) {
            char line[64] = {0};
            if (fgets(line, sizeof line, rf)) {
                const char *at = strstr(line, "pid=");
                if (at) launcher_pid = strtoul(at + 4, NULL, 10);
            }
            fclose(rf);
        }
        if (launcher_pid) {
            char pid_text[16];
            snprintf(pid_text, sizeof pid_text, "%lu", launcher_pid);
            setenv("PW_LAUNCHER_PID", pid_text, 1);
            if (helper_state.launcher_image[0]) setenv("PW_LAUNCHER_IMAGE", helper_state.launcher_image, 1);
            PS5LOG_LOG("PW_WINE64 helper launcher pid=%lu image=%s", launcher_pid, helper_state.launcher_image);
        } else {
            PS5LOG_LOG("PW_WINE64 helper launcher: no pid in the ready file; the launcher check is not answered");
        }
    }
}

/* The console's on-screen keyboard (native/pw_osk_ps5.h): a dialog still up
 * when the title leaves the game is ended with it. */
static PwOskPs5 osk_ps5;

/* Once the display is Vulkan's, the game's last flips are still on their
 * way when Wine exits: RADV's own flip thread submits them after the game's
 * threads are gone. A process replaced with such a flip queued stayed at
 * the system's "Closing" screen (Project Eagle, 2026-10-12). libvulkan.prx
 * drains them (pw_videoout_quiesce); an older driver has no such export. */
static void display_quiesce(const char *reason)
{
    int (*quiesce)(unsigned, unsigned *, int *);
    unsigned waited = 0;
    int pending = 0, status;

    pw_osk_ps5_close(&osk_ps5);
    if (!__atomic_load_n(&display_closed, __ATOMIC_ACQUIRE) || !wine_dlsym_fn) return;
    quiesce = (int (*)(unsigned, unsigned *, int *))(uintptr_t)wine_dlsym_fn(NULL, "pw_videoout_quiesce");
    if (!quiesce) {
        PS5LOG_LOG("PW_WINE64 display quiesce reason=%s status=unavailable", reason);
        return;
    }
    status = quiesce(PW_WINE64_QUIESCE_MS, &waited, &pending);
    PS5LOG_LOG("PW_WINE64 display quiesce reason=%s status=%d waited_ms=%u pending=%d", reason, status,
               waited, pending);
}

static int wine_release_display(void *context)
{
    (void)context;
    __atomic_store_n(&display_request, 1, __ATOMIC_RELEASE);
    for (int waited = 0; waited < 5000; waited++) {
        if (__atomic_load_n(&display_closed, __ATOMIC_ACQUIRE)) return 0;
        usleep(1000);
    }
    return -1;
}

/* ---- sound -------------------------------------------------------------- */

/* Wine's audio driver (wine/wineps5) mixes every stream a game plays into
 * one grain at a time and hands it to this sink, which plays it on the
 * console's main port. sceAudioOutOutput returns once the port has taken
 * the grain, so the port clocks the driver.
 *
 * Every half second the sink reads the port's state and logs it when it
 * changes: where the console plays it (TV or headset) and its reroute
 * counter. [debug] env = PW_AUDIO_ROUTE=headset also opens the foreground
 * user's personal port and plays there while it reports a headset and the
 * main port does not (src/pw_audio_route.h); =main-user opens the main port
 * as that user instead of the system user. Both ports stay open, so a move
 * is the next grain going to the other one: nothing closes under a grain. */
_Static_assert(PW_WINE_AUDIO_GRAIN == PW_AUDIO_PS5_GRAIN && PW_WINE_AUDIO_RATE == PW_AUDIO_PS5_RATE,
               "Wine's audio grain is the port's");
static PwAudioPs5Ops audio_ops;
static int audio_port = -1, audio_personal = -1;
static PwAudioRoute audio_route;
/* [audio] volume: the game's percent of its mix, applied here so it holds on
 * whichever port plays. */
static uint32_t audio_volume = PW_GAME_VOLUME_MAX;
/* Grains played, and those with any sound in them. */
static volatile unsigned long audio_grains, audio_audible;
/* Changes of the main port's state the capture thread saw while a game
 * recorded: a headset came or went. The microphone may reopen on it
 * (PW_AUDIO_MIC_REOPEN=plug). Only the capture thread moves it, so one plug
 * is one reopen. */
static uint32_t audio_plug_epoch;

static void audio_log_state(const char *name, PwAudioRouteState state, int status,
                            const PwAudioPs5PortState *raw)
{
    const uint8_t *bytes = (const uint8_t *)raw;
    char hex[2 * 32 + 1];

    for (size_t i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", bytes[i]);
    PS5LOG_LOG("PW_WINE64 audio %s status=%#x output=%#x reroute=%u raw=%s", name, (unsigned)status,
               (unsigned)state.output, (unsigned)state.reroute_counter, hex);
}

static void audio_check_route(void)
{
    PwAudioPs5PortState main_raw, personal_raw;
    int main_status, personal_status = 0;
    PwAudioRouteState main = pw_audio_ps5_port_state(&audio_ops, audio_port, &main_status, &main_raw);
    PwAudioRouteState personal = { 0, 0, 0 };

    if (audio_personal >= 0)
        personal = pw_audio_ps5_port_state(&audio_ops, audio_personal, &personal_status, &personal_raw);
    int changed = pw_audio_route_update(&audio_route, &main, audio_personal >= 0 ? &personal : NULL);
    if (!(changed & PW_AUDIO_ROUTE_STATE_CHANGED)) return;
    audio_log_state("main", main, main_status, &main_raw);
    if (audio_personal >= 0) audio_log_state("personal", personal, personal_status, &personal_raw);
    if (changed & PW_AUDIO_ROUTE_PORT_CHANGED)
        PS5LOG_LOG("PW_WINE64 audio route=%s switches=%u", pw_audio_route_port(&audio_route) ==
                   PW_AUDIO_ROUTE_PORT_PERSONAL ? "personal" : "main", (unsigned)audio_route.switches);
}

static int wine_audio(void *context, const int16_t *frames)
{
    static int16_t scaled[2 * PW_WINE_AUDIO_GRAIN];

    (void)context;
    audio_grains++;
    for (size_t i = 0; i < 2u * PW_WINE_AUDIO_GRAIN; i++)
        if (frames[i]) { audio_audible++; break; }
    if (audio_volume < PW_GAME_VOLUME_MAX) {
        pw_audio_mix_volume(frames, scaled, PW_WINE_AUDIO_GRAIN, audio_volume);
        frames = scaled;
    }
    if (pw_audio_route_due(&audio_route)) audio_check_route();
    if (pw_audio_route_port(&audio_route) == PW_AUDIO_ROUTE_PORT_PERSONAL) {
        int status = audio_ops.output(audio_personal, frames);
        if (status >= 0) return 0;
        /* back to the main port with this same grain */
        pw_audio_route_failed(&audio_route);
        PS5LOG_LOG("PW_WINE64 audio personal refused a grain status=%#x route=main", (unsigned)status);
    }
    return audio_ops.output(audio_port, frames) < 0 ? -1 : 0;
}

/* The microphone (native/pw_audio_in_ps5.h), which Wine's capture endpoint
 * reads: the player's, opened by the driver's capture thread only while a
 * game captures, and only from that thread. */
static PwAudioInPs5 audio_in;

static void microphone_log(const char *line)
{
    PS5LOG_LOG("PW_WINE64 microphone %s", line);
}

/* The output port opens only under the console's umask 0 (see the sink),
 * but the microphone opens while the game runs, and the umask is the
 * process's: lowering it then would widen the mode of files other threads
 * make in that moment. It is opened under the private umask; if the console
 * refuses it there, the log shows each attempt's answer. */
static int microphone_open(void *context, uint32_t *rate)
{
    (void)context;
    return pw_audio_in_ps5_open(&audio_in, rate) == PW_OK ? 0 : -1;
}

/* The main port's state as the capture thread last saw it; it reads the
 * state itself, so a game that records without playing is covered too. Only
 * the capture thread reads or writes these. */
static PwAudioRouteState microphone_port_seen;
static uint32_t microphone_port_reads;

static int microphone_read(void *context, int16_t *frames)
{
    (void)context;
    if (!(microphone_port_reads++ % PW_AUDIO_ROUTE_CHECK_GRAINS) && audio_port >= 0) {
        const PwAudioRouteState state = pw_audio_ps5_port_state(&audio_ops, audio_port, NULL, NULL);
        if (microphone_port_reads > 1 && (state.known != microphone_port_seen.known ||
            state.output != microphone_port_seen.output ||
            state.reroute_counter != microphone_port_seen.reroute_counter))
            __atomic_add_fetch(&audio_plug_epoch, 1, __ATOMIC_RELEASE);
        microphone_port_seen = state;
    }
    return pw_audio_in_ps5_read(&audio_in, frames, __atomic_load_n(&audio_plug_epoch, __ATOMIC_ACQUIRE)) == PW_OK ? 0 : -1;
}

static void microphone_close(void *context)
{
    (void)context;
    pw_audio_in_ps5_close(&audio_in);
}

_Static_assert(PW_WINE_AUDIO_INPUT_GRAIN == PW_AUDIO_IN_PS5_GRAIN, "Wine's microphone grain is the console's");

/* [debug] env PW_AUDIO_MIC_PROBE=1: before the game starts, open the
 * microphone as general 48 kHz and as voice chat 16 kHz, read two grains
 * from each and close it, once under the console's umask 0 (as the output
 * port opens) and once under the private umask, logging every answer: the
 * silent state, each read's result, time and loudest sample. Reads that
 * time out under one umask and not the other say which the microphone
 * needs. Nothing else runs yet, so umask 0 here widens no other file. */
static void microphone_probe(const PwAudioInPs5Ops *ops, int user, int lower_mask)
{
    static int16_t frames[PW_AUDIO_IN_PS5_GRAIN];
    static const struct { int type; uint32_t rate; } tries[] = {
        { PW_AUDIO_IN_PS5_TYPE_GENERAL, 48000 }, { PW_AUDIO_IN_PS5_TYPE_VOICE_CHAT, 16000 },
    };
    const char *label = lower_mask ? "umask0" : "private";

    for (size_t t = 0; t < sizeof(tries) / sizeof(tries[0]); t++) {
        const int mask = lower_mask ? pw_title_ps5_umask(0) : -1;
        const int handle = ops->open(user, tries[t].type, 0, PW_AUDIO_IN_PS5_GRAIN, tries[t].rate,
                                     PW_AUDIO_IN_PS5_FORMAT_S16_MONO);
        const int state = handle >= 0 ? ops->silent_state(handle) : 0;

        PS5LOG_LOG("PW_WINE64 microphone probe %s user=%d type=%d rate=%u open=%#x silent=%#x", label, user,
                   tries[t].type, (unsigned)tries[t].rate, (unsigned)handle, (unsigned)state);
        for (int i = 0; handle >= 0 && i < 2; i++) {
            const uint64_t start = now_ns();
            int peak = 0, result;

            memset(frames, 0, sizeof(frames));
            result = ops->input(handle, frames);
            for (size_t f = 0; f < PW_AUDIO_IN_PS5_GRAIN; f++) {
                const int value = frames[f] < 0 ? -frames[f] : frames[f];
                if (value > peak) peak = value;
            }
            PS5LOG_LOG("PW_WINE64 microphone probe %s read=%d result=%#x ms=%u peak=%d silent=%#x", label, i,
                       (unsigned)result, (unsigned)((now_ns() - start) / 1000000u), peak,
                       (unsigned)ops->silent_state(handle));
        }
        if (handle >= 0)
            PS5LOG_LOG("PW_WINE64 microphone probe %s close=%#x", label, (unsigned)ops->close(handle));
        if (mask >= 0) (void)pw_title_ps5_umask((unsigned)mask);
    }
}

/* A [debug] env value of the profile, or NULL. */
static const char *debug_env_value(const PwGameProfile *game, const char *name)
{
    PwGameEnv env[PW_GAME_DEBUG_ENV_MAX];
    size_t count = pw_game_debug_env(game, env);

    for (size_t i = 0; i < count; i++)
        if (!strcmp(env[i].name, name)) return env[i].value;
    return NULL;
}

/* Scale a frame onto the whole screen as the profile asks (fit keeps the
 * aspect ratio: 800x600 becomes 1440x1080), straight into the scanout, and
 * flip it. */
/*
 * Once a game's Vulkan swapchain owns the video output, its GDI frames (a
 * DirectShow movie drawn outside Direct3D) are shown through RADV's VideoOut
 * WSI while no swapchain presents: libvulkan.prx's pw_videoout_idle and
 * pw_videoout_show_tiled, found with Wine's dlsym among the modules it has
 * loaded (a NULL handle), which never loads a second driver. The frame is
 * drawn as the title's own presenter draws it.
 */
typedef struct VulkanFrames {
    int resolved;
    int (*idle)(void);
    int (*show_tiled)(const void *, uint64_t, uint32_t, uint32_t);
    uint32_t *tiled;
    uint64_t shown, busy, failed;
} VulkanFrames;

static void vulkan_frames_resolve(VulkanFrames *vf, const PwPrxDescriptor *ntdll)
{
    void *(*wine_dlsym)(void *, const char *) = (void *(*)(void *, const char *))
        (uintptr_t)pw_prx_lookup(ntdll, "dlsym");

    vf->resolved = 1;
    if (wine_dlsym) {
        vf->idle = (int (*)(void))(uintptr_t)wine_dlsym(NULL, "pw_videoout_idle");
        vf->show_tiled = (int (*)(const void *, uint64_t, uint32_t, uint32_t))
            (uintptr_t)wine_dlsym(NULL, "pw_videoout_show_tiled");
    }
    if (vf->idle && vf->show_tiled) {
        void *tiled = mmap(NULL, PW_VIDEOOUT_PS5_FRAME_BYTES, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
        vf->tiled = tiled == MAP_FAILED ? NULL : tiled;
    }
    PS5LOG_LOG("PW_WINE64 vulkan frames idle=%d show=%d buffer=%d", vf->idle != NULL,
               vf->show_tiled != NULL, vf->tiled != NULL);
}

/* The performance overlay's memory line ([display] hud = full): the game's
 * direct memory, which only Wine counts, handed to libvulkan.prx's
 * pw_hud_memory once a second. The driver loads when the game first uses
 * Vulkan, so it is looked up every 5 s until found. */
typedef struct HudMemory {
    void (*push)(uint64_t used, uint64_t peak);
    uint64_t looked;    /* the second it was last looked up */
} HudMemory;

static void hud_memory_tick(HudMemory *hm, const PwPrxDescriptor *ntdll,
                            unsigned int (*memory_stats)(uint64_t *, unsigned int), uint64_t second)
{
    uint64_t m[2] = { 0 };

    if (!memory_stats) return;
    if (!hm->push) {
        void *(*wine_dlsym)(void *, const char *);

        if (hm->looked && second < hm->looked + 5) return;
        hm->looked = second ? second : 1;
        wine_dlsym = (void *(*)(void *, const char *))(uintptr_t)pw_prx_lookup(ntdll, "dlsym");
        if (wine_dlsym)
            hm->push = (void (*)(uint64_t, uint64_t))(uintptr_t)wine_dlsym(NULL, "pw_hud_memory");
        if (!hm->push) return;
        PS5LOG_LOG("PW_WINE64 hud memory to the driver");
    }
    if (memory_stats(m, 2) >= 2) hm->push(m[0], m[1]);
}

/*
 * While a game loads, Wine and the game show nothing for seconds: the
 * title shows a spinner (src/pw_spinner.h) until the game's first frame
 * with content, or until it has presented with Vulkan for a second on end.
 * One present is not enough: a Direct3D game presents once when it creates
 * its device, then loads for seconds (Warcraft III: 25 s, measured). Blank
 * frames until then are not shown. Half a second passes first, so a game
 * that is quick to show something never flashes it.
 */
enum { PW_WINE64_SPINNER_DELAY_MS = 500, PW_WINE64_SPINNER_STEP_MS = 83,
       PW_WINE64_PRESENTING_MS = 1000 };
typedef struct Loading {
    int content;               /* the game has shown something */
    uint32_t *pixels;          /* PW_SPINNER_WIDTH x PW_SPINNER_HEIGHT */
    uint32_t step;
    uint64_t next_ns;
    uint64_t presenting_since;  /* the Vulkan driver busy without a pause, or 0 */
} Loading;

/* The game has shown something: no more spinner. */
static void loading_done(Loading *loading, const char *by)
{
    if (loading->content) return;
    loading->content = 1;
    PS5LOG_LOG("PW_WINE64 loading done by=%s spinner_steps=%u", by, loading->step);
}

/* The spinner's next image, or NULL when none is due. */
static const PwPresentFrame *loading_frame(Loading *loading, uint64_t now, uint64_t started,
                                           PwPresentFrame *frame)
{
    if (loading->content || now - started < PW_WINE64_SPINNER_DELAY_MS * 1000000ull ||
        now < loading->next_ns)
        return NULL;
    if (!loading->pixels) {
        void *pixels = mmap(NULL, (size_t)PW_SPINNER_WIDTH * PW_SPINNER_HEIGHT * 4,
                            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (pixels == MAP_FAILED) {
            loading_done(loading, "no-memory");
            return NULL;
        }
        loading->pixels = pixels;
    }
    pw_spinner_draw(loading->pixels, PW_SPINNER_WIDTH, PW_SPINNER_HEIGHT, PW_SPINNER_WIDTH,
                    loading->step++);
    loading->next_ns = now + PW_WINE64_SPINNER_STEP_MS * 1000000ull;
    *frame = (PwPresentFrame){ (const uint8_t *)loading->pixels, PW_SPINNER_WIDTH, PW_SPINNER_HEIGHT,
                               PW_SPINNER_WIDTH * 4, PW_PRESENT_BGRX8 };
    return frame;
}

/* Whether a frame the game drew is shown: always once it has shown content. */
static int loading_admits(Loading *loading, const PwPresentView *view)
{
    if (!loading->content &&
        !pw_spinner_frame_blank(view->pixels, view->width, view->height, view->stride))
        loading_done(loading, "frame");
    return loading->content;
}

/* Draws frame for the Vulkan driver and shows it: 1 when shown. */
static int vulkan_frames_flip(VulkanFrames *vf, const PwPresentFrame *frame, int scaling)
{
    if (pw_videoout_ps5_draw_scaled(frame, scaling, 0x000000u, vf->tiled) != PW_OK) {
        vf->failed++;
        return 0;
    }
    int status = vf->show_tiled(vf->tiled, PW_VIDEOOUT_PS5_FRAME_BYTES, PW_VIDEOOUT_PS5_WIDTH,
                                PW_VIDEOOUT_PS5_HEIGHT);
    if (status == 0) vf->shown++;
    else if (status == 1) vf->busy++;
    else if (!vf->failed++) PS5LOG_LOG("PW_WINE64 vulkan frames show failed=%d", status);
    return status == 0;
}

/* 1 when the newest GDI frame, or the spinner while the game loads, was
 * shown through the Vulkan driver. A game presenting has shown content. */
static int vulkan_frames_show(VulkanFrames *vf, uint64_t *sequence, int scaling, Loading *loading,
                              uint64_t now, uint64_t started)
{
    PwPresentView view;
    PwPresentFrame spinner;
    const PwPresentFrame *next;

    if (!vf->tiled) return 0;
    if (!vf->idle()) {
        if (!loading->presenting_since) loading->presenting_since = now;
        else if (now - loading->presenting_since >= PW_WINE64_PRESENTING_MS * 1000000ull) {
            loading_done(loading, "vulkan");
            observe_game_start();
        }
        return 0;
    }
    loading->presenting_since = 0;
    if (pw_wine_frame_box_take(&frames, sequence, frame_shown, PW_WINE64_MAX_FRAME, &view) == 1 &&
        loading_admits(loading, &view)) {
        const PwPresentFrame frame = { view.pixels, view.width, view.height, view.stride,
                                       PW_PRESENT_BGRX8 };
        return vulkan_frames_flip(vf, &frame, scaling);
    }
    if ((next = loading_frame(loading, now, started, &spinner)))
        return vulkan_frames_flip(vf, next, PW_PRESENT_SCALE_FIT);
    return 0;
}

static int show_scaled(PwVideoOutPs5 *video, const PwPresentView *view, int scaling)
{
    const PwPresentFrame frame = { view->pixels, view->width, view->height, view->stride,
                                   PW_PRESENT_BGRX8 };

    return pw_videoout_ps5_present_scaled(video, &frame, scaling, 0x000000u);
}

/* ---- fd 1 and fd 2 -> ps5log ------------------------------------------- */

/* The in-process wineserver writes its errors with fprintf(stderr), and a
 * console program's output reaches Wine's standard output handle, fd 1,
 * neither of which a title shows: each becomes one end of a socket pair
 * (pipe() is not available and dup2 onto fd 2 is refused, measured) whose
 * lines a thread forwards as "WINESERVER ..." and "STDOUT ..." records. */
typedef struct PwFdForward { int reader; const char *tag; } PwFdForward;

static void *forward_fd(void *arg)
{
    const PwFdForward *forward = arg;
    char buffer[1024];
    size_t used = 0;

    for (;;) {
        ssize_t got = read(forward->reader, buffer + used, sizeof(buffer) - 1 - used);
        if (got <= 0) break;
        used += (size_t)got;
        for (;;) {
            char *newline = memchr(buffer, '\n', used);
            if (!newline && used < sizeof(buffer) - 1) break;
            size_t line = newline ? (size_t)(newline - buffer) : used;
            buffer[line] = 0;
            if (line && buffer[line - 1] == '\r') buffer[line - 1] = 0;
            PS5LOG_LOG("%s %s", forward->tag, buffer);
            line += newline ? 1u : 0u;
            memmove(buffer, buffer + line, used - line);
            used -= line;
        }
    }
    return NULL;
}

/* Close fd first: descriptors are allocated lowest first, so one end of the
 * new pair takes its number. Both ends of a socket pair are alike, so that
 * end is the writer and the other the reader, with no dup2. */
static int capture_fd(int fd, PwFdForward *forward)
{
    int pair[2];
    pthread_t thread;

    close(fd);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return -1;
    if (pair[0] == fd || pair[1] == fd) {
        forward->reader = pair[0] == fd ? pair[1] : pair[0];
    } else {
        /* lower numbers were free too: move the writer onto fd */
        forward->reader = pair[0];
        if (dup2(pair[1], fd) != fd) return -3;
    }
    return pthread_create(&thread, NULL, forward_fd, forward) ? -4 : 0;
}

/* ---- one game per process -------------------------------------------- */

static PwWineLaunch launch;

/* End a single-program title for the console's home. A process that ends
 * by itself, by exit() or _exit(0) alike, is reported by the console as
 * "Something went wrong with this game or app"; one the system closes is
 * not. So the title asks the system to close it, as the PS button's Close
 * does (sceSystemServiceKillApp, as homebrew_ps5-optional-shsrv's
 * bigapp-control closes a title), after its last flips are drained; if the
 * system refuses, or has not closed it in PW_WINE64_LEAVE_WAIT_S, it ends
 * itself. Does not return. */
static void leave_to_home(const char *reason)
{
    int app_id, rc = -1;

    display_quiesce(reason);
    app_id = sceSystemServiceGetAppIdOfRunningBigApp();
    PS5LOG_LOG("PW_WINE64 leave close app_id=0x%x", (unsigned)app_id);
    pw_diagnostics_close(reason);
    if (app_id > 0 && (rc = sceSystemServiceKillApp(app_id, -1, 0, 0)) == 0)
        for (unsigned i = 0; i < PW_WINE64_LEAVE_WAIT_S * 10u; i++) usleep(100000);
    pw_diagnostics_resume();
    PS5LOG_LOG("PW_WINE64 leave close rc=0x%08x: ending the process", (unsigned)rc);
    pw_diagnostics_close(reason);
    _exit(0);
}

/* A notification from the console, over whatever the game draws. Other request
 * types are refused, so it carries the console's "Debug:" header. The title
 * loop and the game's threads (wine_notify) both send: the request is built
 * under a lock. Control characters show as spaces. The request's result, or
 * -1 without the call. */
static pthread_mutex_t notify_lock = PTHREAD_MUTEX_INITIALIZER;
static int title_notify(const char *prefix, const char *text)
{
    static struct { char header[45]; char message[3075]; } request;
    static int (*send)(int, void *, size_t, int);
    int rc = -1;

    pthread_mutex_lock(&notify_lock);
    if (!send) {
        void *symbol = NULL;

        if (sceKernelDlsym(0x2001, "sceKernelSendNotificationRequest", &symbol) == 0 && symbol)
            send = (int (*)(int, void *, size_t, int))symbol;
    }
    if (send) {
        memset(&request, 0, sizeof(request));
        snprintf(request.message, sizeof(request.message), "%s%s", prefix, text);
        for (char *at = request.message; *at; at++)
            if ((unsigned char)*at < 0x20u || *at == 0x7f) *at = ' ';
        rc = send(0, &request, sizeof(request), 0);
    }
    pthread_mutex_unlock(&notify_lock);
    return rc;
}

/* The [helper]'s notifications (native/pw_helper_ps5.h): why it didn't get ready, and its start's steps when traced. */
static int helper_notify(const char *text)
{
    const int rc = title_notify("", text);

    PS5LOG_LOG("PW_WINE64 helper notify=%d %s", rc, text);
    return rc;
}

/* How many descriptors this process holds: the title's open-file limit
 * counts them, the game's and its Wine server's for a [helper] too. */
static unsigned count_open_fds(void)
{
    unsigned n = 0;

    for (int fd = 0; fd < 4096; fd++)
        if (fcntl(fd, F_GETFD) != -1) n++;
    return n;
}

/* The [helper]'s program's messages while the game runs: its own text (a
 * friend's name, say), so only its size goes to the log. */
static int helper_message(const char *text)
{
    const int rc = title_notify("", text);

    PS5LOG_LOG("PW_WINE64 helper message bytes=%zu notify=%d", strlen(text), rc);
    return rc;
}

static void trophy_log(const char *line)
{
    PS5LOG_LOG("PW_WINE64 %s", line);
}

static int trophy_fallback(const char *text)
{
    return title_notify("", text);
}

static int helper_trophy(const PwTrophyEvent *event)
{
    const int queued = pw_trophy_ps5_post(event);

    PS5LOG_LOG("PW_WINE64 helper trophy kind=%s queued=%d",
               event && event->kind == PW_TROPHY_KIND_PLATINUM ? "platinum" : "unlock", queued);
    return queued;
}

static void gbe_trophy(const PwTrophyEvent *event, void *context)
{
    const int queued = pw_trophy_ps5_post(event);

    (void)context;
    PS5LOG_LOG("PW_WINE64 offline trophy kind=%s queued=%d",
               event && event->kind == PW_TROPHY_KIND_PLATINUM ? "platinum" : "unlock", queued);
}

#ifdef PW_TROPHY_TEST_MENU
/* Validation helper: cycles through 3 realistic simulated trophy unlocks
 * (real Steam badge, game logo icon0.png fallback, and Platinum 100%). */
static void post_simulated_trophy(void)
{
    static unsigned step;
    PwTrophyEvent ev;

    memset(&ev, 0, sizeof(ev));
    switch (step++ % 3u) {
        case 0:
            ev.kind = PW_TROPHY_KIND_UNLOCK;
            snprintf(ev.api_name, sizeof(ev.api_name), "TEST_BADGE");
            snprintf(ev.title, sizeof(ev.title), "Wake Up Call");
            snprintf(ev.subtitle, sizeof(ev.subtitle), "Survive the manual override");
            snprintf(ev.icon, sizeof(ev.icon),
                     "https://shared.fastly.steamstatic.com/community_assets/images/apps/620/SURVIVE_CONTAINER_RIDE.jpg");
            break;
        case 1:
            ev.kind = PW_TROPHY_KIND_UNLOCK;
            snprintf(ev.api_name, sizeof(ev.api_name), "TEST_FALLBACK");
            snprintf(ev.title, sizeof(ev.title), "Game Logo Fallback");
            snprintf(ev.subtitle, sizeof(ev.subtitle), "Simulated trophy using game icon0.png");
            break;
        default:
            ev.kind = PW_TROPHY_KIND_PLATINUM;
            snprintf(ev.api_name, sizeof(ev.api_name), "TEST_PLATINUM");
            snprintf(ev.title, sizeof(ev.title), "You Monster (100%%)");
            snprintf(ev.subtitle, sizeof(ev.subtitle), "All achievements unlocked!");
            snprintf(ev.icon, sizeof(ev.icon),
                     "https://shared.fastly.steamstatic.com/community_assets/images/apps/620/WAKE_UP.jpg");
            break;
    }
    PS5LOG_LOG("PW_WINE64 simulated trophy queued=%d kind=%s",
               pw_trophy_ps5_post(&ev), ev.kind == PW_TROPHY_KIND_PLATINUM ? "platinum" : "unlock");
}

/* Watches <prefix>/drive_c/playden/test-trophy.txt once per second so a
 * developer can drop a line via FTP to simulate an unlock live in-game. */
static void poll_test_trophy(const char *prefix, uint64_t now_ms)
{
    static uint64_t next_ms;
    char path[512];
    int fd;

    if (!prefix || !prefix[0] || now_ms < next_ms) return;
    next_ms = now_ms + 1000u;
    if (snprintf(path, sizeof(path), "%s/drive_c/playden/test-trophy.txt", prefix) >= (int)sizeof(path))
        return;
    fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return;
    {
        char buf[1024];
        const ssize_t got = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        unlink(path);
        if (got > 0) {
            PwTrophyEvent ev;
            buf[got] = '\0';
            if (pw_trophy_record_parse(buf, (size_t)got, &ev)) {
                (void)pw_trophy_ps5_post(&ev);
                return;
            }
        }
        post_simulated_trophy();
    }
}
#endif

static void input_switch_notify(const char *label)
{
    int rc = title_notify("Controls: ", label[0] ? label : "switched");

    PS5LOG_LOG("PW_WINE64 input switch to=%s notify=%d", label[0] ? label : "-", rc);
}

/* Code in the game asks for a notification (patch 1010, menu/pw_title_notify.h),
 * on one of its threads. At most PW_WINE64_NOTIFY_BURST in any
 * PW_WINE64_NOTIFY_WINDOW_NS are shown; the rest are refused, and the
 * caller logs them. */
enum { PW_WINE64_NOTIFY_BURST = 4 };
#define PW_WINE64_NOTIFY_WINDOW_NS (10u * 1000000000ull)
static int wine_notify(void *context, const char *text)
{
    static pthread_mutex_t rate_lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t sent[PW_WINE64_NOTIFY_BURST];
    static unsigned next;
    uint64_t now = now_ns();
    int rc = -1, allowed;

    (void)context;
    pthread_mutex_lock(&rate_lock);
    allowed = !sent[next] || now - sent[next] >= PW_WINE64_NOTIFY_WINDOW_NS;
    if (allowed) {
        sent[next] = now ? now : 1;
        next = (next + 1u) % PW_WINE64_NOTIFY_BURST;
    }
    pthread_mutex_unlock(&rate_lock);
    if (allowed) rc = title_notify("", text);
    PS5LOG_LOG("PW_WINE64 notify bytes=%zu rc=%d%s", strlen(text), rc, allowed ? "" : " (too many)");
    return rc == 0 ? 0 : 1;
}

/* Replace this per-game title with itself and chain=N, to run the program
 * the game asked for (exec_chain_take). A handed-off launch keeps its session
 * across the restart, so whoever started it sees how the last program ended.
 * Returns only on failure. */
static void restart_chain(unsigned depth)
{
    static char sandbox_eboot[sizeof(sandbox_app0) + sizeof("/eboot.bin")];
    static char word[16];
    static char session_word[sizeof("session=") + PW_TITLE_SESSION_ID_SIZE];
    const char *const eboots[] = { "/app0/eboot.bin", sandbox_eboot };
    char *next[] = { word, NULL, NULL };

    snprintf(word, sizeof(word), "chain=%u", depth);
    if (title_session_argument) {
        snprintf(session_word, sizeof(session_word), "%s", title_session_argument);
        next[1] = session_word;
    }
    snprintf(sandbox_eboot, sizeof(sandbox_eboot), "%s/eboot.bin", sandbox_app0);
    display_quiesce("exec-chain");
    close_title_publication();
    for (size_t i = 0; i < sizeof(eboots) / sizeof(eboots[0]); i++) {
        PS5LOG_LOG("PW_WINE64 chain restart %s eboot=%s", word, eboots[i]);
        pw_diagnostics_close("exec-chain");
        int rc = sceSystemServiceLoadExec(eboots[i], next);
        pw_diagnostics_resume();
        PS5LOG_LOG("PW_WINE64 chain restart failed rc=0x%08x", (unsigned)rc);
    }
}

static int sandbox_probe(const char *dir, const char *eboot, uint64_t *made, void *context)
{
    struct stat st;

    (void)context;
    if (stat(eboot, &st) != 0 || stat(dir, &st) != 0) return -1;
    *made = (uint64_t)st.st_ctim.tv_sec * 1000000000u + (uint64_t)st.st_ctim.tv_nsec;
    return 0;
}

/* Replace this process with the title again: app's game, or the launcher
 * when app is NULL. /app0 is not visible once /data is granted, so the
 * sandbox's view of the same eboot is tried next. Returns only on failure.
 * A single-program title has no launcher to go to: it closes itself for the
 * console's home instead (leave_to_home). */
static void restart_title(const PwWineApp *app, uint32_t cycle, const char *reason)
{
    static char sandbox_eboot[sizeof(sandbox_app0) + sizeof("/eboot.bin")];
    const char *const eboots[] = { "/app0/eboot.bin", sandbox_eboot };
    static char storage[2 * PW_WINE_LAUNCH_PATH_MAX + 64];
    char *next[PW_WINE_LAUNCH_ARGS];

    if (per_game_mode) {
        PS5LOG_LOG("PW_WINE64 per-game title will exit reason=%s", reason);
        return;
    }
    if (!app && single_program()) {
        PS5LOG_LOG("PW_WINE64 leave to=home cycle=%u reason=%s", (unsigned)cycle, reason);
        leave_to_home(reason);
    }

    if (!pw_wine_launch_argv(app, cycle, storage, sizeof(storage), next, PW_WINE_LAUNCH_ARGS)) {
        PS5LOG_LOG("PW_WINE64 restart refused: arguments do not fit");
        return;
    }
    display_quiesce(reason);
    snprintf(sandbox_eboot, sizeof(sandbox_eboot), "%s/eboot.bin", sandbox_app0);
    for (size_t i = 0; i < sizeof(eboots) / sizeof(eboots[0]); i++) {
        PS5LOG_LOG("PW_WINE64 restart to=%s cycle=%u reason=%s eboot=%s", app ? app->id : "launcher",
                   (unsigned)cycle, reason, eboots[i]);
        pw_diagnostics_close(reason);
        int rc = sceSystemServiceLoadExec(eboots[i], next);
        pw_diagnostics_resume();
        PS5LOG_LOG("PW_WINE64 restart failed rc=0x%08x", (unsigned)rc);
    }
}

/* A title that ends its process directly is reported by the system as a
 * crash (CE-108255-1, measured after HL2's own Quit). Ask the system to close
 * the per-game title instead, as other titles do, and wait here for it.
 * Returns only if the request is refused. */
static void return_to_home(void)
{
    close_title_publication();
    if (sceSystemServiceLoadExec("exit", NULL) != 0) return;
    for (;;) usleep(100000);
}

/* xinput mode without a player2 preset: the other signed-in users' pads,
 * read and vibrated only on the frame thread (main). Wine's exit asks that
 * thread to stop them, and it answers once they are still. */
static PwPadPlayers players;
static int players_stop, players_stopped;

/* Wine ends the process with exit() when its last program ends. A generic
 * title returns to its catalog; a per-game title records the observation and
 * returns to Home. The callback does not carry Wine's exit status. */
static void on_exit_report(void)
{
    PS5LOG_LOG("PW_WINE64 exit sink_calls=%lu", sink_calls);
    /* The game is gone and can't stop what it left running. The console closes
     * the pads with this process, or with the program a chain goes to. A frame
     * thread that doesn't answer in time doesn't hold up the exit. */
    __atomic_store_n(&players_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 10 && !__atomic_load_n(&players_stopped, __ATOMIC_ACQUIRE); i++) usleep(10000);
    if (per_game_mode) {
        /* A request means the program ran and handed over to another one,
         * even a launcher that never showed a frame. */
        int chain = exec_chain_pending();
        int running = __atomic_load_n(&per_game_running, __ATOMIC_ACQUIRE);

        /* A handed-off launch stays open for the program that comes next. */
        int handover = chain && exec_chain_enabled;
        int keep_session = handover && title_session_argument;

        if (!keep_session) {
            if (handover || (running && !chain)) (void)pw_title_session_exited(&title_session, 0, 0);
            else (void)pw_title_session_failed(&title_session, 0, 0);
        }
        if (chain) {
            if (handover) restart_chain(exec_chain_depth + 1);
            else PS5LOG_LOG("PW_WINE64 chain refused depth=%u", exec_chain_depth);
            unlink(exec_chain_request);
            if (keep_session) (void)pw_title_session_failed(&title_session, 0, 0);
        }
        pw_title_session_close(&title_session);
    } else {
        restart_title(NULL, launch.cycle + 1u, "wine-exit");
    }
    pw_diagnostics_close("wine64-exit");
    if (per_game_mode) return_to_home();
}

/* ---- library ------------------------------------------------------------ */

/* Admission found no drive with this USB game, or more than one. The screen
 * says so instead of the system's error; Wine is not loaded yet. No lease is
 * held while it shows, so Playden can publish meanwhile. A missing drive is
 * looked for again every second, and Circle goes Home. Returns the result of
 * the admission that ended the wait, with video and pad closed for Wine. */
static int wait_for_game_drive(const PwTitlePublicationPlatform *platform, int status,
                               char *error, size_t error_size)
{
    static PwVideoOutPs5 video;
    static PwPadPs5 pad;
    PwPadPs5Ops pad_ops;
    const size_t frame_bytes = (size_t)PW_LAUNCHER_RENDER_WIDTH * PW_LAUNCHER_RENDER_HEIGHT * 4u;
    uint8_t *frame = mmap(NULL, frame_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    int video_status = pw_videoout_ps5_open(&video), pad_status = pw_pad_ps5_platform_ops(&pad_ops);
    int shown = 0, quit = 0;

    if (pad_status == PW_OK)
        pad_status = pw_pad_ps5_open(&pad, &pad_ops, pad_open_map,
                                     sizeof(pad_open_map) / sizeof(pad_open_map[0]));
    PS5LOG_LOG("PW_WINE64 game drive wait video=%s pad=%s frame=%d", pw_result_name(video_status),
               pw_result_name(pad_status), frame != MAP_FAILED);
    /* With no screen there is nothing to wait behind: refuse as before. So too on
     * two drives with no pad: that screen only ends with Circle. */
    for (uint64_t tick = 1; video_status == PW_OK && frame != MAP_FAILED && !quit; tick++) {
        if (status != PW_TITLE_PUBLICATION_ADMISSION_DRIVE_MISSING &&
            status != PW_TITLE_PUBLICATION_ADMISSION_DRIVE_AMBIGUOUS &&
            status != PW_TITLE_PUBLICATION_ADMISSION_BUSY) break;
        if (status == PW_TITLE_PUBLICATION_ADMISSION_DRIVE_AMBIGUOUS && pad_status != PW_OK) break;
        if (status != shown && status != PW_TITLE_PUBLICATION_ADMISSION_BUSY) {
            const PwPresentTarget target = { frame, PW_LAUNCHER_RENDER_WIDTH, PW_LAUNCHER_RENDER_HEIGHT,
                                             PW_LAUNCHER_RENDER_WIDTH * 4u, frame_bytes };
            const PwPresentView view = { frame, target.width, target.height, target.stride,
                                         (uint32_t)frame_bytes };
            int present;

            present = status == PW_TITLE_PUBLICATION_ADMISSION_DRIVE_MISSING ?
                pw_launcher_render_message("Connect the USB drive with this game", "Press Circle to quit", &target) :
                pw_launcher_render_message("This game is on two USB drives",
                                           "Open Playden to fix it. Press Circle to quit", &target);
            if (present == PW_OK) present = pw_videoout_ps5_present(&video, &view);
            if (present != PW_OK) PS5LOG_LOG("PW_WINE64 game drive present=%s", pw_result_name(present));
            PS5LOG_LOG("PW_WINE64 game drive reason=%s", error);
            shown = status;
        }
        if (pad_status == PW_OK && pw_pad_ps5_read(&pad) == PW_OK &&
            (pad.core.pressed_edges & PAD_CIRCLE)) quit = 1;
        pw_diagnostics_tick(now_ns());
        usleep(PW_WINE64_TICK_US);
        if (!quit && status != PW_TITLE_PUBLICATION_ADMISSION_DRIVE_AMBIGUOUS &&
            tick % PW_WINE64_TICKS_PER_S == 0)
            status = pw_title_publication_open(&title_descriptor, platform,
                                               &title_publication, error, error_size);
    }
    const int pad_closed = pad_status == PW_OK ? pw_pad_ps5_close(&pad) : PW_OK;
    const int video_closed = video_status == PW_OK ? pw_videoout_ps5_close(&video) : PW_OK;
    if (frame != MAP_FAILED) munmap(frame, frame_bytes);
    /* Wine opens these itself: a handle left open would stop the game's display. */
    if (status == PW_OK && (pad_closed != PW_OK || video_closed != PW_OK)) {
        PS5LOG_LOG("PW_WINE64 game drive close pad=%s video=%s", pw_result_name(pad_closed), pw_result_name(video_closed));
        pw_title_publication_close(&title_publication);
        snprintf(error, error_size, "the drive screen did not close");
        status = PW_TITLE_PUBLICATION_ADMISSION_INVALID;
    }
    if (quit) {
        PS5LOG_LOG("PW_WINE64 game drive wait ended by the player");
        pw_diagnostics_close("game-drive-quit");
        return_to_home();
        pw_diagnostics_resume();
    }
    return status;
}

/* Complete the one-shot helper exchange before loading profiles or starting
 * Wine. A failed or incomplete request closes this process to Home. */
static int open_library(void)
{
    PwDataMountResult mount;
    char session_error[160];
    int profile_path_refused = 0;
    int status;

    status = pw_data_mount_request(&mount);
    if (status == 0 && !per_game_mode) library_root = PW_WINE64_ROOT_DATA;
    PS5LOG_LOG("PW_WINE64 data_mount data_before=%d elevated_before=%d helper_completed=%d "
               "helper_errno=%d credential_errno=%d data_after=%d elevated_after=%d waited_ms=%d settled_ms=%d root=%s",
               mount.data_before, mount.elevated_before, mount.helper_completed,
               mount.helper_errno, mount.credential_errno, mount.data_after, mount.elevated_after, mount.waited_ms,
               mount.settled_ms, status == 0 ? library_root : "unavailable");
    if (status != 0) return -1;
    if (per_game_mode) {
        /* Open the session report as soon as the private library is reachable,
         * before publication admission, so a refused start leaves its reason
         * (buffered earlier records are flushed into it as well). */
        if (snprintf(per_game_library_root, sizeof(per_game_library_root), "%s/library",
                     title_launch.data_root) >= (int)sizeof(per_game_library_root))
            return -1;
        diagnostics_opened = pw_diagnostics_open(per_game_library_root, PW_BUILD_ID,
                                                 title_launch.default_profile_id, 0) == 0;
        /* The console starts titles with umask 0, so Wine would save the
         * private bottle's registry as 0666, which publication admission then
         * refuses on the next start. Everything this title creates is the app
         * user's. The libkernel gateway resolves only after the grant. */
        const int previous_mask = pw_title_ps5_umask(077);
        PS5LOG_LOG("PW_WINE64 umask private=%d previous=%o errno=%d", previous_mask >= 0,
                   previous_mask >= 0 ? (unsigned)previous_mask : 0u, previous_mask >= 0 ? 0 : errno);
        if (previous_mask < 0) return -1;
        const PwTitlePublicationPlatform platform = {
            .host_root = NULL, .owner_uid = (uint32_t)geteuid(),
            .try_lock_shared = pw_title_publication_ps5_lock, .context = NULL
        };
        status = pw_title_publication_open(&title_descriptor, &platform,
                &title_publication, session_error, sizeof(session_error));
        if (status == PW_TITLE_PUBLICATION_ADMISSION_DRIVE_MISSING ||
            status == PW_TITLE_PUBLICATION_ADMISSION_DRIVE_AMBIGUOUS)
            status = wait_for_game_drive(&platform, status, session_error, sizeof(session_error));
        if (status != 0) {
            PS5LOG_LOG("PW_WINE64 publication refused reason=%s", session_error);
            return -1;
        }
        /* The profile's digest covers its /mnt/usb paths. From here on, and for
         * the game, they are the drive's: Z:\\mnt\\usbN\\... */
        if (pw_title_publication_use_game_mount(&title_publication.profile, title_publication.game_mount,
                                                session_error, sizeof(session_error)) != 0) {
            PS5LOG_LOG("PW_WINE64 publication refused reason=%s", session_error);
            return -1;
        }
        if (title_publication.game_mount[0])
            PS5LOG_LOG("PW_WINE64 game drive mount=%s", title_publication.game_mount);
        library_root = per_game_library_root;
        if ((exec_chain_depth && title_session_argument ?
                 pw_title_session_resume : pw_title_session_start)(
                &title_session, &title_launch, title_session_argument,
                session_error, sizeof(session_error)) != 0) {
            PS5LOG_LOG("PW_WINE64 session start refused reason=%s", session_error);
            return -1;
        }
        PS5LOG_LOG("PW_WINE64 session id=%s origin=%s phase=starting",
                   title_session.session_id, title_session.origin);
        /* The guard admitted and cached these bytes under the lease. Avoid
         * reopening profile/input files after their validation. */
        memset(&library, 0, sizeof(library));
        library.count = 1;
        library.entries[0].status = PW_OK;
        library.entries[0].profile = title_publication.profile;
    }
    status = per_game_mode ? PW_OK : pw_wine_library_load(&library, library_root);
    if (status != PW_OK && per_game_mode) {
        (void)pw_title_session_failed(&title_session, 0, 0);
        PS5LOG_LOG("PW_WINE64 library refused status=%s", pw_result_name(status));
        return -1;
    }
    catalog_count = 0;
    for (uint32_t i = 0; i < library.count; i++) {
        const PwWineLibraryEntry *entry = &library.entries[i];
        if (entry->status != PW_OK) {
            PS5LOG_LOG("PW_WINE64 profile refused file=%s status=%s", entry->file,
                       pw_result_name(entry->status));
            continue;
        }
        const PwGameProfile *game = &entry->profile;
        if (per_game_mode && strcmp(game->app.id, title_launch.default_profile_id)) continue;
        if (per_game_mode) {
            per_game_profile = game;
        }
        if (game->display.width)
            snprintf(catalog_detail[catalog_count], sizeof(catalog_detail[0]), "%s  %s  %ux%u",
                     game->app.architecture == PW_APP_ARCH_PE64 ? "pe64" : "pe32",
                     game->app.graphics == PW_APP_GRAPHICS_DXVK ? "dxvk" :
                     game->app.graphics == PW_APP_GRAPHICS_ZINK ? "opengl" : "gdi",
                     (unsigned)game->display.width, (unsigned)game->display.height);
        else
            snprintf(catalog_detail[catalog_count], sizeof(catalog_detail[0]), "%s  %s",
                     game->app.architecture == PW_APP_ARCH_PE64 ? "pe64" : "pe32",
                     game->app.graphics == PW_APP_GRAPHICS_DXVK ? "dxvk" :
                     game->app.graphics == PW_APP_GRAPHICS_ZINK ? "opengl" : "gdi");
        catalog[catalog_count] = (PwWineApp){ game->app.id, game->app.name,
                                              catalog_detail[catalog_count], game->app.executable };
        catalog_count++;
    }
    if (per_game_mode && (catalog_count != 1 || profile_path_refused)) {
        PS5LOG_LOG("PW_WINE64 default profile refused id=%s matches=%u",
                   title_launch.default_profile_id, (unsigned)catalog_count);
        (void)pw_title_session_failed(&title_session, 0, 0);
        return -1;
    }
    PS5LOG_LOG("PW_WINE64 library status=%s listed_by=%d scan_errno=%d entries=%u games=%u "
                   "root=%s", pw_result_name(status), library.listed_by, library.scan_error,
               (unsigned)library.count, (unsigned)catalog_count, library_root);
    return 0;
}

/* The USB keyboard and mouse's log lines. */
static void hid_log(const char *line)
{
    PS5LOG_LOG("PW_WINE64 hid %s", line);
}

/* The console's on-screen keyboard's. */
static void osk_log(const char *line)
{
    PS5LOG_LOG("PW_WINE64 osk %s", line);
}

/* The process's CPU time, user and system, in milliseconds: a stall that
 * waits shows no growth, one that spins grows by a core a second. */
static unsigned long long cpu_ms(void)
{
    struct rusage usage;

    if (getrusage(RUSAGE_SELF, &usage)) return 0;
    return (unsigned long long)(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000u +
           (unsigned long long)(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000u;
}

/* ---- launcher ----------------------------------------------------------- */

/* Shown until a game is chosen; Wine is not loaded. Does not return. */
static void run_launcher(void)
{
    static PwVideoOutPs5 video;
    static PwPadPs5 pad;
    PwPadPs5Ops pad_ops;
    PwLauncherItem items[PW_WINE_LIBRARY_MAX];
    const size_t frame_bytes = (size_t)PW_LAUNCHER_RENDER_WIDTH * PW_LAUNCHER_RENDER_HEIGHT * 4u;
    uint8_t *frame = mmap(NULL, frame_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    PwLauncherScene scene = { items, 0, PW_LAUNCHER_RENDER_NONE,
        launch.refused ? "THAT GAME IS NOT IN THE LIBRARY" :
        !catalog_count ? "ADD PROFILES TO /DATA/PROSPERO-WIN/PROFILES" :
        launch.cycle ? "WELCOME BACK" : "CHOOSE A GAME" };
    static PwHidPs5 hid;
    int video_status = pw_videoout_ps5_open(&video), pad_status = pw_pad_ps5_platform_ops(&pad_ops);
    int hid_status, dirty = 1, chosen = -1;

    if (pad_status == PW_OK)
        pad_status = pw_pad_ps5_open(&pad, &pad_ops, pad_open_map,
                                     sizeof(pad_open_map) / sizeof(pad_open_map[0]));
    /* A USB keyboard works the launcher too, the pad's user's or else the
     * foreground user's, as in a game. */
    {
        int32_t user = pad_status == PW_OK ? pad.user_id : -1;
        if (user < 0 && pw_pad_ps5_platform_ops(&pad_ops) == PW_OK) {
            (void)pad_ops.user_initialize(NULL);
            (void)pad_ops.foreground_user(&user);
        }
        hid_status = pw_hid_ps5_open(&hid, pw_hid_ps5_system_ops(hid_log), user);
    }
    /* The games, then the refused profiles, listed by file as not available. */
    for (size_t i = 0; i < catalog_count; i++)
        items[scene.count++] = (PwLauncherItem){ catalog[i].name, catalog[i].detail, 1 };
    for (uint32_t i = 0; i < library.count; i++)
        if (library.entries[i].status != PW_OK)
            items[scene.count++] = (PwLauncherItem){ library.entries[i].file, "profile refused", 0 };
    if (scene.count) scene.selected = 0;
    PS5LOG_LOG("PW_WINE64 launcher video=%s pad=%s hid=%s frame=%d apps=%u cycle=%u refused=%u script=%d",
               pw_result_name(video_status), pw_result_name(pad_status), pw_result_name(hid_status),
               frame != MAP_FAILED,
               (unsigned)catalog_count, (unsigned)launch.cycle, launch.refused, PW_WINE64_SCRIPT);
    char log_status[80], report_path[96];
    snprintf(report_path, sizeof(report_path), "GET LOGS OVER FTP: %s/LOGS", library_root);
    int report_help = 0;
    pw_diagnostics_status(log_status, sizeof(log_status));
    scene.status = log_status;
    for (uint64_t tick = 1; chosen < 0; tick++) {
        pw_diagnostics_tick(now_ns());
        if (tick % PW_WINE64_TICKS_PER_S == 0 && !report_help) {
            pw_diagnostics_status(log_status, sizeof(log_status)); dirty = 1;
        }
        uint32_t before = scene.selected;
        if (pad_status == PW_OK && pw_pad_ps5_read(&pad) == PW_OK) {
            static const struct { uint32_t button; PwLauncherAction action; } pad_actions[] = {
                { PAD_RIGHT, PW_LAUNCHER_ACTION_RIGHT }, { PAD_LEFT, PW_LAUNCHER_ACTION_LEFT },
                { PAD_DOWN, PW_LAUNCHER_ACTION_DOWN }, { PAD_UP, PW_LAUNCHER_ACTION_UP },
                { PAD_CROSS, PW_LAUNCHER_ACTION_CHOOSE },
            };
            if (pad.core.pressed_edges & PAD_OPTIONS) {
                report_help = !report_help;
                scene.status = report_help ? report_path : log_status;
                dirty = 1;
            }
            for (size_t i = 0; i < sizeof(pad_actions) / sizeof(pad_actions[0]); i++)
                if ((pad.core.pressed_edges & pad_actions[i].button) &&
                    pw_launcher_navigate(&scene, pad_actions[i].action, (uint32_t)catalog_count))
                    chosen = (int)scene.selected;
        }
        /* Key presses; a keyboard plugged in later is found every few seconds. */
        if (hid.ops.load_module) {
            PwHidPs5Poll poll;

            if (hid_status != PW_OK && tick % (5 * PW_WINE64_TICKS_PER_S) == 0)
                hid_status = pw_hid_ps5_retry(&hid);
            pw_hid_ps5_poll(&hid, &poll);
            for (size_t i = 0; i < poll.count && chosen < 0; i++)
                if (poll.events[i].kind == PW_HID_EVENT_KEY && poll.events[i].down &&
                    pw_launcher_navigate(&scene, pw_launcher_key_action(poll.events[i].code),
                                         (uint32_t)catalog_count))
                    chosen = (int)scene.selected;
        }
        dirty |= scene.selected != before;
        if (PW_WINE64_SCRIPT && tick == 3 * PW_WINE64_TICKS_PER_S) {
            if (launch.cycle >= PW_WINE64_SCRIPT_CYCLES) {
                PS5LOG_LOG("PW_WINE64 launcher script done cycles=%u", (unsigned)launch.cycle);
                pw_diagnostics_close("wine64-script-done");
                _exit(0);
            }
            /* One game per cycle, in the library's order. */
            if (catalog_count) chosen = (int)(launch.cycle % catalog_count);
        }
        if (dirty && video_status == PW_OK && frame != MAP_FAILED) {
            const PwPresentTarget target = { frame, PW_LAUNCHER_RENDER_WIDTH, PW_LAUNCHER_RENDER_HEIGHT,
                                             PW_LAUNCHER_RENDER_WIDTH * 4u, frame_bytes };
            const PwPresentView view = { frame, target.width, target.height, target.stride,
                                           (uint32_t)frame_bytes };
            int status = pw_launcher_render(&scene, &target);
            if (status == PW_OK) status = pw_videoout_ps5_present(&video, &view);
            if (status != PW_OK) PS5LOG_LOG("PW_WINE64 launcher present=%s", pw_result_name(status));
            dirty = 0;
        } else {
            usleep(PW_WINE64_TICK_US);
        }
    }
    PS5LOG_LOG("PW_WINE64 launcher chose=%s", catalog[chosen].id);
    if (pad_status == PW_OK) (void)pw_pad_ps5_close(&pad);
    if (video_status == PW_OK) (void)pw_videoout_ps5_close(&video);
    restart_title(&catalog[chosen], launch.cycle, "launcher");
    pw_diagnostics_close("wine64-launch-failed");
    _exit(1);
}

/* ---- early fault report ------------------------------------------------ */

/* Until Wine installs its own handlers, a fault inside ntdll would end the
 * process silently; report where it happened relative to ntdll's segments.
 * RIP is read at the measured ucontext offset (224). */
static PwWineStart *fault_start;

static void early_fault(int sig, siginfo_t *info, void *opaque)
{
    uint64_t rip = 0, offset = 0;
    int segment = -1;

    memcpy(&rip, (const uint8_t *)opaque + 224, sizeof(rip));
    for (uint32_t i = 0; fault_start && i < fault_start->segment_count; i++) {
        uint64_t base = (uint64_t)(uintptr_t)fault_start->segments[i].address;
        if (rip >= base && rip < base + fault_start->segments[i].size) {
            segment = (int)i;
            offset = rip - base;
            break;
        }
    }
    pw_diagnostics_emergency(sig, (uintptr_t)(info ? info->si_addr : NULL), rip, segment, offset);
    _exit(3);
}

static void install_early_fault_report(PwWineStart *start)
{
    struct sigaction action;

    fault_start = start;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = early_fault;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    sigaction(SIGABRT, &action, NULL);
}

/* ---- PS5 bindings for the start sequence ------------------------------ */

static int set_env(const char *name, const char *value)
{
    return setenv(name, value, 1);
}

struct thread_start { void (*entry)(void *); void *arg; };

static void *thread_trampoline(void *opaque)
{
    struct thread_start start = *(struct thread_start *)opaque;

    free(opaque);
    PS5LOG_LOG("PW_WINE64 thread entered, calling __wine_main");
    start.entry(start.arg);
    PS5LOG_LOG("PW_WINE64 __wine_main returned");
    return NULL;
}

static int start_thread(void (*entry)(void *), void *arg, size_t stack_bytes)
{
    pthread_attr_t attr;
    pthread_t thread;
    struct thread_start *start = malloc(sizeof(*start));
    int status;

    if (!start) return -1;
    start->entry = entry;
    start->arg = arg;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_bytes);
    status = pthread_create(&thread, &attr, thread_trampoline, start);
    pthread_attr_destroy(&attr);
    if (status) free(start);
    return status;
}

#if PW_TITLE_PROBE
/* Step-0 probe for one shell serving many titles: record every way this
 * process can learn its own title ID, before and after the /data grant, in
 * /app0/title-probe.txt (read back over FTP), then exit. */
#include <dirent.h>

int sysctl(const int *name, unsigned length, void *old, size_t *old_length,
           const void *new_value, size_t new_length);

static void probe_list(FILE *out, const char *label, const char *path)
{
    DIR *dir = opendir(path);
    struct dirent *entry;
    unsigned shown = 0;

    fprintf(out, "%s path=%s open=%d errno=%d\n", label, path, dir != NULL, dir ? 0 : errno);
    if (!dir) return;
    while ((entry = readdir(dir)) && shown < 64) {
        fprintf(out, "%s entry=%s\n", label, entry->d_name);
        shown++;
    }
    closedir(dir);
}

static void probe_identity(FILE *out, const char *phase)
{
    struct pw_app_info info;
    struct stat st;
    char text[1024];
    int mib[4] = { 1, 14, 12, -1 };   /* kern.proc.pathname of this process */
    size_t size = sizeof(text) - 1;
    int rc, fd;

    memset(&info, 0, sizeof(info));
    fprintf(out, "%s step=appinfo\n", phase);
    rc = sceKernelGetAppInfo(getpid(), &info);
    fprintf(out, "%s pid=%d uid=%d euid=%d\n", phase, (int)getpid(), (int)getuid(), (int)geteuid());
    fprintf(out, "%s appinfo rc=0x%x app_id=0x%x title_id=%.14s\n", phase, (unsigned)rc,
            (unsigned)info.app_id, info.title_id);
    fprintf(out, "%s app0 stat=%d errno=%d\n", phase, stat("/app0", &st), errno);
    memset(text, 0, sizeof(text));
    fprintf(out, "%s step=sysctl\n", phase);
    rc = sysctl(mib, 4, text, &size, NULL, 0);
    fprintf(out, "%s pathname rc=%d errno=%d value=%s\n", phase, rc, rc ? errno : 0, text);
    memset(text, 0, sizeof(text));
    /* getcwd terminates the title (CE-108255-1, measured) */
    fd = open("/app0/sce_sys/param.json", O_RDONLY);
    fprintf(out, "%s param open=%d errno=%d\n", phase, fd >= 0, fd >= 0 ? 0 : errno);
    if (fd >= 0) {
        char param[4096];
        ssize_t got = read(fd, param, sizeof(param) - 1);
        const char *key;
        close(fd);
        param[got > 0 ? got : 0] = 0;
        key = strstr(param, "\"titleId\"");
        fprintf(out, "%s param bytes=%zd titleId=%.32s\n", phase, got, key ? key : "(absent)");
    }
    probe_list(out, phase, "/mnt/sandbox");
}

/* With the title's probe-allow-list present, install it as a root-owned allow-list
 * for the rule-mode helper probe, the way a launcher would. */
#define PW_PROBE_ALLOW_DIR "/data/title-shell-probe/rule"
static void probe_allow_list(FILE *out)
{
    char list[256];
    struct stat st;
    char source[64];
    int in, fd;
    ssize_t got;

    snprintf(source, sizeof(source), "/data/homebrew/%s/probe-allow-list", title_id);
    in = open(source, O_RDONLY);
    if (in < 0) { fprintf(out, "allow-list source absent\n"); return; }
    got = read(in, list, sizeof(list));
    close(in);
    (void)mkdir("/data/title-shell-probe", 0755);
    (void)mkdir(PW_PROBE_ALLOW_DIR, 0755);
    (void)chmod(PW_PROBE_ALLOW_DIR, 0755);
    (void)unlink(PW_PROBE_ALLOW_DIR "/allow-list");
    fd = open(PW_PROBE_ALLOW_DIR "/allow-list", O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd >= 0) {
        if (got > 0 && write(fd, list, (size_t)got) != got) got = -1;
        (void)fchmod(fd, 0644);
        close(fd);
    }
    fprintf(out, "allow-list write fd=%d bytes=%zd errno=%d\n", fd, got, fd >= 0 ? 0 : errno);
    if (!lstat(PW_PROBE_ALLOW_DIR, &st))
        fprintf(out, "allow-list dir uid=%d mode=%o\n", (int)st.st_uid, (unsigned)(st.st_mode & 07777));
    if (!lstat(PW_PROBE_ALLOW_DIR "/allow-list", &st))
        fprintf(out, "allow-list file uid=%d mode=%o nlink=%d\n", (int)st.st_uid,
                (unsigned)(st.st_mode & 07777), (int)st.st_nlink);
}

static int title_probe(void)
{
    PwDataMountResult grant;
    FILE *out = fopen("/app0/title-probe.txt", "w");
    int rc;

    if (!out) return 1;
    setvbuf(out, NULL, _IONBF, 0);   /* every line lands even if a step crashes */
    fprintf(out, "build=%s compiled_title=%s resolved_title=%s\n", PW_BUILD_ID, PW_TITLE_ID, title_id);
    probe_identity(out, "before");
    fflush(out);
    fprintf(out, "step=grant\n");
    rc = pw_data_mount_request(&grant);
    fprintf(out, "grant rc=%d completed=%d helper_errno=%d credential_errno=%d data_after=%d\n", rc,
            grant.helper_completed, grant.helper_errno, grant.credential_errno, grant.data_after);
    probe_identity(out, "after");
    probe_list(out, "after", "/data/homebrew");
    {   /* can a granted title write a root-owned file (a launcher's allow-list)? */
        uid_t effective = geteuid();
        struct stat st;
        int raised = seteuid(0), raise_errno = raised ? errno : 0, fd = -1, stat_rc = -1;
        if (raised == 0) {
            char path[64];
            snprintf(path, sizeof(path), "/data/homebrew/%s/root-probe.txt", title_id);
            fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) { stat_rc = fstat(fd, &st); close(fd); }
            probe_allow_list(out);
            (void)seteuid(effective);
        }
        fprintf(out, "root-write seteuid=%d errno=%d open=%d file_uid=%d mode=%o restored_euid=%d\n",
                raised, raise_errno, fd >= 0, stat_rc ? -1 : (int)st.st_uid,
                stat_rc ? 0 : (unsigned)(st.st_mode & 07777), (int)geteuid());
    }
    fclose(out);
    return 0;
}
#endif

int main(int argc, char **argv)
{
    static char prefix[PW_WINE_LIBRARY_PATH + PW_APP_ID_CAPACITY], desktop[24], view[8] = "window";
    static char radv_cache[PW_WINE_LIBRARY_PATH + 16];
    static char process_name[PW_WINE_LAUNCH_PATH_MAX];
    enum { WINE64_FIXED_ENV_COUNT = 7,
           WINE64_PROFILE_ENV_CAPACITY = 7 + PW_GAME_GRAPHICS_ENV_MAX + PW_GAME_DISPLAY_ENV_MAX +
                                         PW_GAME_RUNTIME_ENV_MAX + PW_GAME_VERSION_ENV_MAX + PW_GAME_CPU_ENV_MAX +
                                         PW_GAME_CLOCK_ENV_MAX +
                                         PW_GAME_DEBUG_ENV_MAX + PW_GAME_ENVIRONMENT_MAX };
    static PwWineStartEnv extra[WINE64_FIXED_ENV_COUNT + WINE64_PROFILE_ENV_CAPACITY] = {
        { "WINEDEBUG", PW_WINE64_DEBUG },
        /* the i386 exe runs in this process through WoW64; otherwise Wine
         * starts it from start.exe in a new process, which a title cannot */
        { "WINEARCH", "wow64" },
        { "HOME", prefix },
        { "USER", "prospero" },
        { "WINE_PS5_TRACE_STARTUP", "1" },  /* patch 0560: name startup steps */
        { "WINE_PS5_VIEW", view },          /* patch 0430: the game's windows, or the desktop */
        /* RADV's shader cache. The driver's PS5 layer would put it under
         * /app0, which this title cannot write, and then run without one:
         * every launch compiled every pipeline again (2 s of compiles in
         * the first 100 s of GTA San Andreas, in 25-50 ms frames). The
         * driver keeps the first value, so this must be set before it
         * starts; a profile's [debug] env line still overrides it. */
        { "MESA_SHADER_CACHE_DIR", radv_cache },
        { NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL },
        /* profile-specific environment */
    };
    _Static_assert(sizeof(extra) / sizeof(extra[0]) ==
                   WINE64_FIXED_ENV_COUNT + WINE64_PROFILE_ENV_CAPACITY,
                   "profile environment capacity changed");
    _Static_assert(WINE64_FIXED_ENV_COUNT + WINE64_PROFILE_ENV_CAPACITY <= PW_WINE_START_MAX_ENV,
                   "more environment than pw_wine_start sets");
    /* wine, the executable, the profile's argument words, NULL */
    static const char *wine_argv[2 + PW_WINE_LAUNCH_WORDS + 1] = { "wine" };
    static char argument_words[PW_APP_ARGUMENTS_CAPACITY];
    static char effective_dll_overrides[PW_APP_DLL_OVERRIDES_CAPACITY + sizeof(";opengl32=n")];
    static char ntdll_dir[256], ntdll_path[288];
    static const PwWineStartOps ops = {
        sceKernelLoadStartModule, sceKernelGetModuleInfo, set_env, start_thread };
    static PwWineStartConfig config = {
        .ntdll_path = ntdll_path,
        .ntdll_dir = ntdll_dir,
        .prefix = prefix,
        .extra_env = extra, .extra_env_count = WINE64_FIXED_ENV_COUNT,
        .argc = 2, .argv = wine_argv, .stack_bytes = 16u << 20,
    };
    static PwWineStart start;
    static PwVideoOutPs5 video;
    static PwPadPs5 pad;
    static PwHidPs5 hid;
    static PwGameInput game_input;
    static PwGameInput other_input;     /* [launcher]: the preset not in use */
    static PwInputSwitch input_switch;
    /* [input] map = 1: the input map (src/pw_input_map.h) and this tick's
     * controller and events from it. */
    static PwInputMapState input_map;
    static PwPadPs5 map_pad;
    static PwWineInput map_events[PW_INPUT_MAP_EVENT_MAX];
    size_t map_count = 0;
    /* the map's releases that Wine's input queue refused, posted again first */
    static PwWineBacklog input_backlog;
    const char *input_label = "", *other_label = "";
    int has_other_input = 0, needs_xinput = 0, needs_playstation = 0;
    /* [input] player2: a second signed-in user's DualSense as more keys. */
    static PwPadPs5 pad2;
    static PwGameInput game_input2;
    int player2 = 0, pad2_status = PW_ERR_NOT_FOUND;
    uint64_t pad2_seen = 0;   /* the tick pad 2 last reported a controller */
    const PwGameProfile *game = NULL;
    int scaling = PW_PRESENT_SCALE_FIT;
    PwWinePointer pointer = { 0, 0 };
    PwWineKeyboardStick keyboard_stick_state = { 0 };
    int keyboard_stick_wait = 0;    /* after a controls swap: until the stick is back at rest */
    int (*post_input)(const PwWineInput *) = NULL;
    /* 1 while a dialog box is the game's foreground window (Wine's PS5 user driver says so) */
    int (*dialog_up)(void) = NULL;
    int dialog_seen = 0;
    void (*set_pad)(const PwWinePad *) = NULL;
    /* playstation mode: the touchpad and Share, beside the gamepad */
    void (*set_pad_extra)(const PwWinePadExtra *) = NULL;
    void (*set_pad_extra_at)(uint32_t, const PwWinePadExtra *) = NULL;
    int (*rumble)(uint32_t *, uint32_t *) = NULL;
    /* xinput mode without a player2 preset: the other signed-in users'
     * DualSenses are XInput controllers 1..3 (patch 0471), once the game
     * has asked xinput for one of them. players_fed[i] is set while slot
     * i feeds controller i+1. */
    static uint8_t players_fed[PW_PAD_PLAYERS];
    static uint32_t player_vibrations[PW_PAD_PLAYERS];
    void (*set_pad_at)(uint32_t, const PwWinePad *) = NULL;
    int (*rumble_at)(uint32_t, uint32_t *, uint32_t *) = NULL;
    uint32_t (*pads_wanted)(void) = NULL;
    /* Newer ntdll: the sink's rumble with the pulses between two reads. */
    int (*rumble_peak_at)(uint32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *) = NULL;
    int (*rumble_owned_at)(uint32_t, int, uint32_t *, uint32_t *, uint32_t *, uint32_t *) = NULL;
    static PwRumbleHold rumble_holds[PW_PAD_PLAYERS + 1];
    static int32_t rumble_users[PW_PAD_PLAYERS];   /* whose pad each player's hold is about */
    uint64_t players_from = 0;   /* the tick a game first asked for controllers 1..3 */
    int players_open = 0;
    /* [display] menu: L3+R3 opens the menu, DXVK's HUD draws it (patch 0973). */
    void (*set_menu)(const struct pw_title_menu *) = NULL;
    static PwGameMenu game_menu;
    /* An invite question from code in the game (patch 1010): L3+R3 accepts
     * it, before the menu sees the pad (src/pw_invite_prompt.h). */
    int (*invite_pending)(uint64_t, uint64_t *) = NULL;
    int (*invite_accept)(uint64_t, uint64_t) = NULL;
    static PwInvitePrompt invite_prompt;
    int invite_open = 0;
    static PwPadPs5 game_pad;   /* the pad as the game sees it while the menu has it */
    /* A two-finger touchpad click opens the console's own keyboard over
     * the game, and the menu's "Keyboard input" does too; the accepted
     * line is typed into the game (src/pw_osk.h). */
    static PwOsk osk;
    int osk_status = PW_ERR_STATE;
    uint64_t vibrations = 0;
    int pad_seen = -1;
    int pad_arrived = 0;   /* the title's controller has been connected */
    uint64_t shown_sequence = 0, shown = 0, posted = 0, refused = 0;
    VulkanFrames vulkan_frames = { 0 };
    HudMemory hud_memory = { 0 };
    Loading loading = { 0 };
    ps5log_config log_config;
    PwPadPs5Ops pad_ops;
    int status, video_status = PW_ERR_STATE, pad_status = PW_ERR_STATE, hid_status = PW_ERR_STATE;
    uint64_t close_requested = 0, combo_ticks = 0, started = now_ns();
    char title_error[192];
    int title_from_kernel = pw_title_id_resolve(kernel_title_id, PW_TITLE_ID, title_id);

    if (title_from_kernel < 0) return 1;
    snprintf(sandbox_app0, sizeof(sandbox_app0), "/mnt/sandbox/%s_000/app0", title_id);
#if PW_TITLE_PROBE
    return title_probe();
#endif
    ps5log_config_defaults(&log_config);
    if (atexit(close_title_publication) != 0) return 1;
    if (ps5log_load_config(ps5log_default_conf_paths, ps5log_default_conf_path_count,
                           &log_config, NULL) == 0)
        ps5log_init(&log_config, title_id, PW_APP_NAME, now_ns());
    PS5LOG_LOG("PW_WINE64 title id=%s source=%s compiled=%s", title_id,
               title_from_kernel ? "kernel" : "compiled", PW_TITLE_ID);
    status = load_title_descriptor(title_error, sizeof(title_error));
    if (status < 0) {
        PS5LOG_LOG("PW_WINE64 startup blocked reason=invalid-descriptor detail=%s", title_error);
        ps5log_close("invalid-descriptor");
        return 1;
    }
    per_game_mode = status == 1;
    load_runtime_root();
    /* The private umask is set after the data grant (see open_library): the
     * libkernel gateway it uses is not resolvable before it. */
    if (per_game_mode && per_game_argument(argc, argv, title_error, sizeof(title_error)) != 0) {
        PS5LOG_LOG("PW_WINE64 startup blocked reason=invalid-per-game-arguments detail=%s",
                   title_error);
        ps5log_close("invalid-per-game-arguments");
        return 1;
    }
    pw_hid_ps5_preload(hid_log);   /* before the /data grant changes the title's credentials */
    pw_osk_ps5_preload(osk_log);   /* the dialog's module is a system module too */
    {
        /* The grant shows the sandboxes and hides /app0: see pw_title_sandbox.h. */
        int library_status = open_library();
        unsigned sandboxes = pw_title_sandbox_find(title_id, sandbox_probe, NULL, sandbox_app0, sizeof(sandbox_app0));

        PS5LOG_LOG("PW_WINE64 sandbox app0=%s found=%u", sandbox_app0, sandboxes);
        status = library_status;
        if (status == 0) select_runtime_root();
    }
    if (status != 0) {
        PS5LOG_LOG("PW_WINE64 startup blocked reason=%s",
                   per_game_mode ? "per-game-bootstrap" : "data-helper-incomplete");
        ps5log_close(per_game_mode ? "per-game-bootstrap" : "data-helper-incomplete");
        return 1;
    }
    if (per_game_mode) {
        memset(&launch, 0, sizeof(launch));
        launch.mode = PW_WINE_LAUNCH_GAME;
        launch.app = &catalog[0];
        snprintf(launch.executable, sizeof(launch.executable), "%s", catalog[0].executable);
    } else {
        (void)pw_wine_launch_parse(argc, argv, catalog, catalog_count, &launch);
    }
    if (!diagnostics_opened)
        (void)pw_diagnostics_open(library_root, PW_BUILD_ID,
                                  launch.app ? launch.app->id : "launcher", launch.cycle);
    PS5LOG_LOG("PW_WINE64 args argc=%d mode=%s profile=%s cycle=%u refused=%u", argc,
               launch.mode == PW_WINE_LAUNCH_GAME ? "game" : "launcher",
               launch.app ? launch.app->id : "-", (unsigned)launch.cycle, launch.refused);
    if (launch.mode != PW_WINE_LAUNCH_GAME && single_program()) {
        /* A single-program title starts its profile as the launcher would. */
        for (uint32_t i = 0; i < catalog_count; i++)
            if (!strcmp(catalog[i].id, fixed_profile)) restart_title(&catalog[i], launch.cycle, "fixed-profile");
        PS5LOG_LOG("PW_WINE64 startup blocked reason=no-fixed-profile profile=%s", fixed_profile);
        ps5log_close("no-fixed-profile");
        return 1;
    }
    if (launch.mode != PW_WINE_LAUNCH_GAME) run_launcher();
    wine_argv[1] = launch.executable;
    /* The game's profile: its prefix, desktop, scaling and input. A bare
     * path= runs in the default prefix with nothing bound. */
    pw_game_input_init(&game_input);
    game = per_game_mode ? per_game_profile :
           (launch.app ? pw_wine_library_find(&library, launch.app->id) : NULL);
    if (game && strcmp(game->app.prefix, "default"))
        snprintf(prefix, sizeof(prefix), "%s/prefixes/%s", library_root, game->app.prefix);
    else
        snprintf(prefix, sizeof(prefix), "%s/prefix", library_root);
    snprintf(radv_cache, sizeof(radv_cache), "%s/cache/radv", library_root);
    if (per_game_mode && (!game || strcmp(game->app.prefix, "game") ||
                          !pw_title_path_is_directory(prefix))) {
        PS5LOG_LOG("PW_WINE64 per-game prefix refused profile=%s prefix=%s",
                   game ? game->app.id : "-", prefix);
        (void)pw_title_session_failed(&title_session, 0, 0);
        pw_title_session_close(&title_session);
        pw_diagnostics_close("per-game-prefix-refused");
        return 1;
    }
    if (per_game_mode) {
        steam_view_setup(prefix, game);
        snprintf(exec_chain_request, sizeof(exec_chain_request), "%s/.pw-exec-chain", prefix);
        if (exec_chain_depth) {
            if (exec_chain_take(prefix, launch.executable, sizeof(launch.executable)) != 0) {
                PS5LOG_LOG("PW_WINE64 chain=%u refused: no valid request", exec_chain_depth);
                (void)pw_title_session_failed(&title_session, 0, 0);
                pw_title_session_close(&title_session);
                pw_diagnostics_close("exec-chain-refused");
                return 1;
            }
            PS5LOG_LOG("PW_WINE64 chain=%u exe=%s args=%s cwd=%s", exec_chain_depth, launch.executable,
                       exec_chain_arguments[0] ? exec_chain_arguments : "-", exec_chain_cwd);
        } else if (unlink(exec_chain_request) == 0) {
            PS5LOG_LOG("PW_WINE64 chain stale request removed");
        }
        /* Only a game that starts through a launcher gets the chain: another
         * program's start fails as before, so one that starts helpers runs on.
         * With chain = off [launcher] is only the touchpad switch; past
         * chain_hops a start is refused as for any game. */
        const int through_launcher = game->has_launcher && !game->launcher_chain_off;
        exec_chain_enabled = pw_game_launcher_chains(game, exec_chain_depth);
        const int hops_used = through_launcher && game->launcher_chain_hops && !exec_chain_enabled;
        if (exec_chain_enabled) setenv("WINE_PS5_EXEC_CHAIN", exec_chain_request, 1);
        else if (hops_used) PS5LOG_LOG("PW_WINE64 chain hops used (%u): later starts are refused", game->launcher_chain_hops);
        /* Without it, the first program a game couldn't start is noted, so a
         * launcher can be told from a game that failed by itself. */
        {
            static char refused[sizeof(exec_chain_request) + sizeof("/.pw-exec-refused")];

            snprintf(refused, sizeof(refused), "%s/.pw-exec-refused", prefix);
            unlink(refused);
            if (!through_launcher || hops_used) setenv("WINE_PS5_EXEC_REFUSED", refused, 1);
        }
    }
    if (per_game_mode) {
        char executable_path[PW_TITLE_SESSION_PATH_SIZE];

        if (pw_wine_launch_host_dir(prefix, launch.executable, executable_path,
                                    sizeof(executable_path)) != 0 ||
            !pw_title_path_is_regular_file(executable_path)) {
            PS5LOG_LOG("PW_WINE64 per-game executable refused exe=%s", launch.executable);
            (void)pw_title_session_failed(&title_session, 0, 0);
            pw_title_session_close(&title_session);
            pw_diagnostics_close("per-game-executable-refused");
            return 1;
        }
        /* The profile describes the program the title was prepared for, and a
         * launcher can start one built differently: a 64-bit game from a 32-bit
         * launcher, an OpenGL game beside a Direct3D one. */
        if (exec_chain_depth) {
            static PwGameProfile chain_profile;
            PwAppArchitecture architecture;
            int opengl_only = 0;
            int facts = pw_wine_prefix_program_facts(executable_path, &architecture, &opengl_only);

            if (facts == PW_OK) {
                chain_profile = *game;
                chain_profile.app.architecture = architecture;
                if (opengl_only && chain_profile.app.graphics != PW_APP_GRAPHICS_ZINK) {
                    char overrides[sizeof(effective_dll_overrides)];

                    chain_profile.app.graphics = PW_APP_GRAPHICS_ZINK;
                    chain_profile.display.menu = 0; /* DXVK's HUD draws it; Zink has none */
                    /* The profile's own opengl32 rule may not allow Zink's. */
                    if (pw_app_profile_effective_dll_overrides(&chain_profile.app, overrides, sizeof(overrides)) != PW_OK) {
                        PS5LOG_LOG("PW_WINE64 chain keeps the profile's graphics: its opengl32 override excludes Zink");
                        chain_profile.app.graphics = game->app.graphics;
                        chain_profile.display.menu = game->display.menu;
                    }
                }
                game = &chain_profile;
            }
            PS5LOG_LOG("PW_WINE64 chain program facts=%s architecture=%s opengl_only=%d", pw_result_name(facts),
                       facts != PW_OK ? "-" : architecture == PW_APP_ARCH_PE32 ? "pe32" : "pe64", opengl_only);
        }
        /* Checked as admitted; Wine gets the Steam form (wine_argv[1] is this buffer). */
        if (steam_view_ready &&
            steam_view_map(steam_z_root, steam_view_root, launch.executable, sizeof(launch.executable)) != 0) {
            PS5LOG_LOG("PW_WINE64 steam view keeps exe=%s: too long", launch.executable);
            steam_view_ready = 0;
        }
    }
    /* Mesa's per-application options (a game's swapchain image count, a
     * driver workaround) name the program it runs in. Mesa asks the system
     * for that name, which is empty in a title, so the program Wine runs
     * (after a launcher's chain) is named here. A profile's [debug] env or
     * [environment] line comes later and still overrides it. */
    if (pw_wine_launch_process_name(launch.executable, process_name, sizeof(process_name)) == 0) {
        extra[config.extra_env_count++] = (PwWineStartEnv){ "MESA_PROCESS_NAME", process_name };
        PS5LOG_LOG("PW_WINE64 process name=%s", process_name);
    }
    /* [display] refresh and frame_rate: the video output's rate and cap, set
     * for every game, so one without a refresh line, or a bare path=
     * without a profile, asks for 60 (src/pw_game_profile.h). */
    {
        static const PwGameDisplay display_default = { .refresh = 60 };
        const PwGameDisplay *display = game ? &game->display : &display_default;
        PwGameEnv display_env[PW_GAME_DISPLAY_ENV_MAX];
        size_t display_count = pw_game_display_env(display, display_env);

        for (size_t i = 0; i < display_count; i++)
            extra[config.extra_env_count++] = (PwWineStartEnv){ display_env[i].name, display_env[i].value };
        PS5LOG_LOG("PW_WINE64 display refresh=%u frame_rate=%u", (unsigned)display->refresh,
                   (unsigned)display->frame_rate);
    }
    if (game) {
        int input_status;
        if (per_game_mode) {
            if (title_publication.has_preset) game_input = title_publication.preset;
            pw_game_input_overlay(&game_input, &game->input);
            pw_game_input_default_mode(&game_input);
            input_status = PW_OK;
            needs_xinput = is_pad_mode(game_input.mode);
            needs_playstation = game_input.mode == PW_GAME_INPUT_PLAYSTATION;
            /* Starting through a launcher: its preset until it starts the game
             * (after = N: the program the chain runs after N is the launcher).
             * Either may be swapped in later, so a controller either one needs
             * is set up from the start, and stays idle under the other. With
             * chain = off there is no launcher: the game starts on its own
             * preset, and holding the touchpad swaps to the [launcher] lines. */
            if (game->has_launcher) {
                other_input = game->launcher_input;
                pw_game_input_default_mode(&other_input);
                needs_xinput |= is_pad_mode(other_input.mode);
                needs_playstation |= other_input.mode == PW_GAME_INPUT_PLAYSTATION;
                has_other_input = 1;
                input_label = game->game_label;
                other_label = game->launcher_label;
                pw_input_switch_init(&input_switch, PW_PAD_PS5_TOUCHPAD);
                if (pw_game_launcher_input_at(game, exec_chain_depth)) {
                    PwGameInput swap = game_input;
                    game_input = other_input;
                    other_input = swap;
                    input_label = game->launcher_label;
                    other_label = game->game_label;
                }
                PS5LOG_LOG("PW_WINE64 launcher mode chain=%u%s after=%u preset=%s controller=%d", exec_chain_depth,
                           game->launcher_chain_off ? " (off)" : "", game->launcher_after,
                           input_label[0] ? input_label : "-", needs_xinput);
            }
        } else {
            input_status = pw_wine_library_input(game, library_root, &game_input);
            needs_xinput = is_pad_mode(game_input.mode);
            needs_playstation = game_input.mode == PW_GAME_INPUT_PLAYSTATION;
        }
        int input2_status = pw_wine_library_player2_input(game, library_root, &game_input2);
        player2 = input2_status == PW_OK;
        if (input2_status != PW_ERR_NOT_FOUND)
            PS5LOG_LOG("PW_WINE64 player2 preset=%s input=%s", game->input.player2,
                       pw_result_name(input2_status));
        scaling = (int)game->display.scaling;
        if (game->display.view == PW_GAME_VIEW_DESKTOP) snprintf(view, sizeof(view), "desktop");
        if (game->display.width) {
            snprintf(desktop, sizeof(desktop), "%ux%u", (unsigned)game->display.width,
                     (unsigned)game->display.height);
            extra[config.extra_env_count++] = (PwWineStartEnv){ "WINE_PS5_DESKTOP", desktop };
        }
        /* OpenGL selects the native Zink provider; preserve other per-game
         * overrides such as DXVK when composing it. */
        int overrides_status = pw_app_profile_effective_dll_overrides(
            &game->app, effective_dll_overrides, sizeof(effective_dll_overrides));
        if (overrides_status == PW_OK && effective_dll_overrides[0])
            extra[config.extra_env_count++] = (PwWineStartEnv){ "WINEDLLOVERRIDES", effective_dll_overrides };
        else if (overrides_status != PW_OK) {
            PS5LOG_LOG("PW_WINE64 DLL overrides refused: %s", game->app.id);
            return 1;
        }
        {
            PwGameEnv graphics_env[PW_GAME_GRAPHICS_ENV_MAX];
            size_t graphics_count = pw_game_graphics_env(game, graphics_env);
            for (size_t i = 0; i < graphics_count; i++)
                extra[config.extra_env_count++] = (PwWineStartEnv){ graphics_env[i].name, graphics_env[i].value };
        }
        if (game->app.graphics == PW_APP_GRAPHICS_ZINK) {
            int provider_status = PW_ERR_NOT_FOUND;
            unsigned copied = 0;
            for (size_t i = 0; i < runtime_root_count; i++) {
                char provider[512];
                int length = snprintf(provider, sizeof(provider), "%s/win/mesa-zink/%s", runtime_roots[i],
                    game->app.architecture == PW_APP_ARCH_PE32 ? "i386-windows" : "x86_64-windows");
                if (length < 0 || (size_t)length >= sizeof(provider)) { provider_status = PW_ERR_LIMIT; break; }
                provider_status = pw_wine_prefix_zink_install(prefix, provider, game->app.architecture, &copied);
                if (provider_status != PW_ERR_NOT_FOUND) break;
            }
            PS5LOG_LOG("PW_WINE64 zink provider=%s copied=%u architecture=%s", pw_result_name(provider_status),
                       copied, game->app.architecture == PW_APP_ARCH_PE32 ? "pe32" : "pe64");
            if (provider_status != PW_OK) return 1;
        }
        {
            int openal_status = PW_ERR_NOT_FOUND;
            unsigned openal_copied = 0;

            for (size_t i = 0; i < runtime_root_count && openal_status == PW_ERR_NOT_FOUND; i++) {
                char provider[512];

                if (snprintf(provider, sizeof(provider), "%s/win/openal-soft", runtime_roots[i]) < (int)sizeof(provider))
                    openal_status = pw_wine_prefix_openal_install(prefix, provider, &openal_copied);
            }
            PS5LOG_LOG("PW_WINE64 openal provider=%s copied=%u", pw_result_name(openal_status), openal_copied);
        }
        /* xinput mode: SDL2 games (Half-Life) look for controllers through
         * raw input first, which Wine on the PS5 has none of, and then skip
         * XInput; this hint makes them read controller 0 through XInput.
         * In playstation mode it keeps them on HIDAPI, which finds the
         * DualShock 4. */
        if (needs_xinput)
            extra[config.extra_env_count++] = (PwWineStartEnv){ "SDL_JOYSTICK_RAWINPUT", "0" };
        /* playstation mode: winebus makes the controller a DualShock 4
         * (patch 0990) and xinput reports none (patch 0991), as on Windows
         * with a DualShock 4 and no Xbox controller. */
        if (needs_playstation)
            extra[config.extra_env_count++] = (PwWineStartEnv){ "WINE_PS5_PAD", "dualshock4" };
        const char *hosted = pw_game_ntoskrnl_hosted(game, needs_xinput);

        /* PW_NSIPROXY_DISABLE = 1 ([environment]): no nsiproxy, for a game
         * that breaks with it; the pad modes still host the HID drivers. The
         * variable also reaches Wine with the others, where nothing reads it. */
        if (pw_game_nsiproxy_disabled(game))
            PS5LOG_LOG("PW_WINE64 nsiproxy hosted=0 (PW_NSIPROXY_DISABLE)");
        /* xinput and playstation modes: the game also hosts the
         * controller's HID drivers (patches 0951-0953), so DirectInput,
         * winmm and Windows.Gaming.Input find the DualSense, as an Xbox 360
         * controller or a DualShock 4. */
        if (needs_xinput) {
            static const char *const drivers[] = { "hidclass.sys", "hidparse.sys", "winebus.sys", "winehid.sys",
                                                   "winexinput.sys" };
            int installed = 0;

            extra[config.extra_env_count++] = (PwWineStartEnv){ "WINE_NTOSKRNL_HOSTED", hosted };
            /* A 32-bit game loads them from syswow64\drivers, which older
             * bottles lack. */
            for (size_t d = 0; game->app.architecture == PW_APP_ARCH_PE32 && d < sizeof(drivers) / sizeof(drivers[0]);
                 d++) {
                int result = -1;
                for (size_t i = 0; result < 0 && i < runtime_root_count; i++) {
                    char source[256];
                    snprintf(source, sizeof(source), "%s/win/wine/lib/wine/i386-windows/%s", runtime_roots[i],
                             drivers[d]);
                    result = pw_wine_prefix_driver_install(prefix, source, drivers[d]);
                }
                installed = installed < 0 || result < 0 ? -1 : installed + result;
            }
            PS5LOG_LOG("PW_WINE64 hid hosted=1 drivers_copied=%d", installed);
        } else if (hosted) {
            /* The other modes: a 64-bit game hosts nsiproxy only (patch
             * 1003), whose \\.\Nsi device iphlpapi reads the network
             * interfaces from; with the value 1 above it follows the HID
             * drivers. nsiproxy's Unix side has no WoW64 thunks, so a 32-bit
             * game hosts nothing and gets no variable: the hosted flag and
             * setupapi's own service keys (patch 0954) stay off for it. So
             * does a game with PW_NSIPROXY_DISABLE, as before patch 1003. */
            extra[config.extra_env_count++] = (PwWineStartEnv){ "WINE_NTOSKRNL_HOSTED", hosted };
        }
        /* [runtime]: opt-in runtime settings for this game. */
        {
            PwGameEnv runtime_env[PW_GAME_RUNTIME_ENV_MAX];
            size_t runtime_count = pw_game_runtime_env(&game->runtime, runtime_env);

            for (size_t i = 0; i < runtime_count; i++)
                extra[config.extra_env_count++] = (PwWineStartEnv){ runtime_env[i].name, runtime_env[i].value };
            PS5LOG_LOG("PW_WINE64 runtime thread_scheduling=%d shared_input=%d system_locale=%s user_locale=%s",
                       game->runtime.thread_scheduling, game->runtime.shared_input,
                       game->runtime.system_locale ? game->runtime.system_locale : "-",
                       game->runtime.user_locale ? game->runtime.user_locale : "-");
        }
        /* [runtime] version: a version 1 profile keeps the defaults it was
         * written for (src/pw_game_profile.h). */
        {
            PwGameEnv version_env[PW_GAME_VERSION_ENV_MAX];
            size_t version_count = pw_game_version_env(game, version_env);

            for (size_t i = 0; i < version_count; i++)
                extra[config.extra_env_count++] = (PwWineStartEnv){ version_env[i].name, version_env[i].value };
            PS5LOG_LOG("PW_WINE64 profile version=%d wave64=%d", pw_game_profile_version(game),
                       version_count != 0);
        }
        /* [runtime] fast_clock: patch 0900 answers QueryPerformanceCounter
         * from the TSC only when told its frequency; measure it now, and
         * leave the game on Wine's normal counter if the two measurements
         * disagree or look wrong (src/pw_tsc_calibrate.h). */
        if (game->runtime.fast_clock) {
            static char tsc_hz_text[24];
            uint64_t hz = 0;
            PwTscStatus clock_status = pw_tsc_measure(calibration_clock, calibration_tsc, NULL, &hz);

            if (clock_status == PW_TSC_OK) {
                snprintf(tsc_hz_text, sizeof(tsc_hz_text), "%llu", (unsigned long long)hz);
                extra[config.extra_env_count++] = (PwWineStartEnv){ "PW_QPC_TSC_VALIDATED", "1" };
                extra[config.extra_env_count++] = (PwWineStartEnv){ "PW_QPC_TSC_HZ", tsc_hz_text };
            }
            PS5LOG_LOG("PW_WINE64 fast_clock=%s tsc_hz=%llu calibration=%s",
                       clock_status == PW_TSC_OK ? "on" : "off", (unsigned long long)hz,
                       pw_tsc_status_name(clock_status));
        }
        /* [runtime] cpu: a 32-bit game runs on the native WoW64 CPU unless it
         * asks for the translator. The native CPU always brings the Vulkan
         * batching (src/pw_game_profile.h). */
        {
            PwGameEnv cpu_env[PW_GAME_CPU_ENV_MAX];
            size_t cpu_count = pw_game_cpu_env(game, cpu_env);
            int installed = -2;

            for (size_t i = 0; i < cpu_count; i++)
                extra[config.extra_env_count++] = (PwWineStartEnv){ cpu_env[i].name, cpu_env[i].value };
            /* WoW64 loads its CPU from the prefix's system32; when this copy
             * fails, patch 0611 falls back to the prefix's own CPU. */
            for (size_t i = 0; cpu_count && installed < 0 &&
                               i < runtime_root_count; i++) {
                char source[256];
                snprintf(source, sizeof(source), "%s" PW_WINE64_PE_RUNTIME "/wow64native.dll",
                         runtime_roots[i]);
                installed = pw_wine_prefix_cpu_install(prefix, source, "wow64native.dll");
            }
            PS5LOG_LOG("PW_WINE64 cpu=%s prefix_cpu=%d", cpu_count ? "native" : "translator", installed);
        }
        /* [debug] winedebug: this game's channels in place of the title's. */
        if (game->winedebug[0]) {
            extra[0].value = game->winedebug;
            PS5LOG_LOG("PW_WINE64 winedebug=%s", game->winedebug);
        }
        /* [debug] env: diagnostics variables; the parser refuses any the
         * title sets itself, so these only add (src/pw_game_profile.h). */
        {
            PwGameEnv debug_env[PW_GAME_DEBUG_ENV_MAX];
            size_t debug_count = pw_game_debug_env(game, debug_env);
            char names[PW_GAME_DEBUG_ENV_MAX * PW_GAME_DEBUG_ENV_NAME] = "";

            for (size_t i = 0; i < debug_count; i++) {
                extra[config.extra_env_count++] = (PwWineStartEnv){ debug_env[i].name, debug_env[i].value };
                if (i) strcat(names, ",");
                strcat(names, debug_env[i].name);
            }
            if (debug_count) PS5LOG_LOG("PW_WINE64 debug_env=%s", names);
        }
        /* [environment]: the profile's own variables, after everything the
         * title sets, so they win; the parser refuses the ones the title must
         * decide (src/pw_game_profile.h). Each is logged with its value, so a
         * session log shows what the game ran with. */
        {
            PwGameEnv environment[PW_GAME_ENVIRONMENT_MAX];
            size_t environment_count = pw_game_environment_env(game, environment);

            for (size_t i = 0; i < environment_count; i++) {
                extra[config.extra_env_count++] = (PwWineStartEnv){ environment[i].name, environment[i].value };
                PS5LOG_LOG("PW_WINE64 environment %s=%s", environment[i].name, environment[i].value);
            }
        }
        /* opengl_thread set the PS5 OpenGL SDK's glthread; Zink, which
         * replaced it, has none, so it is ignored. */
        if (game->display.opengl_thread)
            PS5LOG_LOG("PW_WINE64 ignored display opengl_thread=%d (no longer supported)",
                       game->display.opengl_thread);
        PS5LOG_LOG("PW_WINE64 profile id=%s prefix=%s desktop=%s scaling=%d view=%s show_fps=%d framegen=%u "
                   "hud=%d input=%s preset=%s mode=%s mouse=%d rumble=%u dll_overrides=%s", game->app.id, prefix,
                   desktop[0] ? desktop : "default",
                   scaling, view, game->display.show_fps, game->display.framegen, (int)game->display.hud,
                   pw_result_name(input_status),
                   game->input.preset[0] ? game->input.preset : "-",
                   game_input.mode == PW_GAME_INPUT_XINPUT ? "xinput" :
                   game_input.mode == PW_GAME_INPUT_PLAYSTATION ? "playstation" : "keyboard", (int)game_input.mouse,
                   (unsigned)game_input.rumble, effective_dll_overrides[0] ? effective_dll_overrides : "-");
        if (game_input.map.on || other_input.map.on)
            PS5LOG_LOG("PW_WINE64 input map=%d other=%d", game_input.map.on, other_input.map.on);
        /* What Wine gives the game as NumberOfProcessors. */
        PS5LOG_LOG("PW_WINE64 cpus online=%ld", sysconf(_SC_NPROCESSORS_ONLN));
        {
            /* The temp folders the prefix names, which a prefix made on the
             * PC may lack on the console (src/pw_prefix_temp.h). */
            static PwPrefixTemp temp;
            int folders = pw_wine_prefix_temp_create(prefix, &temp);
            PS5LOG_LOG("PW_WINE64 prefix temp folders=%d last=%s", folders,
                       temp.count ? temp.folders[temp.count - 1] : "-");
        }
        if (PW_WINE64_WAIT_WATCHDOG) setenv("WINE_PS5_WAIT_WATCHDOG", "1", 1);
        /* [application] arguments follow the executable in Wine's argv. */
        /* A chained program's arguments are a Windows command line. */
        const char *arguments = exec_chain_depth ? exec_chain_arguments : game->app.arguments;
        int words = (exec_chain_depth ? pw_wine_launch_split_windows : pw_wine_launch_split)(
            arguments, argument_words, sizeof(argument_words), wine_argv + 2, PW_WINE_LAUNCH_WORDS);
        if (words > 0) config.argc = 2 + words;
        if (words < 0) PS5LOG_LOG("PW_WINE64 arguments refused: %s", arguments);
        else if (words) PS5LOG_LOG("PW_WINE64 arguments words=%d line=%s", words, arguments);
    }

    for (size_t i = 0; i < runtime_root_count; i++) {
        struct stat st;
        snprintf(ntdll_dir, sizeof(ntdll_dir), "%s" PW_WINE64_RUNTIME, runtime_roots[i]);
        snprintf(ntdll_path, sizeof(ntdll_path), "%s/ntdll.prx", ntdll_dir);
        if (stat(ntdll_path, &st) == 0) break;
        PS5LOG_LOG("PW_WINE64 runtime not at %s", ntdll_dir);
    }
    PS5LOG_LOG("PW_WINE64 ntdll=%s prefix=%s exe=%s", config.ntdll_path, config.prefix,
               launch.executable);
    {
        static PwFdForward forward_stderr = { -1, "WINESERVER" }, forward_stdout = { -1, "STDOUT" };
        status = capture_fd(2, &forward_stderr);
        if (status != 0) PS5LOG_LOG("PW_WINE64 fd2_capture=failed status=%d", status);
        status = capture_fd(1, &forward_stdout);
        if (status != 0) PS5LOG_LOG("PW_WINE64 fd1_capture=failed status=%d", status);
    }

    status = pw_wine_start_load(&start, &config, &ops);
    PS5LOG_LOG("PW_WINE64 load status=%d stage=%d module=0x%x segments=%u module_start=%d "
               "adopted=%d stats=%d", status, start.stage, (unsigned)start.module,
               start.segment_count, start.module_start_result, start.adopted != NULL,
               start.virtual_stats != NULL);
    install_early_fault_report(&start);
    if (status == PW_OK)
        wine_dlsym_fn = (void *(*)(void *, const char *))(uintptr_t)pw_prx_lookup(start.descriptor, "dlsym");
    atexit(on_exit_report);
    if (status == PW_OK) {
        void (*set_sink)(void (*)(const char *, size_t)) = (void (*)(void (*)(const char *, size_t)))
            (uintptr_t)pw_prx_lookup(start.descriptor, "__wine_ps5_set_output_sink");
        PS5LOG_LOG("PW_WINE64 output_sink=%d", set_sink != NULL);
        if (set_sink) set_sink(wine_output_sink);
        void (*set_present)(PwWinePresentSink, void *) = (void (*)(PwWinePresentSink, void *))
            (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_present_sink");
        post_input = (int (*)(const PwWineInput *))
            (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_post_input");
        dialog_up = (int (*)(void))(uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_dialog");
        /* xinput mode: the DualSense is also the game's XInput controller
         * 0, read by Wine's xinput (patch 0470); bindings still apply. In
         * playstation mode winebus reads the same state and the extras
         * (patch 0990), and its rumble comes back the same way. */
        if (needs_xinput) {
            set_pad = (void (*)(const PwWinePad *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_pad");
            rumble = (int (*)(uint32_t *, uint32_t *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_rumble");
            rumble_peak_at = (int (*)(uint32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_rumble_peak_at");
            /* A USB Xbox 360 controller winebus attached to an index
             * (patch 1076) takes that index's rumble, at this strength. */
            rumble_owned_at = (int (*)(uint32_t, int, uint32_t *, uint32_t *, uint32_t *, uint32_t *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_rumble_peak_owned_at");
            void (*set_rumble_scale)(uint32_t) = (void (*)(uint32_t))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_rumble_scale");
            if (set_rumble_scale) set_rumble_scale(game_input.rumble);
            /* A player2 preset gives the second user keys instead (#427),
             * so its pad never drives a controller as well. */
            if (!player2) {
                set_pad_at = (void (*)(uint32_t, const PwWinePad *))
                    (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_pad_at");
                rumble_at = (int (*)(uint32_t, uint32_t *, uint32_t *))
                    (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_rumble_at");
                pads_wanted = (uint32_t (*)(void))
                    (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_pads_wanted");
                /* Without the controllers the game asked for, no players. */
                if (!pads_wanted) set_pad_at = NULL;
            }
        }
        if (needs_playstation) {
            set_pad_extra = (void (*)(const PwWinePadExtra *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_pad_extra");
            set_pad_extra_at = (void (*)(uint32_t, const PwWinePadExtra *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_pad_extra_at");
            PS5LOG_LOG("PW_WINE64 pad identity=dualshock4 extra=%d", set_pad_extra != NULL);
        }
        if (game && game->display.menu) {
            set_menu = (void (*)(const struct pw_title_menu *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_menu");
            PS5LOG_LOG("PW_WINE64 menu=%s", set_menu ? "l3+r3" : "unavailable");
        }
        video_status = pw_videoout_ps5_open(&video);
        pad_status = pw_pad_ps5_platform_ops(&pad_ops);
        if (pad_status == PW_OK)
            pad_status = pw_pad_ps5_open(&pad, &pad_ops, pad_open_map,
                                         sizeof(pad_open_map) / sizeof(pad_open_map[0]));
        pw_pad_players_init(&players);
        /* A user already signed in is opened before Wine starts, so that a
         * game that looks for controllers once at start finds them through
         * HID (patch 0966) as well as XInput. Alone on the console this is
         * one sign-in list call, here off the frame thread. The list is not
         * asked again until the game asks for controllers (players_from): a
         * single-player game costs nothing on the frame thread. */
        if (set_pad_at && pad_status == PW_OK) {
            players_open = pw_pad_players_scan(&players, &pad);
            PS5LOG_LOG("PW_WINE64 players at_start=%d login_users_us=%u", players_open,
                       (unsigned)(players.login_ns / 1000u));
            for (uint32_t wait = 0; players_open && wait < PW_WINE64_PLAYERS_SETTLE_TRIES; wait++) {
                int waiting = 0;

                for (uint32_t i = 0; i < PW_PAD_PLAYERS; i++) {
                    PwPadPs5 *player = &players.slot[i];
                    PwWinePad state;

                    if (!player->opened || pw_pad_ps5_read(player) != PW_OK) continue;
                    PwWinePadExtra extra_state;

                    if (set_pad_extra_at ? pw_wine_game_pad_playstation(player, &state, &extra_state) :
                        pw_wine_game_pad(player, &state)) {
                        if (set_pad_extra_at) set_pad_extra_at(i + 1, &extra_state);
                        set_pad_at(i + 1, &state);
                        players_fed[i] = 1;
                    } else {
                        waiting = 1;
                    }
                }
                if (!waiting) break;
                usleep(PW_WINE64_PLAYERS_SETTLE_US);
            }
            /* Controller 0's HID gamepad and these: a game that looks once at
             * start waits for them all (patch 0966). */
            uint32_t hid_pads = 1;
            for (uint32_t i = 0; i < PW_PAD_PLAYERS; i++) hid_pads += players_fed[i] != 0;
            if (hid_pads > 1) {
                char count[2] = { (char)('0' + hid_pads), 0 };
                setenv("WINE_PS5_HID_PADS", count, 1);
            }
        }
        if (player2 && pad_status == PW_OK)
            pad2_status = pw_pad_ps5_open_other(&pad2, &pad, -1, pad_open_map,
                                                sizeof(pad_open_map) / sizeof(pad_open_map[0]));
        /* A USB keyboard and mouse, the foreground user's, as the pad's. */
        if (post_input) {
            int32_t user = pad_status == PW_OK ? pad.user_id : -1;
            if (user < 0 && pw_pad_ps5_platform_ops(&pad_ops) == PW_OK) {
                (void)pad_ops.user_initialize(NULL);
                (void)pad_ops.foreground_user(&user);
            }
            hid_status = pw_hid_ps5_open(&hid, pw_hid_ps5_system_ops(hid_log), user);
            /* The same user's on-screen keyboard: the system shows its
             * dialog over the game and the title types what comes back. */
            osk_status = pw_osk_ps5_open(&osk_ps5, pw_osk_ps5_system_ops(osk_log), user);
            game_menu.keyboard = osk_status == PW_OK;
        }
        {
            uint8_t *storage = mmap(NULL, 2u * PW_WINE64_MAX_FRAME, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANON, -1, 0);
            if (storage != MAP_FAILED &&
                pw_wine_frame_box_init(&frames, storage, PW_WINE64_MAX_FRAME) == 0) {
                frame_shown = storage + PW_WINE64_MAX_FRAME;
                if (set_present) set_present(wine_present, NULL);
            }
        }
        {
            void (*set_release)(PwWineDisplayRelease, void *) = (void (*)(PwWineDisplayRelease, void *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_display_release");
            if (set_release) set_release(wine_release_display, NULL);
        }
        {
            void (*set_notify)(PwWineNotify, void *) = (void (*)(PwWineNotify, void *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_notify");
            void (*set_invite)(uint32_t) = (void (*)(uint32_t))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_invite");

            if (set_notify) set_notify(wine_notify, NULL);
            /* A question is taken only with a notification to ask it and a
             * pad to answer it; without, the game's code answers it itself. */
            if (set_notify && set_invite && pad_status == PW_OK && post_input) {
                invite_pending = (int (*)(uint64_t, uint64_t *))
                    (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_invite_pending");
                invite_accept = (int (*)(uint64_t, uint64_t))
                    (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_invite_accept");
                if (invite_pending && invite_accept) set_invite(1);
                else invite_pending = NULL;
            }
            PS5LOG_LOG("PW_WINE64 notify=%d invite=%s", set_notify != NULL,
                       invite_pending ? "l3+r3" : "unavailable");
        }
        PS5LOG_LOG("PW_WINE64 display present_sink=%d frames=%d post_input=%d xinput=%d video=%s "
                   "pad=%s hid=%s osk=%s", set_present != NULL, frame_shown != NULL, post_input != NULL,
                   set_pad != NULL,
                   pw_result_name(video_status),
                   pw_result_name(pad_status), pw_result_name(hid_status),
                   pw_result_name(osk_status));
        if (player2)
            PS5LOG_LOG("PW_WINE64 pad2 status=%s user=%d", pw_result_name(pad2_status),
                       (int)pad2.user_id);
        {
            void (*set_audio)(PwWineAudioSink, void *) = (void (*)(PwWineAudioSink, void *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_audio_sink");
            int audio_status = set_audio ? pw_audio_ps5_platform_ops(&audio_ops) : PW_ERR_NOT_FOUND;
            /* The audio library sets up its connection with the system's
             * audio service under the process umask; with the private 077 the
             * port does not open (status state, measured after eba69f8). Open
             * it under the console's own umask 0, then restore the private one. */
            const int audio_mask = per_game_mode ? pw_title_ps5_umask(0) : -1;
            const int policy = pw_audio_route_policy(debug_env_value(game, "PW_AUDIO_ROUTE"));
            const int user = pad_status == PW_OK && pad.user_id >= 0 ? (int)pad.user_id : -1;
            const int main_user = policy == PW_AUDIO_ROUTE_MAIN_USER && user >= 0 ? user : PW_AUDIO_PS5_USER_SYSTEM;
            int main_result = 0, personal_result = 0;
            if (audio_status == PW_OK)
                audio_status = pw_audio_ps5_open_port_as(&audio_ops, main_user, PW_AUDIO_PS5_PORT_MAIN,
                                                         &audio_port, &main_result);
            /* the foreground user's main port refused: the system user's, as before */
            if (audio_status == PW_ERR_STATE && main_user != PW_AUDIO_PS5_USER_SYSTEM) {
                PS5LOG_LOG("PW_WINE64 audio main user=%d result=%#x", main_user, (unsigned)main_result);
                audio_status = pw_audio_ps5_open_port(&audio_ops, &audio_port);
            }
            if (audio_status == PW_OK && policy == PW_AUDIO_ROUTE_HEADSET && user >= 0 &&
                pw_audio_ps5_open_port_as(&audio_ops, user, PW_AUDIO_PS5_PORT_PERSONAL, &audio_personal,
                                          &personal_result) != PW_OK)
                audio_personal = -1;
            if (audio_mask >= 0) (void)pw_title_ps5_umask((unsigned)audio_mask);
            pw_audio_route_init(&audio_route, policy);
            if (game) audio_volume = game->audio.volume;
            if (audio_status == PW_OK) set_audio(wine_audio, NULL);
            PS5LOG_LOG("PW_WINE64 audio sink=%d port=%d status=%s route=%s user=%d personal=%d result=%#x volume=%u",
                       set_audio != NULL, audio_port, pw_result_name(audio_status),
                       policy == PW_AUDIO_ROUTE_HEADSET ? "headset" :
                       policy == PW_AUDIO_ROUTE_MAIN_USER ? "main-user" : "main", user, audio_personal,
                       (unsigned)personal_result, (unsigned)audio_volume);
        }
        /* The microphone, for Wine's capture endpoint: player 1's, the
         * foreground user the pad opened. Nothing of libSceAudioIn is
         * called here; the driver opens it when a game captures. Without
         * a user or ntdll's input calls, or with [audio] microphone = off,
         * no capture device is listed and libSceAudioIn is never called. */
        {
            static const PwWineAudioInput microphone = { microphone_open, microphone_read, microphone_close };
            static PwAudioInPs5Ops microphone_ops;
            void (*set_input)(const PwWineAudioInput *, void *) = (void (*)(const PwWineAudioInput *, void *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_wine_set_audio_input");
            const int user = pad_status == PW_OK && pad.user_id >= 0 ? (int)pad.user_id : -1;
            const int reopen = pw_audio_in_ps5_reopen_policy(debug_env_value(game, "PW_AUDIO_MIC_REOPEN"));
            const int off = game && !game->audio.microphone;
            /* calls= says how libSceAudioIn was reached (direct, dlsym, or
             * what each lookup answered); "-" when it was not tried. */
            char calls[160] = "-";
            int microphone_status = off ? PW_ERR_UNSUPPORTED : !set_input ? PW_ERR_NOT_FOUND :
                                    user < 0 ? PW_ERR_STATE :
                                    pw_audio_in_ps5_platform_ops(&microphone_ops, calls, sizeof(calls));
            microphone_ops.log = microphone_log;
            if (microphone_status == PW_OK)
                microphone_status = pw_audio_in_ps5_init(&audio_in, &microphone_ops, user, reopen);
            /* The system's audio-in client sets up its link to the audio
             * service on the first open. Made later, from Wine's capture
             * thread, every read of that handle timed out after 3 s
             * (0x8002003c); opened once here first, under the console's
             * umask 0 as the output port, every later open reads sound. So
             * the microphone is opened and closed once now, before the game
             * starts, and nothing is read: no other thread runs yet, so the
             * umask widens no other file. */
            if (microphone_status == PW_OK) {
                const int mask = per_game_mode ? pw_title_ps5_umask(0) : -1;
                int handle = -1, closed = 0;

                for (size_t i = 0; i < PW_AUDIO_IN_PS5_ATTEMPTS && handle < 0; i++)
                    handle = microphone_ops.open(user, pw_audio_in_ps5_attempts[i].type, 0, PW_AUDIO_IN_PS5_GRAIN,
                                                 pw_audio_in_ps5_attempts[i].rate, PW_AUDIO_IN_PS5_FORMAT_S16_MONO);
                if (handle >= 0) closed = microphone_ops.close(handle);
                if (mask >= 0) (void)pw_title_ps5_umask((unsigned)mask);
                PS5LOG_LOG("PW_WINE64 microphone prime open=%#x close=%#x umask0=%d", (unsigned)handle,
                           (unsigned)closed, mask >= 0);
            }
            if (microphone_status == PW_OK) {
                const char *probe = debug_env_value(game, "PW_AUDIO_MIC_PROBE");
                if (probe && !strcmp(probe, "1")) {
                    microphone_probe(&microphone_ops, user, per_game_mode);
                    microphone_probe(&microphone_ops, user, 0);
                }
                set_input(&microphone, NULL);
            }
            PS5LOG_LOG("PW_WINE64 microphone=%s user=%d reopen=%s sink=%s calls=%s",
                       off ? "off" : pw_result_name(microphone_status), user,
                       reopen == PW_AUDIO_IN_PS5_REOPEN_PLUG ? "plug" :
                       reopen == PW_AUDIO_IN_PS5_REOPEN_NONE ? "none" : "silent",
                       set_input ? "ok" : "missing", calls);
        }
        /* The game starts in its profile's working directory. A title
         * cannot chdir, so ntdll keeps a logical one (wine/ps5/pw_wine_cwd.h),
         * which Wine reads as the process's current directory. */
        const char *working_directory = exec_chain_depth ? exec_chain_cwd :
                                        game ? game->app.working_directory : "";
        /* In the Steam form the folder is the link's logical path, which Wine
         * names C:\...\steamapps\common\<install_dir> as the program does. */
        static char steam_working[PW_APP_PATH_CAPACITY];
        if (steam_view_ready) {
            snprintf(steam_working, sizeof(steam_working), "%s", working_directory);
            if (steam_view_map(steam_z_root, steam_view_root, steam_working, sizeof(steam_working)) == 0)
                working_directory = steam_working;
        }
        if (working_directory[0]) {
            int (*set_cwd)(const char *) = (int (*)(const char *))
                (uintptr_t)pw_prx_lookup(start.descriptor, "pw_cwd_set");
            char host_dir[PW_WINE_LIBRARY_PATH + PW_APP_ID_CAPACITY + PW_APP_PATH_CAPACITY];
            int mapped = pw_wine_launch_host_dir(prefix, working_directory, host_dir,
                                                 sizeof(host_dir));
            int cwd_status = set_cwd && mapped == 0 ? set_cwd(host_dir) : -1;
            /* Wine reads its starting directory back after entering the
             * prefix: it opens ".", and fchdir() to that descriptor gives the
             * folder a virtual link leads to (/data/... on Z:), not the
             * steamapps\common path set above. Wine prefers PWD when it names
             * the same directory, as it does for a Unix symlink, and keeps it
             * out of the game's environment. */
            if (cwd_status == 0) setenv("PWD", host_dir, 1);
            PS5LOG_LOG("PW_WINE64 cwd=%s host=%s status=%d", working_directory,
                       mapped == 0 ? host_dir : "-", cwd_status);
        }
        /* [helper]: the second process maps the sections the two programs
         * share, and patch 0976 keeps small sections in memory that only this
         * process has, so this game's sections are shared memory objects. */
        if (game->has_helper) {
            void (*set_hook)(void (*)(void)) = (void (*)(void (*)(void)))(uintptr_t)
                pw_prx_lookup(start.descriptor, "__wine_ps5_set_server_connected_hook");
            /* The child needs the grant to see any runtime but the title's /app0. */
            const int granted = strncmp(ntdll_dir, "/app0/", 6) != 0;

            helper_state.wine_dlopen = (void *(*)(const char *, int))(uintptr_t)pw_prx_lookup(start.descriptor, "dlopen");
            snprintf(helper_state.server_module, sizeof(helper_state.server_module), "%s/wineserver.so", ntdll_dir);
            snprintf(helper_state.grant_helper, sizeof(helper_state.grant_helper), "%s/lapy.elf", sandbox_app0);
            snprintf(helper_state.log_path, sizeof(helper_state.log_path), "%s/helper-wine.log", library_root);
            if (game->helper_ready[0])
                snprintf(helper_state.ready_path, sizeof(helper_state.ready_path), "%s/drive_c/%s", prefix,
                         game->helper_ready);
            helper_state.launcher = game->helper_identity_launcher;
            helper_state.launcher_image[0] = 0;
            if (game->helper_identity_launcher) {
                const char *base = game->helper_program, *q;
                for (q = game->helper_program; *q; q++) if (*q == '\\' || *q == '/') base = q + 1;
                snprintf(helper_state.launcher_image, sizeof(helper_state.launcher_image), "%s", base);
            }
            helper_state.config = (PwHelperConfig){
                .title_id = title_id,
                .child_path = "/app0/bdj.elf",
                .grant_helper = granted ? helper_state.grant_helper : NULL,
                .runtime_dir = ntdll_dir,
                .prefix = prefix,
                .program = game->helper_program,
                .winedebug = game->winedebug[0] ? game->winedebug : NULL,
                .log_path = helper_state.log_path,
                .ready_path = game->helper_ready[0] ? helper_state.ready_path : NULL,
                .wait_seconds = game->helper_wait ? game->helper_wait : PW_GAME_HELPER_WAIT_DEFAULT,
                .server_connect = helper_server_connect,
                .log = helper_log,
                .notify = helper_notify,
                .message = helper_message,
                .trophy = helper_trophy,
            };
            if (set_hook && helper_state.wine_dlopen && wine_dlsym_fn) {
                extra[config.extra_env_count++] = (PwWineStartEnv){ "PW_SECTIONS_FLEXIBLE", "1" };
                set_hook(helper_start);
            }
            PS5LOG_LOG("PW_WINE64 helper program=%s ready=%s wait=%u granted=%d hook=%d",
                       game->helper_program, game->helper_ready[0] ? helper_state.ready_path : "-",
                       helper_state.config.wait_seconds, granted, set_hook != NULL);
        }
        status = pw_wine_start_environment(&start, &config, &ops);
        PS5LOG_LOG("PW_WINE64 environment status=%d", status);
    }
    if (status == PW_OK) {
        /* What the title may open, for logs of games that keep many files
         * open: RLIMIT_NOFILE before and after raising it to the hard limit,
         * and the server's file budget (wine/patches/0993) when the
         * environment overrides it ("-" for the default). */
        PwFileLimits file_limits;
        const char *park_files = getenv("WINE_PS5_PARK_FILES");
        const char *cached_files = getenv("WINE_PS5_CACHED_FILES");
        (void)pw_file_limits_raise(&file_limits);
        PS5LOG_LOG("PW_WINE64 files nofile_soft=%lld nofile_hard=%lld after_soft=%lld after_hard=%lld "
                   "get_errno=%d set_errno=%d park_files=%s cached_files=%s",
                   file_limits.soft_before, file_limits.hard_before, file_limits.soft_after,
                   file_limits.hard_after, file_limits.get_errno, file_limits.set_errno,
                   park_files && *park_files ? park_files : "-", cached_files && *cached_files ? cached_files : "-");
    }
    PwGbeAchievements gbe_achievements;
    memset(&gbe_achievements, 0, sizeof(gbe_achievements));
    if (status == PW_OK) {
        PwTrophyPs5Config trophy_cfg = {
            .title_id = title_id,
            .prefix = prefix,
            .log = trophy_log,
            .fallback_notify = trophy_fallback,
        };
        pw_trophy_ps5_init(&trophy_cfg);
        /* Offline mode (no Steam helper): watch gbe_fork's achievements.json. */
        if (per_game_mode && title_launch.app_id && (!game || !game->helper_program[0])) {
            pw_gbe_achievements_init(&gbe_achievements, prefix, title_launch.app_id);
            PS5LOG_LOG("PW_WINE64 offline trophy watcher active=%d app=%u meta=%zu",
                       gbe_achievements.active, title_launch.app_id, gbe_achievements.meta_count);
        }
        status = pw_wine_start_run(&start, &config, &ops);
        PS5LOG_LOG("PW_WINE64 run status=%d", status);
    }
#if PW_WINE64_SCRIPT
    const uint64_t script_start_ns = now_ns();
    script_keys_load(library_root);
    script_input_load(library_root);
    if (script_input.pad_events && !set_pad)
        PS5LOG_LOG("PW_WINE64 script pad events ignored: the profile's [input] mode is not xinput");
#endif
    for (uint64_t tick = 1; status == PW_OK; tick++) {
        uint64_t now = now_ns();
        pw_diagnostics_tick(now);
        PwPresentView view;
        /* +4 stick transitions (keyboard_stick) and +1 pointer move. */
        PwWineInput events[2 * PW_GAME_BUTTON_COUNT + 5];
        int presented = 0;

        /* The USB keyboard and mouse; one plugged in later is found by a
         * retry every few seconds. */
        if (post_input && hid.ops.load_module) {
            PwHidPs5Poll poll;
            PwWineInput input;
            /* While the console's keyboard is up the USB keyboard writes
             * into it: its keys and the mouse's motion and clicks are not
             * the game's then, or the line would reach the game twice.
             * Releases still are, so nothing stays held. */
            int dialog = osk_ps5.showing;

            if (hid_status != PW_OK && tick % (5 * PW_WINE64_TICKS_PER_S) == 0)
                hid_status = pw_hid_ps5_retry(&hid);
            pw_hid_ps5_poll(&hid, &poll);
            /* Wine keeps the pointer's position; the title sends motion. */
            if ((poll.dx || poll.dy) && !dialog) {
                input = (PwWineInput){ PW_WINE_INPUT_MOUSE_MOVE, 0, poll.dx, poll.dy, 0 };
                if (post_input(&input) == 0) posted++;
                else refused++;
            }
            if (poll.wheel) {
                input = (PwWineInput){ PW_WINE_INPUT_MOUSE_WHEEL, 0, poll.wheel, 0, 0 };
                if (post_input(&input) == 0) posted++;
                else refused++;
            }
            for (size_t i = 0; i < poll.count; i++) {
                if (dialog && poll.events[i].down) continue;
                input = (PwWineInput){ poll.events[i].kind == PW_HID_EVENT_KEY ? PW_WINE_INPUT_KEY :
                                       PW_WINE_INPUT_MOUSE_BUTTON, poll.events[i].code, 0, 0,
                                       poll.events[i].down };
                if (post_input(&input) == 0) posted++;
                else refused++;
            }
        }
#if PW_WINE64_SCRIPT
        while (post_input && script_key_next < script_key_count &&
               now - script_start_ns >= script_keys[script_key_next].at_ns) {
            PwWineInput press = { PW_WINE_INPUT_KEY, script_keys[script_key_next].vk, 0, 0, 1 };
            PwWineInput release = press;
            release.down = 0;
            int pressed = post_input(&press), released = post_input(&release);
            PS5LOG_LOG("PW_WINE64 script key=%#x status=%d/%d", (unsigned)press.code, pressed, released);
            script_key_next++;
        }
        if (post_input && script_input_next < script_input.count) {
            uint16_t pad_changed = 0; /* a button changes at most once a frame */

            if (!script_input_start_ns && tick % (PW_WINE64_TICKS_PER_S / 2) == 0) script_input_poll_sync(now);
            while (script_input_start_ns && script_input_next < script_input.count &&
                   now - script_input_start_ns >= (uint64_t)script_input.events[script_input_next].at_ms * 1000000u) {
                const PwScriptInputEvent *event = &script_input.events[script_input_next];
                uint16_t held = script_pad.buttons;
                int pad_event = pw_script_pad_apply(&script_pad, event, &pad_changed);

                if (pad_event < 0) break; /* next frame, after the game saw this one */
                script_input_next++;
                if (pad_event) {
                    if (held != script_pad.buttons)
                        PS5LOG_LOG("PW_WINE64 script pad buttons=%#x at_ms=%u", (unsigned)script_pad.buttons,
                                   (unsigned)event->at_ms);
                } else {
                    PwWineInput input = { event->kind == PW_SCRIPT_INPUT_KEY ? PW_WINE_INPUT_KEY :
                                          event->kind == PW_SCRIPT_INPUT_BUTTON ? PW_WINE_INPUT_MOUSE_BUTTON :
                                          PW_WINE_INPUT_MOUSE_MOVE, event->code, event->dx, event->dy, event->down };
                    if (post_input(&input) == 0) posted++;
                    else refused++;
                }
                if (script_input_next == script_input.count || script_input_next % 2000 == 0)
                    PS5LOG_LOG("PW_WINE64 script input replayed=%u of %u", (unsigned)script_input_next,
                               (unsigned)script_input.count);
            }
        }
#endif
        int pad_read = pad_status == PW_OK && post_input && pw_pad_ps5_read(&pad) == PW_OK;
        /* The [helper]'s program while the game runs: its messages, and a
         * question L3+R3 answers when the title has the pad. */
        const int helper_session = __atomic_load_n(&helper_state.session, __ATOMIC_ACQUIRE);
        const int helper_asks = helper_session && pad_status == PW_OK && post_input;
        if (helper_session)
            pw_helper_session_poll(&helper_state.helper, &helper_state.config, now / 1000000u, helper_asks);
        else if (gbe_achievements.active)
            pw_gbe_achievements_poll(&gbe_achievements, now / 1000000u, gbe_trophy, NULL);
#ifdef PW_TROPHY_TEST_MENU
        poll_test_trophy(prefix, now / 1000000u);
#endif
        /* Each time the pad comes and goes (the system overlay, a drop out),
         * what the reads said, so a lost controller shows in the report. */
        if (pad_read && (int)(pad.core.connected | pad.intercepted << 1) != pad_seen) {
            pad_seen = (int)(pad.core.connected | pad.intercepted << 1);
            PS5LOG_LOG("PW_WINE64 pad connected=%u overlay=%u rc=%d intercepted=%llu disconnected=%llu "
                       "errors=%llu generation=%u",
                       pad.core.connected, pad.intercepted, pad.last_read_rc,
                       (unsigned long long)pad.intercepted_samples, (unsigned long long)pad.disconnected_samples,
                       (unsigned long long)pad.read_errors, (unsigned)pad.last_generation);
        }
        /* The menu and the on-screen keyboard take the pad in turn while
         * they are open: the game then sees it idle, and the buttons that
         * closed them stay theirs until they are let go. Closing the game
         * below still reads the real pad. */
        const PwPadPs5 *seen = &pad;
        int switch_inputs = 0;
        int others_idle = 0;
        if (pad_read && (invite_pending || helper_asks || set_menu || osk_status == PW_OK || has_other_input)) {
            uint32_t held = pad.core.previous_buttons, pressed = pad.core.pressed_edges,
                     released = pad.core.released_edges;
            int neutral = 0;

            if (invite_pending || helper_asks) {
                PwInvitePromptView view;
                /* While the menu is open L3+R3 is the menu's, and closes it;
                 * while the console's keyboard is up the pad is its. The
                 * accept names the question seen open here: one the game
                 * replaced in between is not accepted. The helper's
                 * question comes first; the game's waits behind it. */
                uint64_t generation = 0;
                const uint64_t helper_question = helper_asks ? pw_helper_session_question(&helper_state.helper) : 0;
                int open = helper_question || (invite_pending && invite_pending(now / 1000000u, &generation));

                if (open != invite_open) {
                    PS5LOG_LOG("PW_WINE64 invite %s", open ? "asked" : "closed");
                    invite_open = open;
                }
                if (pw_invite_prompt_tick(&invite_prompt, held, pressed, released, open && !game_menu.open && !osk_ps5.showing,
                                          &view)) {
                    if (helper_question) {
                        pw_helper_session_accept(&helper_state.helper, &helper_state.config);
                    } else {
                        int accepted = invite_accept(now / 1000000u, generation);

                        PS5LOG_LOG("PW_WINE64 invite accepted=%d", accepted);
                    }
                    invite_open = 0;
                }
                held = view.held;
                pressed = view.pressed;
                released = view.released;
            }
            if (set_menu) {
                struct pw_title_menu shown;
                PwGameMenuView view;

                pw_game_menu_tick(&game_menu, held, pressed, released, &shown, &view);
                set_menu(&shown);
                held = view.held;
                pressed = view.pressed;
                released = view.released;
                neutral = view.neutral;
                if (view.action == PW_GAME_MENU_ACTION_KEYBOARD && osk_status == PW_OK)
                    pw_osk_open(&osk);
#ifdef PW_TROPHY_TEST_MENU
                else if (view.action == PW_GAME_MENU_ACTION_TEST_TROPHY)
                    post_simulated_trophy();
#endif
            }
            if (osk_status == PW_OK) {
                PwOskView view;

                neutral |= pw_osk_tick(&osk, held, pressed, released, pad.touch_fingers >= 2, &view);
                held = view.held;
                pressed = view.pressed;
                released = view.released;
            }
            others_idle = neutral;
            game_pad = pad;
            if (has_other_input) {
                /* While the menu or the keyboard has the pad, the touchpad is theirs. */
                if (neutral) {
                    if (pw_input_switch_cancel(&input_switch)) released |= PW_PAD_PS5_TOUCHPAD;
                    held &= ~(uint32_t)PW_PAD_PS5_TOUCHPAD;
                    pressed &= ~(uint32_t)PW_PAD_PS5_TOUCHPAD;
                } else {
                    PwInputSwitchView view;

                    pw_input_switch_tick(&input_switch, held, pressed, released, pad.touch_left != 0,
                                         PW_WINE64_TICK_US, &view);
                    held = view.held;
                    pressed = view.pressed;
                    released = view.released;
                    game_pad.touch_left = view.left != 0;
                    switch_inputs = view.switch_now;
                }
            }
            game_pad.core.previous_buttons = held;
            game_pad.core.pressed_edges = pressed;
            game_pad.core.released_edges = released;
            if (neutral) {
                game_pad.left_stick.x = game_pad.left_stick.y = 0x80;
                game_pad.right_stick.x = game_pad.right_stick.y = 0x80;
                game_pad.l2 = game_pad.r2 = 0;
                game_pad.pull_count = 0;
                /* and no finger on a DualShock 4's touchpad */
                game_pad.finger_down = game_pad.finger_count = 0;
                game_pad.touch_held = 0;
                game_pad.touch_from = PW_PAD_PS5_TOUCH_FROM_NONE;
            }
            seen = &game_pad;
        }
        if (pad_read && switch_inputs) {
            /* What the old preset holds down comes up, as does what was let go
             * this tick, and the new one starts from the next press. Before
             * controller 0 is fed, so that the controller and the keys
             * follow the same preset on this tick. A map lets go of all it
             * holds, and one swapped in keeps what is held from the game
             * until it is let go. */
            const int was_map = game_input.map.on;
            size_t count = was_map ?
                pw_wine_input_map_release(&input_map, &game_input, NULL, map_events, PW_INPUT_MAP_EVENT_MAX) :
                pw_wine_game_inputs(&game_input, 0, game_pad.core.previous_buttons | game_pad.core.released_edges,
                                    map_events, PW_INPUT_MAP_EVENT_MAX);
            PwGameInput swap = game_input;
            const char *label = input_label;

            /* The direction keys the outgoing input's keyboard_stick holds
             * come up too: the incoming one may have no such stick. */
            if (!was_map)
                count += pw_wine_keyboard_stick_step(&game_input, 0x80, 0x80, 0, &keyboard_stick_state,
                                                     &map_events[count], PW_INPUT_MAP_EVENT_MAX - count);
            /* And a stick held across the swap presses nothing under the
             * incoming keyboard_stick until it is let go, as a held button
             * does not. */
            keyboard_stick_wait = 1;
            /* Either grammar's releases go through the backlog: one Wine
             * refuses now is posted again before anything else, so a key
             * never stays down across the swap. */
            if (post_input) {
                size_t dropped = 0;
                posted += pw_wine_post_inputs(&input_backlog, map_events, count, post_input, &dropped);
                refused += dropped;
            }
            game_input = other_input;
            other_input = swap;
            input_label = other_label;
            other_label = label;
            input_switch_notify(input_label);
            /* The incoming input starts from the next press: what went down
             * on this tick is held, and a map latches it below (a press edge,
             * or a trigger pull replayed from this read, would free it at
             * once). */
            game_pad.core.released_edges = 0;
            game_pad.core.pressed_edges = 0;
            if (game_input.map.on) {
                pw_input_map_init(&input_map);
                (void)pw_wine_input_map_release(&input_map, &game_input, &game_pad, map_events, PW_INPUT_MAP_EVENT_MAX);
            }
            game_pad.pull_count = 0;
        }
        /* The menu or the console's keyboard has the pad: the map lets go,
         * and what the real pad holds stays away from the game until it is
         * let go, sticks and triggers as well as buttons. */
        if (pad_read && game_input.map.on && others_idle) {
            size_t count = pw_wine_input_map_release(&input_map, &game_input, &pad, map_events, PW_INPUT_MAP_EVENT_MAX);
            size_t dropped = 0;
            if (post_input) posted += pw_wine_post_inputs(&input_backlog, map_events, count, post_input, &dropped);
            refused += dropped;
        }
        /* The map's controller and events for this tick, from the pad as the
         * game sees it; posted below, with the rumble. While the menu or the
         * keyboard has the pad the map does not run, so what it keeps from
         * the game stays kept, and the controller is idle. */
        map_count = 0;
        if (pad_read && game_input.map.on && others_idle) {
            map_pad = *seen;
            map_pad.core.previous_buttons = map_pad.core.pressed_edges = map_pad.core.released_edges = 0;
        } else if (pad_read && game_input.map.on) {
            map_count = pw_wine_input_map(&input_map, &game_input, seen, PW_WINE64_TICK_US, set_pad_extra != NULL,
                                          &map_pad, map_events, PW_INPUT_MAP_EVENT_MAX);
        }
        /* XInput controller 0: the DualSense, and in a script build the
         * macro's controller added to it, every frame, so a scripted press
         * stays down until its release. */
        if (set_pad) {
            PwWinePad state;
            PwWinePadExtra extra_state;
            PwPadPs5 unbound;   /* without the buttons that send keys or mouse buttons */

            if (pad_read && game_input.map.on) unbound = map_pad;
            else if (pad_read) pw_wine_pad_unbound(seen, &game_input, &unbound);
            int connected = set_pad_extra ?
                            pw_wine_game_pad_playstation(pad_read ? &unbound : NULL, &state, &extra_state) :
                            pw_wine_game_pad(pad_read ? &unbound : NULL, &state), scripted = 0;
            /* Until it first comes, the title's controller is there, idle:
             * a game that looks for controllers only at its start (SDL)
             * would miss one bridged in later. */
            if (pad_read)
                connected = pw_wine_pad_until_first(&pad, connected, &pad_arrived, &state,
                                                    set_pad_extra ? &extra_state : NULL);
            /* The other preset's controller, idle under this one. It stays
             * connected: a game may pause when a controller goes. */
            if (connected && !is_pad_mode(game_input.mode)) {
                memset(&state, 0, sizeof(state));
                state.connected = 1;
                memset(&extra_state, 0, sizeof(extra_state));
            }
#if PW_WINE64_SCRIPT
            scripted = script_input.pad_events != 0;
            connected = pw_wine_script_pad(&state, connected, &script_pad, scripted);
#endif
            if (pad_read || scripted) {
                if (set_pad_extra) set_pad_extra(connected ? &extra_state : NULL);
                set_pad(connected ? &state : NULL);
            }
        }
        /* Controllers 1..3, XInput or DualShock 4s: the other signed-in users'
         * DualSenses, each with its own rumble, once the game has asked xinput for one
         * of them; the sink is asked once a second until then. A user who
         * signs in during the game is found within two seconds. Only an
         * open slot is fed; one that closes reads as disconnected once.
         * A read that fails keeps the slot as it was, as controller 0 does.
         * While the menu or the keyboard has the first pad they read idle,
         * and under a preset that is no controller (a launcher's) they stay
         * connected and idle, as controller 0 does. Rumble is scaled by the
         * profile's [input] rumble. */
        int players_quiet = __atomic_load_n(&players_stopped, __ATOMIC_RELAXED);
        if (!players_quiet && __atomic_load_n(&players_stop, __ATOMIC_ACQUIRE)) {
            for (uint32_t i = 0; i < PW_PAD_PLAYERS; i++)
                if (players.slot[i].opened) (void)pw_pad_ps5_vibrate(&players.slot[i], 0, 0);
            __atomic_store_n(&players_stopped, 1, __ATOMIC_RELEASE);
            players_quiet = 1;
        }
        if (!players_quiet && set_pad_at && pad_status == PW_OK && !players_from && tick % PW_WINE64_TICKS_PER_S == 0) {
            uint32_t wanted = pads_wanted();
            if (wanted & 0xeu) {
                PS5LOG_LOG("PW_WINE64 players wanted=%#x", (unsigned)wanted);
                players_from = tick;
            }
        }
        if (!players_quiet && (players_from || players_open)) {
            if (players_from && (tick == players_from || tick % (2 * PW_WINE64_TICKS_PER_S) == 0)) {
                int open = pw_pad_players_scan(&players, &pad);
                if (open != players_open || tick == players_from) PS5LOG_LOG("PW_WINE64 players=%d", open);
                /* sceUserServiceGetLoginUserIdList ran on this, the frame thread. */
                if (players.login_ns > 1000000u)
                    PS5LOG_LOG("PW_WINE64 players login_users_us=%u", (unsigned)(players.login_ns / 1000u));
                players_open = open;
            }
            for (uint32_t i = 0; i < PW_PAD_PLAYERS; i++) {
                PwPadPs5 *player = &players.slot[i];
                PwWinePad state;
                uint32_t left, right;
                if (!player->opened) {
                    if (players_fed[i] && set_pad_extra_at) set_pad_extra_at(i + 1, NULL);
                    if (players_fed[i]) set_pad_at(i + 1, NULL);
                    players_fed[i] = 0;
                    continue;
                }
                if (pw_pad_ps5_read(player) == PW_OK) {
                    PwWinePadExtra extra_state;
                    int connected = set_pad_extra_at ? pw_wine_game_pad_playstation(player, &state, &extra_state) :
                                    pw_wine_game_pad(player, &state);
                    if (connected && (others_idle || !is_pad_mode(game_input.mode))) {
                        memset(&state, 0, sizeof(state));
                        state.connected = 1;
                        memset(&extra_state, 0, sizeof(extra_state));
                    }
                    if (set_pad_extra_at) set_pad_extra_at(i + 1, connected ? &extra_state : NULL);
                    set_pad_at(i + 1, connected ? &state : NULL);
                    players_fed[i] = 1;
                }
                if (rumble_at) {
                    uint32_t peak_left = 0, peak_right = 0;
                    if (rumble_users[i] != player->user_id) {
                        rumble_users[i] = player->user_id;
                        rumble_holds[i + 1] = (PwRumbleHold){0};
                    }
                    int changed = rumble_owned_at ? rumble_owned_at(i + 1, 0, &left, &right, &peak_left, &peak_right)
                                  : rumble_peak_at ? rumble_peak_at(i + 1, &left, &right, &peak_left, &peak_right)
                                                   : rumble_at(i + 1, &left, &right);
                    int sent, vibrate = rumble_drive(player, &rumble_holds[i + 1], game_input.rumble, changed, left, right,
                                                     peak_left, peak_right, &sent);
                    if (sent && (!player_vibrations[i]++ || vibrate != PW_OK))
                        PS5LOG_LOG("PW_WINE64 player=%u rumble left=%u right=%u scale=%u status=%s rc=%d",
                                   (unsigned)(i + 1), (unsigned)left, (unsigned)right, (unsigned)game_input.rumble,
                                   pw_result_name(vibrate), player->vibration_rc);
                }
            }
        }
        /* The map's events, after any release Wine refused before; the
         * backlog is tried every tick, under any preset. */
        if (post_input && ((pad_read && game_input.map.on) || input_backlog.count)) {
            size_t dropped = 0;
            posted += pw_wine_post_inputs(&input_backlog, map_events, pad_read && game_input.map.on ? map_count : 0,
                                          post_input, &dropped);
            refused += dropped;
        }
        /* A dialog box the game waits on (a message box) shows over its
         * frames (Wine patch 1057), also before the game has shown anything:
         * it is content, and the spinner must not hide it. */
        const int dialog = dialog_up && dialog_up();
        const int dialog_keys = dialog && pad_read && is_pad_mode(game_input.mode) && !others_idle;
        if (dialog != dialog_seen) {
            PS5LOG_LOG("PW_WINE64 dialog box %s keys=%d", dialog ? "up" : "gone", dialog_keys);
            dialog_seen = dialog;
        }
        if (dialog) loading_done(&loading, "dialog");
        if (pad_read) {
            /* Under a controller preset nothing would answer the dialog, so
             * Cross, Circle and the D-pad send its keys while it is the
             * game's foreground window, and not their bindings as well. The
             * controller goes on; the game waits on the box. */
            const uint32_t dialog_buttons = dialog_keys ? PW_WINE_DIALOG_BUTTONS : 0;
            size_t count = game_input.map.on ? 0 :
                           pw_wine_game_inputs(&game_input, seen->core.pressed_edges & ~dialog_buttons,
                                               seen->core.released_edges, events,
                                               sizeof(events) / sizeof(events[0]) - 5);
            if (dialog_keys)
                count += pw_wine_dialog_keys(seen->core.pressed_edges, &events[count],
                                             sizeof(events) / sizeof(events[0]) - 5 - count);
            /* [input] keyboard_stick: one stick drives the four direction
             * keys (WASD by default), for games that read the keyboard for
             * movement and cannot use a stick axis. */
            if (!game_input.map.on && game_input.keyboard_stick != PW_GAME_STICK_NONE) {
                const PwPadPs5Stick *key_stick =
                    game_input.keyboard_stick == PW_GAME_STICK_LEFT ?
                    &seen->left_stick : &seen->right_stick;
                uint8_t stick_x = key_stick->x, stick_y = key_stick->y;
                if (keyboard_stick_wait) {
                    /* At rest when a stick that holds nothing would press nothing. */
                    PwWineKeyboardStick probe = { 0 };
                    PwWineInput unused[4];
                    if (!pw_wine_keyboard_stick_step(&game_input, stick_x, stick_y, 1, &probe, unused, 4))
                        keyboard_stick_wait = 0;
                    else
                        stick_x = stick_y = 0x80;
                }
                count += pw_wine_keyboard_stick_step(&game_input, stick_x, stick_y, 1,
                                                    &keyboard_stick_state, &events[count],
                                                    sizeof(events) / sizeof(events[0]) - count - 1);
            }
            if (!game_input.map.on && game_input.mouse != PW_GAME_STICK_NONE) {
                const PwPadPs5Stick *stick = game_input.mouse == PW_GAME_STICK_LEFT ?
                                             &seen->left_stick : &seen->right_stick;
                count += (size_t)pw_wine_pointer_step(&pointer, stick->x, stick->y,
                                                      game_input.mouse_speed,
                                                      PW_WINE64_TICK_US, &events[count]);
            }
            /* One at a time, after any release still waiting in the backlog:
             * a new press of a key can't overtake its release, a release Wine
             * refuses waits there, and a refused press holds nothing else
             * back. */
            for (size_t i = 0; i < count; i++) {
                size_t dropped = 0;
                posted += pw_wine_post_inputs(&input_backlog, &events[i], 1, post_input, &dropped);
                refused += dropped;
            }
            /* The rumble the game asked for: XInput's left motor is the
             * DualSense's large one, speeds 0..65535 become 0..255, scaled
             * by the profile's [input] rumble. */
            uint32_t left, right;
            if (rumble) {
                uint32_t peak_left = 0, peak_right = 0;
                int changed = rumble_peak_at ? rumble_peak_at(0, &left, &right, &peak_left, &peak_right)
                                             : rumble(&left, &right);
                int sent, vibrate = rumble_drive(&pad, &rumble_holds[0], game_input.rumble, changed, left, right,
                                                 peak_left, peak_right, &sent);
                if (sent && (!vibrations++ || vibrate != PW_OK))
                    PS5LOG_LOG("PW_WINE64 rumble left=%u right=%u scale=%u status=%s rc=%d",
                               (unsigned)left, (unsigned)right, (unsigned)game_input.rumble,
                               pw_result_name(vibrate), pad.vibration_rc);
            }
        } else if (keyboard_stick_state.held && post_input) {
            /* The pad stopped reporting with directions held: release them
             * so the game is not left walking into a wall. */
            size_t count = pw_wine_keyboard_stick_step(&game_input, 0x80, 0x80, 0,
                                                       &keyboard_stick_state, events,
                                                       sizeof(events) / sizeof(events[0]));
            for (size_t j = 0; j < count; j++) {
                if (post_input(&events[j]) == 0) posted++;
                else refused++;
            }
        }
        /* The console's own keyboard: the two-finger click or the menu's
         * entry asks the system for its dialog, which it draws over the
         * game and drives itself; the accepted line is then typed into the
         * game, each key held for a tick, with Enter after it. */
        if (osk_status == PW_OK && post_input) {
            char typed[PW_OSK_TEXT];
            PwOskKey osk_keys[PW_OSK_KEYS_PER_TICK];
            size_t count;

            if (pw_osk_request(&osk))
                pw_osk_opened(&osk, pw_osk_ps5_show(&osk_ps5,
                                                    game ? game->app.name : NULL) == PW_OK);
            if (osk_ps5.showing) {
                int ended = pw_osk_ps5_poll(&osk_ps5, typed, sizeof(typed));
                if (ended) pw_osk_finished(&osk, ended == 1 ? typed : NULL);
            }
            count = pw_osk_keys(&osk, osk_keys, sizeof(osk_keys) / sizeof(osk_keys[0]));
            for (size_t i = 0; i < count; i++) {
                PwWineInput input = { PW_WINE_INPUT_KEY, osk_keys[i].vk, 0, 0, osk_keys[i].down };
                if (post_input(&input) == 0) posted++;
                else refused++;
            }
        }
        /* The second player's pad: keys only, through its own preset, read
         * whether or not the first pad's read worked. A user who signs in
         * later is found by a retry every few seconds; a pick that shows no
         * controller for that long, or loses it, is closed and the next
         * signed-in user tried. Closing the game and rumble stay the first
         * pad's. */
        if (player2 && post_input) {
            const uint64_t retry = 3 * PW_WINE64_TICKS_PER_S;
            if (pad2_status == PW_OK && pw_pad_ps5_read(&pad2) == PW_OK) {
                if (pad2.core.connected) pad2_seen = tick;
                size_t count2 = pw_wine_game_inputs(&game_input2, pad2.core.pressed_edges,
                                                    pad2.core.released_edges, events,
                                                    sizeof(events) / sizeof(events[0]) - 1);
                /* Through the same backlog as the first pad's events, so the
                 * second can't press a key whose release is still waiting. */
                for (size_t i = 0; i < count2; i++) {
                    size_t dropped = 0;
                    posted += pw_wine_post_inputs(&input_backlog, &events[i], 1, post_input, &dropped);
                    refused += dropped;
                }
            }
            int32_t after = -1;
            if (pad2_status == PW_OK && !pad2.core.connected && tick - pad2_seen >= retry) {
                after = pad2.user_id;
                (void)pw_pad_ps5_close(&pad2);
                pad2_status = PW_ERR_NOT_FOUND;
            }
            if (pad2_status != PW_OK && pad2_status != PW_ERR_UNSUPPORTED &&
                (after >= 0 || tick % retry == 0)) {
                pad2_status = pw_pad_ps5_open_other(&pad2, &pad, after, pad_open_map,
                                                    sizeof(pad_open_map) / sizeof(pad_open_map[0]));
                pad2_seen = tick;
                if (pad2_status == PW_OK && pad2.user_id != after)
                    PS5LOG_LOG("PW_WINE64 pad2 status=%s user=%d", pw_result_name(pad2_status),
                               (int)pad2.user_id);
            }
        }
        if (__atomic_load_n(&display_request, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&display_closed, __ATOMIC_RELAXED)) {
            int closed = video_status == PW_OK ? pw_videoout_ps5_close(&video) : PW_OK;
            video_status = PW_ERR_STATE;
            __atomic_store_n(&display_closed, 1, __ATOMIC_RELEASE);
            PS5LOG_LOG("PW_WINE64 display released to vulkan close=%s shown=%llu",
                       pw_result_name(closed), (unsigned long long)shown);
        }
        if (video_status == PW_OK && frame_shown) {
            PwPresentFrame spinner;
            const PwPresentFrame *next;

            if (pw_wine_frame_box_take(&frames, &shown_sequence, frame_shown, PW_WINE64_MAX_FRAME,
                                       &view) == 1 && loading_admits(&loading, &view)) {
                if (show_scaled(&video, &view, scaling) == PW_OK) {
                    shown++;          /* present waits for the vblank */
                    presented = 1;
                    if (!pw_spinner_frame_blank(view.pixels, view.width, view.height, view.stride))
                        observe_game_start();
                }
            } else if ((next = loading_frame(&loading, now, started, &spinner)) &&
                       pw_videoout_ps5_present_scaled(&video, next, PW_PRESENT_SCALE_FIT, 0) == PW_OK) {
                presented = 1;
            }
        } else if (frame_shown && __atomic_load_n(&display_closed, __ATOMIC_ACQUIRE)) {
            if (!vulkan_frames.resolved) vulkan_frames_resolve(&vulkan_frames, start.descriptor);
            (void)vulkan_frames_show(&vulkan_frames, &shown_sequence, scaling, &loading, now, started);
        }
        if (!presented) usleep(PW_WINE64_TICK_US);

        /* Closing: Options+Create held for PW_WINE64_CLOSE_HOLD_S, or the
         * deadline, asks the game to close with Alt+F4; Wine's exit then
         * restarts the title (on_exit_report). A game that does not close
         * is left. */
        if (pad_status == PW_OK && (pad.core.pressed_edges & PAD_CREATE) &&
            !(pad.core.previous_buttons & PAD_OPTIONS))
            PS5LOG_LOG("PW_WINE64 marker by=player tick=%llu", (unsigned long long)tick);
        if (pad_status == PW_OK && (pad.core.pressed_edges & PW_PAD_PS5_TOUCHPAD))
            PS5LOG_LOG("PW_WINE64 touchpad x=%u y=%u fingers=%u from=%s half=%s", (unsigned)pad.touch_x,
                       (unsigned)pad.touch_y, pad.touch_fingers,
                       pad.touch_from == PW_PAD_PS5_TOUCH_FROM_CLICK ? "click" :
                       pad.touch_from == PW_PAD_PS5_TOUCH_FROM_EARLIER ? "earlier" : "none",
                       pad.touch_left ? "left" : "right");
        combo_ticks = pad_status == PW_OK && (pad.core.previous_buttons & PAD_CLOSE) == PAD_CLOSE ?
                      combo_ticks + 1 : 0;
        if (!close_requested &&
            (combo_ticks >= PW_WINE64_CLOSE_HOLD_S * PW_WINE64_TICKS_PER_S ||
             (PW_WINE64_SECONDS && now - started >= (uint64_t)PW_WINE64_SECONDS * 1000000000u))) {
            static const PwWineInput alt_f4[] = {
                { PW_WINE_INPUT_KEY, 0x12, 0, 0, 1 }, { PW_WINE_INPUT_KEY, 0x73, 0, 0, 1 },
                { PW_WINE_INPUT_KEY, 0x73, 0, 0, 0 }, { PW_WINE_INPUT_KEY, 0x12, 0, 0, 0 },
            };
            close_requested = now;
            if (rumble && pad_status == PW_OK) (void)pw_pad_ps5_vibrate(&pad, 0, 0);
            for (uint32_t i = 0; set_pad_at && i < PW_PAD_PLAYERS; i++)
                if (players.slot[i].opened) (void)pw_pad_ps5_vibrate(&players.slot[i], 0, 0);
            for (size_t i = 0; post_input && i < sizeof(alt_f4) / sizeof(alt_f4[0]); i++)
                (void)post_input(&alt_f4[i]);
            PS5LOG_LOG("PW_WINE64 close requested by=%s", combo_ticks ? "combo" : "deadline");
        }
        if (close_requested && now - close_requested >= (uint64_t)PW_WINE64_CLOSE_WAIT_S * 1000000000u) {
            PS5LOG_LOG("PW_WINE64 close timeout: leaving the game");
            if (per_game_mode) (void)pw_title_session_failed(&title_session, 0, 0);
            pw_pad_players_close(&players);
            restart_title(NULL, launch.cycle + 1u, "close-timeout");
            break;
        }
        if (tick % 60 == 0) {
            uint64_t v[16] = { 0 };

            PS5LOG_LOG("PW_WINE64 alive tick=%llu sink_calls=%lu frames_put=%llu shown=%llu "
                       "rejected=%llu last=%ux%u inputs=%llu refused=%llu vk_shown=%llu vk_busy=%llu "
                       "cpu_ms=%llu audio=%lu audible=%lu",
                       (unsigned long long)tick, sink_calls, (unsigned long long)frames.sequence,
                       (unsigned long long)shown, (unsigned long long)frames.rejected,
                       frames.width, frames.height, (unsigned long long)posted,
                       (unsigned long long)refused, (unsigned long long)vulkan_frames.shown,
                       (unsigned long long)vulkan_frames.busy, cpu_ms(), audio_grains, audio_audible);
            if (game && game->display.hud == PW_GAME_HUD_FULL)
                hud_memory_tick(&hud_memory, start.descriptor, start.memory_stats, tick / 60);
            if (start.virtual_stats && tick % 300 == 0) {
                static uint64_t faults_logged;

                start.virtual_stats(v, 16);
                PS5LOG_LOG("PW_WINE64 mmap=%llu munmap=%llu mprotect=%llu skipped=%llu "
                           "faults=%llu images=%llu",
                           (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2],
                           (unsigned long long)v[4], (unsigned long long)v[5], (unsigned long long)v[6]);
                /* Where the faults are, when there were more since the last
                 * line: the pages counted most (Wine patch 0545). kind 0
                 * read, 1 write, 8 execute; result 1 resolved, 2 access
                 * violation, 3 other. */
                if (start.fault_top && v[5] > faults_logged) {
                    uint64_t top[4 * 4];
                    unsigned n = start.fault_top(top, 4 * 4);

                    for (unsigned i = 0; i < n; i++)
                        PS5LOG_LOG("PW_WINE64 fault_top rank=%u count=%llu page=%#llx pc=%#llx kind=%u "
                                   "vprot=%#x host_vprot=%#x result=%u",
                                   i + 1, (unsigned long long)top[i * 4], (unsigned long long)top[i * 4 + 1],
                                   (unsigned long long)top[i * 4 + 2], (unsigned)(top[i * 4 + 3] >> 24),
                                   (unsigned)(top[i * 4 + 3] >> 16) & 0xffu,
                                   (unsigned)(top[i * 4 + 3] >> 8) & 0xffu, (unsigned)top[i * 4 + 3] & 0xffu);
                    faults_logged = v[5];
                }
            }
            if (tick % 30 == 0) {
                static int holders_logged;
                size_t flexible = 0;

                (void)sceKernelAvailableFlexibleMemorySize(&flexible);
                if ((holders_logged == 0 && flexible < ((size_t)64 << 20)) ||
                    (holders_logged == 1 && flexible < ((size_t)4 << 20))) {
                    log_flexible_holders(flexible);
                    holders_logged = flexible < ((size_t)4 << 20) ? 2 : 1;
                }
            }
            if (tick % 300 == 0) {
                uint64_t m[10] = { 0 };
                size_t flexible = 0;

                if (start.memory_stats) start.memory_stats(m, 10);
                (void)sceKernelAvailableFlexibleMemorySize(&flexible);
                /* dmem_low: the part below 4 GiB, where an i386 guest's own
                 * memory lives (2 GiB, or 4 GiB when large-address-aware). */
                PS5LOG_LOG("PW_WINE64 memory flexible_free=%zuK dmem=%lluK dmem_peak=%lluK runs=%llu "
                           "dmem_failures=%llu heap=%lluK heap_peak=%lluK dmem_low=%lluK dmem_low_peak=%lluK "
                           "heap_dmem=%lluK heap_spill=%lluK fds=%u",
                           flexible >> 10, (unsigned long long)(m[0] >> 10),
                           (unsigned long long)(m[1] >> 10), (unsigned long long)m[2],
                           (unsigned long long)m[3], (unsigned long long)(m[4] >> 10),
                           (unsigned long long)(m[5] >> 10), (unsigned long long)(m[6] >> 10),
                           (unsigned long long)(m[7] >> 10), (unsigned long long)(m[8] >> 10),
                           (unsigned long long)(m[9] >> 10), count_open_fds());
            }
        }
    }
    pw_gbe_achievements_close(&gbe_achievements);
    PS5LOG_LOG("PW_WINE64 done status=%d stage=%d", status, start.stage);
    if (status != PW_OK) {
        if (per_game_mode) (void)pw_title_session_failed(&title_session, 1, status);
        restart_title(NULL, launch.cycle + 1u, "start-failed");
    }
    if (per_game_mode) pw_title_session_close(&title_session);
    pw_diagnostics_close(status == PW_OK ? "wine64-restart-failed" : "wine64-start-failed");
    _exit(1);
}
