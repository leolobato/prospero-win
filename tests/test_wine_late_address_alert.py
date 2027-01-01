#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""A wake that arrives as an address wait times out must not end the next wait (patch 1087).

RtlWakeAddressAll() removes a waiter from the queue first and alerts it after.
When the wait times out in between, RtlWaitOnAddress() returned a timeout and
left the alert pending, and the thread's next wait returned at once as woken.
A game's main loop that polls "has the game thread finished?" with a timeout of
zero took that for a yes, and stopped serving the thread it had to wait for.

The model runs RtlWaitOnAddress() and RtlWakeAddressAll() from the patch on one
thread. NtWaitForAlertByThreadId() plays the other side: at the moment the wait
times out it wakes the address, and it delivers the alert later, or never. In
one case the wake comes as the thread takes the lock to leave the queue. The control runs the lines as they were. The Wine test the patch adds
(dlls/ntdll/tests/sync.c) races two real threads."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

from test_wine_media_source_stop import file_text, function

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1087-ntdll-take-the-late-alert-of-a-timed-out-address-wait.patch"

HARNESS = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define WINAPI
#define TRUE 1
#define FALSE 0
#define TRACE(...) ((void)0)
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define STATUS_SUCCESS 0
#define STATUS_ALERTED 0x101
#define STATUS_TIMEOUT 0x102
#define STATUS_INVALID_PARAMETER ((int)0xc000000d)
typedef int BOOL, NTSTATUS, LONG;
typedef unsigned int DWORD;
typedef void *HANDLE;
typedef size_t SIZE_T;
typedef uintptr_t ULONG_PTR;
typedef union { int64_t QuadPart; } LARGE_INTEGER;
struct list { struct list *next, *prev; };
struct futex_entry { struct list entry; const void *addr; DWORD tid; };
struct futex_queue { struct list queue; LONG lock; };

static struct futex_queue the_queue;
static struct futex_queue *get_futex_queue(const void *addr) { (void)addr; return &the_queue; }
static int wake_before_lock;
static void wake_from_lock(void);
static void spin_lock(LONG *lock)
{
    if (wake_before_lock && !--wake_before_lock) wake_from_lock();
    assert(!*lock);
    *lock = -1;
}
static void spin_unlock(LONG *lock) { assert(*lock); *lock = 0; }
static void list_init(struct list *list) { list->next = list->prev = list; }
static void list_remove(struct list *e) { e->next->prev = e->prev; e->prev->next = e->next; }
static void list_add_tail(struct list *list, struct list *e)
{
    e->next = list; e->prev = list->prev; list->prev->next = e; list->prev = e;
}
#define LIST_FOR_EACH_ENTRY_SAFE(c, c2, list, type, field) \
    for ((c) = (type *)(list)->next, (c2) = (type *)(c)->entry.next; \
         &(c)->field != (list); (c) = (c2), (c2) = (type *)(c)->entry.next)
static BOOL compare_addr(const void *addr, const void *cmp, SIZE_T size)
{
    (void)size;
    return *(const int *)addr == *(const int *)cmp;
}
static DWORD GetCurrentThreadId(void) { return 0x24; }

static enum { QUIET, WAKE_AFTER_TIMEOUT, ALERT_LOST } other_thread;
static int address, alerts, in_flight, waits, waits_done;
static NTSTATUS NtAlertMultipleThreadByThreadId(HANDLE *tids, unsigned int count, void *a, void *b)
{
    (void)a; (void)b;
    assert(count == 1 && tids[0] == (HANDLE)0x24);
    in_flight++;
    return STATUS_SUCCESS;
}
void WINAPI RtlWakeAddressAll(const void *addr);
static NTSTATUS NtWaitForAlertByThreadId(const void *unused, const LARGE_INTEGER *timeout)
{
    (void)unused;
    waits++;
    if (timeout && timeout->QuadPart && other_thread != ALERT_LOST) { alerts |= !!in_flight; in_flight = 0; }
    if (alerts) { alerts = 0; return STATUS_ALERTED; }
    assert(timeout); /* nothing would ever end this wait */
    if (other_thread == WAKE_AFTER_TIMEOUT && !waits_done++) { address = 1; RtlWakeAddressAll(&address); }
    if (other_thread == ALERT_LOST && !waits_done++) { address = 1; RtlWakeAddressAll(&address); in_flight = 0; }
    return STATUS_TIMEOUT;
}
/*CODE*/
static void wake_from_lock(void) { address = 1; RtlWakeAddressAll(&address); }

int main(void)
{
    const LARGE_INTEGER zero = {0};
    const int compare = 0;
    NTSTATUS first, next;

    /* Nobody wakes it: an ordinary timeout, and no second wait. */
    first = RtlWaitOnAddress(&address, &compare, sizeof(int), &zero);
    assert(first == STATUS_TIMEOUT && waits == 1);

    other_thread = WAKE_AFTER_TIMEOUT;
    first = RtlWaitOnAddress(&address, &compare, sizeof(int), &zero);
    other_thread = QUIET;
    address = 0;
    alerts |= !!in_flight; /* the alert has arrived by the time of the next wait */
    in_flight = 0;
    next = RtlWaitOnAddress(&address, &compare, sizeof(int), &zero);
    if (next == STATUS_SUCCESS)
    {
        printf("control: first %#x, next %#x\n", first, next);
        return 0;
    }
    assert(first == STATUS_SUCCESS && next == STATUS_TIMEOUT);

    /* The other thread ended before it sent the alert: the wait still returns. */
    other_thread = ALERT_LOST;
    waits_done = 0;
    first = RtlWaitOnAddress(&address, &compare, sizeof(int), &zero);
    assert(first == STATUS_SUCCESS && waits_done && the_queue.queue.next == &the_queue.queue);

    /* The wake comes while the thread waits for the lock to take itself off the queue: its second lock. */
    other_thread = QUIET;
    address = alerts = in_flight = 0;
    wake_before_lock = 2;
    first = RtlWaitOnAddress(&address, &compare, sizeof(int), &zero);
    assert(first == STATUS_SUCCESS && !wake_before_lock && !in_flight && !alerts);
    address = 0;
    assert(RtlWaitOnAddress(&address, &compare, sizeof(int), &zero) == STATUS_TIMEOUT);
    puts("fixed");
    return 0;
}
'''


def run(folder, name, text):
    code = "\n".join(function(text, signature) for signature in
                     ("void WINAPI RtlWakeAddressAll(", "NTSTATUS WINAPI RtlWaitOnAddress("))
    source = folder / f"{name}.c"
    source.write_text(HARNESS.replace("/*CODE*/", code))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-Wno-unused-parameter", str(source), "-o", str(folder / name)]
    subprocess.run(command, check=True)
    return subprocess.run([str(folder / name)], check=True, capture_output=True, text=True, timeout=30).stdout


def main():
    patch = FIX.read_text()
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        fixed = run(folder, "late-alert", file_text(patch, "dlls/ntdll/sync.c", "+"))
        assert fixed == "fixed\n", fixed
        control = run(folder, "late-alert-control", file_text(patch, "dlls/ntdll/sync.c", "-"))
        assert control == "control: first 0x102, next 0\n", control
    print("wine late address alert passed: a wait that times out while it is being woken reports the wake, and the next "
          "one times out; the control without 1087 reports a wake nobody sent")


main()
