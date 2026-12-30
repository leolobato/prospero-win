#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Patch 1083: let a PS5 title handle process exit without libc exit().

On PS5 FW 14.00, calling libc exit() from process_exit_wrapper() runs
atexit/__cxa_atexit destructors of later-loaded modules while background
threads are still live, throwing an uncaught std::__sce_v2::system_error
("invalid argument") on a third thread during both in-game quits and
exec-chain restarts. Patch 1083 exports pw_wine_set_exit_sink() so the
title invokes on_exit_report() directly instead of entering libc exit().
A second thread that exits while the first is in the sink has to wait: it may
not reach exit(), run the sink again or close the server socket again."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "wine/patches/1083-ntdll-ps5-let-a-title-handle-process-exit.patch"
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
assert "if (set_exit_sink) set_exit_sink(on_wine_exit);" in main_text
assert "\n    atexit(on_exit_report);" in main_text
assert "if (__atomic_exchange_n(&exit_report_started, 1, __ATOMIC_ACQ_REL)) return;" in main_text

HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdlib.h>
#include <unistd.h>

#define DECLSPEC_EXPORT

static int fd_socket = 42;
static int closed_fd = -1;
static int close_calls = 0;
static int exit_calls = 0;
static int last_exit_status = -1;
static int sink_calls = 0;
static int last_sink_status = -1;
static int entered;
static int sink_returns = 0;
static jmp_buf exit_jmp;

static int test_close(int fd) { closed_fd = fd; close_calls++; return 0; }
static void test_exit(int status) {
    exit_calls++;
    last_exit_status = status;
    if (__atomic_load_n(&entered, __ATOMIC_ACQUIRE)) _exit(3); /* ended under the first thread */
    longjmp(exit_jmp, 1);
}

#define close test_close
#define exit test_exit
''' + CHECK + r'''
#undef close
#undef exit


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

static int may_leave, second_calling, second_returned;

static void test_waiting_sink(int status) {
    __atomic_add_fetch(&sink_calls, 1, __ATOMIC_ACQ_REL);
    last_sink_status = status;
    __atomic_store_n(&entered, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&may_leave, __ATOMIC_ACQUIRE)) usleep(1000);
    /* The first thread ends the process itself, as LoadExec and _exit do. */
    _exit(sink_calls == 1 && last_sink_status == 8 && !exit_calls && close_calls == 1 &&
          !__atomic_load_n(&second_returned, __ATOMIC_ACQUIRE) ? 0 : 1);
}

static void *first_thread(void *arg) {
    process_exit_wrapper(8);
    return arg;
}

static void *second_thread(void *arg) {
    __atomic_store_n(&second_calling, 1, __ATOMIC_RELEASE);
    process_exit_wrapper(9);
    __atomic_store_n(&second_returned, 1, __ATOMIC_RELEASE);
    return arg;
}

/* One case per process: only the first exit of a process calls the sink. */
int main(int argc, char **argv) {
    pthread_t first, second;

    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 1: /* No sink: closes fd_socket and calls exit(status). */
        pw_wine_set_exit_sink(NULL);
        if (setjmp(exit_jmp) == 0) process_exit_wrapper(7);
        assert(closed_fd == 42 && close_calls == 1);
        assert(exit_calls == 1 && last_exit_status == 7);
        assert(sink_calls == 0);
        return 0;
    case 2: /* A sink that does not return: exit() is not called. */
        pw_wine_set_exit_sink(test_sink);
        if (setjmp(exit_jmp) == 0) process_exit_wrapper(4);
        assert(closed_fd == 42 && close_calls == 1);
        assert(sink_calls == 1 && last_sink_status == 4);
        assert(exit_calls == 0);
        return 0;
    case 3: /* A sink that returns: falls through to exit(status). */
        sink_returns = 1;
        pw_wine_set_exit_sink(test_sink);
        if (setjmp(exit_jmp) == 0) process_exit_wrapper(3);
        assert(closed_fd == 42 && close_calls == 1);
        assert(sink_calls == 1 && last_sink_status == 3);
        assert(exit_calls == 1 && last_exit_status == 3);
        return 0;
    case 4: /* The sink's own thread exits again: exit(), not a wait for itself. */
        pw_wine_set_exit_sink(test_reentrant_sink);
        if (setjmp(exit_jmp) == 0) process_exit_wrapper(5);
        assert(close_calls == 1);
        assert(sink_calls == 1 && last_sink_status == 5);
        assert(exit_calls == 1 && last_exit_status == 6);
        return 0;
    case 5: /* A second thread exits while the first is in the sink: it waits. */
        pw_wine_set_exit_sink(test_waiting_sink);
        assert(!pthread_create(&first, NULL, first_thread, NULL));
        while (!__atomic_load_n(&entered, __ATOMIC_ACQUIRE)) usleep(1000);
        assert(!pthread_create(&second, NULL, second_thread, NULL));
        while (!__atomic_load_n(&second_calling, __ATOMIC_ACQUIRE)) usleep(1000);
        usleep(300000);
        __atomic_store_n(&may_leave, 1, __ATOMIC_RELEASE);
        pthread_join(first, NULL);
        return 1;
    }
    return 2;
}
'''

cc = shlex.split(os.environ.get("CC", "cc"))
cflags = shlex.split(os.environ.get("CFLAGS", ""))
with tempfile.TemporaryDirectory() as td:
    src = Path(td) / "t.c"
    exe = Path(td) / "t"
    src.write_text(HARNESS)
    subprocess.check_call(cc + ["-std=gnu11", "-Wall", "-Werror"] + cflags + [str(src), "-o", str(exe), "-pthread"])
    for case in range(1, 6):
        assert subprocess.call([str(exe), str(case)], timeout=30) == 0, "case %d" % case
print("PASS: test_wine_exit_sink")
