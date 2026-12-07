/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_title_runtime.h"

#include <string.h>

static int component_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '_' || c == '-';
}

int pw_title_runtime_root_parse(const char *bytes, size_t length, char *root, size_t root_size)
{
    static const char prefix[] = "/data/";
    size_t start;

    if (root && root_size) root[0] = 0;
    if (!bytes || !root || !root_size) return -1;
    if (length && bytes[length - 1] == '\n') length--;
    if (length <= sizeof(prefix) - 1 || length >= root_size || length >= PW_TITLE_RUNTIME_ROOT_MAX) return -1;
    if (memcmp(bytes, prefix, sizeof(prefix) - 1)) return -1;
    start = 1;
    for (size_t i = 1; i <= length; i++) {
        if (i < length && bytes[i] != '/') {
            if (!component_char(bytes[i])) return -1;
            continue;
        }
        /* bytes[start, i) is one component */
        if (i == start) return -1;
        if (i - start == 1 && bytes[start] == '.') return -1;
        if (i - start == 2 && bytes[start] == '.' && bytes[start + 1] == '.') return -1;
        start = i + 1;
    }
    memcpy(root, bytes, length);
    root[length] = 0;
    return 0;
}
