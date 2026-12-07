/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PROSPERO_WIN_PW_TITLE_RUNTIME_H
#define PROSPERO_WIN_PW_TITLE_RUNTIME_H
#include <stddef.h>

/* A title may leave its Wine runtime (win/) out and name a shared runtime
 * folder instead, in a one-line file /app0/runtime-root: the absolute path of
 * a folder on /data that holds win/ as a title would. The title reads the
 * file before the /data grant and loads every runtime part from that folder
 * after it. Titles that name no folder load win/ from their own files. */
/* Small enough that every runtime path built on it fits the title's buffers. */
enum { PW_TITLE_RUNTIME_ROOT_MAX = 160 };

#define PW_TITLE_RUNTIME_ROOT_FILE "/app0/runtime-root"

/* Checks the file's bytes and copies the folder to root: one absolute path
 * under /data/, optionally ending in one newline, made of non-empty
 * components of letters, digits, '.', '_' and '-' that are not "." or "..",
 * shorter than root_size and PW_TITLE_RUNTIME_ROOT_MAX. Returns 0 when
 * accepted and -1 otherwise, with root left empty. */
int pw_title_runtime_root_parse(const char *bytes, size_t length, char *root, size_t root_size);
#endif
