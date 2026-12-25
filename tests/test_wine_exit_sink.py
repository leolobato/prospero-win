#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Patch 1079: let a PS5 title handle process exit without libc exit().

On PS5 FW 14.00, calling libc exit() from process_exit_wrapper() runs
atexit/__cxa_atexit destructors of later-loaded modules while background
threads are still live, throwing an uncaught std::__sce_v2::system_error
("invalid argument") on a third thread during both in-game quits and
exec-chain restarts. Patch 1079 exports pw_wine_set_exit_sink() so the
title invokes on_exit_report() directly instead of entering libc exit()."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "wine/patches/1079-ntdll-ps5-let-a-title-handle-process-exit.patch"
BUILD_SCRIPT = ROOT / "tools/build_wine_ps5.sh"
MAIN_C = ROOT / "native/wine64_main.c"


def new_side(text, path):
    diff = text.split("diff --git a/" + path + " ", 1)[1].split("\ndiff --git ", 1)[0]
    lines = []
    for hunk in diff.split("\n@@")[1:]:
        lines += [x[1:] for x in hunk.splitlines()[1:] if x.startswith((" ", "+")) or x == ""]
    return "\n".join(lines)


source = new_side(PATCH.read_text(), "dlls/ntdll/unix/server.c")
start = source.index("static void (*exit_sink)")
end = source.index("\n}\n", start) + 3
# Include process_exit_wrapper too.
end = source.index("\n}\n", source.index("void process_exit_wrapper", end)) + 3
CHECK = source[start:end]

assert "pw_wine_set_exit_sink" in BUILD_SCRIPT.read_text(), "missing PRXDESC1 export"
main_text = MAIN_C.read_text()
assert 'pw_prx_lookup(start.descriptor, "pw_wine_set_exit_sink")' in main_text
assert "exit_report_started" in main_text

HARNESS = r'''
#include <assert.h>
#include <setjmp.h>
#include <stddef.h>

#define DECLSPEC_EXPORT

static int fd_socket = 42;
static int closed_fd = -1;
static int exit_calls = 0;
static int last_exit_status = -1;
static int sink_calls = 0;
static int last_sink_status = -1;
static int sink_returns = 0;
static jmp_buf exit_jmp;

static int close(int fd) { closed_fd = fd; return 0; }
static void exit(int status) {
    exit_calls++;
    last_exit_status = status;
    longjmp(exit_jmp, 1);
}

''' + CHECK + r'''

static void test_sink(int status) {
    sink_calls++;
    last_sink_status = status;
    if (sink_returns) return;
    /* Simulate LoadExec/_exit never returning to process_exit_wrapper. */
    longjmp(exit_jmp, 2);
}

static void test_reentrant_sink(int status) {
    sink_calls++;
    last_sink_status = status;
    /* If the sink itself re-enters process_exit_wrapper, it must reach exit(). */
    process_exit_wrapper(status + 1);
}

int main(void) {
    /* 1. No sink registered: closes fd_socket and calls exit(status). */
    pw_wine_set_exit_sink(NULL);
    closed_fd = -1; exit_calls = 0; sink_calls = 0;
    if (setjmp(exit_jmp) == 0) process_exit_wrapper(7);
    assert(closed_fd == 42);
    assert(exit_calls == 1 && last_exit_status == 7);
    assert(sink_calls == 0);

    /* 2. Sink registered and does not return: skips exit(status). */
    pw_wine_set_exit_sink(test_sink);
    closed_fd = -1; exit_calls = 0; sink_calls = 0; sink_returns = 0;
    if (setjmp(exit_jmp) == 0) process_exit_wrapper(0);
    assert(closed_fd == 42);
    assert(sink_calls == 1 && last_sink_status == 0);
    assert(exit_calls == 0);

    /* 3. Sink registered and returns: falls through to exit(status). */
    pw_wine_set_exit_sink(test_sink);
    closed_fd = -1; exit_calls = 0; sink_calls = 0; sink_returns = 1;
    if (setjmp(exit_jmp) == 0) process_exit_wrapper(3);
    assert(closed_fd == 42);
    assert(sink_calls == 1 && last_sink_status == 3);
    assert(exit_calls == 1 && last_exit_status == 3);

    /* 4. Re-entrant sink: cleared atomically so second call falls through to exit(). */
    pw_wine_set_exit_sink(test_reentrant_sink);
    closed_fd = -1; exit_calls = 0; sink_calls = 0;
    if (setjmp(exit_jmp) == 0) process_exit_wrapper(5);
    assert(closed_fd == 42);
    assert(sink_calls == 1 && last_sink_status == 5);
    assert(exit_calls == 1 && last_exit_status == 6);
    return 0;
}
'''

cc = shlex.split(os.environ.get("CC", "cc"))
cflags = shlex.split(os.environ.get("CFLAGS", ""))
with tempfile.TemporaryDirectory() as td:
    src = Path(td) / "t.c"
    exe = Path(td) / "t"
    src.write_text(HARNESS)
    subprocess.check_call(cc + ["-std=gnu11", "-Wall", "-Werror"] + cflags + [str(src), "-o", str(exe)])
    subprocess.check_call([str(exe)])
print("PASS: test_wine_exit_sink")
