/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "../src/pw_title_runtime.h"

#include <assert.h>
#include <string.h>

static int parse(const char *text, char *root, size_t size)
{
    return pw_title_runtime_root_parse(text, strlen(text), root, size);
}

int main(void)
{
    char root[PW_TITLE_RUNTIME_ROOT_MAX];
    char small[16];

    assert(parse("/data/runtimes/abc\n", root, sizeof(root)) == 0 && !strcmp(root, "/data/runtimes/abc"));
    assert(parse("/data/a.b/c_d-9", root, sizeof(root)) == 0 && !strcmp(root, "/data/a.b/c_d-9"));
    /* Refused: anything but one clean absolute folder under /data. */
    static const char *const refused[] = {
        "", "\n", "/data", "/data/", "/data/\n", "data/x", "/app0/win", "/datax/y", "/data/x/", "/data//x",
        "/data/./x", "/data/x/..", "/data/../etc", "/data/x y", "/data/x\n\n", "/data/x\r\n", "/data/x\nmore",
        "/data/x\\y",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        memset(root, 'x', sizeof(root));
        assert(parse(refused[i], root, sizeof(root)) == -1);
        assert(root[0] == 0);
    }
    /* Embedded zero bytes are refused. */
    assert(pw_title_runtime_root_parse("/data/a\0b", 9, root, sizeof(root)) == -1);
    /* Too long for the caller's buffer or the limit. */
    assert(parse("/data/0123456789", small, sizeof(small)) == -1 && small[0] == 0);
    assert(parse("/data/012345678", small, sizeof(small)) == 0);
    {
        char longer[PW_TITLE_RUNTIME_ROOT_MAX + 8];
        char big[PW_TITLE_RUNTIME_ROOT_MAX * 2];
        memset(longer, 'a', sizeof(longer));
        memcpy(longer, "/data/", 6);
        longer[PW_TITLE_RUNTIME_ROOT_MAX] = 0;
        assert(parse(longer, big, sizeof(big)) == -1);
        longer[PW_TITLE_RUNTIME_ROOT_MAX - 1] = 0;
        assert(parse(longer, big, sizeof(big)) == 0);
    }
    assert(pw_title_runtime_root_parse(NULL, 0, root, sizeof(root)) == -1);
    return 0;
}
