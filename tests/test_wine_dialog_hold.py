#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run the PS5 user driver's present hold (patch 1057's ps5drv_vulkan_hold,
covering_dialog and tell_dialog) against a model of the top-level windows.

Vulkan frames reach the screen without the user driver, and the title shows
the driver's frames only once no swapchain has flipped for a while. A game
that raised a message box on its main thread while another thread went on
drawing its loading screen never showed the box, and waited on it for good.
The present of a window that a shown dialog box covers (above it and over
part of it) now waits until the dialog goes, after putting one frame with
the dialog in it. A dialog below the window, beside it, a window that is no
dialog, a dialog that is not the foreground window, a frame the title
refuses, or a dialog whose thread stopped reading its messages does not
hold presents; the hung one never again, while another dialog still does.
The title is told whether the foreground window is a dialog box, also when
it is activated. A control build of the series without
1057 has no hold, so a present never waits.

ps5drv.c is a file of the series (patch 0400 creates it), so it is rebuilt
from the patches alone, without a Wine checkout."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

from test_wine_pad_notice import function, patched_ps5drv

FIX = "1057-win32u-ps5-show-a-dialog-box-over-a-presenting-swapchain.patch"
# Later patches of ps5drv.c written on top of 1057's, which apply only with it
ON_FIX = {"1070-win32u-ps5-activate-a-window-shown-while-none-has-the-foreground.patch"}


def driver_code(source):
    """The window list, the dialog helpers and the hold, from ps5drv.c."""
    start = source.index("struct ps5_window\n{")
    window = source[start:source.index("};", start) + 2]
    parts = [window, function(source, "static struct ps5_window *find_window( HWND hwnd )")]
    for signature in ("static void tell_dialog( HWND foreground )",
                      "static HWND covering_dialog( HWND top, HWND foreground, const HWND *order )",
                      "static void ps5_ActivateWindow( HWND hwnd, HWND previous )",
                      "void ps5drv_vulkan_hold( HWND hwnd )"):
        parts.append(function(source, signature))
    return "\n\n".join(parts) + "\n"


HARNESS = r'''
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int BOOL;
typedef unsigned int UINT;
typedef struct { long left, top, right, bottom; } RECT;
typedef struct window_tag *HWND;
#define TRUE 1
#define FALSE 0
#define GA_ROOT 2
#define TRACE(...) do { } while (0)
#define WARN(...) do { } while (0)
enum { PS5_MAX_WINDOWS = 64, PS5_HOLD_POLL_US = 20000 };

static BOOL intersect_rect(RECT *dst, const RECT *a, const RECT *b)
{
    dst->left = a->left > b->left ? a->left : b->left;
    dst->top = a->top > b->top ? a->top : b->top;
    dst->right = a->right < b->right ? a->right : b->right;
    dst->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;
    return dst->left < dst->right && dst->top < dst->bottom;
}

static pthread_mutex_t screen_lock = PTHREAD_MUTEX_INITIALIZER;
static int lock_held;
static void lock_screen(pthread_mutex_t *m) { pthread_mutex_lock(m); lock_held = 1; }
static void unlock_screen(pthread_mutex_t *m) { lock_held = 0; pthread_mutex_unlock(m); }
#define pthread_mutex_lock lock_screen
#define pthread_mutex_unlock unlock_screen

/* The model: handles are small numbers, a child's root is its parent. */
#define H(n) ((HWND)(uintptr_t)(n))
static HWND roots[16];
static HWND order_model[16];       /* top first, 0 ends it */
static int frames;                 /* driver frames presented */
static int refuse_frames;          /* the title refuses frames (larger than it takes) */
static HWND foreground_model;
static int polls;                  /* looks again */
static int answer_after = -1;      /* the dialog is answered after this many looks */
static HWND answered;
static HWND hung;                  /* a dialog whose thread stopped reading messages */
static int said = -1;              /* what the title was last told */

/*WINDOWS*/

static struct ps5_window windows[PS5_MAX_WINDOWS];
static UINT window_count;

static BOOL present_screen(void) { assert(lock_held); frames++; return !refuse_frames; }
static HWND NtUserGetForegroundWindow(void) { return foreground_model; }
static HWND NtUserGetAncestor(HWND hwnd, UINT how) { assert(how == GA_ROOT); return roots[(uintptr_t)hwnd] ? roots[(uintptr_t)hwnd] : hwnd; }
static HWND *list_window_children(HWND parent)
{
    HWND *list = calloc(16, sizeof(*list));
    assert(!parent && !lock_held);
    memcpy(list, order_model, sizeof(order_model));
    return list;
}
static BOOL window_hung(HWND hwnd) { assert(!lock_held); return hwnd == hung; }
static int usleep(unsigned us)
{
    assert(us == PS5_HOLD_POLL_US && !lock_held);
    if (++polls == answer_after) {
        /* the player answers: the dialog is destroyed */
        for (UINT i = 0; i < window_count; i++)
            if (windows[i].hwnd == answered) windows[i] = windows[--window_count];
    }
    assert(polls < 1000);
    return 0;
}
static void title_set_dialog(int up) { assert(lock_held); said = up; }
static void (*set_dialog)(int up) = title_set_dialog;

/*CODE*/

static void add(UINT n, BOOL dialog, long l, long t, long r, long b)
{
    struct ps5_window *w = &windows[window_count++];
    memset(w, 0, sizeof(*w));
    w->hwnd = H(n);
    w->shown = TRUE;
    w->dialog = dialog;
    if (dialog) foreground_model = H(n);
    w->visible = (RECT){ l, t, r, b };
}

static void reset(void)
{
    window_count = 0;
    memset(order_model, 0, sizeof(order_model));
    memset(roots, 0, sizeof(roots));
    frames = polls = 0;
    answer_after = -1;
    answered = hung = foreground_model = 0;
    refuse_frames = 0;
}

int main(void)
{
    /* No dialog: the game's present goes at once. */
    reset();
    add(1, FALSE, 0, 0, 1920, 1080);
    order_model[0] = H(1);
    ps5drv_vulkan_hold(H(1));
    assert(!polls && !frames);
    ps5drv_vulkan_hold(0);
    assert(!polls);

    /* A message box over the fullscreen game window, the top window: the
     * present waits, one frame with the box is shown, and the present goes
     * on once the box is answered. */
    reset();
    add(1, FALSE, 0, 0, 1920, 1080);
    add(2, TRUE, 801, 473, 1119, 607);
    order_model[0] = H(2);
    order_model[1] = H(1);
    answer_after = 5;
    answered = H(2);
    ps5drv_vulkan_hold(H(1));
    assert(polls == 5 && frames == 1);

    /* The same through a swapchain of a child window of the game's. */
    reset();
    add(1, FALSE, 0, 0, 1920, 1080);
    add(2, TRUE, 801, 473, 1119, 607);
    roots[3] = H(1);
    order_model[0] = H(2);
    order_model[1] = H(1);
    answer_after = 3;
    answered = H(2);
    ps5drv_vulkan_hold(H(3));
    assert(polls == 3 && frames == 1);

    /* A dialog below the game window, one beside it, a window over it that
     * is no dialog, or a hidden dialog: no wait. */
    reset();
    add(1, FALSE, 0, 0, 1280, 720);
    add(2, TRUE, 300, 300, 500, 400);
    order_model[0] = H(1);
    order_model[1] = H(2);
    ps5drv_vulkan_hold(H(1));
    assert(!polls && !frames);
    order_model[0] = H(2);
    order_model[1] = H(1);
    windows[1].visible = (RECT){ 1300, 0, 1600, 200 };
    ps5drv_vulkan_hold(H(1));
    assert(!polls && !frames);
    windows[1].visible = (RECT){ 300, 300, 500, 400 };
    windows[1].dialog = FALSE;
    ps5drv_vulkan_hold(H(1));
    assert(!polls && !frames);
    windows[1].dialog = TRUE;
    windows[1].shown = FALSE;
    ps5drv_vulkan_hold(H(1));
    assert(!polls && !frames);

    /* A dialog whose thread stops reading its messages: the present goes
     * on, and that dialog never holds one again. */
    reset();
    add(1, FALSE, 0, 0, 1920, 1080);
    add(2, TRUE, 801, 473, 1119, 607);
    order_model[0] = H(2);
    order_model[1] = H(1);
    hung = H(2);
    ps5drv_vulkan_hold(H(1));
    assert(!polls && frames == 1 && windows[1].released);
    hung = 0;
    ps5drv_vulkan_hold(H(1));
    assert(!polls && frames == 1);
    /* Another dialog, the foreground one now, still holds them. */
    add(3, TRUE, 700, 400, 1200, 700);
    order_model[0] = H(3);
    order_model[1] = H(2);
    order_model[2] = H(1);
    answer_after = 2;
    answered = H(3);
    ps5drv_vulkan_hold(H(1));
    assert(polls == 2 && frames == 2);

    /* A dialog over the game that is not the foreground window: no wait. */
    reset();
    add(1, FALSE, 0, 0, 1920, 1080);
    add(2, TRUE, 801, 473, 1119, 607);
    order_model[0] = H(2);
    order_model[1] = H(1);
    foreground_model = H(1);
    ps5drv_vulkan_hold(H(1));
    assert(!polls && !frames);

    /* The title refuses the frame (a desktop larger than it takes): holding
     * would only freeze the game's last frame, so no wait. */
    reset();
    add(1, FALSE, 0, 0, 3840, 2160);
    add(2, TRUE, 1801, 973, 2119, 1107);
    order_model[0] = H(2);
    order_model[1] = H(1);
    refuse_frames = 1;
    ps5drv_vulkan_hold(H(1));
    assert(!polls && frames == 1);

    /* The title hears whether the foreground window is a shown dialog. */
    reset();
    add(1, FALSE, 0, 0, 1920, 1080);
    add(2, TRUE, 801, 473, 1119, 607);
    tell_dialog(H(2));
    assert(said == 1);
    tell_dialog(H(1));
    assert(said == 0);
    /* activation tells it too: win32u activates after the window is shown */
    ps5_ActivateWindow(H(2), H(1));
    assert(said == 1);
    ps5_ActivateWindow(H(1), H(2));
    assert(said == 0);
    tell_dialog(H(9));
    assert(said == 0);
    tell_dialog(0);
    assert(said == 0);
    windows[1].shown = FALSE;
    tell_dialog(H(2));
    assert(said == 0);
    return 0;
}
'''


def build_and_run(folder, name, code):
    start = code.index("struct ps5_window\n{")
    end = code.index("};", start) + 2
    harness = HARNESS.replace("/*WINDOWS*/", code[start:end]).replace("/*CODE*/", code[end:])
    (folder / f"{name}.c").write_text(harness)
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-pthread", "-Wno-unused-function", "-Wno-unused-parameter"]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    subprocess.run([str(folder / name)], check=True)


def main():
    source = patched_ps5drv()
    control = patched_ps5drv(skip={FIX} | ON_FIX)
    assert "void ps5drv_vulkan_hold( HWND hwnd )" not in control, "the control build already holds presents"
    with tempfile.TemporaryDirectory() as directory:
        build_and_run(Path(directory), "hold", driver_code(source))
    print("wine dialog hold passed: a present waits while a dialog box is over its window (also a child's), one "
          "driver frame shows the dialog, and it goes on when the dialog goes; no wait for a dialog below, beside, "
          "hidden, not foreground or no dialog, nor for a refused frame, nor for one whose thread stopped reading "
          "messages (never again, while another dialog still holds); the title hears whether the foreground window "
          "is a dialog, also on activation; the control without 1057 has no hold")


if __name__ == "__main__":
    main()
