/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_TROPHY_NOTIFY_H
#define PW_TROPHY_NOTIFY_H
/*
 * Portable core for official PS5 trophy toast notifications (libSceNotification
 * InteractiveToastTemplateB on the "Trophies" channel with native trophy
 * sounds), shared by Online (helper channel) and Offline (gbe_fork watcher).
 */
#include <stddef.h>
#include <stdint.h>

enum {
    PW_TROPHY_API_NAME_MAX = 128,
    PW_TROPHY_TITLE_MAX = 256,
    PW_TROPHY_SUBTITLE_MAX = 512,
    PW_TROPHY_ICON_MAX = 512,
    PW_TROPHY_JSON_MAX = 4096,
    PW_TROPHY_RELAY_ROOM = 16384
};

#define PW_TROPHY_RELAY_MARKER "PW-NOTIFY-RELAY-JSON-V1"
#define PW_TROPHY_CHANNEL "Trophies"
#define PW_TROPHY_SOUND_UNLOCK "psfx_trophy_toast"
#define PW_TROPHY_SOUND_PLATINUM "psfx_platinum_trophy_toast"

typedef enum PwTrophyKind {
    PW_TROPHY_KIND_UNLOCK = 0,
    PW_TROPHY_KIND_PLATINUM = 1
} PwTrophyKind;

typedef struct PwTrophyEvent {
    PwTrophyKind kind;
    char api_name[PW_TROPHY_API_NAME_MAX];
    char title[PW_TROPHY_TITLE_MAX];
    char subtitle[PW_TROPHY_SUBTITLE_MAX];
    char icon[PW_TROPHY_ICON_MAX];
} PwTrophyEvent;

/* Parses a single tab-separated line from <ready>.trophy:
 *   <kind>\t<api_name>\t<title>[\t<subtitle>[\t<icon>]]
 * where <kind> is "unlock" or "platinum". Returns 1 on success, 0 otherwise. */
int pw_trophy_record_parse(const char *line, size_t length, PwTrophyEvent *out);

/* Builds the libSceNotification JSON payload for a trophy toast.
 * created_utc must be an ISO-8601 UTC timestamp (e.g. "2026-12-28T20:00:00.000Z");
 * notification_id is a unique numeric string. Returns the byte length written
 * (excluding NUL) on success, or 0 if arguments are invalid or out is too small. */
size_t pw_trophy_json_build(const PwTrophyEvent *event, const char *created_utc,
                            const char *notification_id, char *out, size_t out_size);

/* Callback used by pw_trophy_resolve_icon to query whether `path` is an
 * existing regular file and return its size (> 0 means usable, 0 otherwise). */
typedef uint64_t (*PwTrophyFileSizeFn)(const char *path, void *context);

/* Resolves the icon URL/path for SceShellUI:
 *  1. requested_icon if https://...
 *  2. requested_icon translated from C:\... (under prefix/drive_c) or local
 *     /data/... -> /user/data/... when the file exists and is non-empty
 *  3. Fallback to the game title's icon0.png:
 *       /user/app/<title_id>/sce_sys/icon0.png
 *       /user/data/homebrew/<title_id>/sce_sys/icon0.png
 *       /data/homebrew/<title_id>/sce_sys/icon0.png
 * Writes "" if no icon can be resolved. Returns 1 if an icon was resolved, 0 if empty. */
int pw_trophy_resolve_icon(const char *requested_icon, const char *prefix,
                           const char *title_id, PwTrophyFileSizeFn file_size,
                           void *context, char *out, size_t out_size);

/* Locates PW_TROPHY_RELAY_MARKER followed by zero padding filling
 * PW_TROPHY_RELAY_ROOM bytes inside an embedded relay ELF. Returns SIZE_MAX
 * if not found. */
size_t pw_trophy_relay_find_marker(const uint8_t *elf, size_t elf_size);

/* Copies elf into out_elf and writes json (NUL-terminated) at marker_offset.
 * Returns 1 on success, 0 if inputs do not fit. */
int pw_trophy_relay_patch(const uint8_t *elf, size_t elf_size, size_t marker_offset,
                          const char *json, size_t json_len, uint8_t *out_elf,
                          size_t out_elf_size);

#endif
